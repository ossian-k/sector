#include "power.h"
#include "config.h"
#include "metrics.h"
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
