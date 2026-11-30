/**
 * @file wireguard_manager.c
 * @brief Persist one WireGuard peer and keep its tunnel beside the Wi-Fi link.
 *
 * The tunnel is not installed as the default route, so SSH and the rest of
 * the UI keep using Wi-Fi. The saved peer address is the other side of the
 * tunnel; the library uses the local address as the interface address.
 */
#include "wireguard_manager.h"

#include "security/password_crypto.h"
#include "time_sync/time_sync_service.h"
#include "wifi_manager.h"

#include "esp_log.h"
#include "esp_wireguard.h"
#include "esp_wireguard_server.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

#include <stdio.h>
#include <string.h>

static const char *TAG = "wg_mgr";

#define WG_NVS_NAMESPACE "wg_cfg"
#define WG_NVS_KEY       "profile"
#define WG_STORE_MAGIC   0x57473031u
#define WG_STORE_VERSION 1u
#define WG_AGE_NEVER     UINT32_MAX
#define WG_TASK_STACK    12288
#define WG_TIME_WAIT_SEC 30
#define WG_HEARTBEAT_STALE_FACTOR 3u

typedef struct {
    uint32_t magic;
    uint8_t version;
    uint8_t auto_connect;
    uint16_t port;
    uint16_t keepalive_sec;
    uint16_t reserved;
    char endpoint[WG_ENDPOINT_LEN];
    char peer_public_key[WG_KEY_LEN];
    char local_ip[WG_IP_LEN];
    char peer_ip[WG_IP_LEN];
    char netmask[WG_IP_LEN];
    password_crypto_blob_t private_key;
} wg_store_t;

typedef enum {
    WG_CMD_CONNECT = 1,
    WG_CMD_DISCONNECT,
    WG_CMD_REFRESH,
} wg_cmd_t;

static SemaphoreHandle_t s_lock;
static QueueHandle_t s_queue;
static bool s_started;
static bool s_wifi_up;
static bool s_user_stopped;
static bool s_cancel;
static bool s_session_open;
static bool s_platform_ready;
static wg_profile_t s_profile;
static bool s_configured;
static wg_status_t s_status;
static char s_private_key[WG_KEY_LEN];
static char s_public_key[WG_KEY_LEN];
static char s_endpoint[WG_ENDPOINT_LEN];
static char s_local_ip[WG_IP_LEN];
static char s_netmask[WG_IP_LEN];
static int s_port;
static int s_keepalive;
static wireguard_config_t s_wg_config;
static wireguard_ctx_t s_wg_ctx;

static void status_set_locked(wg_state_t state, const char *detail)
{
    s_status.state = state;
    s_status.configured = s_configured;
    s_status.peer_up = (state == WG_STATE_UP);
    strlcpy(s_status.local_ip, s_profile.local_ip, sizeof(s_status.local_ip));
    strlcpy(s_status.peer_ip, s_profile.peer_ip, sizeof(s_status.peer_ip));
    strlcpy(s_status.endpoint, s_profile.endpoint, sizeof(s_status.endpoint));
    s_status.port = s_profile.port;
    s_status.keepalive_sec = s_profile.keepalive_sec;
    if (detail) {
        strlcpy(s_status.detail, detail, sizeof(s_status.detail));
    }
}

static void enqueue(wg_cmd_t cmd)
{
    if (!s_queue) {
        return;
    }
    if (xQueueSend(s_queue, &cmd, 0) != pdTRUE && cmd != WG_CMD_REFRESH) {
        wg_cmd_t dropped;
        xQueueReceive(s_queue, &dropped, 0);
        xQueueSend(s_queue, &cmd, 0);
    }
}

static bool copy_text(char *dst, size_t dst_len, const char *src)
{
    if (!dst || dst_len == 0) {
        return false;
    }
    dst[0] = '\0';
    if (!src) {
        return false;
    }
    while (*src == ' ' || *src == '\t') {
        src++;
    }
    strlcpy(dst, src, dst_len);
    size_t len = strlen(dst);
    while (len > 0 && (dst[len - 1] == ' ' || dst[len - 1] == '\t' || dst[len - 1] == '\n' || dst[len - 1] == '\r')) {
        dst[--len] = '\0';
    }
    return dst[0] != '\0';
}

bool wireguard_manager_valid_ipv4(const char *text)
{
    unsigned a, b, c, d;
    char tail;
    char buf[WG_IP_LEN];

    if (!copy_text(buf, sizeof(buf), text)) {
        return false;
    }
    if (sscanf(buf, "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) != 4) {
        return false;
    }
    return a <= 255 && b <= 255 && c <= 255 && d <= 255;
}

bool wireguard_manager_valid_key(const char *text)
{
    char buf[WG_KEY_LEN];
    size_t len;
    size_t i;

    if (!copy_text(buf, sizeof(buf), text)) {
        return false;
    }
    len = strlen(buf);
    if (len != 44) {
        return false;
    }
    for (i = 0; i < len; i++) {
        char ch = buf[i];
        bool ok = (ch >= 'A' && ch <= 'Z') ||
                  (ch >= 'a' && ch <= 'z') ||
                  (ch >= '0' && ch <= '9') ||
                  ch == '+' || ch == '/' || ch == '=';
        if (!ok) {
            return false;
        }
    }
    return buf[43] == '=';
}

static esp_err_t validate_profile(const wg_profile_t *profile)
{
    if (!profile) {
        return ESP_ERR_INVALID_ARG;
    }
    if (profile->endpoint[0] == '\0' || strlen(profile->endpoint) >= WG_ENDPOINT_LEN) {
        return ESP_ERR_INVALID_ARG;
    }
    if (profile->port == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!wireguard_manager_valid_key(profile->peer_public_key) ||
        !wireguard_manager_valid_key(profile->private_key)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!wireguard_manager_valid_ipv4(profile->local_ip) ||
        !wireguard_manager_valid_ipv4(profile->peer_ip)) {
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

static void make_aad(const wg_store_t *store, uint8_t *aad, size_t *aad_len)
{
    size_t off = 0;
    memcpy(aad + off, &store->magic, sizeof(store->magic));
    off += sizeof(store->magic);
    memcpy(aad + off, &store->version, sizeof(store->version));
    off += sizeof(store->version);
    memcpy(aad + off, store->endpoint, sizeof(store->endpoint));
    off += sizeof(store->endpoint);
    *aad_len = off;
}

static esp_err_t store_profile(const wg_profile_t *profile)
{
    wg_store_t store;
    uint8_t plain[PASSWORD_CRYPTO_MAX_DATA_LEN];
    uint8_t aad[sizeof(store.magic) + sizeof(store.version) + WG_ENDPOINT_LEN];
    size_t aad_len = 0;
    nvs_handle_t handle;
    esp_err_t err;

    memset(&store, 0, sizeof(store));
    store.magic = WG_STORE_MAGIC;
    store.version = WG_STORE_VERSION;
    store.auto_connect = profile->auto_connect ? 1 : 0;
    store.port = profile->port;
    store.keepalive_sec = profile->keepalive_sec;
    strlcpy(store.endpoint, profile->endpoint, sizeof(store.endpoint));
    strlcpy(store.peer_public_key, profile->peer_public_key, sizeof(store.peer_public_key));
    strlcpy(store.local_ip, profile->local_ip, sizeof(store.local_ip));
    strlcpy(store.peer_ip, profile->peer_ip, sizeof(store.peer_ip));
    strlcpy(store.netmask, "255.255.255.255", sizeof(store.netmask));

    memset(plain, 0, sizeof(plain));
    strlcpy((char *)plain, profile->private_key, sizeof(plain));
    make_aad(&store, aad, &aad_len);
    err = password_crypto_encrypt(plain, sizeof(plain), aad, aad_len, &store.private_key);
    memset(plain, 0, sizeof(plain));
    if (err != ESP_OK) {
        return err;
    }

    err = nvs_open(WG_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(handle, WG_NVS_KEY, &store, sizeof(store));
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    memset(&store, 0, sizeof(store));
    return err;
}

static esp_err_t load_profile(wg_profile_t *out)
{
    wg_store_t store;
    uint8_t plain[PASSWORD_CRYPTO_MAX_DATA_LEN];
    uint8_t aad[sizeof(store.magic) + sizeof(store.version) + WG_ENDPOINT_LEN];
    size_t aad_len = 0;
    nvs_handle_t handle;
    size_t blob_len = sizeof(store);
    esp_err_t err;

    err = nvs_open(WG_NVS_NAMESPACE, NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_ERR_NOT_FOUND;
    }
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_get_blob(handle, WG_NVS_KEY, &store, &blob_len);
    nvs_close(handle);
    if (err != ESP_OK) {
        return err;
    }
    if (blob_len != sizeof(store) || store.magic != WG_STORE_MAGIC || store.version != WG_STORE_VERSION) {
        return ESP_ERR_INVALID_VERSION;
    }

    make_aad(&store, aad, &aad_len);
    err = password_crypto_decrypt(&store.private_key, aad, aad_len, plain, sizeof(plain));
    if (err != ESP_OK) {
        memset(&store, 0, sizeof(store));
        return err;
    }

    memset(out, 0, sizeof(*out));
    strlcpy(out->endpoint, store.endpoint, sizeof(out->endpoint));
    out->port = store.port ? store.port : 51820;
    strlcpy(out->peer_public_key, store.peer_public_key, sizeof(out->peer_public_key));
    strlcpy(out->private_key, (char *)plain, sizeof(out->private_key));
    strlcpy(out->local_ip, store.local_ip, sizeof(out->local_ip));
    strlcpy(out->peer_ip, store.peer_ip, sizeof(out->peer_ip));
    out->keepalive_sec = store.keepalive_sec;
    out->auto_connect = store.auto_connect != 0;
    memset(plain, 0, sizeof(plain));
    memset(&store, 0, sizeof(store));
    return ESP_OK;
}

static void close_session(void)
{
    if (s_wg_ctx.netif) {
        esp_err_t err = esp_wireguard_disconnect(&s_wg_ctx);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "disconnect: %s", esp_err_to_name(err));
        }
    }
    s_session_open = false;
    memset(&s_wg_ctx, 0, sizeof(s_wg_ctx));
    memset(s_private_key, 0, sizeof(s_private_key));
    memset(s_public_key, 0, sizeof(s_public_key));
}

static void apply_runtime_config(void)
{
    memset(&s_wg_config, 0, sizeof(s_wg_config));
    s_wg_config.private_key = s_private_key;
    s_wg_config.listen_port = 0;
    s_wg_config.public_key = s_public_key;
    s_wg_config.preshared_key = NULL;
    s_wg_config.allowed_ip = s_local_ip;
    s_wg_config.allowed_ip_mask = s_netmask;
    s_wg_config.endpoint = s_endpoint;
    s_wg_config.port = s_port;
    s_wg_config.persistent_keepalive = s_keepalive;
    s_wg_config.netif_key = "WIFI_STA_DEF";
}

static void refresh_traffic_locked(void)
{
    esp_wireguard_peer_status_t peer;
    esp_err_t err;

    s_status.rx_age_s = WG_AGE_NEVER;
    s_status.tx_age_s = WG_AGE_NEVER;
    s_status.handshake_age_s = WG_AGE_NEVER;
    s_status.peer_up = false;
    if (!s_session_open) {
        return;
    }
    err = esp_wireguard_get_peer_status(&s_wg_ctx, &peer);
    if (err != ESP_OK) {
        return;
    }
    s_status.peer_up = peer.up;
    s_status.keepalive_sec = peer.keepalive_sec ? peer.keepalive_sec : s_profile.keepalive_sec;
    s_status.rx_age_s = peer.rx_age_s;
    s_status.tx_age_s = peer.tx_age_s;
    s_status.handshake_age_s = peer.handshake_age_s;
    if (peer.up) {
        bool stale = false;
        if (s_status.keepalive_sec > 0 && peer.rx_age_s != WG_AGE_NEVER) {
            stale = peer.rx_age_s > (uint32_t)s_status.keepalive_sec * WG_HEARTBEAT_STALE_FACTOR;
        }
        status_set_locked(WG_STATE_UP, stale ? "心跳超时" : "心跳正常");
        s_status.peer_up = true;
        s_status.rx_age_s = peer.rx_age_s;
        s_status.tx_age_s = peer.tx_age_s;
        s_status.handshake_age_s = peer.handshake_age_s;
    }
}

static esp_err_t connect_now(void)
{
    esp_err_t err;
    int waited = 0;

    if (!s_configured) {
        return ESP_ERR_NOT_FOUND;
    }
    if (!s_wifi_up && wifi_manager_get_state() != WIFI_STATE_CONNECTED) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        status_set_locked(WG_STATE_IDLE, "等待 Wi-Fi");
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    s_wifi_up = true;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    status_set_locked(WG_STATE_WAITING_TIME, "等待时间同步");
    strlcpy(s_private_key, s_profile.private_key, sizeof(s_private_key));
    strlcpy(s_public_key, s_profile.peer_public_key, sizeof(s_public_key));
    strlcpy(s_endpoint, s_profile.endpoint, sizeof(s_endpoint));
    strlcpy(s_local_ip, s_profile.local_ip, sizeof(s_local_ip));
    strlcpy(s_netmask, "255.255.255.255", sizeof(s_netmask));
    s_port = s_profile.port;
    s_keepalive = s_profile.keepalive_sec;
    xSemaphoreGive(s_lock);

    while (!time_sync_service_system_time_is_valid() && waited < WG_TIME_WAIT_SEC) {
        if (s_cancel) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            status_set_locked(WG_STATE_IDLE, "已断开");
            memset(s_private_key, 0, sizeof(s_private_key));
            xSemaphoreGive(s_lock);
            return ESP_ERR_INVALID_STATE;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
        waited++;
    }
    if (!time_sync_service_system_time_is_valid()) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        status_set_locked(WG_STATE_FAILED, "时间未同步");
        memset(s_private_key, 0, sizeof(s_private_key));
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    if (s_cancel) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        status_set_locked(WG_STATE_IDLE, "已断开");
        memset(s_private_key, 0, sizeof(s_private_key));
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }

    close_session();
    apply_runtime_config();
    if (!s_platform_ready) {
        err = esp_wireguard_init(&s_wg_config, &s_wg_ctx);
        if (err != ESP_OK) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            status_set_locked(WG_STATE_FAILED, "初始化失败");
            xSemaphoreGive(s_lock);
            return err;
        }
        s_platform_ready = true;
    } else {
        s_wg_ctx.config = &s_wg_config;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    status_set_locked(WG_STATE_CONNECTING, "正在握手");
    xSemaphoreGive(s_lock);

    err = esp_wireguard_connect(&s_wg_ctx);
    if (err != ESP_OK) {
        close_session();
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (err == ESP_OK) {
        s_session_open = true;
        status_set_locked(WG_STATE_CONNECTING, "正在握手");
    } else {
        status_set_locked(WG_STATE_FAILED, "连接失败");
        ESP_LOGW(TAG, "connect failed: %s", esp_err_to_name(err));
    }
    xSemaphoreGive(s_lock);
    return err;
}

static void worker(void *arg)
{
    (void)arg;
    for (;;) {
        wg_cmd_t cmd = WG_CMD_REFRESH;
        if (xQueueReceive(s_queue, &cmd, pdMS_TO_TICKS(1000)) != pdTRUE) {
            cmd = WG_CMD_REFRESH;
        }
        if (cmd == WG_CMD_DISCONNECT) {
            s_cancel = true;
            close_session();
            xSemaphoreTake(s_lock, portMAX_DELAY);
            status_set_locked(s_configured ? WG_STATE_IDLE : WG_STATE_UNCONFIGURED, "已断开");
            s_status.rx_age_s = WG_AGE_NEVER;
            s_status.tx_age_s = WG_AGE_NEVER;
            s_status.handshake_age_s = WG_AGE_NEVER;
            xSemaphoreGive(s_lock);
            s_cancel = false;
            continue;
        }
        if (cmd == WG_CMD_CONNECT) {
            s_cancel = false;
            connect_now();
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_session_open) {
            refresh_traffic_locked();
        }
        xSemaphoreGive(s_lock);
    }
}

esp_err_t wireguard_manager_init(void)
{
    wg_profile_t loaded;
    esp_err_t err;

    if (s_started) {
        return ESP_OK;
    }
    s_lock = xSemaphoreCreateMutex();
    s_queue = xQueueCreate(4, sizeof(wg_cmd_t));
    if (!s_lock || !s_queue) {
        return ESP_ERR_NO_MEM;
    }

    err = password_crypto_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "password crypto init: %s", esp_err_to_name(err));
    }
    err = load_profile(&loaded);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memset(&s_status, 0, sizeof(s_status));
    s_status.rx_age_s = WG_AGE_NEVER;
    s_status.tx_age_s = WG_AGE_NEVER;
    s_status.handshake_age_s = WG_AGE_NEVER;
    if (err == ESP_OK) {
        s_profile = loaded;
        s_configured = true;
        status_set_locked(WG_STATE_IDLE, "已保存");
    } else {
        s_configured = false;
        status_set_locked(WG_STATE_UNCONFIGURED, "未配置");
        if (err != ESP_ERR_NOT_FOUND) {
            ESP_LOGW(TAG, "load profile: %s", esp_err_to_name(err));
        }
    }
    xSemaphoreGive(s_lock);
    memset(&loaded, 0, sizeof(loaded));

    if (xTaskCreate(worker, "wg_mgr", WG_TASK_STACK, NULL, 4, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    s_started = true;
    return ESP_OK;
}

void wireguard_manager_on_wifi(bool connected)
{
    s_wifi_up = connected;
    if (!s_started) {
        return;
    }
    if (!connected) {
        enqueue(WG_CMD_DISCONNECT);
        return;
    }
    if (s_configured && s_profile.auto_connect && !s_user_stopped) {
        enqueue(WG_CMD_CONNECT);
    }
}

esp_err_t wireguard_manager_get_profile(wg_profile_t *out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_lock) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_configured) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_FOUND;
    }
    *out = s_profile;
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t wireguard_manager_save_and_connect(const wg_profile_t *profile)
{
    wg_profile_t clean;
    esp_err_t err;

    if (!profile || !s_started) {
        return ESP_ERR_INVALID_STATE;
    }
    memset(&clean, 0, sizeof(clean));
    copy_text(clean.endpoint, sizeof(clean.endpoint), profile->endpoint);
    clean.port = profile->port ? profile->port : 51820;
    copy_text(clean.peer_public_key, sizeof(clean.peer_public_key), profile->peer_public_key);
    copy_text(clean.private_key, sizeof(clean.private_key), profile->private_key);
    copy_text(clean.local_ip, sizeof(clean.local_ip), profile->local_ip);
    copy_text(clean.peer_ip, sizeof(clean.peer_ip), profile->peer_ip);
    clean.keepalive_sec = profile->keepalive_sec;
    clean.auto_connect = true;
    err = validate_profile(&clean);
    if (err != ESP_OK) {
        return err;
    }
    err = store_profile(&clean);
    if (err != ESP_OK) {
        memset(&clean, 0, sizeof(clean));
        return err;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_profile = clean;
    s_configured = true;
    s_user_stopped = false;
    s_cancel = false;
    status_set_locked(WG_STATE_IDLE, "已保存");
    xSemaphoreGive(s_lock);
    memset(&clean, 0, sizeof(clean));
    enqueue(WG_CMD_CONNECT);
    return ESP_OK;
}

esp_err_t wireguard_manager_disconnect(void)
{
    if (!s_started) {
        return ESP_ERR_INVALID_STATE;
    }
    s_user_stopped = true;
    s_cancel = true;
    enqueue(WG_CMD_DISCONNECT);
    return ESP_OK;
}

esp_err_t wireguard_manager_clear(void)
{
    nvs_handle_t handle;
    esp_err_t err;

    if (!s_started) {
        return ESP_ERR_INVALID_STATE;
    }
    s_user_stopped = true;
    s_cancel = true;
    enqueue(WG_CMD_DISCONNECT);

    err = nvs_open(WG_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_erase_key(handle, WG_NVS_KEY);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            err = ESP_OK;
        }
        if (err == ESP_OK) {
            err = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memset(&s_profile, 0, sizeof(s_profile));
    s_configured = false;
    status_set_locked(WG_STATE_UNCONFIGURED, "未配置");
    s_status.rx_age_s = WG_AGE_NEVER;
    s_status.tx_age_s = WG_AGE_NEVER;
    s_status.handshake_age_s = WG_AGE_NEVER;
    xSemaphoreGive(s_lock);
    return err;
}

void wireguard_manager_get_status(wg_status_t *out)
{
    if (!out) {
        return;
    }
    if (!s_lock) {
        memset(out, 0, sizeof(*out));
        out->state = WG_STATE_UNCONFIGURED;
        out->rx_age_s = WG_AGE_NEVER;
        out->tx_age_s = WG_AGE_NEVER;
        out->handshake_age_s = WG_AGE_NEVER;
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_status;
    xSemaphoreGive(s_lock);
}

static void append_age(char *buf, size_t len, const char *label, uint32_t age)
{
    char piece[48];
    if (age == WG_AGE_NEVER) {
        snprintf(piece, sizeof(piece), "%s -", label);
    } else if (age < 60) {
        snprintf(piece, sizeof(piece), "%s %u秒前", label, (unsigned)age);
    } else {
        snprintf(piece, sizeof(piece), "%s %u分前", label, (unsigned)(age / 60));
    }
    if (buf[0]) {
        strlcat(buf, "  ", len);
    }
    strlcat(buf, piece, len);
}

void wireguard_manager_format_heartbeat(const wg_status_t *status, char *buf, size_t len)
{
    if (!buf || len == 0) {
        return;
    }
    buf[0] = '\0';
    if (!status) {
        strlcpy(buf, "未配置", len);
        return;
    }
    if (!status->configured || status->state == WG_STATE_UNCONFIGURED) {
        strlcpy(buf, "未配置", len);
        return;
    }
    if (status->state == WG_STATE_WAITING_TIME) {
        strlcpy(buf, "等待时间同步", len);
        return;
    }
    if (status->state == WG_STATE_CONNECTING) {
        strlcpy(buf, "正在握手", len);
        return;
    }
    if (status->state == WG_STATE_FAILED) {
        snprintf(buf, len, "失败：%s", status->detail[0] ? status->detail : "连接失败");
        return;
    }
    if (!status->peer_up) {
        if (status->keepalive_sec == 0) {
            strlcpy(buf, "未连接 · 心跳关闭", len);
        } else {
            snprintf(buf, len, "未连接 · 心跳 %u秒", (unsigned)status->keepalive_sec);
        }
        return;
    }

    strlcpy(buf, status->detail[0] ? status->detail : "心跳正常", len);
    if (status->keepalive_sec == 0) {
        strlcat(buf, " · 心跳关闭", len);
    } else {
        char interval[32];
        snprintf(interval, sizeof(interval), " · 间隔 %u秒", (unsigned)status->keepalive_sec);
        strlcat(buf, interval, len);
    }
    append_age(buf, len, "· 收到", status->rx_age_s);
    append_age(buf, len, "· 发出", status->tx_age_s);
    append_age(buf, len, "· 握手", status->handshake_age_s);
}
