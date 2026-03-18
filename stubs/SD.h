#pragma once
#include "Arduino.h"
#include <cstdarg>
#include <cstdio>
#include <cstring>

// Host-platform stub for the Arduino SD library.
// Supports write-capture for writeRecord tests and controllable read content
// for the sync state-machine tests.

#define FILE_READ   0
#define FILE_WRITE  1
#define FILE_APPEND 2

// ── Write-capture globals (used by test_accel / test_metrics) ────────
static char _sd_capture_buf[1024] = {};
static int  _sd_capture_len       = 0;

// ── Read-mock globals (used by test_sync) ────────────────────────────
// Set _sd_mock_read_content to a C string to make FILE_READ opens succeed.
// Leave as nullptr (default) to keep FILE_READ opens returning invalid.
static const char* _sd_mock_read_content = nullptr;
static int         _sd_mock_content_len  = 0;
static int         _sd_mock_read_pos     = 0;   // controlled by seek() / readStringUntil()

struct File {
    bool _open;
    bool _is_read;   // true when opened with FILE_READ against mock content

    File() : _open(false), _is_read(false) {}
    explicit File(bool open, bool is_read = false) : _open(open), _is_read(is_read) {}

    explicit operator bool() const { return _open; }

    // ── Write path (used by writeRecord) ─────────────────────────────
    int printf(const char* fmt, ...) {
        if (!_open || _is_read) return 0;
        va_list ap;
        va_start(ap, fmt);
        int n = vsnprintf(_sd_capture_buf + _sd_capture_len,
                          (int)sizeof(_sd_capture_buf) - _sd_capture_len, fmt, ap);
        va_end(ap);
        if (n > 0) _sd_capture_len += n;
        return n;
    }

    // ── Read path (used by sync state machine) ────────────────────────
    bool available() const {
        if (!_open || !_is_read) return false;
        return _sd_mock_read_pos < _sd_mock_content_len;
    }

    void seek(uint32_t pos) {
        if (_is_read) _sd_mock_read_pos = (int)pos;
    }

    uint32_t position() const {
        return _is_read ? (uint32_t)_sd_mock_read_pos : 0;
    }

    // Returns the next line (without terminator); advances position past it.
    String readStringUntil(char terminator) {
        if (!_open || !_is_read) return String();
        std::string result;
        while (_sd_mock_read_pos < _sd_mock_content_len) {
            char c = _sd_mock_read_content[_sd_mock_read_pos++];
            if (c == terminator) break;
            result += c;
        }
        return String(result);
    }

    // Reads the entire remaining content as a String (used by uploadMetricsFile).
    String readString() {
        if (!_open || !_is_read || !_sd_mock_read_content) return String();
        std::string result(_sd_mock_read_content + _sd_mock_read_pos,
                           (size_t)(_sd_mock_content_len - _sd_mock_read_pos));
        _sd_mock_read_pos = _sd_mock_content_len;
        return String(result);
    }

    void close() {}
    String name() const { return String(); }
    File openNextFile() { return File(false); }

    static void reset()           { _sd_capture_len = 0; _sd_capture_buf[0] = '\0'; }
    static const char* captured() { return _sd_capture_buf; }
};

class SPIClass;  // forward declaration — defined in stubs/SPI.h

class SDClass {
public:
    File open(const String& /*p*/, int mode = FILE_READ) {
        if (mode == FILE_READ) {
            // Return a valid read File only when mock content has been set.
            if (_sd_mock_read_content && _sd_mock_content_len > 0) {
                return File(true, /*is_read=*/true);
            }
            return File(false);
        }
        return File(mode == FILE_WRITE || mode == FILE_APPEND);
    }
    File open(const char* p, int mode = FILE_READ) {
        return open(String(p), mode);
    }
    bool   begin(uint8_t /*cs*/)                    { return true;       }
    bool   begin(uint8_t /*cs*/, SPIClass& /*spi*/) { return true;       }
    bool   exists(const char* /*p*/)                { return false;      }
    bool   mkdir (const char* /*p*/)                { return true;       }
    bool   rename(const char* /*a*/, const char* /*b*/) { return true;   }
    uint64_t totalBytes()                           { return 8ULL << 30; }
    uint64_t usedBytes ()                           { return 0;          }
};

// Instance definition lives in each test TU.
extern SDClass SD;
