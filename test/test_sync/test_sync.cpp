// Native unit tests for the new manifest/session upload flow in sync.cpp.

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
static String _mock_metrics_files[8];
static int _mock_metrics_file_count = 0;

String getLogPath(int y, uint8_t m, uint8_t d, uint8_t h, uint32_t bootSessionId) {
    char buf[40];
    (void)bootSessionId;
    snprintf(buf, sizeof(buf), "%s/%04d-%02d-%02d-%02d%s", LOG_DIR, y, m, d, h, LOG_EXTENSION);
    return String(buf);
}
String getMetricsPath(int y, uint8_t m, uint8_t d) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%s/%04d-%02d-%02d%s", LOG_DIR, y, m, d, METRICS_EXTENSION);
    return String(buf);
}
bool initSD() { return true; }
bool isSDMounted() { return true; }
bool initLogsDir() { return true; }
float getSDFreeSpaceGB() { return 8.0f; }
int countUnsyncedFiles() { return _mock_unsynced_file_count; }
int countSyncedFiles() { return _mock_metrics_file_count; }
int getUnsyncedFilesPage(String *paths, int maxFiles, int skipFiles) {
    if (skipFiles >= _mock_unsynced_file_count) return 0;
    int available = _mock_unsynced_file_count - skipFiles;
    int count = (available < maxFiles) ? available : maxFiles;
    for (int i = 0; i < count; i++) paths[i] = _mock_unsynced_files[skipFiles + i];
    return count;
}
int getUnsyncedFiles(String *paths, int maxFiles) {
    return getUnsyncedFilesPage(paths, maxFiles, 0);
}
int getUnsyncedMetricsFilesPage(String *paths, int maxFiles, int skipFiles) {
    if (skipFiles >= _mock_metrics_file_count) return 0;
    int available = _mock_metrics_file_count - skipFiles;
    int count = (available < maxFiles) ? available : maxFiles;
    for (int i = 0; i < count; i++) paths[i] = _mock_metrics_files[skipFiles + i];
    return count;
}
int getUnsyncedMetricsFiles(String *paths, int maxFiles) {
    return getUnsyncedMetricsFilesPage(paths, maxFiles, 0);
}
bool writeRecord(const String&, const GPSRecord&, const AccelSummary&) { return true; }
bool initEncryption(const String&) { return true; }
bool openLogFile(const String&) { return true; }
void flushLogFile() {}
void closeLogFile() {}
int readAndDecryptRecord(File&, char*, size_t) { return -1; }

#include "sync.cpp"
#include <unity.h>

static void setUnsyncedFiles(std::initializer_list<const char*> paths) {
    _mock_unsynced_file_count = 0;
    for (const char* path : paths) {
        _mock_unsynced_files[_mock_unsynced_file_count++] = String(path);
    }
}

static void setMetricsFiles(std::initializer_list<const char*> paths) {
    _mock_metrics_file_count = 0;
    for (const char* path : paths) {
        _mock_metrics_files[_mock_metrics_file_count++] = String(path);
    }
}

static void writeMockFile(const char* path, const char* content) {
    File file = SD.open(path, FILE_WRITE);
    TEST_ASSERT_TRUE((bool)file);
    file.write(reinterpret_cast<const uint8_t*>(content), strlen(content));
    file.close();
}

void setUp() {
    SD.reset();
    _mock_millis_val = 0;
    _mock_unsynced_file_count = 0;
    _mock_metrics_file_count = 0;
    _mock_wifi_status = WL_CONNECTED;
    _mock_scan_result = 0;
    _mock_scan_ssid_count = 0;
    _mock_scan_running = false;
    _mock_wifi_began = false;
    _mock_wifi_ssid_arg = String();
    _mock_wifi_begin_calls = 0;
    _mock_wifi_status_on_begin = WL_CONNECTED;
    _mock_wifi_disconnect_calls = 0;
    _mock_http_last_body = String();
    _mock_http_last_url = String();
    _mock_http_header_name = String();
    _mock_http_header_value = String();
    _mock_http_response_body = String();
    _mock_http_code = 200;
    _mock_http_reset_queue();
    _mock_client_connect_ok = true;
    _mock_client_written = String();
    _mock_client_response = "HTTP/1.1 200 OK\r\n\r\n";
    _mock_client_host = String();
    _mock_client_port = 0;
    sdBusy = false;
}

void tearDown() {}

void test_sync_log_files_runs_session_put_commit_and_records_manifest() {
    const char* logPath = "/logs/2026-03-18-14.logenc";
    setUnsyncedFiles({logPath});
    writeMockFile(logPath, "encrypted-bytes");

    _mock_http_queue_response(200, "{\"session_id\":\"s1\",\"uploads\":[{\"path\":\"/logs/2026-03-18-14.logenc\",\"object_key\":\"raw/device/log1\",\"put_url\":\"https://uploads.example.com/raw/device/log1\"}]}");
    _mock_http_queue_response(200, "{\"committed\":1}");

    int synced = syncLogFiles("device-1", "AA11", nullptr);

    TEST_ASSERT_EQUAL(1, synced);
    TEST_ASSERT_TRUE(_mock_client_written.indexOf("PUT /raw/device/log1 HTTP/1.1") >= 0);
    TEST_ASSERT_TRUE(_mock_client_written.indexOf("encrypted-bytes") >= 0);

    File manifest = SD.open(UPLOAD_MANIFEST_PATH, FILE_READ);
    TEST_ASSERT_TRUE((bool)manifest);
    String content = manifest.readString();
    TEST_ASSERT_TRUE(content.indexOf("\"state\":\"committed\"") >= 0);
    TEST_ASSERT_TRUE(content.indexOf(logPath) >= 0);
}

void test_sync_log_files_marks_already_committed_when_session_returns_no_put() {
    const char* logPath = "/logs/2026-03-18-15.logenc";
    setUnsyncedFiles({logPath});
    writeMockFile(logPath, "ignored");

    _mock_http_queue_response(200, "{\"session_id\":\"s2\",\"uploads\":[{\"path\":\"/logs/2026-03-18-15.logenc\",\"object_key\":\"raw/device/log2\"}]}");

    int synced = syncLogFiles("device-1", "AA11", nullptr);

    TEST_ASSERT_EQUAL(1, synced);
    TEST_ASSERT_EQUAL_STRING("", _mock_client_written.c_str());

    File manifest = SD.open(UPLOAD_MANIFEST_PATH, FILE_READ);
    String content = manifest.readString();
    TEST_ASSERT_TRUE(content.indexOf("\"state\":\"committed\"") >= 0);
}

void test_sync_log_files_records_put_failure() {
    const char* logPath = "/logs/2026-03-18-16.logenc";
    setUnsyncedFiles({logPath});
    writeMockFile(logPath, "encrypted-bytes");

    _mock_http_queue_response(200, "{\"session_id\":\"s3\",\"uploads\":[{\"path\":\"/logs/2026-03-18-16.logenc\",\"object_key\":\"raw/device/log3\",\"put_url\":\"https://uploads.example.com/raw/device/log3\"}]}");
    _mock_client_response = "HTTP/1.1 500 FAIL\r\n\r\n";

    int synced = syncLogFiles("device-1", "AA11", nullptr);

    TEST_ASSERT_EQUAL(0, synced);

    File manifest = SD.open(UPLOAD_MANIFEST_PATH, FILE_READ);
    String content = manifest.readString();
    TEST_ASSERT_TRUE(content.indexOf("put_failed") >= 0);
}

void test_sync_metrics_files_uses_same_control_plane() {
    const char* metricsPath = "/logs/2026-03-18.metrics";
    setMetricsFiles({metricsPath});
    writeMockFile(metricsPath, "1,2,3");

    _mock_http_queue_response(200, "{\"session_id\":\"m1\",\"uploads\":[{\"path\":\"/logs/2026-03-18.metrics\",\"object_key\":\"raw/device/metrics1\",\"put_url\":\"https://uploads.example.com/raw/device/metrics1\"}]}");
    _mock_http_queue_response(200, "{\"committed\":1}");

    int synced = syncMetricsFiles("device-1", "AA11");

    TEST_ASSERT_EQUAL(1, synced);
    TEST_ASSERT_TRUE(_mock_client_written.indexOf("1,2,3") >= 0);
}

void test_connect_wifi_prefers_first_visible_configured_network() {
    WiFiCredential networks[2] = {
        { "HiddenHotspot", "secret1" },
        { "PhoneHotspot", "secret2" },
    };
    _mock_scan_result = 1;
    _mock_scan_ssid_count = 1;
    _mock_scan_ssids[0] = "PhoneHotspot";
    _mock_wifi_status = WL_CONNECTED;

    String connectedSSID;
    bool connected = connectWiFi(networks, 2, &connectedSSID);

    TEST_ASSERT_TRUE(connected);
    TEST_ASSERT_EQUAL(1, _mock_wifi_begin_calls);
    TEST_ASSERT_EQUAL_STRING("PhoneHotspot", _mock_wifi_ssid_arg.c_str());
    TEST_ASSERT_EQUAL_STRING("PhoneHotspot", connectedSSID.c_str());
}

void test_connect_wifi_skips_connection_attempt_when_no_stored_network_is_visible() {
    WiFiCredential networks[2] = {
        { "PhoneHotspot", "secret1" },
        { "HomeWifi", "secret2" },
    };
    _mock_scan_result = 1;
    _mock_scan_ssid_count = 1;
    _mock_scan_ssids[0] = "NeighbourWifi";
    _mock_wifi_status = WL_CONNECTED;

    bool connected = connectWiFi(networks, 2, nullptr);

    TEST_ASSERT_FALSE(connected);
    TEST_ASSERT_EQUAL(0, _mock_wifi_begin_calls);
}

void test_connect_wifi_falls_back_to_sequential_attempts_when_scan_fails() {
    WiFiCredential networks[2] = {
        { "PhoneHotspot", "secret1" },
        { "HomeWifi", "secret2" },
    };
    _mock_scan_result = WIFI_SCAN_FAILED;
    _mock_scan_ssid_count = 0;
    _mock_wifi_status = WL_CONNECTED;

    String connectedSSID;
    bool connected = connectWiFi(networks, 2, &connectedSSID);

    TEST_ASSERT_TRUE(connected);
    TEST_ASSERT_EQUAL(1, _mock_wifi_begin_calls);
    TEST_ASSERT_EQUAL_STRING("PhoneHotspot", _mock_wifi_ssid_arg.c_str());
    TEST_ASSERT_EQUAL_STRING("PhoneHotspot", connectedSSID.c_str());
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_sync_log_files_runs_session_put_commit_and_records_manifest);
    RUN_TEST(test_sync_log_files_marks_already_committed_when_session_returns_no_put);
    RUN_TEST(test_sync_log_files_records_put_failure);
    RUN_TEST(test_sync_metrics_files_uses_same_control_plane);
    RUN_TEST(test_connect_wifi_prefers_first_visible_configured_network);
    RUN_TEST(test_connect_wifi_skips_connection_attempt_when_no_stored_network_is_visible);
    RUN_TEST(test_connect_wifi_falls_back_to_sequential_attempts_when_scan_fails);
    return UNITY_END();
}
