#pragma once

#include <Arduino.h>

// Initialise power monitor — configure ADC attenuation on GPIO 3
// Returns false on failure
bool initPower();

// Returns true when the ADC reading on GPIO 3 falls below POWER_LOSS_THRESHOLD,
// indicating the 5V rail has dropped below ~4.1V
bool isPowerLost();

// LED control (active LOW on GPIO 8)
void ledOn();
void ledOff();
void updateLoggingLed(bool logWriteSucceeded);
void ledSelfTest();

// LED flash patterns for status/error indication
// count=0 means slow flash (GPS waiting); count=N means N flashes + 1s pause (error)
void ledFlashPattern(int count);

// Read the 5V rail voltage via the ADC voltage divider
// Returns voltage in volts (e.g. 5.0 = healthy, <4.1 = power loss)
float readVoltage();

// Execute clean shutdown: flush SD writes, briefly show shutdown screen, then deep sleep
void executeShutdown();
