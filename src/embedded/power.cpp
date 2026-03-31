#include "power.h"
#include "config.h"
#include "metrics.h"
#include "display.h"
#include "storage.h"
#include <esp_sleep.h>
#include <math.h>

#if defined(ARDUINO_ARCH_ESP32) && !defined(PIO_UNIT_TESTING) && !defined(UNIT_TEST)
#include <Adafruit_NeoPixel.h>
static Adafruit_NeoPixel statusLed(STATUS_LED_COUNT, STATUS_LED_PIN, NEO_GRB + NEO_KHZ800);
#endif

namespace {
struct LedColor {
    uint8_t r;
    uint8_t g;
    uint8_t b;
};

constexpr LedColor LED_COLOR_OFF   = {0, 0, 0};
constexpr LedColor LED_COLOR_GREEN = {0, 56, 10};
constexpr LedColor LED_COLOR_AMBER = {56, 20, 0};
constexpr LedColor LED_COLOR_RED   = {56, 0, 0};
constexpr LedColor LED_COLOR_BLUE  = {0, 18, 56};
constexpr LedColor LED_COLOR_WHITE = {48, 48, 48};

enum class LedMode : uint8_t {
    Logging,
    WaitingForGps,
    Sync,
    Error,
    Shutdown,
};

LedMode g_ledMode = LedMode::Logging;
bool g_loggingLedLit = false;
uint8_t g_successfulWriteCount = 0;
unsigned long g_syncPulseStartedMs = 0;
bool g_syncPulseLit = false;
bool g_waitingBlinkLit = false;

LedColor colorForMode(LedMode mode) {
    switch (mode) {
        case LedMode::WaitingForGps: return LED_COLOR_AMBER;
        case LedMode::Sync:          return LED_COLOR_BLUE;
        case LedMode::Error:         return LED_COLOR_RED;
        case LedMode::Shutdown:      return LED_COLOR_WHITE;
        case LedMode::Logging:
        default:                     return LED_COLOR_GREEN;
    }
}

void applyLedColor(const LedColor &color) {
    const LedColor effectiveColor = displayEnabled ? color : LED_COLOR_OFF;
#if defined(ARDUINO_ARCH_ESP32) && !defined(PIO_UNIT_TESTING) && !defined(UNIT_TEST)
    statusLed.setPixelColor(0, statusLed.Color(effectiveColor.r, effectiveColor.g, effectiveColor.b));
    statusLed.show();
#else
    digitalWrite(STATUS_LED_PIN, (effectiveColor.r || effectiveColor.g || effectiveColor.b) ? LOW : HIGH);
#endif
}

LedColor scaleColor(const LedColor &color, uint8_t level) {
    return {
        static_cast<uint8_t>((static_cast<uint16_t>(color.r) * level) / 255),
        static_cast<uint8_t>((static_cast<uint16_t>(color.g) * level) / 255),
        static_cast<uint8_t>((static_cast<uint16_t>(color.b) * level) / 255)
    };
}

void setLedMode(LedMode mode) {
    g_ledMode = mode;
}
}  // namespace

bool initPower() {
    analogSetAttenuation(POWER_ADC_ATTENUATION);
    pinMode(STATUS_LED_PIN, OUTPUT);
#if defined(ARDUINO_ARCH_ESP32) && !defined(PIO_UNIT_TESTING) && !defined(UNIT_TEST)
    statusLed.begin();
    statusLed.setBrightness(STATUS_LED_BRIGHTNESS);
#endif
    setLedMode(LedMode::Logging);
    g_loggingLedLit = false;
    ledOff();
    return true;
}

bool isPowerLost() {
    return analogRead(POWER_MONITOR_PIN) < POWER_LOSS_THRESHOLD;
}

float readVoltage() {
    return (analogRead(POWER_MONITOR_PIN) / (float)POWER_ADC_MAX) * POWER_ADC_VREF / POWER_DIVIDER_RATIO;
}

void ledOn() {
    if (g_ledMode == LedMode::Sync || g_ledMode == LedMode::WaitingForGps) {
        serviceStatusLed();
        return;
    }
    applyLedColor(colorForMode(g_ledMode));
}

void ledOff() {
    applyLedColor(LED_COLOR_OFF);
}

void updateLoggingLed(bool logWriteSucceeded) {
    if (!logWriteSucceeded || g_ledMode != LedMode::Logging) {
        return;
    }

    g_successfulWriteCount++;
    if (g_successfulWriteCount >= 2) {
        g_loggingLedLit = !g_loggingLedLit;
        if (g_loggingLedLit) {
            ledOn();
        } else {
            ledOff();
        }
        g_successfulWriteCount = 0;
    }
}

void ledSelfTest() {
    const LedMode previousMode = g_ledMode;
    setLedMode(LedMode::Error);
    for (int i = 0; i < 3; i++) {
        ledOn();
        delay(500);
        ledOff();
        delay(500);
    }
    setLedMode(previousMode);
}

void ledFlashPattern(int count) {
    const LedMode previousMode = g_ledMode;
    if (count == 0) {
        setLedMode(LedMode::WaitingForGps);
        ledOn();
        delay(500);
        ledOff();
        delay(500);
    } else {
        setLedMode(LedMode::Error);
        for (int i = 0; i < count; i++) {
            ledOn();
            delay(150);
            ledOff();
            delay(150);
        }
        delay(1000);
    }
    setLedMode(previousMode);
}

void executeShutdown() {
    closeLogFile();
    saveMetrics();
    setLedMode(LedMode::Shutdown);
    ledOn();
    displayShutdown(readVoltage());
    delay(SHUTDOWN_DISPLAY_HOLD_MS);
    ledOff();
    esp_deep_sleep_start();
}

void setStatusLedLoggingMode() {
    setLedMode(LedMode::Logging);
    g_successfulWriteCount = 0;
}

void setStatusLedWaitingMode() {
    setLedMode(LedMode::WaitingForGps);
    g_waitingBlinkLit = false;
}

void setStatusLedSyncMode() {
    setLedMode(LedMode::Sync);
    g_syncPulseStartedMs = 0;
    g_syncPulseLit = false;
    ledOff();
}

void serviceStatusLed() {
    if (!displayEnabled) {
        ledOff();
        return;
    }

    if (g_ledMode == LedMode::WaitingForGps) {
        const unsigned long phaseMs = millis() % 1000UL;
        const bool shouldBeLit = phaseMs < 250UL;
        if (shouldBeLit != g_waitingBlinkLit) {
            g_waitingBlinkLit = shouldBeLit;
            if (shouldBeLit) {
                applyLedColor(LED_COLOR_AMBER);
            } else {
                ledOff();
            }
        }
        return;
    }

    if (g_ledMode != LedMode::Sync) {
        return;
    }

    const unsigned long now = millis();
    constexpr unsigned long kSyncPulseOnMs = 40;
    constexpr unsigned long kSyncPulsePeriodMs = 220;

    if (g_syncPulseLit && (now - g_syncPulseStartedMs) >= kSyncPulseOnMs) {
        g_syncPulseLit = false;
        ledOff();
    }

    if ((g_syncPulseStartedMs == 0) || ((now - g_syncPulseStartedMs) >= kSyncPulsePeriodMs)) {
        g_syncPulseStartedMs = now;
        g_syncPulseLit = true;
        applyLedColor(LED_COLOR_BLUE);
    }
}

void refreshStatusLed() {
    if (!displayEnabled) {
        ledOff();
        return;
    }

    if (g_ledMode == LedMode::WaitingForGps || g_ledMode == LedMode::Sync) {
        serviceStatusLed();
        return;
    }

    if (g_ledMode == LedMode::Logging) {
        if (g_loggingLedLit) {
            applyLedColor(colorForMode(g_ledMode));
        } else {
            ledOff();
        }
        return;
    }

    applyLedColor(colorForMode(g_ledMode));
}
