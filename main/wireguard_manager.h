/**
 * @file wireguard_manager.h
 * @brief One saved WireGuard peer, persisted like Wi-Fi credentials.
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define WG_ENDPOINT_LEN 96
#define WG_KEY_LEN      48
#define WG_IP_LEN       16

typedef enum {
    WG_STATE_UNCONFIGURED = 0,
    WG_STATE_IDLE,
    WG_STATE_WAITING_TIME,
    WG_STATE_CONNECTING,
    WG_STATE_UP,
    WG_STATE_FAILED,
} wg_state_t;

typedef struct {
    char endpoint[WG_ENDPOINT_LEN];
    uint16_t port;
    char peer_public_key[WG_KEY_LEN];
    char private_key[WG_KEY_LEN];
    char local_ip[WG_IP_LEN];
    char peer_ip[WG_IP_LEN];
    uint16_t keepalive_sec;
    bool auto_connect;
} wg_profile_t;

typedef struct {
    wg_state_t state;
    bool configured;
    bool peer_up;
    char local_ip[WG_IP_LEN];
    char peer_ip[WG_IP_LEN];
    char endpoint[WG_ENDPOINT_LEN];
    uint16_t port;
    uint16_t keepalive_sec;
    uint32_t rx_age_s;
    uint32_t tx_age_s;
    uint32_t handshake_age_s;
    char detail[96];
} wg_status_t;

esp_err_t wireguard_manager_init(void);

/** Wi-Fi came up or went down. Safe to call from the Wi-Fi event task. */
void wireguard_manager_on_wifi(bool connected);

esp_err_t wireguard_manager_get_profile(wg_profile_t *out);
esp_err_t wireguard_manager_save_and_connect(const wg_profile_t *profile);
esp_err_t wireguard_manager_disconnect(void);
esp_err_t wireguard_manager_clear(void);
void wireguard_manager_get_status(wg_status_t *out);
void wireguard_manager_format_heartbeat(const wg_status_t *status, char *buf, size_t len);

bool wireguard_manager_valid_ipv4(const char *text);
bool wireguard_manager_valid_key(const char *text);

#ifdef __cplusplus
}
#endif
