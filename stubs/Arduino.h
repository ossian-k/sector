#pragma once

// Host-platform stub for Arduino.h
// Provides just enough surface area for metrics.cpp to compile on a PC.

#include <stdint.h>
#include <string.h>
#include <math.h>
#include <string>

// Thin wrapper around std::string that adds the Arduino String API used in
// the embedded source files (endsWith). All std::string constructors and
// operators are inherited; operator= is added to accept std::string results
// from operator+ without a temporary.
class String : public std::string {
public:
    String() = default;
    String(const char* s) : std::string(s ? s : "") {}
    String(const std::string& s) : std::string(s) {}
    String(std::string&& s) : std::string(std::move(s)) {}
    String& operator=(const std::string& s) { std::string::operator=(s); return *this; }

    bool endsWith(const char* suffix) const {
        if (!suffix) return false;
        size_t sl = strlen(suffix);
        return size() >= sl && compare(size() - sl, sl, suffix) == 0;
    }
    bool endsWith(const String& suffix) const { return endsWith(suffix.c_str()); }
};

// millis() is backed by a global that unit tests control.
// The definition lives in test/test_metrics.cpp (the only TU in the test build).
extern unsigned long _mock_millis_val;
inline unsigned long millis() { return _mock_millis_val; }
inline void delay(unsigned long) {}

#ifndef PI
#define PI M_PI
#endif
#ifndef radians
#define radians(x) ((x) * M_PI / 180.0)
#endif
