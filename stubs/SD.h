#pragma once
#include "Arduino.h"
#include <cstdarg>
#include <cstdio>
#include <cstring>

// Host-platform stub for the Arduino SD library.
// Extended to support output capture for writeRecord unit tests.

#define FILE_READ   0
#define FILE_WRITE  1
#define FILE_APPEND 2

// Per-TU capture buffer — each test binary gets its own copy via static linkage.
// test_accel uses it; test_metrics includes this header but never calls printf.
static char _sd_capture_buf[1024] = {};
static int  _sd_capture_len       = 0;

struct File {
    bool _open;

    File() : _open(false) {}
    explicit File(bool open) : _open(open) {}

    explicit operator bool() const { return _open; }

    int printf(const char* fmt, ...) {
        if (!_open) return 0;
        va_list ap;
        va_start(ap, fmt);
        int n = vsnprintf(_sd_capture_buf + _sd_capture_len,
                          (int)sizeof(_sd_capture_buf) - _sd_capture_len, fmt, ap);
        va_end(ap);
        if (n > 0) _sd_capture_len += n;
        return n;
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
    // Returns a valid File only for write/append opens (used by writeRecord).
    // Read/directory opens return an invalid File so directory-iteration loops
    // exit immediately without requiring a full stub implementation.
    File open(const String& /*p*/, int mode = FILE_READ) {
        return File(mode == FILE_WRITE || mode == FILE_APPEND);
    }
    File open(const char* /*p*/, int mode = FILE_READ) {
        return File(mode == FILE_WRITE || mode == FILE_APPEND);
    }
    bool   begin(uint8_t /*cs*/)                    { return true;       }
    bool   begin(uint8_t /*cs*/, SPIClass& /*spi*/) { return true;       }
    bool   exists(const char* /*p*/)                { return false;      }
    bool   mkdir (const char* /*p*/)                { return true;       }
    bool   rename(const char* /*a*/, const char* /*b*/) { return true;   }
    uint64_t totalBytes()                           { return 8ULL << 30; }
    uint64_t usedBytes ()                           { return 0;          }
};

// Instance definition lives in the test TU (test_metrics.cpp or test_accel.cpp).
extern SDClass SD;
