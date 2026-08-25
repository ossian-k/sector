#include "closed_file_catalog_store.h"

#include <SD.h>
#include <string.h>

namespace {
constexpr size_t kWalSlotBytes = 1024;
constexpr size_t kWalPrefixBytes = sizeof(CatalogRow) + offsetof(CatalogWalCommit, commitCrc32);
constexpr size_t kWalCommitOffset = kWalSlotBytes - sizeof(uint32_t);
static_assert(kWalPrefixBytes <= kWalCommitOffset, "WAL slot must reserve a final commit CRC");
// Tombstones needed before a boot-time compaction is worth republishing the
// generation. This is not really a storage-size decision -- 512 bytes a row
// means even 256 dead rows is only 128 KB. It is a *loop-time* decision:
// loadOldestPending is a min-search with no early exit, so every pending walk
// reads every slot in the file, tombstones included, and espnowSync::tick()
// runs one such walk whenever it has no row in flight. A catalogue left to
// grow makes that walk longer than the 100 ms loop budget, and the walk has no
// internal deadline to stop it overrunning.
//
// 64 keeps the worst-case walk near ~45 ms, comfortably inside the budget
// alongside the ~17 ms the rest of the loop needs. At 15-minute rotation
// (CLOSED_FILE_ROTATE_MAX_AGE_MS) that is roughly one compaction per 16 hours
// of logging -- rare, and each one is cheaper than the 256-row compactions it
// replaces. It was 256, which a multi-day trip could sit just under
// indefinitely: 224 dead rows never triggered it and made every idle walk
// ~116 ms.
constexpr uint32_t kCompactionTombstoneThreshold = 64;
constexpr uint32_t kGenerationMagic = 0x33475443UL;  // CTG3
constexpr uint16_t kGenerationVersion = 1;
#pragma pack(push, 1)
struct CatalogGenerationRecord {
    uint32_t magic;
    uint16_t version;
    uint8_t secondary;
    uint8_t reserved;
    uint32_t sequence;
    uint8_t padding[48];
    uint32_t crc32;
};
#pragma pack(pop)
static_assert(sizeof(CatalogGenerationRecord) == 64, "catalogue generation record must be fixed");

bool writeExact(File &file, const void *data, size_t bytes) {
    return file.write(static_cast<const uint8_t *>(data), bytes) == bytes;
}
bool readExact(File &file, void *data, size_t bytes) {
    return file.read(static_cast<uint8_t *>(data), bytes) == (int)bytes;
}
bool rowIsErased(const CatalogRow &row) {
    const uint8_t *bytes = reinterpret_cast<const uint8_t *>(&row);
    bool allZero = true, allOnes = true;
    for (size_t i = 0; i < sizeof(row); ++i) {
        allZero = allZero && bytes[i] == 0;
        allOnes = allOnes && bytes[i] == 0xFF;
    }
    return allZero || allOnes;
}

bool openTableForUpdate(const String &path, File &table) {
    table = SD.open(path, "r+");
    if (table) return true;
    // Never turn a transient update-open failure into a truncation of the
    // authoritative table. FILE_WRITE is only valid for first creation.
    if (SD.exists(path.c_str())) return false;
    table = SD.open(path, FILE_WRITE);
    return static_cast<bool>(table);
}
bool generationRecordIsValid(const CatalogGenerationRecord &record) {
    return record.magic == kGenerationMagic && record.version == kGenerationVersion &&
           record.secondary <= 1 &&
           record.crc32 == catalogCrc32(&record, offsetof(CatalogGenerationRecord, crc32));
}

uint32_t rowIndexOf(const CatalogRow &row) {
    uint32_t index = 0;
    memcpy(&index, row.reserved, sizeof(index));
    return index;
}

bool rowOrderLess(const CatalogRow &a, const CatalogRow &b) {
    if (a.bootId != b.bootId) return a.bootId < b.bootId;
    if (a.firstSeq != b.firstSeq) return a.firstSeq < b.firstSeq;
    return rowIndexOf(a) < rowIndexOf(b);
}
}

bool ClosedFileCatalogStore::begin(const String &root) {
    root_ = root;
    nextSequence_ = 1;
    nextRowIndex_ = 0;
    generationSequence_ = 0;
    secondaryGeneration_ = false;
    integritySweepRequired_ = false;
    if (root_.length() == 0 || (!SD.exists(root_.c_str()) && !SD.mkdir(root_.c_str()))) {
        Serial.printf("ClosedFileCatalogStore::begin: root unavailable (\"%s\")\n", root_.c_str());
        return false;
    }
    // Two independently CRC-protected selector records make publication of a
    // rebuilt generation atomic: a reset before this write leaves the old
    // table selected; a reset after it selects a completely flushed table.
    for (uint8_t slot = 0; slot < 2; ++slot) {
        File selector = SD.open(generationMetadataPath(slot), FILE_READ);
        if (!selector) continue;
        CatalogGenerationRecord record = {};
        const bool valid = selector.size() == sizeof(record) && readExact(selector, &record, sizeof(record)) &&
                           generationRecordIsValid(record);
        selector.close();
        // A/B selector slots are fallbacks for one another. A torn inactive
        // slot is expected after reset and is not evidence that table rows
        // are untrusted; the newest valid slot remains authoritative.
        if (!valid) continue;
        if (record.sequence >= generationSequence_) {
            generationSequence_ = record.sequence;
            secondaryGeneration_ = record.secondary != 0;
        }
    }
    // A valid commit record is the write-ahead authority. If reset interrupted
    // updating its row, replay it below. A torn slot has no final commit CRC
    // and is simply an operation that never became authoritative.
    CatalogRow walRows[2] = {};
    CatalogWalCommit walCommits[2] = {};
    bool validWal[2] = {};
    for (uint8_t slot = 0; slot < 2; ++slot) {
        File f = SD.open(walPath(slot), FILE_READ);
        if (!f) continue;
        if (f.size() != kWalSlotBytes) {
            f.close();
            continue;
        }
        uint32_t finalCrc = 0;
        const bool prefixOk = readExact(f, &walRows[slot], sizeof(CatalogRow)) &&
                              readExact(f, &walCommits[slot], offsetof(CatalogWalCommit, commitCrc32));
        f.seek(kWalCommitOffset);
        if (prefixOk && readExact(f, &finalCrc, sizeof(finalCrc))) {
            walCommits[slot].commitCrc32 = finalCrc;
            if (catalogWalCommitIsValid(walCommits[slot], walRows[slot])) {
                validWal[slot] = true;
                if (walCommits[slot].operationSequence >= nextSequence_) {
                    nextSequence_ = walCommits[slot].operationSequence + 1;
                }
            }
            // A torn WAL without its final commit CRC is an uncommitted
            // operation. The selected table remains authoritative.
        }
        f.close();
    }
    File table = SD.open(catalogPath(), FILE_READ);
    CatalogRow historical;
    uint32_t physicalIndex = 0;
    while (table && readExact(table, &historical, sizeof(historical))) {
        const uint32_t index = rowIndexOf(historical);
        if (rowIsErased(historical)) { ++physicalIndex; continue; }
        if (!catalogRowIsValid(historical)) {
            integritySweepRequired_ = true;
            ++physicalIndex;
            continue;
        }
        if (index != physicalIndex) integritySweepRequired_ = true;
        if (index >= nextRowIndex_) nextRowIndex_ = index + 1;
        ++physicalIndex;
    }
    if (table && (table.size() % sizeof(CatalogRow)) != 0) integritySweepRequired_ = true;
    if (table) table.close();

    // Replay any durable WAL whose sector update did not reach the catalogue.
    // Replaying an already-applied revision is harmlessly skipped, keeping
    // boot recovery idempotent across repeated resets.
    for (uint8_t slot = 0; slot < 2; ++slot) {
        if (!validWal[slot]) continue;
        CatalogRow latest;
        const uint32_t index = walCommits[slot].targetRow;
        if (loadLatest(index, latest) && latest.revision >= walRows[slot].revision) continue;
        File replay;
        if (!openTableForUpdate(catalogPath(), replay)) {
            Serial.printf("ClosedFileCatalogStore::begin: WAL replay open failed (%s)\n", catalogPath().c_str());
            return false;
        }
        replay.seek(index * sizeof(CatalogRow));
        if (!writeExact(replay, &walRows[slot], sizeof(CatalogRow))) {
            Serial.println("ClosedFileCatalogStore::begin: WAL replay write failed");
            if (replay) replay.close();
            return false;
        }
        replay.flush();
        replay.close();
        if (index >= nextRowIndex_) nextRowIndex_ = index + 1;
    }
    return true;
}

String ClosedFileCatalogStore::catalogPathForGeneration(bool secondary) const {
    return root_ + (secondary ? "/catalog-v3.rows.b" : "/catalog-v3.rows");
}
String ClosedFileCatalogStore::catalogPath() const { return catalogPathForGeneration(secondaryGeneration_); }
String ClosedFileCatalogStore::walPath(uint8_t slot) const { return root_ + "/catalog-v3.wal" + String(slot); }
String ClosedFileCatalogStore::generationMetadataPath(uint8_t slot) const {
    return root_ + "/catalog-v3.gen" + String(slot & 1U);
}

bool ClosedFileCatalogStore::writeGenerationMetadata(bool secondary) {
    CatalogGenerationRecord record = {};
    record.magic = kGenerationMagic;
    record.version = kGenerationVersion;
    record.secondary = secondary ? 1 : 0;
    record.sequence = generationSequence_ + 1;
    record.crc32 = catalogCrc32(&record, offsetof(CatalogGenerationRecord, crc32));
    const String path = generationMetadataPath(static_cast<uint8_t>(record.sequence & 1U));
    SD.remove(path.c_str());
    File selector = SD.open(path, FILE_WRITE);
    if (!selector) return false;
    const bool ok = writeExact(selector, &record, sizeof(record));
    selector.flush();
    selector.close();
    if (!ok) return false;
    generationSequence_ = record.sequence;
    secondaryGeneration_ = secondary;
    return true;
}

bool ClosedFileCatalogStore::commit(uint32_t rowIndex, CatalogRow row) {
    if (root_.length() == 0) return false;
    memcpy(row.reserved, &rowIndex, sizeof(rowIndex));
    catalogFinalizeRow(row);
    CatalogWalCommit descriptor;
    catalogInitializeWalCommit(descriptor, row.active ? 1 : 2, rowIndex, row.revision, nextSequence_, row);
    const uint8_t slot = (uint8_t)(nextSequence_ & 1U);
    const String walTarget = walPath(slot);
    // This slot is inactive: the other A/B slot still contains the previous
    // complete operation and the selected table already contains it. Removing
    // before rewriting guarantees a fixed 1 KiB slot even on FS variants
    // where FILE_WRITE is implemented as append. A reset before the new final
    // CRC therefore falls back to the other slot/table; after it, replay uses
    // this complete payload.
    if (SD.exists(walTarget.c_str()) && !SD.remove(walTarget.c_str())) return false;
    File wal = SD.open(walTarget, FILE_WRITE);
    if (!wal) return false;

    // Commit CRC is physically the final four bytes of the 1 KiB slot. A
    // reset during payload/prefix/padding leaves a non-valid slot; only the
    // final write makes the descriptor eligible for replay.
    uint8_t zeros[kWalCommitOffset - kWalPrefixBytes] = {};
    const uint32_t finalCrc = descriptor.commitCrc32;
    const bool walOk = writeExact(wal, &row, sizeof(row)) &&
                       writeExact(wal, &descriptor, offsetof(CatalogWalCommit, commitCrc32)) &&
                       writeExact(wal, zeros, sizeof(zeros));
    wal.flush();
    const bool commitOk = walOk && writeExact(wal, &finalCrc, sizeof(finalCrc));
    wal.flush();
    wal.close();
    if (!commitOk) return false;

    // The WAL makes an in-place sector update recoverable: a reset before its
    // final CRC leaves the old row authoritative; a reset after it lets begin
    // replay the complete payload. Keeping exactly one current sector per
    // file is what makes catalogue reads O(n), independent of state history.
    File table;
    if (!openTableForUpdate(catalogPath(), table)) return false;
    table.seek(rowIndex * sizeof(CatalogRow));
    const bool tableOk = writeExact(table, &row, sizeof(row));
    table.flush();
    table.close();
    if (tableOk) {
        ++nextSequence_;
        if (rowIndex >= nextRowIndex_) nextRowIndex_ = rowIndex + 1;
    }
    return tableOk;
}

bool ClosedFileCatalogStore::commitNew(CatalogRow row) {
    uint32_t rowIndex = nextRowIndex_;
    File table = SD.open(catalogPath(), FILE_READ);
    CatalogRow existing = {};
    uint32_t ordinal = 0;
    while (table && readExact(table, &existing, sizeof(existing))) {
        if (rowIsErased(existing) || (catalogRowIsValid(existing) && !existing.active)) {
            rowIndex = ordinal;
            if (catalogRowIsValid(existing) && row.revision <= existing.revision) {
                row.revision = existing.revision + 1;
            }
            break;
        }
        ++ordinal;
    }
    if (table) table.close();
    return commit(rowIndex, row);
}

bool ClosedFileCatalogStore::loadLatest(uint32_t rowIndex, CatalogRow &out) const {
    File table = SD.open(catalogPath(), FILE_READ);
    if (!table) return false;
    table.seek(rowIndex * sizeof(CatalogRow));
    CatalogRow candidate = {};
    const bool found = readExact(table, &candidate, sizeof(candidate)) &&
                       catalogRowIsValid(candidate) && rowIndexOf(candidate) == rowIndex;
    if (found) out = candidate;
    table.close();
    return found;
}

int ClosedFileCatalogStore::loadActive(CatalogRow *out, int capacity) const {
    if (!out || capacity <= 0) return 0;
    int count = 0;
    File table = SD.open(catalogPath(), FILE_READ);
    if (!table) return 0;
    CatalogRow candidate;
    while (readExact(table, &candidate, sizeof(candidate))) {
        if (!catalogRowIsValid(candidate)) continue;
        if (candidate.active && count < capacity) out[count++] = candidate;
    }
    table.close();
    return count;
}

// Diagnostic counter for states that permanently withhold a file from every
// delivery route. Walks the same current-state rows loadActive does rather
// than materialising them, so a boot-time report costs one pass and no RAM.
int ClosedFileCatalogStore::countActiveEspNowState(CatalogEspNowState state) const {
    File table = SD.open(catalogPath(), FILE_READ);
    if (!table) return 0;
    int count = 0;
    CatalogRow candidate = {};
    while (readExact(table, &candidate, sizeof(candidate))) {
        if (!catalogRowIsValid(candidate)) continue;
        if (candidate.active && candidate.espNowState == static_cast<uint8_t>(state)) ++count;
    }
    table.close();
    return count;
}

bool ClosedFileCatalogStore::loadOldestPending(PendingRoute route, CatalogRow &out,
                                               const CatalogRow *after) const {
    File table = SD.open(catalogPath(), FILE_READ);
    if (!table) return false;

    bool found = false;
    uint32_t scanned = 0;
    CatalogRow candidate = {};
    while (readExact(table, &candidate, sizeof(candidate))) {
        ++scanned;
        if (!catalogRowIsValid(candidate)) continue;
        if (!candidate.active) continue;
        // integrity_blocked is a file-level fact, not a route-level one: the
        // boot sweep's independent CRC recompute proved the on-SD bytes no
        // longer match the catalogued metadata. Both selectors must honour it
        // or Wi-Fi happily PUTs those bytes under stale size/crc32 metadata.
        // One flag read by both routes is why there is no parallel
        // CatalogWifiState::blocked value: two independently-set "blocked"
        // enums for a single underlying truth would need every blocking site
        // to remember to write both, and drift is inevitable.
        //
        // relay_blocked is deliberately NOT treated the same way. That is a
        // route-specific delivery-proof failure (see espnow_sync.cpp), not
        // evidence the bytes are corrupt, so it must stay ESP-NOW-only.
        const bool integrityBlocked = candidate.espNowState ==
            static_cast<uint8_t>(CatalogEspNowState::integrity_blocked);
        // A zero-length sealed log holds no IV, no records and no HMAC, so
        // there is nothing to deliver by either route. Offering one wastes a
        // whole sync cycle every boot for ever: the Worker drops any offer
        // with a falsy size_bytes before assigning an upload, so no route can
        // ever retire the row by delivering it.
        const bool empty = candidate.sizeBytes == 0;
        const bool pending = route == PendingRoute::wifi
            ? candidate.wifiState == static_cast<uint8_t>(CatalogWifiState::pending) &&
              !integrityBlocked && !empty
            : candidate.espNowState == static_cast<uint8_t>(CatalogEspNowState::pending) && !empty;
        if (!pending) continue;
        if (after && !rowOrderLess(*after, candidate)) continue;
        if (!found || rowOrderLess(candidate, out)) {
            out = candidate;
            found = true;
        }
    }
    lastScanRows_ = scanned;
    table.close();
    return found;
}

bool ClosedFileCatalogStore::loadOldestWifiState(CatalogWifiState state, CatalogRow &out,
                                                 const CatalogRow *after) const {
    File table = SD.open(catalogPath(), FILE_READ);
    if (!table) return false;
    bool found = false;
    CatalogRow candidate = {};
    while (readExact(table, &candidate, sizeof(candidate))) {
        if (!catalogRowIsValid(candidate) || !candidate.active ||
            candidate.wifiState != static_cast<uint8_t>(state)) continue;
        if (after && !rowOrderLess(*after, candidate)) continue;
        if (!found || rowOrderLess(candidate, out)) {
            out = candidate;
            found = true;
        }
    }
    table.close();
    return found;
}

bool ClosedFileCatalogStore::hasActiveCanonicalPath(const char *canonicalPath) const {
    if (!canonicalPath || canonicalPath[0] == '\0') return false;
    File table = SD.open(catalogPath(), FILE_READ);
    if (!table) return false;
    CatalogRow candidate;
    while (readExact(table, &candidate, sizeof(candidate))) {
        if (!catalogRowIsValid(candidate) || !candidate.active ||
            memchr(candidate.canonicalPath, '\0', sizeof(candidate.canonicalPath)) == nullptr) continue;
        if (strcmp(candidate.canonicalPath, canonicalPath) != 0) continue;
        table.close();
        return true;
    }
    table.close();
    return false;
}

bool ClosedFileCatalogStore::compactIfNeeded() {
    if (root_.length() == 0) return false;
    File table = SD.open(catalogPath(), FILE_READ);
    if (!table) return true;  // A fresh catalogue has nothing to compact.

    uint32_t latestRows = 0;
    uint32_t tombstones = 0;
    bool needsIntegrityRepair = false;
    CatalogRow candidate = {};
    while (readExact(table, &candidate, sizeof(candidate))) {
        if (!catalogRowIsValid(candidate)) {
            needsIntegrityRepair = true;
            continue;
        }
        ++latestRows;
        if (!candidate.active) ++tombstones;
    }
    const bool malformed = table.size() % sizeof(CatalogRow) != 0;
    table.close();
    if (malformed) {
        needsIntegrityRepair = true;
    }
    if (!needsIntegrityRepair &&
        (tombstones < kCompactionTombstoneThreshold || tombstones * 2 < latestRows)) return true;

    const bool targetSecondary = !secondaryGeneration_;
    const String targetPath = catalogPathForGeneration(targetSecondary);
    // The inactive generation is expendable until its selector is published.
    // Any failure below therefore leaves the selected generation intact.
    SD.remove(targetPath.c_str());
    File rebuilt = SD.open(targetPath, FILE_WRITE);
    File source = SD.open(catalogPath(), FILE_READ);
    if (!rebuilt || !source) {
        if (rebuilt) rebuilt.close();
        if (source) source.close();
        return false;
    }
    bool ok = true;
    uint32_t rebuiltIndex = 0;
    while (ok && readExact(source, &candidate, sizeof(candidate))) {
        if (!catalogRowIsValid(candidate) || !candidate.active) continue;
        memcpy(candidate.reserved, &rebuiltIndex, sizeof(rebuiltIndex));
        catalogFinalizeRow(candidate);
        ok = writeExact(rebuilt, &candidate, sizeof(candidate));
        if (ok) ++rebuiltIndex;
    }
    rebuilt.flush();
    source.close();
    rebuilt.close();
    if (!ok) return false;
    // The rebuilt generation already contains every current row. Keeping a WAL
    // entry for a tombstone that compaction intentionally omitted would make
    // the next boot replay that stale tombstone into the new generation.
    // Clearing is safe before publication: the still-selected old generation
    // already contains all WAL-appended rows.
    for (uint8_t slot = 0; slot < 2; ++slot) {
        const String wal = walPath(slot);
        if (SD.exists(wal.c_str()) && !SD.remove(wal.c_str())) return false;
    }
    if (!writeGenerationMetadata(targetSecondary)) return false;
    nextRowIndex_ = rebuiltIndex;
    integritySweepRequired_ = false;
    return true;
}
