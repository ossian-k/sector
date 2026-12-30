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
