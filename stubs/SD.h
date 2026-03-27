#pragma once
#include "Arduino.h"
#include <cstdarg>
#include <cstdio>
#include <cstring>

// Host-platform stub for the Arduino SD library.
// Supports:
//   • write-capture  (writeRecord tests in test_accel / test_storage)
//   • read-mock      (sync state-machine tests in test_sync)
//   • directory mock (countUnsyncedFiles / getUnsyncedFiles tests in test_storage)
//   • rename mock    (markFileSynced tests in test_storage)

#define FILE_READ   0
#define FILE_WRITE  1
#define FILE_APPEND 2

// ── Write-capture globals ─────────────────────────────────────────────
static char _sd_capture_buf[1024] = {};
static int  _sd_capture_len       = 0;

// ── Read-mock globals ─────────────────────────────────────────────────
// Set _sd_mock_read_content to a C string to make FILE_READ opens succeed.
// Leave as nullptr (default) to keep FILE_READ opens returning invalid.
static const char* _sd_mock_read_content = nullptr;
static int         _sd_mock_content_len  = 0;
static int         _sd_mock_read_pos     = 0;

// ── Directory mock globals ────────────────────────────────────────────
// Populate _mock_dir_entries[0.._mock_dir_entry_count-1] with the basenames
// of files the mock directory should contain.  SDClass::open() resets
// _mock_dir_entry_pos to 0 each time the dir is opened.

struct MockDirEntry {
    const char* name;   // basename only (e.g. "2026-03-17.log")
    bool        isDir;
};

static MockDirEntry _mock_dir_entries[32] = {};
static int          _mock_dir_entry_count = 0;
static int          _mock_dir_entry_pos   = 0;

// ── Rename mock globals ───────────────────────────────────────────────
static char _mock_rename_src[256] = {};
static char _mock_rename_dst[256] = {};
static bool _mock_rename_called   = false;
static bool _mock_rename_result   = true;
static bool _mock_exists_result   = false;

// ── File ─────────────────────────────────────────────────────────────

struct File {
    bool   _open;
    bool   _is_read;   // true when opened with FILE_READ against mock content
    bool   _is_dir;    // true when opened as a directory (dir-entry iteration)
    String _entry_name;

    File() : _open(false), _is_read(false), _is_dir(false) {}
    explicit File(bool open, bool is_read = false, bool is_dir = false)
        : _open(open), _is_read(is_read), _is_dir(is_dir) {}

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

    // Reads the entire remaining content as a String.
    String readString() {
        if (!_open || !_is_read || !_sd_mock_read_content) return String();
        std::string result(_sd_mock_read_content + _sd_mock_read_pos,
                           (size_t)(_sd_mock_content_len - _sd_mock_read_pos));
        _sd_mock_read_pos = _sd_mock_content_len;
        return String(result);
    }

    // ── Directory path (used by countUnsyncedFiles / getUnsyncedFiles) ─
    File openNextFile() {
        if (_is_dir && _mock_dir_entry_pos < _mock_dir_entry_count) {
            File f(true, /*is_read=*/false, /*is_dir=*/false);
            f._entry_name = String(_mock_dir_entries[_mock_dir_entry_pos].name);
            _mock_dir_entry_pos++;
            return f;
        }
        return File(false);
    }

    // Returns the basename set when this File was produced by openNextFile().
    String name() const { return _entry_name; }

    void close() {}

    // Reset the write-capture buffer (backward-compatible, called by test_accel
    // and test_sync setUp()).
    static void reset()           { _sd_capture_len = 0; _sd_capture_buf[0] = '\0'; }
    static const char* captured() { return _sd_capture_buf; }
};

// ─────────────────────────────────────────────────────────────────────

class SPIClass;  // forward declaration — defined in stubs/SPI.h

class SDClass {
public:
    File open(const String& /*p*/, int mode = FILE_READ) {
        if (mode == FILE_READ) {
            // Read-mock content takes priority (used by test_sync).
            if (_sd_mock_read_content && _sd_mock_content_len > 0) {
                return File(true, /*is_read=*/true);
            }
            // Directory mock (used by test_storage).
            if (_mock_dir_entry_count > 0) {
                _mock_dir_entry_pos = 0;
                return File(true, /*is_read=*/false, /*is_dir=*/true);
            }
            return File(false);
        }
        return File(mode == FILE_WRITE || mode == FILE_APPEND);
    }
    File open(const char* p, int mode = FILE_READ) {
        return open(String(p), mode);
    }

    bool begin(uint8_t /*cs*/)                    { return true;       }
    bool begin(uint8_t /*cs*/, SPIClass& /*spi*/) { return true;       }
    bool exists(const char* /*p*/)                { return _mock_exists_result; }
    bool mkdir (const char* /*p*/)                { return true;       }

    bool rename(const char* src, const char* dst) {
        strncpy(_mock_rename_src, src, sizeof(_mock_rename_src) - 1);
        _mock_rename_src[sizeof(_mock_rename_src) - 1] = '\0';
        strncpy(_mock_rename_dst, dst, sizeof(_mock_rename_dst) - 1);
        _mock_rename_dst[sizeof(_mock_rename_dst) - 1] = '\0';
        _mock_rename_called = true;
        return _mock_rename_result;
    }

    uint64_t totalBytes()   { return 8ULL << 30; }
    uint64_t usedBytes()    { return 0;          }

    // Full reset — clears all mock state.  Call from test_storage setUp().
    void reset() {
        _sd_capture_len       = 0;
        _sd_capture_buf[0]    = '\0';
        _sd_mock_read_content = nullptr;
        _sd_mock_content_len  = 0;
        _sd_mock_read_pos     = 0;
        _mock_dir_entry_count = 0;
        _mock_dir_entry_pos   = 0;
        _mock_rename_src[0]   = '\0';
        _mock_rename_dst[0]   = '\0';
        _mock_rename_called   = false;
        _mock_rename_result   = true;
        _mock_exists_result   = false;
    }
};

// Instance definition lives in each test TU.
extern SDClass SD;
