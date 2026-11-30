#pragma once

#include "esp_err.h"

#include <stdbool.h>
#include <stddef.h>

#define AI_ENDPOINT_LEN 160
#define AI_MODEL_LEN 48
#define AI_KEY_LEN 64
#define AI_HISTORY_MAX 16
#define AI_TEXT_MAX 700

#define AI_JOB_IDLE 0
#define AI_JOB_BUSY 1
#define AI_JOB_DONE 2
#define AI_JOB_ERROR 3

typedef struct {
    char endpoint[AI_ENDPOINT_LEN];
    char model[AI_MODEL_LEN];
    char api_key[AI_KEY_LEN];
} ai_settings_t;

esp_err_t ai_chat_init(void);
void ai_chat_default_settings(ai_settings_t *out);
esp_err_t ai_chat_get_settings(ai_settings_t *out);
esp_err_t ai_chat_save_settings(const ai_settings_t *settings);
void ai_chat_clear_history(void);
int ai_chat_history_count(void);
bool ai_chat_history_get(int index, char *role, size_t role_len, char *text, size_t text_len);
esp_err_t ai_chat_send(const char *text);
int ai_chat_job_state(void);
const char *ai_chat_job_error(void);
