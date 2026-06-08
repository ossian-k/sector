#pragma once
#include "Arduino.h"

// Host-platform stub for the ESP32 WiFi library.
// Tests control behaviour through the mock globals below.

#define WIFI_OFF         0
#define WIFI_STA         1
#define WL_CONNECTED     3
#define WL_DISCONNECTED  6
#define WIFI_SCAN_RUNNING (-1)
#define WIFI_SCAN_FAILED  (-2)

// ── Mock control globals ─────────────────────────────────────────────
static int    _mock_wifi_status        = WL_DISCONNECTED;
static int    _mock_scan_result        = 0;   // number of networks found (or 0)
static String _mock_scan_ssids[8]      = {};
static int    _mock_scan_rssis[8]      = {};
static int    _mock_scan_ssid_count    = 0;
static bool   _mock_scan_running       = false;
static bool   _mock_wifi_began         = false;
static String _mock_wifi_ssid_arg      = {};
static int    _mock_wifi_begin_calls   = 0;
static int    _mock_wifi_status_on_begin = WL_CONNECTED;
static int    _mock_wifi_status_on_begin_seq[8] = {};
static int    _mock_wifi_status_on_begin_seq_count = 0;
static int    _mock_wifi_disconnect_calls = 0;

class WiFiClass {
public:
    void mode(int /*m*/) {}

    void begin(const char* ssid, const char* pass) {
        (void)pass;
        _mock_wifi_began    = true;
        _mock_wifi_begin_calls++;
        _mock_wifi_ssid_arg = ssid;
        if (_mock_wifi_begin_calls <= _mock_wifi_status_on_begin_seq_count) {
            _mock_wifi_status = _mock_wifi_status_on_begin_seq[_mock_wifi_begin_calls - 1];
        } else {
            _mock_wifi_status = _mock_wifi_status_on_begin;
        }
    }

    int status() const { return _mock_wifi_status; }

    void disconnect(bool /*wifiOff*/ = false) {
        _mock_wifi_status = WL_DISCONNECTED;
        _mock_wifi_disconnect_calls++;
    }

    // Async scan — always returns WIFI_SCAN_RUNNING immediately.
    // The result is delivered via scanComplete() on the next call.
    int scanNetworks(bool /*async*/ = false, bool /*show_hidden*/ = false) {
        _mock_scan_running = true;
        return WIFI_SCAN_RUNNING;
    }

    // Returns WIFI_SCAN_RUNNING while a scan is in progress; delivers the
    // configured result on the first call after scanNetworks().
    int scanComplete() {
        if (_mock_scan_running) {
            _mock_scan_running = false;
            return _mock_scan_result;
        }
        return _mock_scan_result;
    }

    String SSID(int i) const {
        if (i >= 0 && i < _mock_scan_ssid_count) return _mock_scan_ssids[i];
        return String();
    }

    int RSSI(int i) const {
        if (i >= 0 && i < _mock_scan_ssid_count) return _mock_scan_rssis[i];
        return -100;
    }

    void scanDelete() {}
};

extern WiFiClass WiFi;
