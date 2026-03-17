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
    float peak_accel_g;
    float peak_braking_g;
    float peak_lateral_g;
    int seconds_under_30;
    int seconds_30_to_60;
    int seconds_60_to_100;
    int seconds_over_100;
    int moving_seconds;
    int stationary_seconds;
    float peak_jerk;                // Peak rate of change of G magnitude, G/s — car-agnostic driver style metric
    float peak_throttle_aggression; // Peak acceleration rate in mph/s during active acceleration runs
};

// Initialise metrics for a new day
void initMetrics();

// Update metrics with new GPS + accel data (called every loop iteration)
void updateMetrics(const GPSRecord &gps, const AccelSummary &accel);

// Update speed band timers (called once per second)
void updateSpeedBands(float currentSpeedMph);

// Save current metrics to .metrics file on SD card
void saveMetrics();

// Reset metrics for a new day
void resetDailyMetrics();

// Get current metrics for display
const TripMetrics& getCurrentMetrics();

// Set the current date for metrics file naming
void setMetricsDate(int year, uint8_t month, uint8_t day);

// Get total elapsed logging time in seconds
unsigned long getLoggingElapsedSec();
