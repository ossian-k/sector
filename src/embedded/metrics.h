#pragma once

#include <Arduino.h>
#include "gps.h"
#include "accel.h"

struct TripMetrics {
    float total_distance_miles;
    float top_speed_mph;
    float zero_to_60_sec;       // 0 = not achieved
    float zero_to_100_sec;      // 0 = not achieved
    float quarter_mile_sec;     // 0 = not achieved
    float quarter_trap_mph;     // trap speed at 1/4 mile
    // peak_accel_g is the peak total G magnitude — rotation-invariant, so it
    // survives the removal of on-device orientation state unchanged.
    //
    // peak_braking_g and peak_lateral_g were removed with record v3: both were
    // fed from the firmware's corrected longitudinal/lateral outputs, which no
    // longer exist because a trustworthy mount transform is not available on
    // device. They had no reader — neither is shown on the OLED — so they are
    // deleted rather than left as fake zeroes preserving the struct shape.
    // The server publishes the equivalents from gps_logs_corrected.
    float peak_accel_g;
    int seconds_under_30;
    int seconds_30_to_60;
    int seconds_60_to_100;
    int seconds_over_100;
    int moving_seconds;
    int stationary_seconds;
    float peak_jerk;                // Peak jerk magnitude, G/s — the NORM of the record-v3 peak-jerk
                                    // vector. Rotation-invariant and gravity-free, so it needs no
                                    // mount knowledge; the direction stays in the record for the
                                    // server, which separates driver input from road/suspension.
    float peak_throttle_aggression; // Peak acceleration rate in mph/s during active acceleration runs
};

// Initialise metrics for a new day
void initMetrics();

// Update metrics with new GPS + accel data (called every loop iteration)
void updateMetrics(const GPSRecord &gps, const AccelSummary &accel);

// Update speed band timers (called once per second)
void updateSpeedBands(float currentSpeedMph);

// Get current metrics for display
const TripMetrics& getCurrentMetrics();

// Get total elapsed logging time in seconds
unsigned long getLoggingElapsedSec();
