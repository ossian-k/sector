#pragma once
#include "Arduino.h"

// Host-platform stub for the ESP32 HTTPClient library.
// Tests control the response code via _mock_http_code.

static int    _mock_http_code      = 200;
static String _mock_http_last_body = {};
static String _mock_http_last_url  = {};
static String _mock_http_header_name = {};
static String _mock_http_header_value = {};
static String _mock_http_header_names[32] = {};
static String _mock_http_header_values[32] = {};
static int    _mock_http_header_count = 0;
static String _mock_http_request_urls[16] = {};
static String _mock_http_request_bodies[16] = {};
static String _mock_http_request_header_names[16][32] = {};
static String _mock_http_request_header_values[16][32] = {};
static int    _mock_http_request_header_counts[16] = {};
static int    _mock_http_request_count = 0;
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
    _mock_http_header_count = 0;
    _mock_http_header_name = {};
    _mock_http_header_value = {};
    _mock_http_request_count = 0;
}

inline String _mock_http_get_header(const char* name) {
    if (!name) return {};
    for (int i = 0; i < _mock_http_header_count; i++) {
        if (_mock_http_header_names[i] == name) return _mock_http_header_values[i];
    }
    return {};
}

inline String _mock_http_get_request_header(int requestIndex, const char* name) {
    if (!name || requestIndex < 0 || requestIndex >= _mock_http_request_count) return {};
    for (int i = 0; i < _mock_http_request_header_counts[requestIndex]; i++) {
        if (_mock_http_request_header_names[requestIndex][i] == name) {
            return _mock_http_request_header_values[requestIndex][i];
        }
    }
    return {};
}

inline void _mock_http_capture_request(const String& url, const String& body) {
    if (_mock_http_request_count < 16) {
        _mock_http_request_urls[_mock_http_request_count] = url;
        _mock_http_request_bodies[_mock_http_request_count] = body;
        _mock_http_request_header_counts[_mock_http_request_count] = _mock_http_header_count;
        for (int i = 0; i < _mock_http_header_count && i < 32; i++) {
            _mock_http_request_header_names[_mock_http_request_count][i] = _mock_http_header_names[i];
            _mock_http_request_header_values[_mock_http_request_count][i] = _mock_http_header_values[i];
        }
        _mock_http_request_count++;
    }
}

class HTTPClient {
public:
    String current_url = {};
    void begin(const String& url) {
        current_url = url;
        _mock_http_last_url = url;
        _mock_http_header_count = 0;
    }
    template <typename TClient>
    void begin(TClient& /*client*/, const String& url) {
        current_url = url;
        _mock_http_last_url = url;
        _mock_http_header_count = 0;
    }
    void useHTTP10(bool /*enable*/) {}
    void addHeader(const String& name, const String& value) {
        _mock_http_header_name = name;
        _mock_http_header_value = value;
        if (_mock_http_header_count < 32) {
            _mock_http_header_names[_mock_http_header_count] = name;
            _mock_http_header_values[_mock_http_header_count] = value;
            _mock_http_header_count++;
        }
    }
    void setTimeout(int /*ms*/) {}
    void setReuse(bool /*reuse*/) {}

    int POST(const String& body) {
        _mock_http_last_body = body;
        _mock_http_capture_request(current_url, body);
        if (_mock_http_response_pos < _mock_http_response_count) {
            _mock_http_code = _mock_http_response_codes[_mock_http_response_pos];
            _mock_http_response_body = _mock_http_response_bodies[_mock_http_response_pos];
            _mock_http_response_pos++;
        }
        return _mock_http_code;
    }

    int POST(uint8_t* body, size_t size) {
        _mock_http_last_body.assign(reinterpret_cast<const char*>(body), size);
        _mock_http_capture_request(current_url, _mock_http_last_body);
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
