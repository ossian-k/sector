// Native unit tests for src/embedded/metrics.cpp
//
// Run with:  pio test -e native
//
// Strategy: include metrics.cpp directly into this translation unit so that
// stub symbols (millis, SD, storage helpers) are visible across the whole TU
// without any separate linking step.

// ── Stub globals (defined once, here, for the whole TU) ──────────────────────

#include <Arduino.h>   // found in stubs/ via build_flags -I stubs
#include <SD.h>        // found in stubs/

unsigned long _mock_millis_val = 0;   // backs millis() in the Arduino.h stub
SDClass       SD;                     // backs extern SDClass SD in SD.h stub

// ── Stub implementations of storage.h functions ──────────────────────────────
// metrics.cpp calls only getMetricsPath() (inside saveMetrics()), and that
// code path is never reached because we never call setMetricsDate() in tests.
// The remaining stubs satisfy the linker if anything else pulls them in.

#include "config.h"
#include "gps.h"
#include "accel.h"

String getMetricsPath(int /*y*/, uint8_t /*m*/, uint8_t /*d*/) { return "/test/metrics"; }
String getLogPath    (int /*y*/, uint8_t /*m*/, uint8_t /*d*/) { return "/test/log"; }
bool   initSD()                                                 { return true; }
bool   initLogsDir()                                            { return true; }
float  getSDFreeSpaceGB()                                       { return 0.0f; }
int    countUnsyncedFiles()                                     { return 0; }
int    countSyncedFiles()                                       { return 0; }
int    getUnsyncedFiles(String*, int)                           { return 0; }
bool   markFileSynced(const String&)                            { return true; }
int    getUnsyncedMetricsFiles(String*, int)                    { return 0; }
bool   writeRecord(const String&, const GPSRecord&, const AccelSummary&) { return true; }

// ── Unit under test ───────────────────────────────────────────────────────────
#include "metrics.cpp"

// ── Test framework ────────────────────────────────────────────────────────────
#include <unity.h>

// ── Helpers ───────────────────────────────────────────────────────────────────

static const AccelSummary NO_ACCEL = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, false};

static GPSRecord makeGPS(double lat, double lon, float speed_mph, bool valid = true) {
    GPSRecord r = {};
    r.latitude     = lat;
    r.longitude    = lon;
    r.speed_mph    = speed_mph;
    r.gps_valid    = valid;
    r.satellites   = valid ? 8 : 0;
    r.fix_type     = valid ? 3 : 0;
    r.timestamp_ms = _mock_millis_val;
    return r;
}

// ── Unity lifecycle ───────────────────────────────────────────────────────────

void setUp() {
    _mock_millis_val = 0;
    initMetrics();
}

void tearDown() {}

// ── Tests ─────────────────────────────────────────────────────────────────────

void test_top_speed_tracking() {
    updateMetrics(makeGPS(0.000, 0.0, 30.0f), NO_ACCEL);
    updateMetrics(makeGPS(0.001, 0.0, 75.5f), NO_ACCEL);
    updateMetrics(makeGPS(0.002, 0.0, 50.0f), NO_ACCEL);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 75.5f, getCurrentMetrics().top_speed_mph);
}

void test_top_speed_ignores_invalid_gps() {
    updateMetrics(makeGPS(0.0, 0.0, 200.0f, /*valid=*/false), NO_ACCEL);
    updateMetrics(makeGPS(0.0, 0.0,  50.0f),                  NO_ACCEL);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 50.0f, getCurrentMetrics().top_speed_mph);
}

// 11 records stepping 0.001° north → 10 segments.
// dist per step = R × dLat_rad = 6 371 000 × 0.001 × π/180 ≈ 111.19 m
// 10 × 111.19 m = 1111.9 m / 1609.344 ≈ 0.691 miles
void test_distance_accumulation() {
    double lat = 0.0;
    for (int i = 0; i < 11; i++) {
        updateMetrics(makeGPS(lat, 0.0, 30.0f), NO_ACCEL);
        lat += 0.001;
    }
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 0.691f, getCurrentMetrics().total_distance_miles);
}

// Invalid records must not shift prevLat/prevLon
void test_distance_ignores_invalid_gps() {
    updateMetrics(makeGPS(0.000, 0.0, 30.0f),              NO_ACCEL);
    updateMetrics(makeGPS(1.000, 0.0, 30.0f, /*v=*/false), NO_ACCEL); // big jump, ignored
    updateMetrics(makeGPS(0.001, 0.0, 30.0f),              NO_ACCEL); // only this segment
    // ~111.19 m / 1609.344 ≈ 0.069 miles
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 0.069f, getCurrentMetrics().total_distance_miles);
}

void test_zero_to_60() {
    _mock_millis_val = 0;
    updateMetrics(makeGPS(0.0,  0.0, 0.5f),  NO_ACCEL); // stationary → starts run

    _mock_millis_val = 2000;
    updateMetrics(makeGPS(0.01, 0.0, 60.0f), NO_ACCEL); // hits 60 mph at t=2 s

    TEST_ASSERT_FLOAT_WITHIN(0.01f, 2.0f, getCurrentMetrics().zero_to_60_sec);
}

void test_zero_to_60_not_captured_without_standstill() {
    updateMetrics(makeGPS(0.0,  0.0, 30.0f), NO_ACCEL);
    updateMetrics(makeGPS(0.01, 0.0, 70.0f), NO_ACCEL);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.0f, getCurrentMetrics().zero_to_60_sec);
}

void test_zero_to_100() {
    _mock_millis_val = 0;
    updateMetrics(makeGPS(0.0, 0.0, 0.5f),   NO_ACCEL);

    _mock_millis_val = 5000;
    updateMetrics(makeGPS(0.1, 0.0, 100.0f), NO_ACCEL);

    TEST_ASSERT_FLOAT_WITHIN(0.01f, 5.0f, getCurrentMetrics().zero_to_100_sec);
}

// Quarter-mile detection.
//
// This test FAILS with the original metrics.cpp because the distance
// accumulator inside the accel-run block called haversineMetres() AFTER
// prevLat/prevLon were overwritten, yielding 0 m every iteration.
// The fix hoists dist_m before the prevLat update so it can be reused.
//
// Each step: 0.000365° north ≈ 6 371 000 × 0.000365 × π/180 ≈ 40.58 m
// 10 steps  ≈ 405.8 m  >  QUARTER_MILE_METRES (402.336 m)
// Elapsed at trigger = (1000 − 0) / 1000 = 1.0 s
void test_quarter_mile_detection() {
    _mock_millis_val = 0;
    updateMetrics(makeGPS(0.0, 0.0, 0.5f), NO_ACCEL); // stationary → run starts

    double lat = 0.0;
    for (int i = 1; i <= 10; i++) {
        _mock_millis_val = (unsigned long)(i * 100);
        lat += 0.000365;
        updateMetrics(makeGPS(lat, 0.0, 80.0f), NO_ACCEL);
    }

    const TripMetrics& m = getCurrentMetrics();
    TEST_ASSERT_TRUE(m.quarter_mile_sec > 0.0f);
    TEST_ASSERT_FLOAT_WITHIN(0.05f, 1.0f,  m.quarter_mile_sec);
    TEST_ASSERT_FLOAT_WITHIN(1.0f,  80.0f, m.quarter_trap_mph);
}

// After zero-60 is captured, a speed drop below 60-10=50 mph aborts the run.
// The already-recorded zero_to_60_sec must survive intact.
void test_accel_run_aborted_on_speed_drop() {
    _mock_millis_val = 0;
    updateMetrics(makeGPS(0.00, 0.0,  0.5f), NO_ACCEL); // starts run

    _mock_millis_val = 1000;
    updateMetrics(makeGPS(0.01, 0.0, 70.0f), NO_ACCEL); // zero-60 captured at 1.0 s

    // abort condition: zero60Captured && speed < 60 − 10 = 50
    _mock_millis_val = 2000;
    updateMetrics(makeGPS(0.02, 0.0, 45.0f), NO_ACCEL); // run aborted

    TEST_ASSERT_FLOAT_WITHIN(0.01f, 1.0f, getCurrentMetrics().zero_to_60_sec);
}

void test_accel_metrics_independent_of_gps() {
    AccelSummary a = {3.0f, 1.5f, 0.5f, 1.2f, 0.0f, 0.0f, 0.0f, true};
    updateMetrics(makeGPS(0.0, 0.0, 0.0f, /*valid=*/false), a);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 3.0f, getCurrentMetrics().peak_accel_g);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 1.5f, getCurrentMetrics().peak_lateral_g);
}

void test_accel_peak_tracking() {
    updateMetrics(makeGPS(0.000, 0.0, 30.0f), (AccelSummary){2.0f, 1.0f, 0.3f, 1.1f, 0.0f, 0.0f, 0.0f, true});
    updateMetrics(makeGPS(0.001, 0.0, 30.0f), (AccelSummary){4.5f, 0.5f, 0.4f, 1.2f, 0.0f, 0.0f, 0.0f, true});
    updateMetrics(makeGPS(0.002, 0.0, 30.0f), (AccelSummary){1.0f, 2.8f, 0.2f, 1.0f, 0.0f, 0.0f, 0.0f, true});
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 4.5f, getCurrentMetrics().peak_accel_g);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 2.8f, getCurrentMetrics().peak_lateral_g);
}

void test_speed_bands() {
    updateSpeedBands(0.5f);    // stationary
    updateSpeedBands(20.0f);   // < 30 mph
    updateSpeedBands(45.0f);   // 30–60 mph
    updateSpeedBands(80.0f);   // 60–100 mph
    updateSpeedBands(110.0f);  // > 100 mph
    const TripMetrics& m = getCurrentMetrics();
    TEST_ASSERT_EQUAL(1, m.stationary_seconds);
    TEST_ASSERT_EQUAL(1, m.seconds_under_30);
    TEST_ASSERT_EQUAL(1, m.seconds_30_to_60);
    TEST_ASSERT_EQUAL(1, m.seconds_60_to_100);
    TEST_ASSERT_EQUAL(1, m.seconds_over_100);
    TEST_ASSERT_EQUAL(4, m.moving_seconds);
}

void test_metrics_reset_on_init() {
    updateMetrics(makeGPS(0.0, 0.0, 99.0f), (AccelSummary){3.0f, 1.0f, 0.5f, 1.2f, 0.0f, 0.0f, 0.0f, true});
    updateSpeedBands(99.0f);
    initMetrics();
    const TripMetrics& m = getCurrentMetrics();
    TEST_ASSERT_EQUAL_FLOAT(0.0f, m.top_speed_mph);
    TEST_ASSERT_EQUAL_FLOAT(0.0f, m.total_distance_miles);
    TEST_ASSERT_EQUAL_FLOAT(0.0f, m.peak_accel_g);
    TEST_ASSERT_EQUAL(0, m.seconds_60_to_100);
    TEST_ASSERT_EQUAL(0, m.moving_seconds);
}

void test_peak_throttle_aggression() {
    // Accelerate from standstill (speed=0) to 20 mph in one 100ms step.
    // Expected: (20.0 - 0.0) / 0.1 = 200.0 mph/s
    _mock_millis_val = 0;
    updateMetrics(makeGPS(0.0, 0.0, 0.0f), NO_ACCEL);   // stationary → run starts, prevSpeed = 0
    updateMetrics(makeGPS(0.0, 0.0, 20.0f), NO_ACCEL);  // run active: (20 - 0) / 0.1 = 200
    TEST_ASSERT_FLOAT_WITHIN(0.1f, 200.0f, getCurrentMetrics().peak_throttle_aggression);
}

void test_peak_throttle_aggression_no_run() {
    // Speed never drops to standstill — accel run never starts.
    updateMetrics(makeGPS(0.0, 0.0, 30.0f), NO_ACCEL);
    updateMetrics(makeGPS(0.0, 0.0, 50.0f), NO_ACCEL);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.0f, getCurrentMetrics().peak_throttle_aggression);
}

void test_peak_jerk_propagated_from_accel() {
    // Two calls: first with peak_jerk=100, second with peak_jerk=50.
    // Metrics must retain the maximum (100).
    AccelSummary highJerk = {1.0f, 0.5f, 0.1f, 1.0f, 0.0f, 0.0f, 0.0f, true, 100.0f};
    AccelSummary lowJerk  = {1.0f, 0.5f, 0.1f, 1.0f, 0.0f, 0.0f, 0.0f, true,  50.0f};
    updateMetrics(makeGPS(0.0, 0.0, 0.0f, /*valid=*/false), highJerk);
    updateMetrics(makeGPS(0.0, 0.0, 0.0f, /*valid=*/false), lowJerk);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 100.0f, getCurrentMetrics().peak_jerk);
}

// ── Entry point ───────────────────────────────────────────────────────────────

int main(int /*argc*/, char** /*argv*/) {
    UNITY_BEGIN();
    RUN_TEST(test_top_speed_tracking);
    RUN_TEST(test_top_speed_ignores_invalid_gps);
    RUN_TEST(test_distance_accumulation);
    RUN_TEST(test_distance_ignores_invalid_gps);
    RUN_TEST(test_zero_to_60);
    RUN_TEST(test_zero_to_60_not_captured_without_standstill);
    RUN_TEST(test_zero_to_100);
    RUN_TEST(test_quarter_mile_detection);
    RUN_TEST(test_accel_run_aborted_on_speed_drop);
    RUN_TEST(test_accel_metrics_independent_of_gps);
    RUN_TEST(test_accel_peak_tracking);
    RUN_TEST(test_speed_bands);
    RUN_TEST(test_metrics_reset_on_init);
    RUN_TEST(test_peak_throttle_aggression);
    RUN_TEST(test_peak_throttle_aggression_no_run);
    RUN_TEST(test_peak_jerk_propagated_from_accel);
    return UNITY_END();
}
