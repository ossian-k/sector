#pragma once

// Host-platform stub for Arduino.h
// Provides just enough surface area for metrics.cpp / sync.cpp to compile on a PC.

#include <stdint.h>
#include <string.h>
#include <math.h>
#include <string>
#include <time.h>   // struct tm, mktime, time_t

// Thin wrapper around std::string that adds the Arduino String API used in
// the embedded source files. All std::string constructors and operators are
// inherited; operator= is added to accept std::string results from operator+.
class String : public std::string {
public:
    String() = default;
    String(const char* s) : std::string(s ? s : "") {}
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

    // Returns substring from `from` to end (or `to` if given)
    String substring(unsigned int from, unsigned int to = (unsigned int)-1) const {
        if (from >= size()) return String();
        unsigned int end = (to == (unsigned int)-1 || to > (unsigned int)size())
                         ? (unsigned int)size() : to;
        return String(substr(from, end - from));
    }
};

// millis() is backed by a global that unit tests control.
// The definition lives in each test TU (test_metrics.cpp, test_sync.cpp, etc.)
extern unsigned long _mock_millis_val;
inline unsigned long millis() { return _mock_millis_val; }
inline void delay(unsigned long) {}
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
