// Native unit tests for sync.cpp.

#include <Arduino.h>
#include <SD.h>
#include <WiFi.h>

unsigned long _mock_millis_val = 0;
SDClass SD;
WiFiClass WiFi;

#include "config.h"
#include "gps.h"
#include "accel.h"
#include "storage.h"

volatile bool sdBusy = false;

static String _mock_unsynced_files[8];
static int _mock_unsynced_file_count = 0;
static bool _mock_mark_synced_result = true;
static String _mock_mark_synced_path;

String getLogPath(int y, uint8_t m, uint8_t d) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%s/%04d-%02d-%02d%s", LOG_DIR, y, m, d, LOG_EXTENSION);
    return String(buf);
}
String getMetricsPath(int, uint8_t, uint8_t) { return String(); }
bool initSD() { return true; }
bool isSDMounted() { return true; }
bool initLogsDir() { return true; }
float getSDFreeSpaceGB() { return 8.0f; }
int countUnsyncedFiles() { return _mock_unsynced_file_count; }
int countSyncedFiles() { return 0; }
int getUnsyncedFiles(String *paths, int maxFiles) {
    int count = (_mock_unsynced_file_count < maxFiles) ? _mock_unsynced_file_count : maxFiles;
    for (int i = 0; i < count; i++) {
        paths[i] = _mock_unsynced_files[i];
    }
    return count;
}
bool markFileSynced(const String &path) {
    _mock_mark_synced_path = path;
    return _mock_mark_synced_result;
}
int getUnsyncedMetricsFiles(String*, int) { return 0; }
bool writeRecord(const String&, const GPSRecord&, const AccelSummary&) { return true; }
bool initEncryption(const String&) { return true; }
int readAndDecryptRecord(File &file, char *outBuf, size_t outBufLen) {
    String line = file.readStringUntil('\n');
    if (line.length() == 0) return -1;
    size_t len = line.length();
    if (len >= outBufLen) len = outBufLen - 1;
    memcpy(outBuf, line.c_str(), len);
    outBuf[len] = '\0';
    return (int)len;
}

#include "sync.cpp"
#include <unity.h>

static void mockScanFoundSSID(const char* ssid) {
    _mock_scan_result = 1;
    _mock_scan_ssid_count = 1;
    _mock_scan_ssids[0] = String(ssid);
}

static void mockFileContent(const char* content) {
    _sd_mock_read_content = content;
    _sd_mock_content_len = (int)strlen(content);
    _sd_mock_read_pos = 0;
}

static void setUnsyncedFiles(std::initializer_list<const char*> paths) {
    _mock_unsynced_file_count = 0;
    for (const char* path : paths) {
        _mock_unsynced_files[_mock_unsynced_file_count++] = String(path);
    }
}

static void driveToScanning() {
    for (int i = 0; i < 700 && !backgroundSyncActive; i++) {
        syncTick();
    }
}

void setUp() {
    _mock_millis_val = 0;

    _mock_wifi_status = WL_DISCONNECTED;
    _mock_scan_result = 0;
    _mock_scan_ssid_count = 0;
    _mock_scan_running = false;
    _mock_wifi_began = false;
    _mock_wifi_ssid_arg = String();
    _mock_wifi_disconnect_calls = 0;

    _mock_http_code = 200;
    _mock_http_last_body = String();
    _mock_http_last_url = String();
    _mock_http_header_name = String();
    _mock_http_header_value = String();
    _mock_http_response_body = String("{\"inserted\":1,\"skipped\":0}");

    _prefs_clear();
    SD.reset();
    File::reset();

    sdBusy = false;
    _mock_getLocalTime_result = false;
    _mock_local_time = {};

    _mock_unsynced_file_count = 0;
    _mock_mark_synced_result = true;
    _mock_mark_synced_path = String();

    Preferences p;
    p.begin("x", false);
    p.putString(NVS_KEY_SYNC_DATE, "2026-03-18");
    p.putUInt(NVS_KEY_SYNC_OFFSET, 0);
    p.end();

    initBackgroundSync("device1", "AA:BB:CC:DD:EE:FF", "TestSSID", "TestPass");
}

void tearDown() {}

void test_idle_countdown_fires_after_60s() {
    TEST_ASSERT_FALSE(backgroundSyncActive);
    for (int i = 0; i < 599; i++) syncTick();
    TEST_ASSERT_FALSE(backgroundSyncActive);
    syncTick();
    TEST_ASSERT_TRUE(backgroundSyncActive);
}

void test_scan_not_found_resets_idle() {
    driveToScanning();
    syncTick();
    syncTick();
    TEST_ASSERT_FALSE(backgroundSyncActive);
}

void test_scan_found_transitions_to_connecting() {
    mockScanFoundSSID("TestSSID");
    driveToScanning();
    syncTick();
    syncTick();
    syncTick();
    TEST_ASSERT_TRUE(_mock_wifi_began);
    TEST_ASSERT_TRUE(String("TestSSID") == _mock_wifi_ssid_arg);
}

void test_connect_timeout_resets_idle() {
    mockScanFoundSSID("TestSSID");
    _mock_wifi_status = WL_DISCONNECTED;

    driveToScanning();
    syncTick();
    syncTick();
    syncTick();

    for (int i = 0; i < 130; i++) {
        _mock_millis_val += LOOP_INTERVAL_MS;
        syncTick();
        if (!backgroundSyncActive) break;
    }

    TEST_ASSERT_FALSE(backgroundSyncActive);
}

void test_sdbusy_defers_upload_step() {
    mockScanFoundSSID("TestSSID");
    _mock_wifi_status = WL_CONNECTED;
    mockFileContent("line1\nline2\n");
    _mock_http_response_body = String("{\"inserted\":2,\"skipped\":0}");

    driveToScanning();
    syncTick();
    syncTick();
    syncTick();
    syncTick();

    sdBusy = true;
    syncTick();
    TEST_ASSERT_TRUE(backgroundSyncActive);
    TEST_ASSERT_EQUAL_STRING("", _mock_http_last_body.c_str());

    sdBusy = false;
    syncTick();
    TEST_ASSERT_NOT_EQUAL(0, _mock_http_last_body.length());
}

void test_http_error_resets_idle_without_advancing_offset() {
    mockScanFoundSSID("TestSSID");
    _mock_wifi_status = WL_CONNECTED;
    mockFileContent("rec1\nrec2\n");
    _mock_http_code = 500;

    driveToScanning();
    syncTick();
    syncTick();
    syncTick();
    syncTick();
    syncTick();
    syncTick();
    syncTick();
    syncTick();

    TEST_ASSERT_FALSE(backgroundSyncActive);
    TEST_ASSERT_EQUAL_UINT32(0, _prefs_get_uint(NVS_KEY_SYNC_OFFSET));
    TEST_ASSERT_EQUAL(0, (int)recordsSyncedToday);
}

void test_full_pipeline_one_batch() {
    mockScanFoundSSID("TestSSID");
    _mock_wifi_status = WL_CONNECTED;
    const char* content = "rA,rB,rC\nrD,rE,rF\nrG,rH,rI\n";
    mockFileContent(content);
    _mock_http_response_body = String("{\"inserted\":3,\"skipped\":0}");

    driveToScanning();
    syncTick();
    syncTick();
    syncTick();
    syncTick();
    syncTick();
    syncTick();
    syncTick();

    TEST_ASSERT_FALSE(backgroundSyncActive);
    TEST_ASSERT_EQUAL(3, (int)recordsSyncedToday);
    TEST_ASSERT_EQUAL_UINT32((uint32_t)strlen(content), _prefs_get_uint(NVS_KEY_SYNC_OFFSET));
    TEST_ASSERT_TRUE(_mock_http_last_body.find("rA,rB,rC") != std::string::npos);
    TEST_ASSERT_TRUE(_mock_http_last_body.find("rD,rE,rF") != std::string::npos);
    TEST_ASSERT_TRUE(_mock_http_last_body.find("rG,rH,rI") != std::string::npos);
}

void test_malformed_success_body_does_not_advance_offset() {
    mockScanFoundSSID("TestSSID");
    _mock_wifi_status = WL_CONNECTED;
    mockFileContent("rec1\nrec2\n");
    _mock_http_response_body = String("{\"ok\":true}");

    driveToScanning();
    syncTick();
    syncTick();
    syncTick();
    syncTick();
    syncTick();
    syncTick();

    TEST_ASSERT_FALSE(backgroundSyncActive);
    TEST_ASSERT_EQUAL_UINT32(0, _prefs_get_uint(NVS_KEY_SYNC_OFFSET));
    TEST_ASSERT_EQUAL(0, (int)recordsSyncedToday);
}

void test_mismatched_success_counts_do_not_advance_offset() {
    mockScanFoundSSID("TestSSID");
    _mock_wifi_status = WL_CONNECTED;
    mockFileContent("rec1\nrec2\n");
    _mock_http_response_body = String("{\"inserted\":1,\"skipped\":0}");

    driveToScanning();
    syncTick();
    syncTick();
    syncTick();
    syncTick();
    syncTick();
    syncTick();

    TEST_ASSERT_FALSE(backgroundSyncActive);
    TEST_ASSERT_EQUAL_UINT32(0, _prefs_get_uint(NVS_KEY_SYNC_OFFSET));
    TEST_ASSERT_EQUAL(0, (int)recordsSyncedToday);
}

void test_reset_sync_offset_clears_nvs() {
    Preferences p;
    p.begin("x", false);
    p.putUInt(NVS_KEY_SYNC_OFFSET, 99999);
    p.putString(NVS_KEY_SYNC_DATE, "2026-03-17");
    p.end();

    resetSyncOffset(2026, 3, 18);

    TEST_ASSERT_EQUAL_UINT32(0, _prefs_get_uint(NVS_KEY_SYNC_OFFSET));
    TEST_ASSERT_TRUE(String("2026-03-18") == _prefs_get_str(NVS_KEY_SYNC_DATE));
    TEST_ASSERT_EQUAL(0, (int)recordsSyncedToday);
}

void test_ensure_sync_date_retargets_background_sync_day() {
    Preferences p;
    p.begin("x", false);
    p.putString(NVS_KEY_SYNC_DATE, "2026-03-17");
    p.putUInt(NVS_KEY_SYNC_OFFSET, 12345);
    p.end();

    initBackgroundSync("device1", "AA:BB:CC:DD:EE:FF", "TestSSID", "TestPass");
    ensureSyncDate(2026, 3, 18);

    TEST_ASSERT_EQUAL_UINT32(0, _prefs_get_uint(NVS_KEY_SYNC_OFFSET));
    TEST_ASSERT_TRUE(String("2026-03-18") == _prefs_get_str(NVS_KEY_SYNC_DATE));
}

void test_init_resets_offset_on_date_mismatch() {
    Preferences p;
    p.begin("x", false);
    p.putString(NVS_KEY_SYNC_DATE, "2026-03-17");
    p.putUInt(NVS_KEY_SYNC_OFFSET, 12345);
    p.end();

    _mock_getLocalTime_result = true;
    _mock_local_time.tm_year = 2026 - 1900;
    _mock_local_time.tm_mon = 3 - 1;
    _mock_local_time.tm_mday = 18;

    initBackgroundSync("device1", "AA:BB:CC:DD:EE:FF", "TestSSID", "TestPass");

    TEST_ASSERT_EQUAL_UINT32(0, _prefs_get_uint(NVS_KEY_SYNC_OFFSET));
    TEST_ASSERT_TRUE(String("2026-03-18") == _prefs_get_str(NVS_KEY_SYNC_DATE));
}

void test_background_sync_active_flag() {
    TEST_ASSERT_FALSE(backgroundSyncActive);

    mockScanFoundSSID("TestSSID");
    _mock_wifi_status = WL_CONNECTED;
    mockFileContent("line\n");

    driveToScanning();
    TEST_ASSERT_TRUE(backgroundSyncActive);

    for (int i = 0; i < 10; i++) {
        syncTick();
        if (!backgroundSyncActive) break;
    }

    TEST_ASSERT_FALSE(backgroundSyncActive);
}

void test_boot_sync_current_day_resumes_from_stored_offset() {
    Preferences p;
    p.begin("x", false);
    p.putString(NVS_KEY_SYNC_DATE, "2026-03-18");
    p.putUInt(NVS_KEY_SYNC_OFFSET, 5);
    p.end();

    setUnsyncedFiles({"/logs/2026-03-18.log"});
    mockFileContent("abcdeNEW1\nNEW2\n");
    _mock_http_response_body = String("{\"inserted\":2,\"skipped\":0}");

    int synced = syncLogFiles("device1", "mac1", nullptr);

    TEST_ASSERT_EQUAL(1, synced);
    TEST_ASSERT_TRUE(_mock_http_last_body.find("NEW1") != std::string::npos);
    TEST_ASSERT_TRUE(_mock_http_last_body.find("NEW2") != std::string::npos);
    TEST_ASSERT_TRUE(_mock_http_last_body.find("abcde") == std::string::npos);
    TEST_ASSERT_EQUAL_UINT32((uint32_t)strlen("abcdeNEW1\nNEW2\n"), _prefs_get_uint(NVS_KEY_SYNC_OFFSET));
}

void test_boot_sync_empty_current_day_log_is_skipped() {
    setUnsyncedFiles({"/logs/2026-03-18.log"});
    mockFileContent("");
    _mock_http_last_body = "sentinel";

    int synced = syncLogFiles("device1", "mac1", nullptr);

    TEST_ASSERT_EQUAL(0, synced);
    TEST_ASSERT_EQUAL_STRING("sentinel", _mock_http_last_body.c_str());
}

void test_boot_sync_malformed_response_does_not_advance_offset() {
    Preferences p;
    p.begin("x", false);
    p.putString(NVS_KEY_SYNC_DATE, "2026-03-18");
    p.putUInt(NVS_KEY_SYNC_OFFSET, 5);
    p.end();

    setUnsyncedFiles({"/logs/2026-03-18.log"});
    mockFileContent("abcdeNEW1\n");
    _mock_http_response_body = String();

    int synced = syncLogFiles("device1", "mac1", nullptr);

    TEST_ASSERT_EQUAL(0, synced);
    TEST_ASSERT_EQUAL_UINT32(5, _prefs_get_uint(NVS_KEY_SYNC_OFFSET));
}

void test_boot_sync_old_file_rename_failure_surfaces_as_failure() {
    Preferences p;
    p.begin("x", false);
    p.putString(NVS_KEY_SYNC_DATE, "2026-03-18");
    p.putUInt(NVS_KEY_SYNC_OFFSET, 0);
    p.end();

    setUnsyncedFiles({"/logs/2026-03-17.log", "/logs/2026-03-18.log"});
    mockFileContent("old1\nold2\n");
    _mock_http_response_body = String("{\"inserted\":2,\"skipped\":0}");
    _mock_mark_synced_result = false;

    int synced = syncLogFiles("device1", "mac1", nullptr);

    TEST_ASSERT_EQUAL(1, synced);
    TEST_ASSERT_TRUE(String("/logs/2026-03-17.log") == _mock_mark_synced_path);
}

void test_boot_sync_without_sync_date_infers_newest_log_as_active() {
    _prefs_clear();
    setUnsyncedFiles({"/logs/2026-03-26.log", "/logs/2026-03-27.log"});
    mockFileContent("new1\nnew2\n");
    _mock_http_response_body = String("{\"inserted\":2,\"skipped\":0}");

    int synced = syncLogFiles("device1", "mac1", nullptr);

    TEST_ASSERT_EQUAL(2, synced);
    TEST_ASSERT_TRUE(String("2026-03-27") == _prefs_get_str(NVS_KEY_SYNC_DATE));
    TEST_ASSERT_EQUAL_UINT32((uint32_t)strlen("new1\nnew2\n"), _prefs_get_uint(NVS_KEY_SYNC_OFFSET));
    TEST_ASSERT_TRUE(String("/logs/2026-03-26.log") == _mock_mark_synced_path);
}

int main(int /*argc*/, char** /*argv*/) {
    UNITY_BEGIN();
    RUN_TEST(test_idle_countdown_fires_after_60s);
    RUN_TEST(test_scan_not_found_resets_idle);
    RUN_TEST(test_scan_found_transitions_to_connecting);
    RUN_TEST(test_connect_timeout_resets_idle);
    RUN_TEST(test_sdbusy_defers_upload_step);
    RUN_TEST(test_http_error_resets_idle_without_advancing_offset);
    RUN_TEST(test_full_pipeline_one_batch);
    RUN_TEST(test_malformed_success_body_does_not_advance_offset);
    RUN_TEST(test_mismatched_success_counts_do_not_advance_offset);
    RUN_TEST(test_reset_sync_offset_clears_nvs);
    RUN_TEST(test_ensure_sync_date_retargets_background_sync_day);
    RUN_TEST(test_init_resets_offset_on_date_mismatch);
    RUN_TEST(test_background_sync_active_flag);
    RUN_TEST(test_boot_sync_current_day_resumes_from_stored_offset);
    RUN_TEST(test_boot_sync_empty_current_day_log_is_skipped);
    RUN_TEST(test_boot_sync_malformed_response_does_not_advance_offset);
    RUN_TEST(test_boot_sync_old_file_rename_failure_surfaces_as_failure);
    RUN_TEST(test_boot_sync_without_sync_date_infers_newest_log_as_active);
    return UNITY_END();
}
