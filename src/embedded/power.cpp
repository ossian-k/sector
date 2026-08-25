#include "power.h"
#include "config.h"
#include "storage.h"
#include <esp_sleep.h>
#include <math.h>

// The gateway is a headless, always-on relay node — no OLED, no
// display-enable switch — so [env:gateway] doesn't compile display.cpp/
// metrics.cpp in (see platformio.ini). Guarding the dependency here (rather
// than pulling the whole display stack into a build that never uses it) is
// what lets [env:gateway] link with just +<power.cpp> added for
// serviceStatusLed/setStatusLedSyncMode (sync.cpp's dependency).
#if !GATEWAY_MODE
#include "metrics.h"
#include "display.h"
#else
// Always "on" — there's no display-off switch on the gateway to honor.
static constexpr bool displayEnabled = true;
#endif
#if defined(ARDUINO_ARCH_ESP32) && !defined(PIO_UNIT_TESTING) && !defined(UNIT_TEST)
#include <driver/adc.h>
#endif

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
uint8_t g_consecutiveLowPowerReads = 0;

constexpr uint8_t POWER_SAMPLE_COUNT = 4;
constexpr uint8_t POWER_LOW_READS_REQUIRED = 2;
#if defined(ARDUINO_ARCH_ESP32) && !defined(PIO_UNIT_TESTING) && !defined(UNIT_TEST)
constexpr adc_bits_width_t POWER_ADC_WIDTH = static_cast<adc_bits_width_t>(ADC_WIDTH_BIT_DEFAULT);
#endif

int readPowerAdcRaw() {
    long total = 0;
#if defined(ARDUINO_ARCH_ESP32) && !defined(PIO_UNIT_TESTING) && !defined(UNIT_TEST)
    int discard = 0;
    adc2_get_raw(ADC2_CHANNEL_0, POWER_ADC_WIDTH, &discard);
    for (uint8_t i = 0; i < POWER_SAMPLE_COUNT; i++) {
        int raw = 0;
        if (adc2_get_raw(ADC2_CHANNEL_0, POWER_ADC_WIDTH, &raw) != ESP_OK) {
            return 0;
        }
        total += raw;
    }
#else
    for (uint8_t i = 0; i < POWER_SAMPLE_COUNT; i++) {
        total += analogRead(POWER_MONITOR_PIN);
    }
#endif
    return static_cast<int>(total / POWER_SAMPLE_COUNT);
}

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

void setLedMode(LedMode mode) {
    g_ledMode = mode;
}
}  // namespace

bool initPower() {
#if defined(ARDUINO_ARCH_ESP32) && !defined(PIO_UNIT_TESTING) && !defined(UNIT_TEST)
    adc_power_acquire();
    if (adc2_config_channel_atten(ADC2_CHANNEL_0, ADC_ATTEN_DB_12) != ESP_OK) {
        return false;
    }
#else
    analogSetAttenuation(POWER_ADC_ATTENUATION);
#endif
    pinMode(STATUS_LED_PIN, OUTPUT);
#if defined(ARDUINO_ARCH_ESP32) && !defined(PIO_UNIT_TESTING) && !defined(UNIT_TEST)
    statusLed.begin();
    statusLed.setBrightness(STATUS_LED_BRIGHTNESS);
#endif
    setLedMode(LedMode::Logging);
    g_loggingLedLit = false;
    g_consecutiveLowPowerReads = 0;
    ledOff();
    return true;
}

bool isPowerLost() {
    const int raw = readPowerAdcRaw();
    if (raw < POWER_LOSS_THRESHOLD) {
        if (g_consecutiveLowPowerReads < POWER_LOW_READS_REQUIRED) {
            g_consecutiveLowPowerReads++;
        }
    } else {
        g_consecutiveLowPowerReads = 0;
    }
    return g_consecutiveLowPowerReads >= POWER_LOW_READS_REQUIRED;
}

float readVoltage() {
    return (readPowerAdcRaw() / (float)POWER_ADC_MAX) * POWER_ADC_VREF / POWER_DIVIDER_RATIO;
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
    const float shutdownVoltage = readVoltage();
    Serial.printf("Shutdown initiated at %.2fV\n", shutdownVoltage);
    setLedMode(LedMode::Shutdown);
    ledOn();
#if !GATEWAY_MODE
    displayShutdown(shutdownVoltage);
#endif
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
