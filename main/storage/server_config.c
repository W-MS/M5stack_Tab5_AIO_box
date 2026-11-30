/**
 * @file server_config.c
 * @brief 服务器配置 NVS 存储实现
 *
 * NVS 布局：
 *   namespace: "srv_cfg"
 *   key "count"       : uint8_t  服务器数量
 *   key "srv_0" ~ "srv_9" : blob  encrypted_server_entry_v3_t
 */
#include "server_config.h"
#include "security/password_crypto.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_log.h"
#include "mbedtls/platform_util.h"
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(offsetof(server_entry_t, tunnel) == 323, "tunnel stays at the old plaintext end");
_Static_assert(offsetof(server_entry_t, auth) == 324, "auth follows tunnel");
_Static_assert(sizeof(server_entry_t) == 486, "server entry size");

static const char *TAG = "server_cfg";
static int s_count = 0;
static const uint8_t SERVER_ICON_DEFAULT = 0;
#define SERVER_STORE_MAGIC 0x53325632u /* S2V2 */
#define SERVER_STORE_VERSION 4u
#define SERVER_STORE_VERSION_V3 3u
#define SERVER_STORE_VERSION_V2 2u

typedef struct {
    char     name[32];
    char     host[64];
    uint16_t port;
    char     username[32];
    char     password[64];
    char     auto_cmd[128];
} legacy_server_entry_t;

typedef struct {
    char name[32];
    char host[64];
    uint16_t port;
    char username[32];
    char password[64];
    char auto_cmd[128];
    uint8_t icon_id;
    uint8_t tunnel;
} server_entry_plain_v3_t;

_Static_assert(sizeof(server_entry_plain_v3_t) == 324, "old plaintext server blob size");

typedef struct {
    uint32_t magic;
    uint8_t  version;
    uint8_t  icon_id;
    uint16_t port;
    char     name[32];
    char     host[64];
    char     username[32];
    char     auto_cmd[128];
    password_crypto_blob_t password;
} encrypted_server_entry_v2_t;

typedef struct {
    uint32_t magic;
    uint8_t  version;
    uint8_t  icon_id;
    uint16_t port;
    uint8_t  tunnel;
    uint8_t  reserved[3];
    char     name[32];
    char     host[64];
    char     username[32];
    char     auto_cmd[128];
    password_crypto_blob_t password;
} encrypted_server_entry_v3_t;

typedef struct {
    uint32_t magic;
    uint8_t version;
    uint8_t icon_id;
    uint16_t port;
    uint8_t tunnel;
    uint8_t auth;
    uint8_t reserved[2];
    char name[32];
    char host[64];
    char username[32];
    char auto_cmd[128];
    char key_path[SERVER_KEY_PATH_LEN];
    password_crypto_blob_t password;
} encrypted_server_entry_t;

_Static_assert(sizeof(encrypted_server_entry_t) != sizeof(encrypted_server_entry_v3_t), "v4 blob must differ from v3");
_Static_assert(sizeof(encrypted_server_entry_t) != sizeof(encrypted_server_entry_v2_t), "v4 blob must differ from v2");
_Static_assert(4 + 1 + 1 + 2 + 1 + 1 + 32 + 64 + 32 + 128 + SERVER_KEY_PATH_LEN <= 512, "v4 password aad fits");

/* ---- 内部工具 ---- */

static void make_key(int index, char *buf, size_t buf_len)
{
    snprintf(buf, buf_len, "srv_%d", index);
}

static uint8_t normalize_tunnel(uint8_t tunnel)
{
    if (tunnel >= 1 && tunnel <= SERVER_WG_SLOT_COUNT) {
        return tunnel;
    }
    return SERVER_TUNNEL_NONE;
}

static uint8_t normalize_auth(uint8_t auth)
{
    if (auth == SERVER_AUTH_KEY || auth == SERVER_AUTH_KEY_PASSPHRASE) {
        return auth;
    }
    return SERVER_AUTH_PASSWORD;
}

static void make_password_aad_v2(const encrypted_server_entry_v2_t *entry,
                                 uint8_t *aad,
                                 size_t *aad_len)
{
    size_t off = 0;
    memcpy(aad + off, &entry->magic, sizeof(entry->magic));
    off += sizeof(entry->magic);
    memcpy(aad + off, &entry->version, sizeof(entry->version));
    off += sizeof(entry->version);
    memcpy(aad + off, &entry->icon_id, sizeof(entry->icon_id));
    off += sizeof(entry->icon_id);
    memcpy(aad + off, &entry->port, sizeof(entry->port));
    off += sizeof(entry->port);
    memcpy(aad + off, entry->name, sizeof(entry->name));
    off += sizeof(entry->name);
    memcpy(aad + off, entry->host, sizeof(entry->host));
    off += sizeof(entry->host);
    memcpy(aad + off, entry->username, sizeof(entry->username));
    off += sizeof(entry->username);
    memcpy(aad + off, entry->auto_cmd, sizeof(entry->auto_cmd));
    off += sizeof(entry->auto_cmd);
    *aad_len = off;
}

static void make_password_aad(const encrypted_server_entry_v3_t *entry,
                              uint8_t *aad,
                              size_t *aad_len)
{
    size_t off = 0;
    memcpy(aad + off, &entry->magic, sizeof(entry->magic));
    off += sizeof(entry->magic);
    memcpy(aad + off, &entry->version, sizeof(entry->version));
    off += sizeof(entry->version);
    memcpy(aad + off, &entry->icon_id, sizeof(entry->icon_id));
    off += sizeof(entry->icon_id);
    memcpy(aad + off, &entry->port, sizeof(entry->port));
    off += sizeof(entry->port);
    memcpy(aad + off, &entry->tunnel, sizeof(entry->tunnel));
    off += sizeof(entry->tunnel);
    memcpy(aad + off, entry->name, sizeof(entry->name));
    off += sizeof(entry->name);
    memcpy(aad + off, entry->host, sizeof(entry->host));
    off += sizeof(entry->host);
    memcpy(aad + off, entry->username, sizeof(entry->username));
    off += sizeof(entry->username);
    memcpy(aad + off, entry->auto_cmd, sizeof(entry->auto_cmd));
    off += sizeof(entry->auto_cmd);
    *aad_len = off;
}

static esp_err_t decrypt_entry(const encrypted_server_entry_v3_t *store, server_entry_t *out)
{
    if (!store || !out || store->magic != SERVER_STORE_MAGIC || store->version != SERVER_STORE_VERSION_V3) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    strlcpy(out->name, store->name, sizeof(out->name));
    strlcpy(out->host, store->host, sizeof(out->host));
    out->port = store->port;
    strlcpy(out->username, store->username, sizeof(out->username));
    strlcpy(out->auto_cmd, store->auto_cmd, sizeof(out->auto_cmd));
    out->icon_id = store->icon_id;
    out->tunnel = normalize_tunnel(store->tunnel);

    uint8_t aad[sizeof(store->magic) + sizeof(store->version) + sizeof(store->icon_id) +
                sizeof(store->port) + sizeof(store->tunnel) + sizeof(store->name) +
                sizeof(store->host) + sizeof(store->username) + sizeof(store->auto_cmd)] = {0};
    size_t aad_len = 0;
    make_password_aad(store, aad, &aad_len);
    esp_err_t err = password_crypto_decrypt(&store->password,
                                            aad,
                                            aad_len,
                                            (uint8_t *)out->password,
                                            sizeof(out->password));
    if (err != ESP_OK) {
        mbedtls_platform_zeroize(out, sizeof(*out));
    }
    return err;
}

static esp_err_t decrypt_entry_v2(const encrypted_server_entry_v2_t *store, server_entry_t *out)
{
    if (!store || !out || store->magic != SERVER_STORE_MAGIC || store->version != SERVER_STORE_VERSION_V2) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    strlcpy(out->name, store->name, sizeof(out->name));
    strlcpy(out->host, store->host, sizeof(out->host));
    out->port = store->port;
    strlcpy(out->username, store->username, sizeof(out->username));
    strlcpy(out->auto_cmd, store->auto_cmd, sizeof(out->auto_cmd));
    out->icon_id = store->icon_id;
    out->tunnel = SERVER_TUNNEL_NONE;

    uint8_t aad[sizeof(store->magic) + sizeof(store->version) + sizeof(store->icon_id) +
                sizeof(store->port) + sizeof(store->name) + sizeof(store->host) +
                sizeof(store->username) + sizeof(store->auto_cmd)] = {0};
    size_t aad_len = 0;
    make_password_aad_v2(store, aad, &aad_len);
    esp_err_t err = password_crypto_decrypt(&store->password,
                                            aad,
                                            aad_len,
                                            (uint8_t *)out->password,
                                            sizeof(out->password));
    if (err != ESP_OK) {
        mbedtls_platform_zeroize(out, sizeof(*out));
    }
    return err;
}

static void fill_public_v2(const encrypted_server_entry_v2_t *store, server_entry_t *out)
{
    memset(out, 0, sizeof(*out));
    strlcpy(out->name, store->name, sizeof(out->name));
    strlcpy(out->host, store->host, sizeof(out->host));
    out->port = store->port;
    strlcpy(out->username, store->username, sizeof(out->username));
    strlcpy(out->auto_cmd, store->auto_cmd, sizeof(out->auto_cmd));
    out->icon_id = store->icon_id;
    out->tunnel = SERVER_TUNNEL_NONE;
}

static void fill_public_v3(const encrypted_server_entry_v3_t *store, server_entry_t *out)
{
    memset(out, 0, sizeof(*out));
    strlcpy(out->name, store->name, sizeof(out->name));
    strlcpy(out->host, store->host, sizeof(out->host));
    out->port = store->port;
    strlcpy(out->username, store->username, sizeof(out->username));
    strlcpy(out->auto_cmd, store->auto_cmd, sizeof(out->auto_cmd));
    out->icon_id = store->icon_id;
    out->tunnel = normalize_tunnel(store->tunnel);
    out->auth = SERVER_AUTH_PASSWORD;
}

static void make_password_aad_v4(const encrypted_server_entry_t *entry, uint8_t *aad, size_t *aad_len)
{
    size_t off = 0;
    memcpy(aad + off, &entry->magic, sizeof(entry->magic));
    off += sizeof(entry->magic);
    memcpy(aad + off, &entry->version, sizeof(entry->version));
    off += sizeof(entry->version);
    memcpy(aad + off, &entry->icon_id, sizeof(entry->icon_id));
    off += sizeof(entry->icon_id);
    memcpy(aad + off, &entry->port, sizeof(entry->port));
    off += sizeof(entry->port);
    memcpy(aad + off, &entry->tunnel, sizeof(entry->tunnel));
    off += sizeof(entry->tunnel);
    memcpy(aad + off, &entry->auth, sizeof(entry->auth));
    off += sizeof(entry->auth);
    memcpy(aad + off, entry->name, sizeof(entry->name));
    off += sizeof(entry->name);
    memcpy(aad + off, entry->host, sizeof(entry->host));
    off += sizeof(entry->host);
    memcpy(aad + off, entry->username, sizeof(entry->username));
    off += sizeof(entry->username);
    memcpy(aad + off, entry->auto_cmd, sizeof(entry->auto_cmd));
    off += sizeof(entry->auto_cmd);
    memcpy(aad + off, entry->key_path, sizeof(entry->key_path));
    off += sizeof(entry->key_path);
    *aad_len = off;
}

static esp_err_t encrypt_entry_v4(const server_entry_t *entry, encrypted_server_entry_t *store)
{
    uint8_t aad[512];
    size_t aad_len = 0;

    if (!entry || !store) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(store, 0, sizeof(*store));
    store->magic = SERVER_STORE_MAGIC;
    store->version = SERVER_STORE_VERSION;
    store->icon_id = entry->icon_id;
    store->port = entry->port;
    store->tunnel = normalize_tunnel(entry->tunnel);
    store->auth = normalize_auth(entry->auth);
    strlcpy(store->name, entry->name, sizeof(store->name));
    strlcpy(store->host, entry->host, sizeof(store->host));
    strlcpy(store->username, entry->username, sizeof(store->username));
    strlcpy(store->auto_cmd, entry->auto_cmd, sizeof(store->auto_cmd));
    if (store->auth != SERVER_AUTH_PASSWORD) {
        strlcpy(store->key_path, entry->key_path, sizeof(store->key_path));
    }
    make_password_aad_v4(store, aad, &aad_len);
    return password_crypto_encrypt((const uint8_t *)entry->password,
                                   sizeof(entry->password),
                                   aad,
                                   aad_len,
                                   &store->password);
}

static void fill_public_v4(const encrypted_server_entry_t *store, server_entry_t *out)
{
    memset(out, 0, sizeof(*out));
    strlcpy(out->name, store->name, sizeof(out->name));
    strlcpy(out->host, store->host, sizeof(out->host));
    out->port = store->port;
    strlcpy(out->username, store->username, sizeof(out->username));
    strlcpy(out->auto_cmd, store->auto_cmd, sizeof(out->auto_cmd));
    out->icon_id = store->icon_id;
    out->tunnel = normalize_tunnel(store->tunnel);
    out->auth = normalize_auth(store->auth);
    if (out->auth != SERVER_AUTH_PASSWORD) {
        strlcpy(out->key_path, store->key_path, sizeof(out->key_path));
    }
}

static esp_err_t decrypt_entry_v4(const encrypted_server_entry_t *store, server_entry_t *out)
{
    uint8_t aad[512];
    size_t aad_len = 0;
    esp_err_t err;

    if (!store || !out || store->magic != SERVER_STORE_MAGIC || store->version != SERVER_STORE_VERSION) {
        return ESP_ERR_INVALID_ARG;
    }
    fill_public_v4(store, out);
    make_password_aad_v4(store, aad, &aad_len);
    err = password_crypto_decrypt(&store->password, aad, aad_len, (uint8_t *)out->password, sizeof(out->password));
    if (err != ESP_OK) {
        mbedtls_platform_zeroize(out, sizeof(*out));
    }
    return err;
}

static esp_err_t server_config_save_blob(int index, const server_entry_t *entry)
{
    encrypted_server_entry_t *store = calloc(1, sizeof(*store));
    if (!store) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = encrypt_entry_v4(entry, store);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "encrypt server %d failed: %s", index, esp_err_to_name(err));
        mbedtls_platform_zeroize(store, sizeof(*store));
        free(store);
        return err;
    }

    nvs_handle_t h;
    err = nvs_open(SERVER_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        mbedtls_platform_zeroize(store, sizeof(*store));
        free(store);
        return err;
    }

    char key[16];
    make_key(index, key, sizeof(key));
    err = nvs_set_blob(h, key, store, sizeof(*store));
    mbedtls_platform_zeroize(store, sizeof(*store));
    free(store);
    if (err == ESP_OK) {
        if (index >= s_count) {
            s_count = index + 1;
        }
        nvs_set_u8(h, "count", (uint8_t)s_count);
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

static void migrate_plaintext_entry_if_needed(int index, const server_entry_t *entry, const char *source)
{
    esp_err_t err = server_config_save_blob(index, entry);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Migrated %s server entry %d to encrypted storage", source, index);
    } else {
        ESP_LOGW(TAG, "Failed to migrate %s server entry %d: %s", source, index, esp_err_to_name(err));
    }
}

/* ---- 公共接口 ---- */

esp_err_t server_config_init(void)
{
    esp_err_t crypto_err = password_crypto_init();
    if (crypto_err != ESP_OK) {
        ESP_LOGE(TAG, "password crypto init failed: %s", esp_err_to_name(crypto_err));
        return crypto_err;
    }

    nvs_handle_t h;
    esp_err_t err = nvs_open(SERVER_NVS_NAMESPACE, NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        s_count = 0;
        return ESP_OK;
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open failed: %s", esp_err_to_name(err));
        return err;
    }
    uint8_t cnt = 0;
    nvs_get_u8(h, "count", &cnt);
    s_count = cnt;
    nvs_close(h);
    ESP_LOGI(TAG, "Loaded %d server entries", s_count);
    return ESP_OK;
}

int server_config_count(void)
{
    return s_count;
}

esp_err_t server_config_load_public(int index, server_entry_t *out)
{
    if (index < 0 || index >= s_count || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(SERVER_NVS_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) return err;

    char key[16];
    make_key(index, key, sizeof(key));
    size_t sz = 0;
    err = nvs_get_blob(h, key, NULL, &sz);
    if (err != ESP_OK) {
        nvs_close(h);
        return err;
    }
    if (sz == sizeof(encrypted_server_entry_t)) {
        encrypted_server_entry_t *store = calloc(1, sizeof(*store));
        if (!store) {
            nvs_close(h);
            return ESP_ERR_NO_MEM;
        }
        err = nvs_get_blob(h, key, store, &sz);
        nvs_close(h);
        if (err == ESP_OK && store->magic == SERVER_STORE_MAGIC && store->version == SERVER_STORE_VERSION) {
            fill_public_v4(store, out);
            mbedtls_platform_zeroize(store, sizeof(*store));
            free(store);
            return ESP_OK;
        }
        mbedtls_platform_zeroize(store, sizeof(*store));
        free(store);
        return err == ESP_OK ? ESP_ERR_INVALID_VERSION : err;
    }
    if (sz == sizeof(encrypted_server_entry_v3_t)) {
        encrypted_server_entry_v3_t *store = calloc(1, sizeof(*store));
        if (!store) {
            nvs_close(h);
            return ESP_ERR_NO_MEM;
        }
        err = nvs_get_blob(h, key, store, &sz);
        nvs_close(h);
        if (err == ESP_OK && store->magic == SERVER_STORE_MAGIC && store->version == SERVER_STORE_VERSION_V3) {
            fill_public_v3(store, out);
            mbedtls_platform_zeroize(store, sizeof(*store));
            free(store);
            return ESP_OK;
        }
        mbedtls_platform_zeroize(store, sizeof(*store));
        free(store);
        return err == ESP_OK ? ESP_ERR_INVALID_VERSION : err;
    }
    if (sz == sizeof(encrypted_server_entry_v2_t)) {
        encrypted_server_entry_v2_t *store = calloc(1, sizeof(*store));
        if (!store) {
            nvs_close(h);
            return ESP_ERR_NO_MEM;
        }
        err = nvs_get_blob(h, key, store, &sz);
        nvs_close(h);
        if (err == ESP_OK && store->magic == SERVER_STORE_MAGIC && store->version == SERVER_STORE_VERSION_V2) {
            fill_public_v2(store, out);
            mbedtls_platform_zeroize(store, sizeof(*store));
            free(store);
            return ESP_OK;
        }
        mbedtls_platform_zeroize(store, sizeof(*store));
        free(store);
        return err == ESP_OK ? ESP_ERR_INVALID_VERSION : err;
    }
    nvs_close(h);
    return ESP_ERR_INVALID_VERSION;
}

esp_err_t server_config_load(int index, server_entry_t *out)
{
    if (index < 0 || index >= s_count || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(SERVER_NVS_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) return err;

    char key[16];
    make_key(index, key, sizeof(key));
    size_t sz = 0;
    err = nvs_get_blob(h, key, NULL, &sz);
    if (err != ESP_OK && err != ESP_ERR_NVS_INVALID_LENGTH) {
        nvs_close(h);
        return err;
    }
    if (err == ESP_OK && sz == sizeof(encrypted_server_entry_t)) {
        encrypted_server_entry_t *store = calloc(1, sizeof(*store));
        if (!store) {
            nvs_close(h);
            return ESP_ERR_NO_MEM;
        }
        err = nvs_get_blob(h, key, store, &sz);
        nvs_close(h);
        if (err == ESP_OK && store->magic == SERVER_STORE_MAGIC && store->version == SERVER_STORE_VERSION) {
            err = decrypt_entry_v4(store, out);
            if (err == ESP_OK && store->password.key_source != (uint8_t)password_crypto_key_source()) {
                migrate_plaintext_entry_if_needed(index, out, "rekeyed");
            }
            mbedtls_platform_zeroize(store, sizeof(*store));
            free(store);
            return err;
        }
        mbedtls_platform_zeroize(store, sizeof(*store));
        free(store);
        return err == ESP_OK ? ESP_ERR_INVALID_VERSION : err;
    }
    if (err == ESP_OK && sz == sizeof(encrypted_server_entry_v3_t)) {
        encrypted_server_entry_v3_t *store = calloc(1, sizeof(*store));
        if (!store) {
            nvs_close(h);
            return ESP_ERR_NO_MEM;
        }
        err = nvs_get_blob(h, key, store, &sz);
        nvs_close(h);
        if (err == ESP_OK && store->magic == SERVER_STORE_MAGIC && store->version == SERVER_STORE_VERSION_V3) {
            err = decrypt_entry(store, out);
            if (err == ESP_OK) {
                migrate_plaintext_entry_if_needed(index, out, "auth");
            }
            mbedtls_platform_zeroize(store, sizeof(*store));
            free(store);
            return err;
        }
        mbedtls_platform_zeroize(store, sizeof(*store));
        free(store);
        return err == ESP_OK ? ESP_ERR_INVALID_VERSION : err;
    }
    if (err == ESP_OK && sz == sizeof(encrypted_server_entry_v2_t)) {
        encrypted_server_entry_v2_t *store = calloc(1, sizeof(*store));
        if (!store) {
            nvs_close(h);
            return ESP_ERR_NO_MEM;
        }
        err = nvs_get_blob(h, key, store, &sz);
        nvs_close(h);
        if (err == ESP_OK && store->magic == SERVER_STORE_MAGIC && store->version == SERVER_STORE_VERSION_V2) {
            err = decrypt_entry_v2(store, out);
            if (err == ESP_OK && store->password.key_source != (uint8_t)password_crypto_key_source()) {
                migrate_plaintext_entry_if_needed(index, out, "rekeyed");
            } else if (err == ESP_OK) {
                migrate_plaintext_entry_if_needed(index, out, "tunnel");
            }
            mbedtls_platform_zeroize(store, sizeof(*store));
            free(store);
            return err;
        }
        mbedtls_platform_zeroize(store, sizeof(*store));
        free(store);
        return err == ESP_OK ? ESP_ERR_INVALID_VERSION : err;
    }

    if (err == ESP_ERR_NVS_INVALID_LENGTH || err == ESP_OK) {
        server_entry_plain_v3_t plain = {0};
        size_t plain_sz = sizeof(plain);
        err = nvs_get_blob(h, key, &plain, &plain_sz);
        if (err == ESP_OK && plain_sz == sizeof(plain)) {
            nvs_close(h);
            memset(out, 0, sizeof(*out));
            memcpy(out, &plain, sizeof(plain));
            out->tunnel = normalize_tunnel(out->tunnel);
            out->auth = SERVER_AUTH_PASSWORD;
            migrate_plaintext_entry_if_needed(index, out, "plain");
            mbedtls_platform_zeroize(&plain, sizeof(plain));
            return ESP_OK;
        }

        legacy_server_entry_t legacy = {0};
        size_t legacy_sz = sizeof(legacy);
        err = nvs_get_blob(h, key, &legacy, &legacy_sz);
        if (err == ESP_OK) {
            memset(out, 0, sizeof(*out));
            memcpy(out, &legacy, sizeof(legacy));
            out->icon_id = SERVER_ICON_DEFAULT;
            nvs_close(h);
            migrate_plaintext_entry_if_needed(index, out, "legacy");
            mbedtls_platform_zeroize(&legacy, sizeof(legacy));
            return ESP_OK;
        }
    }
    nvs_close(h);
    return err;
}

esp_err_t server_config_save(int index, const server_entry_t *entry)
{
    if (index < 0 || index >= MAX_SERVERS) {
        return ESP_ERR_INVALID_ARG;
    }
    return server_config_save_blob(index, entry);
}

esp_err_t server_config_append(const server_entry_t *entry)
{
    if (s_count >= MAX_SERVERS) {
        return ESP_ERR_NO_MEM;
    }
    return server_config_save(s_count, entry);
}

esp_err_t server_config_clear_all(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(SERVER_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : err;
    }

    for (int i = 0; i < MAX_SERVERS; ++i) {
        char key[16];
        make_key(i, key, sizeof(key));
        esp_err_t erase_err = nvs_erase_key(h, key);
        if (erase_err != ESP_OK && erase_err != ESP_ERR_NVS_NOT_FOUND) {
            nvs_close(h);
            return erase_err;
        }
    }

    nvs_set_u8(h, "count", 0);
    err = nvs_commit(h);
    nvs_close(h);
    if (err == ESP_OK) {
        s_count = 0;
    }
    return err;
}

esp_err_t server_config_delete(int index)
{
    if (index < 0 || index >= s_count) {
        return ESP_ERR_INVALID_ARG;
    }
    /* 将后续条目前移一位 */
    for (int i = index; i < s_count - 1; i++) {
        server_entry_t tmp;
        esp_err_t err = server_config_load(i + 1, &tmp);
        if (err != ESP_OK) return err;
        err = server_config_save(i, &tmp);
        mbedtls_platform_zeroize(&tmp, sizeof(tmp));
        if (err != ESP_OK) return err;
    }
    /* 删除最后一个槽位 */
    nvs_handle_t h;
    esp_err_t err = nvs_open(SERVER_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;

    char key[16];
    make_key(s_count - 1, key, sizeof(key));
    nvs_erase_key(h, key);  /* 忽略不存在时的错误 */
    s_count--;
    nvs_set_u8(h, "count", (uint8_t)s_count);
    err = nvs_commit(h);
    nvs_close(h);
    return err;
}
