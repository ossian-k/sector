#pragma once
#include "Arduino.h"
#include <cstdarg>
#include <cstdio>
#include <cstring>

#define FILE_READ   0
#define FILE_WRITE  1
#define FILE_APPEND 2

static char _sd_capture_buf[8192] = {};
static int  _sd_capture_len       = 0;

static const char* _sd_mock_read_content = nullptr;
static int         _sd_mock_content_len  = 0;
static int         _sd_mock_read_pos     = 0;

struct MockDirEntry {
    const char* name;
    bool        isDir;
};

static MockDirEntry _mock_dir_entries[64] = {};
static int          _mock_dir_entry_count = 0;
static int          _mock_dir_entry_pos   = 0;

// Counts how many times SD.open() has (re)opened the shared _mock_dir_entries
// listing as a directory — mirrors the real SD library's "no persistent
// cursor" cost (SD.open(dir) + N calls to openNextFile() to skip to an
// offset, repeated per page call) closely enough to let tests assert that a
// pagination scheme doesn't re-walk from the start more often than expected.
static int _mock_dir_reopen_count = 0;

// ── Simulated I/O cost ────────────────────────────────────────────────────
// The host clock is manual (_mock_millis_val), so on this double every SD
// operation is free and instantaneous — which makes any deadline-governed
// loop untestable: it never sees its deadline expire and always runs to its
// redundant count cap instead. These advance the mock clock the way real SD
// latency would. Both default to 0, so every test that doesn't opt in behaves
// exactly as before.
static unsigned long _mock_sd_read_cost_ms = 0;   // per File::read() call
static unsigned long _mock_dir_scan_cost_ms = 0;  // per directory (re)open

// Counts File::read() calls, so a test can bound how much a drain re-reads
// (e.g. a post-rewind rescan that re-reads from record 0 every time).
static unsigned long _mock_raw_read_count = 0;

// File::flush() calls, so an ACK can be told apart from the SD flush that
// used to be welded to it.
static int _mock_flush_calls = 0;
// Optional deterministic short-write injection. -1 disables it; 0 fails the
// next write; positive values count successful write calls before failure.
static int _mock_write_fail_after = -1;

// ── Simulated card quality vs SPI clock ──────────────────────────────────
// initSD() walks a clock ladder and qualifies each rung with a 16 KiB
// write/readback/CRC probe, so a card double has to be able to behave
// *differently at different clocks* - that is the whole point of the ladder.
// Each knob is a ceiling: at or below it the card behaves; above it the
// named stage fails. All default to "perfect at any clock", so tests that
// never set them are unaffected.
static uint32_t _mock_sd_mount_max_hz   = 0xFFFFFFFFu;  // SD.begin() fails above this
static uint32_t _mock_sd_write_max_hz   = 0xFFFFFFFFu;  // writes fail above this
static uint32_t _mock_sd_readback_max_hz = 0xFFFFFFFFu; // readback corrupts above this
// Clock the card is currently mounted at; 0 when unmounted.
static uint32_t _mock_sd_mounted_hz = 0;
// Every frequency SD.begin() was asked for, in order, so a test can assert
// the ladder's sequence, its cap and its deduplication directly.
static uint32_t _mock_sd_begin_attempts[16] = {};
static int      _mock_sd_begin_attempt_count = 0;

extern unsigned long _mock_millis_val;
static void _mock_sd_charge(unsigned long ms) { _mock_millis_val += ms; }

// Per-path directory registry: additive to the single shared listing above.
// Tests that need multiple distinct directories "open" at once (e.g. the
// gateway's per-source relay subdirectories) register entries per path with
// _mock_set_dir(); SD.open() on an unregistered path falls back to the
// legacy shared _mock_dir_entries listing so existing single-directory tests
// are unaffected.
struct MockPathDir {
    String      path;
    MockDirEntry entries[32];
    int          count = 0;
};

static MockPathDir _mock_path_dirs[8] = {};
static int         _mock_path_dir_count = 0;

static int _findMockPathDirIndex(const String &path) {
    for (int i = 0; i < _mock_path_dir_count; i++) {
        if (_mock_path_dirs[i].path == path) return i;
    }
    return -1;
}

static void _mock_set_dir(const String &path, const char* const* names, int count) {
    int idx = _findMockPathDirIndex(path);
    if (idx < 0) {
        if (_mock_path_dir_count >= (int)(sizeof(_mock_path_dirs) / sizeof(_mock_path_dirs[0]))) return;
        idx = _mock_path_dir_count++;
        _mock_path_dirs[idx].path = path;
    }
    int n = count < (int)(sizeof(_mock_path_dirs[idx].entries) / sizeof(_mock_path_dirs[idx].entries[0]))
                ? count
                : (int)(sizeof(_mock_path_dirs[idx].entries) / sizeof(_mock_path_dirs[idx].entries[0]));
    for (int i = 0; i < n; i++) {
        _mock_path_dirs[idx].entries[i].name = names[i];
        _mock_path_dirs[idx].entries[i].isDir = false;
    }
    _mock_path_dirs[idx].count = n;
}

static char _mock_rename_src[256] = {};
static char _mock_rename_dst[256] = {};
static bool _mock_rename_called   = false;
static bool _mock_rename_result   = true;
static bool _mock_exists_result   = false;
// Arduino-ESP32 VFSFileImpl's cached stat is uninitialised immediately after
// it creates a file with fopen("w"). Tests can enable this to make File::size
// reproduce the target-library bug and pin code away from depending on it.
static bool _mock_fresh_write_size_is_stale = false;

struct MockStoredFile {
    String path;
    String content;
    bool exists = false;
};

static MockStoredFile _mock_files[64] = {};
static int _mock_file_count = 0;

static int _findMockFileIndex(const String& path) {
    for (int i = 0; i < _mock_file_count; i++) {
        if (_mock_files[i].exists && _mock_files[i].path == path) return i;
    }
    return -1;
}

// Real SD/FS directory-listing entries are already-open file handles, so
// real code reads their size directly (File::size()) rather than reopening
// by path. The directory-listing mocks below (_mock_dir_entries/
// _mock_path_dirs) only ever stored a bare name, so any test relying on an
// entry's size() silently got 0 — matched by looking up a real mock file
// (created via SD.open(path, FILE_WRITE)) whose path ends in this basename.
static int _findMockFileIndexByBasename(const String& name) {
    for (int i = 0; i < _mock_file_count; i++) {
        if (!_mock_files[i].exists) continue;
        const String& p = _mock_files[i].path;
        int slash = p.lastIndexOf('/');
        String base = (slash >= 0) ? p.substring((unsigned int)slash + 1) : p;
        if (base == name) return i;
    }
    return -1;
}

// SD.remove() only clears a slot's `exists` flag, so a create/remove/recreate
// cycle on one path used to consume a fresh slot every time and permanently
// leak the old one. That is not an exotic access pattern: the catalogue's WAL
// deliberately removes and rewrites its two fixed slots on every commit, so a
// 64-entry table ran dry after ~60 commits and SD.open() started failing
// mid-test even though only a handful of files were ever live at once. Reclaim
// removed slots once the table is full, matching a real card freeing the space
// a deleted file held. Reclamation is deliberately lazy rather than
// first-fit: until the table fills, slot assignment is identical to before,
// so directory-listing order in existing tests is unchanged.
static int _ensureMockFile(const String& path) {
    int idx = _findMockFileIndex(path);
    if (idx >= 0) return idx;
    if (_mock_file_count >= (int)(sizeof(_mock_files) / sizeof(_mock_files[0]))) {
        for (int i = 0; i < _mock_file_count; i++) {
            if (_mock_files[i].exists) continue;
            _mock_files[i].path = path;
            _mock_files[i].content = String();
            _mock_files[i].exists = true;
            return i;
        }
        return -1;
    }
    idx = _mock_file_count++;
    _mock_files[idx].path = path;
    _mock_files[idx].content = String();
    _mock_files[idx].exists = true;
    return idx;
}

struct File {
    bool   _open = false;
    bool   _is_dir = false;
    int    _mode = FILE_READ;
    int    _pos = 0;
    int    _file_index = -1;
    int    _path_dir_index = -1;  // >=0 when this is a directory from the per-path registry
    int    _path_dir_pos = 0;
    String _entry_name;
    bool   _fresh_write = false;

    File() = default;
    explicit File(bool open, bool isDir = false) : _open(open), _is_dir(isDir) {}

    explicit operator bool() const { return _open; }

    int printf(const char* fmt, ...) {
        if (!_open || _is_dir || _file_index < 0) return 0;
        char buf[1024];
        va_list ap;
        va_start(ap, fmt);
        int n = vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        if (n <= 0) return n;
        if (_mode == FILE_APPEND) {
            _mock_files[_file_index].content += String(buf);
        } else {
            _mock_files[_file_index].content = String(buf);
        }
        strncpy(_sd_capture_buf, _mock_files[_file_index].content.c_str(), sizeof(_sd_capture_buf) - 1);
        _sd_capture_buf[sizeof(_sd_capture_buf) - 1] = '\0';
        _sd_capture_len = (int)strlen(_sd_capture_buf);
        _pos = (int)_mock_files[_file_index].content.length();
        return n;
    }

    size_t write(const uint8_t* buf, size_t len) {
        if (!_open || _is_dir || _file_index < 0) return 0;
        if (_mock_write_fail_after == 0) return 0;
        if (_mock_write_fail_after > 0) --_mock_write_fail_after;
        if (_mock_sd_mounted_hz > _mock_sd_write_max_hz) return 0;
        String chunk(std::string(reinterpret_cast<const char*>(buf), len));
        if (_mode == FILE_APPEND && _pos >= (int)_mock_files[_file_index].content.length()) {
            _mock_files[_file_index].content += chunk;
        } else {
            String& content = _mock_files[_file_index].content;
            if (_pos > (int)content.length()) {
                content.append((size_t)(_pos - content.length()), '\0');
            }
            content.replace((size_t)_pos, len, chunk);
        }
        _pos += (int)len;
        size_t contentLen = _mock_files[_file_index].content.length();
        size_t copyLen = contentLen < sizeof(_sd_capture_buf) ? contentLen : sizeof(_sd_capture_buf);
        memcpy(_sd_capture_buf, _mock_files[_file_index].content.c_str(), copyLen);
        _sd_capture_len = (int)copyLen;
        return len;
    }

    int read(uint8_t* buf, size_t len) {
        if (!_open || _is_dir) return -1;
        _mock_raw_read_count++;
        if (_mock_sd_read_cost_ms) _mock_sd_charge(_mock_sd_read_cost_ms);
        const String* content = nullptr;
        if (_file_index >= 0) {
            content = &_mock_files[_file_index].content;
        } else if (_sd_mock_read_content) {
            size_t remaining = (size_t)(_sd_mock_content_len - _sd_mock_read_pos);
            size_t copyLen = remaining < len ? remaining : len;
            memcpy(buf, _sd_mock_read_content + _sd_mock_read_pos, copyLen);
            _sd_mock_read_pos += (int)copyLen;
            return (int)copyLen;
        }

        if (!content) return -1;
        size_t remaining = content->length() > (size_t)_pos ? content->length() - (size_t)_pos : 0;
        size_t copyLen = remaining < len ? remaining : len;
        memcpy(buf, content->c_str() + _pos, copyLen);
        // A marginal card at too high a clock returns the right *number* of
        // bytes but the wrong ones, which is exactly what the qualification
        // probe's CRC comparison exists to catch. Flipping one bit models
        // that far better than a short read, which would be caught earlier by
        // the length check instead.
        if (copyLen > 0 && _mock_sd_mounted_hz > _mock_sd_readback_max_hz) buf[0] ^= 0xFFu;
        _pos += (int)copyLen;
        return (int)copyLen;
    }

    bool available() const {
        if (!_open) return false;
        if (_is_dir) return false;
        if (_file_index >= 0) return _pos < (int)_mock_files[_file_index].content.length();
        return _sd_mock_read_content && _sd_mock_read_pos < _sd_mock_content_len;
    }

    void seek(uint32_t pos) {
        if (_file_index >= 0) _pos = (int)pos;
        else _sd_mock_read_pos = (int)pos;
    }

    uint32_t position() const {
        if (_file_index >= 0) return (uint32_t)_pos;
        return (uint32_t)_sd_mock_read_pos;
    }

    uint32_t size() const {
        if (_fresh_write && _mock_fresh_write_size_is_stale) return 0xDEADBEEFu;
        if (_file_index >= 0) return (uint32_t)_mock_files[_file_index].content.length();
        return (uint32_t)_sd_mock_content_len;
    }

    String readStringUntil(char terminator) {
        if (!_open || _is_dir) return String();
        std::string result;
        while (available()) {
            char c;
            if (_file_index >= 0) c = _mock_files[_file_index].content[(size_t)_pos++];
            else c = _sd_mock_read_content[_sd_mock_read_pos++];
            if (c == terminator) break;
            result += c;
        }
        return String(result);
    }

    String readString() {
        if (!_open || _is_dir) return String();
        if (_file_index >= 0) {
            String result = _mock_files[_file_index].content.substring((unsigned int)_pos);
            _pos = (int)_mock_files[_file_index].content.length();
            return result;
        }
        if (!_sd_mock_read_content) return String();
        std::string result(_sd_mock_read_content + _sd_mock_read_pos,
                           (size_t)(_sd_mock_content_len - _sd_mock_read_pos));
        _sd_mock_read_pos = _sd_mock_content_len;
        return String(result);
    }

    File openNextFile() {
        if (_is_dir && _path_dir_index >= 0) {
            MockPathDir &dir = _mock_path_dirs[_path_dir_index];
            if (_path_dir_pos < dir.count) {
                File f(true, false);
                f._entry_name = String(dir.entries[_path_dir_pos].name);
                f._file_index = _findMockFileIndexByBasename(f._entry_name);
                _path_dir_pos++;
                return f;
            }
            return File(false);
        }
        if (_is_dir && _mock_dir_entry_pos < _mock_dir_entry_count) {
            File f(true, false);
            f._entry_name = String(_mock_dir_entries[_mock_dir_entry_pos].name);
            f._file_index = _findMockFileIndexByBasename(f._entry_name);
            _mock_dir_entry_pos++;
            return f;
        }
        return File(false);
    }

    String name() const { return _entry_name; }
    // Counted so a test can tell an ACK apart from the SD flush that used to
    // be welded to it (gateway_store.cpp throttles the two independently now).
    void flush() { _mock_flush_calls++; }
    void close() {}

    static void reset() {
        _sd_capture_len = 0;
        _sd_capture_buf[0] = '\0';
        _sd_mock_read_content = nullptr;
        _sd_mock_content_len = 0;
        _sd_mock_read_pos = 0;
        _mock_dir_entry_count = 0;
        _mock_dir_entry_pos = 0;
        _mock_dir_reopen_count = 0;
        _mock_path_dir_count = 0;
        _mock_rename_src[0] = '\0';
        _mock_rename_dst[0] = '\0';
        _mock_rename_called = false;
        _mock_rename_result = true;
        _mock_exists_result = false;
        _mock_fresh_write_size_is_stale = false;
        _mock_file_count = 0;
        _mock_sd_read_cost_ms = 0;
        _mock_dir_scan_cost_ms = 0;
        _mock_raw_read_count = 0;
        _mock_flush_calls = 0;
        _mock_write_fail_after = -1;
        _mock_sd_mount_max_hz = 0xFFFFFFFFu;
        _mock_sd_write_max_hz = 0xFFFFFFFFu;
        _mock_sd_readback_max_hz = 0xFFFFFFFFu;
        _mock_sd_mounted_hz = 0;
        _mock_sd_begin_attempt_count = 0;
    }

    static const char* captured() { return _sd_capture_buf; }
    static int capturedLen() { return _sd_capture_len; }
};

class SPIClass;

class SDClass {
public:
    File open(const String& path, int mode = FILE_READ) {
        if (mode == FILE_READ) {
            int idx = _findMockFileIndex(path);
            if (idx >= 0) {
                File f(true, false);
                f._mode = mode;
                f._file_index = idx;
                return f;
            }
            int dirIdx = _findMockPathDirIndex(path);
            if (dirIdx >= 0) {
                if (_mock_dir_scan_cost_ms) _mock_sd_charge(_mock_dir_scan_cost_ms);
                File f(true, true);
                f._path_dir_index = dirIdx;
                f._path_dir_pos = 0;
                return f;
            }
            if (_sd_mock_read_content && _sd_mock_content_len > 0) {
                return File(true, false);
            }
            if (_mock_dir_entry_count > 0) {
                _mock_dir_entry_pos = 0;
                _mock_dir_reopen_count++;
                if (_mock_dir_scan_cost_ms) _mock_sd_charge(_mock_dir_scan_cost_ms);
                return File(true, true);
            }
            return File(false);
        }

        const bool existed = _findMockFileIndex(path) >= 0;
        int idx = _ensureMockFile(path);
        if (idx < 0) return File(false);
        if (mode == FILE_WRITE) {
            _mock_files[idx].content = String();
        }
        File f(true, false);
        f._mode = mode;
        f._file_index = idx;
        f._pos = (mode == FILE_APPEND) ? (int)_mock_files[idx].content.length() : 0;
        f._fresh_write = (mode == FILE_WRITE && !existed);
        return f;
    }

    File open(const char* p, int mode = FILE_READ) { return open(String(p), mode); }
    File open(const String& path, const char* mode) {
        if (!mode || strcmp(mode, "r+") != 0) return File(false);
        const int idx = _findMockFileIndex(path);
        if (idx < 0) return File(false);
        File f(true, false);
        f._mode = 3;  // update in place: neither truncate nor force append
        f._file_index = idx;
        f._pos = 0;
        return f;
    }
    File open(const char* path, const char* mode) { return open(String(path), mode); }
    bool begin(uint8_t /*cs*/) { return true; }
    bool begin(uint8_t /*cs*/, SPIClass& /*spi*/) { return true; }
    bool begin(uint8_t /*cs*/, SPIClass& /*spi*/, uint32_t /*frequency*/) { return true; }
    bool begin(uint8_t /*cs*/, SPIClass& /*spi*/, uint32_t frequency, const char* /*mountpoint*/,
               uint8_t /*max_files*/ = 5, bool /*format_if_empty*/ = false) {
        if (_mock_sd_begin_attempt_count <
            (int)(sizeof(_mock_sd_begin_attempts) / sizeof(_mock_sd_begin_attempts[0]))) {
            _mock_sd_begin_attempts[_mock_sd_begin_attempt_count++] = frequency;
        }
        if (frequency > _mock_sd_mount_max_hz) {
            _mock_sd_mounted_hz = 0;
            return false;
        }
        _mock_sd_mounted_hz = frequency;
        return true;
    }
    void end() { _mock_sd_mounted_hz = 0; }
    bool exists(const char* p) {
        return _mock_exists_result || _findMockFileIndex(String(p)) >= 0 ||
               _findMockPathDirIndex(String(p)) >= 0;
    }
    bool mkdir(const char* /*p*/) { return true; }

    bool remove(const char* p) {
        int idx = _findMockFileIndex(String(p));
        if (idx < 0) return false;
        _mock_files[idx].exists = false;
        return true;
    }

    bool rename(const char* src, const char* dst) {
        strncpy(_mock_rename_src, src, sizeof(_mock_rename_src) - 1);
        _mock_rename_src[sizeof(_mock_rename_src) - 1] = '\0';
        strncpy(_mock_rename_dst, dst, sizeof(_mock_rename_dst) - 1);
        _mock_rename_dst[sizeof(_mock_rename_dst) - 1] = '\0';
        _mock_rename_called = true;
        int idx = _findMockFileIndex(String(src));
        if (idx >= 0) _mock_files[idx].path = String(dst);
        return _mock_rename_result;
    }

    uint64_t totalBytes() { return 8ULL << 30; }
    uint64_t usedBytes() { return 0; }
    void reset() { File::reset(); }
};

extern SDClass SD;
