/**
 * @file wireguard_manager.c
 * @brief Persist one WireGuard peer and keep its tunnel beside the Wi-Fi link.
 *
 * The tunnel is a lwIP netif, not the default route. Packets reach it only
 * when the socket is bound to the tunnel address (SSH servers marked WG).
 * The saved peer address is the other side of the tunnel; the library uses
 * the local address as the interface address.
 */
#include "wireguard_manager.h"

#include "security/password_crypto.h"
#include "time_sync/time_sync_service.h"
#include "wifi_manager.h"

#include "cJSON.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_wireguard.h"
#include "esp_wireguard_server.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include "mbedtls/platform_util.h"
#include "nvs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "wg_mgr";

#define WG_NVS_NAMESPACE "wg_cfg"
#define WG_NVS_KEY       "profile"
#define WG_STORE_MAGIC      0x57473031u
#define WG_STORE_VERSION    2u
#define WG_STORE_VERSION_V1 1u
#define WG_IP_STORE_LEN     16
#define WG_PROFILE_FILE_MAX 8192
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
    uint8_t local_prefix_code;
    uint8_t peer_prefix_code;
    char endpoint[WG_ENDPOINT_LEN];
    char peer_public_key[WG_KEY_LEN];
    char local_ip[WG_IP_STORE_LEN];
    char peer_ip[WG_IP_STORE_LEN];
    char netmask[WG_IP_STORE_LEN];
    password_crypto_blob_t private_key;
} wg_store_v1_t;

typedef struct {
    uint32_t magic;
    uint8_t version;
    uint8_t auto_connect;
    uint16_t port;
    uint16_t keepalive_sec;
    uint8_t local_prefix_code;
    uint8_t peer_prefix_code;
    char endpoint[WG_ENDPOINT_LEN];
    char peer_public_key[WG_KEY_LEN];
    char local_ip[WG_IP_STORE_LEN];
    char peer_ip[WG_IP_STORE_LEN];
    char netmask[WG_IP_STORE_LEN];
    password_crypto_blob_t private_key;
    uint8_t has_psk;
    uint8_t psk_reserved[3];
    password_crypto_blob_t preshared_key;
} wg_store_t;

_Static_assert(sizeof(wg_store_t) > sizeof(wg_store_v1_t), "psk record must be larger than v1");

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
static wg_profile_t s_slots[WG_SLOT_COUNT];
static bool s_slot_ok[WG_SLOT_COUNT];
static int s_active_slot = -1;
static int s_prefer_slot = -1;
static bool s_configured;
static wg_status_t s_status;
static char s_private_key[WG_KEY_LEN];
static char s_preshared_key[WG_KEY_LEN];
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
    s_status.configured = false;
    for (int i = 0; i < WG_SLOT_COUNT; ++i) {
        if (s_slot_ok[i]) {
            s_status.configured = true;
            break;
        }
    }
    s_status.slot = (int8_t)s_active_slot;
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

static unsigned prefix_from_code(uint8_t code)
{
    if (code == 0 || code > 33) {
        return 32;
    }
    return (unsigned)code - 1u;
}

static uint8_t prefix_to_code(unsigned prefix)
{
    if (prefix >= 32) {
        return 0;
    }
    return (uint8_t)(prefix + 1u);
}

static void ipv4_prefix_to_mask(unsigned prefix, char *out, size_t out_len)
{
    uint32_t mask;

    if (prefix > 32) {
        prefix = 32;
    }
    mask = prefix == 0 ? 0u : (0xFFFFFFFFu << (32u - prefix));
    snprintf(out, out_len, "%u.%u.%u.%u",
             (unsigned)((mask >> 24) & 255u),
             (unsigned)((mask >> 16) & 255u),
             (unsigned)((mask >> 8) & 255u),
             (unsigned)(mask & 255u));
}

static void format_ip_prefix(char *dst, size_t dst_len, const char *addr, uint8_t code)
{
    unsigned prefix = prefix_from_code(code);

    if (!dst || dst_len == 0) {
        return;
    }
    dst[0] = '\0';
    if (!addr || addr[0] == '\0') {
        return;
    }
    if (prefix == 32) {
        strlcpy(dst, addr, dst_len);
        return;
    }
    snprintf(dst, dst_len, "%s/%u", addr, prefix);
}

bool wireguard_manager_split_ipv4(const char *text, char *address, size_t address_len, int *prefix)
{
    unsigned a, b, c, d;
    unsigned bits = 32;
    char slash = 0;
    char tail = 0;
    char buf[WG_IP_LEN];
    int matched;

    if (address && address_len > 0) {
        address[0] = '\0';
    }
    if (!copy_text(buf, sizeof(buf), text)) {
        return false;
    }
    matched = sscanf(buf, "%u.%u.%u.%u%c%u%c", &a, &b, &c, &d, &slash, &bits, &tail);
    if (matched == 4) {
        bits = 32;
    } else if (matched != 6 || slash != '/' || bits > 32) {
        return false;
    }
    if (a > 255 || b > 255 || c > 255 || d > 255) {
        return false;
    }
    if (address && address_len > 0 &&
        snprintf(address, address_len, "%u.%u.%u.%u", a, b, c, d) < 0) {
        return false;
    }
    if (prefix) {
        *prefix = (int)bits;
    }
    return true;
}

bool wireguard_manager_valid_ipv4(const char *text)
{
    return wireguard_manager_split_ipv4(text, NULL, 0, NULL);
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
    if (profile->preshared_key[0] != '\0' &&
        !wireguard_manager_valid_key(profile->preshared_key)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!wireguard_manager_valid_ipv4(profile->local_ip) ||
        !wireguard_manager_valid_ipv4(profile->peer_ip)) {
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

static void make_aad(uint32_t magic, uint8_t version, const char *endpoint, uint8_t *aad, size_t *aad_len)
{
    size_t off = 0;
    memcpy(aad + off, &magic, sizeof(magic));
    off += sizeof(magic);
    memcpy(aad + off, &version, sizeof(version));
    off += sizeof(version);
    memcpy(aad + off, endpoint, WG_ENDPOINT_LEN);
    off += WG_ENDPOINT_LEN;
    *aad_len = off;
}

static void fill_profile_common(wg_profile_t *out,
                                const char *endpoint,
                                uint16_t port,
                                const char *peer_public_key,
                                const uint8_t *private_key,
                                const char *local_ip,
                                const char *peer_ip,
                                uint16_t keepalive_sec,
                                uint8_t auto_connect)
{
    memset(out, 0, sizeof(*out));
    strlcpy(out->endpoint, endpoint, sizeof(out->endpoint));
    out->port = port ? port : 51820;
    strlcpy(out->peer_public_key, peer_public_key, sizeof(out->peer_public_key));
    strlcpy(out->private_key, (const char *)private_key, sizeof(out->private_key));
    strlcpy(out->local_ip, local_ip, sizeof(out->local_ip));
    strlcpy(out->peer_ip, peer_ip, sizeof(out->peer_ip));
    out->keepalive_sec = keepalive_sec;
    out->auto_connect = auto_connect != 0;
}

static bool wg_slot_index_ok(int slot)
{
    return slot >= 0 && slot < WG_SLOT_COUNT;
}

static void wg_slot_key(int slot, char *out, size_t out_len)
{
    snprintf(out, out_len, "wg%d", slot);
}

static bool any_wg_slot(void)
{
    for (int i = 0; i < WG_SLOT_COUNT; ++i) {
        if (s_slot_ok[i]) {
            return true;
        }
    }
    return false;
}

static esp_err_t store_profile_key(const wg_profile_t *profile, const char *nvs_key)
{
    wg_store_t store;
    uint8_t plain[PASSWORD_CRYPTO_MAX_DATA_LEN];
    uint8_t aad[sizeof(uint32_t) + sizeof(uint8_t) + WG_ENDPOINT_LEN + 4];
    size_t aad_len = 0;
    nvs_handle_t handle;
    esp_err_t err;

    char local_addr[WG_IP_STORE_LEN];
    char peer_addr[WG_IP_STORE_LEN];
    int local_prefix = 32;
    int peer_prefix = 32;

    if (!wireguard_manager_split_ipv4(profile->local_ip, local_addr, sizeof(local_addr), &local_prefix) ||
        !wireguard_manager_split_ipv4(profile->peer_ip, peer_addr, sizeof(peer_addr), &peer_prefix)) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(&store, 0, sizeof(store));
    store.magic = WG_STORE_MAGIC;
    store.version = WG_STORE_VERSION;
    store.auto_connect = profile->auto_connect ? 1 : 0;
    store.port = profile->port;
    store.keepalive_sec = profile->keepalive_sec;
    store.local_prefix_code = prefix_to_code((unsigned)local_prefix);
    store.peer_prefix_code = prefix_to_code((unsigned)peer_prefix);
    strlcpy(store.endpoint, profile->endpoint, sizeof(store.endpoint));
    strlcpy(store.peer_public_key, profile->peer_public_key, sizeof(store.peer_public_key));
    strlcpy(store.local_ip, local_addr, sizeof(store.local_ip));
    strlcpy(store.peer_ip, peer_addr, sizeof(store.peer_ip));
    ipv4_prefix_to_mask((unsigned)local_prefix, store.netmask, sizeof(store.netmask));

    memset(plain, 0, sizeof(plain));
    strlcpy((char *)plain, profile->private_key, sizeof(plain));
    make_aad(store.magic, store.version, store.endpoint, aad, &aad_len);
    err = password_crypto_encrypt(plain, sizeof(plain), aad, aad_len, &store.private_key);
    if (err == ESP_OK && profile->preshared_key[0] != '\0') {
        memset(plain, 0, sizeof(plain));
        strlcpy((char *)plain, profile->preshared_key, sizeof(plain));
        memcpy(aad + aad_len, "psk", 3);
        aad_len += 3;
        err = password_crypto_encrypt(plain, sizeof(plain), aad, aad_len, &store.preshared_key);
        store.has_psk = 1;
    }
    memset(plain, 0, sizeof(plain));
    if (err != ESP_OK) {
        memset(&store, 0, sizeof(store));
        return err;
    }

    err = nvs_open(WG_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        memset(&store, 0, sizeof(store));
        return err;
    }
    err = nvs_set_blob(handle, nvs_key, &store, sizeof(store));
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    memset(&store, 0, sizeof(store));
    return err;
}

static esp_err_t load_profile_key(wg_profile_t *out, const char *nvs_key)
{
    wg_store_t store;
    uint8_t plain[PASSWORD_CRYPTO_MAX_DATA_LEN];
    uint8_t psk_plain[PASSWORD_CRYPTO_MAX_DATA_LEN];
    uint8_t aad[sizeof(uint32_t) + sizeof(uint8_t) + WG_ENDPOINT_LEN + 4];
    size_t aad_len = 0;
    nvs_handle_t handle;
    size_t blob_len = 0;
    esp_err_t err;

    err = nvs_open(WG_NVS_NAMESPACE, NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_ERR_NOT_FOUND;
    }
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_get_blob(handle, nvs_key, NULL, &blob_len);
    if (err != ESP_OK) {
        nvs_close(handle);
        return err == ESP_ERR_NVS_NOT_FOUND ? ESP_ERR_NOT_FOUND : err;
    }
    if (blob_len != sizeof(wg_store_v1_t) && blob_len != sizeof(wg_store_t)) {
        nvs_close(handle);
        return ESP_ERR_INVALID_VERSION;
    }
    memset(&store, 0, sizeof(store));
    err = nvs_get_blob(handle, nvs_key, &store, &blob_len);
    nvs_close(handle);
    if (err != ESP_OK) {
        return err;
    }
    if (store.magic != WG_STORE_MAGIC ||
        (store.version != WG_STORE_VERSION && store.version != WG_STORE_VERSION_V1)) {
        memset(&store, 0, sizeof(store));
        return ESP_ERR_INVALID_VERSION;
    }
    if (store.version == WG_STORE_VERSION_V1 && blob_len != sizeof(wg_store_v1_t)) {
        memset(&store, 0, sizeof(store));
        return ESP_ERR_INVALID_VERSION;
    }
    if (store.version == WG_STORE_VERSION && blob_len != sizeof(wg_store_t)) {
        memset(&store, 0, sizeof(store));
        return ESP_ERR_INVALID_VERSION;
    }

    make_aad(store.magic, store.version, store.endpoint, aad, &aad_len);
    err = password_crypto_decrypt(&store.private_key, aad, aad_len, plain, sizeof(plain));
    if (err != ESP_OK) {
        memset(&store, 0, sizeof(store));
        memset(plain, 0, sizeof(plain));
        return err;
    }

    fill_profile_common(out,
                        store.endpoint,
                        store.port,
                        store.peer_public_key,
                        plain,
                        store.local_ip,
                        store.peer_ip,
                        store.keepalive_sec,
                        store.auto_connect);
    format_ip_prefix(out->local_ip, sizeof(out->local_ip), store.local_ip, store.local_prefix_code);
    format_ip_prefix(out->peer_ip, sizeof(out->peer_ip), store.peer_ip, store.peer_prefix_code);
    memset(plain, 0, sizeof(plain));

    if (store.version == WG_STORE_VERSION && store.has_psk) {
        memcpy(aad + aad_len, "psk", 3);
        aad_len += 3;
        err = password_crypto_decrypt(&store.preshared_key, aad, aad_len, psk_plain, sizeof(psk_plain));
        if (err != ESP_OK) {
            memset(out, 0, sizeof(*out));
            memset(&store, 0, sizeof(store));
            memset(psk_plain, 0, sizeof(psk_plain));
            return err;
        }
        strlcpy(out->preshared_key, (const char *)psk_plain, sizeof(out->preshared_key));
        memset(psk_plain, 0, sizeof(psk_plain));
    }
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
    memset(s_preshared_key, 0, sizeof(s_preshared_key));
    memset(s_public_key, 0, sizeof(s_public_key));
}

static void apply_runtime_config(void)
{
    memset(&s_wg_config, 0, sizeof(s_wg_config));
    s_wg_config.private_key = s_private_key;
    s_wg_config.listen_port = 0;
    s_wg_config.public_key = s_public_key;
    s_wg_config.preshared_key = s_preshared_key[0] ? s_preshared_key : NULL;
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
    strlcpy(s_preshared_key, s_profile.preshared_key, sizeof(s_preshared_key));
    strlcpy(s_public_key, s_profile.peer_public_key, sizeof(s_public_key));
    strlcpy(s_endpoint, s_profile.endpoint, sizeof(s_endpoint));
    {
        int local_prefix = 32;
        if (!wireguard_manager_split_ipv4(s_profile.local_ip, s_local_ip, sizeof(s_local_ip), &local_prefix)) {
            memset(s_private_key, 0, sizeof(s_private_key));
            memset(s_preshared_key, 0, sizeof(s_preshared_key));
            xSemaphoreGive(s_lock);
            return ESP_ERR_INVALID_ARG;
        }
        ipv4_prefix_to_mask((unsigned)local_prefix, s_netmask, sizeof(s_netmask));
    }
    s_port = s_profile.port;
    s_keepalive = s_profile.keepalive_sec;
    xSemaphoreGive(s_lock);

    while (!time_sync_service_system_time_is_valid() && waited < WG_TIME_WAIT_SEC) {
        if (s_cancel) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            status_set_locked(WG_STATE_IDLE, "已断开");
            memset(s_private_key, 0, sizeof(s_private_key));
            memset(s_preshared_key, 0, sizeof(s_preshared_key));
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
        memset(s_preshared_key, 0, sizeof(s_preshared_key));
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    if (s_cancel) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        status_set_locked(WG_STATE_IDLE, "已断开");
        memset(s_private_key, 0, sizeof(s_private_key));
        memset(s_preshared_key, 0, sizeof(s_preshared_key));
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
            status_set_locked(any_wg_slot() ? WG_STATE_IDLE : WG_STATE_UNCONFIGURED, "已断开");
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

static void load_all_slots_locked(void)
{
    char key[8];
    wg_profile_t loaded;

    for (int i = 0; i < WG_SLOT_COUNT; ++i) {
        wg_slot_key(i, key, sizeof(key));
        memset(&loaded, 0, sizeof(loaded));
        if (load_profile_key(&loaded, key) == ESP_OK) {
            s_slots[i] = loaded;
            s_slot_ok[i] = true;
        } else {
            memset(&s_slots[i], 0, sizeof(s_slots[i]));
            s_slot_ok[i] = false;
        }
    }
    memset(&loaded, 0, sizeof(loaded));
    if (!s_slot_ok[0] && load_profile_key(&loaded, WG_NVS_KEY) == ESP_OK) {
        char migrated[8];
        s_slots[0] = loaded;
        s_slot_ok[0] = true;
        wg_slot_key(0, migrated, sizeof(migrated));
        (void)store_profile_key(&loaded, migrated);
    }
    memset(&loaded, 0, sizeof(loaded));
}

esp_err_t wireguard_manager_init(void)
{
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
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memset(&s_status, 0, sizeof(s_status));
    s_status.rx_age_s = WG_AGE_NEVER;
    s_status.tx_age_s = WG_AGE_NEVER;
    s_status.handshake_age_s = WG_AGE_NEVER;
    s_active_slot = -1;
    s_prefer_slot = -1;
    load_all_slots_locked();
    s_configured = false;
    for (int i = 0; i < WG_SLOT_COUNT; ++i) {
        if (s_slot_ok[i] && s_slots[i].auto_connect) {
            s_prefer_slot = i;
            s_active_slot = i;
            s_profile = s_slots[i];
            s_configured = true;
            break;
        }
    }
    status_set_locked(any_wg_slot() ? WG_STATE_IDLE : WG_STATE_UNCONFIGURED,
                      any_wg_slot() ? "已保存" : "未配置");
    xSemaphoreGive(s_lock);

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
    if (s_user_stopped) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int slot = s_prefer_slot;
    if (!wg_slot_index_ok(slot) || !s_slot_ok[slot]) {
        slot = -1;
        for (int i = 0; i < WG_SLOT_COUNT; ++i) {
            if (s_slot_ok[i] && s_slots[i].auto_connect) {
                slot = i;
                break;
            }
        }
    }
    if (wg_slot_index_ok(slot) && s_slot_ok[slot]) {
        s_active_slot = slot;
        s_prefer_slot = slot;
        s_profile = s_slots[slot];
        s_configured = true;
    } else {
        slot = -1;
    }
    xSemaphoreGive(s_lock);
    if (slot >= 0) {
        enqueue(WG_CMD_CONNECT);
    }
}

int wireguard_manager_slot_count(void)
{
    return WG_SLOT_COUNT;
}

bool wireguard_manager_slot_configured(int slot)
{
    bool ok = false;

    if (!wg_slot_index_ok(slot) || !s_lock) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    ok = s_slot_ok[slot];
    xSemaphoreGive(s_lock);
    return ok;
}

esp_err_t wireguard_manager_get_slot(int slot, wg_profile_t *out)
{
    if (!out || !wg_slot_index_ok(slot)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_lock) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_slot_ok[slot]) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_FOUND;
    }
    *out = s_slots[slot];
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

int wireguard_manager_active_slot(void)
{
    int slot = -1;

    if (!s_lock) {
        return -1;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    slot = s_active_slot;
    xSemaphoreGive(s_lock);
    return slot;
}

esp_err_t wireguard_manager_get_profile(wg_profile_t *out)
{
    return wireguard_manager_get_slot(0, out);
}

static esp_err_t normalize_profile(const wg_profile_t *profile, wg_profile_t *clean, bool connect)
{
    memset(clean, 0, sizeof(*clean));
    copy_text(clean->endpoint, sizeof(clean->endpoint), profile->endpoint);
    clean->port = profile->port ? profile->port : 51820;
    copy_text(clean->peer_public_key, sizeof(clean->peer_public_key), profile->peer_public_key);
    copy_text(clean->private_key, sizeof(clean->private_key), profile->private_key);
    copy_text(clean->preshared_key, sizeof(clean->preshared_key), profile->preshared_key);
    copy_text(clean->local_ip, sizeof(clean->local_ip), profile->local_ip);
    copy_text(clean->peer_ip, sizeof(clean->peer_ip), profile->peer_ip);
    clean->keepalive_sec = profile->keepalive_sec;
    clean->auto_connect = connect ? true : profile->auto_connect;
    return validate_profile(clean);
}

esp_err_t wireguard_manager_save_slot(int slot, const wg_profile_t *profile, bool connect)
{
    wg_profile_t clean;
    char key[8];
    esp_err_t err;

    if (!profile || !s_started || !wg_slot_index_ok(slot)) {
        return ESP_ERR_INVALID_STATE;
    }
    err = normalize_profile(profile, &clean, connect);
    if (err != ESP_OK) {
        return err;
    }
    wg_slot_key(slot, key, sizeof(key));
    err = store_profile_key(&clean, key);
    if (err != ESP_OK) {
        memset(&clean, 0, sizeof(clean));
        return err;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_slots[slot] = clean;
    s_slot_ok[slot] = true;
    if (connect || slot == s_active_slot) {
        s_profile = clean;
        s_configured = true;
    }
    if (connect) {
        s_active_slot = slot;
        s_prefer_slot = slot;
        s_user_stopped = false;
        s_cancel = false;
    }
    if (!s_session_open) {
        status_set_locked(WG_STATE_IDLE, "已保存");
    }
    xSemaphoreGive(s_lock);
    memset(&clean, 0, sizeof(clean));
    if (connect) {
        enqueue(WG_CMD_CONNECT);
    }
    return ESP_OK;
}

esp_err_t wireguard_manager_connect_slot(int slot)
{
    if (!s_started || !wg_slot_index_ok(slot)) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_slot_ok[slot]) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_FOUND;
    }
    s_profile = s_slots[slot];
    s_configured = true;
    s_active_slot = slot;
    s_prefer_slot = slot;
    s_user_stopped = false;
    s_cancel = false;
    xSemaphoreGive(s_lock);
    enqueue(WG_CMD_CONNECT);
    return ESP_OK;
}

esp_err_t wireguard_manager_save(const wg_profile_t *profile, bool connect)
{
    return wireguard_manager_save_slot(0, profile, connect);
}

esp_err_t wireguard_manager_save_and_connect(const wg_profile_t *profile)
{
    return wireguard_manager_save(profile, true);
}

esp_err_t wireguard_manager_reload(void)
{
    if (!s_started) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    load_all_slots_locked();
    if (wg_slot_index_ok(s_active_slot) && s_slot_ok[s_active_slot]) {
        s_profile = s_slots[s_active_slot];
        s_configured = true;
    } else {
        memset(&s_profile, 0, sizeof(s_profile));
        s_configured = false;
        s_active_slot = -1;
    }
    if (!wg_slot_index_ok(s_prefer_slot) || !s_slot_ok[s_prefer_slot]) {
        s_prefer_slot = -1;
        for (int i = 0; i < WG_SLOT_COUNT; ++i) {
            if (s_slot_ok[i] && s_slots[i].auto_connect) {
                s_prefer_slot = i;
                break;
            }
        }
    }
    if (!s_session_open) {
        status_set_locked(any_wg_slot() ? WG_STATE_IDLE : WG_STATE_UNCONFIGURED,
                          any_wg_slot() ? "已保存" : "未配置");
    }
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t wireguard_manager_generate_preshared_key(char *out, size_t out_len)
{
    uint8_t raw[32];
    size_t written = 0;
    int rc;

    if (!out || out_len < 45) {
        return ESP_ERR_INVALID_SIZE;
    }
    esp_fill_random(raw, sizeof(raw));
    rc = mbedtls_base64_encode((unsigned char *)out, out_len, &written, raw, sizeof(raw));
    mbedtls_platform_zeroize(raw, sizeof(raw));
    if (rc != 0 || written != 44) {
        memset(out, 0, out_len);
        return ESP_FAIL;
    }
    out[written] = '\0';
    return ESP_OK;
}

static void set_file_message(char *message, size_t message_len, const char *text)
{
    if (!message || message_len == 0) {
        return;
    }
    strlcpy(message, text ? text : "", message_len);
}

static bool profile_path_ok(const char *path)
{
    if (!path || path[0] != '/' || strstr(path, "..") != NULL) {
        return false;
    }
    return strncmp(path, "/sdcard/", 8) == 0 || strncmp(path, "/usb0/", 6) == 0;
}

esp_err_t wireguard_manager_export_profile(const wg_profile_t *profile,
                                           const char *path,
                                           char *message,
                                           size_t message_len)
{
    wg_profile_t clean;
    cJSON *root = NULL;
    char *text = NULL;
    FILE *file = NULL;
    size_t len;
    esp_err_t err;

    if (!profile_path_ok(path)) {
        set_file_message(message, message_len, "导出路径无效");
        return ESP_ERR_INVALID_ARG;
    }
    err = normalize_profile(profile, &clean, false);
    if (err != ESP_OK) {
        set_file_message(message, message_len, "请先填好服务器、密钥和双方 IP");
        return err;
    }

    root = cJSON_CreateObject();
    if (!root) {
        err = ESP_ERR_NO_MEM;
        goto done;
    }
    cJSON_AddStringToObject(root, "kind", "tab5-wireguard");
    cJSON_AddNumberToObject(root, "schema", 1);
    cJSON_AddStringToObject(root, "endpoint", clean.endpoint);
    cJSON_AddNumberToObject(root, "port", clean.port);
    cJSON_AddStringToObject(root, "peer_public_key", clean.peer_public_key);
    cJSON_AddStringToObject(root, "private_key", clean.private_key);
    cJSON_AddStringToObject(root, "preshared_key", clean.preshared_key);
    cJSON_AddStringToObject(root, "local_ip", clean.local_ip);
    cJSON_AddStringToObject(root, "peer_ip", clean.peer_ip);
    cJSON_AddNumberToObject(root, "keepalive_sec", clean.keepalive_sec);
    text = cJSON_PrintUnformatted(root);
    if (!text) {
        err = ESP_ERR_NO_MEM;
        goto done;
    }
    file = fopen(path, "wb");
    if (!file) {
        set_file_message(message, message_len, "写入失败，请确认 TF 卡或 U 盘已挂载");
        err = ESP_FAIL;
        goto done;
    }
    len = strlen(text);
    {
        size_t wrote = fwrite(text, 1, len, file);
        int closed = fclose(file);
        file = NULL;
        if (wrote != len || closed != 0) {
            set_file_message(message, message_len, "写入配置文件失败");
            err = ESP_FAIL;
            goto done;
        }
    }
    set_file_message(message, message_len, "已导出。文件含私钥，请妥善保管");
    err = ESP_OK;

done:
    if (file) {
        fclose(file);
    }
    if (text) {
        mbedtls_platform_zeroize(text, strlen(text));
        free(text);
    }
    if (root) {
        cJSON_Delete(root);
    }
    memset(&clean, 0, sizeof(clean));
    if (err == ESP_ERR_NO_MEM) {
        set_file_message(message, message_len, "内存不足");
    }
    return err;
}

esp_err_t wireguard_manager_import_file(const char *path, int slot, char *message, size_t message_len)
{
    FILE *file = NULL;
    char *text = NULL;
    long size;
    cJSON *root = NULL;
    cJSON *kind;
    wg_profile_t profile;
    wg_profile_t existing;
    esp_err_t err;

    if (!profile_path_ok(path)) {
        set_file_message(message, message_len, "导入路径无效");
        return ESP_ERR_INVALID_ARG;
    }
    file = fopen(path, "rb");
    if (!file) {
        set_file_message(message, message_len, "读取失败，请确认文件和存储设备");
        return ESP_FAIL;
    }
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        set_file_message(message, message_len, "读取配置文件失败");
        return ESP_FAIL;
    }
    size = ftell(file);
    if (size <= 0 || size > WG_PROFILE_FILE_MAX) {
        fclose(file);
        set_file_message(message, message_len, "配置文件为空或过大");
        return ESP_ERR_INVALID_SIZE;
    }
    if (fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        set_file_message(message, message_len, "读取配置文件失败");
        return ESP_FAIL;
    }
    text = calloc(1, (size_t)size + 1);
    if (!text) {
        fclose(file);
        set_file_message(message, message_len, "内存不足");
        return ESP_ERR_NO_MEM;
    }
    if (fread(text, 1, (size_t)size, file) != (size_t)size) {
        fclose(file);
        free(text);
        set_file_message(message, message_len, "读取配置文件失败");
        return ESP_FAIL;
    }
    fclose(file);

    root = cJSON_Parse(text);
    mbedtls_platform_zeroize(text, (size_t)size);
    free(text);
    if (!root) {
        set_file_message(message, message_len, "这不是有效的 WireGuard JSON");
        return ESP_ERR_INVALID_RESPONSE;
    }
    kind = cJSON_GetObjectItemCaseSensitive(root, "kind");
    if (!cJSON_IsString(kind) || !kind->valuestring || strcmp(kind->valuestring, "tab5-wireguard") != 0) {
        cJSON_Delete(root);
        set_file_message(message, message_len, "这不是本机的 WireGuard 配置");
        return ESP_ERR_INVALID_RESPONSE;
    }

    memset(&profile, 0, sizeof(profile));
    copy_text(profile.endpoint, sizeof(profile.endpoint), cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "endpoint")));
    {
        const cJSON *port_item = cJSON_GetObjectItemCaseSensitive(root, "port");
        const cJSON *keep_item = cJSON_GetObjectItemCaseSensitive(root, "keepalive_sec");
        profile.port = cJSON_IsNumber(port_item) ? (uint16_t)port_item->valuedouble : 51820;
        profile.keepalive_sec = cJSON_IsNumber(keep_item) ? (uint16_t)keep_item->valuedouble : 25;
    }
    copy_text(profile.peer_public_key, sizeof(profile.peer_public_key),
              cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "peer_public_key")));
    copy_text(profile.private_key, sizeof(profile.private_key),
              cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "private_key")));
    copy_text(profile.preshared_key, sizeof(profile.preshared_key),
              cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "preshared_key")));
    copy_text(profile.local_ip, sizeof(profile.local_ip),
              cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "local_ip")));
    copy_text(profile.peer_ip, sizeof(profile.peer_ip),
              cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "peer_ip")));
    cJSON_Delete(root);

    if (!wg_slot_index_ok(slot)) {
        set_file_message(message, message_len, "导入路径无效");
        return ESP_ERR_INVALID_ARG;
    }
    if (wireguard_manager_get_slot(slot, &existing) == ESP_OK) {
        profile.auto_connect = existing.auto_connect;
        memset(&existing, 0, sizeof(existing));
    }
    if (wireguard_manager_active_slot() == slot) {
        (void)wireguard_manager_disconnect();
    }
    err = wireguard_manager_save_slot(slot, &profile, false);
    memset(&profile, 0, sizeof(profile));
    if (err != ESP_OK) {
        set_file_message(message, message_len, "配置内容不完整或密钥无效");
        return err;
    }
    set_file_message(message, message_len, "已导入。重新连接后才会使用这份配置");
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
        char key[8];
        esp_err_t erased = nvs_erase_key(handle, WG_NVS_KEY);
        if (erased != ESP_OK && erased != ESP_ERR_NVS_NOT_FOUND) {
            err = erased;
        }
        for (int i = 0; i < WG_SLOT_COUNT && err == ESP_OK; ++i) {
            wg_slot_key(i, key, sizeof(key));
            erased = nvs_erase_key(handle, key);
            if (erased != ESP_OK && erased != ESP_ERR_NVS_NOT_FOUND) {
                err = erased;
            }
        }
        if (err == ESP_OK) {
            err = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memset(&s_profile, 0, sizeof(s_profile));
    memset(s_slots, 0, sizeof(s_slots));
    memset(s_slot_ok, 0, sizeof(s_slot_ok));
    s_configured = false;
    s_active_slot = -1;
    s_prefer_slot = -1;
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
        out->slot = -1;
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
