#include "power.h"
#include "config.h"
#include "metrics.h"
#include <esp_sleep.h>

volatile bool shutdownRequired = false;

// ── ISR — IRAM_ATTR ensures execution from RAM during power instability ──
static void IRAM_ATTR powerLossISR() {
    shutdownRequired = true;
}

bool initPower() {
    pinMode(LED_PIN, OUTPUT);
    ledOff();

    pinMode(POWER_MONITOR_PIN, INPUT);
    attachInterrupt(digitalPinToInterrupt(POWER_MONITOR_PIN), powerLossISR, FALLING);
    return true;
}

void ledOn() {
    digitalWrite(LED_PIN, LOW);   // Active LOW
}

void ledOff() {
    digitalWrite(LED_PIN, HIGH);  // Active LOW
}

void ledFlashPattern(int count) {
    if (count == 0) {
        // Slow flash — 500ms on/off (waiting for GPS fix)
        ledOn();
        delay(500);
        ledOff();
        delay(500);
    } else if (count == -1) {
        // Rapid flash then off (clean shutdown)
        for (int i = 0; i < 6; i++) {
            ledOn();
            delay(50);
            ledOff();
            delay(50);
        }
        ledOff();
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
    saveMetrics();
    ledFlashPattern(-1);  // Rapid flash — clean shutdown indicator
    esp_deep_sleep_start();
}
