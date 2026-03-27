#include "power.h"
#include "config.h"
#include "metrics.h"
#include "display.h"
#include "storage.h"
#include <esp_sleep.h>

bool initPower() {
    pinMode(LED_PIN, OUTPUT);
    ledOff();

    analogSetAttenuation(POWER_ADC_ATTENUATION);
    return true;
}

bool isPowerLost() {
    return analogRead(POWER_MONITOR_PIN) < POWER_LOSS_THRESHOLD;
}

float readVoltage() {
    return (analogRead(POWER_MONITOR_PIN) / (float)POWER_ADC_MAX) * POWER_ADC_VREF / POWER_DIVIDER_RATIO;
}

void ledOn() {
    digitalWrite(LED_PIN, LOW);   // Active LOW
}

void ledOff() {
    digitalWrite(LED_PIN, HIGH);  // Active LOW
}

void updateLoggingLed(bool logWriteSucceeded) {
    static bool loggingLedOn = false;

    if (logWriteSucceeded) {
        if (loggingLedOn) {
            ledOff();
        } else {
            ledOn();
        }
        loggingLedOn = !loggingLedOn;
    }
}

void ledFlashPattern(int count) {
    if (count == 0) {
        // Slow flash — 500ms on/off (waiting for GPS fix)
        ledOn();
        delay(500);
        ledOff();
        delay(500);
    } else {
        // N flashes + 1s pause (error patterns)
        for (int i = 0; i < count; i++) {
            ledOn();
            delay(150);
            ledOff();
            delay(150);
        }
        delay(1000);
    }
}

void executeShutdown() {
    closeLogFile();
    saveMetrics();
    ledOn();  // Solid LED indicates SD writes completed before sleep
    displayShutdown(readVoltage());
    delay(SHUTDOWN_DISPLAY_HOLD_MS);
    ledOff();
    esp_deep_sleep_start();
}
