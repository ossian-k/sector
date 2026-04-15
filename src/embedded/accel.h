#pragma once

#include <Arduino.h>

struct AccelSample {
    float x;       // longitudinal G (forward/backward)
    float y;       // lateral G (left/right)
    float z;       // vertical G (up/down)
    float gx;      // raw remapped gyro X in deg/s
    float gy;      // raw remapped gyro Y in deg/s
    float gz;      // raw remapped gyro Z in deg/s
    uint32_t ts;   // capture time (millis())
};

struct AccelSummary {
    float max_g_force;      // Max total G magnitude
    float max_lateral_g;    // Max absolute corrected lateral G
    float rms_vibration;    // RMS of total G deviations from 1G
    float avg_g_force;      // Average total G magnitude
    float avg_x;            // Average raw longitudinal axis G over the sample window
    float avg_y;            // Average raw lateral axis G over the sample window
    float avg_z;            // Average raw vertical axis G over the sample window
    float gyro_x;           // Average raw remapped gyro X over the sample window, deg/s
    float gyro_y;           // Average raw remapped gyro Y over the sample window, deg/s
    float gyro_z;           // Average raw remapped gyro Z over the sample window, deg/s
    float longitudinal_g;   // Orientation-corrected longitudinal acceleration, G
    float lateral_g;        // Orientation-corrected lateral acceleration, G
    float vertical_g;       // Orientation-corrected vertical acceleration after gravity removal, G
    float yaw_rate_dps;     // Corrected yaw rate, deg/s
    float mount_yaw_offset_deg;   // Debug yaw component of the persisted/session mount estimate, deg
    float mount_roll_offset_deg;  // Debug roll component of the persisted/session mount estimate, deg
    float mount_pitch_offset_deg; // Debug pitch component of the persisted/session mount estimate, deg
    uint8_t mount_status_bits;    // Session verification + runtime calibration phase bits
    bool valid;             // Summary has been computed
    float peak_jerk;        // Peak rate of change of G magnitude between consecutive samples, G/s
};

// Initialise BMI160 over I2C, configure +/-2G range, poll at 50Hz
// Returns false on failure
bool initAccel();

// Read BMI160 FIFO — extracts ~5 samples per call, accumulates in buffer
void readAccelFIFO();

// Compute a summary from the currently accumulated sample buffer
AccelSummary computeAccelSummary(bool gpsValid, float speedMph, float gpsHeadingDeg);

// Reset the accumulation buffer for the next summary window
void resetAccelBuffer();

// Reset runtime calibration state (used at boot and in tests).
void resetAccelCalibrationState();

// Get the latest instantaneous sample (for real-time display)
AccelSample getLatestSample();
