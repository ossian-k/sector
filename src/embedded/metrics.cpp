#include "metrics.h"
#include "config.h"
#include "storage.h"
#include <SD.h>
#include <math.h>

static TripMetrics metrics;
static unsigned long loggingStartMs = 0;

// Acceleration run tracking
static bool accelRunActive = false;
static float accelRunStartSpeed = 0;
static unsigned long accelRunStartMs = 0;
static double accelRunStartLat = 0;
static double accelRunStartLon = 0;
static float accelRunDistance_m = 0;
static bool zero60Captured = false;
static bool zero100Captured = false;
static bool quarterMileCaptured = false;

// Previous position for distance calculation
static double prevLat = 0;
static double prevLon = 0;
static bool hasPrevPos = false;

// Previous speed for throttle aggression calculation
static float prevSpeed = 0.0f;

// Current date for file naming
static int metricsYear = 0;
static uint8_t metricsMonth = 0, metricsDay = 0;

// Haversine distance in metres
static double haversineMetres(double lat1, double lon1, double lat2, double lon2) {
    const double R = 6371000.0;  // Earth radius in metres
    double dLat = radians(lat2 - lat1);
    double dLon = radians(lon2 - lon1);
    double a = sin(dLat / 2) * sin(dLat / 2) +
               cos(radians(lat1)) * cos(radians(lat2)) *
               sin(dLon / 2) * sin(dLon / 2);
    double c = 2 * atan2(sqrt(a), sqrt(1 - a));
    return R * c;
}

void initMetrics() {
    memset(&metrics, 0, sizeof(metrics));
    loggingStartMs = millis();
    hasPrevPos = false;
    prevSpeed = 0.0f;
    accelRunActive = false;
    zero60Captured = false;
    zero100Captured = false;
    quarterMileCaptured = false;
}

void setMetricsDate(int year, uint8_t month, uint8_t day) {
    metricsYear = year;
    metricsMonth = month;
    metricsDay = day;
}

void updateMetrics(const GPSRecord &gps, const AccelSummary &accel) {
    // Accel metrics (always, regardless of GPS validity)
    if (accel.valid) {
        if (accel.max_g_force > metrics.peak_accel_g) {
            metrics.peak_accel_g = accel.max_g_force;
        }
        if (accel.max_lateral_g > metrics.peak_lateral_g) {
            metrics.peak_lateral_g = accel.max_lateral_g;
        }
        const float brakingG = accel.longitudinal_g < 0.0f ? fabsf(accel.longitudinal_g) : 0.0f;
        if (brakingG > metrics.peak_braking_g) {
            metrics.peak_braking_g = brakingG;
        }
        if (accel.peak_jerk > metrics.peak_jerk) {
            metrics.peak_jerk = accel.peak_jerk;
        }
    }

    // GPS-dependent metrics
    if (!gps.gps_valid) return;

    // Top speed
    if (gps.speed_mph > metrics.top_speed_mph) {
        metrics.top_speed_mph = gps.speed_mph;
    }

    // Distance accumulation via Haversine.
    // dist_m is hoisted out of the if-block so the accel-run section can
    // reuse it without recomputing haversine against already-updated coords.
    double dist_m = 0.0;
    if (hasPrevPos) {
        dist_m = haversineMetres(prevLat, prevLon, gps.latitude, gps.longitude);
        // Sanity check: ignore jumps > 500m in 100ms (impossible at any speed)
        if (dist_m < 500.0) {
            metrics.total_distance_miles += (float)(dist_m / 1609.344);
        }
    }
    prevLat = gps.latitude;
    prevLon = gps.longitude;
    hasPrevPos = true;

    // ── Acceleration run detection ──
    float speed = gps.speed_mph;

    // Start a new run when speed is near zero
    if (!accelRunActive && speed < STATIONARY_SPEED_MPH) {
        accelRunActive = true;
        accelRunStartSpeed = speed;
        accelRunStartMs = millis();
        accelRunStartLat = gps.latitude;
        accelRunStartLon = gps.longitude;
        accelRunDistance_m = 0;
        zero60Captured = false;
        zero100Captured = false;
        quarterMileCaptured = false;
    }

    if (accelRunActive) {
        // Throttle aggression: peak acceleration rate in mph/s
        float throttleRate = (speed - prevSpeed) / 0.1f;
        if (throttleRate > metrics.peak_throttle_aggression) {
            metrics.peak_throttle_aggression = throttleRate;
        }

        // Accumulate distance for quarter mile — reuse dist_m computed above.
        // (Previously this called haversineMetres again after prevLat/prevLon
        // had already been updated, so it always computed distance = 0.)
        if (dist_m > 0.0 && dist_m < 500.0) {
            accelRunDistance_m += (float)dist_m;
        }

        float elapsed = (millis() - accelRunStartMs) / 1000.0f;

        // 0-60 mph
        if (!zero60Captured && speed >= 60.0f) {
            metrics.zero_to_60_sec = elapsed;
            zero60Captured = true;
        }

        // 0-100 mph
        if (!zero100Captured && speed >= 100.0f) {
            metrics.zero_to_100_sec = elapsed;
            zero100Captured = true;
        }

        // Quarter mile (402.336m)
        if (!quarterMileCaptured && accelRunDistance_m >= QUARTER_MILE_METRES) {
            metrics.quarter_mile_sec = elapsed;
            metrics.quarter_trap_mph = speed;
            quarterMileCaptured = true;
        }

        // Abort run if speed drops significantly (aborted acceleration)
        if (speed < (accelRunStartSpeed - SPEED_DROP_RESET_MPH) ||
            (zero60Captured && speed < (60.0f - SPEED_DROP_RESET_MPH))) {
            accelRunActive = false;
        }
    }

    prevSpeed = speed;
}

void updateSpeedBands(float currentSpeedMph) {
    if (currentSpeedMph < STATIONARY_SPEED_MPH) {
        metrics.stationary_seconds++;
    } else {
        metrics.moving_seconds++;
        if (currentSpeedMph < 30.0f) {
            metrics.seconds_under_30++;
        } else if (currentSpeedMph < 60.0f) {
            metrics.seconds_30_to_60++;
        } else if (currentSpeedMph < 100.0f) {
            metrics.seconds_60_to_100++;
        } else {
            metrics.seconds_over_100++;
        }
    }
}

void saveMetrics() {
    if (metricsYear == 0 || !isSDMounted()) return;  // No date set yet or no mounted SD

    String path = getMetricsPath(metricsYear, metricsMonth, metricsDay);
    File file = SD.open(path, FILE_WRITE);
    if (!file) return;

    file.printf("%.2f,%.1f,%.2f,%.2f,%.2f,%.1f,%.3f,%.3f,%.3f,%.2f,%.2f,%d,%d,%d,%d,%d,%d\n",
                metrics.total_distance_miles,
                metrics.top_speed_mph,
                metrics.zero_to_60_sec,
                metrics.zero_to_100_sec,
                metrics.quarter_mile_sec,
                metrics.quarter_trap_mph,
                metrics.peak_accel_g,
                metrics.peak_braking_g,
                metrics.peak_lateral_g,
                metrics.peak_jerk,
                metrics.peak_throttle_aggression,
                metrics.seconds_under_30,
                metrics.seconds_30_to_60,
                metrics.seconds_60_to_100,
                metrics.seconds_over_100,
                metrics.moving_seconds,
                metrics.stationary_seconds);

    file.close();
}

void resetDailyMetrics() {
    initMetrics();
}

const TripMetrics& getCurrentMetrics() {
    return metrics;
}

unsigned long getLoggingElapsedSec() {
    return (millis() - loggingStartMs) / 1000;
}
