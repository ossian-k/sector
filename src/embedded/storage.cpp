#include "storage.h"
#include "config.h"
#include "closed_file_catalog.h"
#include <SD.h>
#include <SPI.h>
#include <string.h>
#include <time.h>

#ifndef UNIT_TEST
#include <dirent.h>
#include <sys/stat.h>
#endif

#ifndef UNIT_TEST
#include "mbedtls/aes.h"
#include "mbedtls/md.h"
#include "esp_random.h"

static const size_t AES_IV_LEN = 16;

// Key bytes stored at initEncryption time, used to init CTR/HMAC per file
static uint8_t aesKeyBytes[ENCRYPTION_KEY_LEN];

// Read-path AES context. Only the key schedule lives here — it's identical
// for every file (one device key, set once in initEncryption) and
// mbedtls_aes_crypt_ctr never mutates it, so it is safe to share across
// concurrent readers. The *per-file* CTR state (counter, stream block,
// nc_off, record totals) is not: it now lives in the caller-owned
// CtrReadStream (storage.h), one per open reader.
static mbedtls_aes_context     aesCtrReadCtx;
#endif

// RECORD_BYTES is defined in config.h. It is no longer shared with any ESP-NOW
// codec: the closed-file sender relays whole sealed files as opaque bytes, so
// record size is transparent to the relay path.
static const uint8_t RECORD_VERSION = 0x03;

// Per-slot open-file write state. Slot 0 backs the single-file API
// (openLogFile/writeRecord/closeLogFile); the gateway's v3 relay receiver
// (gateway_store.cpp) doesn't use this mechanism at all — its .part handles
// are plain raw-byte streams, not encrypted LogWriterState — so
// [env:gateway] sets LOG_WRITER_SLOTS=1, just enough to compile.
struct LogWriterState {
    bool isOpen = false;
    String path;
    File file;
    unsigned long lastFlushMs = 0;
    LogSlotSummary summary;
    uint32_t payloadBytes = 0;
    unsigned long openedAtMs = 0;
    uint32_t fileCrcState = 0xFFFFFFFFUL;
    uint32_t sealedSizeBytes = 0;
    uint32_t sealedCrc32 = 0;
    bool writeFault = false;
    bool sealedIntegrityValid = false;
#ifndef UNIT_TEST
    mbedtls_aes_context  aesCtrCtx;
    uint8_t              ctrNonceCounter[AES_IV_LEN];
    uint8_t              ctrStreamBlock[AES_IV_LEN];
    size_t               ctrOffset = 0;
    mbedtls_md_context_t hmacCtx;
#endif
};

static LogWriterState gWriters[LOG_WRITER_SLOTS];

static SPIClass spiSD(FSPI);
static int64_t lastLoggedEpochMs = -1;
static uint32_t nextRecordSequence = 1;
static String storageDeviceId;
#ifdef UNIT_TEST
static bool sdMounted = true;
#else
static bool sdMounted = false;
static bool logOpenDiagnosticsReported = false;
#endif
static SdInitStatus gSdInitStatus;

static bool buildRecordEpochMs(const GPSRecord &gps, int64_t &epochMsOut) {
    if (gps.year > 2000 && gps.month >= 1 && gps.month <= 12 &&
        gps.day >= 1 && gps.day <= 31) {
        struct tm timeinfo = {};
        timeinfo.tm_year = gps.year - 1900;
        timeinfo.tm_mon = gps.month - 1;
        timeinfo.tm_mday = gps.day;
        timeinfo.tm_hour = gps.hour;
        timeinfo.tm_min = gps.minute;
        timeinfo.tm_sec = gps.second;

        time_t epoch = mktime(&timeinfo);
        if (epoch >= 0) {
            epochMsOut = ((int64_t)epoch * 1000LL) + ((int64_t)gps.centisecond * 10LL);
            return true;
        }
    }

    // No GPS time — use monotonic dead-reckoning from the last logged timestamp.
    if (lastLoggedEpochMs >= 0) {
        epochMsOut = lastLoggedEpochMs + LOOP_INTERVAL_MS;
        return true;
    }

    // No previous record either — fall back to RTC for the very first record.
    struct tm rtcTime = {};
    if (getLocalTime(&rtcTime, 0)) {
        time_t epoch = mktime(&rtcTime);
        if (epoch >= 0) {
            epochMsOut = ((int64_t)epoch * 1000LL);
            return true;
        }
    }

    return false;
}

static void formatEpochMsIso8601(int64_t epochMs, char *out, size_t outLen) {
    time_t epochSec = (time_t)(epochMs / 1000LL);
    int milli = (int)(epochMs % 1000LL);
    if (milli < 0) milli += 1000;

    struct tm timeinfo = {};
#ifdef _WIN32
    gmtime_s(&timeinfo, &epochSec);
#else
    gmtime_r(&epochSec, &timeinfo);
#endif

    snprintf(out, outLen, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
             timeinfo.tm_year + 1900,
             timeinfo.tm_mon + 1,
             timeinfo.tm_mday,
             timeinfo.tm_hour,
             timeinfo.tm_min,
             timeinfo.tm_sec,
             milli);
}

String formatEpochMsToIso8601(int64_t epochMs) {
    char buf[32];
    formatEpochMsIso8601(epochMs, buf, sizeof(buf));
    return String(buf);
}

static String sanitizePathSegment(const String &value) {
    String out;
    for (size_t i = 0; i < value.length(); i++) {
        char c = value[i];
        const bool ok =
            (c >= 'A' && c <= 'Z') ||
            (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.';
        out += ok ? c : '_';
    }
    return out;
}

static String getStorageRootDir() {
    const String safeDeviceId = sanitizePathSegment(storageDeviceId.length() > 0 ? storageDeviceId : "unassigned");
    return String("/") + safeDeviceId;
}

static String getTypeDir(const char *type) {
    return getStorageRootDir() + "/" + type;
}

static const int MAX_TRACKED_STORAGE_PATHS = 256;

static String normalizeEntryPath(const String &dirPath, const String &name) {
    if (name.length() > 0 && name.c_str()[0] == '/') {
        return name;
    }
    return String(dirPath + "/" + name);
}

static bool pathExists(const String &path) {
    if (SD.exists(path.c_str())) {
        return true;
    }

#ifndef UNIT_TEST
    File file = SD.open(path.c_str(), FILE_READ);
    if (file) {
        file.close();
        return true;
    }
#endif

    return false;
}

static uint32_t crc32IsoHdlcUpdate(uint32_t crc, const uint8_t *bytes, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        crc ^= bytes[i];
        for (uint8_t bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ ((crc & 1U) ? 0xEDB88320UL : 0U);
        }
    }
    return crc;
}

// A mounted card is not considered writable until it has completed this
// deterministic 16 KiB write/flush/close/readback check at the mounted clock.
// The temporary file lives at the filesystem root because this runs before the
// device-specific directories have been created.
static bool qualifyMountedSd(String &failureReason) {
    static constexpr size_t kQualificationBytes = 16 * 1024;
    static constexpr size_t kChunkBytes = 512;
    static const char *kQualificationPath = "/.sd-qualify-v3.tmp";
    uint8_t buffer[kChunkBytes];
    for (size_t i = 0; i < sizeof(buffer); ++i) buffer[i] = static_cast<uint8_t>((i * 37U + 11U) & 0xFFU);

    SD.remove(kQualificationPath);
    File writeFile = SD.open(kQualificationPath, FILE_WRITE);
    if (!writeFile) { failureReason = "qualification open"; return false; }
    uint32_t writtenCrc = 0xFFFFFFFFUL;
    for (size_t offset = 0; offset < kQualificationBytes; offset += kChunkBytes) {
        if (writeFile.write(buffer, sizeof(buffer)) != sizeof(buffer)) {
            writeFile.close(); SD.remove(kQualificationPath);
            failureReason = "qualification write";
            return false;
        }
        writtenCrc = crc32IsoHdlcUpdate(writtenCrc, buffer, sizeof(buffer));
    }
    writeFile.flush();
    writeFile.close();

    File readFile = SD.open(kQualificationPath, FILE_READ);
    if (!readFile) { SD.remove(kQualificationPath); failureReason = "qualification read open"; return false; }
    uint32_t readCrc = 0xFFFFFFFFUL;
    size_t remaining = kQualificationBytes;
    while (remaining > 0) {
        const size_t wanted = remaining < sizeof(buffer) ? remaining : sizeof(buffer);
        if (readFile.read(buffer, wanted) != static_cast<int>(wanted)) {
            readFile.close(); SD.remove(kQualificationPath);
            failureReason = "qualification read";
            return false;
        }
        readCrc = crc32IsoHdlcUpdate(readCrc, buffer, wanted);
        remaining -= wanted;
    }
    readFile.close();
    if (!SD.remove(kQualificationPath)) { failureReason = "qualification cleanup"; return false; }
    if ((writtenCrc ^ 0xFFFFFFFFUL) != (readCrc ^ 0xFFFFFFFFUL)) {
        failureReason = "qualification crc";
        return false;
    }
    return true;
}

// ── Binary packing helpers ────────────────────────────────────────────────────

static inline void writeU8 (uint8_t *b, int off, uint8_t  v) { b[off] = v; }
static inline void writeU16(uint8_t *b, int off, uint16_t v) {
    b[off] = (uint8_t)(v & 0xFF); b[off+1] = (uint8_t)((v >> 8) & 0xFF);
}
static inline void writeI16(uint8_t *b, int off, int16_t  v) { writeU16(b, off, (uint16_t)v); }
static inline void writeU32(uint8_t *b, int off, uint32_t v) {
    for (int i = 0; i < 4; i++) b[off+i] = (uint8_t)((v >> (8*i)) & 0xFF);
}
static inline void writeI32(uint8_t *b, int off, int32_t  v) { writeU32(b, off, (uint32_t)v); }
static inline void writeI64(uint8_t *b, int off, int64_t  v) {
    for (int i = 0; i < 8; i++) b[off+i] = (uint8_t)(((uint64_t)v >> (8*i)) & 0xFF);
}

// ── Binary parsing helpers (shared by the raw read path) ────────────────────────

static inline uint8_t  readU8 (const uint8_t *b, int off) { return b[off]; }
static inline uint16_t readU16(const uint8_t *b, int off) {
    return (uint16_t)b[off] | ((uint16_t)b[off+1] << 8);
}
static inline int16_t  readI16(const uint8_t *b, int off) { return (int16_t)readU16(b, off); }
static inline uint32_t readU32(const uint8_t *b, int off) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) v |= (uint32_t)b[off+i] << (8*i);
    return v;
}
static inline int32_t  readI32(const uint8_t *b, int off) { return (int32_t)readU32(b, off); }
static inline int64_t  readI64(const uint8_t *b, int off) {
    int64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (int64_t)((uint64_t)b[off+i] << (8*i));
    return v;
}


// ── SD init ───────────────────────────────────────────────────────────────────

size_t sdClockLadder(uint32_t maxHz, uint32_t *out, size_t capacity) {
    if (!out || capacity == 0) return 0;
    // maxHz is the top rung as well as the cap, so a raised SD_MAX_CLOCK_HZ is
    // tried first while a lowered one simply drops the rungs above it.
    const uint32_t rungs[kSdClockLadderMax] = { maxHz, 10000000, 4000000, 1000000, 400000 };
    size_t count = 0;
    for (size_t i = 0; i < kSdClockLadderMax && count < capacity; ++i) {
        const uint32_t hz = rungs[i];
        if (hz == 0 || hz > maxHz) continue;
        bool duplicate = false;
        for (size_t prior = 0; prior < count; ++prior) {
            if (out[prior] == hz) { duplicate = true; break; }
        }
        if (!duplicate) out[count++] = hz;
    }
    return count;
}

// Survives esp_restart(), zeroed by a power cycle - see storage.h. Under
// UNIT_TEST it is a plain static so the policy is exercisable natively.
#ifdef UNIT_TEST
static uint8_t gSdRecoveryReboots = 0;
#else
RTC_DATA_ATTR static uint8_t gSdRecoveryReboots = 0;
#endif

uint8_t sdRecoveryRebootsUsed() { return gSdRecoveryReboots; }

bool sdRecoveryConsumeRebootBudget() {
    if (gSdRecoveryReboots >= SD_RECOVERY_REBOOT_LIMIT) return false;
    ++gSdRecoveryReboots;
    return true;
}

void sdRecoveryResetBudget() { gSdRecoveryReboots = 0; }

bool initSD() {
    sdMounted = false;
    gSdInitStatus = {};

    // Put pins in a known idle state before the SPI peripheral takes over.
    pinMode(SD_CS_PIN, OUTPUT);
    digitalWrite(SD_CS_PIN, HIGH);
    pinMode(SD_CLK_PIN, OUTPUT);
    digitalWrite(SD_CLK_PIN, LOW);
    pinMode(SD_MOSI_PIN, OUTPUT);
    digitalWrite(SD_MOSI_PIN, HIGH);
    pinMode(SD_MISO_PIN, INPUT_PULLUP);

#ifndef UNIT_TEST
    // The supercap keeps the SD card powered across software resets. If the
    // previous boot was interrupted mid-write, the card holds MISO LOW until
    // the write completes (up to 600 ms per SD spec, sometimes longer).
    // Clock with CS LOW + MOSI HIGH (valid idle bytes) until MISO goes HIGH.
    // The library's sdcard_uninit() is patched (scripts/patch_sd_library.py)
    // to fix the use-after-free that previously crashed here, but skipping
    // a card that never becomes idle is still the right thing to do.
    if (!digitalRead(SD_MISO_PIN)) {
        unsigned long busyStart = millis();
        digitalWrite(SD_CS_PIN, LOW);
        while (millis() - busyStart < 10000) {
            if (digitalRead(SD_MISO_PIN)) break;
            digitalWrite(SD_CLK_PIN, HIGH); delayMicroseconds(10);
            digitalWrite(SD_CLK_PIN, LOW);  delayMicroseconds(10);
        }
        digitalWrite(SD_CS_PIN, HIGH);
        unsigned long busyMs = millis() - busyStart;
        if (busyMs > 5) Serial.printf("SD busy-wait: %lums\n", busyMs);
        if (!digitalRead(SD_MISO_PIN)) {
            Serial.println("SD card stuck busy after 10s, skipping init");
            return false;
        }
    }
#endif

    spiSD.begin(SD_CLK_PIN, SD_MISO_PIN, SD_MOSI_PIN, SD_CS_PIN);

#ifndef UNIT_TEST
    delay(SD_INIT_DELAY_MS);

    // SD spec requires ≥74 clock cycles with CS HIGH before the first CMD0 to
    // complete the card's internal power-on reset. The Arduino SD library
    // skips this when the SPI bus is pre-initialised with custom pins, causing
    // init failures on cards whose power-on reset tolerance has degraded with
    // age. We retry CMD0 up to 10 times to tolerate marginal contacts.
    {
        uint8_t r1 = 0xFF;
        for (int attempt = 0; attempt < 10 && r1 == 0xFF; attempt++) {
            if (attempt > 0) delay(50);
            spiSD.beginTransaction(SPISettings(400000, MSBFIRST, SPI_MODE0));
            for (int i = 0; i < 10; i++) spiSD.transfer(0xFF);
            digitalWrite(SD_CS_PIN, LOW);
            uint8_t cmd0[] = { 0x40, 0x00, 0x00, 0x00, 0x00, 0x95 };
            for (uint8_t b : cmd0) spiSD.transfer(b);
            for (int i = 0; i < 8 && r1 == 0xFF; i++) r1 = spiSD.transfer(0xFF);
            digitalWrite(SD_CS_PIN, HIGH);
            spiSD.transfer(0xFF);
            spiSD.endTransaction();
        }
        if (r1 == 0xFF) {
            Serial.println("SD pre-init: no CMD0 response after 10 attempts (card absent or open circuit)");
            return false;
        }
        Serial.printf("SD pre-init: CMD0 R1=0x%02X\n", r1);
    }
#endif

    uint32_t ladder[kSdClockLadderMax];
    const size_t rungCount = sdClockLadder(SD_MAX_CLOCK_HZ, ladder, kSdClockLadderMax);
    uint32_t readableOnlyClockHz = 0;
    String readableOnlyReason;
    for (size_t i = 0; i < rungCount; i++) {
        const uint32_t frequencyHz = ladder[i];
        SD.end();

        if (SD.begin(SD_CS_PIN, spiSD, frequencyHz, "/sd", SD_MAX_OPEN_FILES)) {
            sdMounted = true;
            const unsigned long qualificationStartMs = millis();
            String qualificationFailure;
            if (qualifyMountedSd(qualificationFailure)) {
                gSdInitStatus.mode = SdAccessMode::read_write;
                gSdInitStatus.selectedClockHz = frequencyHz;
                gSdInitStatus.qualificationLatencyMs = millis() - qualificationStartMs;
                gSdInitStatus.failureReason = "";
#ifndef UNIT_TEST
                Serial.printf("SD init succeeded at %lu Hz (read-write, %lums)\n",
                              (unsigned long)frequencyHz,
                              (unsigned long)gSdInitStatus.qualificationLatencyMs);
#endif
                return true;
            }
            if (readableOnlyClockHz == 0) {
                readableOnlyClockHz = frequencyHz;
                readableOnlyReason = qualificationFailure;
            }
            sdMounted = false;
            SD.end();
#ifndef UNIT_TEST
            Serial.printf("SD qualification failed at %lu Hz: %s\n",
                          (unsigned long)frequencyHz, qualificationFailure.c_str());
#endif
        } else {
#ifndef UNIT_TEST
            Serial.printf("SD init failed at %lu Hz\n", (unsigned long)frequencyHz);
            delay(SD_RETRY_DELAY_MS);
#endif
        }
    }

    // All writable qualification attempts failed, but retain the first
    // readable mount for diagnostics and recovery. Logging remains disabled.
    if (readableOnlyClockHz != 0 &&
        SD.begin(SD_CS_PIN, spiSD, readableOnlyClockHz, "/sd", SD_MAX_OPEN_FILES)) {
        sdMounted = true;
        gSdInitStatus.mode = SdAccessMode::read_only;
        gSdInitStatus.selectedClockHz = readableOnlyClockHz;
        gSdInitStatus.failureReason = readableOnlyReason;
        return true;
    }

    sdMounted = false;
    gSdInitStatus.failureReason = "mount";
    return false;
}

const SdInitStatus &getSdInitStatus() {
    return gSdInitStatus;
}

bool isSDMounted() {
    return sdMounted;
}

void configureStoragePaths(const String &deviceId) {
    storageDeviceId = deviceId;
}

bool initLogsDir() {
    if (!sdMounted) return false;
    const String rootDir = getStorageRootDir();
    const String logDir = getTypeDir("log");

    if (!SD.exists(rootDir.c_str()) && !SD.mkdir(rootDir.c_str())) {
        return false;
    }
    if (!SD.exists(logDir.c_str()) && !SD.mkdir(logDir.c_str())) {
        return false;
    }
    return true;
}

bool probeSDWriteAccess() {
    return sdMounted && gSdInitStatus.writable();
}

String getLogPath(int year, uint8_t month, uint8_t day, uint8_t hour, uint32_t bootSessionId) {
    const String logDir = getTypeDir("log");
    char buf[96];
    if (bootSessionId == 0) {
        snprintf(buf, sizeof(buf), "%s/%04d-%02d-%02d-%02d-v3%s",
                 logDir.c_str(), year, month, day, hour, LOG_EXTENSION);
    } else {
        snprintf(buf, sizeof(buf), "%s/%04d-%02d-%02d-%02d-b%08lu-v3%s",
                 logDir.c_str(), year, month, day, hour, (unsigned long)bootSessionId, LOG_EXTENSION);
    }
    return String(buf);
}

String getAvailableLogPath(int year, uint8_t month, uint8_t day, uint8_t hour, uint32_t bootSessionId) {
    const String primaryPath = getLogPath(year, month, day, hour, bootSessionId);
    if (!pathExists(primaryPath)) {
        return primaryPath;
    }

    const String logDir = getTypeDir("log");
    char buf[112];
    for (uint16_t collision = 1; collision <= 999; collision++) {
        if (bootSessionId == 0) {
            snprintf(buf, sizeof(buf), "%s/%04d-%02d-%02d-%02d-v3-c%03u%s",
                     logDir.c_str(), year, month, day, hour,
                     static_cast<unsigned int>(collision), LOG_EXTENSION);
        } else {
            snprintf(buf, sizeof(buf), "%s/%04d-%02d-%02d-%02d-b%08lu-v3-c%03u%s",
                     logDir.c_str(), year, month, day, hour,
                     static_cast<unsigned long>(bootSessionId),
                     static_cast<unsigned int>(collision), LOG_EXTENSION);
        }
        const String candidate(buf);
        if (!pathExists(candidate)) {
            return candidate;
        }
    }

    return primaryPath;
}

String getClosedFileCatalogRoot() {
    return getStorageRootDir();
}

bool computeClosedFileCrc(const String &path, uint32_t &crcOut) {
    File file = SD.open(path, FILE_READ);
    if (!file) return false;
    uint32_t crc = 0xFFFFFFFFUL;
    uint8_t buffer[512];
    while (file.available()) {
        int read = file.read(buffer, sizeof(buffer));
        if (read <= 0) { file.close(); return false; }
        for (int i = 0; i < read; ++i) {
            crc ^= buffer[i];
            for (uint8_t bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (0xEDB88320UL & (uint32_t)-(int32_t)(crc & 1));
        }
    }
    file.close();
    crcOut = ~crc;
    return true;
}

bool getClosedFileSize(const String &path, uint32_t &sizeOut) {
    File file = SD.open(path, FILE_READ);
    if (!file) return false;
    sizeOut = file.size();
    file.close();
    return true;
}

#ifndef UNIT_TEST
static void reportLogOpenDiagnostics() {
    if (logOpenDiagnosticsReported || !sdMounted) {
        return;
    }
    logOpenDiagnosticsReported = true;

    const String rootDir = getStorageRootDir();
    const String logDir = getTypeDir("log");
    const bool hadRootDir = SD.exists(rootDir.c_str());
    const bool hadLogDir = SD.exists(logDir.c_str());
    const bool mkdirRootOk = hadRootDir || SD.mkdir(rootDir.c_str());
    const bool mkdirLogOk = hadLogDir || SD.mkdir(logDir.c_str());
    const bool hasRootDirNow = SD.exists(rootDir.c_str());
    const bool hasLogDirNow = SD.exists(logDir.c_str());

    Serial.printf(
        "openLogFile diag: root='%s' had=%d mkdir=%d now=%d log='%s' had=%d mkdir=%d now=%d sd_mode=%u reason=%s\n",
        rootDir.c_str(), hadRootDir ? 1 : 0, mkdirRootOk ? 1 : 0, hasRootDirNow ? 1 : 0,
        logDir.c_str(), hadLogDir ? 1 : 0, mkdirLogOk ? 1 : 0, hasLogDirNow ? 1 : 0,
        (unsigned int)getSdInitStatus().mode, getSdInitStatus().failureReason.c_str());
}
#endif

// ── Encryption init ───────────────────────────────────────────────────────────

#ifndef UNIT_TEST
bool initEncryption(const String &aesKeyHex) {
    if (aesKeyHex.length() != 32) return false;

    for (int i = 0; i < ENCRYPTION_KEY_LEN; i++) {
        char hi = aesKeyHex[i * 2];
        char lo = aesKeyHex[i * 2 + 1];
        auto hexVal = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        int hv = hexVal(hi);
        int lv = hexVal(lo);
        if (hv < 0 || lv < 0) return false;
        aesKeyBytes[i] = (uint8_t)((hv << 4) | lv);
    }

    // Set up one HMAC-SHA256 context per slot (each is re-started per file in
    // openLogSlot).
    for (int i = 0; i < LOG_WRITER_SLOTS; i++) {
        mbedtls_md_init(&gWriters[i].hmacCtx);
        if (mbedtls_md_setup(&gWriters[i].hmacCtx,
                             mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 1) != 0) {
            return false;
        }
    }

    // Set up the read-path AES context once. Every file is read with the same
    // device key, so the key schedule never needs re-deriving per file — only
    // the per-file counter/stream-block state does, and that lives in the
    // caller's CtrReadStream now.
    mbedtls_aes_init(&aesCtrReadCtx);
    mbedtls_aes_setkey_enc(&aesCtrReadCtx, aesKeyBytes, ENCRYPTION_KEY_LEN * 8);

    return true;
}

// Finalize HMAC and close a slot's file. Called from closeLogSlot() and from
// openLogSlot() when switching to a new path.
static bool finalizeAndCloseSlot(LogWriterState &w) {
    if (!w.file) return false;
    if (w.writeFault) {
        w.file.flush();
        w.file.close();
        return false;
    }
    uint8_t hmac[32];
    if (mbedtls_md_hmac_finish(&w.hmacCtx, hmac) != 0) {
        w.file.close();
        return false;
    }
    if (w.file.write(hmac, sizeof(hmac)) != sizeof(hmac)) {
        Serial.println("SD write fault while sealing HMAC");
        w.writeFault = true;
        w.file.close();
        return false;
    }
    w.fileCrcState = crc32IsoHdlcUpdate(w.fileCrcState, hmac, sizeof(hmac));
    w.file.flush();
    w.file.close();
    w.sealedSizeBytes = AES_IV_LEN + w.payloadBytes + sizeof(hmac);
    w.sealedCrc32 = ~w.fileCrcState;
    w.sealedIntegrityValid = true;
    return true;
}
#else
bool initEncryption(const String &aesKeyHex) {
    (void)aesKeyHex;
    return true;
}

static bool finalizeAndCloseSlot(LogWriterState &w) {
    if (!w.file) return false;
    w.file.close();
    if (w.writeFault) return false;
    w.sealedSizeBytes = w.payloadBytes;
    w.sealedCrc32 = ~w.fileCrcState;
    w.sealedIntegrityValid = true;
    return true;
}
#endif

// ── Log writer slots ────────────────────────────────────────────────────────

bool openLogSlot(int slot, const String &logPath) {
    if (slot < 0 || slot >= LOG_WRITER_SLOTS) return false;
    LogWriterState &w = gWriters[slot];

    if (w.isOpen && w.path == logPath) {
        return !w.writeFault;
    }
    if (w.isOpen) {
        const bool sealed = finalizeAndCloseSlot(w);
        w.path = "";
        w.isOpen = false;
        if (!sealed) return false;
    }

    // Do not use File::size() immediately after FILE_WRITE to decide whether
    // this is new. Arduino-ESP32's VFSFileImpl leaves its cached stat
    // uninitialised when fopen("w") created the path; size() only refreshes
    // that cache after a write, so its initial value can be arbitrary. On the
    // gateway that looked like a non-empty file, causing us to refuse the
    // filename we had just created and churn c001, c002, ... forever.
    //
    // pathExists() is queried *before* opening and has a FILE_READ fallback
    // on device builds. Treat every existing path (including a 0-byte remnant)
    // as occupied: never truncate/reuse it, because the alternative risks a
    // CTR stream collision.
    if (pathExists(logPath)) {
        Serial.printf("openLogSlot: existing file %s (slot %d) — refusing to reuse\n",
                      logPath.c_str(), slot);
        w.path = "";
        w.isOpen = false;
        return false;
    }

    w.file = SD.open(logPath, FILE_WRITE);
    if (!w.file) {
#ifndef UNIT_TEST
        reportLogOpenDiagnostics();
#endif
        w.path = "";
        w.isOpen = false;
        return false;
    }
    w.path = logPath;
    w.isOpen = true;
    w.lastFlushMs = millis();

    w.summary = LogSlotSummary();
    w.payloadBytes = 0;
    w.openedAtMs = millis();
    w.fileCrcState = 0xFFFFFFFFUL;
    w.sealedSizeBytes = 0;
    w.sealedCrc32 = 0;
    w.writeFault = false;
    w.sealedIntegrityValid = false;
#ifndef UNIT_TEST
    // New file: generate random IV, write it, initialize CTR and HMAC.
    uint8_t iv[AES_IV_LEN];
    esp_fill_random(iv, AES_IV_LEN);
    if (w.file.write(iv, AES_IV_LEN) != AES_IV_LEN) {
        w.file.close();
        w.path = "";
        w.isOpen = false;
        return false;
    }
    w.fileCrcState = crc32IsoHdlcUpdate(w.fileCrcState, iv, sizeof(iv));

    mbedtls_aes_init(&w.aesCtrCtx);
    mbedtls_aes_setkey_enc(&w.aesCtrCtx, aesKeyBytes, ENCRYPTION_KEY_LEN * 8);
    memcpy(w.ctrNonceCounter, iv, AES_IV_LEN);
    memset(w.ctrStreamBlock, 0, AES_IV_LEN);
    w.ctrOffset = 0;

    mbedtls_md_hmac_starts(&w.hmacCtx, aesKeyBytes, ENCRYPTION_KEY_LEN);
    mbedtls_md_hmac_update(&w.hmacCtx, iv, AES_IV_LEN);
#endif
    return true;
}

bool writeRawRecordToSlot(int slot, const uint8_t *record, size_t len) {
    if (!sdMounted) return false;
    if (slot < 0 || slot >= LOG_WRITER_SLOTS) return false;
    if (len != RECORD_BYTES) return false;

    LogWriterState &w = gWriters[slot];
    if (!w.isOpen || !w.file || w.writeFault) return false;

    // Feeds the slot's LogSlotSummary (first/last seq + timestamp): seq at
    // offset 1 (u32 LE), epoch-ms at offset 5 (i64 LE) — read from the
    // plaintext `record` before encryption so this works identically on
    // device and native test builds.
    const uint32_t seq = readU32(record, 1);
    const int64_t epochMs = readI64(record, 5);

#ifdef UNIT_TEST
    // Native test build: write raw binary (no encryption)
    if (w.file.write(record, len) != len) { w.writeFault = true; return false; }
    w.fileCrcState = crc32IsoHdlcUpdate(w.fileCrcState, record, len);
#else
    // Device build: AES-CTR encrypt and update HMAC
    uint8_t ct[RECORD_BYTES];
    mbedtls_aes_crypt_ctr(&w.aesCtrCtx, RECORD_BYTES,
                          &w.ctrOffset, w.ctrNonceCounter, w.ctrStreamBlock, record, ct);
    mbedtls_md_hmac_update(&w.hmacCtx, ct, RECORD_BYTES);
    if (w.file.write(ct, RECORD_BYTES) != RECORD_BYTES) { w.writeFault = true; return false; }
    w.fileCrcState = crc32IsoHdlcUpdate(w.fileCrcState, ct, RECORD_BYTES);

    unsigned long nowMs = millis();
    if ((unsigned long)(nowMs - w.lastFlushMs) >= LOG_FLUSH_INTERVAL_MS) {
        w.file.flush();
        w.lastFlushMs = nowMs;
    }
#endif

    w.payloadBytes += (uint32_t)len;
    if (w.summary.recordCount == 0) {
        w.summary.firstSeq = seq;
        w.summary.firstTsMs = epochMs;
    }
    w.summary.lastSeq = seq;
    w.summary.lastTsMs = epochMs;
    w.summary.recordCount++;

    return true;
}

void flushLogSlot(int slot) {
    if (slot < 0 || slot >= LOG_WRITER_SLOTS) return;
    LogWriterState &w = gWriters[slot];
    if (w.isOpen && w.file) {
        w.file.flush();
        w.lastFlushMs = millis();
    }
}

bool closeLogSlotSafely(int slot) {
    if (slot < 0 || slot >= LOG_WRITER_SLOTS) return false;
    LogWriterState &w = gWriters[slot];
    bool sealed = false;
    if (w.isOpen) {
        sealed = finalizeAndCloseSlot(w);
    }
    w.path = "";
    w.isOpen = false;
    w.lastFlushMs = 0;
    return sealed;
}

void closeLogSlot(int slot) { (void)closeLogSlotSafely(slot); }

uint32_t getOpenLogPayloadBytes() {
    return gWriters[0].isOpen ? gWriters[0].payloadBytes : 0;
}

bool activeLogNeedsRotation(unsigned long nowMs) {
    const LogWriterState &w = gWriters[0];
    return w.isOpen && (w.payloadBytes >= CLOSED_FILE_ROTATE_PAYLOAD_BYTES ||
                        (unsigned long)(nowMs - w.openedAtMs) >= CLOSED_FILE_ROTATE_MAX_AGE_MS);
}

bool finalizeInterruptedLogFile(const String &logPath, uint32_t recordBytes) {
    if (!sdMounted || (recordBytes % RECORD_BYTES) != 0) return false;
    File in = SD.open(logPath, FILE_READ);
    if (!in) return false;
#ifdef UNIT_TEST
    const uint32_t prefixBytes = recordBytes;
#else
    const uint32_t prefixBytes = AES_IV_LEN + recordBytes;
#endif
    if (in.size() < prefixBytes) { in.close(); return false; }
    const String tmpPath = logPath + ".recover";
    const String bakPath = logPath + ".recover.bak";
    SD.remove(tmpPath.c_str());
    File out = SD.open(tmpPath, FILE_WRITE);
    if (!out) { in.close(); return false; }
#ifndef UNIT_TEST
    mbedtls_md_context_t hmacCtx;
    mbedtls_md_init(&hmacCtx);
    if (mbedtls_md_setup(&hmacCtx, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 1) != 0 ||
        mbedtls_md_hmac_starts(&hmacCtx, aesKeyBytes, ENCRYPTION_KEY_LEN) != 0) {
        in.close(); out.close(); SD.remove(tmpPath.c_str()); return false;
    }
#endif
    uint8_t buf[512];
    uint32_t remaining = prefixBytes;
    while (remaining > 0) {
        const size_t want = remaining < sizeof(buf) ? remaining : sizeof(buf);
        const int got = in.read(buf, want);
        if (got != (int)want || out.write(buf, want) != want) {
#ifndef UNIT_TEST
            mbedtls_md_free(&hmacCtx);
#endif
            in.close(); out.close(); SD.remove(tmpPath.c_str()); return false;
        }
#ifndef UNIT_TEST
        mbedtls_md_hmac_update(&hmacCtx, buf, want);
#endif
        remaining -= want;
    }
#ifndef UNIT_TEST
    uint8_t hmac[32];
    mbedtls_md_hmac_finish(&hmacCtx, hmac);
    mbedtls_md_free(&hmacCtx);
    if (out.write(hmac, sizeof(hmac)) != sizeof(hmac)) { in.close(); out.close(); SD.remove(tmpPath.c_str()); return false; }
#endif
    in.close(); out.flush(); out.close();
    SD.remove(bakPath.c_str());
    if (!SD.rename(logPath.c_str(), bakPath.c_str()) || !SD.rename(tmpPath.c_str(), logPath.c_str())) {
        SD.rename(bakPath.c_str(), logPath.c_str()); SD.remove(tmpPath.c_str()); return false;
    }
    SD.remove(bakPath.c_str());
    return true;
}

bool finalizeInterruptedLogFileAuto(const String &logPath) {
    if (!sdMounted) return false;
    File file = SD.open(logPath, FILE_READ);
    if (!file) return false;
    const uint32_t sizeBytes = file.size();
    file.close();
#ifdef UNIT_TEST
    const uint32_t recordBytes = sizeBytes - (sizeBytes % RECORD_BYTES);
#else
    if (sizeBytes < AES_IV_LEN) return false;
    uint32_t payloadBytes = sizeBytes - AES_IV_LEN;
    // A normal close already wrote a 32-byte HMAC. Strip it before rebuilding
    // the file; otherwise retain only complete ciphertext records from an
    // interrupted write.
    if (payloadBytes >= 32 && ((payloadBytes - 32) % RECORD_BYTES) == 0) {
        payloadBytes -= 32;
    } else {
        payloadBytes -= payloadBytes % RECORD_BYTES;
    }
    const uint32_t recordBytes = payloadBytes;
#endif
    return finalizeInterruptedLogFile(logPath, recordBytes);
}

void getLogSlotSummary(int slot, LogSlotSummary &out) {
    if (slot < 0 || slot >= LOG_WRITER_SLOTS) {
        out = LogSlotSummary();
        return;
    }
    out = gWriters[slot].summary;
}

bool getSealedLogIntegrity(int slot, uint32_t &sizeBytes, uint32_t &crc32) {
    if (slot < 0 || slot >= LOG_WRITER_SLOTS || !gWriters[slot].sealedIntegrityValid) return false;
    sizeBytes = gWriters[slot].sealedSizeBytes;
    crc32 = gWriters[slot].sealedCrc32;
    return true;
}

bool logSlotWriteFaulted(int slot) {
    return slot >= 0 && slot < LOG_WRITER_SLOTS && gWriters[slot].writeFault;
}

bool openLogFile(const String &logPath) { return openLogSlot(0, logPath); }
void flushLogFile() { flushLogSlot(0); }
void closeLogFile() { closeLogSlot(0); }
bool closeLogFileSafely() { return closeLogSlotSafely(0); }

// ── writeRecord ───────────────────────────────────────────────────────────────

// Pure: packs one record's fields into RECORD_BYTES of plaintext. No I/O, no
// mutable state — the seq/epochMs inputs are already resolved by the caller.
// Saturating float -> int16 conversion. A raw C cast of an out-of-range float
// to int16_t is undefined behaviour, and a kerb strike can genuinely exceed the
// peak-jerk range. Clamping keeps a saturated field readable as "at least this
// large" instead of wrapping to the opposite sign.
static int16_t satI16(float scaled) {
    if (!(scaled > -32768.0f)) return INT16_MIN;   // also catches NaN
    if (scaled > 32767.0f)     return INT16_MAX;
    return (int16_t)scaled;
}

static uint16_t satU16(float scaled) {
    if (!(scaled > 0.0f))   return 0;              // also catches NaN
    if (scaled > 65535.0f)  return UINT16_MAX;
    return (uint16_t)scaled;
}

// Record v3, 56 bytes. Field table in IMU_ORIENTATION_CORRECTION_PLAN.md.
//
// Everything stored here is a durable source signal in the remapped sensor
// frame. No mount transform is applied on device — see accel.cpp.
static void packRecord(const GPSRecord &gps, const AccelSummary &accel,
                       uint32_t seq, int64_t epochMs, uint8_t *pt) {
    writeU8 (pt,  0, RECORD_VERSION);
    writeU32(pt,  1, seq);
    writeI64(pt,  5, epochMs);
    writeI32(pt, 13, (int32_t)(gps.latitude  * 1e7));
    writeI32(pt, 17, (int32_t)(gps.longitude * 1e7));
    writeI16(pt, 21, (int16_t)gps.altitude_m);
    writeU16(pt, 23, (uint16_t)(gps.speed_mph   * 10.0f));
    writeU16(pt, 25, (uint16_t)(gps.heading_deg * 10.0f));
    writeU8 (pt, 27, (uint8_t)gps.satellites);
    writeI16(pt, 28, (int16_t)(gps.hdop * 10.0f));
    writeU8 (pt, 30, gps.gps_valid ? 1 : 0);
    writeI16(pt, 31, satI16((accel.valid ? accel.max_g_force    : 0.0f) * 1000.0f));
    writeU16(pt, 33, satU16((accel.valid ? accel.rms_vibration  : 0.0f) * 10000.0f));
    writeI16(pt, 35, satI16((accel.valid ? accel.avg_x          : 0.0f) * 1000.0f));
    writeI16(pt, 37, satI16((accel.valid ? accel.avg_y          : 0.0f) * 1000.0f));
    writeI16(pt, 39, satI16((accel.valid ? accel.avg_z          : 0.0f) * 1000.0f));
    writeI16(pt, 41, satI16((accel.valid ? accel.gyro_x         : 0.0f) * 10.0f));
    writeI16(pt, 43, satI16((accel.valid ? accel.gyro_y         : 0.0f) * 10.0f));
    writeI16(pt, 45, satI16((accel.valid ? accel.gyro_z         : 0.0f) * 10.0f));
    // Peak-jerk vector at 0.1 G/s => +/-3276 G/s. Deliberately coarse: a hard
    // steering input is ~5-10 G/s, but a kerb or pothole strike sampled at
    // 20 ms can reach a few hundred, and saturating those would corrupt the
    // arrow's direction, not just its length.
    writeI16(pt, 47, satI16((accel.valid ? accel.peak_jerk_x    : 0.0f) * 10.0f));
    writeI16(pt, 49, satI16((accel.valid ? accel.peak_jerk_y    : 0.0f) * 10.0f));
    writeI16(pt, 51, satI16((accel.valid ? accel.peak_jerk_z    : 0.0f) * 10.0f));
    // accel_path at 0.001 G => 65 G of accumulated path per window, which
    // nothing physical reaches. A finer scale would risk saturating on a
    // pothole strike and silently corrupting the corner total.
    writeU16(pt, 53, satU16((accel.valid ? accel.accel_path     : 0.0f) * 1000.0f));
    // Reserved. Written as zero; decoders must ignore it. Exists both to reach
    // 56 (the AES-alignment size) and as a flags slot for the next schema
    // change.
    writeU8 (pt, 55, 0);
}

static_assert(RECORD_BYTES == 56, "Record v3 layout is 56 bytes; packRecord and "
                                  "the Worker decoder must agree");

bool writeRecord(const String &logPath, const GPSRecord &gps, const AccelSummary &accel) {
    if (!sdMounted) return false;
    (void)logPath;  // record goes to slot 0, whichever path openLogFile last opened there
    if (!gWriters[0].isOpen) return false;

    int64_t epochMs = 0;
    if (buildRecordEpochMs(gps, epochMs)) {
        if (lastLoggedEpochMs >= 0 && epochMs <= lastLoggedEpochMs) {
            epochMs = lastLoggedEpochMs + LOOP_INTERVAL_MS;
        }
        lastLoggedEpochMs = epochMs;
    } else {
        return false;
    }

    uint32_t seq = nextRecordSequence++;

    uint8_t pt[RECORD_BYTES];
    packRecord(gps, accel, seq, epochMs, pt);

    return writeRawRecordToSlot(0, pt, RECORD_BYTES);
}

// ── readRawRecord ───────────────────────────────────────────────────────────

// File format: [16-byte IV][RECORD_BYTES*N ciphertext][optional 32-byte HMAC]
// (device builds) or raw RECORD_BYTES*N with no IV/HMAC (native tests).
// Missing trailing HMAC is tolerated so power-loss-truncated files can still
// be read.
//
// `stream` carries all per-file state (see CtrReadStream, storage.h): it is
// keyed on first use (stream.total < 0) rather than on file.position() == 0,
// so a stream stays bound to its own file even while another reader is open
// on another file.
//
// seekRawRecordStream() was deleted with record v3. It had no production
// caller — only a declaration, two #ifdef definitions, and a storage.h comment
// citing espnow_sync.cpp's closeDrainScan, which no longer exists. It also
// carried a latent hazard: it masked the record index with & ~3u and then
// divided the byte offset by the AES block size, which is only exact while
// alignedIndex * RECORD_BYTES stays a multiple of 16. That holds at 56
// (4 x 56 = 224 = 14 x 16) but would have broken silently at 49.
#ifdef UNIT_TEST
// The native SD double stores records raw (no IV, no HMAC) so tests can
// assert on exact record bytes — which means a wrong keystream can't be
// reproduced by actually mis-decrypting anything. Instead the stream records
// which mock file it was keyed from, and a read through a stream keyed from a
// *different* file scrambles the plaintext the way a wrong CTR keystream
// would on device. Without this the aliasing bug is invisible here: the read
// path would be a plain file.read() that is correct no matter which stream it
// is handed.
static uint32_t gCtrReadStreamMismatches = 0;

static bool readRawRecordInternal(File &file, CtrReadStream &stream, uint8_t *pt) {
    const int32_t fileId = (int32_t)file._file_index;
    if (stream.total < 0) {
        if (file.position() != 0) file.seek(0);
        stream.total = (int32_t)(file.size() / RECORD_BYTES);
        stream.current = 0;
        stream.streamId = fileId;
    }

    if (stream.current >= stream.total) return false;  // EOF
    if (file.read(pt, RECORD_BYTES) != (int)RECORD_BYTES) return false;

    if (stream.streamId != fileId) {
        for (size_t i = 0; i < RECORD_BYTES; i++) pt[i] ^= (uint8_t)(0xA5 ^ i);
        gCtrReadStreamMismatches++;
    }
    stream.current++;
    return true;
}

#else
static bool readRawRecordInternal(File &file, CtrReadStream &stream, uint8_t *pt) {
    if (stream.total < 0) {
        // First use of this stream: read the IV and derive the record total.
        if (file.position() != 0) file.seek(0);
        uint8_t iv[AES_IV_LEN];
        if (file.read(iv, AES_IV_LEN) != (int)AES_IV_LEN) return false;

        uint32_t fileSize  = file.size();
        if (fileSize < AES_IV_LEN) return false;
        uint32_t remainder = fileSize - (uint32_t)AES_IV_LEN;
        if (remainder % RECORD_BYTES == 32) {
            stream.total = (int32_t)((remainder - 32) / RECORD_BYTES);
        } else if (remainder % RECORD_BYTES == 0) {
            stream.total = (int32_t)(remainder / RECORD_BYTES);
        } else {
            return false;
        }
        stream.current = 0;

        memcpy(stream.iv, iv, AES_IV_LEN);
        memcpy(stream.counter, iv, AES_IV_LEN);
        memset(stream.streamBlock, 0, AES_IV_LEN);
        stream.offset = 0;
    }

    if (stream.current >= stream.total) return false;  // EOF

    uint8_t ct[RECORD_BYTES];
    if (file.read(ct, RECORD_BYTES) != (int)RECORD_BYTES) return false;

    mbedtls_aes_crypt_ctr(&aesCtrReadCtx, RECORD_BYTES,
                          &stream.offset, stream.counter, stream.streamBlock, ct, pt);
    stream.current++;

    return true;
}

#endif

int readRawRecord(File &file, CtrReadStream &stream, uint8_t *outBuf, size_t outBufLen) {
    if (outBufLen < RECORD_BYTES) return -1;
    if (!readRawRecordInternal(file, stream, outBuf)) return -1;
    return (int)RECORD_BYTES;
}

// ── File enumeration ──────────────────────────────────────────────────────────

float getSDFreeSpaceGB() {
    if (!sdMounted) return 0.0f;
    uint64_t totalBytes = SD.totalBytes();
    uint64_t usedBytes = SD.usedBytes();
    return (float)(totalBytes - usedBytes) / (1024.0f * 1024.0f * 1024.0f);
}

int countUnsyncedFiles() {
    if (!sdMounted) return 0;
    int count = 0;
    const String primaryDir = getTypeDir("log");
    const String fallbackDir = String(LOG_DIR);

    auto countMatchesInDir = [&](const String &dirPath) -> int {
        int dirCount = 0;
        File dir = SD.open(dirPath);
        if (!dir) return 0;

        File entry;
        while ((entry = dir.openNextFile())) {
            if (String(entry.name()).endsWith(LOG_EXTENSION)) {
                dirCount++;
            }
            entry.close();
        }
        dir.close();
        return dirCount;
    };

    count = countMatchesInDir(primaryDir);
    if (count > 0) return count;
    if (pathExists(primaryDir)) return 0;
    return countMatchesInDir(fallbackDir);
}

static int getFilesPageWithExtension(const String &dirPath, const char *extension,
                                     String *paths, int maxFiles, int skipFiles) {
    if (!sdMounted) return 0;
    if (maxFiles <= 0) return 0;

    int count = 0;
    int skipped = 0;
    File dir = SD.open(dirPath);
    if (!dir) return 0;

    File entry;
    while ((entry = dir.openNextFile()) && count < maxFiles) {
        String name = entry.name();
        if (name.endsWith(extension)) {
            const String fullPath = normalizeEntryPath(dirPath, name);
            if (skipped < skipFiles) {
                skipped++;
                entry.close();
                continue;
            }
            paths[count++] = fullPath;
        }
        entry.close();
    }
    dir.close();
    return count;
}

static int getFilesPageAcrossDirs(const char *extension, String *paths, int maxFiles, int skipFiles,
                                  const String *dirPaths, int dirCount) {
    if (dirCount <= 0) return 0;

    int primaryCount = getFilesPageWithExtension(dirPaths[0], extension, paths, maxFiles, skipFiles);
    if (primaryCount > 0) {
        return primaryCount;
    }
    if (pathExists(dirPaths[0])) {
        return 0;
    }

    if (dirCount == 1) return 0;
    return getFilesPageWithExtension(dirPaths[1], extension, paths, maxFiles, skipFiles);
}

int getUnsyncedFilesPage(String *paths, int maxFiles, int skipFiles) {
    const String dirs[] = { getTypeDir("log"), String(LOG_DIR) };
    return getFilesPageAcrossDirs(LOG_EXTENSION, paths, maxFiles, skipFiles, dirs, 2);
}

// Opens dirPath exactly once and visits every matching file — no skip/reseek,
// unlike getFilesPageWithExtension. Reads size from the directory entry
// itself (it's already an open file handle from openNextFile()) rather than
// a second SD.open — confirmed live on the gateway 2026-07-31: opening a
// second file handle on the same volume while the directory listing (`dir`)
// is still open corrupted String state deep in the SD library and crashed
// (Guru Meditation, Load access fault inside String::len()) on the very
// first boot. No other function in this file ever holds two handles open
// at once; this one didn't either until a since-reverted version did.
// stopped (optional, in/out): set true when the visitor asked to stop, so a
// multi-directory caller skips its remaining directories instead of paying a
// fresh O(n^2) walk per directory for visits that will all be refused.
static int forEachFileWithExtensionInDir(const String &dirPath, const char *extension,
                                         LogFileVisitor fn, LogFilePathFilter filter, void *ctx,
                                         bool *stopped = nullptr) {
    if (!sdMounted) return 0;
    if (stopped && *stopped) return 0;

#ifndef UNIT_TEST
    // Name-only walk. The obvious Arduino idiom here — dir.openNextFile() —
    // does far more than name the next entry: VFSFileImpl's constructor runs
    // stat() *and* fopen() on the path (vfs_api.cpp), and each is a FatFs
    // lookup that linearly scans a directory holding n entries. That made
    // this walk O(n^2): measured on the gateway 2026-08-11 at 195ms/file by
    // file 250 and 561ms/file by file 750, 247s to reach file 800 and still
    // climbing, all of it before the relay loop starts, so the whole fleet
    // wedged against a gateway that looked dead.
    //
    // readdir() is one sequential pass over the directory and never looks up
    // a name, so the walk itself is O(n). A size still costs one lookup, so
    // it's paid only for files the filter actually wants.
    const String sysDir = String("/sd") + dirPath;
    DIR *dir = opendir(sysDir.c_str());
    if (!dir) return 0;

    int count = 0;
    struct dirent *de;
    while ((de = readdir(dir)) != nullptr) {
        if (de->d_type != DT_REG) continue;
        // Same idle-task yield the previous implementation needed (see the
        // 2026-07-31 note below) — cheaper walk, same scheduler obligation.
        delay(1);

        const String name = String(de->d_name);
        if (!name.endsWith(extension)) continue;

        const String fullPath = normalizeEntryPath(dirPath, name);
        count++;
        if (filter && !filter(fullPath, ctx)) continue;

        struct stat st;
        const String sysPath = String("/sd") + fullPath;
        const uint32_t sizeBytes = (stat(sysPath.c_str(), &st) == 0) ? (uint32_t)st.st_size : 0;
        if (!fn(fullPath, sizeBytes, ctx)) {
            if (stopped) *stopped = true;
            break;
        }
    }
    closedir(dir);
    return count;
#else
    File dir = SD.open(dirPath);
    if (!dir) return 0;

    int count = 0;
    File entry;
    while ((entry = dir.openNextFile())) {
        // The native SD stub has no POSIX directory layer, so the host build
        // keeps the Arduino walk. Semantics (filter, then visit, then stop)
        // are kept identical to the device path above so the tests still
        // describe real behaviour.
        String name = entry.name();
        bool keepGoing = true;
        if (name.endsWith(extension)) {
            const String fullPath = normalizeEntryPath(dirPath, name);
            count++;
            if (!filter || filter(fullPath, ctx)) {
                keepGoing = fn(fullPath, entry.size(), ctx);
            }
        }
        entry.close();
        if (!keepGoing) {
            if (stopped) *stopped = true;
            break;
        }
    }
    dir.close();
    return count;
#endif
}

int forEachLogFile(LogFileVisitor fn, LogFilePathFilter filter, void *ctx) {
    bool stopped = false;
    const String primaryDir = getTypeDir("log");
    int count = forEachFileWithExtensionInDir(primaryDir, LOG_EXTENSION, fn, filter, ctx, &stopped);
    if (count > 0 || stopped) return count;
    if (pathExists(primaryDir)) return 0;
    return forEachFileWithExtensionInDir(String(LOG_DIR), LOG_EXTENSION, fn, filter, ctx, &stopped);
}

int getUnsyncedFiles(String *paths, int maxFiles) {
    return getUnsyncedFilesPage(paths, maxFiles, 0);
}

String getCurrentOpenLogPath() {
    return gWriters[0].isOpen ? gWriters[0].path : String();
}

static bool gLogRotationRequested = false;

void requestLogRotation() { gLogRotationRequested = true; }

bool consumeLogRotationRequest() {
    if (!gLogRotationRequested) return false;
    gLogRotationRequested = false;
    return true;
}

// ── Gateway relay storage (Phase E) ────────────────────────────────────────
