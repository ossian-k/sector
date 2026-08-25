#pragma once
#include "closed_file_catalog_store.h"
class ClosedFileWifiQueue {
public:
    bool begin(const String &root);
    int loadPending(CatalogRow *out, int capacity) const;
    bool loadNextPending(CatalogRow &out, const CatalogRow *after = nullptr) const;
    bool markCommitted(CatalogRow row);
    bool recordIdentityConflict(CatalogRow row, const char *reason);
    ClosedFileCatalogStore &catalog() { return catalog_; }
private:
    ClosedFileCatalogStore catalog_;
};

// Read-only "is there any Wi-Fi upload work at all?" question, answered
// through the same selector loadNextPending uses so the two cannot drift.
//
// Deliberately a free function rather than a method: ClosedFileWifiQueue's
// begin() performs rename completion and catalogue tombstoning, and that must
// stay owned by an actual sync pass rather than firing as a side effect of
// asking a question.
//
// Fails open (returns true) when the catalogue cannot be read. Probing
// needlessly costs one deaf window; answering "nothing to do" on a transient
// SD fault would stop uploads indefinitely, which is much worse.
bool closedFileWifiQueueHasPending(const String &root);
