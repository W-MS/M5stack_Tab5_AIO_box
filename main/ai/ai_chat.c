#include "ai/ai_chat.h"

#include "security/password_crypto.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/platform_util.h"
#include "nvs.h"

static const char *AI_NVS_NAMESPACE = "ai_cfg";
static const char *AI_NVS_KEY = "cfg";
static const uint32_t AI_STORE_MAGIC = 0x41494331;

#define AI_AAD "tab5-ai-v1"
#define AI_RESPONSE_MAX (48 * 1024)
#define AI_TASK_STACK 20480

typedef struct {
    uint32_t magic;
    uint8_t version;
    uint8_t key_len;
    char endpoint[AI_ENDPOINT_LEN];
    char model[AI_MODEL_LEN];
    password_crypto_blob_t key;
} ai_store_t;

typedef struct {
    char role[16];
    char text[AI_TEXT_MAX];
} ai_turn_t;

static SemaphoreHandle_t s_lock;
static ai_turn_t s_history[AI_HISTORY_MAX];
static int s_count;
static uint32_t s_generation;
static int s_job = AI_JOB_IDLE;
static char s_error[96];

static void copy_cap(char *dst, size_t dst_len, const char *src)
{
    size_t i = 0;

    if (!dst || dst_len == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    while (src[i] != '\0' && i + 1 < dst_len) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static void trim_copy(char *dst, size_t dst_len, const char *src)
{
    const char *start;
    const char *end;
    size_t n;

    if (!dst || dst_len == 0) {
        return;
    }
    dst[0] = '\0';
    if (!src) {
        return;
    }
    start = src;
    while (*start == ' ' || *start == '\t' || *start == '\r' || *start == '\n') {
        start++;
    }
    end = start + strlen(start);
    while (end > start && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n')) {
        end--;
    }
    n = (size_t)(end - start);
    if (n >= dst_len) {
        n = dst_len - 1;
    }
    memcpy(dst, start, n);
    dst[n] = '\0';
}

void ai_chat_default_settings(ai_settings_t *out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    copy_cap(out->endpoint, sizeof(out->endpoint), "https://api.deepseek.com");
    copy_cap(out->model, sizeof(out->model), "deepseek-flash");
}

static void fill_defaults(ai_settings_t *settings)
{
    if (!settings->endpoint[0]) {
        copy_cap(settings->endpoint, sizeof(settings->endpoint), "https://api.deepseek.com");
    }
    if (!settings->model[0]) {
        copy_cap(settings->model, sizeof(settings->model), "deepseek-flash");
    }
}

static esp_err_t load_store(ai_settings_t *out)
{
    nvs_handle_t handle;
    ai_store_t store;
    size_t blob_len = sizeof(store);
    esp_err_t err;

    ai_chat_default_settings(out);
    err = nvs_open(AI_NVS_NAMESPACE, NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_get_blob(handle, AI_NVS_KEY, &store, &blob_len);
    nvs_close(handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }
    if (blob_len != sizeof(store) || store.magic != AI_STORE_MAGIC || store.version != 1) {
        memset(&store, 0, sizeof(store));
        return ESP_ERR_INVALID_VERSION;
    }
    copy_cap(out->endpoint, sizeof(out->endpoint), store.endpoint);
    copy_cap(out->model, sizeof(out->model), store.model);
    if (store.key_len > 0 && store.key_len < sizeof(out->api_key)) {
        uint8_t plain[AI_KEY_LEN];
        memset(plain, 0, sizeof(plain));
        err = password_crypto_decrypt(&store.key, (const uint8_t *)AI_AAD, strlen(AI_AAD),
                                       plain, store.key_len);
        if (err == ESP_OK) {
            memcpy(out->api_key, plain, store.key_len);
            out->api_key[store.key_len] = '\0';
        }
        mbedtls_platform_zeroize(plain, sizeof(plain));
    }
    memset(&store, 0, sizeof(store));
    fill_defaults(out);
    return ESP_OK;
}

esp_err_t ai_chat_init(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
    }
    if (!s_lock) {
        return ESP_ERR_NO_MEM;
    }
    return password_crypto_init();
}

esp_err_t ai_chat_get_settings(ai_settings_t *out)
{
    esp_err_t err;

    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_lock) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    err = load_store(out);
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t ai_chat_save_settings(const ai_settings_t *settings)
{
    ai_settings_t clean;
    ai_store_t store;
    nvs_handle_t handle;
    esp_err_t err;

    if (!settings || !s_lock) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(&clean, 0, sizeof(clean));
    trim_copy(clean.endpoint, sizeof(clean.endpoint), settings->endpoint);
    while (clean.endpoint[0] && clean.endpoint[strlen(clean.endpoint) - 1] == '/') {
        clean.endpoint[strlen(clean.endpoint) - 1] = '\0';
    }
    trim_copy(clean.model, sizeof(clean.model), settings->model);
    copy_cap(clean.api_key, sizeof(clean.api_key), settings->api_key);
    fill_defaults(&clean);
    if (strnlen(clean.api_key, sizeof(clean.api_key)) >= AI_KEY_LEN) {
        memset(&clean, 0, sizeof(clean));
        return ESP_ERR_INVALID_SIZE;
    }

    memset(&store, 0, sizeof(store));
    store.magic = AI_STORE_MAGIC;
    store.version = 1;
    copy_cap(store.endpoint, sizeof(store.endpoint), clean.endpoint);
    copy_cap(store.model, sizeof(store.model), clean.model);
    if (clean.api_key[0]) {
        err = password_crypto_encrypt((const uint8_t *)clean.api_key, strlen(clean.api_key),
                                       (const uint8_t *)AI_AAD, strlen(AI_AAD), &store.key);
        if (err != ESP_OK) {
            memset(&clean, 0, sizeof(clean));
            memset(&store, 0, sizeof(store));
            return err;
        }
        store.key_len = (uint8_t)strlen(clean.api_key);
    }

    err = nvs_open(AI_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_set_blob(handle, AI_NVS_KEY, &store, sizeof(store));
        if (err == ESP_OK) {
            err = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    memset(&clean, 0, sizeof(clean));
    memset(&store, 0, sizeof(store));
    return err;
}

void ai_chat_clear_history(void)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memset(s_history, 0, sizeof(s_history));
    s_count = 0;
    s_generation++;
    s_job = AI_JOB_IDLE;
    s_error[0] = '\0';
    xSemaphoreGive(s_lock);
}

int ai_chat_history_count(void)
{
    int count = 0;

    if (!s_lock) {
        return 0;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    count = s_count;
    xSemaphoreGive(s_lock);
    return count;
}

bool ai_chat_history_get(int index, char *role, size_t role_len, char *text, size_t text_len)
{
    bool ok = false;

    if (!s_lock || index < 0) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (index < s_count) {
        if (role && role_len) {
            copy_cap(role, role_len, s_history[index].role);
        }
        if (text && text_len) {
            copy_cap(text, text_len, s_history[index].text);
        }
        ok = true;
    }
    xSemaphoreGive(s_lock);
    return ok;
}

int ai_chat_job_state(void)
{
    int state = AI_JOB_IDLE;

    if (!s_lock) {
        return AI_JOB_IDLE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    state = s_job;
    xSemaphoreGive(s_lock);
    return state;
}

const char *ai_chat_job_error(void)
{
    return s_error;
}

static bool prefix_ci(const char *text, const char *prefix)
{
    if (!text || !prefix) {
        return false;
    }
    while (*prefix) {
        unsigned char a = (unsigned char)*text++;
        unsigned char b = (unsigned char)*prefix++;
        if (a >= 'A' && a <= 'Z') {
            a = (unsigned char)(a + 32);
        }
        if (b >= 'A' && b <= 'Z') {
            b = (unsigned char)(b + 32);
        }
        if (a != b) {
            return false;
        }
    }
    return true;
}

static void join_completions_url(const char *endpoint, char *out, size_t out_len)
{
    char base[AI_ENDPOINT_LEN];

    trim_copy(base, sizeof(base), endpoint);
    while (base[0] && base[strlen(base) - 1] == '/') {
        base[strlen(base) - 1] = '\0';
    }
    if (strstr(base, "/chat/completions") != NULL) {
        copy_cap(out, out_len, base);
        return;
    }
    snprintf(out, out_len, "%s/chat/completions", base[0] ? base : "https://api.deepseek.com");
}

static void remember_locked(const char *role, const char *text)
{
    ai_turn_t *turn;

    if (s_count >= AI_HISTORY_MAX) {
        memmove(&s_history[0], &s_history[1], sizeof(s_history[0]) * (AI_HISTORY_MAX - 1));
        s_count = AI_HISTORY_MAX - 1;
    }
    turn = &s_history[s_count++];
    memset(turn, 0, sizeof(*turn));
    copy_cap(turn->role, sizeof(turn->role), role);
    copy_cap(turn->text, sizeof(turn->text), text);
}

static char *build_request(const ai_settings_t *settings, char *url, size_t url_len)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *messages = cJSON_CreateArray();
    char *printed = NULL;

    if (!root || !messages) {
        cJSON_Delete(root);
        cJSON_Delete(messages);
        return NULL;
    }
    join_completions_url(settings->endpoint, url, url_len);
    cJSON_AddStringToObject(root, "model", settings->model);
    for (int i = 0; i < s_count; ++i) {
        cJSON *item = cJSON_CreateObject();
        if (!item) {
            cJSON_Delete(root);
            return NULL;
        }
        cJSON_AddStringToObject(item, "role", s_history[i].role);
        cJSON_AddStringToObject(item, "content", s_history[i].text);
        cJSON_AddItemToArray(messages, item);
    }
    cJSON_AddItemToObject(root, "messages", messages);
    if (prefix_ci(settings->model, "deepseek")) {
        cJSON *thinking = cJSON_CreateObject();
        if (thinking) {
            cJSON_AddStringToObject(thinking, "type", "disabled");
            cJSON_AddItemToObject(root, "thinking", thinking);
        }
    }
    printed = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return printed;
}

static bool take_reply_text(const char *body, char *out, size_t out_len, char *err, size_t err_len)
{
    cJSON *root = cJSON_Parse(body);
    const cJSON *error;
    const cJSON *choices;
    const cJSON *first;
    const cJSON *message;
    const cJSON *content;

    if (!root) {
        copy_cap(err, err_len, "回复不是有效的 JSON");
        return false;
    }
    error = cJSON_GetObjectItemCaseSensitive(root, "error");
    if (cJSON_IsObject(error)) {
        const char *text = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(error, "message"));
        copy_cap(err, err_len, text && text[0] ? text : "接口返回错误");
        cJSON_Delete(root);
        return false;
    }
    choices = cJSON_GetObjectItemCaseSensitive(root, "choices");
    first = cJSON_GetArrayItem(choices, 0);
    message = cJSON_GetObjectItemCaseSensitive(first, "message");
    content = cJSON_GetObjectItemCaseSensitive(message, "content");
    if (!cJSON_IsString(content) || !content->valuestring || !content->valuestring[0]) {
        copy_cap(err, err_len, "接口没有返回文本");
        cJSON_Delete(root);
        return false;
    }
    copy_cap(out, out_len, content->valuestring);
    cJSON_Delete(root);
    return true;
}

static void finish_job(uint32_t generation, bool ok, const char *text)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (generation == s_generation) {
        if (ok) {
            remember_locked("assistant", text);
            s_error[0] = '\0';
            s_job = AI_JOB_DONE;
        } else {
            copy_cap(s_error, sizeof(s_error), text && text[0] ? text : "请求失败");
            remember_locked("assistant", s_error);
            s_job = AI_JOB_ERROR;
        }
    }
    xSemaphoreGive(s_lock);
}

static void ai_worker(void *arg)
{
    uint32_t generation = (uint32_t)(uintptr_t)arg;
    ai_settings_t settings;
    char url[AI_ENDPOINT_LEN + 32];
    char auth[AI_KEY_LEN + 16];
    char *body = NULL;
    char *response = NULL;
    char reply[AI_TEXT_MAX];
    char error[96];
    int status = 0;
    int received = 0;
    esp_http_client_handle_t client = NULL;

    memset(&settings, 0, sizeof(settings));
    memset(reply, 0, sizeof(reply));
    memset(error, 0, sizeof(error));
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (generation != s_generation || load_store(&settings) != ESP_OK) {
        xSemaphoreGive(s_lock);
        memset(&settings, 0, sizeof(settings));
        vTaskDelete(NULL);
        return;
    }
    if (!settings.api_key[0]) {
        xSemaphoreGive(s_lock);
        finish_job(generation, false, "请先填写 API Key");
        memset(&settings, 0, sizeof(settings));
        vTaskDelete(NULL);
        return;
    }
    body = build_request(&settings, url, sizeof(url));
    snprintf(auth, sizeof(auth), "Bearer %s", settings.api_key);
    xSemaphoreGive(s_lock);
    if (!body) {
        finish_job(generation, false, "内存不足");
        goto done;
    }

    esp_http_client_config_t config = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 60000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
    };
    client = esp_http_client_init(&config);
    response = malloc(AI_RESPONSE_MAX);
    if (!client || !response) {
        finish_job(generation, false, "内存不足");
        goto done;
    }
    response[0] = '\0';
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "Authorization", auth);
    if (esp_http_client_open(client, strlen(body)) != ESP_OK ||
        esp_http_client_write(client, body, (int)strlen(body)) < 0) {
        finish_job(generation, false, "连接接口失败");
        goto done;
    }
    if (esp_http_client_fetch_headers(client) < 0) {
        finish_job(generation, false, "没有收到接口响应");
        goto done;
    }
    status = esp_http_client_get_status_code(client);
    while (received < AI_RESPONSE_MAX - 1) {
        int n = esp_http_client_read(client, response + received, AI_RESPONSE_MAX - 1 - received);
        if (n <= 0) {
            break;
        }
        received += n;
    }
    response[received] = '\0';
    if (status < 200 || status >= 300) {
        if (!take_reply_text(response, reply, sizeof(reply), error, sizeof(error)) && !error[0]) {
            snprintf(error, sizeof(error), "接口返回 %d", status);
        }
        finish_job(generation, false, error);
        goto done;
    }
    if (!take_reply_text(response, reply, sizeof(reply), error, sizeof(error))) {
        finish_job(generation, false, error);
        goto done;
    }
    finish_job(generation, true, reply);

done:
    if (client) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
    }
    if (body) {
        mbedtls_platform_zeroize(body, strlen(body));
        free(body);
    }
    if (response) {
        mbedtls_platform_zeroize(response, AI_RESPONSE_MAX);
        free(response);
    }
    mbedtls_platform_zeroize(&settings, sizeof(settings));
    mbedtls_platform_zeroize(auth, sizeof(auth));
    mbedtls_platform_zeroize(reply, sizeof(reply));
    vTaskDelete(NULL);
}

esp_err_t ai_chat_send(const char *text)
{
    char clean[AI_TEXT_MAX];
    uint32_t generation;

    if (!text || !s_lock) {
        return ESP_ERR_INVALID_ARG;
    }
    trim_copy(clean, sizeof(clean), text);
    if (!clean[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_job == AI_JOB_BUSY) {
        xSemaphoreGive(s_lock);
        memset(clean, 0, sizeof(clean));
        return ESP_ERR_INVALID_STATE;
    }
    remember_locked("user", clean);
    s_job = AI_JOB_BUSY;
    s_error[0] = '\0';
    generation = s_generation;
    xSemaphoreGive(s_lock);
    memset(clean, 0, sizeof(clean));
    if (xTaskCreate(ai_worker, "ai_chat", AI_TASK_STACK, (void *)(uintptr_t)generation, 4, NULL) != pdPASS) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (generation == s_generation && s_count > 0) {
            s_count--;
            memset(&s_history[s_count], 0, sizeof(s_history[0]));
        }
        copy_cap(s_error, sizeof(s_error), "内存不足");
        s_job = AI_JOB_ERROR;
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
