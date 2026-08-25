#include "gateway_store.h"

#include <SD.h>
#include <stdlib.h>
#include <string.h>

#ifndef UNIT_TEST
#include <dirent.h>
#include <sys/stat.h>
#endif

#include "closed_file_catalog.h"
#include "closed_file_catalog_store.h"
#include "closed_file_transfer.h"
#include "storage.h"
#include "sync.h"

namespace gatewayStore {
namespace {

constexpr uint32_t kPartMagic = 0x33505453UL;
constexpr size_t kVerifySliceBytes = 4096;
constexpr uint8_t kRestartCrc = 1;
constexpr uint8_t kRestartStorage = 2;

#pragma pack(push, 1)
struct PartSidecar {
    uint32_t magic;
    uint8_t version;
    uint8_t fileId[CLOSED_FILE_ID_BYTES];
    uint32_t size;
    uint32_t crc32;
    uint32_t retained;
    uint8_t reserved[27];
    uint32_t checksum;
};
#pragma pack(pop)
static_assert(sizeof(PartSidecar) == 64, "v3 sidecar must be fixed");
#if GATEWAY_MODE
static_assert(ESPNOW_RX_RING_SIZE >= CLOSED_FILE_GLOBAL_CREDITS + ESPNOW_MAX_PEERS,
              "gateway RX ring must exceed the fleet-wide credit window");
#endif

enum class VerifyState : uint8_t { none, reading_part, reading_final, register_final };

struct Session {
    bool configured = false;
    bool active = false;
    bool finalAlreadyStored = false;
    String source;
    uint8_t mac[6] = {};
    ClosedFileReceiver receiver;
    ClosedFileBeginFrame begin = {};
    String partPath;
    String sidecarPath;
    String finalPath;
    File partFile;
    File verifyFile;
    VerifyState verifyState = VerifyState::none;
    uint32_t verifyOffset = 0;
    uint32_t verifyCrc = 0xFFFFFFFFUL;
    uint8_t creditWindow = 0;
#if BENCH_FAULT_PAUSE_MS
    bool faultCrcCheckpointFired = false;
    bool faultPartWriteCheckpointFired = false;
#endif
};

struct ReconcileState {
    bool due = false;
    size_t sourceIndex = 0;
    uint32_t entriesVisited = 0;
    bool crcActive = false;
    String source;
    String dir;
    String path;
    uint8_t fileId[CLOSED_FILE_ID_BYTES] = {};
    uint32_t size = 0;
    uint32_t offset = 0;
    uint32_t crc = 0xFFFFFFFFUL;
    File file;
#ifndef UNIT_TEST
    DIR *listing = nullptr;
#else
    File listing;
#endif
};

Session gSessions[ESPNOW_MAX_PEERS];
size_t gSessionCount = 0;
uint16_t gNextHandle = 1;
uint8_t gReservedCredits = 0;
size_t gVerifyCursor = 0;
GatewayStoreStats gStats;
ClosedFileCatalogStore gCatalog;
ReconcileState gReconcile;
uint8_t gVerifyBuffer[kVerifySliceBytes];

bool writeExact(File &file, const void *data, size_t bytes) {
    return file.write(static_cast<const uint8_t *>(data), bytes) == bytes;
}
bool readExact(File &file, void *data, size_t bytes) {
    return file.read(static_cast<uint8_t *>(data), bytes) == static_cast<int>(bytes);
}
void updateCrc(uint32_t &crc, const uint8_t *data, size_t length) {
    for (size_t i = 0; i < length; ++i) {
        crc ^= data[i];
        for (uint8_t bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ (0xEDB88320UL &
                  static_cast<uint32_t>(-static_cast<int32_t>(crc & 1U)));
        }
    }
}
String hexId(const uint8_t id[CLOSED_FILE_ID_BYTES]) {
    char out[CLOSED_FILE_ID_BYTES * 2 + 1];
    for (int i = 0; i < CLOSED_FILE_ID_BYTES; ++i) snprintf(out + i * 2, 3, "%02x", id[i]);
    return String(out);
}
bool parseHexId(const String &hex, uint8_t id[CLOSED_FILE_ID_BYTES]) {
    if (hex.length() != CLOSED_FILE_ID_BYTES * 2) return false;
    for (int i = 0; i < CLOSED_FILE_ID_BYTES; ++i) {
        const char pair[] = {hex[i * 2], hex[i * 2 + 1], '\0'};
        char *end = nullptr;
        const unsigned long value = strtoul(pair, &end, 16);
        if (!end || *end != '\0') return false;
        id[i] = static_cast<uint8_t>(value);
    }
    return true;
}
Session *find(const uint8_t *mac) {
    for (size_t i = 0; i < gSessionCount; ++i) {
        if (memcmp(gSessions[i].mac, mac, sizeof(gSessions[i].mac)) == 0) return &gSessions[i];
    }
    return nullptr;
}
bool sendAck(Session &session, const ClosedFileBeginAckFrame &ack) {
    uint8_t wire[CLOSED_FILE_BEGIN_ACK_BYTES];
    const size_t length = encodeClosedFileBeginAck(wire, sizeof(wire), ack);
    return length && sendFrame(session.mac, wire, length);
}
bool sendAck(Session &session, const ClosedFileProgressAckFrame &ack) {
    uint8_t wire[CLOSED_FILE_PROGRESS_ACK_BYTES];
    const size_t length = encodeClosedFileProgressAck(wire, sizeof(wire), ack);
    return length && sendFrame(session.mac, wire, length);
}
void releaseCreditWindow(Session &session) {
    if (session.creditWindow <= gReservedCredits) gReservedCredits -= session.creditWindow;
    else gReservedCredits = 0;
    session.creditWindow = 0;
}
uint8_t reserveCreditWindow(Session &session, uint8_t wanted) {
    const uint8_t available = gReservedCredits < CLOSED_FILE_GLOBAL_CREDITS
        ? static_cast<uint8_t>(CLOSED_FILE_GLOBAL_CREDITS - gReservedCredits) : 0;
    uint8_t increase = wanted > session.creditWindow
        ? static_cast<uint8_t>(wanted - session.creditWindow) : 0;
    if (increase > available) increase = available;
    session.creditWindow = static_cast<uint8_t>(session.creditWindow + increase);
    gReservedCredits = static_cast<uint8_t>(gReservedCredits + increase);
    return session.creditWindow;
}
void closeSessionFiles(Session &session) {
    if (session.partFile) {
        session.partFile.flush();
        session.partFile.close();
    }
    if (session.verifyFile) session.verifyFile.close();
}
void deactivate(Session &session) {
    closeSessionFiles(session);
    releaseCreditWindow(session);
    session.active = false;
    session.finalAlreadyStored = false;
    session.verifyState = VerifyState::none;
    session.receiver.reset();
}
bool sidecarIsValid(const PartSidecar &sidecar) {
    return sidecar.magic == kPartMagic && sidecar.version == CLOSED_FILE_PROTO_VERSION &&
           sidecar.checksum == catalogCrc32(&sidecar, offsetof(PartSidecar, checksum));
}
bool sidecarMatches(const PartSidecar &sidecar, const ClosedFileBeginFrame &begin) {
    return sidecarIsValid(sidecar) &&
           memcmp(sidecar.fileId, begin.fileId, sizeof(sidecar.fileId)) == 0 &&
           sidecar.size == begin.size && sidecar.crc32 == begin.crc32;
}
bool readSidecar(const String &path, PartSidecar &sidecar) {
    File file = SD.open(path.c_str(), FILE_READ);
    if (!file) return false;
    const bool ok = file.size() == sizeof(sidecar) && readExact(file, &sidecar, sizeof(sidecar));
    file.close();
    return ok && sidecarIsValid(sidecar);
}
bool writeSidecar(const Session &session) {
    PartSidecar sidecar = {};
    sidecar.magic = kPartMagic;
    sidecar.version = CLOSED_FILE_PROTO_VERSION;
    memcpy(sidecar.fileId, session.begin.fileId, sizeof(sidecar.fileId));
    sidecar.size = session.begin.size;
    sidecar.crc32 = session.begin.crc32;
    sidecar.retained = session.receiver.retainedOffset();
    sidecar.checksum = catalogCrc32(&sidecar, offsetof(PartSidecar, checksum));
    const String temporary = session.sidecarPath + ".new";
    SD.remove(temporary.c_str());
    File file = SD.open(temporary.c_str(), FILE_WRITE);
    if (!file) return false;
    const bool written = writeExact(file, &sidecar, sizeof(sidecar));
    file.flush();
    file.close();
    if (!written) {
        SD.remove(temporary.c_str());
        return false;
    }
    SD.remove(session.sidecarPath.c_str());
    return SD.rename(temporary.c_str(), session.sidecarPath.c_str());
}
bool registerFinal(const Session &session) {
    CatalogRow row;
    catalogInitializeRow(row);
    memcpy(row.fileId, session.begin.fileId, sizeof(row.fileId));
    row.sizeBytes = session.begin.size;
    row.crc32 = session.begin.crc32;
    row.bootId = session.begin.bootId;
    row.firstSeq = session.begin.firstSeq;
    row.lastSeq = session.begin.lastSeq;
    row.firstTsMs = session.begin.firstTsMs;
    row.lastTsMs = session.begin.lastTsMs;
    row.recordCount = session.begin.recordCount;
    String relative = session.finalPath;
    if (relative.startsWith("/")) relative = relative.substring(1);
    if (!catalogSetText(row.canonicalPath, sizeof(row.canonicalPath), relative.c_str()) ||
        !catalogSetText(row.source, sizeof(row.source), session.source.c_str())) return false;
    row.espNowState = static_cast<uint8_t>(CatalogEspNowState::gateway_stored);
    if (gCatalog.hasActiveCanonicalPath(relative.c_str())) return true;
    return gCatalog.commitNew(row);
}
void sendStored(Session &session, uint8_t status) {
    ClosedFileStoredAckFrame ack = {};
    memcpy(ack.fileId, session.begin.fileId, sizeof(ack.fileId));
    ack.handle = session.receiver.handle();
    ack.durableStatus = status;
    uint8_t wire[CLOSED_FILE_STORED_ACK_BYTES];
    const size_t length = encodeClosedFileStoredAck(wire, sizeof(wire), ack);
    if (length) sendFrame(session.mac, wire, length);
}
void sendRestart(Session &session, uint8_t reason, uint32_t offset = 0) {
    ClosedFileRestartFrame restart = {};
    memcpy(restart.fileId, session.begin.fileId, sizeof(restart.fileId));
    restart.handle = session.receiver.handle();
    restart.restartOffset = offset;
    restart.reason = reason;
    uint8_t wire[CLOSED_FILE_RESTART_BYTES];
    const size_t length = encodeClosedFileRestart(wire, sizeof(wire), restart);
    if (length) sendFrame(session.mac, wire, length);
}
bool openPartForAppend(Session &session) {
    if (session.partFile) return true;
    session.partFile = SD.open(session.partPath.c_str(), FILE_APPEND);
    return static_cast<bool>(session.partFile);
}
void beginVerification(Session &session, bool finalFile) {
    closeSessionFiles(session);
    const String &path = finalFile ? session.finalPath : session.partPath;
    session.verifyFile = SD.open(path.c_str(), FILE_READ);
    if (!session.verifyFile || session.verifyFile.size() != session.begin.size) {
        if (session.verifyFile) session.verifyFile.close();
        ++gStats.writeFailures;
        sendRestart(session, kRestartStorage);
        deactivate(session);
        return;
    }
    session.verifyOffset = 0;
    session.verifyCrc = 0xFFFFFFFFUL;
    session.verifyState = finalFile ? VerifyState::reading_final : VerifyState::reading_part;
#if BENCH_FAULT_PAUSE_MS
    session.faultCrcCheckpointFired = false;
#endif
}
void finishVerified(Session &session) {
    const bool wasPart = session.verifyState == VerifyState::reading_part;
    session.verifyFile.close();
    if ((~session.verifyCrc) != session.begin.crc32) {
        ++gStats.crcFailures;
        if (wasPart) SD.remove(session.partPath.c_str());
        SD.remove(session.sidecarPath.c_str());
        sendRestart(session, kRestartCrc);
        deactivate(session);
        return;
    }
    if (wasPart) {
        BENCH_FAULT_CHECKPOINT("gateway final rename");
    }
    if (wasPart && !SD.rename(session.partPath.c_str(), session.finalPath.c_str())) {
        ++gStats.writeFailures;
        sendRestart(session, kRestartStorage);
        deactivate(session);
        return;
    }
    session.verifyState = VerifyState::register_final;
}
void serviceVerification(Session &session) {
    if (session.verifyState == VerifyState::register_final) {
        BENCH_FAULT_CHECKPOINT("gateway catalogue registration");
        if (!registerFinal(session)) {
            ++gStats.writeFailures;
            return;
        }
        SD.remove(session.sidecarPath.c_str());
        sendStored(session, 1);
        ++gStats.filesStored;
        deactivate(session);
        return;
    }
    if (session.verifyState != VerifyState::reading_part &&
        session.verifyState != VerifyState::reading_final) return;
    const uint32_t remaining = session.begin.size - session.verifyOffset;
    const size_t wanted = remaining < sizeof(gVerifyBuffer) ? remaining : sizeof(gVerifyBuffer);
    if (wanted == 0) {
        finishVerified(session);
        return;
    }
#if BENCH_FAULT_PAUSE_MS
    // Fires once per pass, on the second slice onward: verifyOffset==0 is the
    // very first read (no partial CRC state yet to interrupt), so gating on
    // >0 tests a genuine reset-with-partial-CRC-accumulated mid-verification.
    // The fired flag keeps it from re-pausing every remaining slice of a
    // multi-slice file if the tester lets a pass run to completion.
    if (session.verifyOffset > 0 && !session.faultCrcCheckpointFired) {
        session.faultCrcCheckpointFired = true;
        BENCH_FAULT_CHECKPOINT("gateway CRC verification");
    }
#endif
    const int bytesRead = session.verifyFile.read(gVerifyBuffer, wanted);
    if (bytesRead <= 0) {
        ++gStats.writeFailures;
        sendRestart(session, kRestartStorage);
        deactivate(session);
        return;
    }
    updateCrc(session.verifyCrc, gVerifyBuffer, static_cast<size_t>(bytesRead));
    session.verifyOffset += static_cast<uint32_t>(bytesRead);
    ++gStats.crcSlices;
    if (session.verifyOffset == session.begin.size) finishVerified(session);
}
void complete(Session &session, const ClosedFileCompleteFrame &completeFrame) {
    if (!session.receiver.acceptsComplete(completeFrame)) return;
    if (session.finalAlreadyStored) {
        sendStored(session, 1);
        deactivate(session);
        return;
    }
    if (session.verifyState == VerifyState::none) {
        beginVerification(session, SD.exists(session.finalPath.c_str()));
    }
}
void begin(Session &session, const ClosedFileBeginFrame &beginFrame) {
    // A duplicate FILE_BEGIN naming the file this session is already verifying
    // (or has verified and is queued to register) must not restart it. The
    // unconditional deactivate() below clears verifyState, and the retry would
    // then re-read the whole file to recompute a CRC this session already
    // holds - one wasted full-file pass per stray frame, observed on the
    // 2026-08-14 bench in the window between the final rename and catalogue
    // registration, where hasActiveCanonicalPath() below cannot yet see the
    // file. Re-ack the retained offset on the existing handle so the car stops
    // retrying, and let verification finish; complete() is already a no-op
    // while verifyState is not `none`, and by this point the gateway provably
    // holds every byte because beginVerification() size-checked the file.
    if (session.active && session.verifyState != VerifyState::none &&
        memcmp(session.begin.fileId, beginFrame.fileId, sizeof(beginFrame.fileId)) == 0 &&
        session.begin.size == beginFrame.size && session.begin.crc32 == beginFrame.crc32) {
        uint16_t existing = session.receiver.handle();
        if (existing == 0) {
            existing = gNextHandle++;
            if (existing == 0) existing = gNextHandle++;
        }
        const ClosedFileBeginAckFrame ack =
            session.receiver.acceptBegin(beginFrame, existing, beginFrame.size, 0);
        sendAck(session, ack);
        ++gStats.duplicateBegins;
        return;
    }
    deactivate(session);
    const String root = getClosedFileCatalogRoot();
    const String logRoot = root + "/log";
    const String dir = logRoot + "/" + session.source;
    SD.mkdir(logRoot.c_str());
    SD.mkdir(dir.c_str());
    const String id = hexId(beginFrame.fileId);
    session.partPath = dir + "/" + id + ".logenc.part";
    session.sidecarPath = dir + "/" + id + ".part.meta";
    session.finalPath = dir + "/" + id + ".logenc";
    session.begin = beginFrame;
#if BENCH_FAULT_PAUSE_MS
    session.faultCrcCheckpointFired = false;
    session.faultPartWriteCheckpointFired = false;
#endif
    uint16_t handle = gNextHandle++;
    if (handle == 0) handle = gNextHandle++;

    // Already fully Wi-Fi-committed and locally tombstoned. The row may no
    // longer be active (a fresh hasActiveCanonicalPath lookup would say so),
    // but the .done name is itself unconditional proof of completion — ack
    // and stop here rather than falling through to re-receive the file from
    // scratch. Re-receiving would recreate a plain copy alongside the .done
    // one (confirmed live 2026-08-14: a stray/duplicate FILE_BEGIN did
    // exactly this), leaving the Wi-Fi queue's tombstone-recovery loop
    // looking at two files for one row and refusing to proceed.
    if (SD.exists((session.finalPath + ".done").c_str())) {
        const ClosedFileBeginAckFrame ack = session.receiver.acceptBegin(
            beginFrame, handle, beginFrame.size, 0);
        session.active = true;
        session.finalAlreadyStored = true;
        sendAck(session, ack);
        ++gStats.filesBegun;
        sendStored(session, 1);
        return;
    }

    if (SD.exists(session.finalPath.c_str())) {
        uint32_t finalSize = 0;
        if (!getClosedFileSize(session.finalPath, finalSize) || finalSize != beginFrame.size) {
            session.receiver.acceptBegin(beginFrame, handle, 0, 0, kRestartStorage);
            sendRestart(session, kRestartStorage);
            deactivate(session);
            return;
        }
        String relative = session.finalPath;
        if (relative.startsWith("/")) relative = relative.substring(1);
        const bool registered = gCatalog.hasActiveCanonicalPath(relative.c_str());
        const ClosedFileBeginAckFrame ack = session.receiver.acceptBegin(
            beginFrame, handle, beginFrame.size, 0);
        session.active = true;
        session.finalAlreadyStored = registered;
        sendAck(session, ack);
        ++gStats.filesBegun;
        if (registered) sendStored(session, 1);
        return;
    }

    uint32_t retained = 0;
    File part = SD.open(session.partPath.c_str(), FILE_READ);
    const bool havePart = static_cast<bool>(part);
    if (part) {
        retained = static_cast<uint32_t>(part.size());
        part.close();
    }
    PartSidecar sidecar = {};
    const bool metadataMatches = readSidecar(session.sidecarPath, sidecar) &&
                                 sidecarMatches(sidecar, beginFrame);
    if ((havePart && (!metadataMatches || retained > beginFrame.size)) ||
        (!havePart && SD.exists(session.sidecarPath.c_str()))) {
        SD.remove(session.partPath.c_str());
        SD.remove(session.sidecarPath.c_str());
        retained = 0;
    }
    const uint8_t window = reserveCreditWindow(session, CLOSED_FILE_INITIAL_CREDITS);
    const ClosedFileBeginAckFrame ack = session.receiver.acceptBegin(
        beginFrame, handle, retained, window);
    session.active = true;
    if (!writeSidecar(session)) {
        ++gStats.writeFailures;
        deactivate(session);
        return;
    }
    sendAck(session, ack);
    ++gStats.filesBegun;
}

bool registerReconciledFinal() {
    CatalogRow row;
    catalogInitializeRow(row);
    memcpy(row.fileId, gReconcile.fileId, sizeof(row.fileId));
    row.sizeBytes = gReconcile.size;
    row.crc32 = ~gReconcile.crc;
    row.espNowState = static_cast<uint8_t>(CatalogEspNowState::gateway_stored);
    String relative = gReconcile.path;
    if (relative.startsWith("/")) relative = relative.substring(1);
    return catalogSetText(row.canonicalPath, sizeof(row.canonicalPath), relative.c_str()) &&
           catalogSetText(row.source, sizeof(row.source), gReconcile.source.c_str()) &&
           catalogSetText(row.diagnostics, sizeof(row.diagnostics), "gateway bounded orphan rebuild") &&
           gCatalog.commitNew(row);
}
void closeReconcileListing() {
#ifndef UNIT_TEST
    if (gReconcile.listing) {
        closedir(gReconcile.listing);
        gReconcile.listing = nullptr;
    }
#else
    if (gReconcile.listing) gReconcile.listing.close();
#endif
}
bool openReconcileListing() {
    if (gReconcile.sourceIndex >= gSessionCount) return false;
    gReconcile.source = gSessions[gReconcile.sourceIndex].source;
    gReconcile.dir = getClosedFileCatalogRoot() + "/log/" + gReconcile.source;
#ifndef UNIT_TEST
    gReconcile.listing = opendir((String("/sd") + gReconcile.dir).c_str());
    return gReconcile.listing != nullptr;
#else
    gReconcile.listing = SD.open(gReconcile.dir.c_str(), FILE_READ);
    return static_cast<bool>(gReconcile.listing);
#endif
}
bool nextReconcileName(String &name, uint32_t &size) {
#ifndef UNIT_TEST
    struct dirent *entry;
    while ((entry = readdir(gReconcile.listing)) != nullptr) {
        if (entry->d_type != DT_REG) continue;
        name = String(entry->d_name);
        struct stat info;
        const String path = gReconcile.dir + "/" + name;
        if (stat((String("/sd") + path).c_str(), &info) != 0) continue;
        size = static_cast<uint32_t>(info.st_size);
        return true;
    }
#else
    File entry;
    while ((entry = gReconcile.listing.openNextFile())) {
        name = entry.name();
        const int slash = name.lastIndexOf('/');
        if (slash >= 0) name = name.substring(static_cast<unsigned int>(slash + 1));
        size = static_cast<uint32_t>(entry.size());
        entry.close();
        return true;
    }
#endif
    return false;
}
void serviceReconciliation() {
    if (!gReconcile.due) return;
    if (gReconcile.crcActive) {
        const uint32_t remaining = gReconcile.size - gReconcile.offset;
        const size_t wanted = remaining < sizeof(gVerifyBuffer) ? remaining : sizeof(gVerifyBuffer);
        if (wanted == 0) {
            gReconcile.file.close();
            if (!registerReconciledFinal()) {
                ++gStats.reconcileFailures;
                return;
            }
            ++gStats.reconciledFiles;
            gReconcile.crcActive = false;
            return;
        }
        const int bytesRead = gReconcile.file.read(gVerifyBuffer, wanted);
        if (bytesRead <= 0) {
            gReconcile.file.close();
            gReconcile.crcActive = false;
            ++gStats.reconcileFailures;
            return;
        }
        updateCrc(gReconcile.crc, gVerifyBuffer, static_cast<size_t>(bytesRead));
        gReconcile.offset += static_cast<uint32_t>(bytesRead);
        ++gStats.crcSlices;
        return;
    }
    if (gReconcile.sourceIndex >= gSessionCount) {
        closeReconcileListing();
        gReconcile.due = false;
        return;
    }
    if (!gReconcile.listing && !openReconcileListing()) {
        ++gReconcile.sourceIndex;
        return;
    }
    String name;
    uint32_t size = 0;
    if (!nextReconcileName(name, size)) {
        closeReconcileListing();
        ++gReconcile.sourceIndex;
        return;
    }
    ++gReconcile.entriesVisited;
    if (!name.endsWith(".logenc") || size == 0) return;
    const String idText = name.substring(0, name.length() - strlen(".logenc"));
    if (!parseHexId(idText, gReconcile.fileId)) return;
    gReconcile.path = gReconcile.dir + "/" + name;
    String relative = gReconcile.path;
    if (relative.startsWith("/")) relative = relative.substring(1);
    if (gCatalog.hasActiveCanonicalPath(relative.c_str())) return;
    gReconcile.size = size;
    gReconcile.offset = 0;
    gReconcile.crc = 0xFFFFFFFFUL;
    gReconcile.file = SD.open(gReconcile.path.c_str(), FILE_READ);
    if (!gReconcile.file) {
        ++gStats.reconcileFailures;
        return;
    }
    gReconcile.crcActive = true;
}

}  // namespace

void init(const EspNowGatewayConfig &config, uint32_t /*gatewayBootId*/,
          bool reconcileDue, InitProgressFn progress) {
    resetState();
    for (size_t i = 0; i < config.peerCount && i < ESPNOW_MAX_PEERS; ++i) {
        gSessions[i].configured = true;
        gSessions[i].source = config.peers[i].deviceId;
        memcpy(gSessions[i].mac, config.peers[i].mac, sizeof(gSessions[i].mac));
        ++gSessionCount;
    }
    gCatalog.begin(getClosedFileCatalogRoot());
    gReconcile.due = reconcileDue || gCatalog.integritySweepRequired();
    if (progress) progress("closed-file-catalog", 0);
}

void onFrame(const uint8_t *peerMac, const uint8_t *data, size_t length) {
    Session *session = find(peerMac);
    if (!session) {
        ++gStats.framesUnknownPeerDropped;
        return;
    }
    if (length < 2 || data[0] != CLOSED_FILE_PROTO_VERSION) return;
    if (data[1] == CLOSED_FILE_FRAME_BEGIN) {
        ClosedFileBeginFrame frame;
        if (decodeClosedFileBegin(data, length, frame)) begin(*session, frame);
        return;
    }
    if (!session->active) return;
    if (data[1] == CLOSED_FILE_FRAME_DATA) {
        ClosedFileDataFrame frame;
        if (!decodeClosedFileData(data, length, frame)) return;
        const ClosedFileTransferResult result = session->receiver.acceptData(frame);
        if (result == ClosedFileTransferResult::accepted) {
#if BENCH_FAULT_PAUSE_MS
            // Fires once per file (first accepted DATA frame), not per frame —
            // a real file is hundreds of frames, and the point is a reset with
            // partial part-file bytes on disk, not one per 240-byte chunk.
            if (!session->faultPartWriteCheckpointFired) {
                session->faultPartWriteCheckpointFired = true;
                BENCH_FAULT_CHECKPOINT("gateway .part write");
            }
#endif
            if (!openPartForAppend(*session) ||
                !writeExact(session->partFile, frame.data, frame.length)) {
                ++gStats.writeFailures;
                if (session->partFile) session->partFile.close();
                sendAck(*session, session->receiver.progressAck(session->creditWindow, kRestartStorage));
                return;
            }
            session->partFile.flush();
            if (!session->receiver.commitData(frame)) {
                ++gStats.writeFailures;
                return;
            }
            reserveCreditWindow(*session, CLOSED_FILE_SESSION_CREDITS);
            ++gStats.dataFramesAccepted;
        } else if (result == ClosedFileTransferResult::duplicate) {
            ++gStats.duplicateFrames;
        } else if (result == ClosedFileTransferResult::future_gap) {
            ++gStats.futureGaps;
        }
        sendAck(*session, session->receiver.progressAck(session->creditWindow));
    } else if (data[1] == CLOSED_FILE_FRAME_COMPLETE) {
        ClosedFileCompleteFrame frame;
        if (decodeClosedFileComplete(data, length, frame)) complete(*session, frame);
    }
}

void tick() {
    for (size_t checked = 0; checked < gSessionCount; ++checked) {
        const size_t index = (gVerifyCursor + checked) % gSessionCount;
        if (gSessions[index].verifyState != VerifyState::none) {
            serviceVerification(gSessions[index]);
            gVerifyCursor = (index + 1) % gSessionCount;
            return;
        }
    }
    serviceReconciliation();
}

int runUploadPass(const String &deviceId, const String &mac,
                  void (*displayCallback)(const char *, int, int)) {
    return syncLogFiles(deviceId, mac, displayCallback);
}
const GatewayStoreStats &stats() { return gStats; }
void resetState() {
    for (auto &session : gSessions) {
        closeSessionFiles(session);
        session = Session();
    }
    if (gReconcile.file) gReconcile.file.close();
    closeReconcileListing();
    gReconcile = ReconcileState();
    gSessionCount = 0;
    gNextHandle = 1;
    gReservedCredits = 0;
    gVerifyCursor = 0;
    gStats = GatewayStoreStats();
}

}  // namespace gatewayStore
