// Native unit tests for accel.cpp and storage.cpp.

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

static int countChar(const char* s, char c) {
    int n = 0;
    while (*s) {
        if (*s++ == c) n++;
    }
    return n;
}

static float extractField(const char* line, int fieldIdx) {
    const char* p = line;
    for (int i = 0; i < fieldIdx; i++) {
        p = strchr(p, ',');
        if (!p) return 0.0f;
        p++;
    }
    return (float)atof(p);
}

static AccelSummary makeSummary(bool valid = true) {
    AccelSummary s = {};
    s.max_g_force = 1.0f;
    s.max_lateral_g = 0.5f;
    s.rms_vibration = 0.1f;
    s.avg_g_force = 1.0f;
    s.avg_x = 0.1f;
    s.avg_y = 0.05f;
    s.avg_z = 1.0f;
    s.gyro_x = 0.2f;
    s.gyro_y = -0.1f;
    s.gyro_z = 0.3f;
    s.longitudinal_g = 0.09f;
    s.lateral_g = 0.04f;
    s.vertical_g = 0.01f;
    s.yaw_rate_dps = 0.3f;
    s.mount_yaw_offset_deg = 12.0f;
    s.mount_roll_offset_deg = 1.5f;
    s.mount_pitch_offset_deg = -0.5f;
    s.mount_status_bits = 0x0B;
    s.valid = valid;
    s.peak_jerk = 0.0f;
    return s;
}

void setUp() {
    resetAccelBuffer();
    resetAccelCalibrationState();
    _prefs_clear();
    File::reset();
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

    AccelSummary s = computeAccelSummary(false, 0.0f, 0.0f);

    TEST_ASSERT_TRUE(s.valid);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.750f, s.avg_x);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.250f, s.avg_y);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.350f, s.avg_z);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 25.0f, s.gyro_x);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 35.0f, s.gyro_y);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 45.0f, s.gyro_z);
}

void test_compute_summary_zero_samples() {
    AccelSummary s = computeAccelSummary(false, 0.0f, 0.0f);

    TEST_ASSERT_FALSE(s.valid);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.0f, s.avg_x);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.0f, s.avg_y);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.0f, s.avg_z);
}

void test_write_record_binary_format() {
    GPSRecord gps = {};
    gps.year = 2026; gps.month = 3; gps.day = 17;
    gps.hour = 12; gps.minute = 0; gps.second = 0; gps.centisecond = 0;
    gps.latitude = 51.5074; gps.longitude = -0.1278;
    gps.altitude_m = 10.0f; gps.speed_mph = 60.0f; gps.heading_deg = 90.0f;
    gps.satellites = 8; gps.hdop = 1.2f; gps.gps_valid = true;

    AccelSummary accel = makeSummary();

    writeRecord("/test.log", gps, accel);

    TEST_ASSERT_EQUAL(RECORD_BYTES, (size_t)File::capturedLen());
    const uint8_t* b = reinterpret_cast<const uint8_t*>(File::captured());
    TEST_ASSERT_EQUAL_HEX8(0x02, b[0]);  // version
    uint16_t speed = (uint16_t)b[23] | ((uint16_t)b[24] << 8);
    TEST_ASSERT_EQUAL(600u, speed);       // 60.0 mph × 10
    TEST_ASSERT_EQUAL_HEX8(0x01, b[30]); // gps_valid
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

    writeRecord("/test.log", gps, accel);

    const uint8_t* b = reinterpret_cast<const uint8_t*>(File::captured());
    // All accel fields (offsets 31-65) should be zero when accel.valid=false
    for (int off = 31; off <= 65; off++) {
        TEST_ASSERT_EQUAL_HEX8(0x00, b[off]);
    }
}

void test_peak_jerk_known_step() {
    AccelSample samples[4] = {
        { 1.0f, 0.0f, 0.0f },
        { 1.0f, 0.0f, 0.0f },
        { 2.0f, 0.0f, 0.0f },
        { 2.0f, 0.0f, 0.0f },
    };
    loadSamples(samples, 4);

    AccelSummary s = computeAccelSummary(false, 0.0f, 0.0f);

    TEST_ASSERT_TRUE(s.valid);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 50.0f, s.peak_jerk);
}

void test_peak_jerk_single_sample() {
    AccelSample samples[1] = { { 1.0f, 0.0f, 0.0f } };
    loadSamples(samples, 1);

    AccelSummary s = computeAccelSummary(false, 0.0f, 0.0f);

    TEST_ASSERT_TRUE(s.valid);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 0.0f, s.peak_jerk);
}

void test_scale_factor_1g() {
    AccelSample samples[1] = { { 8192 * (4.0f / 32768.0f), 0.0f, 0.0f } };
    loadSamples(samples, 1);

    AccelSummary s = computeAccelSummary(false, 0.0f, 0.0f);

    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 1.0f, s.avg_x);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1.0f, s.avg_g_force);
}

void test_scale_factor_full_scale() {
    AccelSample samples[1] = { { 32767 * (4.0f / 32768.0f), 0.0f, 0.0f } };
    loadSamples(samples, 1);

    AccelSummary s = computeAccelSummary(false, 0.0f, 0.0f);

    TEST_ASSERT_FLOAT_WITHIN(0.001f, 3.9999f, s.max_g_force);
    TEST_ASSERT_TRUE(s.max_g_force < 4.0f);
}

void test_scale_factor_negative() {
    AccelSample samples[1] = { { -8192 * (4.0f / 32768.0f), 0.0f, 0.0f } };
    loadSamples(samples, 1);

    AccelSummary s = computeAccelSummary(false, 0.0f, 0.0f);

    TEST_ASSERT_FLOAT_WITHIN(0.0001f, -1.0f, s.avg_x);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1.0f, s.max_g_force);
}

void test_scale_factor_symmetry() {
    AccelSample samples[2] = {
        {  8192 * (4.0f / 32768.0f), 0.0f, 0.0f },
        { -8192 * (4.0f / 32768.0f), 0.0f, 0.0f },
    };
    loadSamples(samples, 2);

    AccelSummary s = computeAccelSummary(false, 0.0f, 0.0f);

    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 0.0f, s.avg_x);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1.0f, s.max_g_force);
}

void test_axis_remapping_permutation() {
    AccelSample samples[1] = { { 1.0f, 2.0f, 3.0f } };
    loadSamples(samples, 1);

    AccelSummary s = computeAccelSummary(false, 0.0f, 0.0f);

    TEST_ASSERT_TRUE(s.valid);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1.0f, s.avg_x);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 2.0f, s.avg_y);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 3.0f, s.avg_z);
}

void test_axis_remapping_sign_flip() {
    AccelSample samples[1] = { { -1.5f, 0.0f, 0.0f } };
    loadSamples(samples, 1);

    AccelSummary s = computeAccelSummary(false, 0.0f, 0.0f);

    TEST_ASSERT_TRUE(s.valid);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, -1.5f, s.avg_x);
}

void test_stationary_windows_verify_gravity_and_report_mount() {
    AccelSample tiltedStop[5] = {
        { -0.217f, 0.036f, 0.995f, 0.0f, 0.0f, 0.0f },
        { -0.217f, 0.036f, 0.995f, 0.0f, 0.0f, 0.0f },
        { -0.217f, 0.036f, 0.995f, 0.0f, 0.0f, 0.0f },
        { -0.217f, 0.036f, 0.995f, 0.0f, 0.0f, 0.0f },
        { -0.217f, 0.036f, 0.995f, 0.0f, 0.0f, 0.0f },
    };

    AccelSummary s = {};
    for (int i = 0; i < 40; i++) {
        loadSamples(tiltedStop, 5);
        s = computeAccelSummary(true, 0.0f, 0.0f);
    }

    TEST_ASSERT_TRUE((s.mount_status_bits & 0x01) != 0);
    TEST_ASSERT_TRUE(fabsf(s.mount_pitch_offset_deg) > 5.0f);
}

void test_stationary_calibration_learns_gyro_bias() {
    AccelSample biasedStop[5] = {
        { 0.0f, 0.0f, 1.0f, 0.8f, -0.4f, 1.2f },
        { 0.0f, 0.0f, 1.0f, 0.8f, -0.4f, 1.2f },
        { 0.0f, 0.0f, 1.0f, 0.8f, -0.4f, 1.2f },
        { 0.0f, 0.0f, 1.0f, 0.8f, -0.4f, 1.2f },
        { 0.0f, 0.0f, 1.0f, 0.8f, -0.4f, 1.2f },
    };

    for (int i = 0; i < 30; i++) {
        loadSamples(biasedStop, 5);
        (void)computeAccelSummary(true, 0.0f, 0.0f);
    }

    loadSamples(biasedStop, 5);
    AccelSummary s = computeAccelSummary(true, 0.0f, 0.0f);

    TEST_ASSERT_FLOAT_WITHIN(0.05f, 0.0f, s.yaw_rate_dps);
}

void test_gps_yaw_correction_requires_minimum_speed() {
    AccelSample flat[5] = {
        { 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f },
        { 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f },
        { 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f },
        { 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f },
        { 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f },
    };

    gravityVerifiedThisSession = true;
    loadSamples(flat, 5);
    AccelSummary lowSpeed = computeAccelSummary(true, 10.0f, 90.0f);
    TEST_ASSERT_TRUE((lowSpeed.mount_status_bits & 0x02) == 0);

    AccelSummary highSpeed = {};
    for (int i = 0; i < CALIBRATION_WINDOW_SUMMARIES; i++) {
        loadSamples(flat, 5);
        highSpeed = computeAccelSummary(true, 30.0f, 90.0f);
    }
    TEST_ASSERT_TRUE((highSpeed.mount_status_bits & 0x02) != 0);
}

void test_corrected_max_lateral_uses_gravity_compensated_values() {
    AccelSample driving[4] = {
        { -0.10f, 0.05f, 1.00f, 0.0f, 0.0f, 0.0f },
        { -0.10f, 0.32f, 1.00f, 0.0f, 0.0f, 0.0f },
        { -0.10f, -0.18f, 1.00f, 0.0f, 0.0f, 0.0f },
        { -0.10f, 0.12f, 1.00f, 0.0f, 0.0f, 0.0f },
    };
    loadSamples(driving, 4);

    AccelSummary s = computeAccelSummary(true, 30.0f, 0.0f);

    TEST_ASSERT_FLOAT_WITHIN(0.02f, 0.32f, s.max_lateral_g);
}

void test_persisted_calibration_round_trips() {
    orientationQ = quaternionFromEuler(0.1f, -0.2f, 0.3f);
    gyroBiasX = 0.6f;
    gyroBiasY = -0.2f;
    gyroBiasZ = 0.9f;
    savePersistedCalibration();

    resetAccelCalibrationState();
    loadPersistedCalibration();

    TEST_ASSERT_TRUE(persistedCalibrationLoaded);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.6f, gyroBiasX);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, -0.2f, gyroBiasY);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.9f, gyroBiasZ);
}

void test_dynamic_freeze_sets_status_bit() {
    AccelSample turning[5] = {
        { 0.0f, 0.20f, 1.0f, 0.0f, 0.0f, 9.0f },
        { 0.0f, 0.20f, 1.0f, 0.0f, 0.0f, 9.0f },
        { 0.0f, 0.20f, 1.0f, 0.0f, 0.0f, 9.0f },
        { 0.0f, 0.20f, 1.0f, 0.0f, 0.0f, 9.0f },
        { 0.0f, 0.20f, 1.0f, 0.0f, 0.0f, 9.0f },
    };

    loadSamples(turning, 5);
    AccelSummary s = computeAccelSummary(false, 0.0f, 0.0f);

    TEST_ASSERT_TRUE((s.mount_status_bits & 0x04) != 0);
}

int main(int /*argc*/, char** /*argv*/) {
    UNITY_BEGIN();
    RUN_TEST(test_compute_summary_raw_axes);
    RUN_TEST(test_compute_summary_zero_samples);
    RUN_TEST(test_write_record_binary_format);
    RUN_TEST(test_write_record_invalid_accel);
    RUN_TEST(test_peak_jerk_known_step);
    RUN_TEST(test_peak_jerk_single_sample);
    RUN_TEST(test_scale_factor_1g);
    RUN_TEST(test_scale_factor_full_scale);
    RUN_TEST(test_scale_factor_negative);
    RUN_TEST(test_scale_factor_symmetry);
    RUN_TEST(test_axis_remapping_permutation);
    RUN_TEST(test_axis_remapping_sign_flip);
    RUN_TEST(test_stationary_windows_verify_gravity_and_report_mount);
    RUN_TEST(test_stationary_calibration_learns_gyro_bias);
    RUN_TEST(test_gps_yaw_correction_requires_minimum_speed);
    RUN_TEST(test_corrected_max_lateral_uses_gravity_compensated_values);
    RUN_TEST(test_persisted_calibration_round_trips);
    RUN_TEST(test_dynamic_freeze_sets_status_bit);
    return UNITY_END();
}
