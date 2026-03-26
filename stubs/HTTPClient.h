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
        return _mock_http_code;
    }

    int POST(uint8_t* body, size_t size) {
        _mock_http_last_body.assign(reinterpret_cast<const char*>(body), size);
        return _mock_http_code;
    }

    String getString() const {
        return _mock_http_response_body;
    }

    void end() {}
};
