// Native unit tests for accel.cpp (computeAccelSummary) and
// storage.cpp (writeRecord column format).
//
// Run with:  pio test -e native
//
// Strategy: include accel.cpp and storage.cpp directly into this translation
// unit so that their static state (sampleBuffer, sampleCount) and the SD
// capture buffer are all accessible without a separate linking step.

// ── Stub globals (defined once, here, for the whole TU) ──────────────────────

#include <Arduino.h>   // found in stubs/ via build_flags -I stubs
#include <SD.h>        // found in stubs/ — provides File capture buffer
#include <Wire.h>      // found in stubs/ — defines TwoWire

unsigned long _mock_millis_val = 0;   // backs millis() in the Arduino.h stub
SDClass       SD;                     // backs extern SDClass SD in SD.h stub
TwoWire       Wire;                   // backs extern TwoWire Wire in Wire.h stub

// ── Units under test ──────────────────────────────────────────────────────────
#include "accel.cpp"    // exposes sampleBuffer, sampleCount, computeAccelSummary
#include "storage.cpp"  // exposes writeRecord

// ── Test framework ────────────────────────────────────────────────────────────
#include <unity.h>

// ── Helpers ───────────────────────────────────────────────────────────────────

// Directly populate the static sample buffer in accel.cpp (same TU).
static void loadSamples(const AccelSample* samples, int count) {
    resetAccelBuffer();  // sets sampleCount = 0
    int cap = (int)(sizeof(sampleBuffer) / sizeof(sampleBuffer[0]));
    int n = count < cap ? count : cap;
    for (int i = 0; i < n; i++) {
        sampleBuffer[i] = samples[i];
    }
    sampleCount = n;
}

// Count occurrences of character c in null-terminated string s.
static int countChar(const char* s, char c) {
    int n = 0;
    while (*s) { if (*s++ == c) n++; }
    return n;
}

// Return the float value of the fieldIdx-th comma-separated field (0-indexed).
static float extractField(const char* line, int fieldIdx) {
    const char* p = line;
    for (int i = 0; i < fieldIdx; i++) {
        p = strchr(p, ',');
        if (!p) return 0.0f;
        p++;
    }
    return (float)atof(p);
}

// ── Unity lifecycle ───────────────────────────────────────────────────────────

void setUp() {
    resetAccelBuffer();
    File::reset();
}

void tearDown() {}

// ── Tests ─────────────────────────────────────────────────────────────────────

void test_compute_summary_raw_axes() {
    // Known samples with predictable averages.
    AccelSample samples[4] = {
        { 1.0f,  0.5f, 0.0f },
        { 0.5f,  1.0f, 0.2f },
        { 1.5f, -0.5f, 0.4f },
        { 0.0f,  0.0f, 0.8f },
    };
    loadSamples(samples, 4);

    AccelSummary s = computeAccelSummary();

    // avg_x = (1.0 + 0.5 + 1.5 + 0.0) / 4 = 0.750
    // avg_y = (0.5 + 1.0 + -0.5 + 0.0) / 4 = 0.250
    // avg_z = (0.0 + 0.2 + 0.4 + 0.8) / 4 = 0.350
    TEST_ASSERT_TRUE(s.valid);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.750f, s.avg_x);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.250f, s.avg_y);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.350f, s.avg_z);
}

void test_compute_summary_zero_samples() {
    // setUp() already called resetAccelBuffer() — buffer is empty.
    AccelSummary s = computeAccelSummary();

    TEST_ASSERT_FALSE(s.valid);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.0f, s.avg_x);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.0f, s.avg_y);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.0f, s.avg_z);
}

void test_write_record_column_count() {
    GPSRecord gps = {};
    gps.year = 2026; gps.month = 3; gps.day = 17;
    gps.hour = 12;   gps.minute = 0; gps.second = 0; gps.centisecond = 0;
    gps.latitude = 51.5074; gps.longitude = -0.1278;
    gps.altitude_m = 10.0f; gps.speed_mph = 60.0f; gps.heading_deg = 90.0f;
    gps.satellites = 8; gps.hdop = 1.2f; gps.gps_valid = true;

    AccelSummary accel = {1.0f, 0.5f, 0.1f, 1.0f, 0.1f, 0.05f, 1.0f, true};

    writeRecord("/test.log", gps, accel);

    // 16 fields separated by 15 commas (newline is not a comma).
    TEST_ASSERT_EQUAL(15, countChar(File::captured(), ','));
}

void test_write_record_invalid_accel() {
    GPSRecord gps = {};
    gps.year = 2026; gps.month = 3; gps.day = 17;
    gps.hour = 12;   gps.minute = 0; gps.second = 0; gps.centisecond = 0;
    gps.latitude = 51.5074; gps.longitude = -0.1278;
    gps.altitude_m = 10.0f; gps.speed_mph = 30.0f; gps.heading_deg = 0.0f;
    gps.satellites = 8; gps.gps_valid = true;

    AccelSummary accel = {};   // zero-initialised
    accel.valid = false;

    writeRecord("/test.log", gps, accel);

    // Columns 13, 14, 15 (0-indexed) are avg_x, avg_y, avg_z.
    // With accel.valid = false all three must be written as 0.0000.
    const char* line = File::captured();
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 0.0f, extractField(line, 13));
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 0.0f, extractField(line, 14));
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 0.0f, extractField(line, 15));
}

void test_peak_jerk_known_step() {
    // Two samples at totalG=1.0, then two at totalG=2.0.
    // Step at i=2: |2.0 - 1.0| / (1/50) = 1.0 * 50 = 50.0 G/s
    AccelSample samples[4] = {
        { 1.0f, 0.0f, 0.0f },  // totalG = 1.0
        { 1.0f, 0.0f, 0.0f },  // totalG = 1.0
        { 2.0f, 0.0f, 0.0f },  // totalG = 2.0 — jerk = 50.0 G/s
        { 2.0f, 0.0f, 0.0f },  // totalG = 2.0 — jerk = 0
    };
    loadSamples(samples, 4);

    AccelSummary s = computeAccelSummary();

    TEST_ASSERT_TRUE(s.valid);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 50.0f, s.peak_jerk);
}

void test_peak_jerk_single_sample() {
    // Single sample — no consecutive pair to diff, so peak_jerk must be 0.
    AccelSample samples[1] = { { 1.0f, 0.0f, 0.0f } };
    loadSamples(samples, 1);

    AccelSummary s = computeAccelSummary();

    TEST_ASSERT_TRUE(s.valid);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 0.0f, s.peak_jerk);
}

// ── Scale factor tests ────────────────────────────────────────────────────────
// The BMI160 is configured for +/-4G; the scale factor is 4.0f / 32768.0f.
// These tests cross-check by computing expected floats from raw LSB values
// independently, rather than importing the ACCEL_SCALE constant.

void test_scale_factor_1g() {
    // 8192 LSB × (4.0 / 32768.0) = 1.0 G
    AccelSample samples[1] = { { 8192 * (4.0f / 32768.0f), 0.0f, 0.0f } };
    loadSamples(samples, 1);

    AccelSummary s = computeAccelSummary();

    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 1.0f, s.avg_x);
    TEST_ASSERT_FLOAT_WITHIN(0.001f,  1.0f, s.avg_g_force);
}

void test_scale_factor_full_scale() {
    // 32767 LSB × (4.0 / 32768.0) ≈ 3.9999 G — just below the 4G rail
    AccelSample samples[1] = { { 32767 * (4.0f / 32768.0f), 0.0f, 0.0f } };
    loadSamples(samples, 1);

    AccelSummary s = computeAccelSummary();

    TEST_ASSERT_FLOAT_WITHIN(0.001f, 3.9999f, s.max_g_force);
    TEST_ASSERT_TRUE(s.max_g_force < 4.0f);
}

void test_scale_factor_negative() {
    // -8192 LSB → -1.0 G; magnitude (max_g_force) should still be 1.0.
    AccelSample samples[1] = { { -8192 * (4.0f / 32768.0f), 0.0f, 0.0f } };
    loadSamples(samples, 1);

    AccelSummary s = computeAccelSummary();

    TEST_ASSERT_FLOAT_WITHIN(0.0001f, -1.0f, s.avg_x);
    TEST_ASSERT_FLOAT_WITHIN(0.001f,  1.0f,  s.max_g_force);
}

void test_scale_factor_symmetry() {
    // +8192 and -8192 raw on x: avg_x cancels to 0; magnitude of each is 1G.
    AccelSample samples[2] = {
        {  8192 * (4.0f / 32768.0f), 0.0f, 0.0f },
        { -8192 * (4.0f / 32768.0f), 0.0f, 0.0f },
    };
    loadSamples(samples, 2);

    AccelSummary s = computeAccelSummary();

    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 0.0f, s.avg_x);
    TEST_ASSERT_FLOAT_WITHIN(0.001f,  1.0f, s.max_g_force);
}

// ── Entry point ───────────────────────────────────────────────────────────────

int main(int /*argc*/, char** /*argv*/) {
    UNITY_BEGIN();
    RUN_TEST(test_compute_summary_raw_axes);
    RUN_TEST(test_compute_summary_zero_samples);
    RUN_TEST(test_write_record_column_count);
    RUN_TEST(test_write_record_invalid_accel);
    RUN_TEST(test_peak_jerk_known_step);
    RUN_TEST(test_peak_jerk_single_sample);
    RUN_TEST(test_scale_factor_1g);
    RUN_TEST(test_scale_factor_full_scale);
    RUN_TEST(test_scale_factor_negative);
    RUN_TEST(test_scale_factor_symmetry);
    return UNITY_END();
}
