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

// Record-v3 summary. See IMU_ORIENTATION_CORRECTION_PLAN.md.
//
// Firmware no longer estimates or applies any mount transform. It emits only
// durable source signals; the server derives the sensor-to-vehicle rotation
// from many independent stops and turns, where it can reject underpowered
// estimates and attach confidence. The deleted fields (corrected G triple,
// yaw_rate_dps, mount angles, status bits, max_lateral_g, avg_g_force) were
// either unused downstream or actively misleading.
//
// Every value below is in the REMAPPED SENSOR FRAME — config.h's compile-time
// axis permutation and signs are applied, nothing else. An at-rest, level
// device reports approximately [0, 0, +1] G.
struct AccelSummary {
    float max_g_force;      // Max total G magnitude in the window. Rotation-invariant,
                            // but still contains gravity and may saturate at the
                            // configured accelerometer range.
    float rms_vibration;    // RMS of (|a| - 1G) within the window. NOT a band-limited
                            // vibration measurement: includes both DC magnitude error
                            // and motion, and is limited by the 50 Hz Nyquist.
    float avg_x;            // Mean remapped longitudinal axis G over the window
    float avg_y;            // Mean remapped lateral axis G over the window
    float avg_z;            // Mean remapped vertical axis G over the window
    float gyro_x;           // Mean remapped gyro X over the window, deg/s
    float gyro_y;           // Mean remapped gyro Y over the window, deg/s
    float gyro_z;           // Mean remapped gyro Z over the window, deg/s

    // Peak-jerk VECTOR, G/s: the full three-axis delta-rate at the sample step
    // where the jerk magnitude peaked. Stored as an arrow, never a magnitude —
    // rotation is linear, so a vector survives the server's later mount
    // rotation exactly, whereas a scalar has already discarded the direction
    // that no rotation can recover. All three axes are required: roll/pitch
    // mixes vertical into the horizontal plane, so a two-axis version cannot
    // be rotated correctly.
    float peak_jerk_x;
    float peak_jerk_y;
    float peak_jerk_z;

    // Sum of ||da|| across the window's sample steps, in G. The distance the
    // acceleration vector travelled during the window. Rotations preserve
    // distances, so this is correct with no mount knowledge whatsoever, and
    // gravity cancels in each step. Counts the step across the window boundary
    // by carrying the previous window's final sample forward — otherwise one
    // step in five is silently dropped at 50 Hz / 100 ms.
    float accel_path;

    bool valid;             // Summary has been computed
};

// Initialise BMI160 over I2C, configure +/-2G range, poll at 50Hz
// Returns false on failure
bool initAccel();

// Read BMI160 FIFO — extracts ~5 samples per call, accumulates in buffer
void readAccelFIFO();

// Compute a summary from the currently accumulated sample buffer.
//
// Takes no GPS arguments: with the on-device calibration state machine removed
// there is nothing left that depends on speed or heading. Every field is a
// pure function of the accumulated samples plus the carried boundary sample.
AccelSummary computeAccelSummary();

// Reset the accumulation buffer for the next summary window
void resetAccelBuffer();

// Reset cross-window state (the carried boundary sample). Used at boot and in
// tests. Formerly resetAccelCalibrationState(); there is no calibration state
// left to reset, but the boundary carry must still be clearable so a test or a
// session restart does not join a step across unrelated samples.
void resetAccelState();
