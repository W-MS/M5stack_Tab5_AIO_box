#include "cJSON.h"
#include "mbedtls/platform_util.h"
#include "ai/ai_chat.h"
#include "storage/server_config.h"
#include "ui/ui_server_list.h"
#include "wireguard_manager.h"

#define WEBFM_CONFIG_BODY_LIMIT 16384

static void webfm_zeroize(void *ptr, size_t len)
{
    if (ptr && len > 0) {
        mbedtls_platform_zeroize(ptr, len);
    }
}

static void webfm_zeroize_json(cJSON *node)
{
    if (!node) {
        return;
    }
    if (node->valuestring) {
        mbedtls_platform_zeroize(node->valuestring, strlen(node->valuestring));
    }
    if (node->string) {
        mbedtls_platform_zeroize(node->string, strlen(node->string));
    }
    webfm_zeroize_json(node->child);
    webfm_zeroize_json(node->next);
}

static void webfm_refresh_home_async(void *arg)
{
    (void)arg;
    ui_server_list_refresh();
}

static void webfm_request_home_refresh(void)
{
    if (lv_async_call(webfm_refresh_home_async, NULL) != LV_RESULT_OK) {
        ESP_LOGW(TAG, "home refresh skipped");
    }
}

static bool webfm_copy_limited(char *dst, size_t dst_len, const char *src)
{
    size_t len;

    if (!dst || dst_len == 0) {
        return false;
    }
    if (!src) {
        src = "";
    }
    len = strlen(src);
    if (len >= dst_len) {
        dst[0] = '\0';
        return false;
    }
    memcpy(dst, src, len + 1);
    return true;
}

static const cJSON *webfm_json_item(const cJSON *obj, const char *key)
{
    if (!cJSON_IsObject(obj) || !key) {
        return NULL;
    }
    return cJSON_GetObjectItemCaseSensitive(obj, key);
}

static bool webfm_json_copy(const cJSON *obj, const char *key, char *dst, size_t dst_len)
{
    const cJSON *item = webfm_json_item(obj, key);

    if (!item || cJSON_IsNull(item)) {
        dst[0] = '\0';
        return true;
    }
    if (!cJSON_IsString(item)) {
        return false;
    }
    return webfm_copy_limited(dst, dst_len, item->valuestring);
}

static bool webfm_json_int(const cJSON *obj, const char *key, int *out, bool *present)
{
    const cJSON *item = webfm_json_item(obj, key);
    double value;

    if (present) {
        *present = false;
    }
    if (!item) {
        return true;
    }
    if (!cJSON_IsNumber(item)) {
        return false;
    }
    value = item->valuedouble;
    if (value < -2147483648.0 || value > 2147483647.0 || value != (double)(int)value) {
        return false;
    }
    *out = (int)value;
    if (present) {
        *present = true;
    }
    return true;
}

static bool webfm_json_bool(const cJSON *obj, const char *key, bool fallback)
{
    const cJSON *item = webfm_json_item(obj, key);

    if (cJSON_IsBool(item)) {
        return cJSON_IsTrue(item);
    }
    return fallback;
}

static const char *webfm_wg_state_name(wg_state_t state)
{
    switch (state) {
    case WG_STATE_IDLE:
        return "idle";
    case WG_STATE_WAITING_TIME:
        return "waiting_time";
    case WG_STATE_CONNECTING:
        return "connecting";
    case WG_STATE_UP:
        return "up";
    case WG_STATE_FAILED:
        return "failed";
    case WG_STATE_UNCONFIGURED:
    default:
        return "unconfigured";
    }
}

static const char *webfm_config_err_code(esp_err_t err)
{
    switch (err) {
    case ESP_ERR_INVALID_ARG:
    case ESP_ERR_INVALID_SIZE:
        return "invalid";
    case ESP_ERR_NOT_FOUND:
        return "not_found";
    case ESP_ERR_NO_MEM:
        return "full";
    default:
        return "failed";
    }
}

static esp_err_t webfm_config_reply(httpd_req_t *req, int status, const char *code)
{
    char status_text[40];
    char body[64];
    const char *phrase = "Error";

    if (!code || code[0] == '\0' ||
        strspn(code, "abcdefghijklmnopqrstuvwxyz_") != strlen(code) ||
        strlen(code) > 32) {
        code = "failed";
    }
    switch (status) {
    case 400:
        phrase = "Bad Request";
        break;
    case 404:
        phrase = "Not Found";
        break;
    case 413:
        phrase = "Payload Too Large";
        break;
    case 500:
        phrase = "Internal Server Error";
        break;
    default:
        break;
    }
    snprintf(status_text, sizeof(status_text), "%d %s", status, phrase);
    snprintf(body, sizeof(body), "{\"ok\":false,\"error\":\"%s\"}", code);
    httpd_resp_set_status(req, status_text);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, body);
}

static esp_err_t webfm_config_ok(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t webfm_config_send_json(httpd_req_t *req, cJSON *root)
{
    char *text;
    esp_err_t err;

    if (!root) {
        return webfm_config_reply(req, 500, "failed");
    }
    text = cJSON_PrintUnformatted(root);
    if (!text) {
        webfm_zeroize_json(root);
        cJSON_Delete(root);
        return webfm_config_reply(req, 500, "failed");
    }
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    err = httpd_resp_sendstr(req, text);
    webfm_zeroize(text, strlen(text));
    free(text);
    webfm_zeroize_json(root);
    cJSON_Delete(root);
    return err;
}

static cJSON *webfm_config_snapshot(void)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *wg = cJSON_CreateObject();
    cJSON *wifi = cJSON_CreateArray();
    cJSON *servers = cJSON_CreateArray();
    wg_profile_t profile;
    wg_status_t status;
    wifi_saved_network_t *nets = NULL;
    server_entry_t *entry = NULL;
    bool configured;
    size_t count;
    size_t i;
    int server_count;

    if (!root || !wg || !wifi || !servers) {
        cJSON_Delete(root);
        cJSON_Delete(wg);
        cJSON_Delete(wifi);
        cJSON_Delete(servers);
        return NULL;
    }
    cJSON_AddItemToObject(root, "wg", wg);
    cJSON_AddItemToObject(root, "wifi", wifi);
    cJSON_AddItemToObject(root, "servers", servers);

    memset(&profile, 0, sizeof(profile));
    memset(&status, 0, sizeof(status));
    wireguard_manager_get_status(&status);
    configured = status.configured;
    cJSON_AddBoolToObject(wg, "configured", configured);
    cJSON_AddStringToObject(wg, "state", webfm_wg_state_name(status.state));
    cJSON_AddBoolToObject(wg, "peer_up", status.peer_up && status.slot >= 0);
    cJSON_AddNumberToObject(wg, "active_slot", status.slot);
    cJSON_AddStringToObject(wg, "runtime_ip", status.slot >= 0 ? status.local_ip : "");
    cJSON_AddNumberToObject(wg, "handshake_age_s", status.handshake_age_s);
    cJSON_AddNumberToObject(wg, "rx_age_s", status.rx_age_s);
    cJSON_AddNumberToObject(wg, "tx_age_s", status.tx_age_s);
    {
        cJSON *slots = cJSON_CreateArray();
        if (!slots) {
            webfm_zeroize_json(root);
            cJSON_Delete(root);
            return NULL;
        }
        cJSON_AddItemToObject(wg, "slots", slots);
        for (i = 0; i < WG_SLOT_COUNT; ++i) {
            cJSON *item = cJSON_CreateObject();
            if (!item) {
                webfm_zeroize(&profile, sizeof(profile));
                webfm_zeroize_json(root);
                cJSON_Delete(root);
                return NULL;
            }
            if (wireguard_manager_get_slot((int)i, &profile) == ESP_OK) {
                cJSON_AddBoolToObject(item, "configured", true);
                cJSON_AddStringToObject(item, "endpoint", profile.endpoint);
                cJSON_AddNumberToObject(item, "port", profile.port ? profile.port : 51820);
                cJSON_AddStringToObject(item, "peer_public_key", profile.peer_public_key);
                cJSON_AddStringToObject(item, "private_key", profile.private_key);
                cJSON_AddStringToObject(item, "preshared_key", profile.preshared_key);
                cJSON_AddStringToObject(item, "local_ip", profile.local_ip);
                cJSON_AddStringToObject(item, "peer_ip", profile.peer_ip);
                cJSON_AddNumberToObject(item, "keepalive_sec", profile.keepalive_sec);
                cJSON_AddBoolToObject(item, "auto_connect", profile.auto_connect);
            } else {
                cJSON_AddBoolToObject(item, "configured", false);
                cJSON_AddStringToObject(item, "endpoint", "");
                cJSON_AddNumberToObject(item, "port", 51820);
                cJSON_AddStringToObject(item, "peer_public_key", "");
                cJSON_AddStringToObject(item, "private_key", "");
                cJSON_AddStringToObject(item, "preshared_key", "");
                cJSON_AddStringToObject(item, "local_ip", "");
                cJSON_AddStringToObject(item, "peer_ip", "");
                cJSON_AddNumberToObject(item, "keepalive_sec", 25);
                cJSON_AddBoolToObject(item, "auto_connect", false);
            }
            cJSON_AddItemToArray(slots, item);
            webfm_zeroize(&profile, sizeof(profile));
        }
    }
    {
        ai_settings_t ai_settings;
        cJSON *ai = cJSON_CreateObject();
        memset(&ai_settings, 0, sizeof(ai_settings));
        if (!ai || ai_chat_get_settings(&ai_settings) != ESP_OK) {
            mbedtls_platform_zeroize(&ai_settings, sizeof(ai_settings));
            cJSON_Delete(ai);
            webfm_zeroize_json(root);
            cJSON_Delete(root);
            return NULL;
        }
        cJSON_AddStringToObject(ai, "endpoint", ai_settings.endpoint);
        cJSON_AddStringToObject(ai, "model", ai_settings.model);
        cJSON_AddStringToObject(ai, "api_key", ai_settings.api_key);
        cJSON_AddItemToObject(root, "ai", ai);
        mbedtls_platform_zeroize(&ai_settings, sizeof(ai_settings));
    }

    nets = calloc(WIFI_MAX_SAVED_NETWORKS, sizeof(*nets));
    if (!nets) {
        webfm_zeroize_json(root);
        cJSON_Delete(root);
        return NULL;
    }
    count = wifi_manager_get_saved_networks(nets, WIFI_MAX_SAVED_NETWORKS);
    for (i = 0; i < count; ++i) {
        cJSON *item = cJSON_CreateObject();
        if (!item) {
            webfm_zeroize(nets, WIFI_MAX_SAVED_NETWORKS * sizeof(*nets));
            free(nets);
            webfm_zeroize_json(root);
            cJSON_Delete(root);
            return NULL;
        }
        cJSON_AddStringToObject(item, "ssid", nets[i].ssid);
        cJSON_AddStringToObject(item, "password", nets[i].password);
        cJSON_AddItemToArray(wifi, item);
    }
    webfm_zeroize(nets, WIFI_MAX_SAVED_NETWORKS * sizeof(*nets));
    free(nets);

    entry = calloc(1, sizeof(*entry));
    if (!entry) {
        webfm_zeroize_json(root);
        cJSON_Delete(root);
        return NULL;
    }
    server_count = server_config_count();
    for (i = 0; i < (size_t)server_count && i < MAX_SERVERS; ++i) {
        cJSON *item = cJSON_CreateObject();
        bool password_ok = server_config_load((int)i, entry) == ESP_OK;
        bool broken = false;

        if (!item) {
            webfm_zeroize(entry, sizeof(*entry));
            free(entry);
            webfm_zeroize_json(root);
            cJSON_Delete(root);
            return NULL;
        }
        if (!password_ok) {
            webfm_zeroize(entry, sizeof(*entry));
            broken = server_config_load_public((int)i, entry) != ESP_OK;
            entry->password[0] = '\0';
        }
        cJSON_AddNumberToObject(item, "index", (double)i);
        cJSON_AddBoolToObject(item, "broken", broken);
        cJSON_AddBoolToObject(item, "password_ok", password_ok);
        cJSON_AddStringToObject(item, "name", entry->name);
        cJSON_AddStringToObject(item, "host", entry->host);
        cJSON_AddNumberToObject(item, "port", entry->port ? entry->port : 22);
        cJSON_AddStringToObject(item, "username", entry->username);
        cJSON_AddStringToObject(item, "password", entry->password);
        cJSON_AddStringToObject(item, "auto_cmd", entry->auto_cmd);
        cJSON_AddNumberToObject(item, "icon_id", entry->icon_id);
        cJSON_AddNumberToObject(item, "tunnel", server_tunnel_wg_slot(entry->tunnel) >= 0 ? entry->tunnel : 0);
        cJSON_AddNumberToObject(item, "auth", entry->auth);
        cJSON_AddStringToObject(item, "key_path", entry->key_path);
        cJSON_AddItemToArray(servers, item);
        webfm_zeroize(entry, sizeof(*entry));
    }
    free(entry);
    return root;
}

static bool webfm_key_path_absolute(const char *path)
{
    return path && strstr(path, "..") == NULL &&
           (strncmp(path, "/sdcard/", 8) == 0 || strncmp(path, "/usb0/", 6) == 0);
}

static bool webfm_store_key_path(const char *input, char *out, size_t out_len)
{
    char full[512];

    if (!out || out_len == 0) {
        return false;
    }
    out[0] = '\0';
    if (!input || input[0] == '\0') {
        return true;
    }
    if (strstr(input, "..") != NULL) {
        return false;
    }
    if (webfm_key_path_absolute(input)) {
        return webfm_copy_limited(out, out_len, input);
    }
    if (!webfm_build_path(input, full, sizeof(full)) || !webfm_key_path_absolute(full)) {
        return false;
    }
    return webfm_copy_limited(out, out_len, full);
}

static bool webfm_saved_wifi_password(const char *ssid, char *out, size_t out_len, bool *found)
{
    wifi_saved_network_t *nets;
    size_t count;
    size_t i;

    *found = false;
    out[0] = '\0';
    nets = calloc(WIFI_MAX_SAVED_NETWORKS, sizeof(*nets));
    if (!nets) {
        return false;
    }
    count = wifi_manager_get_saved_networks(nets, WIFI_MAX_SAVED_NETWORKS);
    for (i = 0; i < count; ++i) {
        if (strcmp(nets[i].ssid, ssid) == 0) {
            *found = true;
            if (!webfm_copy_limited(out, out_len, nets[i].password)) {
                webfm_zeroize(nets, WIFI_MAX_SAVED_NETWORKS * sizeof(*nets));
                free(nets);
                return false;
            }
            break;
        }
    }
    webfm_zeroize(nets, WIFI_MAX_SAVED_NETWORKS * sizeof(*nets));
    free(nets);
    return true;
}

static esp_err_t webfm_config_apply(const cJSON *root, const char **code)
{
    const cJSON *action_item = webfm_json_item(root, "action");
    const char *action;

    *code = "bad_request";
    if (!cJSON_IsString(action_item) || !action_item->valuestring) {
        return ESP_ERR_INVALID_ARG;
    }
    action = action_item->valuestring;

    if (strcmp(action, "wg_save") == 0) {
        const cJSON *wg = webfm_json_item(root, "wg");
        wg_profile_t profile;
        int port = 51820;
        int keepalive = 25;
        int slot = 0;
        bool port_set = false;
        bool keep_set = false;
        bool slot_set = false;
        esp_err_t err;

        memset(&profile, 0, sizeof(profile));
        if (!cJSON_IsObject(wg) ||
            !webfm_json_copy(wg, "endpoint", profile.endpoint, sizeof(profile.endpoint)) ||
            !webfm_json_copy(wg, "peer_public_key", profile.peer_public_key, sizeof(profile.peer_public_key)) ||
            !webfm_json_copy(wg, "private_key", profile.private_key, sizeof(profile.private_key)) ||
            !webfm_json_copy(wg, "preshared_key", profile.preshared_key, sizeof(profile.preshared_key)) ||
            !webfm_json_copy(wg, "local_ip", profile.local_ip, sizeof(profile.local_ip)) ||
            !webfm_json_copy(wg, "peer_ip", profile.peer_ip, sizeof(profile.peer_ip)) ||
            !webfm_json_int(wg, "port", &port, &port_set) ||
            !webfm_json_int(wg, "keepalive_sec", &keepalive, &keep_set) ||
            !webfm_json_int(root, "slot", &slot, &slot_set) || !slot_set ||
            slot < 0 || slot >= WG_SLOT_COUNT) {
            webfm_zeroize(&profile, sizeof(profile));
            return ESP_ERR_INVALID_ARG;
        }
        if (port_set && (port < 1 || port > 65535)) {
            webfm_zeroize(&profile, sizeof(profile));
            return ESP_ERR_INVALID_ARG;
        }
        if (keep_set && (keepalive < 0 || keepalive > 65535)) {
            webfm_zeroize(&profile, sizeof(profile));
            return ESP_ERR_INVALID_ARG;
        }
        profile.port = (uint16_t)(port_set ? port : 51820);
        profile.keepalive_sec = (uint16_t)(keep_set ? keepalive : 25);
        profile.auto_connect = webfm_json_bool(wg, "auto_connect", false);
        err = wireguard_manager_save_slot(slot, &profile, webfm_json_bool(root, "connect", false));
        webfm_zeroize(&profile, sizeof(profile));
        if (err != ESP_OK) {
            *code = webfm_config_err_code(err);
            return err;
        }
        webfm_request_home_refresh();
        return ESP_OK;
    }

    if (strcmp(action, "wg_disconnect") == 0) {
        esp_err_t err = wireguard_manager_disconnect();
        if (err != ESP_OK) {
            *code = webfm_config_err_code(err);
            return err;
        }
        webfm_request_home_refresh();
        return ESP_OK;
    }

    if (strcmp(action, "ai_save") == 0) {
        const cJSON *ai = webfm_json_item(root, "ai");
        ai_settings_t settings;
        esp_err_t err;

        memset(&settings, 0, sizeof(settings));
        if (!cJSON_IsObject(ai) ||
            !webfm_json_copy(ai, "endpoint", settings.endpoint, sizeof(settings.endpoint)) ||
            !webfm_json_copy(ai, "model", settings.model, sizeof(settings.model)) ||
            !webfm_json_copy(ai, "api_key", settings.api_key, sizeof(settings.api_key))) {
            mbedtls_platform_zeroize(&settings, sizeof(settings));
            return ESP_ERR_INVALID_ARG;
        }
        err = ai_chat_save_settings(&settings);
        mbedtls_platform_zeroize(&settings, sizeof(settings));
        if (err != ESP_OK) {
            *code = webfm_config_err_code(err);
            return err;
        }
        return ESP_OK;
    }

    if (strcmp(action, "wifi_save") == 0 || strcmp(action, "wifi_delete") == 0 ||
        strcmp(action, "wifi_connect") == 0) {
        const cJSON *wifi = webfm_json_item(root, "wifi");
        const cJSON *source = cJSON_IsObject(wifi) ? wifi : root;
        char ssid[WIFI_MAX_SSID_LEN];
        char password[WIFI_MAX_PASS_LEN];
        esp_err_t err;

        memset(ssid, 0, sizeof(ssid));
        memset(password, 0, sizeof(password));

        if (!webfm_json_copy(source, "ssid", ssid, sizeof(ssid)) || ssid[0] == '\0') {
            *code = strcmp(action, "wifi_save") == 0 ? "need_ssid" : "bad_request";
            return ESP_ERR_INVALID_ARG;
        }
        if (strcmp(action, "wifi_delete") == 0) {
            err = wifi_manager_delete_network(ssid);
        } else if (strcmp(action, "wifi_connect") == 0) {
            err = wifi_manager_connect_saved(ssid);
        } else {
            bool found = false;
            bool clear_password = webfm_json_bool(source, "clear_password", false);
            if (!webfm_json_copy(source, "password", password, sizeof(password))) {
                webfm_zeroize(ssid, sizeof(ssid));
                return ESP_ERR_INVALID_ARG;
            }
            if (password[0] == '\0' && !clear_password) {
                if (!webfm_saved_wifi_password(ssid, password, sizeof(password), &found)) {
                    webfm_zeroize(ssid, sizeof(ssid));
                    webfm_zeroize(password, sizeof(password));
                    *code = "failed";
                    return ESP_ERR_NO_MEM;
                }
            }
            err = wifi_manager_save_network(ssid, password);
            webfm_zeroize(password, sizeof(password));
        }
        webfm_zeroize(ssid, sizeof(ssid));
        if (err != ESP_OK) {
            *code = webfm_config_err_code(err);
            return err;
        }
        webfm_request_home_refresh();
        return ESP_OK;
    }

    if (strcmp(action, "server_save") == 0 || strcmp(action, "server_delete") == 0) {
        const cJSON *server = webfm_json_item(root, "server");
        const cJSON *source = cJSON_IsObject(server) ? server : root;
        int index = -1;
        bool index_set = false;
        server_entry_t *entry;
        esp_err_t err = ESP_FAIL;

        if (!webfm_json_int(source, "index", &index, &index_set) || !index_set) {
            return ESP_ERR_INVALID_ARG;
        }
        if (strcmp(action, "server_delete") == 0) {
            if (index < 0 || index >= server_config_count()) {
                *code = "not_found";
                return ESP_ERR_NOT_FOUND;
            }
            err = server_config_delete(index);
            if (err != ESP_OK) {
                *code = webfm_config_err_code(err);
                return err;
            }
            webfm_request_home_refresh();
            return ESP_OK;
        }

        entry = calloc(1, sizeof(*entry));
        if (!entry) {
            *code = "failed";
            return ESP_ERR_NO_MEM;
        }
        if (index < -1 || (index >= 0 && index >= server_config_count())) {
            free(entry);
            *code = "not_found";
            return ESP_ERR_NOT_FOUND;
        }
        {
            int port = 22;
            int icon = 0;
            int tunnel = SERVER_TUNNEL_NONE;
            int auth = SERVER_AUTH_PASSWORD;
            char key_input[384];
            bool port_set = false;
            bool icon_set = false;
            bool tunnel_set = false;
            bool auth_set = false;
            bool clear_password = webfm_json_bool(source, "clear_password", false);
            server_entry_t *existing = NULL;

            memset(key_input, 0, sizeof(key_input));
            if (!webfm_json_copy(source, "name", entry->name, sizeof(entry->name)) ||
                !webfm_json_copy(source, "host", entry->host, sizeof(entry->host)) ||
                !webfm_json_copy(source, "username", entry->username, sizeof(entry->username)) ||
                !webfm_json_copy(source, "password", entry->password, sizeof(entry->password)) ||
                !webfm_json_copy(source, "auto_cmd", entry->auto_cmd, sizeof(entry->auto_cmd)) ||
                !webfm_json_copy(source, "key_path", key_input, sizeof(key_input)) ||
                !webfm_json_int(source, "port", &port, &port_set) ||
                !webfm_json_int(source, "icon_id", &icon, &icon_set) ||
                !webfm_json_int(source, "tunnel", &tunnel, &tunnel_set) ||
                !webfm_json_int(source, "auth", &auth, &auth_set)) {
                webfm_zeroize(key_input, sizeof(key_input));
                webfm_zeroize(entry, sizeof(*entry));
                free(entry);
                return ESP_ERR_INVALID_ARG;
            }
            if (entry->host[0] == '\0' || entry->username[0] == '\0') {
                webfm_zeroize(entry, sizeof(*entry));
                free(entry);
                *code = "need_host";
                return ESP_ERR_INVALID_ARG;
            }
            if (port_set && (port < 1 || port > 65535)) {
                webfm_zeroize(entry, sizeof(*entry));
                free(entry);
                return ESP_ERR_INVALID_ARG;
            }
            if (tunnel_set && (tunnel < SERVER_TUNNEL_NONE || tunnel > SERVER_WG_SLOT_COUNT)) {
                webfm_zeroize(entry, sizeof(*entry));
                free(entry);
                return ESP_ERR_INVALID_ARG;
            }
            if (icon_set && (icon < 0 || icon > 255)) {
                webfm_zeroize(entry, sizeof(*entry));
                free(entry);
                return ESP_ERR_INVALID_ARG;
            }
            if (auth_set && auth != SERVER_AUTH_PASSWORD && auth != SERVER_AUTH_KEY &&
                auth != SERVER_AUTH_KEY_PASSPHRASE) {
                webfm_zeroize(key_input, sizeof(key_input));
                webfm_zeroize(entry, sizeof(*entry));
                free(entry);
                return ESP_ERR_INVALID_ARG;
            }
            entry->port = (uint16_t)(port_set ? port : 22);
            entry->tunnel = (uint8_t)(tunnel_set ? tunnel : SERVER_TUNNEL_NONE);
            entry->auth = auth_set ? (uint8_t)auth : SERVER_AUTH_PASSWORD;
            if (!webfm_store_key_path(key_input, entry->key_path, sizeof(entry->key_path))) {
                webfm_zeroize(key_input, sizeof(key_input));
                webfm_zeroize(entry, sizeof(*entry));
                free(entry);
                *code = "bad_key_path";
                return ESP_ERR_INVALID_ARG;
            }
            webfm_zeroize(key_input, sizeof(key_input));
            if ((entry->auth == SERVER_AUTH_KEY || entry->auth == SERVER_AUTH_KEY_PASSPHRASE) &&
                entry->key_path[0] == '\0') {
                webfm_zeroize(entry, sizeof(*entry));
                free(entry);
                *code = "bad_key_path";
                return ESP_ERR_INVALID_ARG;
            }
            if (entry->name[0] == '\0') {
                strlcpy(entry->name, entry->host, sizeof(entry->name));
            }
            if (index >= 0) {
                existing = calloc(1, sizeof(*existing));
                if (!existing) {
                    webfm_zeroize(entry, sizeof(*entry));
                    free(entry);
                    *code = "failed";
                    return ESP_ERR_NO_MEM;
                }
                if (server_config_load(index, existing) == ESP_OK) {
                    if (!icon_set) {
                        entry->icon_id = existing->icon_id;
                    } else {
                        entry->icon_id = (uint8_t)icon;
                    }
                    if (entry->password[0] == '\0' && !clear_password && entry->auth != SERVER_AUTH_KEY) {
                        memcpy(entry->password, existing->password, sizeof(entry->password));
                    }
                } else if (server_config_load_public(index, existing) == ESP_OK) {
                    if (!icon_set) {
                        entry->icon_id = existing->icon_id;
                    } else {
                        entry->icon_id = (uint8_t)icon;
                    }
                    if (entry->password[0] == '\0' && !clear_password && entry->auth != SERVER_AUTH_KEY) {
                        webfm_zeroize(existing, sizeof(*existing));
                        free(existing);
                        webfm_zeroize(entry, sizeof(*entry));
                        free(entry);
                        *code = "need_password";
                        return ESP_ERR_INVALID_ARG;
                    }
                } else if (!icon_set) {
                    entry->icon_id = 0;
                } else {
                    entry->icon_id = (uint8_t)icon;
                }
                if (existing) {
                    webfm_zeroize(existing, sizeof(*existing));
                    free(existing);
                }
            } else if (icon_set) {
                entry->icon_id = (uint8_t)icon;
            }
            if (entry->auth == SERVER_AUTH_KEY_PASSPHRASE && entry->password[0] == '\0') {
                webfm_zeroize(entry, sizeof(*entry));
                free(entry);
                *code = "need_password";
                return ESP_ERR_INVALID_ARG;
            }
            err = index < 0 ? server_config_append(entry) : server_config_save(index, entry);
            webfm_zeroize(entry, sizeof(*entry));
            free(entry);
        }
        if (err != ESP_OK) {
            *code = webfm_config_err_code(err);
            return err;
        }
        webfm_request_home_refresh();
        return ESP_OK;
    }

    return ESP_ERR_INVALID_ARG;
}

static esp_err_t webfm_config_page_handler(httpd_req_t *req)
{
    static const char page[] =
        "<!doctype html><html><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>配置管理 - Tab5</title><style>"
        ":root{--ink:#20324a;--muted:#6d7f96;--line:#d9e2ec;--accent:#2f6fed;--bg:#f3f6fa;--ok:#0f9f6e;--danger:#dc3b3b}"
        "*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--ink);font-family:'Segoe UI','Microsoft YaHei',system-ui,sans-serif}"
        ".wrap{max-width:980px;margin:0 auto;padding:28px 20px 64px}a.back{color:var(--accent);font-weight:700;text-decoration:none}"
        "h1{margin:14px 0 8px;font-size:28px}.note{color:var(--muted);font-size:13px;line-height:1.55;margin:0 0 8px}"
        ".card{background:#fff;border:1px solid var(--line);border-radius:16px;padding:18px;margin-top:16px;box-shadow:0 10px 24px rgba(32,50,74,.05)}"
        "h2{margin:0 0 8px;font-size:18px}.status{color:var(--muted);font-size:13px;margin:0 0 8px;line-height:1.5}"
        "label{display:block;font-size:12px;color:var(--muted);margin:10px 0 4px}"
        "input,select,textarea{width:100%;border:1px solid var(--line);border-radius:10px;padding:9px 10px;font:inherit;color:var(--ink);background:#fff}"
        "textarea{min-height:68px;resize:vertical}.row{display:grid;grid-template-columns:1fr 1fr;gap:12px}"
        ".actions{display:flex;flex-wrap:wrap;gap:8px;margin-top:14px}.top{display:flex;justify-content:space-between;align-items:center;gap:12px}"
        "button{border:0;border-radius:10px;padding:9px 14px;font:inherit;font-weight:700;cursor:pointer;background:var(--accent);color:#fff}"
        "button.ghost{background:#e8eef7;color:var(--ink)}button.danger{background:var(--danger)}button:disabled{opacity:.55}"
        ".item{border:1px solid var(--line);border-radius:12px;padding:12px;margin-top:12px}.check{display:flex;align-items:center;gap:8px;margin-top:12px;font-size:14px;color:var(--ink)}"
        ".check input{width:auto}.secret{display:flex;gap:8px;align-items:center}.secret input{flex:1}.msg{min-height:18px;font-size:13px;color:var(--ok);margin:8px 0 0}"
        ".msg.bad{color:var(--danger)}@media(max-width:720px){.row{grid-template-columns:1fr}}"
        "</style></head><body><div class='wrap'><div class='top'><a class='back' href='/'>返回</a><span id='refresh'></span></div>"
        "<h1>配置管理</h1><p class='note'>此页面会显示已保存的密码和密钥，请只在可信网络中打开。</p><p class='msg' id='msg'></p>"
        "<div class='card' id='wg'></div><div class='card' id='wifi'></div><div class='card' id='servers'></div><div class='card' id='ai'></div><div class='card' id='picker' style='display:none'></div></div>"
        "<script>"
        "const ERR={bad_request:'参数不正确',not_found:'找不到这项配置',full:'已达到保存数量上限',invalid:'配置不完整或格式不正确',need_password:'请重新填写密码',need_host:'请填写主机和用户名',need_ssid:'请填写 Wi-Fi 名称',bad_key_path:'密钥路径无效',too_large:'内容过大',failed:'操作失败'};"
        "let busy=false;"
        "function el(tag,cls,text){const n=document.createElement(tag);if(cls)n.className=cls;if(text!=null)n.textContent=text;return n;}"
        "function say(text,bad){const m=document.getElementById('msg');m.textContent=text||'';m.className=bad?'msg bad':'msg';}"
        "function input(type,value){const n=document.createElement('input');n.type=type;n.value=value==null?'':String(value);n.autocomplete='off';return n;}"
        "function field(parent,label,node){parent.appendChild(el('label',null,label));parent.appendChild(node);}"
        "function button(text,fn,cls){const n=el('button',cls||'',text);n.type='button';n.addEventListener('click',fn);return n;}"
        "function check(text,on){const row=el('label','check');const n=document.createElement('input');n.type='checkbox';n.checked=!!on;row.appendChild(n);row.appendChild(document.createTextNode(text));return {row:row,inp:n};}"
        "function secretInput(value){const wrap=el('div','secret');const inp=input('password',value);const btn=button('显示密钥',()=>{const show=inp.type==='password';inp.type=show?'text':'password';btn.textContent=show?'隐藏密钥':'显示密钥';},'ghost');wrap.appendChild(inp);wrap.appendChild(btn);return {wrap:wrap,inp:inp};}"
        "function num(inp,fallback){if(!String(inp.value||'').trim())return fallback;const n=Number(inp.value);return Number.isFinite(n)?n:fallback;}"
        "function wgLine(w){w=w||{};const names={unconfigured:'未配置',idle:'未连接',waiting_time:'等待时间同步',connecting:'正在握手',up:'已连接',failed:'连接失败'};let text=names[w.state]||'未配置';if(w.runtime_ip)text+=' · '+w.runtime_ip;if(w.peer_up&&Number(w.handshake_age_s)<4000000000)text+=' · '+'握手'+' '+w.handshake_age_s+' '+'秒前';return text;}"
        "async function readErr(r){try{const data=await r.json();return ERR[data.error]||'操作失败';}catch(e){return '操作失败';}}"
        "async function post(body,okText){if(busy)return;busy=true;try{say('正在保存');const r=await fetch('/api/config',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(body)});if(!r.ok){say(await readErr(r),true);return;}say(okText||'已保存配置');const g=await fetch('/api/config');if(g.ok)render(await g.json());}catch(e){say('操作失败',true);}finally{busy=false;}}"
        "function renderWg(w){const root=document.getElementById('wg');root.replaceChildren();root.appendChild(el('h2',null,'WireGuard'));const status=el('p','status',wgLine(w));status.id='wg-status';root.appendChild(status);const pick=document.createElement('select');let current=Number(w.edit_slot);if(!Number.isFinite(current)||current<0||current>7)current=0;for(let i=0;i<8;i++){const o=document.createElement('option');o.value=String(i);o.textContent='wg'+i;if(i===current)o.selected=true;pick.appendChild(o);}pick.value=String(current);field(root,'配置槽',pick);const slots=w.slots||[];const slot=slots[current]||{};const endp=input('text',slot.endpoint||'');const port=input('number',slot.port||51820);const pub=secretInput(slot.peer_public_key||'');const psk=secretInput(slot.preshared_key||'');const priv=secretInput(slot.private_key||'');const local=input('text',slot.local_ip||'');local.placeholder='10.0.0.1/24';const peer=input('text',slot.peer_ip||'');peer.placeholder='10.0.0.2';const keep=input('number',slot.keepalive_sec==null?25:slot.keepalive_sec);const row1=el('div','row');const left=el('div');const right=el('div');field(left,'端点',endp);field(right,'端口',port);row1.appendChild(left);row1.appendChild(right);root.appendChild(row1);field(root,'对端公钥',pub.wrap);field(root,'预共享密钥',psk.wrap);root.appendChild(el('p','note','留空表示不用预共享密钥'));field(root,'本机私钥',priv.wrap);const row2=el('div','row');const l2=el('div');const r2=el('div');field(l2,'本机地址',local);field(r2,'对端地址',peer);row2.appendChild(l2);row2.appendChild(r2);root.appendChild(row2);field(root,'心跳秒数',keep);const auto=check('自动连接',slot.auto_connect);root.appendChild(auto.row);const actions=el('div','actions');const payload=connect=>({action:'wg_save',slot:Number(pick.value),connect:!!connect,wg:{endpoint:endp.value,port:num(port,51820),peer_public_key:pub.inp.value,preshared_key:psk.inp.value,private_key:priv.inp.value,local_ip:local.value,peer_ip:peer.value,keepalive_sec:num(keep,25),auto_connect:auto.inp.checked}});actions.appendChild(button('保存',()=>post(payload(false),'已保存配置')));actions.appendChild(button('连接',()=>post(payload(true),'已发送连接')));actions.appendChild(button('断开',()=>post({action:'wg_disconnect'},'已断开隧道'),'danger'));root.appendChild(actions);pick.addEventListener('change',()=>{w.edit_slot=Number(pick.value);renderWg(w);});}function renderWifi(list){const root=document.getElementById('wifi');root.replaceChildren();root.appendChild(el('h2',null,'已保存的 Wi-Fi'));root.appendChild(el('p','note','把密码留空会保留原来的密码。'));(list||[]).forEach(item=>{const box=el('div','item');box.appendChild(el('p','status',item.ssid||''));const pass=secretInput(item.password||'');field(box,'密码',pass.wrap);const clear=check('清空后保存',false);box.appendChild(clear.row);const actions=el('div','actions');actions.appendChild(button('保存',()=>post({action:'wifi_save',wifi:{ssid:item.ssid,password:pass.inp.value,clear_password:clear.inp.checked}},'已保存配置')));actions.appendChild(button('连接此网络',()=>post({action:'wifi_connect',ssid:item.ssid},'已发送连接'),'ghost'));actions.appendChild(button('删除',()=>{if(!confirm('确定删除这个 Wi-Fi？'))return;post({action:'wifi_delete',ssid:item.ssid},'已保存配置');},'danger'));box.appendChild(actions);root.appendChild(box);});const add=el('div','item');const ssid=input('text','');const pass=secretInput('');field(add,'Wi-Fi 名称',ssid);field(add,'密码',pass.wrap);const actions=el('div','actions');actions.appendChild(button('添加网络',()=>post({action:'wifi_save',wifi:{ssid:ssid.value,password:pass.inp.value,clear_password:false}},'已保存配置')));add.appendChild(actions);root.appendChild(add);}"
        "function tunnelSelect(value){const s=document.createElement('select');const pairs=[['0','无隧道']];for(let i=0;i<8;i++)pairs.push([String(i+1),'wg'+i]);pairs.forEach(pair=>{const o=document.createElement('option');o.value=pair[0];o.textContent=pair[1];if(String(value)===pair[0])o.selected=true;s.appendChild(o);});s.value=String(value==null?0:value);return s;}"
        "function authSelect(value){const s=document.createElement('select');[['0','密码'],['1','密钥'],['2','加密密钥']].forEach(pair=>{const o=document.createElement('option');o.value=pair[0];o.textContent=pair[1];if(String(value)===pair[0])o.selected=true;s.appendChild(o);});s.value=String(value==null?0:value);return s;}"
        "let pickTarget=null;let pickDir='';"
        "function pickKey(inp){pickTarget=inp;pickDir='';loadPick();}"
        "async function loadPick(){const box=document.getElementById('picker');if(!box)return;box.style.display='';box.replaceChildren();box.appendChild(el('h2',null,'选择密钥文件'));const actions=el('div','actions');actions.appendChild(button('关闭',()=>{box.style.display='none';},'ghost'));if(pickDir)actions.appendChild(button('返回上级',()=>{const i=pickDir.lastIndexOf('/');pickDir=i<0?'':pickDir.slice(0,i);loadPick();},'ghost'));box.appendChild(actions);box.appendChild(el('p','status',pickDir||'/'));try{const r=await fetch('/webfm/list?dir='+encodeURIComponent(pickDir));if(!r.ok){box.appendChild(el('p','status','加载失败'));return;}const data=await r.json();(data.items||[]).forEach(item=>{const next=pickDir?pickDir+'/'+item.name:item.name;box.appendChild(button(item.dir?item.name+'/':item.name,()=>{if(item.dir){pickDir=next;loadPick();}else if(pickTarget){pickTarget.value=next;box.style.display='none';}},item.dir?'ghost':''));});}catch(e){box.appendChild(el('p','status','加载失败'));}}"
        "function serverFields(item){const box=el('div','item');if(item&&item.broken)box.appendChild(el('p','status','找不到这项配置'));if(item&&item.password_ok===false)box.appendChild(el('p','status','密码无法读取，请重新填写。'));const name=input('text',item?item.name:'');const host=input('text',item?item.host:'');const port=input('number',item?item.port:22);const user=input('text',item?item.username:'');const auth=authSelect(item?item.auth:0);const keyPath=input('text',item?item.key_path:'');const pass=secretInput(item?item.password:'');const passLabel=el('label',null,'密码');const passBox=el('div');passBox.appendChild(passLabel);passBox.appendChild(pass.wrap);const keyBox=el('div');field(keyBox,'密钥文件',keyPath);keyBox.appendChild(button('选择密钥文件',()=>pickKey(keyPath),'ghost'));const cmd=document.createElement('textarea');cmd.value=item&&item.auto_cmd?item.auto_cmd:'';const tunnel=tunnelSelect(item?item.tunnel:0);const icon=input('number',item?item.icon_id:0);let clearRow=null;field(box,'名称',name);const row=el('div','row');const l=el('div');const r=el('div');field(l,'主机',host);field(r,'端口',port);row.appendChild(l);row.appendChild(r);box.appendChild(row);field(box,'用户名',user);field(box,'认证',auth);box.appendChild(keyBox);box.appendChild(passBox);if(item){const clear=check('清空后保存',false);clearRow=clear.row;box.appendChild(clear.row);box._clear=clear;}function syncAuth(){const mode=String(auth.value);keyBox.style.display=mode==='0'?'none':'';passBox.style.display=mode==='1'?'none':'';if(clearRow)clearRow.style.display=mode==='1'?'none':'';passLabel.textContent=mode==='2'?'密钥解密密码':'密码';}auth.addEventListener('change',syncAuth);syncAuth();field(box,'登录后命令',cmd);const row2=el('div','row');const l2=el('div');const r2=el('div');field(l2,'隧道',tunnel);field(r2,'图标编号',icon);row2.appendChild(l2);row2.appendChild(r2);box.appendChild(row2);box._f={name:name,host:host,port:port,user:user,pass:pass.inp,cmd:cmd,tunnel:tunnel,icon:icon,auth:auth,key:keyPath};return box;}"
        "function serverPayload(item,box,isNew){const f=box._f;return {action:'server_save',server:{index:isNew?-1:item.index,name:f.name.value,host:f.host.value,port:num(f.port,22),username:f.user.value,password:f.pass.value,auto_cmd:f.cmd.value,icon_id:num(f.icon,item?item.icon_id:0),tunnel:Number(f.tunnel.value)||0,auth:Number(f.auth.value)||0,key_path:f.key.value,clear_password:box._clear?box._clear.inp.checked:false}};}"
        "function renderServers(list){const root=document.getElementById('servers');root.replaceChildren();root.appendChild(el('h2',null,'SSH 服务器'));root.appendChild(el('p','note','把密码留空会保留原来的密码。'));(list||[]).forEach(item=>{const box=serverFields(item);const actions=el('div','actions');actions.appendChild(button('保存',()=>post(serverPayload(item,box,false),'已保存配置')));actions.appendChild(button('删除',()=>{if(!confirm('确定删除这台服务器？'))return;post({action:'server_delete',server:{index:item.index}},'已保存配置');},'danger'));box.appendChild(actions);root.appendChild(box);});const add=serverFields(null);const actions=el('div','actions');actions.appendChild(button('添加服务器',()=>post(serverPayload(null,add,true),'已保存配置')));add.appendChild(actions);root.appendChild(add);}"
        "function renderAi(ai){const root=document.getElementById('ai');if(!root)return;root.replaceChildren();root.appendChild(el('h2',null,'AI 对话'));root.appendChild(el('p','note','默认是 deepseek-flash，可以改成其他模型。'));const endpoint=input('text',ai&&ai.endpoint?ai.endpoint:'https://api.deepseek.com');const key=secretInput(ai&&ai.api_key?ai.api_key:'');const model=input('text',ai&&ai.model?ai.model:'deepseek-flash');field(root,'API 地址',endpoint);field(root,'API Key',key.wrap);field(root,'模型',model);const actions=el('div','actions');actions.appendChild(button('保存',()=>post({action:'ai_save',ai:{endpoint:endpoint.value,api_key:key.inp.value,model:model.value}},'已保存配置')));root.appendChild(actions);}function render(data){data=data||{};renderWg(data.wg||{});renderWifi(data.wifi||[]);renderServers(data.servers||[]);renderAi(data.ai||{});}"
        "async function load(clearMsg){if(busy)return;busy=true;try{if(clearMsg)say('正在读取配置');const r=await fetch('/api/config');if(!r.ok){say(await readErr(r),true);return;}render(await r.json());if(clearMsg)say('');}catch(e){say('操作失败',true);}finally{busy=false;}}"
        "function poll(){if(busy)return;fetch('/api/config').then(r=>r.ok?r.json():null).then(data=>{if(!data||busy)return;const s=document.getElementById('wg-status');if(s)s.textContent=wgLine(data.wg||{});}).catch(()=>{});}"
        "document.getElementById('refresh').appendChild(button('刷新',()=>load(true),'ghost'));load(true);const timer=setInterval(poll,3000);if(timer&&timer.unref)timer.unref();"
        "</script></body></html>";

    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return webfm_send_i18n_page(req, page);
}

static esp_err_t webfm_config_get_handler(httpd_req_t *req)
{
    cJSON *root = webfm_config_snapshot();
    if (!root) {
        return webfm_config_reply(req, 500, "failed");
    }
    return webfm_config_send_json(req, root);
}

static esp_err_t webfm_config_post_handler(httpd_req_t *req)
{
    char *body;
    cJSON *root;
    const char *code = "bad_request";
    esp_err_t err;

    if (req->content_len <= 0) {
        return webfm_config_reply(req, 400, "bad_request");
    }
    if ((size_t)req->content_len > WEBFM_CONFIG_BODY_LIMIT) {
        return webfm_config_reply(req, 413, "too_large");
    }
    body = webfm_receive_body_alloc(req, WEBFM_CONFIG_BODY_LIMIT);
    if (!body) {
        return webfm_config_reply(req, 400, "bad_request");
    }
    root = cJSON_Parse(body);
    webfm_zeroize(body, strlen(body));
    free(body);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return webfm_config_reply(req, 400, "bad_request");
    }
    err = webfm_config_apply(root, &code);
    webfm_zeroize_json(root);
    cJSON_Delete(root);
    if (err != ESP_OK) {
        int status = 400;
        if (strcmp(code, "not_found") == 0) {
            status = 404;
        } else if (strcmp(code, "failed") == 0) {
            status = 500;
        }
        return webfm_config_reply(req, status, code);
    }
    return webfm_config_ok(req);
}
