#include "closed_file_integrity.h"

#include <SD.h>
#include <string.h>

#include "closed_file_catalog_store.h"
#include "closed_file_id.h"
#include "config.h"
#include "provisioning.h"
#include "storage.h"

namespace {
ClosedFileCatalogStore gIntegrityCatalog;
String gIntegrityCatalogRoot;

void finishIntegritySweep(ProvisioningState &provisioning, bool metadataFault) {
    ClosedFileSweepCheckpoint checkpoint;
    checkpoint.reason = metadataFault ? ClosedFileSweepReason::metadata_fault
                                      : ClosedFileSweepReason::none;
    checkpoint.rowOffset = 0;
    checkpoint.directory = 0;
    checkpoint.ordinal = 0;
    saveClosedFileSweepCheckpoint(provisioning, checkpoint);
}

bool parseAesKey(const String &hex, uint8_t out[ENCRYPTION_KEY_LEN]) {
    if (hex.length() != ENCRYPTION_KEY_LEN * 2) return false;
    const char *digits = "0123456789abcdef";
    for (int i = 0; i < ENCRYPTION_KEY_LEN; ++i) {
        const char hi = tolower(static_cast<unsigned char>(hex[i * 2]));
        const char lo = tolower(static_cast<unsigned char>(hex[i * 2 + 1]));
        const char *h = strchr(digits, hi);
        const char *l = strchr(digits, lo);
        if (!h || !l) return false;
        out[i] = static_cast<uint8_t>(((h - digits) << 4) | (l - digits));
    }
    return true;
}

struct OrphanScanContext {
    ProvisioningState *provisioning = nullptr;
    unsigned long startedAt = 0;
    unsigned long budgetMs = 0;
    uint32_t resumeOrdinal = 0;
    uint32_t ordinal = 0;
    bool stoppedForBudget = false;
    bool failed = false;
};

bool isSealedV3LogPath(const String &path) {
    if (!path.endsWith(".logenc")) return false;
    const int slash = path.lastIndexOf('/');
    const String name = slash >= 0 ? path.substring(static_cast<unsigned int>(slash + 1)) : path;
    if (name.endsWith("-v3.logenc")) return true;
    const int marker = name.indexOf("-v3-c");
    static constexpr int kCollisionPrefixBytes = 5;
    if (marker < 0 || name.length() != static_cast<unsigned int>(marker + kCollisionPrefixBytes + 3 + 7)) return false;
    for (int i = marker + kCollisionPrefixBytes; i < marker + kCollisionPrefixBytes + 3; ++i) {
        if (name.c_str()[i] < '0' || name.c_str()[i] > '9') return false;
    }
    return name.substring(static_cast<unsigned int>(marker + kCollisionPrefixBytes + 3)) == ".logenc";
}

bool registerCarOrphan(const String &path, uint32_t sizeBytes, void *ctxPtr) {
    OrphanScanContext &ctx = *static_cast<OrphanScanContext *>(ctxPtr);
    if (ctx.ordinal < ctx.resumeOrdinal) {
        ++ctx.ordinal;
        return true;
    }
    if ((millis() - ctx.startedAt) >= ctx.budgetMs) {
        ctx.stoppedForBudget = true;
        return false;
    }
    ++ctx.ordinal;
    if (!isSealedV3LogPath(path) || path == getCurrentOpenLogPath()) return true;
    String relative = path;
    if (relative.startsWith("/")) relative = relative.substring(1);
    if (gIntegrityCatalog.hasActiveCanonicalPath(relative.c_str())) return true;
    uint32_t crc = 0;
    uint8_t key[ENCRYPTION_KEY_LEN];
    uint8_t fileId[CLOSED_FILE_ID_BYTES];
    if (!parseAesKey(ctx.provisioning->aesKeyHex, key) ||
        !deriveClosedFileId(key, sizeof(key), relative.c_str(), fileId)) {
        ctx.failed = true;
        return true;
    }
    const bool crcOk = computeClosedFileCrc(path, crc);
    CatalogRow row;
    catalogInitializeRow(row);
    memcpy(row.fileId, fileId, sizeof(row.fileId));
    row.sizeBytes = sizeBytes;
    row.crc32 = crc;
    if (!crcOk) {
        row.espNowState = static_cast<uint8_t>(CatalogEspNowState::integrity_blocked);
    }
    if (!catalogSetText(row.canonicalPath, sizeof(row.canonicalPath), relative.c_str()) ||
        !catalogSetText(row.source, sizeof(row.source), ctx.provisioning->activeDeviceId.c_str()) ||
        !catalogSetText(row.diagnostics, sizeof(row.diagnostics),
                        crcOk ? "sweep orphan rebuilt" : "sweep orphan unreadable") ||
        !gIntegrityCatalog.commitNew(row)) {
        ctx.failed = true;
    }
    return true;
}

void deferOrphanSweep(ProvisioningState &provisioning, const OrphanScanContext &context) {
    ClosedFileSweepCheckpoint checkpoint;
    checkpoint.reason = context.failed ? ClosedFileSweepReason::metadata_fault
                                       : ClosedFileSweepReason::transient_io;
    checkpoint.directory = 1;  // car sealed-log directory
    // A failed candidate may need retrying; restart this (idempotent) pass
    // rather than checkpointing beyond bytes we could not validate.
    checkpoint.ordinal = context.failed ? 0 : context.ordinal;
    saveClosedFileSweepCheckpoint(provisioning, checkpoint);
}
}

bool runClosedFileIntegritySweep(ProvisioningState &provisioning, unsigned long budgetMs) {
    const String root = getClosedFileCatalogRoot();
    if (gIntegrityCatalogRoot != root) {
        if (!gIntegrityCatalog.begin(root)) return false;
        gIntegrityCatalogRoot = root;
    }
    File table = SD.open(gIntegrityCatalog.catalogPath(), FILE_READ);
    if (!table) {
        // A missing table is normal on a fresh card, but an interrupted first
        // registration can still have left a sealed v3 file behind.
        OrphanScanContext orphanContext;
        orphanContext.provisioning = &provisioning;
        orphanContext.startedAt = millis();
        orphanContext.budgetMs = budgetMs;
        ClosedFileSweepCheckpoint checkpoint;
        if (loadClosedFileSweepCheckpoint(provisioning, checkpoint) && checkpoint.directory == 1) {
            orphanContext.resumeOrdinal = checkpoint.ordinal;
        }
        forEachLogFile(registerCarOrphan, nullptr, &orphanContext);
        if (orphanContext.stoppedForBudget || orphanContext.failed) {
            deferOrphanSweep(provisioning, orphanContext);
            provisioning.integritySweepDue = true;
            return false;
        }
        finishIntegritySweep(provisioning, false);
        provisioning.integritySweepDue = false;
        return !provisioning.integritySweepDue;
    }
    uint32_t offset = getClosedFileSweepOffset(provisioning);
    if (offset > table.size() || (offset % sizeof(CatalogRow)) != 0) offset = 0;
    table.seek(offset);
    const unsigned long startedAt = millis();
    // Reserve part of every completed catalogue pass for orphan discovery.
    // Without this, a large table can consume the entire boot allowance and
    // an interrupted first registration is never reached.
    const unsigned long rowBudgetMs = budgetMs > 500 ? budgetMs - 500 : budgetMs;
    bool reachedEof = false;
    bool foundUntrustedMetadata = gIntegrityCatalog.integritySweepRequired();
    while ((millis() - startedAt) < rowBudgetMs) {
        CatalogRow candidate = {};
        if (table.read(reinterpret_cast<uint8_t *>(&candidate), sizeof(candidate)) !=
            static_cast<int>(sizeof(candidate))) {
            reachedEof = true;
            break;
        }
        offset += sizeof(candidate);
        // Fires once per row: the in-memory offset has already advanced past
        // this row, but the NVS bookmark (setClosedFileSweepOffset below)
        // hasn't been written yet — a cut here tests that the saved
        // checkpoint stays at its last-written value (safe: next boot
        // re-scans this row, which is idempotent) rather than something torn.
        BENCH_FAULT_CHECKPOINT("integrity sweep row");
        if (!catalogRowIsValid(candidate)) {
            foundUntrustedMetadata = true;
            continue;
        }
        uint32_t rowIndex = 0;
        memcpy(&rowIndex, candidate.reserved, sizeof(rowIndex));
        CatalogRow latest = {};
        if (!gIntegrityCatalog.loadLatest(rowIndex, latest) ||
            latest.revision != candidate.revision || !latest.active ||
            memchr(latest.canonicalPath, '\0', sizeof(latest.canonicalPath)) == nullptr) {
            continue;
        }
        String path(latest.canonicalPath);
        if (!path.startsWith("/")) path = "/" + path;
        uint32_t actualSize = 0;
        uint32_t actualCrc = 0;
        if (getClosedFileSize(path, actualSize) && computeClosedFileCrc(path, actualCrc) &&
            actualSize == latest.sizeBytes && actualCrc == latest.crc32) continue;
        latest.espNowState = static_cast<uint8_t>(CatalogEspNowState::integrity_blocked);
        ++latest.revision;
        catalogSetText(latest.diagnostics, sizeof(latest.diagnostics), "sweep file mismatch");
        if (!gIntegrityCatalog.commit(rowIndex, latest)) {
            table.close();
            setClosedFileSweepOffset(provisioning, offset - sizeof(candidate));
            return false;
        }
    }
    table.close();
    if (!reachedEof) {
        setClosedFileSweepOffset(provisioning, offset);
        return false;
    }
    setClosedFileSweepOffset(provisioning, 0);
    // Car directory scan is deliberately after valid catalogue rows have
    // stayed serviceable. It discovers only sealed v3 candidates and never
    // treats an active or .done file as an orphan.
    OrphanScanContext orphanContext;
    orphanContext.provisioning = &provisioning;
    orphanContext.startedAt = millis();
    const unsigned long elapsedMs = orphanContext.startedAt - startedAt;
    orphanContext.budgetMs = elapsedMs < budgetMs ? budgetMs - elapsedMs : 0;
    ClosedFileSweepCheckpoint checkpoint;
    if (loadClosedFileSweepCheckpoint(provisioning, checkpoint) && checkpoint.directory == 1) {
        orphanContext.resumeOrdinal = checkpoint.ordinal;
    }
    forEachLogFile(registerCarOrphan, nullptr, &orphanContext);
    if (orphanContext.stoppedForBudget || orphanContext.failed) {
        deferOrphanSweep(provisioning, orphanContext);
        provisioning.integritySweepDue = true;
        return false;
    }
    // Once every recoverable orphan has a trustworthy (or explicitly
    // integrity-blocked) row, publish a clean generation that omits corrupt
    // physical rows. Otherwise one bad sector would retrigger this sweep on
    // every boot forever despite successful repair.
    if (foundUntrustedMetadata && !gIntegrityCatalog.compactIfNeeded()) {
        finishIntegritySweep(provisioning, true);
        provisioning.integritySweepDue = true;
        return false;
    }
    finishIntegritySweep(provisioning, false);
    provisioning.integritySweepDue = false;
    return true;
}
