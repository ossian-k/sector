#pragma once
#include "Arduino.h"

// Host-platform stub for the ESP32 HTTPClient library.
// Tests control the response code via _mock_http_code.

static int    _mock_http_code      = 200;
static String _mock_http_last_body = {};
static String _mock_http_last_url  = {};
static String _mock_http_header_name = {};
static String _mock_http_header_value = {};
static String _mock_http_response_body = {};
static int    _mock_http_response_codes[8] = {};
static String _mock_http_response_bodies[8] = {};
static int    _mock_http_response_count = 0;
static int    _mock_http_response_pos = 0;

inline void _mock_http_queue_response(int code, const String& body) {
    if (_mock_http_response_count < 8) {
        _mock_http_response_codes[_mock_http_response_count] = code;
        _mock_http_response_bodies[_mock_http_response_count] = body;
        _mock_http_response_count++;
    }
}

inline void _mock_http_reset_queue() {
    _mock_http_response_count = 0;
    _mock_http_response_pos = 0;
}

class HTTPClient {
public:
    void begin(const String& url) { _mock_http_last_url = url; }
    template <typename TClient>
    void begin(TClient& /*client*/, const String& url) { _mock_http_last_url = url; }
    void useHTTP10(bool /*enable*/) {}
    void addHeader(const String& name, const String& value) {
        _mock_http_header_name = name;
        _mock_http_header_value = value;
    }
    void setTimeout(int /*ms*/) {}

    int POST(const String& body) {
        _mock_http_last_body = body;
        if (_mock_http_response_pos < _mock_http_response_count) {
            _mock_http_code = _mock_http_response_codes[_mock_http_response_pos];
            _mock_http_response_body = _mock_http_response_bodies[_mock_http_response_pos];
            _mock_http_response_pos++;
        }
        return _mock_http_code;
    }

    int POST(uint8_t* body, size_t size) {
        _mock_http_last_body.assign(reinterpret_cast<const char*>(body), size);
        if (_mock_http_response_pos < _mock_http_response_count) {
            _mock_http_code = _mock_http_response_codes[_mock_http_response_pos];
            _mock_http_response_body = _mock_http_response_bodies[_mock_http_response_pos];
            _mock_http_response_pos++;
        }
        return _mock_http_code;
    }

    String getString() const {
        return _mock_http_response_body;
    }

    void end() {}
};
