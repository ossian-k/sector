// Native unit tests for src/embedded/storage.cpp

#include <Arduino.h>
#include <SD.h>
#include <SPI.h>

unsigned long _mock_millis_val = 0;
SDClass SD;

#include "config.h"
#include "gps.h"
#include "accel.h"
#include "storage.cpp"

#include <unity.h>

static void setupDir(const char* const* names, int count) {
    SD.reset();
    int n = count < (int)(sizeof(_mock_dir_entries) / sizeof(_mock_dir_entries[0])) ? count
                                                                                     : (int)(sizeof(_mock_dir_entries) / sizeof(_mock_dir_entries[0]));
    for (int i = 0; i < n; i++) {
        _mock_dir_entries[i].name = names[i];
        _mock_dir_entries[i].isDir = false;
    }
    _mock_dir_entry_count = n;
    _mock_dir_entry_pos = 0;
}

static int countChar(const char* s, char c) {
    int n = 0;
    while (*s) {
        if (*s++ == c) n++;
    }
    return n;
}

void setUp() {
    SD.reset();
    _mock_millis_val = 0;
    sdBusy = false;
    lastLoggedEpochMs = -1;
    nextRecordSequence = 1;
    _mock_getLocalTime_result = false;
    _mock_local_time = {};
    configureStoragePaths("device-1");
}

void tearDown() {}

void test_count_unsynced_files_only_counts_logenc() {
    const char* names[] = {
        "2026-03-17-09.logenc",
        "2026-03-17.metrics",
        "2026-03-18-10.logenc",
        "notes.txt"
    };
    setupDir(names, 4);
    TEST_ASSERT_EQUAL(2, countUnsyncedFiles());
}

void test_get_unsynced_files_returns_full_paths() {
    const char* names[] = {
        "2026-03-17-09.logenc",
        "2026-03-17.metrics",
        "2026-03-18-10.logenc"
    };
    setupDir(names, 3);

    String paths[8];
    int count = getUnsyncedFiles(paths, 8);

    TEST_ASSERT_EQUAL(2, count);
    TEST_ASSERT_TRUE(paths[0].endsWith(".logenc"));
    TEST_ASSERT_TRUE(paths[1].endsWith(".logenc"));
    TEST_ASSERT_EQUAL_STRING("/device-1/log/2026-03-17-09.logenc", paths[0].c_str());
    TEST_ASSERT_EQUAL_STRING("/device-1/log/2026-03-18-10.logenc", paths[1].c_str());
}

void test_get_unsynced_files_page_skips_prior_matches() {
    const char* names[] = {
        "2026-03-17-09.logenc",
        "2026-03-17.metrics",
        "2026-03-18-10.logenc",
        "2026-03-19-11.logenc"
    };
    setupDir(names, 4);

    String paths[2];
    int count = getUnsyncedFilesPage(paths, 2, 1);

    TEST_ASSERT_EQUAL(2, count);
    TEST_ASSERT_EQUAL_STRING("/device-1/log/2026-03-18-10.logenc", paths[0].c_str());
    TEST_ASSERT_EQUAL_STRING("/device-1/log/2026-03-19-11.logenc", paths[1].c_str());
}

void test_get_unsynced_metrics_files_returns_metrics_only() {
    const char* names[] = {
        "2026-03-17-09.logenc",
        "2026-03-18.metrics",
        "2026-03-17.metrics"
    };
    setupDir(names, 3);

    String paths[8];
    int count = getUnsyncedMetricsFiles(paths, 8);

    TEST_ASSERT_EQUAL(2, count);
    TEST_ASSERT_TRUE(paths[0].endsWith(".metrics"));
    TEST_ASSERT_TRUE(paths[1].endsWith(".metrics"));
}

void test_write_record_binary_format() {
    GPSRecord gps = {};
    gps.year = 2026; gps.month = 3; gps.day = 18;
    gps.hour = 14; gps.minute = 30; gps.second = 0; gps.centisecond = 0;
    gps.latitude = 51.5074; gps.longitude = -0.1278;
    gps.altitude_m = 10.0f; gps.speed_mph = 60.0f; gps.heading_deg = 90.0f;
    gps.satellites = 8; gps.hdop = 1.2f; gps.gps_valid = true;

    AccelSummary accel = {};
    accel.max_g_force = 1.5f;
    accel.max_lateral_g = 0.5f;
    accel.rms_vibration = 0.1f;
    accel.avg_g_force = 1.0f;
    accel.avg_x = 0.1f;
    accel.avg_y = 0.05f;
    accel.avg_z = 1.0f;
    accel.gyro_x = 0.2f;
    accel.gyro_y = -0.1f;
    accel.gyro_z = 0.3f;
    accel.longitudinal_g = 0.09f;
    accel.lateral_g = 0.04f;
    accel.vertical_g = 0.01f;
    accel.yaw_rate_dps = 0.3f;
    accel.fused_heading_deg = 92.0f;
    accel.roll_deg = 1.5f;
    accel.pitch_deg = -0.5f;
    accel.orientation_confidence = 0.9f;
    accel.valid = true;

    writeRecord("/test.logenc", gps, accel);

    TEST_ASSERT_EQUAL(RECORD_BYTES, (size_t)File::capturedLen());

    const uint8_t* b = reinterpret_cast<const uint8_t*>(File::captured());

    // version byte
    TEST_ASSERT_EQUAL_HEX8(0x01, b[0]);

    // seq starts at 1 after setUp() resets nextRecordSequence
    uint32_t seq = (uint32_t)b[1] | ((uint32_t)b[2] << 8) | ((uint32_t)b[3] << 16) | ((uint32_t)b[4] << 24);
    TEST_ASSERT_EQUAL(1u, seq);

    // speed: 60.0 mph × 10 = 600
    uint16_t speed = (uint16_t)b[23] | ((uint16_t)b[24] << 8);
    TEST_ASSERT_EQUAL(600u, speed);

    // heading: 90.0 × 10 = 900
    uint16_t heading = (uint16_t)b[25] | ((uint16_t)b[26] << 8);
    TEST_ASSERT_EQUAL(900u, heading);

    // gps_valid
    TEST_ASSERT_EQUAL_HEX8(0x01, b[30]);

    // max_g_force: 1.5 × 1000 = 1500
    int16_t max_g = (int16_t)((uint16_t)b[31] | ((uint16_t)b[32] << 8));
    TEST_ASSERT_EQUAL(1500, max_g);

    // orientation_confidence: 0.9 × 255 = 229 (truncated)
    TEST_ASSERT_EQUAL((uint8_t)(0.9f * 255.0f), b[65]);
}

void test_write_record_preserves_missing_hdop_sentinel() {
    GPSRecord gps = {};
    gps.year = 2026; gps.month = 3; gps.day = 18;
    gps.hour = 14; gps.minute = 30; gps.second = 0; gps.centisecond = 0;
    gps.latitude = 51.5074; gps.longitude = -0.1278;
    gps.altitude_m = 10.0f; gps.speed_mph = 60.0f; gps.heading_deg = 90.0f;
    gps.satellites = 8; gps.hdop = -1.0f; gps.gps_valid = false;

    AccelSummary accel = {};
    writeRecord("/test.logenc", gps, accel);

    const uint8_t* b = reinterpret_cast<const uint8_t*>(File::captured());
    int16_t hdop = (int16_t)((uint16_t)b[28] | ((uint16_t)b[29] << 8));
    TEST_ASSERT_EQUAL(-10, hdop);
}

void test_read_and_decrypt_record_rejects_unknown_version() {
    uint8_t raw[RECORD_BYTES] = {};
    raw[0] = 0x7F;
    _sd_mock_read_content = reinterpret_cast<const char*>(raw);
    _sd_mock_content_len = RECORD_BYTES;
    _sd_mock_read_pos = 0;

    File file = SD.open("/test.logenc", FILE_READ);
    char out[256] = {};
    TEST_ASSERT_EQUAL(-1, readAndDecryptRecord(file, out, sizeof(out)));
}

void test_write_record_sdbusy_cleared() {
    GPSRecord gps = {};
    AccelSummary accel = {};

    writeRecord("/test.logenc", gps, accel);
    TEST_ASSERT_FALSE(sdBusy);
}

void test_boot_session_log_path_format() {
    TEST_ASSERT_EQUAL_STRING("/device-1/log/2026-03-18-14-b00000042.logenc",
                             getLogPath(2026, 3, 18, 14, 42).c_str());
}

void test_legacy_hourly_log_path_zero_pads_when_boot_id_omitted() {
    TEST_ASSERT_EQUAL_STRING("/device-1/log/2026-01-05-03.logenc", getLogPath(2026, 1, 5, 3).c_str());
}

void test_metrics_path_format() {
    TEST_ASSERT_EQUAL_STRING("/device-1/metrics/2026-03-18.metrics", getMetricsPath(2026, 3, 18).c_str());
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_count_unsynced_files_only_counts_logenc);
    RUN_TEST(test_get_unsynced_files_returns_full_paths);
    RUN_TEST(test_get_unsynced_files_page_skips_prior_matches);
    RUN_TEST(test_get_unsynced_metrics_files_returns_metrics_only);
    RUN_TEST(test_write_record_binary_format);
    RUN_TEST(test_write_record_preserves_missing_hdop_sentinel);
    RUN_TEST(test_read_and_decrypt_record_rejects_unknown_version);
    RUN_TEST(test_write_record_sdbusy_cleared);
    RUN_TEST(test_boot_session_log_path_format);
    RUN_TEST(test_legacy_hourly_log_path_zero_pads_when_boot_id_omitted);
    RUN_TEST(test_metrics_path_format);
    return UNITY_END();
}
