#pragma once

#include <Arduino.h>
#include <stddef.h>
#include <stdint.h>

#include "closed_file_catalog.h"

// Durable boot-WiFi transaction state.  Only PUT-complete entries live here;
// catalogue state remains the authority for whether the local file is still
// pending.  Two complete snapshots are alternated so a reset while writing
// one always leaves the previous snapshot readable.
class ClosedFileUploadTxnStore {
public:
    static constexpr uint8_t kCapacity = 8;

    bool begin(const String &catalogRoot);
    bool restorePutOk(const CatalogRow &row, String &sessionId,
                      String &commitToken, String &objectKey) const;
    bool rememberPutOk(const CatalogRow &row, const String &sessionId,
                       const String &commitToken, const String &objectKey);
    bool clear(const CatalogRow &row);
    bool pruneToPending(const CatalogRow *const *rows, int count);
    uint8_t count() const;

private:
#pragma pack(push, 1)
    struct Entry {
        uint8_t active;
        uint8_t fileId[16];
        uint32_t sizeBytes;
        uint32_t fileCrc32;
        char sessionId[40];
        char commitToken[40];
        char objectKey[224];
        uint8_t reserved[3];
        uint32_t entryCrc32;
    };

    struct Header {
        uint32_t magic;
        uint8_t schema;
        uint8_t count;
        uint8_t reserved[2];
        uint32_t sequence;
        uint32_t payloadCrc32;
        uint32_t headerCrc32;
    };
#pragma pack(pop)

    static_assert(sizeof(Entry) == 336, "WiFi transaction entry size drifted");
    static_assert(sizeof(Header) == 20, "WiFi transaction header size drifted");

    String root_;
    Entry entries_[kCapacity] = {};
    uint32_t sequence_ = 0;
    uint8_t activeSlot_ = 0;
    bool haveSnapshot_ = false;

    String slotPath(uint8_t slot) const;
    bool validateSlot(uint8_t slot, Header &headerOut) const;
    bool loadSlot(uint8_t slot, const Header &header);
    bool persist();
    int find(const CatalogRow &row) const;
    int findFree() const;
};
