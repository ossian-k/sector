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
    closeLogFile();  // drop any slot-0 handle left open by the previous test before its mock file is wiped
    _mock_millis_val = 0;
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

static String _feLogPaths[8];
static uint32_t _feLogSizes[8];
static int _feLogCount = 0;

// -1 = never stop; otherwise stop once this many files have been collected.
static int _feStopAfter = -1;

static bool collectStoppingAfterN(const String &path, uint32_t sizeBytes, void *ctx) {
    (void)ctx;
    if (_feLogCount < 8) {
        _feLogPaths[_feLogCount] = path;
        _feLogSizes[_feLogCount] = sizeBytes;
        _feLogCount++;
    }
    return !(_feStopAfter >= 0 && _feLogCount >= _feStopAfter);
}

static bool collectForEachLogFile(const String &path, uint32_t sizeBytes, void *ctx) {
    (void)ctx;
    if (_feLogCount < 8) {
        _feLogPaths[_feLogCount] = path;
        _feLogSizes[_feLogCount] = sizeBytes;
        _feLogCount++;
    }
    return true;
}

void test_for_each_log_file_visits_every_logenc_file_once_with_real_size() {
    const char* names[] = {
        "2026-03-17-09.logenc",
        "2026-03-17.metrics",
        "2026-03-18-10.logenc"
    };
    setupDir(names, 3);  // resets SD — create backing file content after, not before

    File f1 = SD.open("/device-1/log/2026-03-17-09.logenc", FILE_WRITE);
    f1.write(reinterpret_cast<const uint8_t*>("12345"), 5);
    f1.close();
    File f2 = SD.open("/device-1/log/2026-03-18-10.logenc", FILE_WRITE);
    f2.write(reinterpret_cast<const uint8_t*>("1234567890"), 10);
    f2.close();

    _feLogCount = 0;
    int count = forEachLogFile(collectForEachLogFile, nullptr, nullptr);

    TEST_ASSERT_EQUAL(2, count);
    TEST_ASSERT_EQUAL(2, _feLogCount);
    TEST_ASSERT_EQUAL_STRING("/device-1/log/2026-03-17-09.logenc", _feLogPaths[0].c_str());
    TEST_ASSERT_EQUAL(5u, _feLogSizes[0]);
    TEST_ASSERT_EQUAL_STRING("/device-1/log/2026-03-18-10.logenc", _feLogPaths[1].c_str());
    TEST_ASSERT_EQUAL(10u, _feLogSizes[1]);
}

// Each visited file costs two FatFs name lookups, each a linear scan of a
// directory holding n entries, so continuing to walk after the visitor has
// nothing left to do is what turned the gateway's boot reconcile into a
// 247s-and-climbing stall (storage.h, LogFileVisitor). A visitor that returns
// false must actually stop the walk, not merely be ignored for the rest of it.
void test_for_each_log_file_stops_walking_when_the_visitor_says_stop() {
    const char* names[] = {
        "2026-03-17-09.logenc",
        "2026-03-18-10.logenc",
        "2026-03-19-11.logenc"
    };
    setupDir(names, 3);

    _feLogCount = 0;
    _feStopAfter = 1;
    int count = forEachLogFile(collectStoppingAfterN, nullptr, nullptr);
    _feStopAfter = -1;

    TEST_ASSERT_EQUAL(1, count);
    TEST_ASSERT_EQUAL(1, _feLogCount);
    TEST_ASSERT_EQUAL_STRING("/device-1/log/2026-03-17-09.logenc", _feLogPaths[0].c_str());
}

void test_for_each_log_file_empty_dir_visits_nothing() {
    const char* names[] = { "notes.txt" };
    setupDir(names, 1);

    _feLogCount = 0;
    int count = forEachLogFile(collectForEachLogFile, nullptr, nullptr);

    TEST_ASSERT_EQUAL(0, count);
    TEST_ASSERT_EQUAL(0, _feLogCount);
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
    accel.rms_vibration = 0.1f;
    accel.avg_x = 0.1f;
    accel.avg_y = 0.05f;
    accel.avg_z = 1.0f;
    accel.gyro_x = 0.2f;
    accel.gyro_y = -0.1f;
    accel.gyro_z = 0.3f;
    accel.peak_jerk_x = 2.5f;
    accel.peak_jerk_y = -1.0f;
    accel.peak_jerk_z = 0.5f;
    accel.accel_path = 0.25f;
    accel.valid = true;

    openLogFile("/test.logenc");
    writeRecord("/test.logenc", gps, accel);

    TEST_ASSERT_EQUAL(RECORD_BYTES, (size_t)File::capturedLen());

    const uint8_t* b = reinterpret_cast<const uint8_t*>(File::captured());

    // version byte
    TEST_ASSERT_EQUAL_HEX8(0x03, b[0]);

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

    // mount_status_bits and the corrected-G triple are gone in record v3 —
    // firmware no longer estimates a mount transform at all. The peak-jerk
    // scalar at 66/67 is replaced by a three-axis vector at 47..52.

    // peak_jerk vector: 2.5 / -1.0 / 0.5 G/s × 10
    int16_t pj_x = (int16_t)((uint16_t)b[47] | ((uint16_t)b[48] << 8));
    int16_t pj_y = (int16_t)((uint16_t)b[49] | ((uint16_t)b[50] << 8));
    int16_t pj_z = (int16_t)((uint16_t)b[51] | ((uint16_t)b[52] << 8));
    TEST_ASSERT_EQUAL(25,  pj_x);
    TEST_ASSERT_EQUAL(-10, pj_y);
    TEST_ASSERT_EQUAL(5,   pj_z);

    // accel_path: 0.25 × 1000 = 250
    uint16_t accel_path = (uint16_t)b[53] | ((uint16_t)b[54] << 8);
    TEST_ASSERT_EQUAL(250u, accel_path);

    // reserved byte, written as zero
    TEST_ASSERT_EQUAL_HEX8(0x00, b[55]);
}

void test_write_record_preserves_missing_hdop_sentinel() {
    GPSRecord gps = {};
    gps.year = 2026; gps.month = 3; gps.day = 18;
    gps.hour = 14; gps.minute = 30; gps.second = 0; gps.centisecond = 0;
    gps.latitude = 51.5074; gps.longitude = -0.1278;
    gps.altitude_m = 10.0f; gps.speed_mph = 60.0f; gps.heading_deg = 90.0f;
    gps.satellites = 8; gps.hdop = -1.0f; gps.gps_valid = false;

    AccelSummary accel = {};
    openLogFile("/test.logenc");
    writeRecord("/test.logenc", gps, accel);

    const uint8_t* b = reinterpret_cast<const uint8_t*>(File::captured());
    int16_t hdop = (int16_t)((uint16_t)b[28] | ((uint16_t)b[29] << 8));
    TEST_ASSERT_EQUAL(-10, hdop);
}

// readAndDecryptRecord() and its CSV decoder were deleted with record v3: the
// only caller was this test, and the decoder hardcoded the v2 field layout.
// Version rejection now lives in the Worker decoder, which has to handle three
// versions anyway and is covered by src/worker/test/records.test.js. The raw
// reader below is what production actually uses.

// ── Writer slots / tap / raw read (Phase C) ──────────────────────────────────

void test_open_log_slot_refuses_non_empty_file() {
    File seed = SD.open("/dirty.logenc", FILE_WRITE);
    uint8_t junk[4] = { 1, 2, 3, 4 };
    seed.write(junk, sizeof(junk));
    seed.close();

    TEST_ASSERT_FALSE(openLogSlot(0, "/dirty.logenc"));
    TEST_ASSERT_EQUAL_STRING("", getCurrentOpenLogPath().c_str());
}

void test_open_log_slot_rejects_out_of_range_slot() {
    TEST_ASSERT_FALSE(openLogSlot(-1, "/x.logenc"));
    TEST_ASSERT_FALSE(openLogSlot(LOG_WRITER_SLOTS, "/x.logenc"));
}

void test_write_raw_record_to_slot_requires_open_slot() {
    uint8_t rec[RECORD_BYTES] = {};
    TEST_ASSERT_FALSE(writeRawRecordToSlot(0, rec, RECORD_BYTES));
}

void test_write_raw_record_to_slot_rejects_wrong_length() {
    TEST_ASSERT_TRUE(openLogSlot(0, "/badlen.logenc"));
    uint8_t rec[RECORD_BYTES] = {};
    TEST_ASSERT_FALSE(writeRawRecordToSlot(0, rec, RECORD_BYTES - 1));
}

void test_write_raw_record_to_slot_rejects_out_of_range_slot() {
    uint8_t rec[RECORD_BYTES] = {};
    TEST_ASSERT_FALSE(writeRawRecordToSlot(-1, rec, RECORD_BYTES));
    TEST_ASSERT_FALSE(writeRawRecordToSlot(LOG_WRITER_SLOTS, rec, RECORD_BYTES));
}

void test_write_raw_record_to_slot_and_read_back() {
    TEST_ASSERT_TRUE(openLogSlot(0, "/raw.logenc"));

    uint8_t rec[RECORD_BYTES];
    for (size_t i = 0; i < RECORD_BYTES; i++) rec[i] = (uint8_t)(i + 1);

    TEST_ASSERT_TRUE(writeRawRecordToSlot(0, rec, RECORD_BYTES));
    flushLogSlot(0);
    closeLogSlot(0);
    TEST_ASSERT_EQUAL_STRING("", getCurrentOpenLogPath().c_str());

    File readFile = SD.open("/raw.logenc", FILE_READ);
    CtrReadStream ctr;
    uint8_t out[RECORD_BYTES] = {};
    TEST_ASSERT_EQUAL(RECORD_BYTES, readRawRecord(readFile, ctr, out, sizeof(out)));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(rec, out, RECORD_BYTES);
}

void test_read_raw_record_rejects_undersized_buffer() {
    TEST_ASSERT_TRUE(openLogSlot(0, "/raw2.logenc"));
    uint8_t rec[RECORD_BYTES] = {};
    writeRawRecordToSlot(0, rec, RECORD_BYTES);
    closeLogSlot(0);

    File readFile = SD.open("/raw2.logenc", FILE_READ);
    CtrReadStream ctr;
    uint8_t out[RECORD_BYTES - 1] = {};
    TEST_ASSERT_EQUAL(-1, readRawRecord(readFile, ctr, out, sizeof(out)));
}

// Builds a raw record buffer with only the fields getLogSlotSummary cares
// about set (seq at offset 1, epoch-ms at offset 5 — storage.cpp's own
// layout, mirrored by gateway_store.cpp's parseRecordSeq/parseRecordEpochMs).
static void buildSummaryProbeRecord(uint8_t *rec, uint32_t seq, int64_t epochMs) {
    memset(rec, 0, RECORD_BYTES);
    rec[0] = RECORD_VERSION;
    for (int i = 0; i < 4; i++) rec[1 + i] = (uint8_t)((seq >> (8 * i)) & 0xFF);
    for (int i = 0; i < 8; i++) rec[5 + i] = (uint8_t)(((uint64_t)epochMs >> (8 * i)) & 0xFF);
}

void test_get_log_slot_summary_accumulates_across_writes() {
    TEST_ASSERT_TRUE(openLogSlot(0, "/summary.logenc"));

    uint8_t rec[RECORD_BYTES];
    buildSummaryProbeRecord(rec, 101, 1700000000000LL);
    TEST_ASSERT_TRUE(writeRawRecordToSlot(0, rec, RECORD_BYTES));
    buildSummaryProbeRecord(rec, 102, 1700000000100LL);
    TEST_ASSERT_TRUE(writeRawRecordToSlot(0, rec, RECORD_BYTES));
    buildSummaryProbeRecord(rec, 103, 1700000000200LL);
    TEST_ASSERT_TRUE(writeRawRecordToSlot(0, rec, RECORD_BYTES));

    LogSlotSummary summary;
    getLogSlotSummary(0, summary);
    TEST_ASSERT_EQUAL(101, summary.firstSeq);
    TEST_ASSERT_EQUAL(103, summary.lastSeq);
    TEST_ASSERT_EQUAL(1700000000000LL, summary.firstTsMs);
    TEST_ASSERT_EQUAL(1700000000200LL, summary.lastTsMs);
    TEST_ASSERT_EQUAL(3, summary.recordCount);

    // Survives close — recordLogFileSummary (sync.cpp) reads it after the
    // file has already been closed.
    closeLogSlot(0);
    LogSlotSummary afterClose;
    getLogSlotSummary(0, afterClose);
    TEST_ASSERT_EQUAL(3, afterClose.recordCount);
}

void test_get_log_slot_summary_resets_on_new_file_open() {
    TEST_ASSERT_TRUE(openLogSlot(0, "/summary_a.logenc"));
    uint8_t rec[RECORD_BYTES];
    buildSummaryProbeRecord(rec, 5, 1000);
    writeRawRecordToSlot(0, rec, RECORD_BYTES);
    closeLogSlot(0);

    TEST_ASSERT_TRUE(openLogSlot(0, "/summary_b.logenc"));
    LogSlotSummary summary;
    getLogSlotSummary(0, summary);
    TEST_ASSERT_EQUAL(0, summary.recordCount);
}

// ── Gateway open-file budget (CLOSED_FILE_SYNC_PLAN.md) ─────────────────
// SD_MAX_OPEN_FILES (passed to SD.begin()'s max_files, see initSD()) must
// cover every LOG_WRITER_SLOTS writer plus the closed-file catalogue, its
// WAL, a CRC verification handle and an upload read handle — this pins that
// relationship so a future change to either constant can't silently
// under-budget the gateway build and start seeing open() failures under
// load, which is exactly what happened live on 2026-08-14 at a budget of 8.
void test_sd_max_open_files_covers_every_writer_slot_plus_margin() {
    TEST_ASSERT_GREATER_OR_EQUAL(LOG_WRITER_SLOTS + 3, SD_MAX_OPEN_FILES);
}

void test_sd_initialization_qualifies_a_writable_card_and_records_its_rung() {
    TEST_ASSERT_TRUE(initSD());
    const SdInitStatus &status = getSdInitStatus();
    TEST_ASSERT_TRUE(status.mounted());
    TEST_ASSERT_TRUE(status.writable());
    TEST_ASSERT_EQUAL_UINT32(SD_MAX_CLOCK_HZ, status.selectedClockHz);
    TEST_ASSERT_TRUE(probeSDWriteAccess());
}

void test_get_log_slot_summary_out_of_range_slot_returns_zeroed_struct() {
    LogSlotSummary summary;
    summary.recordCount = 99;  // sentinel — must be overwritten with a zeroed struct
    getLogSlotSummary(-1, summary);
    TEST_ASSERT_EQUAL(0, summary.recordCount);

    summary.recordCount = 99;
    getLogSlotSummary(LOG_WRITER_SLOTS, summary);
    TEST_ASSERT_EQUAL(0, summary.recordCount);
}

void test_checked_close_exposes_incremental_crc_without_a_readback_pass() {
    TEST_ASSERT_TRUE(openLogSlot(0, "/incremental-crc.logenc"));
    uint8_t record[RECORD_BYTES];
    buildSummaryProbeRecord(record, 77, 1700000000000LL);
    TEST_ASSERT_TRUE(writeRawRecordToSlot(0, record, sizeof(record)));
    TEST_ASSERT_TRUE(closeLogSlotSafely(0));

    uint32_t sizeBytes = 0, incrementalCrc = 0, readbackCrc = 0;
    TEST_ASSERT_TRUE(getSealedLogIntegrity(0, sizeBytes, incrementalCrc));
    TEST_ASSERT_EQUAL_UINT32(RECORD_BYTES, sizeBytes);
    TEST_ASSERT_TRUE(computeClosedFileCrc("/incremental-crc.logenc", readbackCrc));
    TEST_ASSERT_EQUAL_HEX32(readbackCrc, incrementalCrc);
}

void test_short_record_write_latches_fault_and_cannot_be_catalogued_as_sealed() {
    TEST_ASSERT_TRUE(openLogSlot(0, "/short-write.logenc"));
    uint8_t record[RECORD_BYTES];
    buildSummaryProbeRecord(record, 88, 1700000000100LL);
    _mock_write_fail_after = 0;
    TEST_ASSERT_FALSE(writeRawRecordToSlot(0, record, sizeof(record)));
    TEST_ASSERT_TRUE(logSlotWriteFaulted(0));
    LogSlotSummary summary;
    getLogSlotSummary(0, summary);
    TEST_ASSERT_EQUAL_UINT32(0, summary.recordCount);
    TEST_ASSERT_FALSE(closeLogSlotSafely(0));
    uint32_t sizeBytes = 0, crc = 0;
    TEST_ASSERT_FALSE(getSealedLogIntegrity(0, sizeBytes, crc));
}

void test_get_current_open_log_path_tracks_slot0() {
    TEST_ASSERT_EQUAL_STRING("", getCurrentOpenLogPath().c_str());
    openLogFile("/tracked.logenc");
    TEST_ASSERT_EQUAL_STRING("/tracked.logenc", getCurrentOpenLogPath().c_str());
    closeLogFile();
    TEST_ASSERT_EQUAL_STRING("", getCurrentOpenLogPath().c_str());
}

void test_boot_session_log_path_format() {
    TEST_ASSERT_EQUAL_STRING("/device-1/log/2026-03-18-14-b00000042-v3.logenc",
                             getLogPath(2026, 3, 18, 14, 42).c_str());
}

void test_v3_hourly_log_path_zero_pads_when_boot_id_omitted() {
    TEST_ASSERT_EQUAL_STRING("/device-1/log/2026-01-05-03-v3.logenc", getLogPath(2026, 1, 5, 3).c_str());
}

// ── On-demand rotation seam (wiki/ESP_NOW_Sync_Plan.md §8, Phase 2) ──────

void test_log_rotation_request_is_consumed_exactly_once() {
    TEST_ASSERT_FALSE(consumeLogRotationRequest());

    requestLogRotation();
    requestLogRotation();  // idempotent while pending
    TEST_ASSERT_TRUE(consumeLogRotationRequest());
    TEST_ASSERT_FALSE(consumeLogRotationRequest());
}

// An early rotation lands within the same hour, so it takes a -cNNN sibling
// of the current name. That name must still carry the -b<bootId> token, or
// espnow_sync's isThisBootFile/extractBootIdFromPath would stop matching the
// very file the rotation was requested to expose.
void test_requested_rotation_yields_a_same_hour_collision_path_still_matching_the_boot_token() {
    const String primary = getLogPath(2026, 3, 18, 14, 42);
    File seed = SD.open(primary, FILE_WRITE);
    seed.close();

    const String rotated = getAvailableLogPath(2026, 3, 18, 14, 42);
    TEST_ASSERT_EQUAL_STRING("/device-1/log/2026-03-18-14-b00000042-v3-c001.logenc", rotated.c_str());
    TEST_ASSERT_TRUE(rotated.indexOf("-b00000042") >= 0);
}

void test_active_log_rotation_uses_payload_not_file_geometry() {
    TEST_ASSERT_TRUE(openLogSlot(0, "/payload-v3.logenc"));
    uint8_t record[RECORD_BYTES] = {};
    for (uint32_t i = 0; i < CLOSED_FILE_ROTATE_PAYLOAD_BYTES / RECORD_BYTES; ++i) {
        TEST_ASSERT_TRUE(writeRawRecordToSlot(0, record, sizeof(record)));
    }
    TEST_ASSERT_EQUAL_UINT32((CLOSED_FILE_ROTATE_PAYLOAD_BYTES / RECORD_BYTES) * RECORD_BYTES,
                             getOpenLogPayloadBytes());
    TEST_ASSERT_FALSE(activeLogNeedsRotation(millis()));
    while (getOpenLogPayloadBytes() < CLOSED_FILE_ROTATE_PAYLOAD_BYTES) {
        TEST_ASSERT_TRUE(writeRawRecordToSlot(0, record, sizeof(record)));
    }
    TEST_ASSERT_TRUE(activeLogNeedsRotation(millis()));
}

// ── Gateway relay storage (Phase E) ──────────────────────────────────────

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_count_unsynced_files_only_counts_logenc);
    RUN_TEST(test_get_unsynced_files_returns_full_paths);
    RUN_TEST(test_get_unsynced_files_page_skips_prior_matches);
    RUN_TEST(test_for_each_log_file_visits_every_logenc_file_once_with_real_size);
    RUN_TEST(test_for_each_log_file_stops_walking_when_the_visitor_says_stop);
    RUN_TEST(test_for_each_log_file_empty_dir_visits_nothing);
    RUN_TEST(test_write_record_binary_format);
    RUN_TEST(test_write_record_preserves_missing_hdop_sentinel);
    RUN_TEST(test_open_log_slot_refuses_non_empty_file);
    RUN_TEST(test_open_log_slot_rejects_out_of_range_slot);
    RUN_TEST(test_write_raw_record_to_slot_requires_open_slot);
    RUN_TEST(test_write_raw_record_to_slot_rejects_wrong_length);
    RUN_TEST(test_write_raw_record_to_slot_rejects_out_of_range_slot);
    RUN_TEST(test_write_raw_record_to_slot_and_read_back);
    RUN_TEST(test_read_raw_record_rejects_undersized_buffer);
    RUN_TEST(test_sd_max_open_files_covers_every_writer_slot_plus_margin);
    RUN_TEST(test_sd_initialization_qualifies_a_writable_card_and_records_its_rung);
    RUN_TEST(test_get_log_slot_summary_accumulates_across_writes);
    RUN_TEST(test_get_log_slot_summary_resets_on_new_file_open);
    RUN_TEST(test_get_log_slot_summary_out_of_range_slot_returns_zeroed_struct);
    RUN_TEST(test_checked_close_exposes_incremental_crc_without_a_readback_pass);
    RUN_TEST(test_short_record_write_latches_fault_and_cannot_be_catalogued_as_sealed);
    RUN_TEST(test_get_current_open_log_path_tracks_slot0);
    RUN_TEST(test_boot_session_log_path_format);
    RUN_TEST(test_v3_hourly_log_path_zero_pads_when_boot_id_omitted);
    RUN_TEST(test_log_rotation_request_is_consumed_exactly_once);
    RUN_TEST(test_requested_rotation_yields_a_same_hour_collision_path_still_matching_the_boot_token);
    RUN_TEST(test_active_log_rotation_uses_payload_not_file_geometry);
    return UNITY_END();
}
