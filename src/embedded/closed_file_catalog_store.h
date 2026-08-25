#pragma once

#include <Arduino.h>

#include "closed_file_catalog.h"

// A fixed-row current-state catalogue backed by two alternating WAL slots.
// Each file owns exactly one 512-byte table sector; WAL replay makes its
// in-place updates power-loss safe. Selection therefore walks compact current
// state once and never scans either append history or the log directory.
class ClosedFileCatalogStore {
public:
    enum class PendingRoute : uint8_t { wifi, esp_now };

    bool begin(const String &root);
    bool commit(uint32_t rowIndex, CatalogRow row);
    bool commitNew(CatalogRow row);
    bool loadLatest(uint32_t rowIndex, CatalogRow &out) const;
    int loadActive(CatalogRow *out, int capacity) const;
    // Number of active rows currently parked in one espNowState. Exists for
    // integrity_blocked/relay_blocked reporting: those states withhold a file
    // from delivery permanently and are otherwise invisible to an operator.
    int countActiveEspNowState(CatalogEspNowState state) const;
    // Row slots read during the most recent loadOldestPending walk. That walk
    // is a min-search with no early exit, so its cost is O(total slots) --
    // tombstones and invalid rows included -- and is independent of how many
    // rows are actually pending. Recorded here rather than measured separately
    // so callers on the 10 Hz path can report the real driver of their scan
    // cost without paying for a second pass.
    uint32_t lastScanRows() const { return lastScanRows_; }
    // Finds the globally oldest pending latest-state row without first
    // materialising the catalogue in RAM. `after` is an exclusive ordering
    // cursor, allowing callers to build a small page directly in their own
    // destination storage. The reverse pass treats the first occurrence of
    // each row index as authoritative, so tombstones and state revisions are
    // resolved before a candidate can be returned.
    bool loadOldestPending(PendingRoute route, CatalogRow &out,
                           const CatalogRow *after = nullptr) const;
    bool loadOldestWifiState(CatalogWifiState state, CatalogRow &out,
                             const CatalogRow *after = nullptr) const;
    bool hasActiveCanonicalPath(const char *canonicalPath) const;
    // At boot, replace a sufficiently dead append-only generation with the
    // newest active rows in the inactive generation, then atomically publish
    // that generation. A no-op is reported as success.
    bool compactIfNeeded();
    // Set when a table row or WAL slot is malformed. Callers must exclude
    // untrusted rows and schedule the bounded integrity sweep before relying
    // on directory-derived recovery data.
    bool integritySweepRequired() const { return integritySweepRequired_; }
    String catalogPath() const;
    String walPath(uint8_t slot) const;

private:
    String root_;
    uint32_t nextSequence_ = 1;
    uint32_t nextRowIndex_ = 0;
    uint32_t generationSequence_ = 0;
    bool secondaryGeneration_ = false;
    bool integritySweepRequired_ = false;
    mutable uint32_t lastScanRows_ = 0;
    String catalogPathForGeneration(bool secondary) const;
    String generationMetadataPath(uint8_t slot) const;
    bool writeGenerationMetadata(bool secondary);
};
