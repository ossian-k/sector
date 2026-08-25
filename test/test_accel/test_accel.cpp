// Native unit tests for accel.cpp and storage.cpp.
//
// Record v3 (IMU_ORIENTATION_CORRECTION_PLAN.md) deleted the on-device
// orientation-calibration state machine, and with it the tests that exercised
// it: stationary/yaw verification, gyro-bias learning, GPS-heading blending,
// the gravity nudge, dynamic freeze, persisted quaternion round-trips, and the
// corrected max-lateral output. Those are not "tests we stopped running" —
// their subject no longer exists. The server estimates the mount transform now.
//
// What replaced them are the properties record v3 actually promises: the
// stored quantities are pure functions of the samples, the peak-jerk VECTOR
// rotates like a vector, and accel_path is rotation-INVARIANT.

#include <Arduino.h>
#include <SD.h>
#include <Wire.h>

unsigned long _mock_millis_val = 0;
SDClass SD;
TwoWire Wire;

#include "accel.cpp"
#include "storage.cpp"

#include <unity.h>

static void loadSamples(const AccelSample* samples, int count) {
    resetAccelBuffer();
    int cap = (int)(sizeof(sampleBuffer) / sizeof(sampleBuffer[0]));
    int n = count < cap ? count : cap;
    for (int i = 0; i < n; i++) {
        sampleBuffer[i] = samples[i];
        sampleBuffer[i].ts = (uint32_t)(i * (1000u / ACCEL_SAMPLE_RATE_HZ));
    }
    sampleCount = n;
}

// Rotates a sample set by an arbitrary fixed 3D rotation (roll 0.3, pitch -0.2,
// yaw 0.7 rad), standing in for an unknown mount orientation.
static void rotateSamples(AccelSample* s, int count) {
    const float r = 0.3f, p = -0.2f, y = 0.7f;
    const float cr = cosf(r), sr = sinf(r);
    const float cp = cosf(p), sp = sinf(p);
    const float cy = cosf(y), sy = sinf(y);
    // R = Rz(y) * Ry(p) * Rx(r)
    const float m[3][3] = {
        { cy*cp,  cy*sp*sr - sy*cr,  cy*sp*cr + sy*sr },
        { sy*cp,  sy*sp*sr + cy*cr,  sy*sp*cr - cy*sr },
        { -sp,    cp*sr,             cp*cr            },
    };
    for (int i = 0; i < count; i++) {
        const float x = s[i].x, yy = s[i].y, z = s[i].z;
        s[i].x = m[0][0]*x + m[0][1]*yy + m[0][2]*z;
        s[i].y = m[1][0]*x + m[1][1]*yy + m[1][2]*z;
        s[i].z = m[2][0]*x + m[2][1]*yy + m[2][2]*z;
    }
}

static AccelSummary makeSummary(bool valid = true) {
    AccelSummary s = {};
    s.max_g_force = 1.0f;
    s.rms_vibration = 0.1f;
    s.avg_x = 0.1f;
    s.avg_y = 0.05f;
    s.avg_z = 1.0f;
    s.gyro_x = 0.2f;
    s.gyro_y = -0.1f;
    s.gyro_z = 0.3f;
    s.peak_jerk_x = 1.5f;
    s.peak_jerk_y = -2.5f;
    s.peak_jerk_z = 0.5f;
    s.accel_path = 0.25f;
    s.valid = valid;
    return s;
}

void setUp() {
    resetAccelBuffer();
    resetAccelState();
    File::reset();
    closeLogFile();  // drop any slot-0 handle left open by the previous test before its mock file is wiped
    lastLoggedEpochMs = -1;
    nextRecordSequence = 1;
}

void tearDown() {}

void test_compute_summary_raw_axes() {
    AccelSample samples[4] = {
        { 1.0f,  0.5f, 0.0f, 10.0f, 20.0f, 30.0f },
        { 0.5f,  1.0f, 0.2f, 20.0f, 30.0f, 40.0f },
        { 1.5f, -0.5f, 0.4f, 30.0f, 40.0f, 50.0f },
        { 0.0f,  0.0f, 0.8f, 40.0f, 50.0f, 60.0f },
    };
    loadSamples(samples, 4);

    AccelSummary s = computeAccelSummary();

    TEST_ASSERT_TRUE(s.valid);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.750f, s.avg_x);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.250f, s.avg_y);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.350f, s.avg_z);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 25.0f, s.gyro_x);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 35.0f, s.gyro_y);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 45.0f, s.gyro_z);
}

void test_compute_summary_zero_samples() {
    AccelSummary s = computeAccelSummary();

    TEST_ASSERT_FALSE(s.valid);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.0f, s.avg_x);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.0f, s.avg_y);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.0f, s.avg_z);
}

// ── Record v3 golden layout ─────────────────────────────────────────────────

void test_record_v3_is_56_bytes() {
    // Mirrors the static_assert in storage.cpp. Kept as a runtime test too so a
    // size drift shows up as a named failure rather than a compile error in a
    // file the reader may not be looking at.
    TEST_ASSERT_EQUAL(56, RECORD_BYTES);
}

void test_write_record_binary_format() {
    GPSRecord gps = {};
    gps.year = 2026; gps.month = 3; gps.day = 17;
    gps.hour = 12; gps.minute = 0; gps.second = 0; gps.centisecond = 0;
    gps.latitude = 51.5074; gps.longitude = -0.1278;
    gps.altitude_m = 10.0f; gps.speed_mph = 60.0f; gps.heading_deg = 90.0f;
    gps.satellites = 8; gps.hdop = 1.2f; gps.gps_valid = true;

    AccelSummary accel = makeSummary();

    openLogFile("/test.log");
    writeRecord("/test.log", gps, accel);

    TEST_ASSERT_EQUAL(RECORD_BYTES, (size_t)File::capturedLen());
    const uint8_t* b = reinterpret_cast<const uint8_t*>(File::captured());
    TEST_ASSERT_EQUAL_HEX8(0x03, b[0]);   // version
    uint16_t speed = (uint16_t)b[23] | ((uint16_t)b[24] << 8);
    TEST_ASSERT_EQUAL(600u, speed);       // 60.0 mph × 10
    TEST_ASSERT_EQUAL_HEX8(0x01, b[30]);  // gps_valid

    // v3-specific offsets. These are the bytes the Worker decoder reads; if
    // either side moves, this test and records.test.js disagree.
    int16_t avgX = (int16_t)((uint16_t)b[35] | ((uint16_t)b[36] << 8));
    TEST_ASSERT_EQUAL(100, avgX);         // 0.10 G × 1000

    int16_t pjX = (int16_t)((uint16_t)b[47] | ((uint16_t)b[48] << 8));
    int16_t pjY = (int16_t)((uint16_t)b[49] | ((uint16_t)b[50] << 8));
    int16_t pjZ = (int16_t)((uint16_t)b[51] | ((uint16_t)b[52] << 8));
    TEST_ASSERT_EQUAL(15,  pjX);          //  1.5 G/s × 10
    TEST_ASSERT_EQUAL(-25, pjY);          // -2.5 G/s × 10, sign preserved
    TEST_ASSERT_EQUAL(5,   pjZ);          //  0.5 G/s × 10

    uint16_t path = (uint16_t)b[53] | ((uint16_t)b[54] << 8);
    TEST_ASSERT_EQUAL(250u, path);        // 0.25 G × 1000

    TEST_ASSERT_EQUAL_HEX8(0x00, b[55]);  // reserved byte written as zero
}

void test_write_record_invalid_accel() {
    GPSRecord gps = {};
    gps.year = 2026; gps.month = 3; gps.day = 17;
    gps.hour = 12; gps.minute = 0; gps.second = 0; gps.centisecond = 0;
    gps.latitude = 51.5074; gps.longitude = -0.1278;
    gps.altitude_m = 10.0f; gps.speed_mph = 30.0f; gps.heading_deg = 0.0f;
    gps.satellites = 8; gps.gps_valid = true;

    AccelSummary accel = {};
    accel.valid = false;

    openLogFile("/test.log");
    writeRecord("/test.log", gps, accel);

    const uint8_t* b = reinterpret_cast<const uint8_t*>(File::captured());
    // All accel fields (offsets 31-55) are zero when accel.valid=false.
    for (int off = 31; off < RECORD_BYTES; off++) {
        TEST_ASSERT_EQUAL_HEX8(0x00, b[off]);
    }
}

void test_pack_record_saturates_instead_of_wrapping() {
    // A kerb strike can genuinely exceed the peak-jerk range. Saturating keeps
    // the field readable as "at least this large"; a raw cast would wrap to the
    // opposite sign and turn a huge positive jerk into a huge negative one.
    GPSRecord gps = {};
    gps.year = 2026; gps.month = 3; gps.day = 17;
    gps.gps_valid = true;

    AccelSummary accel = makeSummary();
    accel.peak_jerk_x = 100000.0f;   // × 10 overflows int16 by a wide margin
    accel.accel_path  = 1000.0f;     // × 1000 overflows uint16

    openLogFile("/test.log");
    writeRecord("/test.log", gps, accel);

    const uint8_t* b = reinterpret_cast<const uint8_t*>(File::captured());
    int16_t pjX = (int16_t)((uint16_t)b[47] | ((uint16_t)b[48] << 8));
    uint16_t path = (uint16_t)b[53] | ((uint16_t)b[54] << 8);
    TEST_ASSERT_EQUAL(INT16_MAX, pjX);
    TEST_ASSERT_EQUAL(UINT16_MAX, path);
}

// ── Peak-jerk vector ────────────────────────────────────────────────────────

void test_peak_jerk_vector_known_step() {
    // One 1.0 G step in X across a 20 ms interval => 50 G/s along +X only.
    AccelSample samples[4] = {
        { 1.0f, 0.0f, 0.0f },
        { 1.0f, 0.0f, 0.0f },
        { 2.0f, 0.0f, 0.0f },
        { 2.0f, 0.0f, 0.0f },
    };
    loadSamples(samples, 4);

    AccelSummary s = computeAccelSummary();

    TEST_ASSERT_TRUE(s.valid);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 50.0f, s.peak_jerk_x);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 0.0f,  s.peak_jerk_y);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 0.0f,  s.peak_jerk_z);
}

void test_peak_jerk_vector_preserves_direction() {
    // The whole point of storing an arrow: a step in -Y must stay in -Y. A
    // magnitude would have thrown this away and no later rotation could
    // recover it.
    AccelSample samples[3] = {
        { 0.0f,  0.0f, 1.0f },
        { 0.0f, -0.4f, 1.0f },
        { 0.0f, -0.4f, 1.0f },
    };
    loadSamples(samples, 3);

    AccelSummary s = computeAccelSummary();

    TEST_ASSERT_FLOAT_WITHIN(0.01f, 0.0f,   s.peak_jerk_x);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, -20.0f, s.peak_jerk_y);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 0.0f,   s.peak_jerk_z);
}

void test_peak_jerk_vector_rotates_like_a_vector() {
    // Rotating the input then summarising must equal summarising then
    // rotating — that equality is exactly what lets the server apply its mount
    // transform to a stored arrow after the fact.
    AccelSample base[5] = {
        { 0.10f, 0.00f, 1.00f },
        { 0.12f, 0.05f, 1.01f },
        { 0.60f, 0.30f, 1.05f },   // the peak step
        { 0.62f, 0.31f, 1.04f },
        { 0.61f, 0.30f, 1.03f },
    };

    AccelSample plain[5];
    memcpy(plain, base, sizeof(base));
    loadSamples(plain, 5);
    AccelSummary unrotated = computeAccelSummary();

    AccelSample rotated[5];
    memcpy(rotated, base, sizeof(base));
    rotateSamples(rotated, 5);
    resetAccelState();
    loadSamples(rotated, 5);
    AccelSummary afterRotation = computeAccelSummary();

    // Rotate the unrotated result and compare against summarising the rotated
    // input. Magnitudes must match exactly; that is the invariant.
    const float magBefore = sqrtf(unrotated.peak_jerk_x * unrotated.peak_jerk_x +
                                  unrotated.peak_jerk_y * unrotated.peak_jerk_y +
                                  unrotated.peak_jerk_z * unrotated.peak_jerk_z);
    const float magAfter  = sqrtf(afterRotation.peak_jerk_x * afterRotation.peak_jerk_x +
                                  afterRotation.peak_jerk_y * afterRotation.peak_jerk_y +
                                  afterRotation.peak_jerk_z * afterRotation.peak_jerk_z);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, magBefore, magAfter);
    TEST_ASSERT_TRUE(magBefore > 1.0f);   // guard against a trivially-zero pass

    AccelSample expected[1] = { { unrotated.peak_jerk_x,
                                  unrotated.peak_jerk_y,
                                  unrotated.peak_jerk_z } };
    rotateSamples(expected, 1);
    TEST_ASSERT_FLOAT_WITHIN(0.05f, expected[0].x, afterRotation.peak_jerk_x);
    TEST_ASSERT_FLOAT_WITHIN(0.05f, expected[0].y, afterRotation.peak_jerk_y);
    TEST_ASSERT_FLOAT_WITHIN(0.05f, expected[0].z, afterRotation.peak_jerk_z);
}

void test_peak_jerk_single_sample_has_no_step() {
    AccelSample samples[1] = { { 1.0f, 0.0f, 0.0f } };
    loadSamples(samples, 1);

    AccelSummary s = computeAccelSummary();

    TEST_ASSERT_TRUE(s.valid);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 0.0f, s.peak_jerk_x);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 0.0f, s.peak_jerk_y);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 0.0f, s.peak_jerk_z);
}

void test_peak_jerk_rejects_implausible_sample_interval() {
    // Regression guard for the defect that destroyed v2's peak_jerk field:
    // jerk divides by dt, so a 1 ms millis() jitter inflates a modest step by
    // 1000x. Measured in production, v2 peak_jerk pinned its int16 on
    // essentially every logged device-day against a median of 4-5 G/s.
    //
    // A 0.5 G step tagged 1 ms apart must be read at the nominal 20 ms
    // interval (=> 25 G/s), not at 1 ms (=> 500 G/s).
    resetAccelBuffer();
    sampleBuffer[0] = { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0u };
    sampleBuffer[1] = { 0.5f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1u };
    sampleCount = 2;

    AccelSummary s = computeAccelSummary();

    TEST_ASSERT_FLOAT_WITHIN(0.5f, 25.0f, s.peak_jerk_x);
    // accel_path never divides by dt, so it is untouched by the clamp.
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 0.5f, s.accel_path);
}

void test_peak_jerk_rejects_overlong_sample_interval() {
    // The other end: a stalled sample must not read as near-zero jerk either.
    resetAccelBuffer();
    sampleBuffer[0] = { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0u };
    sampleBuffer[1] = { 0.5f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 5000u };
    sampleCount = 2;

    AccelSummary s = computeAccelSummary();

    TEST_ASSERT_FLOAT_WITHIN(0.5f, 25.0f, s.peak_jerk_x);
}

void test_gravity_cancels_in_jerk() {
    // A constant 1 G on Z contributes nothing to a difference, so a purely
    // static window has zero jerk however tilted the mount is.
    AccelSample tilted[4] = {
        { -0.217f, 0.036f, 0.995f },
        { -0.217f, 0.036f, 0.995f },
        { -0.217f, 0.036f, 0.995f },
        { -0.217f, 0.036f, 0.995f },
    };
    loadSamples(tilted, 4);

    AccelSummary s = computeAccelSummary();

    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.0f, s.peak_jerk_x);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.0f, s.peak_jerk_y);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.0f, s.peak_jerk_z);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.0f, s.accel_path);
}

// ── accel_path ──────────────────────────────────────────────────────────────

void test_accel_path_sums_step_distances() {
    // Steps of 0.1, 0.2 and 0.3 G => a path of 0.6 G. Note this is a distance
    // in G, NOT divided by dt — unlike the jerk vector.
    AccelSample samples[4] = {
        { 0.0f, 0.0f, 0.0f },
        { 0.1f, 0.0f, 0.0f },
        { 0.3f, 0.0f, 0.0f },
        { 0.6f, 0.0f, 0.0f },
    };
    loadSamples(samples, 4);

    AccelSummary s = computeAccelSummary();

    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 0.6f, s.accel_path);
}

void test_accel_path_is_rotation_invariant() {
    // The property that makes accel_path usable with no mount knowledge at
    // all: rotations preserve distances.
    AccelSample base[5] = {
        { 0.10f,  0.00f, 1.00f },
        { 0.12f,  0.05f, 1.01f },
        { 0.45f,  0.30f, 1.05f },
        { 0.20f, -0.10f, 0.98f },
        { 0.05f,  0.02f, 1.00f },
    };

    AccelSample plain[5];
    memcpy(plain, base, sizeof(base));
    loadSamples(plain, 5);
    const float pathPlain = computeAccelSummary().accel_path;

    AccelSample rotated[5];
    memcpy(rotated, base, sizeof(base));
    rotateSamples(rotated, 5);
    resetAccelState();
    loadSamples(rotated, 5);
    const float pathRotated = computeAccelSummary().accel_path;

    TEST_ASSERT_TRUE(pathPlain > 0.1f);   // guard against a trivially-zero pass
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, pathPlain, pathRotated);
}

void test_accel_path_counts_the_window_boundary_step() {
    // Without carrying the previous window's final sample, one step in five is
    // silently dropped at 50 Hz / 100 ms windows.
    AccelSample first[2] = {
        { 0.0f, 0.0f, 0.0f },
        { 0.1f, 0.0f, 0.0f },
    };
    loadSamples(first, 2);
    AccelSummary a = computeAccelSummary();
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 0.1f, a.accel_path);

    // Second window starts at 0.4 — a 0.3 step across the boundary — then
    // moves another 0.1. Total 0.4 only if the boundary step is counted.
    AccelSample second[2] = {
        { 0.4f, 0.0f, 0.0f },
        { 0.5f, 0.0f, 0.0f },
    };
    resetAccelBuffer();
    int cap = (int)(sizeof(sampleBuffer) / sizeof(sampleBuffer[0]));
    (void)cap;
    for (int i = 0; i < 2; i++) {
        sampleBuffer[i] = second[i];
        // Continue the timeline from the first window so the gap stays inside
        // MAX_BOUNDARY_GAP_MS.
        sampleBuffer[i].ts = (uint32_t)((2 + i) * (1000u / ACCEL_SAMPLE_RATE_HZ));
    }
    sampleCount = 2;

    AccelSummary b = computeAccelSummary();
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 0.4f, b.accel_path);
}

void test_accel_path_ignores_stale_boundary_after_a_gap() {
    // After a logging pause the carried sample is stale; differencing against
    // it would fabricate an enormous jerk and inflate the corner total.
    AccelSample first[2] = {
        { 0.0f, 0.0f, 0.0f },
        { 0.1f, 0.0f, 0.0f },
    };
    loadSamples(first, 2);
    (void)computeAccelSummary();

    AccelSample second[2] = {
        { 5.0f, 0.0f, 0.0f },
        { 5.1f, 0.0f, 0.0f },
    };
    resetAccelBuffer();
    for (int i = 0; i < 2; i++) {
        sampleBuffer[i] = second[i];
        sampleBuffer[i].ts = (uint32_t)(60000 + i * (1000u / ACCEL_SAMPLE_RATE_HZ));
    }
    sampleCount = 2;

    AccelSummary b = computeAccelSummary();
    // Only the in-window 0.1 step counts; the 4.9 boundary jump is rejected.
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 0.1f, b.accel_path);
}

// ── Scale and axis remapping (unchanged by record v3) ────────────────────────

void test_scale_factor_1g() {
    AccelSample samples[1] = { { 8192 * (4.0f / 32768.0f), 0.0f, 0.0f } };
    loadSamples(samples, 1);

    AccelSummary s = computeAccelSummary();

    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 1.0f, s.avg_x);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1.0f, s.max_g_force);
}

void test_scale_factor_full_scale() {
    AccelSample samples[1] = { { 32767 * (4.0f / 32768.0f), 0.0f, 0.0f } };
    loadSamples(samples, 1);

    AccelSummary s = computeAccelSummary();

    TEST_ASSERT_FLOAT_WITHIN(0.001f, 3.9999f, s.max_g_force);
    TEST_ASSERT_TRUE(s.max_g_force < 4.0f);
}

void test_scale_factor_negative() {
    AccelSample samples[1] = { { -8192 * (4.0f / 32768.0f), 0.0f, 0.0f } };
    loadSamples(samples, 1);

    AccelSummary s = computeAccelSummary();

    TEST_ASSERT_FLOAT_WITHIN(0.0001f, -1.0f, s.avg_x);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1.0f, s.max_g_force);
}

void test_scale_factor_symmetry() {
    AccelSample samples[2] = {
        {  8192 * (4.0f / 32768.0f), 0.0f, 0.0f },
        { -8192 * (4.0f / 32768.0f), 0.0f, 0.0f },
    };
    loadSamples(samples, 2);

    AccelSummary s = computeAccelSummary();

    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 0.0f, s.avg_x);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1.0f, s.max_g_force);
}

void test_axis_remapping_permutation() {
    AccelSample samples[1] = { { 1.0f, 2.0f, 3.0f } };
    loadSamples(samples, 1);

    AccelSummary s = computeAccelSummary();

    TEST_ASSERT_TRUE(s.valid);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1.0f, s.avg_x);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 2.0f, s.avg_y);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 3.0f, s.avg_z);
}

void test_axis_remapping_sign_flip() {
    AccelSample samples[1] = { { -1.5f, 0.0f, 0.0f } };
    loadSamples(samples, 1);

    AccelSummary s = computeAccelSummary();

    TEST_ASSERT_TRUE(s.valid);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, -1.5f, s.avg_x);
}

void test_level_device_reports_z_up() {
    // The coordinate contract record v3 documents: an at-rest, level device
    // reports approximately [0, 0, +1] G in the remapped sensor frame.
    AccelSample level[3] = {
        { 0.0f, 0.0f, 1.0f },
        { 0.0f, 0.0f, 1.0f },
        { 0.0f, 0.0f, 1.0f },
    };
    loadSamples(level, 3);

    AccelSummary s = computeAccelSummary();

    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.0f, s.avg_x);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.0f, s.avg_y);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1.0f, s.avg_z);
}

int main(int /*argc*/, char** /*argv*/) {
    UNITY_BEGIN();
    RUN_TEST(test_compute_summary_raw_axes);
    RUN_TEST(test_compute_summary_zero_samples);
    RUN_TEST(test_record_v3_is_56_bytes);
    RUN_TEST(test_write_record_binary_format);
    RUN_TEST(test_write_record_invalid_accel);
    RUN_TEST(test_pack_record_saturates_instead_of_wrapping);
    RUN_TEST(test_peak_jerk_vector_known_step);
    RUN_TEST(test_peak_jerk_vector_preserves_direction);
    RUN_TEST(test_peak_jerk_vector_rotates_like_a_vector);
    RUN_TEST(test_peak_jerk_single_sample_has_no_step);
    RUN_TEST(test_peak_jerk_rejects_implausible_sample_interval);
    RUN_TEST(test_peak_jerk_rejects_overlong_sample_interval);
    RUN_TEST(test_gravity_cancels_in_jerk);
    RUN_TEST(test_accel_path_sums_step_distances);
    RUN_TEST(test_accel_path_is_rotation_invariant);
    RUN_TEST(test_accel_path_counts_the_window_boundary_step);
    RUN_TEST(test_accel_path_ignores_stale_boundary_after_a_gap);
    RUN_TEST(test_scale_factor_1g);
    RUN_TEST(test_scale_factor_full_scale);
    RUN_TEST(test_scale_factor_negative);
    RUN_TEST(test_scale_factor_symmetry);
    RUN_TEST(test_axis_remapping_permutation);
    RUN_TEST(test_axis_remapping_sign_flip);
    RUN_TEST(test_level_device_reports_z_up);
    return UNITY_END();
}
