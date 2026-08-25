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
// Mirrors WiFiClientSecure::_lastError: the mbedTLS code from the last
// connect, 0 when TLS never faulted. Currently unset by any test — it drove
// the removed SYNC_HEAP_TRACE_ENABLED failure capture — but kept because
// lastError() is real Arduino API that production code may call.
static int    _mock_client_last_error = 0;
static String _mock_client_last_error_text = {};
// A real socket has nothing to read until the peer answers, so available() is
// 0 for the whole request-writing phase — which is what makes an *early*
// response meaningful: it can only be a rejection. Set this to model a server
// that answered mid-upload (R2 refusing a presigned PUT, say) and watch
// sync.cpp's put_peer_response trace pick it up. readStringUntil ignores this,
// since it models the normal "finished writing, now read the reply" step.
static bool   _mock_client_response_readable = false;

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

    // Matches the real signature exactly, including the "leave buf untouched
    // and return 0 when there is no error" contract sync.cpp relies on to tell
    // a TLS fault apart from a clean connection.
    int lastError(char* buf, const size_t size) {
        if (_mock_client_last_error == 0) return 0;
        if (buf && size > 0) {
            size_t n = _mock_client_last_error_text.length();
            if (n > size - 1) n = size - 1;
            memcpy(buf, _mock_client_last_error_text.c_str(), n);
            buf[n] = '\0';
        }
        return _mock_client_last_error;
    }

    bool connected() { return _mock_client_connected; }

    int available() {
        if (!_mock_client_response_readable) return 0;
        return (int)(_mock_client_response.length() - _mock_client_response_pos);
    }

    int read() {
        if (available() <= 0) return -1;
        return (uint8_t)_mock_client_response[_mock_client_response_pos++];
    }

    void stop() { _mock_client_connected = false; }
};
