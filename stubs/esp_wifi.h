#pragma once
#include "Arduino.h"

// Host-platform stub for the slice of ESP-IDF's esp_wifi.h that
// espnow_link.cpp needs to pin the fleet channel before bringing up ESP-NOW.
// Tests control/inspect behaviour through the mock globals below.

#ifndef ESP_OK
typedef int esp_err_t;
#define ESP_OK    0
#define ESP_FAIL -1
#endif

typedef enum {
    WIFI_SECOND_CHAN_NONE = 0,
} wifi_second_chan_t;

typedef enum {
    WIFI_IF_STA = 0,
    WIFI_IF_AP  = 1,
} wifi_interface_t;

// ── Mock control/inspection globals ──────────────────────────────────
static uint8_t _mock_wifi_channel             = 0;
static int     _mock_wifi_set_channel_calls   = 0;
static bool    _mock_wifi_set_channel_should_fail = false;

static void _espwifi_mock_clear() {
    _mock_wifi_channel = 0;
    _mock_wifi_set_channel_calls = 0;
    _mock_wifi_set_channel_should_fail = false;
}

static esp_err_t esp_wifi_set_channel(uint8_t primary, wifi_second_chan_t /*second*/) {
    _mock_wifi_set_channel_calls++;
    if (_mock_wifi_set_channel_should_fail) return ESP_FAIL;
    _mock_wifi_channel = primary;
    return ESP_OK;
}
