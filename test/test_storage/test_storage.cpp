// Native unit tests for src/embedded/storage.cpp
//
// Run with:  pio test -e native
//
// Strategy: include storage.cpp directly into this translation unit so that
// the SD mock globals (write-capture, dir-mock, rename-mock) are shared across
// the whole TU without any separate linking step.

// ── Stub globals (defined once, here, for the whole TU) ───────────────
#include <Arduino.h>   // found in stubs/
#include <SD.h>        // found in stubs/ — provides dir mock, rename mock
#include <SPI.h>       // found in stubs/ — provides SPIClass

unsigned long _mock_millis_val = 0;
SDClass       SD;

// ── Unit under test ───────────────────────────────────────────────────
#include "config.h"
#include "gps.h"
#include "accel.h"
#include "storage.cpp"

// ── Test framework ────────────────────────────────────────────────────
#include <unity.h>

// ── Helpers ───────────────────────────────────────────────────────────

// Populate the mock directory with up to `count` basenames.
// Call before any storage function that iterates the log directory.
static void setupDir(const char* const* names, int count) {
    SD.reset();
    int cap = (int)(sizeof(_mock_dir_entries) / sizeof(_mock_dir_entries[0]));
    int n   = count < cap ? count : cap;
    for (int i = 0; i < n; i++) {
        _mock_dir_entries[i].name  = names[i];
        _mock_dir_entries[i].isDir = false;
    }
    _mock_dir_entry_count = n;
    _mock_dir_entry_pos   = 0;
}

// Count occurrences of character c in null-terminated string s.
static int countChar(const char* s, char c) {
    int n = 0;
    while (*s) { if (*s++ == c) n++; }
    return n;
}

// ── Unity lifecycle ───────────────────────────────────────────────────

void setUp() {
    SD.reset();
    _mock_millis_val = 0;
    sdBusy = false;
    lastLoggedEpochMs = -1;
    nextRecordSequence = 1;
    _mock_getLocalTime_result = false;
    _mock_local_time = {};
}

void tearDown() {}

// ── Tests: countUnsyncedFiles ─────────────────────────────────────────

// Only .log files (not .log.synced, not .metrics) should be counted.
void test_count_unsynced_files() {
    const char* names[] = {
        "2026-03-17.log",
        "2026-03-17.log.synced",
        "2026-03-18.log",
        "2026-03-18.metrics"
    };
    setupDir(names, 4);
    TEST_ASSERT_EQUAL(2, countUnsyncedFiles());
}

// Empty dir (SD.open returns invalid) → 0.
void test_count_unsynced_files_empty_dir() {
    // SD.reset() already called in setUp(); _mock_dir_entry_count == 0 →
    // SD.open() returns File(false) → countUnsyncedFiles() returns 0.
    TEST_ASSERT_EQUAL(0, countUnsyncedFiles());
}

// ── Tests: countSyncedFiles ───────────────────────────────────────────

void test_count_synced_files() {
    const char* names[] = {
        "2026-03-17.log",
        "2026-03-17.log.synced",
        "2026-03-18.log",
        "2026-03-18.metrics"
    };
    setupDir(names, 4);
    TEST_ASSERT_EQUAL(1, countSyncedFiles());
}

// ── Tests: getUnsyncedFiles ───────────────────────────────────────────

void test_get_unsynced_files_paths() {
    const char* names[] = {
        "2026-03-17.log",
        "2026-03-17.log.synced",
        "2026-03-18.log",
        "2026-03-18.metrics"
    };
    setupDir(names, 4);

    String paths[10];
    int count = getUnsyncedFiles(paths, 10);

    TEST_ASSERT_EQUAL(2, count);

    // Both log paths must be present; no .synced or .metrics entries.
    bool found17 = false, found18 = false;
    for (int i = 0; i < count; i++) {
        if (paths[i] == "/logs/2026-03-17.log") found17 = true;
        if (paths[i] == "/logs/2026-03-18.log") found18 = true;
        TEST_ASSERT_FALSE(paths[i].endsWith(".synced"));
        TEST_ASSERT_FALSE(paths[i].endsWith(".metrics"));
    }
    TEST_ASSERT_TRUE(found17);
    TEST_ASSERT_TRUE(found18);
}

// maxFiles cap: only the first N matching files are returned.
void test_get_unsynced_files_max_cap() {
    const char* names[] = {
        "file1.log", "file2.log", "file3.log", "file4.log", "file5.log"
    };
    setupDir(names, 5);

    String paths[10];
    int count = getUnsyncedFiles(paths, 3);

    TEST_ASSERT_EQUAL(3, count);
}

// ── Tests: markFileSynced ─────────────────────────────────────────────

void test_mark_file_synced_rename() {
    // SD.reset() already called; _mock_rename_called starts false.
    TEST_ASSERT_TRUE(markFileSynced("/logs/2026-03-18.log"));

    TEST_ASSERT_TRUE(_mock_rename_called);
    TEST_ASSERT_EQUAL_STRING("/logs/2026-03-18.log",        _mock_rename_src);
    TEST_ASSERT_EQUAL_STRING("/logs/2026-03-18.log.synced", _mock_rename_dst);
}

void test_mark_file_synced_fails_if_synced_target_exists() {
    _mock_exists_result = true;

    TEST_ASSERT_FALSE(markFileSynced("/logs/2026-03-18.log"));
    TEST_ASSERT_FALSE(_mock_rename_called);
}

// ── Tests: getUnsyncedMetricsFiles ───────────────────────────────────

void test_get_unsynced_metrics_files() {
    const char* names[] = {
        "2026-03-17.log",
        "2026-03-17.log.synced",
        "2026-03-18.metrics",
        "2026-03-17.metrics"
    };
    setupDir(names, 4);

    String paths[10];
    int count = getUnsyncedMetricsFiles(paths, 10);

    TEST_ASSERT_EQUAL(2, count);
    for (int i = 0; i < count; i++) {
        TEST_ASSERT_TRUE(paths[i].endsWith(".metrics"));
    }
}

// ── Tests: writeRecord ────────────────────────────────────────────────

// The CSV line must contain exactly 16 commas (17 fields).
void test_write_record_column_count() {
    GPSRecord gps = {};
    gps.year = 2026; gps.month = 3; gps.day = 18;
    gps.hour = 14;   gps.minute = 30; gps.second = 0; gps.centisecond = 0;
    gps.latitude = 51.5074; gps.longitude = -0.1278;
    gps.altitude_m = 10.0f; gps.speed_mph = 60.0f; gps.heading_deg = 90.0f;
    gps.satellites = 8; gps.hdop = 1.2f; gps.gps_valid = true;

    AccelSummary accel = {1.0f, 0.5f, 0.1f, 1.0f, 0.1f, 0.05f, 1.0f, true};

    writeRecord("/test.log", gps, accel);

    // 17 fields → 16 commas.
    TEST_ASSERT_EQUAL(16, countChar(File::captured(), ','));
}

// sdBusy must be false before writeRecord and cleared to false after.
void test_write_record_sdbusy_cleared() {
    TEST_ASSERT_FALSE(sdBusy);

    GPSRecord    gps   = {};
    AccelSummary accel = {};

    writeRecord("/test.log", gps, accel);

    TEST_ASSERT_FALSE(sdBusy);
}

void test_write_record_assigns_monotonic_timestamp_to_repeated_fix() {
    GPSRecord gps = {};
    gps.year = 2026; gps.month = 3; gps.day = 26;
    gps.hour = 14;   gps.minute = 5; gps.second = 27; gps.centisecond = 50;
    gps.latitude = 51.0; gps.longitude = -0.1;
    gps.satellites = 5; gps.hdop = 1.0f; gps.gps_valid = true;

    AccelSummary accel = {};

    writeRecord("/test.log", gps, accel);
    const char* first = File::captured();
    TEST_ASSERT_NOT_EQUAL(nullptr, strstr(first, "2026-03-26T14:05:27.500Z"));

    File::reset();
    writeRecord("/test.log", gps, accel);
    const char* second = File::captured();
    TEST_ASSERT_NOT_EQUAL(nullptr, strstr(second, "2026-03-26T14:05:27.600Z"));
}

// ── Tests: path formatting ────────────────────────────────────────────

void test_log_path_format() {
    TEST_ASSERT_EQUAL_STRING("/logs/2026-03-18.log", getLogPath(2026, 3, 18).c_str());
}

void test_log_path_zero_pads_month() {
    // Single-digit month and day must be zero-padded.
    TEST_ASSERT_EQUAL_STRING("/logs/2026-01-05.log", getLogPath(2026, 1, 5).c_str());
}

void test_metrics_path_format() {
    TEST_ASSERT_EQUAL_STRING("/logs/2026-03-18.metrics", getMetricsPath(2026, 3, 18).c_str());
}

void test_metrics_path_zero_pads() {
    TEST_ASSERT_EQUAL_STRING("/logs/2026-09-01.metrics", getMetricsPath(2026, 9, 1).c_str());
}

void test_log_path_year_boundary() {
    // Four-digit year, max month/day — confirms no truncation.
    TEST_ASSERT_EQUAL_STRING("/logs/2030-12-31.log", getLogPath(2030, 12, 31).c_str());
}

// ── Entry point ───────────────────────────────────────────────────────

int main(int /*argc*/, char** /*argv*/) {
    UNITY_BEGIN();
    RUN_TEST(test_count_unsynced_files);
    RUN_TEST(test_count_unsynced_files_empty_dir);
    RUN_TEST(test_count_synced_files);
    RUN_TEST(test_get_unsynced_files_paths);
    RUN_TEST(test_get_unsynced_files_max_cap);
    RUN_TEST(test_mark_file_synced_rename);
    RUN_TEST(test_mark_file_synced_fails_if_synced_target_exists);
    RUN_TEST(test_get_unsynced_metrics_files);
    RUN_TEST(test_write_record_column_count);
    RUN_TEST(test_write_record_sdbusy_cleared);
    RUN_TEST(test_write_record_assigns_monotonic_timestamp_to_repeated_fix);
    RUN_TEST(test_log_path_format);
    RUN_TEST(test_log_path_zero_pads_month);
    RUN_TEST(test_metrics_path_format);
    RUN_TEST(test_metrics_path_zero_pads);
    RUN_TEST(test_log_path_year_boundary);
    return UNITY_END();
}
