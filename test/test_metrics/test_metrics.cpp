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
bool   isSDMounted()                                            { return true; }
bool   initLogsDir()                                            { return true; }
float  getSDFreeSpaceGB()                                       { return 0.0f; }
int    countUnsyncedFiles()                                     { return 0; }
int    countSyncedFiles()                                       { return 0; }
int    getUnsyncedFiles(String*, int)                           { return 0; }
int    getUnsyncedFilesPage(String*, int, int)                  { return 0; }
bool   markFileSynced(const String&)                            { return true; }
int    getUnsyncedMetricsFiles(String*, int)                    { return 0; }
int    getUnsyncedMetricsFilesPage(String*, int, int)           { return 0; }
bool   writeRecord(const String&, const GPSRecord&, const AccelSummary&) { return true; }

// ── Unit under test ───────────────────────────────────────────────────────────
#include "metrics.cpp"

// ── Test framework ────────────────────────────────────────────────────────────
#include <unity.h>

// ── Helpers ───────────────────────────────────────────────────────────────────

static AccelSummary makeAccelSummary(float maxG,
                                     float maxLat,
                                     float rms,
                                     float avgG,
                                     bool valid,
                                     float longitudinalG = 0.0f,
                                     float peakJerk = 0.0f) {
    // maxLat/avgG/longitudinalG are accepted but ignored: record v3 removed
    // max_lateral_g, avg_g_force and the corrected longitudinal output from
    // AccelSummary. The parameters stay so the many call sites below keep
    // reading as before; only the assertions changed.
    (void)maxLat; (void)avgG; (void)longitudinalG;
    AccelSummary s = {};
    s.max_g_force = maxG;
    s.rms_vibration = rms;
    s.valid = valid;
    // peak_jerk is now a vector; metrics tracks its norm, so putting the whole
    // magnitude on one axis makes the expected norm equal to peakJerk.
    s.peak_jerk_x = peakJerk;
    return s;
}

static const AccelSummary NO_ACCEL = makeAccelSummary(0.0f, 0.0f, 0.0f, 0.0f, false);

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
    // peak_braking_g / peak_lateral_g were removed with record v3 — both were
    // fed from firmware's corrected outputs, which no longer exist. Only the
    // rotation-invariant peak total G survives on device.
    AccelSummary a = makeAccelSummary(3.0f, 1.5f, 0.5f, 1.2f, true, -0.8f);
    updateMetrics(makeGPS(0.0, 0.0, 0.0f, /*valid=*/false), a);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 3.0f, getCurrentMetrics().peak_accel_g);
}

void test_accel_peak_tracking() {
    updateMetrics(makeGPS(0.000, 0.0, 30.0f), makeAccelSummary(2.0f, 1.0f, 0.3f, 1.1f, true));
    updateMetrics(makeGPS(0.001, 0.0, 30.0f), makeAccelSummary(4.5f, 0.5f, 0.4f, 1.2f, true));
    updateMetrics(makeGPS(0.002, 0.0, 30.0f), makeAccelSummary(1.0f, 2.8f, 0.2f, 1.0f, true));
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 4.5f, getCurrentMetrics().peak_accel_g);
}

void test_peak_jerk_tracks_vector_norm() {
    // metrics stores the NORM of the peak-jerk vector: rotation-invariant, so
    // it is meaningful on device without any mount knowledge. Taking the
    // magnitude here discards nothing — the arrow is already in the record.
    AccelSummary a = makeAccelSummary(1.0f, 0.0f, 0.0f, 0.0f, true);
    a.peak_jerk_x = 3.0f;
    a.peak_jerk_y = 4.0f;   // 3-4-5 triangle
    a.peak_jerk_z = 0.0f;
    updateMetrics(makeGPS(0.0, 0.0, 30.0f), a);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 5.0f, getCurrentMetrics().peak_jerk);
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
    updateMetrics(makeGPS(0.0, 0.0, 99.0f), makeAccelSummary(3.0f, 1.0f, 0.5f, 1.2f, true));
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
    AccelSummary highJerk = makeAccelSummary(1.0f, 0.5f, 0.1f, 1.0f, true, 0.0f, 100.0f);
    AccelSummary lowJerk  = makeAccelSummary(1.0f, 0.5f, 0.1f, 1.0f, true, 0.0f, 50.0f);
    updateMetrics(makeGPS(0.0, 0.0, 0.0f, /*valid=*/false), highJerk);
    updateMetrics(makeGPS(0.0, 0.0, 0.0f, /*valid=*/false), lowJerk);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 100.0f, getCurrentMetrics().peak_jerk);
}

// ── Additional edge-case tests ────────────────────────────────────────────────

// Once zero_to_60_sec is captured it must persist even if GPS becomes invalid.
void test_zero60_survives_gps_going_invalid() {
    _mock_millis_val = 0;
    updateMetrics(makeGPS(0.0, 0.0, 0.5f, true), NO_ACCEL);   // stationary → run starts

    _mock_millis_val = 2000;
    updateMetrics(makeGPS(0.01, 0.0, 70.0f, true), NO_ACCEL); // zero-60 captured at 2 s

    // GPS becomes invalid — updateMetrics returns early; captured value must be intact.
    _mock_millis_val = 3000;
    updateMetrics(makeGPS(0.01, 0.0, 70.0f, false), NO_ACCEL);

    TEST_ASSERT_FLOAT_WITHIN(0.01f, 2.0f, getCurrentMetrics().zero_to_60_sec);
}

// zero_to_100_sec must remain 0 when speed only reaches 70 mph (below 100).
void test_zero100_not_captured_below_100mph() {
    _mock_millis_val = 0;
    updateMetrics(makeGPS(0.0, 0.0, 0.5f), NO_ACCEL);   // starts run

    _mock_millis_val = 2000;
    updateMetrics(makeGPS(0.01, 0.0, 70.0f), NO_ACCEL); // 70 mph — not enough

    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.0f, getCurrentMetrics().zero_to_100_sec);
}

// Quarter-mile trap speed and time must be captured when distance crosses
// QUARTER_MILE_METRES.  Starting at 51.5°N, 10 steps of 0.000365° north:
//   dist per step ≈ 6 371 000 × 0.000365 × π/180 ≈ 40.58 m
//   10 steps      ≈ 405.8 m  >  QUARTER_MILE_METRES (402.336 m)
void test_quarter_mile_trap_speed_captured() {
    _mock_millis_val = 0;
    updateMetrics(makeGPS(51.5000, -0.1000, 0.5f), NO_ACCEL); // stationary → run starts

    double lat = 51.5000;
    for (int i = 1; i <= 10; i++) {
        _mock_millis_val = (unsigned long)(i * 100);
        lat += 0.000365;
        updateMetrics(makeGPS(lat, -0.1000, 80.0f), NO_ACCEL);
    }

    const TripMetrics& m = getCurrentMetrics();
    TEST_ASSERT_TRUE(m.quarter_mile_sec > 0.0f);
    TEST_ASSERT_FLOAT_WITHIN(1.0f, 80.0f, m.quarter_trap_mph);
}

// top_speed_mph must equal the maximum value seen, not the last one.
void test_top_speed_tracks_maximum_only() {
    updateMetrics(makeGPS(0.000, 0.0,  50.0f), NO_ACCEL);
    updateMetrics(makeGPS(0.001, 0.0,  80.0f), NO_ACCEL);
    updateMetrics(makeGPS(0.002, 0.0, 120.0f), NO_ACCEL);
    updateMetrics(makeGPS(0.003, 0.0,  90.0f), NO_ACCEL);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 120.0f, getCurrentMetrics().top_speed_mph);
}

// 10 records at (51.5°N, -0.1°) stepping 0.001° north → 9 segments.
// Each segment ≈ 111.19 m; total ≈ 1000.7 m / 1609.344 ≈ 0.622 miles.
void test_distance_accumulates_across_10_records() {
    double lat = 51.5000;
    for (int i = 0; i < 10; i++) {
        updateMetrics(makeGPS(lat, -0.1000, 30.0f), NO_ACCEL);
        lat += 0.001;
    }
    // 9 × 111.19 m / 1609.344 ≈ 0.622 miles
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 0.622f, getCurrentMetrics().total_distance_miles);
}

// Invalid records must not update prevLat/prevLon or add to distance.
// The invalid record sits at 52.0000 N — a huge jump that would skew distance
// if prevLat were updated.  The final valid record is only 0.001° from the
// first, giving one segment ≈ 111.19 m / 1609.344 ≈ 0.069 miles.
// (Steps > 500 m are filtered by the sanity check in metrics.cpp, so we keep
// the valid step well under that limit.)
void test_distance_invalid_records_do_not_contribute() {
    updateMetrics(makeGPS(51.5000, -0.1000, 30.0f, true),  NO_ACCEL); // sets prevLat
    updateMetrics(makeGPS(52.0000, -0.1000, 30.0f, false), NO_ACCEL); // invalid — ignored
    updateMetrics(makeGPS(51.5010, -0.1000, 30.0f, true),  NO_ACCEL); // 0.001° step from 51.5000

    // Only one segment: 51.5000 → 51.5010 ≈ 0.069 miles
    TEST_ASSERT_FLOAT_WITHIN(0.005f, 0.069f, getCurrentMetrics().total_distance_miles);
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
    RUN_TEST(test_peak_jerk_tracks_vector_norm);
    RUN_TEST(test_speed_bands);
    RUN_TEST(test_metrics_reset_on_init);
    RUN_TEST(test_peak_throttle_aggression);
    RUN_TEST(test_peak_throttle_aggression_no_run);
    RUN_TEST(test_peak_jerk_propagated_from_accel);
    // ── Edge-case additions ──────────────────────────────────────────
    RUN_TEST(test_zero60_survives_gps_going_invalid);
    RUN_TEST(test_zero100_not_captured_below_100mph);
    RUN_TEST(test_quarter_mile_trap_speed_captured);
    RUN_TEST(test_top_speed_tracks_maximum_only);
    RUN_TEST(test_distance_accumulates_across_10_records);
    RUN_TEST(test_distance_invalid_records_do_not_contribute);
    return UNITY_END();
}
