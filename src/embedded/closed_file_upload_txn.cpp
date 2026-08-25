#include "closed_file_upload_txn.h"

#include <SD.h>
#include <string.h>

namespace {
constexpr uint32_t kSnapshotMagic = 0x33585457UL;  // WTX3
constexpr uint8_t kSnapshotSchema = 1;

uint32_t crcUpdate(uint32_t crc, const uint8_t *data, size_t length) {
    for (size_t i = 0; i < length; ++i) {
        crc ^= data[i];
        for (uint8_t bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ ((crc & 1U) ? 0xEDB88320UL : 0U);
        }
    }
    return crc;
}

uint32_t crc32(const void *data, size_t length) {
    return crcUpdate(0xFFFFFFFFUL, static_cast<const uint8_t *>(data), length) ^ 0xFFFFFFFFUL;
}

bool writeExact(File &file, const void *data, size_t length) {
    return file.write(static_cast<const uint8_t *>(data), length) == length;
}

bool readExact(File &file, void *data, size_t length) {
    return file.read(static_cast<uint8_t *>(data), length) == static_cast<int>(length);
}

bool setText(char *target, size_t capacity, const String &value) {
    if (capacity == 0 || value.length() >= capacity) return false;
    memset(target, 0, capacity);
    memcpy(target, value.c_str(), value.length());
    return true;
}

bool newerSequence(uint32_t candidate, uint32_t current) {
    return static_cast<int32_t>(candidate - current) > 0;
}
}  // namespace

String ClosedFileUploadTxnStore::slotPath(uint8_t slot) const {
    return root_ + "/wifi-v3.txn" + String(slot & 1U);
}

bool ClosedFileUploadTxnStore::validateSlot(uint8_t slot, Header &headerOut) const {
    File file = SD.open(slotPath(slot), FILE_READ);
    if (!file) return false;
    const size_t expected = sizeof(Header) + sizeof(entries_);
    if (file.size() != expected || !readExact(file, &headerOut, sizeof(headerOut))) {
        file.close();
        return false;
    }
    const uint32_t expectedHeaderCrc = crc32(&headerOut, offsetof(Header, headerCrc32));
    if (headerOut.magic != kSnapshotMagic || headerOut.schema != kSnapshotSchema ||
        headerOut.count > kCapacity || headerOut.headerCrc32 != expectedHeaderCrc) {
        file.close();
        return false;
    }
    uint8_t buffer[256];
    size_t remaining = sizeof(entries_);
    uint32_t payloadCrc = 0xFFFFFFFFUL;
    while (remaining > 0) {
        const size_t wanted = remaining < sizeof(buffer) ? remaining : sizeof(buffer);
        if (!readExact(file, buffer, wanted)) {
            file.close();
            return false;
        }
        payloadCrc = crcUpdate(payloadCrc, buffer, wanted);
        remaining -= wanted;
    }
    file.close();
    return (payloadCrc ^ 0xFFFFFFFFUL) == headerOut.payloadCrc32;
}

bool ClosedFileUploadTxnStore::loadSlot(uint8_t slot, const Header &header) {
    File file = SD.open(slotPath(slot), FILE_READ);
    if (!file) return false;
    file.seek(sizeof(Header));
    if (!readExact(file, entries_, sizeof(entries_))) {
        if (file) file.close();
        return false;
    }
    file.close();
    uint8_t activeCount = 0;
    for (Entry &entry : entries_) {
        if (!entry.active) continue;
        if (entry.entryCrc32 != crc32(&entry, offsetof(Entry, entryCrc32)) ||
            memchr(entry.sessionId, '\0', sizeof(entry.sessionId)) == nullptr ||
            memchr(entry.commitToken, '\0', sizeof(entry.commitToken)) == nullptr ||
            memchr(entry.objectKey, '\0', sizeof(entry.objectKey)) == nullptr) {
            memset(entries_, 0, sizeof(entries_));
            return false;
        }
        ++activeCount;
    }
    if (activeCount != header.count) {
        memset(entries_, 0, sizeof(entries_));
        return false;
    }
    sequence_ = header.sequence;
    activeSlot_ = slot;
    haveSnapshot_ = true;
    return true;
}

bool ClosedFileUploadTxnStore::begin(const String &catalogRoot) {
    root_ = catalogRoot;
    memset(entries_, 0, sizeof(entries_));
    sequence_ = 0;
    activeSlot_ = 0;
    haveSnapshot_ = false;
    if (root_.length() == 0) return false;

    Header headers[2] = {};
    const bool validA = validateSlot(0, headers[0]);
    const bool validB = validateSlot(1, headers[1]);
    if (!validA && !validB) return true;
    const uint8_t selected = (!validB || (validA && !newerSequence(headers[1].sequence, headers[0].sequence))) ? 0 : 1;
    return loadSlot(selected, headers[selected]);
}

int ClosedFileUploadTxnStore::find(const CatalogRow &row) const {
    for (uint8_t i = 0; i < kCapacity; ++i) {
        const Entry &entry = entries_[i];
        if (entry.active && entry.sizeBytes == row.sizeBytes && entry.fileCrc32 == row.crc32 &&
            memcmp(entry.fileId, row.fileId, sizeof(entry.fileId)) == 0) return i;
    }
    return -1;
}

int ClosedFileUploadTxnStore::findFree() const {
    for (uint8_t i = 0; i < kCapacity; ++i) if (!entries_[i].active) return i;
    return -1;
}

bool ClosedFileUploadTxnStore::persist() {
    Header header = {};
    header.magic = kSnapshotMagic;
    header.schema = kSnapshotSchema;
    for (const Entry &entry : entries_) if (entry.active) ++header.count;
    header.sequence = sequence_ + 1;
    header.payloadCrc32 = crc32(entries_, sizeof(entries_));
    header.headerCrc32 = crc32(&header, offsetof(Header, headerCrc32));
    const uint8_t target = haveSnapshot_ ? static_cast<uint8_t>(activeSlot_ ^ 1U)
                                         : static_cast<uint8_t>(header.sequence & 1U);
    const String path = slotPath(target);
    SD.remove(path.c_str());
    File file = SD.open(path, FILE_WRITE);
    if (!file) return false;
    const bool ok = writeExact(file, &header, sizeof(header)) &&
                    writeExact(file, entries_, sizeof(entries_));
    file.flush();
    file.close();
    Header verified = {};
    if (!ok || !validateSlot(target, verified) || verified.sequence != header.sequence) return false;
    sequence_ = header.sequence;
    activeSlot_ = target;
    haveSnapshot_ = true;
    return true;
}

bool ClosedFileUploadTxnStore::restorePutOk(const CatalogRow &row, String &sessionId,
                                             String &commitToken, String &objectKey) const {
    const int index = find(row);
    if (index < 0) return false;
    const Entry &entry = entries_[index];
    sessionId = String(entry.sessionId);
    commitToken = String(entry.commitToken);
    objectKey = String(entry.objectKey);
    return sessionId.length() > 0 && commitToken.length() > 0 && objectKey.length() > 0;
}

bool ClosedFileUploadTxnStore::rememberPutOk(const CatalogRow &row, const String &sessionId,
                                              const String &commitToken, const String &objectKey) {
    int index = find(row);
    if (index < 0) index = findFree();
    if (index < 0) return false;
    Entry previous = entries_[index];
    Entry &entry = entries_[index];
    memset(&entry, 0, sizeof(entry));
    entry.active = 1;
    memcpy(entry.fileId, row.fileId, sizeof(entry.fileId));
    entry.sizeBytes = row.sizeBytes;
    entry.fileCrc32 = row.crc32;
    if (!setText(entry.sessionId, sizeof(entry.sessionId), sessionId) ||
        !setText(entry.commitToken, sizeof(entry.commitToken), commitToken) ||
        !setText(entry.objectKey, sizeof(entry.objectKey), objectKey)) {
        entry = previous;
        return false;
    }
    entry.entryCrc32 = crc32(&entry, offsetof(Entry, entryCrc32));
    if (persist()) return true;
    entry = previous;
    return false;
}

bool ClosedFileUploadTxnStore::clear(const CatalogRow &row) {
    const int index = find(row);
    if (index < 0) return true;
    const Entry previous = entries_[index];
    memset(&entries_[index], 0, sizeof(entries_[index]));
    if (persist()) return true;
    entries_[index] = previous;
    return false;
}

bool ClosedFileUploadTxnStore::pruneToPending(const CatalogRow *const *rows, int countRows) {
    bool changed = false;
    for (Entry &entry : entries_) {
        if (!entry.active) continue;
        bool keep = false;
        for (int i = 0; rows && i < countRows; ++i) {
            if (rows[i] && rows[i]->wifiState == static_cast<uint8_t>(CatalogWifiState::pending) &&
                rows[i]->sizeBytes == entry.sizeBytes && rows[i]->crc32 == entry.fileCrc32 &&
                memcmp(rows[i]->fileId, entry.fileId, sizeof(entry.fileId)) == 0) {
                keep = true;
                break;
            }
        }
        if (!keep) {
            memset(&entry, 0, sizeof(entry));
            changed = true;
        }
    }
    if (!changed || persist()) return true;
    // persist() writes only the inactive A/B slot. Reload the still-selected
    // prior snapshot instead of keeping another 2.7 KiB copy on the 16 KiB
    // Arduino loop stack.
    Header previous = {};
    if (haveSnapshot_ && validateSlot(activeSlot_, previous)) {
        loadSlot(activeSlot_, previous);
    } else {
        memset(entries_, 0, sizeof(entries_));
    }
    return false;
}

uint8_t ClosedFileUploadTxnStore::count() const {
    uint8_t active = 0;
    for (const Entry &entry : entries_) if (entry.active) ++active;
    return active;
}
