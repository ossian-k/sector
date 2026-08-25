// Gateway relay session coverage, focused on the duplicate-FILE_BEGIN
// handling found during the 2026-08-14 bench.
//
// A stray FILE_BEGIN used to be absorbed by begin()'s unconditional
// deactivate(), which clears verifyState. Everything downstream still reached
// the right result, so it was logged as "wasteful but safe" — the cost was a
// second full-file CRC pass. These tests pin that the redundant pass is gone
// while the safety property it was hiding behind is kept: a duplicate must
// still end with the file stored exactly once.

#include <Arduino.h>
#include <Preferences.h>
#include <SD.h>
#include <SPI.h>
#include <WiFi.h>
#include <unity.h>

unsigned long _mock_millis_val = 0;
SDClass SD;
WiFiClass WiFi;

#include "config.h"
#include "gps.h"
#include "accel.h"
#include "espnow_link.cpp"
#include "closed_file_catalog.cpp"
#include "closed_file_catalog_store.cpp"
#include "closed_file_transfer.cpp"
#include "storage.cpp"

// gateway_store.cpp's runUploadPass() is a one-line delegation into the Wi-Fi
// uploader. Linking the real sync.cpp would drag TLS and HTTP in for a code
// path none of these tests exercise.
int syncLogFiles(const String &, const String &, void (*)(const char *, int, int)) { return 0; }

#include "gateway_store.cpp"

static const uint8_t kCarMac[6] = { 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0x01 };
// Two verification slices' worth (kVerifySliceBytes is 4096), so a repeated
// CRC pass shows up as a jump in crcSlices rather than an ambiguous +1.
static const uint32_t kFileBytes = 5000;

static uint8_t gPayload[kFileBytes];
static uint32_t gPayloadCrc = 0;

static void configureGateway() {
    EspNowGatewayConfig config = {};
    config.valid = true;
    config.channel = 1;
    config.peerCount = 1;
    config.peers[0].valid = true;
    config.peers[0].deviceId = "car-1";
    memcpy(config.peers[0].mac, kCarMac, sizeof(kCarMac));
    gatewayStore::init(config, 1, false);
}

static ClosedFileBeginFrame makeBegin() {
    ClosedFileBeginFrame begin = {};
    for (int i = 0; i < CLOSED_FILE_ID_BYTES; ++i) begin.fileId[i] = (uint8_t)(i + 0x10);
    begin.size = kFileBytes;
    begin.crc32 = gPayloadCrc;
    begin.bootId = 7;
    begin.firstSeq = 1;
    begin.lastSeq = 70;
    begin.recordCount = 70;
    return begin;
}

static void feedBegin(const ClosedFileBeginFrame &begin) {
    uint8_t wire[CLOSED_FILE_BEGIN_BYTES];
    const size_t length = encodeClosedFileBegin(wire, sizeof(wire), begin);
    TEST_ASSERT_TRUE(length > 0);
    gatewayStore::onFrame(kCarMac, wire, length);
}

// Streams the whole payload in protocol-sized chunks, then FILE_COMPLETE.
static void feedWholeFile(const ClosedFileBeginFrame &begin, uint16_t handle) {
    uint32_t offset = 0;
    while (offset < kFileBytes) {
        const uint32_t remaining = kFileBytes - offset;
        const uint8_t chunk = remaining < CLOSED_FILE_DATA_BYTES
            ? (uint8_t)remaining : (uint8_t)CLOSED_FILE_DATA_BYTES;
        ClosedFileDataFrame data = {};
        data.handle = handle;
        data.offset = offset;
        data.length = chunk;
        data.data = gPayload + offset;
        uint8_t wire[CLOSED_FILE_DATA_MAX_BYTES];
        const size_t length = encodeClosedFileData(wire, sizeof(wire), data);
        TEST_ASSERT_TRUE(length > 0);
        gatewayStore::onFrame(kCarMac, wire, length);
        offset += chunk;
    }
    ClosedFileCompleteFrame complete = {};
    memcpy(complete.fileId, begin.fileId, sizeof(complete.fileId));
    complete.handle = handle;
    complete.size = kFileBytes;
    complete.sourceCrc32 = gPayloadCrc;
    uint8_t wire[CLOSED_FILE_COMPLETE_BYTES];
    const size_t length = encodeClosedFileComplete(wire, sizeof(wire), complete);
    TEST_ASSERT_TRUE(length > 0);
    gatewayStore::onFrame(kCarMac, wire, length);
}

// The handle the gateway assigned, read back from the BEGIN_ACK it just sent.
static uint16_t lastAckHandle() {
    ClosedFileBeginAckFrame ack = {};
    TEST_ASSERT_TRUE(decodeClosedFileBeginAck(_mock_espnow_last_send_data,
                                              _mock_espnow_last_send_len, ack));
    return ack.handle;
}

static ClosedFileBeginAckFrame lastAck() {
    ClosedFileBeginAckFrame ack = {};
    TEST_ASSERT_TRUE(decodeClosedFileBeginAck(_mock_espnow_last_send_data,
                                              _mock_espnow_last_send_len, ack));
    return ack;
}

void setUp() {
    SD.reset();
    _mock_millis_val = 0;
    resetLinkState();
    gatewayStore::resetState();
    for (uint32_t i = 0; i < kFileBytes; ++i) gPayload[i] = (uint8_t)((i * 31u + 7u) & 0xFFu);
    gPayloadCrc = crc32IsoHdlcUpdate(0xFFFFFFFFUL, gPayload, kFileBytes) ^ 0xFFFFFFFFUL;
}
void tearDown() {}

// Drives verification to the point where the .part has been renamed to its
// final name but the catalogue row is not yet committed. That gap is the one
// window hasActiveCanonicalPath() cannot cover, and is where the bench saw
// the redundant pass.
static uint16_t runUntilAwaitingRegistration() {
    const ClosedFileBeginFrame begin = makeBegin();
    feedBegin(begin);
    // Captured here: once data starts flowing the newest frame is a
    // PROGRESS_ACK, so the BEGIN_ACK is no longer the one to decode.
    const uint16_t handle = lastAckHandle();
    feedWholeFile(begin, handle);
    // Two slices to read 5000 bytes, the second of which finishes and renames.
    gatewayStore::tick();
    gatewayStore::tick();
    TEST_ASSERT_EQUAL_UINT32(2, gatewayStore::stats().crcSlices);
    TEST_ASSERT_EQUAL_UINT32(0, gatewayStore::stats().filesStored);
    return handle;
}

void test_relay_stores_a_whole_file_in_a_single_crc_pass() {
    configureGateway();
    runUntilAwaitingRegistration();
    gatewayStore::tick();
    TEST_ASSERT_EQUAL_UINT32(1, gatewayStore::stats().filesStored);
    TEST_ASSERT_EQUAL_UINT32(2, gatewayStore::stats().crcSlices);
    TEST_ASSERT_EQUAL_UINT32(0, gatewayStore::stats().duplicateBegins);
}

void test_duplicate_begin_before_registration_does_not_reverify_the_file() {
    configureGateway();
    runUntilAwaitingRegistration();

    // The stray frame: same file, arriving after the rename but before the
    // catalogue row exists.
    feedBegin(makeBegin());
    TEST_ASSERT_EQUAL_UINT32(1, gatewayStore::stats().duplicateBegins);
    // The whole point: no second pass over the file was scheduled.
    TEST_ASSERT_EQUAL_UINT32(2, gatewayStore::stats().crcSlices);

    // ... and the pending registration still completes, exactly once.
    gatewayStore::tick();
    TEST_ASSERT_EQUAL_UINT32(1, gatewayStore::stats().filesStored);
    TEST_ASSERT_EQUAL_UINT32(2, gatewayStore::stats().crcSlices);
    TEST_ASSERT_EQUAL_UINT32(0, gatewayStore::stats().crcFailures);
}

void test_duplicate_begin_is_acked_with_the_full_retained_offset() {
    configureGateway();
    const uint16_t original = runUntilAwaitingRegistration();

    feedBegin(makeBegin());
    const ClosedFileBeginAckFrame ack = lastAck();
    // Telling the car the gateway already holds every byte is what stops it
    // retransmitting the file; a zero credit grant leaves nothing to send.
    TEST_ASSERT_EQUAL_UINT32(kFileBytes, ack.retainedOffset);
    TEST_ASSERT_EQUAL_UINT8(0, ack.credits);
    // Same session, so the handle the car already holds stays valid.
    TEST_ASSERT_EQUAL_UINT16(original, ack.handle);
}

void test_duplicate_begin_then_repeated_complete_still_stores_once() {
    configureGateway();
    runUntilAwaitingRegistration();
    const ClosedFileBeginFrame begin = makeBegin();

    // A car that missed the ack retries BEGIN and then re-sends COMPLETE.
    // COMPLETE must stay a no-op while verification owns the session.
    feedBegin(begin);
    ClosedFileCompleteFrame complete = {};
    memcpy(complete.fileId, begin.fileId, sizeof(complete.fileId));
    complete.handle = lastAck().handle;
    complete.size = kFileBytes;
    complete.sourceCrc32 = gPayloadCrc;
    uint8_t wire[CLOSED_FILE_COMPLETE_BYTES];
    const size_t length = encodeClosedFileComplete(wire, sizeof(wire), complete);
    TEST_ASSERT_TRUE(length > 0);
    gatewayStore::onFrame(kCarMac, wire, length);

    TEST_ASSERT_EQUAL_UINT32(2, gatewayStore::stats().crcSlices);
    gatewayStore::tick();
    TEST_ASSERT_EQUAL_UINT32(1, gatewayStore::stats().filesStored);
    TEST_ASSERT_EQUAL_UINT32(2, gatewayStore::stats().crcSlices);
}

void test_begin_for_a_different_file_still_restarts_the_session() {
    // The guard must be narrow: only a duplicate of the file already in
    // flight is absorbed. A genuinely new file has to take over the session.
    configureGateway();
    runUntilAwaitingRegistration();

    ClosedFileBeginFrame other = makeBegin();
    other.fileId[0] ^= 0xFFu;
    feedBegin(other);
    TEST_ASSERT_EQUAL_UINT32(0, gatewayStore::stats().duplicateBegins);
    TEST_ASSERT_EQUAL_UINT32(2, gatewayStore::stats().filesBegun);
}

int main(int, char **) {
    UNITY_BEGIN();
    RUN_TEST(test_relay_stores_a_whole_file_in_a_single_crc_pass);
    RUN_TEST(test_duplicate_begin_before_registration_does_not_reverify_the_file);
    RUN_TEST(test_duplicate_begin_is_acked_with_the_full_retained_offset);
    RUN_TEST(test_duplicate_begin_then_repeated_complete_still_stores_once);
    RUN_TEST(test_begin_for_a_different_file_still_restarts_the_session);
    return UNITY_END();
}
