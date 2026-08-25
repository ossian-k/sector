#pragma once

#include <Arduino.h>
#include <Preferences.h>
#include "config.h"

// Transport only: v3 closed-file wire codecs, protected peer configuration,
// and the bounded callback-to-main-loop receive ring.
struct ClosedFileBeginFrame {
    uint8_t fileId[CLOSED_FILE_ID_BYTES] = {};
    uint32_t size = 0, crc32 = 0, bootId = 0, firstSeq = 0, lastSeq = 0;
    int64_t firstTsMs = 0, lastTsMs = 0;
    uint32_t recordCount = 0;
};
struct ClosedFileBeginAckFrame { uint8_t fileId[CLOSED_FILE_ID_BYTES] = {}; uint16_t handle = 0; uint32_t retainedOffset = 0; uint8_t status = 0, credits = 0; };
struct ClosedFileDataFrame { uint16_t handle = 0; uint32_t offset = 0; uint8_t length = 0, flags = 0; const uint8_t *data = nullptr; };
struct ClosedFileProgressAckFrame { uint16_t handle = 0; uint32_t contiguousOffset = 0; uint8_t status = 0, credits = 0; };
struct ClosedFileCompleteFrame { uint8_t fileId[CLOSED_FILE_ID_BYTES] = {}; uint16_t handle = 0; uint32_t size = 0, sourceCrc32 = 0; };
struct ClosedFileStoredAckFrame { uint8_t fileId[CLOSED_FILE_ID_BYTES] = {}; uint16_t handle = 0; uint8_t durableStatus = 0; };
struct ClosedFileRestartFrame { uint8_t fileId[CLOSED_FILE_ID_BYTES] = {}; uint16_t handle = 0; uint32_t restartOffset = 0; uint8_t reason = 0; };

size_t encodeClosedFileBegin(uint8_t *, size_t, const ClosedFileBeginFrame &); bool decodeClosedFileBegin(const uint8_t *, size_t, ClosedFileBeginFrame &);
size_t encodeClosedFileBeginAck(uint8_t *, size_t, const ClosedFileBeginAckFrame &); bool decodeClosedFileBeginAck(const uint8_t *, size_t, ClosedFileBeginAckFrame &);
size_t encodeClosedFileData(uint8_t *, size_t, const ClosedFileDataFrame &); bool decodeClosedFileData(const uint8_t *, size_t, ClosedFileDataFrame &);
size_t encodeClosedFileProgressAck(uint8_t *, size_t, const ClosedFileProgressAckFrame &); bool decodeClosedFileProgressAck(const uint8_t *, size_t, ClosedFileProgressAckFrame &);
size_t encodeClosedFileComplete(uint8_t *, size_t, const ClosedFileCompleteFrame &); bool decodeClosedFileComplete(const uint8_t *, size_t, ClosedFileCompleteFrame &);
size_t encodeClosedFileStoredAck(uint8_t *, size_t, const ClosedFileStoredAckFrame &); bool decodeClosedFileStoredAck(const uint8_t *, size_t, ClosedFileStoredAckFrame &);
size_t encodeClosedFileRestart(uint8_t *, size_t, const ClosedFileRestartFrame &); bool decodeClosedFileRestart(const uint8_t *, size_t, ClosedFileRestartFrame &);

struct EspNowCarConfig { bool valid = false; uint8_t channel = 0; uint8_t pmk[ESPNOW_KEY_LEN] = {}; uint8_t gatewayMac[6] = {}; uint8_t lmk[ESPNOW_KEY_LEN] = {}; };
struct EspNowPeer { bool valid = false; String deviceId; uint8_t mac[6] = {}; uint8_t lmk[ESPNOW_KEY_LEN] = {}; };
struct EspNowGatewayConfig { bool valid = false; uint8_t channel = 0; uint8_t pmk[ESPNOW_KEY_LEN] = {}; EspNowPeer peers[ESPNOW_MAX_PEERS]; size_t peerCount = 0; };
bool loadCarConfig(Preferences &, EspNowCarConfig &);
bool loadGatewayConfig(Preferences &, EspNowGatewayConfig &);

struct LinkStats { uint32_t framesSent = 0, sendQueueFailures = 0, sendCbSuccess = 0, sendCbFailure = 0, framesReceived = 0, rxMalformedDropped = 0, rxRingOverflowDropped = 0; };
const LinkStats &linkStats();
bool initCarLink(const EspNowCarConfig &); bool initGatewayLink(const EspNowGatewayConfig &); bool pinChannel(uint8_t); bool restartGatewayLink(const EspNowGatewayConfig &);
void stopEspNowLink();
bool sendFrame(const uint8_t *peerMac, const uint8_t *frame, size_t frameLen);

struct RxFrame { uint8_t mac[6]; uint8_t data[ESPNOW_MAX_FRAME_BYTES]; size_t len; };
struct RxRing { RxFrame slots[ESPNOW_RX_RING_SIZE]; size_t head; size_t count; };
bool popRxFrame(RxFrame &out); size_t rxFrameCount(); void resetLinkState();
