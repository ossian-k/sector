#pragma once
#include "Arduino.h"

// Host-platform stub for the ESP32 Preferences (NVS) library.
// Uses fixed-size parallel arrays instead of std::map to avoid MinGW CRT issues.

#define PREFS_MAX_ENTRIES 16

struct _PrefsStrEntry {
    char    key[32];
    String  value;
    bool    used;
};
struct _PrefsUintEntry {
    char     key[32];
    uint32_t value;
    bool     used;
};

static _PrefsStrEntry  _mock_prefs_str[PREFS_MAX_ENTRIES];
static _PrefsUintEntry _mock_prefs_uint[PREFS_MAX_ENTRIES];
static bool _mock_prefs_fail_put_uint = false;

// Called from setUp() to reset the store between tests.
static void _prefs_clear() {
    _mock_prefs_fail_put_uint = false;
    for (int i = 0; i < PREFS_MAX_ENTRIES; i++) {
        _mock_prefs_str[i].used  = false;
        _mock_prefs_uint[i].used = false;
    }
}

static int _prefs_str_find(const char* key) {
    for (int i = 0; i < PREFS_MAX_ENTRIES; i++)
        if (_mock_prefs_str[i].used && strcmp(_mock_prefs_str[i].key, key) == 0) return i;
    return -1;
}
static int _prefs_uint_find(const char* key) {
    for (int i = 0; i < PREFS_MAX_ENTRIES; i++)
        if (_mock_prefs_uint[i].used && strcmp(_mock_prefs_uint[i].key, key) == 0) return i;
    return -1;
}
static int _prefs_str_alloc() {
    for (int i = 0; i < PREFS_MAX_ENTRIES; i++)
        if (!_mock_prefs_str[i].used) return i;
    return 0;  // overwrite slot 0 if full
}
static int _prefs_uint_alloc() {
    for (int i = 0; i < PREFS_MAX_ENTRIES; i++)
        if (!_mock_prefs_uint[i].used) return i;
    return 0;
}

// Test helper: read back a stored uint (used in assertions).
static uint32_t _prefs_get_uint(const char* key) {
    int i = _prefs_uint_find(key);
    return i >= 0 ? _mock_prefs_uint[i].value : 0;
}
static String _prefs_get_str(const char* key) {
    int i = _prefs_str_find(key);
    return i >= 0 ? _mock_prefs_str[i].value : String();
}

class Preferences {
public:
    bool begin(const char* /*ns*/, bool /*readOnly*/ = true) { return true; }
    void end() {}

    bool isKey(const char* key) const {
        return _prefs_str_find(key) >= 0 || _prefs_uint_find(key) >= 0;
    }

    String getString(const char* key, const String& def = String()) const {
        int i = _prefs_str_find(key);
        return i >= 0 ? _mock_prefs_str[i].value : def;
    }

    bool putString(const char* key, const String& value) {
        int i = _prefs_str_find(key);
        if (i < 0) {
            i = _prefs_str_alloc();
            strncpy(_mock_prefs_str[i].key, key, sizeof(_mock_prefs_str[i].key) - 1);
            _mock_prefs_str[i].key[sizeof(_mock_prefs_str[i].key) - 1] = '\0';
            _mock_prefs_str[i].used = true;
        }
        _mock_prefs_str[i].value = value;
        return true;
    }

    bool remove(const char* key) {
        int i = _prefs_str_find(key);
        if (i >= 0) {
            _mock_prefs_str[i].used = false;
            _mock_prefs_str[i].value = String();
        }

        int j = _prefs_uint_find(key);
        if (j >= 0) {
            _mock_prefs_uint[j].used = false;
            _mock_prefs_uint[j].value = 0;
        }
        return true;
    }

    uint32_t getUInt(const char* key, uint32_t def = 0) const {
        int i = _prefs_uint_find(key);
        return i >= 0 ? _mock_prefs_uint[i].value : def;
    }

    bool putUInt(const char* key, uint32_t value) {
        if (_mock_prefs_fail_put_uint) return false;
        int i = _prefs_uint_find(key);
        if (i < 0) {
            i = _prefs_uint_alloc();
            strncpy(_mock_prefs_uint[i].key, key, sizeof(_mock_prefs_uint[i].key) - 1);
            _mock_prefs_uint[i].key[sizeof(_mock_prefs_uint[i].key) - 1] = '\0';
            _mock_prefs_uint[i].used = true;
        }
        _mock_prefs_uint[i].value = value;
        return true;
    }
};
