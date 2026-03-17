#pragma once

#include <Arduino.h>

// Volatile flag set by ISR when power loss detected
extern volatile bool shutdownRequired;

// Initialise power monitor — attach FALLING interrupt on GPIO 3
// Returns false on failure
bool initPower();

// LED control (active LOW on GPIO 8)
void ledOn();
void ledOff();

// LED flash patterns for status/error indication
// count=0 means slow flash (GPS waiting), count=-1 means rapid flash then off (shutdown)
void ledFlashPattern(int count);

// Execute clean shutdown: saveMetrics() then deep sleep
void executeShutdown();
