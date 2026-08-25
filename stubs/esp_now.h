#pragma once
#include "Arduino.h"
#include "esp_wifi.h"
#include <string.h>

// Host-platform stub for ESP-IDF 4.4's ESP-NOW API (matches the pinned
// espressif32@6.13.0 platform — see espnow_link.cpp's ESP_IDF_VERSION guard).
// Tests drive inbound frames via _mock_espnow_deliver() and inspect outbound
// calls/peer registration through the globals below.

#define ESP_NOW_ETH_ALEN      6
#define ESP_NOW_KEY_LEN       16
#define ESP_NOW_MAX_DATA_LEN  250
#define ESPNOW_MOCK_MAX_PEERS 8

typedef enum {
    ESP_NOW_SEND_SUCCESS = 0,
    ESP_NOW_SEND_FAIL,
} esp_now_send_status_t;

typedef void (*esp_now_recv_cb_t)(const uint8_t *mac_addr, const uint8_t *data, int len);
typedef void (*esp_now_send_cb_t)(const uint8_t *mac_addr, esp_now_send_status_t status);

typedef struct {
    uint8_t peer_addr[ESP_NOW_ETH_ALEN];
    uint8_t lmk[ESP_NOW_KEY_LEN];
    uint8_t channel;
    wifi_interface_t ifidx;
    bool encrypt;
    void *priv;
} esp_now_peer_info_t;

// ── Mock control/inspection globals ──────────────────────────────────
static bool               _mock_espnow_inited     = false;
static bool               _mock_espnow_pmk_set    = false;
static uint8_t            _mock_espnow_pmk[ESP_NOW_KEY_LEN] = {};
static esp_now_peer_info_t _mock_espnow_peers[ESPNOW_MOCK_MAX_PEERS];
static int                _mock_espnow_peer_count = 0;
static esp_now_recv_cb_t  _mock_espnow_recv_cb    = nullptr;
static esp_now_send_cb_t  _mock_espnow_send_cb    = nullptr;
static int                _mock_espnow_send_calls = 0;
static bool               _mock_espnow_send_should_fail = false;
static uint8_t            _mock_espnow_last_send_mac[ESP_NOW_ETH_ALEN] = {};
static uint8_t            _mock_espnow_last_send_data[ESP_NOW_MAX_DATA_LEN] = {};
static size_t             _mock_espnow_last_send_len = 0;
// First frame sent since the last _espnow_mock_clear()/_mock_espnow_reset_sends():
// a sender may emit several frames in one call (espnow_sync.cpp's catch-up
// burst), and "what did it start from" is a different question than "what did
// it end on" — the last-send capture alone can't answer it.
static uint8_t            _mock_espnow_first_send_data[ESP_NOW_MAX_DATA_LEN] = {};
static size_t             _mock_espnow_first_send_len = 0;

// Every frame sent since the last reset, in order. first/last alone can't
// answer per-frame questions ("which seqs went out, in what order, how many
// frames did this tick emit"), which any closed-loop test against a modelled
// gateway needs. Capped; _mock_espnow_send_log_overflow marks a test that
// sent more than the log can hold so an assertion can't silently read a
// truncated history as a complete one.
#define ESPNOW_MOCK_SEND_LOG_SIZE 64
static uint8_t _mock_espnow_send_log[ESPNOW_MOCK_SEND_LOG_SIZE][ESP_NOW_MAX_DATA_LEN] = {};
static size_t  _mock_espnow_send_log_len[ESPNOW_MOCK_SEND_LOG_SIZE] = {};
static int     _mock_espnow_send_log_count = 0;
static bool    _mock_espnow_send_log_overflow = false;

static void _mock_espnow_reset_sends() {
    _mock_espnow_send_calls = 0;
    _mock_espnow_last_send_len = 0;
    _mock_espnow_first_send_len = 0;
    _mock_espnow_send_log_count = 0;
    _mock_espnow_send_log_overflow = false;
}

static void _espnow_mock_clear() {
    _mock_espnow_inited = false;
    _mock_espnow_pmk_set = false;
    memset(_mock_espnow_pmk, 0, sizeof(_mock_espnow_pmk));
    _mock_espnow_peer_count = 0;
    _mock_espnow_recv_cb = nullptr;
    _mock_espnow_send_cb = nullptr;
    _mock_espnow_send_should_fail = false;
    _mock_espnow_reset_sends();
}

static int _espnow_mock_find_peer(const uint8_t *mac) {
    for (int i = 0; i < _mock_espnow_peer_count; i++) {
        if (memcmp(_mock_espnow_peers[i].peer_addr, mac, ESP_NOW_ETH_ALEN) == 0) return i;
    }
    return -1;
}

static esp_err_t esp_now_init() {
    _mock_espnow_inited = true;
    return ESP_OK;
}

static esp_err_t esp_now_deinit() {
    _mock_espnow_inited = false;
    return ESP_OK;
}

static esp_err_t esp_now_register_recv_cb(esp_now_recv_cb_t cb) {
    _mock_espnow_recv_cb = cb;
    return ESP_OK;
}

static esp_err_t esp_now_register_send_cb(esp_now_send_cb_t cb) {
    _mock_espnow_send_cb = cb;
    return ESP_OK;
}

static esp_err_t esp_now_set_pmk(const uint8_t *pmk) {
    memcpy(_mock_espnow_pmk, pmk, ESP_NOW_KEY_LEN);
    _mock_espnow_pmk_set = true;
    return ESP_OK;
}

static esp_err_t esp_now_add_peer(const esp_now_peer_info_t *peer) {
    int idx = _espnow_mock_find_peer(peer->peer_addr);
    if (idx < 0) {
        if (_mock_espnow_peer_count >= ESPNOW_MOCK_MAX_PEERS) return ESP_FAIL;
        idx = _mock_espnow_peer_count++;
    }
    _mock_espnow_peers[idx] = *peer;
    return ESP_OK;
}

static esp_err_t esp_now_del_peer(const uint8_t *mac) {
    int idx = _espnow_mock_find_peer(mac);
    if (idx < 0) return ESP_FAIL;
    for (int i = idx; i < _mock_espnow_peer_count - 1; i++) {
        _mock_espnow_peers[i] = _mock_espnow_peers[i + 1];
    }
    _mock_espnow_peer_count--;
    return ESP_OK;
}

static esp_err_t esp_now_send(const uint8_t *peer_addr, const uint8_t *data, size_t len) {
    _mock_espnow_send_calls++;
    if (_mock_espnow_send_should_fail) return ESP_FAIL;

    memcpy(_mock_espnow_last_send_mac, peer_addr, ESP_NOW_ETH_ALEN);
    size_t copyLen = len < sizeof(_mock_espnow_last_send_data) ? len : sizeof(_mock_espnow_last_send_data);
    memcpy(_mock_espnow_last_send_data, data, copyLen);
    _mock_espnow_last_send_len = len;
    if (_mock_espnow_first_send_len == 0) {
        memcpy(_mock_espnow_first_send_data, data, copyLen);
        _mock_espnow_first_send_len = len;
    }
    if (_mock_espnow_send_log_count < ESPNOW_MOCK_SEND_LOG_SIZE) {
        memcpy(_mock_espnow_send_log[_mock_espnow_send_log_count], data, copyLen);
        _mock_espnow_send_log_len[_mock_espnow_send_log_count] = len;
        _mock_espnow_send_log_count++;
    } else {
        _mock_espnow_send_log_overflow = true;
    }
    return ESP_OK;
}

// Test injector: simulates a frame arriving over the air by invoking
// whichever recv callback the module under test registered.
static void _mock_espnow_deliver(const uint8_t *mac, const uint8_t *data, int len) {
    if (_mock_espnow_recv_cb) _mock_espnow_recv_cb(mac, data, len);
}
