#include "closed_file_catalog.h"

#include <string.h>

uint32_t catalogCrc32(const void *data, size_t length) {
    const uint8_t *p = static_cast<const uint8_t *>(data);
    uint32_t crc = 0xFFFFFFFFUL;
    for (size_t i = 0; i < length; ++i) {
        crc ^= p[i];
        for (uint8_t bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ (0xEDB88320UL & (uint32_t)-(int32_t)(crc & 1));
        }
    }
    return ~crc;
}

void catalogInitializeRow(CatalogRow &row) {
    memset(&row, 0, sizeof(row));
    row.magic = CLOSED_FILE_CATALOG_MAGIC;
    row.schema = CLOSED_FILE_CATALOG_SCHEMA;
    row.active = 1;
    row.wifiState = static_cast<uint8_t>(CatalogWifiState::pending);
    row.espNowState = static_cast<uint8_t>(CatalogEspNowState::pending);
}

void catalogFinalizeRow(CatalogRow &row) {
    row.rowCrc32 = catalogCrc32(&row, offsetof(CatalogRow, rowCrc32));
}

bool catalogRowIsValid(const CatalogRow &row) {
    return row.magic == CLOSED_FILE_CATALOG_MAGIC &&
           row.schema == CLOSED_FILE_CATALOG_SCHEMA &&
           row.rowCrc32 == catalogCrc32(&row, offsetof(CatalogRow, rowCrc32));
}

bool catalogSetText(char *target, size_t capacity, const char *text) {
    if (!target || !text || capacity == 0) return false;
    size_t len = strlen(text);
    if (len >= capacity) return false;
    memset(target, 0, capacity);
    memcpy(target, text, len);
    return true;
}

void catalogInitializeWalCommit(CatalogWalCommit &commit, uint8_t operation,
                                uint32_t targetRow, uint32_t revision,
                                uint32_t operationSequence, const CatalogRow &payload) {
    memset(&commit, 0, sizeof(commit));
    commit.magic = CLOSED_FILE_WAL_MAGIC;
    commit.schema = CLOSED_FILE_CATALOG_SCHEMA;
    commit.operation = operation;
    commit.targetRow = targetRow;
    commit.revision = revision;
    commit.operationSequence = operationSequence;
    commit.payloadCrc32 = catalogCrc32(&payload, sizeof(payload));
    // Written last by the storage layer after the descriptor's preceding
    // bytes are durably flushed. Keeping it calculated here makes that order
    // explicit at the caller and keeps recovery validation simple.
    commit.commitCrc32 = catalogCrc32(&commit, offsetof(CatalogWalCommit, commitCrc32));
}

bool catalogWalCommitIsValid(const CatalogWalCommit &commit, const CatalogRow &payload) {
    return commit.magic == CLOSED_FILE_WAL_MAGIC &&
           commit.schema == CLOSED_FILE_CATALOG_SCHEMA &&
           (commit.operation == 1 || commit.operation == 2) &&
           commit.commitCrc32 == catalogCrc32(&commit, offsetof(CatalogWalCommit, commitCrc32)) &&
           commit.payloadCrc32 == catalogCrc32(&payload, sizeof(payload)) &&
           catalogRowIsValid(payload);
}
