#pragma once

#include <stddef.h>
#include <stdint.h>

// Fixed-row v3 catalogue.  It intentionally contains no Arduino String or
// pointers: a row can be checksummed, copied into a WAL sector, and recovered
// without allocation.  The final CRC covers every preceding byte.
enum class CatalogWifiState : uint8_t {
    pending = 0,
    committed = 1,
};
// On-SD values: do not rename the numbers or reuse them. gateway_stored and
// relay_blocked were written by the ESP-NOW relay (removed 2026-12-30) and can
// still appear on existing cards, where they do not affect Wi-Fi upload.
// integrity_blocked is live: the integrity sweep sets it and uploads honour it.
enum class CatalogEspNowState : uint8_t { pending = 0, gateway_stored = 1, relay_blocked = 2, integrity_blocked = 3 };

constexpr uint32_t CLOSED_FILE_CATALOG_MAGIC = 0x33435453UL; // "STC3"
constexpr uint8_t CLOSED_FILE_CATALOG_SCHEMA = 3;

#pragma pack(push, 1)
struct CatalogRow {
    uint32_t magic;
    uint8_t schema;
    uint8_t active;                 // 0=tombstone, 1=active
    uint8_t wifiState;
    uint8_t espNowState;
    uint32_t revision;
    uint8_t fileId[16];
    uint32_t sizeBytes;
    uint32_t crc32;
    uint32_t bootId;
    uint32_t firstSeq;
    uint32_t lastSeq;
    int64_t firstTsMs;
    int64_t lastTsMs;
    uint32_t recordCount;
    char canonicalPath[192];
    char source[64];
    char diagnostics[128];
    uint8_t reserved[56];
    uint32_t rowCrc32;
};
#pragma pack(pop)

static_assert(sizeof(CatalogRow) == 512, "catalogue rows must be one fixed 512-byte record");
static_assert(offsetof(CatalogRow, rowCrc32) == 508, "catalogue CRC must terminate the row");

uint32_t catalogCrc32(const void *data, size_t length);
void catalogInitializeRow(CatalogRow &row);
void catalogFinalizeRow(CatalogRow &row);
bool catalogRowIsValid(const CatalogRow &row);
bool catalogSetText(char *target, size_t capacity, const char *text);

// The second 1 KiB WAL sector contains only this commit descriptor.  Its
// commit CRC is written last; a torn descriptor is therefore ignored and the
// first sector's full row is never applied speculatively.
#pragma pack(push, 1)
struct CatalogWalCommit {
    uint32_t magic;
    uint8_t schema;
    uint8_t operation;              // 1=upsert, 2=tombstone
    uint16_t reserved0;
    uint32_t targetRow;
    uint32_t revision;
    uint32_t operationSequence;
    uint32_t payloadCrc32;
    uint8_t reserved[36];
    uint32_t commitCrc32;
};
#pragma pack(pop)

constexpr uint32_t CLOSED_FILE_WAL_MAGIC = 0x334C5753UL; // "SWL3"
static_assert(sizeof(CatalogWalCommit) == 64, "WAL descriptors must remain fixed-size");
static_assert(offsetof(CatalogWalCommit, commitCrc32) == 60, "commit CRC must be final");

void catalogInitializeWalCommit(CatalogWalCommit &commit, uint8_t operation,
                                uint32_t targetRow, uint32_t revision,
                                uint32_t operationSequence, const CatalogRow &payload);
bool catalogWalCommitIsValid(const CatalogWalCommit &commit, const CatalogRow &payload);
