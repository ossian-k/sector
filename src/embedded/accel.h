#pragma once

#include <Arduino.h>

struct AccelSample {
    float x;       // longitudinal G (forward/backward)
    float y;       // lateral G (left/right)
    float z;       // vertical G (up/down)
    uint32_t ts;   // capture time (millis())
};

struct AccelSummary {
    float max_g_force;      // Max total G magnitude
    float max_lateral_g;    // Max absolute lateral G
    float rms_vibration;    // RMS of total G deviations from 1G
    float avg_g_force;      // Average total G magnitude
    float avg_x;            // Average raw longitudinal axis G over the sample window
    float avg_y;            // Average raw lateral axis G over the sample window
    float avg_z;            // Average raw vertical axis G over the sample window
    bool valid;             // Summary has been computed
    float peak_jerk;        // Peak rate of change of G magnitude between consecutive samples, G/s
};

// Initialise BMI160 over I2C, configure +/-2G range, poll at 50Hz
// Returns false on failure
bool initAccel();

// Read BMI160 FIFO — extracts ~5 samples per call, accumulates in buffer
void readAccelFIFO();

// Compute per-second summary from accumulated buffer (~50 samples)
AccelSummary computeAccelSummary();

// Reset accumulation buffer for next second
void resetAccelBuffer();

// Get the latest instantaneous sample (for real-time display)
AccelSample getLatestSample();
