#include "provisioning.h"

#include <Arduino.h>

#include "config.h"
#include "wifi_config.h"

namespace {
constexpr uint32_t kSweepCheckpointMagic = 0x33574643UL;  // CFW3
constexpr uint8_t kSweepCheckpointVersion = 1;

#pragma pack(push, 1)
struct SweepCheckpointRecord {
    uint32_t magic;
    uint8_t version;
    uint8_t reason;
    uint8_t directory;
    uint8_t reserved;
    uint32_t rowOffset;
    uint32_t ordinal;
    uint32_t passGeneration;
    uint32_t crc32;
};
#pragma pack(pop)
static_assert(sizeof(SweepCheckpointRecord) == 24, "sweep checkpoint must be fixed");

uint32_t crc32(const void *data, size_t length) {
    uint32_t crc = 0xFFFFFFFFUL;
    const uint8_t *bytes = static_cast<const uint8_t *>(data);
    for (size_t i = 0; i < length; ++i) {
        crc ^= bytes[i];
        for (uint8_t bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (0xEDB88320UL & (uint32_t)-(int32_t)(crc & 1));
    }
    return ~crc;
}

String hexEncode(const uint8_t *data, size_t length) {
    static const char digits[] = "0123456789abcdef";
    String out;
    out.reserve(length * 2);
    for (size_t i = 0; i < length; ++i) {
        out += digits[data[i] >> 4];
        out += digits[data[i] & 0x0F];
    }
    return out;
}

bool hexDecode(const String &text, uint8_t *data, size_t length) {
    if (text.length() != length * 2) return false;
    for (size_t i = 0; i < length; ++i) {
        const char pair[] = {text[i * 2], text[i * 2 + 1], '\0'};
        char *end = nullptr;
        const unsigned long value = strtoul(pair, &end, 16);
        if (!end || *end != '\0') return false;
        data[i] = static_cast<uint8_t>(value);
    }
    return true;
}

bool decodeCheckpoint(const String &encoded, SweepCheckpointRecord &record) {
    return hexDecode(encoded, reinterpret_cast<uint8_t *>(&record), sizeof(record)) &&
           record.magic == kSweepCheckpointMagic && record.version == kSweepCheckpointVersion &&
           record.reason <= static_cast<uint8_t>(ClosedFileSweepReason::transient_io) &&
           record.crc32 == crc32(&record, offsetof(SweepCheckpointRecord, crc32));
}
}

uint32_t reserveBootSessionId(ProvisioningState &provisioning) {
    provisioning.preferences.begin(NVS_NAMESPACE, false);
    const uint32_t previousBootId = provisioning.preferences.getUInt(NVS_KEY_BOOT_COUNT, 0);
    if (previousBootId == UINT32_MAX) {
        provisioning.preferences.end();
        provisioning.bootSessionIdValid = false;
        return 0;
    }
    const uint32_t nextBootId = previousBootId + 1;
    const bool wrote = provisioning.preferences.putUInt(NVS_KEY_BOOT_COUNT, nextBootId);
    const bool verified = wrote &&
        provisioning.preferences.getUInt(NVS_KEY_BOOT_COUNT, UINT32_MAX) == nextBootId;
    provisioning.preferences.end();
    provisioning.bootSessionIdValid = verified;
    return verified ? nextBootId : 0;
}

void beginClosedFileSession(ProvisioningState &provisioning) {
    provisioning.preferences.begin(NVS_NAMESPACE, false);
    provisioning.previousSessionClean =
        provisioning.preferences.getUInt(NVS_KEY_CLOSED_FILE_CLEAN, 0) == 1;
    const uint32_t sweepBoot = provisioning.preferences.getUInt(NVS_KEY_CLOSED_FILE_SWEEP_BOOT, 0) + 1;
    provisioning.preferences.putUInt(NVS_KEY_CLOSED_FILE_SWEEP_BOOT, sweepBoot);
    // This write intentionally precedes SD initialisation: power loss at any
    // later point is evidence that the next boot must inspect catalogue state.
    provisioning.preferences.putUInt(NVS_KEY_CLOSED_FILE_CLEAN, 0);
    provisioning.preferences.end();
    ClosedFileSweepCheckpoint checkpoint;
    const bool checkpointValid = loadClosedFileSweepCheckpoint(provisioning, checkpoint);
    provisioning.integritySweepDue = !provisioning.previousSessionClean || (sweepBoot % 8U) == 0 ||
                                    !checkpointValid || checkpoint.reason != ClosedFileSweepReason::none;
}

bool markClosedFileSessionClean(ProvisioningState &provisioning) {
    provisioning.preferences.begin(NVS_NAMESPACE, false);
    const bool ok = provisioning.preferences.putUInt(NVS_KEY_CLOSED_FILE_CLEAN, 1);
    provisioning.preferences.end();
    if (!ok) return false;
    ClosedFileSweepCheckpoint checkpoint;
    if (loadClosedFileSweepCheckpoint(provisioning, checkpoint)) return true;
    checkpoint.reason = ClosedFileSweepReason::none;
    return saveClosedFileSweepCheckpoint(provisioning, checkpoint);
}

uint32_t getClosedFileSweepOffset(ProvisioningState &provisioning) {
    ClosedFileSweepCheckpoint checkpoint;
    return loadClosedFileSweepCheckpoint(provisioning, checkpoint) ? checkpoint.rowOffset : 0;
}

bool setClosedFileSweepOffset(ProvisioningState &provisioning, uint32_t offset) {
    ClosedFileSweepCheckpoint checkpoint;
    if (!loadClosedFileSweepCheckpoint(provisioning, checkpoint)) {
        checkpoint.reason = offset > 0 ? ClosedFileSweepReason::transient_io
                                       : ClosedFileSweepReason::none;
    }
    checkpoint.rowOffset = offset;
    if (offset > 0 && checkpoint.reason == ClosedFileSweepReason::none) {
        checkpoint.reason = ClosedFileSweepReason::transient_io;
    }
    if (offset == 0) checkpoint.ordinal = 0;
    return saveClosedFileSweepCheckpoint(provisioning, checkpoint);
}

bool loadClosedFileSweepCheckpoint(ProvisioningState &provisioning,
                                   ClosedFileSweepCheckpoint &checkpoint) {
    provisioning.preferences.begin(NVS_NAMESPACE, true);
    SweepCheckpointRecord records[2] = {};
    const bool validA = decodeCheckpoint(provisioning.preferences.getString(NVS_KEY_CLOSED_FILE_SWEEP_A, ""), records[0]);
    const bool validB = decodeCheckpoint(provisioning.preferences.getString(NVS_KEY_CLOSED_FILE_SWEEP_B, ""), records[1]);
    provisioning.preferences.end();
    if (!validA && !validB) return false;
    const SweepCheckpointRecord &selected = (!validB || (validA && records[0].passGeneration >= records[1].passGeneration))
        ? records[0] : records[1];
    checkpoint.reason = static_cast<ClosedFileSweepReason>(selected.reason);
    checkpoint.directory = selected.directory;
    checkpoint.rowOffset = selected.rowOffset;
    checkpoint.ordinal = selected.ordinal;
    checkpoint.passGeneration = selected.passGeneration;
    return true;
}

bool saveClosedFileSweepCheckpoint(ProvisioningState &provisioning,
                                   const ClosedFileSweepCheckpoint &checkpoint) {
    ClosedFileSweepCheckpoint previous;
    const uint32_t previousGeneration = loadClosedFileSweepCheckpoint(provisioning, previous)
        ? previous.passGeneration : 0;
    SweepCheckpointRecord record = {};
    record.magic = kSweepCheckpointMagic;
    record.version = kSweepCheckpointVersion;
    record.reason = static_cast<uint8_t>(checkpoint.reason);
    record.directory = checkpoint.directory;
    record.rowOffset = checkpoint.rowOffset;
    record.ordinal = checkpoint.ordinal;
    record.passGeneration = (checkpoint.passGeneration > previousGeneration
        ? checkpoint.passGeneration : previousGeneration) + 1;
    record.crc32 = crc32(&record, offsetof(SweepCheckpointRecord, crc32));
    provisioning.preferences.begin(NVS_NAMESPACE, false);
    const char *key = (record.passGeneration & 1U) ? NVS_KEY_CLOSED_FILE_SWEEP_A : NVS_KEY_CLOSED_FILE_SWEEP_B;
    const bool ok = provisioning.preferences.putString(key,
        hexEncode(reinterpret_cast<const uint8_t *>(&record), sizeof(record)));
    provisioning.preferences.end();
    return ok;
}

void loadProvisioning(ProvisioningState &provisioning) {
    provisioning.preferences.begin(NVS_NAMESPACE, true);
    provisioning.deviceId    = provisioning.preferences.getString(NVS_KEY_DEVICE_ID, "");
    provisioning.deviceIdAlt = provisioning.preferences.getString(NVS_KEY_DEVICE_ID_ALT, "");
    provisioning.syncBaseUrl = provisioning.preferences.getString(NVS_KEY_SYNC_BASE_URL, "");
    loadWiFiNetworks(provisioning.preferences,
                     provisioning.wifiNetworks,
                     WIFI_MAX_NETWORKS,
                     provisioning.wifiNetworkCount);
    provisioning.aesKeyHex = provisioning.preferences.getString(NVS_KEY_AES_KEY, "");
    provisioning.preferences.end();

    provisioning.bootSessionId = reserveBootSessionId(provisioning);
    beginClosedFileSession(provisioning);
    Serial.printf("Boot session: %lu\n", static_cast<unsigned long>(provisioning.bootSessionId));

    setSyncBaseUrl(provisioning.syncBaseUrl);
}
