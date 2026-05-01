#pragma once
#include "Arduino.h"

static bool   _mock_client_connect_ok = true;
static String _mock_client_host = {};
static int    _mock_client_port = 0;
static String _mock_client_written = {};
static String _mock_client_response = "HTTP/1.1 200 OK\r\n\r\n";
static bool   _mock_client_connected = false;
static size_t _mock_client_response_pos = 0;
static bool   _mock_client_set_insecure_called = false;
static bool   _mock_client_set_ca_cert_called = false;
static const char* _mock_client_ca_cert_ptr = nullptr;

class WiFiClientSecure {
public:
    void setInsecure() { _mock_client_set_insecure_called = true; }
    void setCACert(const char* cert) {
        _mock_client_set_ca_cert_called = (cert != nullptr);
        _mock_client_ca_cert_ptr = cert;
    }

    bool connect(const char* host, uint16_t port) {
        _mock_client_host = host;
        _mock_client_port = port;
        _mock_client_connected = _mock_client_connect_ok;
        _mock_client_response_pos = 0;
        return _mock_client_connect_ok;
    }

    size_t print(const String& s) {
        _mock_client_written += s;
        return s.length();
    }

    size_t print(const char* s) {
        if (!s) return 0;
        _mock_client_written += String(s);
        return strlen(s);
    }

    size_t write(const uint8_t* buf, size_t len) {
        _mock_client_written += String(std::string(reinterpret_cast<const char*>(buf), len));
        return len;
    }

    String readStringUntil(char terminator) {
        std::string result;
        while (_mock_client_response_pos < _mock_client_response.length()) {
            char c = _mock_client_response[_mock_client_response_pos++];
            if (c == terminator) break;
            result += c;
        }
        return String(result);
    }

    bool connected() { return _mock_client_connected; }
    int available() { return (int)(_mock_client_response.length() - _mock_client_response_pos); }
    void stop() { _mock_client_connected = false; }
};
