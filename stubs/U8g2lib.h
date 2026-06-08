#pragma once
#include <cstring>
#include <cstdint>

// Host-platform stub for the U8g2 library.
// Captures drawStr calls so tests can assert on what was rendered.

#define U8G2_R0      0
#define U8X8_PIN_NONE 255

// ── Capture buffer ────────────────────────────────────────────────────
static char _u8g2_drawn[16][64]  = {};
static int  _u8g2_drawn_x[16]    = {};
static int  _u8g2_drawn_y[16]    = {};
static int  _u8g2_drawn_count    = 0;
static int  _u8g2_page_calls     = 0;

class U8G2 {
public:
    U8G2(int /*rotation*/, int /*reset*/ = U8X8_PIN_NONE) {}

    void    setI2CAddress(uint8_t /*addr*/)                          {}
    bool    begin()                                                   { return true; }
    void    setContrast(uint8_t /*c*/)                               {}
    void    clearBuffer()                                             { _u8g2_drawn_count = 0; }
    void    sendBuffer()                                              {}
    void    firstPage()                                               { _u8g2_drawn_count = 0; _u8g2_page_calls = 0; }
    bool    nextPage()                                                { return (++_u8g2_page_calls) < 4; }
    void    setFont(const uint8_t* /*font*/)                         {}
    void    setDrawColor(uint8_t /*c*/)                              {}
    void    drawBox(int /*x*/, int /*y*/, int /*w*/, int /*h*/)      {}
    void    drawDisc(int /*x*/, int /*y*/, int /*r*/)                {}
    int     getStrWidth(const char* /*s*/)                           { return 20; }

    void drawStr(int x, int y, const char* s) {
        if (_u8g2_drawn_count < 16) {
            strncpy(_u8g2_drawn[_u8g2_drawn_count], s, 63);
            _u8g2_drawn[_u8g2_drawn_count][63] = '\0';
            _u8g2_drawn_x[_u8g2_drawn_count]   = x;
            _u8g2_drawn_y[_u8g2_drawn_count]   = y;
            _u8g2_drawn_count++;
        }
    }

    // ── Test helpers ─────────────────────────────────────────────────
    static void        reset()               { _u8g2_drawn_count = 0; }
    static int         drawnCount()          { return _u8g2_drawn_count; }

    // Returns the string drawn at the given y coordinate, or nullptr.
    static const char* drawnAtY(int y) {
        for (int i = 0; i < _u8g2_drawn_count; i++) {
            if (_u8g2_drawn_y[i] == y) return _u8g2_drawn[i];
        }
        return nullptr;
    }

    // Returns true if any drawn string contains substr.
    static bool drawnContains(const char* substr) {
        for (int i = 0; i < _u8g2_drawn_count; i++) {
            if (strstr(_u8g2_drawn[i], substr)) return true;
        }
        return false;
    }
};

class U8G2_SSD1306_128X64_NONAME_F_HW_I2C : public U8G2 {
public:
    U8G2_SSD1306_128X64_NONAME_F_HW_I2C(int rotation, int reset = U8X8_PIN_NONE)
        : U8G2(rotation, reset) {}
};

class U8G2_SSD1306_128X64_NONAME_1_HW_I2C : public U8G2 {
public:
    U8G2_SSD1306_128X64_NONAME_1_HW_I2C(int rotation, int reset = U8X8_PIN_NONE)
        : U8G2(rotation, reset) {}
};

// ── Font stubs ────────────────────────────────────────────────────────
static const uint8_t u8g2_font_helvB08_tr[] = {0};
static const uint8_t u8g2_font_helvB12_tr[] = {0};
static const uint8_t u8g2_font_helvB14_tr[] = {0};
static const uint8_t u8g2_font_helvB18_tr[] = {0};
static const uint8_t u8g2_font_helvB24_tr[] = {0};
static const uint8_t u8g2_font_helvR08_tr[] = {0};
