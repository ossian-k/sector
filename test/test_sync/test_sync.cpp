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
static String _mock_current_open_log_path;

String getLogPath(int y, uint8_t m, uint8_t d, uint8_t h, uint32_t bootSessionId) {
    char buf[64];
    (void)bootSessionId;
    snprintf(buf, sizeof(buf), "/device-1/log/%04d-%02d-%02d-%02d%s", y, m, d, h, LOG_EXTENSION);
    return String(buf);
}
String getMetricsPath(int y, uint8_t m, uint8_t d) {
    char buf[64];
    snprintf(buf, sizeof(buf), "/device-1/metrics/%04d-%02d-%02d%s", y, m, d, METRICS_EXTENSION);
    return String(buf);
}
String getUploadManifestPath() { return "/device-1/upload_manifest.jsonl"; }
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
bool getNextUnsyncedClosedLogFile(String *pathOut, const String &activeLogPath) {
    if (pathOut == nullptr) return false;
    *pathOut = "";
    for (int i = 0; i < _mock_unsynced_file_count; i++) {
        if (_mock_unsynced_files[i] == activeLogPath) continue;
        *pathOut = _mock_unsynced_files[i];
        return true;
    }
    return false;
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
String getCurrentOpenLogPath() { return _mock_current_open_log_path; }
int readAndDecryptRecord(File&, char*, size_t) { return -1; }
void serviceStatusLed() {}
void setStatusLedSyncMode() {}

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

static int findRequestIndex(const char* url, int occurrence = 0) {
    int seen = 0;
    for (int i = 0; i < _mock_http_request_count; i++) {
        if (_mock_http_request_urls[i] == url) {
            if (seen == occurrence) return i;
            seen++;
        }
    }
    return -1;
}

void setUp() {
    SD.reset();
    _mock_millis_val = 0;
    _mock_unsynced_file_count = 0;
    _mock_metrics_file_count = 0;
    _mock_current_open_log_path = String();
    _mock_wifi_status = WL_CONNECTED;
    _mock_scan_result = 0;
    _mock_scan_ssid_count = 0;
    _mock_scan_running = false;
    _mock_wifi_began = false;
    _mock_wifi_ssid_arg = String();
    _mock_wifi_begin_calls = 0;
    _mock_wifi_status_on_begin = WL_CONNECTED;
    _mock_wifi_status_on_begin_seq_count = 0;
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
    _mock_client_set_insecure_called = false;
    _mock_client_set_ca_cert_called = false;
    _mock_client_ca_cert_ptr = nullptr;
    _prefs_clear();
    Preferences prefs;
    prefs.begin(NVS_NAMESPACE, false);
    prefs.putString(NVS_KEY_AES_KEY, "00112233445566778899aabbccddeeff");
    prefs.end();
    gAuthKeyLoaded = false;
    gAuthKeyValid = false;
    srand(1234);
    sdBusy = false;
}

void tearDown() {}

void test_sync_log_files_runs_session_put_commit_and_records_manifest() {
    const char* logPath = "/device-1/log/2026-03-18-14.logenc";
    setUnsyncedFiles({logPath});
    writeMockFile(logPath, "encrypted-bytes");

    _mock_http_queue_response(200, "{\"challenge\":\"c1\"}");
    _mock_http_queue_response(200, "{\"session_id\":\"s1\",\"uploads\":[{\"path\":\"/device-1/log/2026-03-18-14.logenc\",\"object_key\":\"device-1/log/2026-03-18-14.logenc\",\"put_url\":\"https://uploads.example.com/device-1/log/2026-03-18-14.logenc\"}]}");
    _mock_http_queue_response(200, "{\"challenge\":\"c2\"}");
    _mock_http_queue_response(200, "{\"committed\":1}");

    int synced = syncLogFiles("device-1", "AA11", nullptr);

    const int sessionRequestIndex = findRequestIndex(SYNC_SESSION_ENDPOINT);
    const int commitRequestIndex = findRequestIndex(SYNC_COMMIT_ENDPOINT);

    TEST_ASSERT_EQUAL(1, synced);
    TEST_ASSERT_EQUAL(4, _mock_http_request_count);
    TEST_ASSERT_TRUE(_mock_client_written.indexOf("PUT /device-1/log/2026-03-18-14.logenc HTTP/1.1") >= 0);
    TEST_ASSERT_TRUE(_mock_client_written.indexOf("encrypted-bytes") >= 0);
    TEST_ASSERT_TRUE(sessionRequestIndex >= 0);
    TEST_ASSERT_TRUE(commitRequestIndex >= 0);
    TEST_ASSERT_EQUAL_STRING("device-1", _mock_http_get_request_header(sessionRequestIndex, "X-Device-Id").c_str());
    TEST_ASSERT_EQUAL_STRING(SYNC_AUTH_VERSION, _mock_http_get_request_header(sessionRequestIndex, "X-Auth-Version").c_str());
    TEST_ASSERT_EQUAL_STRING("c1", _mock_http_get_request_header(sessionRequestIndex, "X-Challenge").c_str());
    TEST_ASSERT_TRUE(_mock_http_get_request_header(sessionRequestIndex, "X-Body-SHA256").length() > 0);
    TEST_ASSERT_TRUE(_mock_http_get_request_header(sessionRequestIndex, "X-Signature").length() > 0);
    TEST_ASSERT_EQUAL_STRING("c2", _mock_http_get_request_header(commitRequestIndex, "X-Challenge").c_str());
    TEST_ASSERT_NOT_EQUAL(_mock_http_get_request_header(sessionRequestIndex, "X-Signature"),
                          _mock_http_get_request_header(commitRequestIndex, "X-Signature"));
    TEST_ASSERT_TRUE(_mock_client_set_ca_cert_called);
    TEST_ASSERT_FALSE(_mock_client_set_insecure_called);

    File manifest = SD.open(getUploadManifestPath(), FILE_READ);
    TEST_ASSERT_TRUE((bool)manifest);
    String content = manifest.readString();
    TEST_ASSERT_TRUE(content.indexOf("\"state\":\"committed\"") >= 0);
    TEST_ASSERT_TRUE(content.indexOf(logPath) >= 0);
}

void test_sync_log_files_marks_already_committed_when_session_returns_no_put() {
    const char* logPath = "/device-1/log/2026-03-18-15.logenc";
    setUnsyncedFiles({logPath});
    writeMockFile(logPath, "ignored");

    _mock_http_queue_response(200, "{\"challenge\":\"c3\"}");
    _mock_http_queue_response(200, "{\"session_id\":\"s2\",\"uploads\":[{\"path\":\"/device-1/log/2026-03-18-15.logenc\",\"object_key\":\"device-1/log/2026-03-18-15.logenc\"}]}");

    int synced = syncLogFiles("device-1", "AA11", nullptr);

    TEST_ASSERT_EQUAL(1, synced);
    TEST_ASSERT_EQUAL(2, _mock_http_request_count);
    TEST_ASSERT_EQUAL_STRING("", _mock_client_written.c_str());

    File manifest = SD.open(getUploadManifestPath(), FILE_READ);
    String content = manifest.readString();
    TEST_ASSERT_TRUE(content.indexOf("\"state\":\"committed\"") >= 0);
}

void test_sync_log_files_records_put_failure() {
    const char* logPath = "/device-1/log/2026-03-18-16.logenc";
    setUnsyncedFiles({logPath});
    writeMockFile(logPath, "encrypted-bytes");

    _mock_http_queue_response(200, "{\"challenge\":\"c4\"}");
    _mock_http_queue_response(200, "{\"session_id\":\"s3\",\"uploads\":[{\"path\":\"/device-1/log/2026-03-18-16.logenc\",\"object_key\":\"device-1/log/2026-03-18-16.logenc\",\"put_url\":\"https://uploads.example.com/device-1/log/2026-03-18-16.logenc\"}]}");
    _mock_client_response = "HTTP/1.1 500 FAIL\r\n\r\n";

    int synced = syncLogFiles("device-1", "AA11", nullptr);

    TEST_ASSERT_EQUAL(0, synced);

    File manifest = SD.open(getUploadManifestPath(), FILE_READ);
    String content = manifest.readString();
    TEST_ASSERT_TRUE(content.indexOf("put_failed") >= 0);
}

void test_sync_metrics_files_uses_same_control_plane() {
    const char* metricsPath = "/device-1/metrics/2026-03-18.metrics";
    setMetricsFiles({metricsPath});
    writeMockFile(metricsPath, "1,2,3");

    _mock_http_queue_response(200, "{\"challenge\":\"m0\"}");
    _mock_http_queue_response(200, "{\"session_id\":\"m1\",\"uploads\":[{\"path\":\"/device-1/metrics/2026-03-18.metrics\",\"object_key\":\"device-1/metrics/2026-03-18.metrics\",\"put_url\":\"https://uploads.example.com/device-1/metrics/2026-03-18.metrics\"}]}");
    _mock_http_queue_response(200, "{\"challenge\":\"m2\"}");
    _mock_http_queue_response(200, "{\"committed\":1}");

    int synced = syncMetricsFiles("device-1", "AA11");

    TEST_ASSERT_EQUAL(1, synced);
    TEST_ASSERT_TRUE(_mock_client_written.indexOf("1,2,3") >= 0);
}

void test_sync_fails_when_aes_key_missing() {
    const char* logPath = "/device-1/log/2026-03-18-17.logenc";
    setUnsyncedFiles({logPath});
    writeMockFile(logPath, "encrypted-bytes");

    Preferences prefs;
    prefs.begin(NVS_NAMESPACE, false);
    prefs.remove(NVS_KEY_AES_KEY);
    prefs.end();

    int synced = syncLogFiles("device-1", "AA11", nullptr);

    TEST_ASSERT_EQUAL(0, synced);
    TEST_ASSERT_EQUAL(0, _mock_http_request_count);
}

void test_connect_wifi_prefers_first_configured_network() {
    WiFiCredential networks[2] = {
        { "HiddenHotspot", "secret1" },
        { "PhoneHotspot", "secret2" },
    };
    _mock_wifi_status = WL_CONNECTED;

    String connectedSSID;
    bool connected = connectWiFi(networks, 2, &connectedSSID);

    TEST_ASSERT_TRUE(connected);
    TEST_ASSERT_EQUAL(1, _mock_wifi_begin_calls);
    TEST_ASSERT_EQUAL_STRING("HiddenHotspot", _mock_wifi_ssid_arg.c_str());
    TEST_ASSERT_EQUAL_STRING("HiddenHotspot", connectedSSID.c_str());
}

void test_connect_wifi_returns_false_when_all_attempts_fail() {
    WiFiCredential networks[2] = {
        { "PhoneHotspot", "secret1" },
        { "HomeWifi", "secret2" },
    };
    _mock_wifi_status = WL_DISCONNECTED;
    _mock_wifi_status_on_begin = WL_DISCONNECTED;

    bool connected = connectWiFi(networks, 2, nullptr);

    TEST_ASSERT_FALSE(connected);
    TEST_ASSERT_EQUAL(2, _mock_wifi_begin_calls);
}

void test_connect_wifi_tries_next_network_when_first_fails() {
    WiFiCredential networks[2] = {
        { "PhoneHotspot", "secret1" },
        { "HomeWifi", "secret2" },
    };
    _mock_wifi_status = WL_DISCONNECTED;
    _mock_wifi_status_on_begin_seq[0] = WL_DISCONNECTED;
    _mock_wifi_status_on_begin_seq[1] = WL_CONNECTED;
    _mock_wifi_status_on_begin_seq_count = 2;

    String connectedSSID;
    bool connected = connectWiFi(networks, 2, &connectedSSID);

    TEST_ASSERT_TRUE(connected);
    TEST_ASSERT_EQUAL(2, _mock_wifi_begin_calls);
    TEST_ASSERT_EQUAL_STRING("HomeWifi", _mock_wifi_ssid_arg.c_str());
    TEST_ASSERT_EQUAL_STRING("HomeWifi", connectedSSID.c_str());
}

void test_background_sync_excludes_active_log_and_commits_closed_file() {
    const char* activeLogPath = "/device-1/log/2026-03-18-16.logenc";
    const char* closedLogPath = "/device-1/log/2026-03-18-15.logenc";
    _mock_current_open_log_path = activeLogPath;
    setUnsyncedFiles({activeLogPath, closedLogPath});
    writeMockFile(closedLogPath, "closed-encrypted-bytes");

    WiFiCredential networks[1] = { { "PhoneHotspot", "secret1" } };
    initBackgroundSync("device-1", "AA11", networks, 1);

    _mock_http_queue_response(200, "{\"challenge\":\"bgc1\"}");
    _mock_http_queue_response(200, "{\"session_id\":\"bg1\",\"uploads\":[{\"path\":\"/device-1/log/2026-03-18-15.logenc\",\"object_key\":\"device-1/log/2026-03-18-15.logenc\",\"put_url\":\"https://uploads.example.com/device-1/log/2026-03-18-15.logenc\"}]}");
    _mock_http_queue_response(200, "{\"challenge\":\"bgc2\"}");
    _mock_http_queue_response(200, "{\"committed\":1}");

    _mock_millis_val = 1;
    updateBackgroundSyncInputs(0.0f, true, activeLogPath, 5);
    syncTick(); // establish stationary start
    _mock_millis_val = (STATIONARY_ENTER_SECONDS * 1000UL) + 2;
    updateBackgroundSyncInputs(0.0f, true, activeLogPath, 5);
    syncTick(); // wait -> wifi_connect
    syncTick(); // start wifi
    syncTick(); // wifi connected -> session
    syncTick(); // session
    syncTick(); // file open
    syncTick(); // put connect
    syncTick(); // put headers
    syncTick(); // put body
    syncTick(); // put response
    syncTick(); // commit
    syncTick(); // cleanup

    TEST_ASSERT_TRUE(_mock_client_written.indexOf("PUT /device-1/log/2026-03-18-15.logenc HTTP/1.1") >= 0);
    TEST_ASSERT_TRUE(_mock_client_written.indexOf("closed-encrypted-bytes") >= 0);
    TEST_ASSERT_TRUE(_mock_client_written.indexOf("2026-03-18-16.logenc") < 0);
    TEST_ASSERT_EQUAL(1, recordsSyncedToday);

    File manifest = SD.open(getUploadManifestPath(), FILE_READ);
    String content = manifest.readString();
    TEST_ASSERT_TRUE(content.indexOf("\"state\":\"committed\"") >= 0);
    TEST_ASSERT_TRUE(content.indexOf(closedLogPath) >= 0);
}

void test_background_sync_aborts_when_motion_resumes() {
    const char* closedLogPath = "/device-1/log/2026-03-18-15.logenc";
    setUnsyncedFiles({closedLogPath});
    writeMockFile(closedLogPath, "closed-encrypted-bytes");

    WiFiCredential networks[1] = { { "PhoneHotspot", "secret1" } };
    initBackgroundSync("device-1", "AA11", networks, 1);

    _mock_http_queue_response(200, "{\"challenge\":\"bgc3\"}");
    _mock_http_queue_response(200, "{\"session_id\":\"bg2\",\"uploads\":[{\"path\":\"/device-1/log/2026-03-18-15.logenc\",\"object_key\":\"device-1/log/2026-03-18-15.logenc\",\"put_url\":\"https://uploads.example.com/device-1/log/2026-03-18-15.logenc\"}]}");

    _mock_millis_val = 1;
    updateBackgroundSyncInputs(0.0f, true, "", 5);
    syncTick(); // establish stationary start
    _mock_millis_val = (STATIONARY_ENTER_SECONDS * 1000UL) + 2;
    updateBackgroundSyncInputs(0.0f, true, "", 5);
    syncTick(); // wait -> wifi_connect
    syncTick(); // start wifi
    syncTick(); // wifi connected -> session
    syncTick(); // session
    syncTick(); // file open
    syncTick(); // put connect

    updateBackgroundSyncInputs(10.0f, true, "", 5);
    syncTick();
    _mock_millis_val += (STATIONARY_EXIT_SECONDS * 1000UL) + 1;
    updateBackgroundSyncInputs(10.0f, true, "", 5);
    syncTick();

    TEST_ASSERT_EQUAL(0, recordsSyncedToday);
    TEST_ASSERT_TRUE(_mock_client_written.indexOf("closed-encrypted-bytes") < 0);

    File manifest = SD.open(getUploadManifestPath(), FILE_READ);
    String content = manifest.readString();
    TEST_ASSERT_TRUE(content.indexOf("aborted_motion") >= 0);
    TEST_ASSERT_TRUE(content.indexOf("\"state\":\"committed\"") < 0);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_sync_log_files_runs_session_put_commit_and_records_manifest);
    RUN_TEST(test_sync_log_files_marks_already_committed_when_session_returns_no_put);
    RUN_TEST(test_sync_log_files_records_put_failure);
    RUN_TEST(test_sync_metrics_files_uses_same_control_plane);
    RUN_TEST(test_sync_fails_when_aes_key_missing);
    RUN_TEST(test_connect_wifi_prefers_first_configured_network);
    RUN_TEST(test_connect_wifi_returns_false_when_all_attempts_fail);
    RUN_TEST(test_connect_wifi_tries_next_network_when_first_fails);
    RUN_TEST(test_background_sync_excludes_active_log_and_commits_closed_file);
    RUN_TEST(test_background_sync_aborts_when_motion_resumes);
    return UNITY_END();
}
