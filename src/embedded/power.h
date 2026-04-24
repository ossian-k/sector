#pragma once

#include <Arduino.h>

// Initialise power monitor — configure ADC attenuation on the fixed PCB monitor pin.
// Returns false on failure
bool initPower();

// Returns true only after consecutive filtered ADC readings fall below
// POWER_LOSS_THRESHOLD, indicating a sustained 5V rail drop.
bool isPowerLost();

// Status LED control. On-device this targets the onboard RGB LED. Native tests
// fall back to a binary GPIO mock so assertions remain deterministic.
void ledOn();
void ledOff();
void updateLoggingLed(bool logWriteSucceeded);
void ledSelfTest();
void setStatusLedLoggingMode();
void setStatusLedWaitingMode();
void setStatusLedSyncMode();
void serviceStatusLed();
void refreshStatusLed();

// LED flash patterns for status/error indication
// count=0 means slow flash (GPS waiting); count=N means N flashes + 1s pause (error)
void ledFlashPattern(int count);

// Read the 5V rail voltage via the ADC voltage divider
// Returns voltage in volts (e.g. 5.0 = healthy, <4.1 = power loss)
float readVoltage();

// Execute clean shutdown: flush SD writes, briefly show shutdown screen, then deep sleep
void executeShutdown();
