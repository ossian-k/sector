#include "espnow_sync.h"

#include <Preferences.h>
#include <SD.h>
#include <string.h>

#include "closed_file_catalog_store.h"
#include "closed_file_transfer.h"
#include "espnow_link.h"
#include "heap_arena.h"
#include "storage.h"

// Sealed-file sender only: the catalogue is the work queue. The old record
// tap, live lane, and ring-gap recovery deliberately do not exist.
namespace espnowSync {
namespace {

constexpr unsigned long kBeginRetryMs = 1000;
constexpr unsigned long kNoProgressMs = 5000;
constexpr unsigned long kDeferMs = 30000;
// How long to wait before re-walking the catalogue after finding nothing to
// relay. Without it selectNext() re-runs on every loop iteration that has
// headroom -- ten full catalogue walks a second to rediscover that a queue
// which only changes on a file seal (every 15 min, CLOSED_FILE_ROTATE_MAX_AGE_MS)
// is still empty. The walk is O(total row slots) including tombstones, so on a
// mature catalogue that is the single most expensive thing in the tick --
// measured live at 153 ms/s idle versus 50 ms/s while actually relaying a
// file, i.e. doing nothing cost three times more than doing the work.
//
// 30 s rather than a few seconds because the walk has no internal deadline:
// one call runs to completion inside a single 100 ms iteration, so on a large
// catalogue each wake-up costs one overrun and therefore one dropped 10 Hz
// sample. Rescanning six times less often cuts that loss proportionally, and
// costs nothing real -- a file only becomes relayable when one seals, every
// 15 minutes (CLOSED_FILE_ROTATE_MAX_AGE_MS). Deliberately equal to kDeferMs
// but kept a separate constant: this is "no work exists", not "work exists
// and the peer is not responding".
constexpr unsigned long kIdleRescanMs = 30000;
constexpr uint8_t kMaxNoProgressWindows = 3;
constexpr uint8_t kRelayBlockBoots = 5;
constexpr unsigned long kTailReserveMs = 8;
constexpr unsigned long kSelectionReserveMs = 50;
constexpr size_t kRelayFailureCountOffset = 4;
constexpr size_t kRelayFailureBootOffset = 8;

bool gEnabled = false;
uint32_t gBootId = 0;
EspNowCarConfig gConfig;
ClosedFileCatalogStore gCatalog;
ClosedFileSender gSender;
CatalogRow gRow = {};
uint32_t gRowIndex = 0;
bool gHaveRow = false;
bool gBeginSent = false;
bool gCompleteSent = false;
unsigned long gLastTxMs = 0;
unsigned long gLastProgressMs = 0;
unsigned long gDeferUntilMs = 0;
unsigned long gLastStatsMs = 0;
// Selection cost instrumentation. lastScanRows() is the real driver (the walk
// is O(slots), not O(pending)), so reporting rows alongside milliseconds gives
// the gradient needed to choose a catalogue compaction threshold from data
// rather than from arithmetic.
unsigned long gLastSelectMs = 0;
unsigned long gMaxSelectMs = 0;
uint32_t gLastScanRows = 0;
uint8_t gFailures = 0;
EspNowSyncStats gStats;
File gReadFile;
uint32_t gReadBase = 0;
size_t gReadLength = 0;

#if SECTOR_HEAP_ARENA
uint8_t (&gReadAhead)[CLOSED_FILE_READ_AHEAD_BYTES] =
    heapArena::arena().espnow.closedFileReadAhead;
#else
uint8_t gReadAhead[CLOSED_FILE_READ_AHEAD_BYTES];
#endif

uint32_t rowIndex(const CatalogRow &row) {
    uint32_t value = 0;
    memcpy(&value, row.reserved, sizeof(value));
    return value;
}

String rowPath(const CatalogRow &row) {
    String path(row.canonicalPath);
    if (!path.startsWith("/")) path = "/" + path;
    return path;
}

ClosedFileBeginFrame beginForRow(const CatalogRow &row) {
    ClosedFileBeginFrame begin = {};
    memcpy(begin.fileId, row.fileId, sizeof(begin.fileId));
    begin.size = row.sizeBytes;
    begin.crc32 = row.crc32;
    begin.bootId = row.bootId;
    begin.firstSeq = row.firstSeq;
    begin.lastSeq = row.lastSeq;
    begin.firstTsMs = row.firstTsMs;
    begin.lastTsMs = row.lastTsMs;
    begin.recordCount = row.recordCount;
    return begin;
}

void resetReader() {
    if (gReadFile) gReadFile.close();
    gReadFile = File();
    gReadBase = 0;
    gReadLength = 0;
}

void startSender() {
    gSender.start(beginForRow(gRow));
    gBeginSent = false;
    gCompleteSent = false;
    resetReader();
}

uint32_t lastRelayProofBoot(const CatalogRow &row) {
    uint32_t value = 0;
    memcpy(&value, row.reserved + kRelayFailureBootOffset, sizeof(value));
    return value;
}

bool noteRelayProof(CatalogRow &row, const char *reason, uint32_t actualSize = UINT32_MAX) {
    uint32_t lastProofBoot = 0;
    memcpy(&lastProofBoot, row.reserved + kRelayFailureBootOffset, sizeof(lastProofBoot));
    uint8_t proofs = row.reserved[kRelayFailureCountOffset];
    if (lastProofBoot != gBootId) {
        if (proofs != UINT8_MAX) ++proofs;
        row.reserved[kRelayFailureCountOffset] = proofs;
        memcpy(row.reserved + kRelayFailureBootOffset, &gBootId, sizeof(gBootId));
        ++row.revision;
        char diagnostic[sizeof(row.diagnostics)];
        if (actualSize == UINT32_MAX) {
            snprintf(diagnostic, sizeof(diagnostic), "%s boots=%u", reason, proofs);
        } else {
            snprintf(diagnostic, sizeof(diagnostic),
                     "%s actual=%lu claimed=%lu boots=%u", reason,
                     static_cast<unsigned long>(actualSize),
                     static_cast<unsigned long>(row.sizeBytes), proofs);
        }
        catalogSetText(row.diagnostics, sizeof(row.diagnostics), diagnostic);
        // relay_blocked is scoped to ESP-NOW on purpose and must never be
        // propagated into the Wi-Fi selector. It records that repeated boots
        // failed to prove this file deliverable over the relay -- a route
        // fact, not a statement about the bytes. Only the boot sweep's
        // independent CRC recompute is authoritative for "these bytes are
        // untrustworthy", and that writes integrity_blocked, which
        // loadOldestPending does withhold from both routes.
        if (proofs >= kRelayBlockBoots) {
            row.espNowState = static_cast<uint8_t>(CatalogEspNowState::relay_blocked);
        }
        if (!gCatalog.commit(rowIndex(row), row)) return false;
        if (proofs >= kRelayBlockBoots) ++gStats.filesRelayBlocked;
    }
    return true;
}

bool selectNext() {
    CatalogRow candidate = {};
    CatalogRow after = {};
    const CatalogRow *afterPtr = nullptr;
    while (gCatalog.loadOldestPending(ClosedFileCatalogStore::PendingRoute::esp_now,
                                      candidate, afterPtr)) {
        uint32_t actualSize = 0;
        const bool sizeReadable = getClosedFileSize(rowPath(candidate), actualSize);
        if (lastRelayProofBoot(candidate) == gBootId) {
            after = candidate;
            afterPtr = &after;
            continue;
        }
        if (!sizeReadable || actualSize != candidate.sizeBytes) {
            if (!noteRelayProof(candidate,
                                sizeReadable ? "relay size mismatch" : "relay file unreadable",
                                sizeReadable ? actualSize : UINT32_MAX)) return false;
            after = candidate;
            afterPtr = &after;
            continue;
        }
        gRow = candidate;
        gRowIndex = rowIndex(gRow);
        gHaveRow = true;
        gFailures = 0;
        startSender();
        gLastProgressMs = millis();
        return true;
    }
    return false;
}

void abandonCurrent(bool defer) {
    gHaveRow = false;
    gBeginSent = false;
    gCompleteSent = false;
    gSender.reset();
    resetReader();
    if (defer) gDeferUntilMs = millis() + kDeferMs;
}

void markStored() {
    gRow.espNowState = static_cast<uint8_t>(CatalogEspNowState::gateway_stored);
    ++gRow.revision;
    if (!gCatalog.commit(gRowIndex, gRow)) return;
    ++gStats.filesStored;
    gFailures = 0;
    abandonCurrent(false);
}

void sendBegin() {
    const ClosedFileBeginFrame begin = beginForRow(gRow);
    uint8_t wire[CLOSED_FILE_BEGIN_BYTES];
    const size_t length = encodeClosedFileBegin(wire, sizeof(wire), begin);
    if (length && sendFrame(gConfig.gatewayMac, wire, length)) {
        gBeginSent = true;
        ++gStats.framesSent;
    }
}

void serviceReplies() {
    RxFrame rx;
    while (popRxFrame(rx)) {
        if (rx.len < 2 || rx.data[0] != CLOSED_FILE_PROTO_VERSION) continue;
        if (rx.data[1] == CLOSED_FILE_FRAME_BEGIN_ACK) {
            ClosedFileBeginAckFrame ack;
            if (decodeClosedFileBeginAck(rx.data, rx.len, ack) && gSender.onBeginAck(ack)) {
                gLastProgressMs = millis();
                gCompleteSent = false;
                resetReader();
                ++gStats.acksReceived;
            }
        } else if (rx.data[1] == CLOSED_FILE_FRAME_PROGRESS_ACK) {
            ClosedFileProgressAckFrame ack;
            if (decodeClosedFileProgressAck(rx.data, rx.len, ack) &&
                gSender.onProgressAck(ack)) {
                gLastProgressMs = millis();
                gCompleteSent = false;
                ++gStats.acksReceived;
            }
        } else if (rx.data[1] == CLOSED_FILE_FRAME_STORED_ACK) {
            ClosedFileStoredAckFrame ack;
            if (decodeClosedFileStoredAck(rx.data, rx.len, ack) &&
                gSender.onStoredAck(ack)) markStored();
        } else if (rx.data[1] == CLOSED_FILE_FRAME_RESTART) {
            ClosedFileRestartFrame restart;
            if (decodeClosedFileRestart(rx.data, rx.len, restart) &&
                gSender.onRestart(restart)) {
                if (restart.reason == 1) {
                    // A gateway read-back CRC failure is a per-boot proof that
                    // this candidate cannot complete through ESP-NOW. Keep it
                    // WiFi-pending, but move on for this boot; five distinct
                    // boots make the ESP-NOW-only relay_blocked state durable.
                    if (noteRelayProof(gRow, "gateway relay CRC mismatch")) {
                        abandonCurrent(false);
                    }
                    ++gStats.restartsReceived;
                    continue;
                }
                gBeginSent = false;
                gCompleteSent = false;
                resetReader();
                gLastProgressMs = millis();
                ++gStats.restartsReceived;
            }
        }
    }
}

size_t readSizeForSelectedClock() {
    const uint32_t clock = getSdInitStatus().selectedClockHz;
    if (clock >= 20000000UL) return CLOSED_FILE_READ_AHEAD_BYTES;
    if (clock >= 10000000UL) return 2048;
    if (clock >= 4000000UL) return 1024;
    if (clock >= 1000000UL) return 480;
    return CLOSED_FILE_DATA_BYTES;
}

uint8_t framesForSelectedClock() {
    const uint32_t clock = getSdInitStatus().selectedClockHz;
    if (clock >= 10000000UL) return ESPNOW_MAX_FRAMES_PER_TICK_TOTAL;
    if (clock >= 4000000UL) return 8;
    if (clock >= 1000000UL) return 4;
    return 1;
}

bool deadlineReached(unsigned long deadline) {
    return static_cast<long>(millis() - deadline) >= 0;
}

bool refillReadAhead(uint32_t offset, unsigned long deadline) {
    if (deadlineReached(deadline)) return false;
    if (!gReadFile) {
        gReadFile = SD.open(rowPath(gRow).c_str(), FILE_READ);
        if (!gReadFile) {
            ++gStats.readFailures;
            if (noteRelayProof(gRow, "relay read open failed")) abandonCurrent(false);
            return false;
        }
    }
    if (!gReadFile.seek(offset)) {
        ++gStats.readFailures;
        if (noteRelayProof(gRow, "relay seek failed")) abandonCurrent(false);
        return false;
    }
    const uint32_t remaining = gRow.sizeBytes - offset;
    size_t wanted = readSizeForSelectedClock();
    if (wanted > remaining) wanted = remaining;
    const int bytesRead = gReadFile.read(gReadAhead, wanted);
    if (bytesRead <= 0) {
        ++gStats.readFailures;
        if (noteRelayProof(gRow, "relay read failed")) abandonCurrent(false);
        return false;
    }
    gReadBase = offset;
    gReadLength = static_cast<size_t>(bytesRead);
    ++gStats.readAheadRefills;
    return true;
}

void sendData(unsigned long deadline) {
    uint8_t framesSent = 0;
    bool refilledThisTick = false;
    const uint8_t frameLimit = framesForSelectedClock();
    while (framesSent < frameLimit && gSender.canSend() && !deadlineReached(deadline)) {
        const uint32_t offset = gSender.nextOffset();
        if (offset < gReadBase || offset >= gReadBase + gReadLength) {
            if (refilledThisTick || !refillReadAhead(offset, deadline)) break;
            refilledThisTick = true;
        }
        const size_t buffered = gReadLength - static_cast<size_t>(offset - gReadBase);
        const uint32_t remaining = gRow.sizeBytes - offset;
        size_t wanted = remaining < CLOSED_FILE_DATA_BYTES ? remaining : CLOSED_FILE_DATA_BYTES;
        if (wanted > buffered) wanted = buffered;
        if (wanted == 0) break;

        ClosedFileDataFrame data;
        const uint8_t *payload = gReadAhead + (offset - gReadBase);
        if (!gSender.makeData(payload, static_cast<uint8_t>(wanted), 0, data)) break;
        uint8_t wire[CLOSED_FILE_DATA_MAX_BYTES];
        const size_t length = encodeClosedFileData(wire, sizeof(wire), data);
        if (!length || !sendFrame(gConfig.gatewayMac, wire, length)) {
            gSender.cancelData(data);
            break;
        }
        ++framesSent;
        ++gStats.framesSent;
    }
}

void sendComplete() {
    if (gCompleteSent || gSender.handle() == 0 ||
        gSender.ackedOffset() != gRow.sizeBytes) return;
    ClosedFileCompleteFrame complete = {};
    memcpy(complete.fileId, gRow.fileId, sizeof(complete.fileId));
    complete.handle = gSender.handle();
    complete.size = gRow.sizeBytes;
    complete.sourceCrc32 = gRow.crc32;
    uint8_t wire[CLOSED_FILE_COMPLETE_BYTES];
    const size_t length = encodeClosedFileComplete(wire, sizeof(wire), complete);
    if (length && sendFrame(gConfig.gatewayMac, wire, length)) {
        gCompleteSent = true;
        ++gStats.framesSent;
    }
}

// One throttled serial line, mirroring the gateway's closed_file_stats[gw].
// The car half of the relay was previously silent end to end, so a file that
// failed its delivery-size proof across five boots and ended up relay_blocked
// left no trace an operator could see -- filesRelayBlocked was incremented and
// never read by anything. Blocked files are withheld from delivery
// permanently, so they must be observable somewhere.
void maybePrintStats() {
    const unsigned long now = millis();
    if ((now - gLastStatsMs) < ESPNOW_STATS_PRINT_INTERVAL_MS) return;
    gLastStatsMs = now;
    Serial.printf(
        "closed_file_stats[car]: sent=%lu acks=%lu stored=%lu | noProgress=%lu refills=%lu "
        "readFail=%lu restarts=%lu relayBlocked=%lu | slots=%lu selectMs=%lu maxSelectMs=%lu\n",
        (unsigned long)gStats.framesSent, (unsigned long)gStats.acksReceived,
        (unsigned long)gStats.filesStored, (unsigned long)gStats.noProgressDeferrals,
        (unsigned long)gStats.readAheadRefills, (unsigned long)gStats.readFailures,
        (unsigned long)gStats.restartsReceived, (unsigned long)gStats.filesRelayBlocked,
        (unsigned long)gLastScanRows, gLastSelectMs, gMaxSelectMs);
}

}  // namespace

bool init(uint32_t bootId) {
    resetState();
    gBootId = bootId;
    Preferences preferences;
    preferences.begin(NVS_NAMESPACE, true);
    const bool configured = loadCarConfig(preferences, gConfig);
    preferences.end();
    if (!configured || !heapArena::claim(heapArena::OWNER_ESPNOW)) return false;
    if (!initCarLink(gConfig)) {
        heapArena::release(heapArena::OWNER_ESPNOW);
        return false;
    }
    gEnabled = gCatalog.begin(getClosedFileCatalogRoot());
    if (!gEnabled) heapArena::release(heapArena::OWNER_ESPNOW);
    return gEnabled;
}

void tick(unsigned long loopStartMs) {
    if (!gEnabled) return;
    serviceReplies();
    maybePrintStats();
    const unsigned long now = millis();
    const unsigned long elapsed = now - loopStartMs;
    if (now < gDeferUntilMs ||
        elapsed + CLOSED_FILE_CAR_TICK_BUDGET_MS + kTailReserveMs > LOOP_INTERVAL_MS) return;
    const unsigned long absoluteDeadline = loopStartMs + LOOP_INTERVAL_MS - kTailReserveMs;
    const unsigned long localDeadline = now + CLOSED_FILE_CAR_TICK_BUDGET_MS;
    const unsigned long deadline = static_cast<long>(localDeadline - absoluteDeadline) > 0
        ? absoluteDeadline : localDeadline;
    if (!gHaveRow && elapsed + kSelectionReserveMs + kTailReserveMs > LOOP_INTERVAL_MS) return;
    if (!gHaveRow) {
        const unsigned long selectStart = millis();
        const bool selected = selectNext();
        gLastSelectMs = millis() - selectStart;
        gLastScanRows = gCatalog.lastScanRows();
        if (gLastSelectMs > gMaxSelectMs) gMaxSelectMs = gLastSelectMs;
        if (!selected) {
            // Nothing to relay, and nothing can appear until a file seals.
            // Re-asking ten times a second only re-walks the catalogue; hold
            // off instead. serviceReplies() runs before this gate, so an
            // in-flight peer reply is never delayed by the wait, and the wait
            // is only ever set while gHaveRow is false, so it cannot stall a
            // transfer already under way.
            gDeferUntilMs = millis() + kIdleRescanMs;
            return;
        }
    }
    if ((!gBeginSent || gSender.handle() == 0) && now - gLastTxMs >= kBeginRetryMs) {
        sendBegin();
        gLastTxMs = now;
        return;
    }
    if (now - gLastProgressMs >= kNoProgressMs) {
        gLastProgressMs = now;
        if (++gFailures >= kMaxNoProgressWindows) {
            ++gStats.noProgressDeferrals;
            abandonCurrent(true);
        } else {
            startSender();
        }
        return;
    }
    sendData(deadline);
    sendComplete();
}

const EspNowSyncStats &stats() { return gStats; }

void resetState() {
    resetReader();
    gEnabled = false;
    gBootId = 0;
    gSender.reset();
    gHaveRow = false;
    gBeginSent = false;
    gCompleteSent = false;
    gFailures = 0;
    gDeferUntilMs = 0;
    gReadBase = 0;
    gReadLength = 0;
    gStats = EspNowSyncStats();
}

}  // namespace espnowSync
