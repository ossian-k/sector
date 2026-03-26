// Native unit tests for the background sync state machine in sync.cpp.
//
// Run with:  pio test -e native
//
// Strategy: include sync.cpp directly so the static state-machine variables
// share the same TU, then drive them by calling syncTick() repeatedly and
// asserting on the two public outputs — backgroundSyncActive and
// recordsSyncedToday — plus the mock side-effects (NVS writes, HTTP calls,
// WiFi operations).

// ── Stub globals (defined once, here, for the whole TU) ───────────────
#include <Arduino.h>
#include <SD.h>
#include <WiFi.h>

unsigned long _mock_millis_val = 0;
SDClass       SD;
WiFiClass     WiFi;

// ── Minimal storage stubs (sync.cpp only reads sdBusy from storage) ───
#include "config.h"
#include "gps.h"
#include "accel.h"
#include "storage.h"

volatile bool sdBusy = false;

// storage.h function stubs — sync.cpp does not call these directly, but
// they must exist if the linker sees references through included headers.
String  getLogPath(int y, uint8_t m, uint8_t d) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%s/%04d-%02d-%02d%s", LOG_DIR, y, m, d, LOG_EXTENSION);
    return String(buf);
}
String  getMetricsPath(int, uint8_t, uint8_t) { return String(); }
bool    initSD()                               { return true; }
bool    isSDMounted()                          { return true; }
bool    initLogsDir()                          { return true; }
float   getSDFreeSpaceGB()                     { return 8.0f; }
int     countUnsyncedFiles()                   { return 0; }
int     countSyncedFiles()                     { return 0; }
int     getUnsyncedFiles(String*, int)         { return 0; }
bool    markFileSynced(const String&)          { return true; }
int     getUnsyncedMetricsFiles(String*, int)  { return 0; }
bool    writeRecord(const String&, const GPSRecord&, const AccelSummary&) { return true; }
bool    initEncryption(const String&)                                    { return true; }
int     readAndDecryptRecord(File &file, char *outBuf, size_t outBufLen) {
    String line = file.readStringUntil('\n');
    if (line.length() == 0) return -1;
    size_t len = line.length();
    if (len >= outBufLen) len = outBufLen - 1;
    memcpy(outBuf, line.c_str(), len);
    outBuf[len] = '\0';
    return (int)len;
}

// ── Unit under test ───────────────────────────────────────────────────
#include "sync.cpp"

// ── Test framework ────────────────────────────────────────────────────
#include <unity.h>

// ── Helpers ───────────────────────────────────────────────────────────

// Helper: set up a single-network scan result matching the provisioned SSID.
static void mockScanFoundSSID(const char* ssid) {
    _mock_scan_result     = 1;
    _mock_scan_ssid_count = 1;
    _mock_scan_ssids[0]   = String(ssid);
}

// Helper: set the SD mock content to a C string of newline-separated records.
static void mockFileContent(const char* content) {
    _sd_mock_read_content = content;
    _sd_mock_content_len  = (int)strlen(content);
    _sd_mock_read_pos     = 0;
}

// Helper: tick until backgroundSyncActive goes true (max 700 ticks ≈ 70 s).
static void driveToScanning() {
    for (int i = 0; i < 700 && !backgroundSyncActive; i++) syncTick();
}

// ── Unity lifecycle ───────────────────────────────────────────────────

void setUp() {
    // Reset Arduino mock globals
    _mock_millis_val          = 0;

    // Reset WiFi mock
    _mock_wifi_status         = WL_DISCONNECTED;
    _mock_scan_result         = 0;
    _mock_scan_ssid_count     = 0;
    _mock_scan_running        = false;
    _mock_wifi_began          = false;
    _mock_wifi_ssid_arg       = String();
    _mock_wifi_disconnect_calls = 0;

    // Reset HTTPClient mock
    _mock_http_code           = 200;
    _mock_http_last_body      = String();
    _mock_http_last_url       = String();
    _mock_http_header_name    = String();
    _mock_http_header_value   = String();
    _mock_http_response_body  = String();

    // Reset Preferences mock
    _prefs_clear();

    // Reset SD read mock
    _sd_mock_read_content     = nullptr;
    _sd_mock_content_len      = 0;
    _sd_mock_read_pos         = 0;
    File::reset();  // clear write-capture buffer

    sdBusy = false;

    // Reset getLocalTime mock
    _mock_getLocalTime_result = false;
    _mock_local_time          = {};

    // Pre-populate NVS with a valid sync_date so initBackgroundSync()
    // accepts it without needing getLocalTime() to succeed.
    Preferences _p;
    _p.begin("x", false);
    _p.putString(NVS_KEY_SYNC_DATE,   "2026-03-18");
    _p.putUInt  (NVS_KEY_SYNC_OFFSET, 0);
    _p.end();

    // Initialise (or reset) the state machine for this test.
    initBackgroundSync("device1", "AA:BB:CC:DD:EE:FF", "TestSSID", "TestPass");
}

void tearDown() {}

// ── Tests ─────────────────────────────────────────────────────────────

// Countdown must expire before scanning starts.  599 ticks → still IDLE;
// the 600th takes the countdown to zero and sets backgroundSyncActive.
void test_idle_countdown_fires_after_60s() {
    TEST_ASSERT_FALSE(backgroundSyncActive);

    // 599 ticks: each subtracts LOOP_INTERVAL_MS (100) → 59 900 ms elapsed
    for (int i = 0; i < 599; i++) syncTick();
    TEST_ASSERT_FALSE(backgroundSyncActive);

    // 600th tick: countdown reaches 0 → transitions to SCANNING
    syncTick();
    TEST_ASSERT_TRUE(backgroundSyncActive);
}

// When the scan finds no networks the machine resets back to IDLE.
void test_scan_not_found_resets_idle() {
    _mock_scan_result = 0;   // no networks

    driveToScanning();       // now in SCANNING, stateEntryFlag = true
    syncTick();              // entry tick: starts async scan, returns
    syncTick();              // result tick: 0 networks → resetToIdle()

    TEST_ASSERT_FALSE(backgroundSyncActive);
}

// When the SSID is present the machine moves on to CONNECTING.
void test_scan_found_transitions_to_connecting() {
    mockScanFoundSSID("TestSSID");

    driveToScanning();
    syncTick();   // entry tick: starts scan
    syncTick();   // result tick: SSID found → CONNECTING

    // WiFi.begin() is called on the first CONNECTING tick (entry)
    syncTick();
    TEST_ASSERT_TRUE(_mock_wifi_began);
    TEST_ASSERT_TRUE(String("TestSSID") == _mock_wifi_ssid_arg);
    TEST_ASSERT_TRUE(backgroundSyncActive);
}

// If WiFi never becomes connected within the timeout the machine resets.
void test_connect_timeout_resets_idle() {
    mockScanFoundSSID("TestSSID");
    _mock_wifi_status = WL_DISCONNECTED;  // never connects

    driveToScanning();
    syncTick();  // scan entry
    syncTick();  // scan found → CONNECTING
    syncTick();  // CONNECTING entry: begin()

    // Drive ticks past the 12-second connection timeout.
    // Each tick is LOOP_INTERVAL_MS (100 ms); timeout = 12 000 ms → 120 ticks.
    // millis() is mocked by advancing _mock_millis_val each tick.
    for (int i = 0; i < 130; i++) {
        _mock_millis_val += LOOP_INTERVAL_MS;
        syncTick();
        if (!backgroundSyncActive) break;
    }

    TEST_ASSERT_FALSE(backgroundSyncActive);
}

// When sdBusy is true SYNC_READING_BATCH must return without touching SD,
// leaving the state machine still in READING_BATCH.
void test_sdbusy_defers_batch_read() {
    mockScanFoundSSID("TestSSID");
    _mock_wifi_status = WL_CONNECTED;
    mockFileContent("line1\nline2\n");

    driveToScanning();
    syncTick();  // scan entry
    syncTick();  // scan found
    syncTick();  // connect entry
    syncTick();  // WL_CONNECTED → READING_BATCH

    // Set busy before the READING_BATCH tick fires
    sdBusy = true;
    syncTick();  // should skip — still in READING_BATCH
    TEST_ASSERT_TRUE(backgroundSyncActive);  // not returned to IDLE

    // Clear busy — next tick should proceed
    sdBusy = false;
    syncTick();  // reads batch → UPLOADING
    TEST_ASSERT_TRUE(backgroundSyncActive);
}

// HTTP error must free the buffer and return the machine to IDLE.
void test_http_error_resets_idle() {
    mockScanFoundSSID("TestSSID");
    _mock_wifi_status = WL_CONNECTED;
    mockFileContent("rec1\nrec2\n");
    _mock_http_code = 500;  // server error

    driveToScanning();
    syncTick();  // scan entry
    syncTick();  // scan found
    syncTick();  // connect entry
    syncTick();  // connected → READING_BATCH
    syncTick();  // reads batch → UPLOADING
    syncTick();  // POST → bgHttpCode = 500 → CONFIRMING
    syncTick();  // 500 → disconnect, resetToIdle()

    TEST_ASSERT_FALSE(backgroundSyncActive);
    TEST_ASSERT_EQUAL(0, (int)recordsSyncedToday);
}

// Full happy-path pipeline: IDLE → SCANNING → CONNECTING → READING →
// UPLOADING → CONFIRMING → ADVANCING → READING (empty) → IDLE.
// Verifies recordsSyncedToday, NVS offset, and HTTP body content.
void test_full_pipeline_one_batch() {
    mockScanFoundSSID("TestSSID");
    _mock_wifi_status = WL_CONNECTED;

    // Three records.  Each line is "rA,rB,rC" (8 bytes) + '\n' = 9 bytes.
    // Total content = 27 bytes.
    const char* content = "rA,rB,rC\nrD,rE,rF\nrG,rH,rI\n";
    mockFileContent(content);

    driveToScanning();
    syncTick();  // SCANNING entry: start scan
    syncTick();  // SCANNING: found → CONNECTING
    syncTick();  // CONNECTING entry: begin()
    syncTick();  // CONNECTING: connected → READING_BATCH
    syncTick();  // READING_BATCH: reads 3 records → UPLOADING
    syncTick();  // UPLOADING: POST 200 → CONFIRMING
    syncTick();  // CONFIRMING: 200 → ADVANCING_OFFSET
    syncTick();  // ADVANCING_OFFSET: offset + byteCount → READING_BATCH

    // File is now exhausted → disconnect and reset to IDLE
    syncTick();  // READING_BATCH: 0 records → IDLE

    TEST_ASSERT_FALSE(backgroundSyncActive);
    TEST_ASSERT_EQUAL(3, (int)recordsSyncedToday);

    // Verify byte offset written to NVS equals the file length
    uint32_t expected_offset = (uint32_t)strlen(content);
    TEST_ASSERT_EQUAL_UINT32(expected_offset, _prefs_get_uint(NVS_KEY_SYNC_OFFSET));

    // Verify the body sent to the HTTP endpoint contains all three records
    TEST_ASSERT_TRUE(_mock_http_last_body.find("rA,rB,rC") != std::string::npos);
    TEST_ASSERT_TRUE(_mock_http_last_body.find("rD,rE,rF") != std::string::npos);
    TEST_ASSERT_TRUE(_mock_http_last_body.find("rG,rH,rI") != std::string::npos);
}

// A second batch is uploaded without disconnecting when the first batch
// fills the UPLOAD_BATCH_SIZE quota and more records remain.
void test_multi_batch_pipeline() {
    mockScanFoundSSID("TestSSID");
    _mock_wifi_status = WL_CONNECTED;

    // Build exactly BACKGROUND_SYNC_BATCH_SIZE + 1 lines so there are two
    // READING_BATCH iterations: one full batch then one overflow record.
    std::string content;
    for (int i = 0; i <= BACKGROUND_SYNC_BATCH_SIZE; i++) {
        content += "x\n";
    }
    mockFileContent(content.c_str());

    driveToScanning();
    syncTick();  // scan entry
    syncTick();  // scan found → CONNECTING
    syncTick();  // connect entry
    syncTick();  // connected → READING_BATCH

    // First batch: reads BACKGROUND_SYNC_BATCH_SIZE records
    syncTick();  // READING_BATCH → UPLOADING
    syncTick();  // UPLOADING → CONFIRMING
    syncTick();  // CONFIRMING 200 → ADVANCING_OFFSET
    syncTick();  // ADVANCING_OFFSET → READING_BATCH (second batch)

    // Second batch: reads 1 remaining record
    syncTick();  // READING_BATCH → UPLOADING
    syncTick();  // UPLOADING → CONFIRMING
    syncTick();  // CONFIRMING → ADVANCING_OFFSET
    syncTick();  // ADVANCING_OFFSET → READING_BATCH (now empty)

    // Empty read → disconnect and IDLE
    syncTick();

    TEST_ASSERT_FALSE(backgroundSyncActive);
    TEST_ASSERT_EQUAL(BACKGROUND_SYNC_BATCH_SIZE + 1, (int)recordsSyncedToday);
}

// After a day rollover the offset must be zeroed and the date updated.
void test_reset_sync_offset_clears_nvs() {
    // Pre-populate with stale state
    {
        Preferences _p;
        _p.begin("x", false);
        _p.putUInt  (NVS_KEY_SYNC_OFFSET, 99999);
        _p.putString(NVS_KEY_SYNC_DATE,   "2026-03-17");
        _p.end();
    }

    resetSyncOffset(2026, 3, 18);

    TEST_ASSERT_EQUAL_UINT32(0,          _prefs_get_uint(NVS_KEY_SYNC_OFFSET));
    TEST_ASSERT_TRUE(String("2026-03-18") == _prefs_get_str(NVS_KEY_SYNC_DATE));
    TEST_ASSERT_EQUAL(0, (int)recordsSyncedToday);
}

// If background sync was initialised against the wrong date before GPS/RTC
// settled, ensureSyncDate() must retarget it to the final log date.
void test_ensure_sync_date_retargets_background_sync_day() {
    {
        Preferences _p;
        _p.begin("x", false);
        _p.putString(NVS_KEY_SYNC_DATE,   "2026-03-17");
        _p.putUInt  (NVS_KEY_SYNC_OFFSET, 12345);
        _p.end();
    }

    initBackgroundSync("device1", "AA:BB:CC:DD:EE:FF", "TestSSID", "TestPass");
    ensureSyncDate(2026, 3, 18);

    TEST_ASSERT_EQUAL_UINT32(0, _prefs_get_uint(NVS_KEY_SYNC_OFFSET));
    TEST_ASSERT_TRUE(String("2026-03-18") == _prefs_get_str(NVS_KEY_SYNC_DATE));
}

// initBackgroundSync resets offset when stored date does not match today.
void test_init_resets_offset_on_date_mismatch() {
    // Override prefs to look like yesterday
    {
        Preferences _p;
        _p.begin("x", false);
        _p.putString(NVS_KEY_SYNC_DATE,   "2026-03-17");
        _p.putUInt  (NVS_KEY_SYNC_OFFSET, 12345);
        _p.end();
    }

    // Enable getLocalTime to return today's date
    _mock_getLocalTime_result       = true;
    _mock_local_time.tm_year        = 2026 - 1900;
    _mock_local_time.tm_mon         = 3 - 1;   // March
    _mock_local_time.tm_mday        = 18;

    initBackgroundSync("device1", "AA:BB:CC:DD:EE:FF", "TestSSID", "TestPass");

    TEST_ASSERT_EQUAL_UINT32(0,          _prefs_get_uint(NVS_KEY_SYNC_OFFSET));
    TEST_ASSERT_TRUE(String("2026-03-18") == _prefs_get_str(NVS_KEY_SYNC_DATE));
}

// backgroundSyncActive is false while in IDLE and true in any other state.
void test_background_sync_active_flag() {
    // Starts in IDLE
    TEST_ASSERT_FALSE(backgroundSyncActive);

    mockScanFoundSSID("TestSSID");
    _mock_wifi_status = WL_CONNECTED;

    driveToScanning();
    TEST_ASSERT_TRUE(backgroundSyncActive);  // SCANNING is active

    mockFileContent("line\n");
    // Drive ticks until the state machine returns to IDLE (max 20 ticks).
    for (int i = 0; i < 20; i++) {
        syncTick();
        if (!backgroundSyncActive) break;
    }

    TEST_ASSERT_FALSE(backgroundSyncActive);  // back in IDLE
}

// ── Entry point ───────────────────────────────────────────────────────

int main(int /*argc*/, char** /*argv*/) {
    UNITY_BEGIN();
    RUN_TEST(test_idle_countdown_fires_after_60s);
    RUN_TEST(test_scan_not_found_resets_idle);
    RUN_TEST(test_scan_found_transitions_to_connecting);
    RUN_TEST(test_connect_timeout_resets_idle);
    RUN_TEST(test_sdbusy_defers_batch_read);
    RUN_TEST(test_http_error_resets_idle);
    RUN_TEST(test_full_pipeline_one_batch);
    RUN_TEST(test_multi_batch_pipeline);
    RUN_TEST(test_reset_sync_offset_clears_nvs);
    RUN_TEST(test_ensure_sync_date_retargets_background_sync_day);
    RUN_TEST(test_init_resets_offset_on_date_mismatch);
    RUN_TEST(test_background_sync_active_flag);
    return UNITY_END();
}
