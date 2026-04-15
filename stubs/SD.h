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

static char _mock_rename_src[256] = {};
static char _mock_rename_dst[256] = {};
static bool _mock_rename_called   = false;
static bool _mock_rename_result   = true;
static bool _mock_exists_result   = false;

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

static int _ensureMockFile(const String& path) {
    int idx = _findMockFileIndex(path);
    if (idx >= 0) return idx;
    if (_mock_file_count >= (int)(sizeof(_mock_files) / sizeof(_mock_files[0]))) return -1;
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
    String _entry_name;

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
        if (_is_dir && _mock_dir_entry_pos < _mock_dir_entry_count) {
            File f(true, false);
            f._entry_name = String(_mock_dir_entries[_mock_dir_entry_pos].name);
            _mock_dir_entry_pos++;
            return f;
        }
        return File(false);
    }

    String name() const { return _entry_name; }
    void close() {}

    static void reset() {
        _sd_capture_len = 0;
        _sd_capture_buf[0] = '\0';
        _sd_mock_read_content = nullptr;
        _sd_mock_content_len = 0;
        _sd_mock_read_pos = 0;
        _mock_dir_entry_count = 0;
        _mock_dir_entry_pos = 0;
        _mock_rename_src[0] = '\0';
        _mock_rename_dst[0] = '\0';
        _mock_rename_called = false;
        _mock_rename_result = true;
        _mock_exists_result = false;
        _mock_file_count = 0;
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
            if (_sd_mock_read_content && _sd_mock_content_len > 0) {
                return File(true, false);
            }
            if (_mock_dir_entry_count > 0) {
                _mock_dir_entry_pos = 0;
                return File(true, true);
            }
            return File(false);
        }

        int idx = _ensureMockFile(path);
        if (idx < 0) return File(false);
        if (mode == FILE_WRITE) {
            _mock_files[idx].content = String();
        }
        File f(true, false);
        f._mode = mode;
        f._file_index = idx;
        f._pos = (mode == FILE_APPEND) ? (int)_mock_files[idx].content.length() : 0;
        return f;
    }

    File open(const char* p, int mode = FILE_READ) { return open(String(p), mode); }
    bool begin(uint8_t /*cs*/) { return true; }
    bool begin(uint8_t /*cs*/, SPIClass& /*spi*/) { return true; }
    bool begin(uint8_t /*cs*/, SPIClass& /*spi*/, uint32_t /*frequency*/) { return true; }
    void end() {}
    bool exists(const char* p) { return _mock_exists_result || _findMockFileIndex(String(p)) >= 0; }
    bool mkdir(const char* /*p*/) { return true; }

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
