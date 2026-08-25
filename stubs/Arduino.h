#pragma once

// Host-platform stub for Arduino.h
// Provides just enough surface area for metrics.cpp / sync.cpp to compile on a PC.

#include <stdint.h>
#include <string.h>
#include <math.h>
#include <ctype.h>
#include <stdlib.h>
#include <string>
#include <stdio.h>
#include <time.h>   // struct tm, mktime, time_t

// Thin wrapper around std::string that adds the Arduino String API used in
// the embedded source files. All std::string constructors and operators are
// inherited; operator= is added to accept std::string results from operator+.
class String : public std::string {
public:
    String() = default;
    String(const char* s) : std::string(s ? s : "") {}
    String(char c) : std::string(1, c) {}
    String(unsigned long value) : std::string(std::to_string(value)) {}
    String(long value) : std::string(std::to_string(value)) {}
    String(unsigned int value) : std::string(std::to_string(value)) {}
    String(int value) : std::string(std::to_string(value)) {}
    String(const std::string& s) : std::string(s) {}
    String(std::string&& s) : std::string(std::move(s)) {}
    String& operator=(const char* s)        { std::string::operator=(s ? s : ""); return *this; }
    String& operator=(const std::string& s) { std::string::operator=(s); return *this; }

    bool endsWith(const char* suffix) const {
        if (!suffix) return false;
        size_t sl = strlen(suffix);
        return size() >= sl && compare(size() - sl, sl, suffix) == 0;
    }
    bool endsWith(const String& suffix) const { return endsWith(suffix.c_str()); }

    int lastIndexOf(char c) const {
        size_t pos = rfind(c);
        return (pos == std::string::npos) ? -1 : (int)pos;
    }

    int indexOf(const char* s) const {
        if (!s) return -1;
        size_t pos = find(s);
        return (pos == std::string::npos) ? -1 : (int)pos;
    }
    int indexOf(const char* s, unsigned int fromIndex) const {
        if (!s) return -1;
        size_t pos = find(s, fromIndex);
        return (pos == std::string::npos) ? -1 : (int)pos;
    }
    bool startsWith(const char* prefix) const {
        if (!prefix) return false;
        size_t pl = strlen(prefix);
        return size() >= pl && compare(0, pl, prefix) == 0;
    }

    // Returns substring from `from` to end (or `to` if given)
    String substring(unsigned int from, unsigned int to = (unsigned int)-1) const {
        if (from >= size()) return String();
        unsigned int end = (to == (unsigned int)-1 || to > (unsigned int)size())
                         ? (unsigned int)size() : to;
        return String(substr(from, end - from));
    }

    bool concat(const char* s) {
        if (!s) return true;
        append(s);
        return true;
    }
    bool concat(const String& s) {
        append(s);
        return true;
    }

    void trim() {
        size_t start = 0;
        while (start < size() && isspace(static_cast<unsigned char>((*this)[start]))) {
            start++;
        }

        size_t end = size();
        while (end > start && isspace(static_cast<unsigned char>((*this)[end - 1]))) {
            end--;
        }

        *this = substr(start, end - start);
    }

    int toInt() const {
        return empty() ? 0 : std::atoi(c_str());
    }

    bool isEmpty() const { return empty(); }

    void remove(unsigned int index) {
        if (index < size()) erase(index);
    }
    void remove(unsigned int index, unsigned int count) {
        if (index < size()) erase(index, count);
    }
};

// millis() is backed by a global that unit tests control.
// The definition lives in each test TU (test_metrics.cpp, test_sync.cpp, etc.)
extern unsigned long _mock_millis_val;
inline unsigned long millis() { return _mock_millis_val; }
inline void delay(unsigned long ms) { _mock_millis_val += ms; }
inline void yield() {}

#ifndef PI
#define PI M_PI
#endif
#ifndef radians
#define radians(x) ((x) * M_PI / 180.0)
#endif

// ── ESP32-specific time helper ───────────────────────────────────────
// On ESP32 this is provided by the Arduino framework; stub it here for
// native unit tests. Tests control the return value via these globals.
static bool  _mock_getLocalTime_result = false;
static struct tm _mock_local_time      = {};

inline bool getLocalTime(struct tm* info, uint32_t /*ms*/ = 5000) {
    if (_mock_getLocalTime_result && info) {
        *info = _mock_local_time;
        return true;
    }
    return false;
}

// ── HardwareSerial stub ──────────────────────────────────────────────
// Supports gps.cpp natively.  The RX buffer feeds bytes to gps.encode();
// the TX capture buffer records write() calls for UBX command verification.

#ifndef SERIAL_8N1
#define SERIAL_8N1 0x800001c
#endif

static uint8_t _mock_serial_rx_buf[256] = {};
static int     _mock_serial_rx_len      = 0;
static int     _mock_serial_rx_pos      = 0;
static uint8_t        _mock_serial_tx_buf[256] = {};
static int            _mock_serial_tx_len      = 0;
static unsigned long  _mock_serial_last_baud   = 0;
static unsigned long  _mock_serial_begin_history[16] = {};
static int            _mock_serial_begin_count = 0;
static void (*_mock_serial_begin_hook)(unsigned long baud) = nullptr;
static String         _mock_serial_read_string_until_value = "";
static String         _mock_serial_output = "";

class HardwareSerial {
public:
    explicit HardwareSerial(int /*uart_num*/) {}

    void begin(unsigned long baud, uint32_t /*config*/ = 0,
               int /*rx_pin*/ = -1, int /*tx_pin*/ = -1) {
        _mock_serial_last_baud = baud;
        if (_mock_serial_begin_count < (int)(sizeof(_mock_serial_begin_history) / sizeof(_mock_serial_begin_history[0]))) {
            _mock_serial_begin_history[_mock_serial_begin_count++] = baud;
        }
        if (_mock_serial_begin_hook) {
            _mock_serial_begin_hook(baud);
        }
    }

    int available() const {
        return _mock_serial_rx_len - _mock_serial_rx_pos;
    }

    int read() {
        if (_mock_serial_rx_pos < _mock_serial_rx_len)
            return (uint8_t)_mock_serial_rx_buf[_mock_serial_rx_pos++];
        return -1;
    }

    size_t write(const uint8_t* buf, size_t len) {
        for (size_t i = 0; i < len &&
             _mock_serial_tx_len < (int)sizeof(_mock_serial_tx_buf); i++) {
            _mock_serial_tx_buf[_mock_serial_tx_len++] = buf[i];
        }
        return len;
    }

    void print(const char* s) { _mock_serial_output += s ? s : ""; }
    void println(const char* s = "") {
        _mock_serial_output += s ? s : "";
        _mock_serial_output += "\n";
    }
    void println(const String& s) {
        _mock_serial_output += s;
        _mock_serial_output += "\n";
    }
    String readStringUntil(char /*terminator*/) { return _mock_serial_read_string_until_value; }

    void flush() {}

    template<typename... Args>
    void printf(const char* fmt, Args... args) {
        char buffer[256];
        int written = snprintf(buffer, sizeof(buffer), fmt, args...);
        if (written <= 0) {
            return;
        }
        if (written >= (int)sizeof(buffer)) {
            written = (int)sizeof(buffer) - 1;
        }
        _mock_serial_output += String(std::string(buffer, written));
    }
};

static HardwareSerial Serial(0);

// ── ESP32 attributes ──────────────────────────────────────────────────────────
#ifndef IRAM_ATTR
#define IRAM_ATTR
// Real firmware keeps this in RTC memory across esp_restart(); on the host
// the variable is an ordinary static, which tests reset explicitly.
#define RTC_DATA_ATTR
#endif

// ── GPIO constants ────────────────────────────────────────────────────────────
#ifndef INPUT
#define INPUT  0x01
#endif
#ifndef INPUT_PULLUP
#define INPUT_PULLUP 0x05
#endif
#ifndef OUTPUT
#define OUTPUT 0x03
#endif
#ifndef LOW
#define LOW  0
#endif
#ifndef HIGH
#define HIGH 1
#endif
#ifndef FALLING
#define FALLING 2
#endif

// ── GPIO mock state ───────────────────────────────────────────────────────────
static int  _mock_attach_interrupt_pin    = -1;
static int  _mock_attach_interrupt_mode   = -1;
static bool _mock_attach_interrupt_called = false;

struct _MockDigitalWriteCall { int pin; int value; };
static _MockDigitalWriteCall _mock_digital_writes = { -1, -1 };
static int _mock_digital_read_value = HIGH;

inline void pinMode(int /*pin*/, int /*mode*/) {}

inline void digitalWrite(int pin, int value) {
    _mock_digital_writes.pin   = pin;
    _mock_digital_writes.value = value;
}

inline int digitalRead(int /*pin*/) {
    return _mock_digital_read_value;
}

inline int digitalPinToInterrupt(int pin) { return pin; }

inline void attachInterrupt(int pin, void (*/*isr*/)(), int mode) {
    _mock_attach_interrupt_pin    = pin;
    _mock_attach_interrupt_mode   = mode;
    _mock_attach_interrupt_called = true;
}

// ── ADC stubs ─────────────────────────────────────────────────────────────────
typedef enum { ADC_0db = 0, ADC_2_5db = 1, ADC_6db = 2, ADC_11db = 3 } adc_attenuation_t;

static int  _mock_adc_value          = 4095;  // default: rail healthy (above threshold)
static bool _mock_analog_set_atten_called = false;

inline int  analogRead(int /*pin*/)                      { return _mock_adc_value; }
inline void analogSetAttenuation(adc_attenuation_t /*a*/) { _mock_analog_set_atten_called = true; }
