#include "storage.h"
#include "config.h"
#include <SD.h>
#include <SPI.h>
#include <string.h>
#include <time.h>

#ifndef UNIT_TEST
#include "mbedtls/aes.h"
#include "mbedtls/md.h"
#include "esp_random.h"

static const size_t AES_IV_LEN = 16;

// Key bytes stored at initEncryption time, used to init CTR/HMAC per file
static uint8_t aesKeyBytes[ENCRYPTION_KEY_LEN];

// Write-path AES-CTR + HMAC state (per open file, reset on openLogFile)
static mbedtls_aes_context     aesCtrCtx;
static uint8_t                 ctrNonceCounter[AES_IV_LEN];
static uint8_t                 ctrStreamBlock[AES_IV_LEN];
static size_t                  ctrOffset = 0;
static mbedtls_md_context_t    hmacCtx;

// Read-path AES-CTR state (for readAndDecryptRecord, reset on first call per file)
static mbedtls_aes_context     aesCtrReadCtx;
static uint8_t                 ctrReadCounter[AES_IV_LEN];
static uint8_t                 ctrReadStreamBlock[AES_IV_LEN];
static size_t                  ctrReadOffset    = 0;
static int32_t                 ctrReadTotal     = -1;  // -1 = uninitialized
static int32_t                 ctrReadCurrent   = 0;
#endif

// On-disk binary record size and version byte
static const size_t  RECORD_BYTES   = 68;
static const uint8_t RECORD_VERSION = 0x02;

static SPIClass spiSD(FSPI);
static int64_t lastLoggedEpochMs = -1;
static uint32_t nextRecordSequence = 1;
static String storageDeviceId;
#ifdef UNIT_TEST
static bool sdMounted = true;
#else
static bool sdMounted = false;
static File logFile;
static String openLogPath;
static unsigned long lastLogFlushMs = 0;
static bool logOpenDiagnosticsReported = false;
#endif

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

volatile bool sdBusy = false;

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

static bool containsPath(const String *paths, int count, const String &candidate) {
    for (int i = 0; i < count; i++) {
        if (paths[i] == candidate) {
            return true;
        }
    }
    return false;
}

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

#ifndef UNIT_TEST
static bool tryWriteProbeFile(const String &probePath, size_t *bytesWrittenOut = nullptr) {
    static const char kProbePayload[] = "smoke-123\n";
    const size_t expectedLen = sizeof(kProbePayload) - 1;
    size_t bytesWritten = 0;
    File probeFile = SD.open(probePath.c_str(), FILE_WRITE);
    const bool opened = static_cast<bool>(probeFile);
    if (probeFile) {
        bytesWritten = probeFile.write(
            reinterpret_cast<const uint8_t *>(kProbePayload), expectedLen);
        probeFile.close();
        if (bytesWritten != expectedLen) {
            Serial.printf("probe write failed: path='%s' bytes=%u\n",
                          probePath.c_str(),
                          static_cast<unsigned int>(bytesWritten));
            SD.remove(probePath.c_str());
            if (bytesWrittenOut) {
                *bytesWrittenOut = bytesWritten;
            }
            return false;
        }

        File readFile = SD.open(probePath.c_str(), FILE_READ);
        if (!readFile) {
            Serial.printf("probe read open failed: path='%s'\n", probePath.c_str());
            SD.remove(probePath.c_str());
            if (bytesWrittenOut) {
                *bytesWrittenOut = bytesWritten;
            }
            return false;
        }

        char buf[32] = {};
        const size_t readLen = readFile.readBytes(buf, sizeof(buf) - 1);
        readFile.close();
        const bool readOk = (readLen == expectedLen) && (strcmp(buf, kProbePayload) == 0);
        if (!readOk) {
            Serial.printf("probe readback failed: path='%s' bytes=%u data='%s'\n",
                          probePath.c_str(),
                          static_cast<unsigned int>(readLen),
                          buf);
            SD.remove(probePath.c_str());
            if (bytesWrittenOut) {
                *bytesWrittenOut = bytesWritten;
            }
            return false;
        }

        if (!SD.remove(probePath.c_str())) {
            Serial.printf("probe delete failed: path='%s'\n", probePath.c_str());
            if (bytesWrittenOut) {
                *bytesWrittenOut = bytesWritten;
            }
            return false;
        }
    } else {
        Serial.printf("probe open failed: path='%s'\n", probePath.c_str());
    }
    if (bytesWrittenOut) {
        *bytesWrittenOut = bytesWritten;
    }
    return opened && bytesWritten == expectedLen;
}
#endif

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

// ── Binary parsing helpers (for readAndDecryptRecord) ────────────────────────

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

static int binaryRecordToCsv(const uint8_t *pt, char *outBuf, size_t outBufLen) {
    const uint8_t version  = readU8(pt, 0);
    if (version != RECORD_VERSION) {
        return -1;
    }
    uint32_t seq      = readU32(pt, 1);
    int64_t  epochMs  = readI64(pt, 5);
    int32_t  lat7     = readI32(pt, 13);
    int32_t  lon7     = readI32(pt, 17);
    int16_t  alt      = readI16(pt, 21);
    uint16_t spd10    = readU16(pt, 23);
    uint16_t hdg10    = readU16(pt, 25);
    uint8_t  sats     = readU8 (pt, 27);
    int16_t  hdop10   = readI16(pt, 28);
    uint8_t  valid    = readU8 (pt, 30);
    int16_t  maxG     = readI16(pt, 31);
    int16_t  maxLatG  = readI16(pt, 33);
    uint16_t rmsVib   = readU16(pt, 35);
    int16_t  avgG     = readI16(pt, 37);
    int16_t  ax       = readI16(pt, 39);
    int16_t  ay       = readI16(pt, 41);
    int16_t  az       = readI16(pt, 43);
    int16_t  gx       = readI16(pt, 45);
    int16_t  gy       = readI16(pt, 47);
    int16_t  gz       = readI16(pt, 49);
    int16_t  longG    = readI16(pt, 51);
    int16_t  latG     = readI16(pt, 53);
    int16_t  vertG    = readI16(pt, 55);
    int16_t  yaw      = readI16(pt, 57);
    int16_t  mountYaw   = readI16(pt, 59);
    int16_t  mountRoll  = readI16(pt, 61);
    int16_t  mountPitch = readI16(pt, 63);
    uint8_t  mountBits  = readU8 (pt, 65);
    int16_t  peakJerk   = readI16(pt, 66);

    char timestamp[32];
    formatEpochMsIso8601(epochMs, timestamp, sizeof(timestamp));

    int n = snprintf(outBuf, outBufLen,
        "%lu,%s,%.7f,%.7f,%.1f,%.1f,%.1f,%d,%.1f,%.3f,%.3f,%.4f,%.3f,%d,"
        "%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%u,%.3f",
        (unsigned long)seq, timestamp,
        (double)lat7 / 1e7, (double)lon7 / 1e7,
        (float)alt, spd10 / 10.0f, hdg10 / 10.0f,
        (int)sats, hdop10 / 10.0f,
        maxG / 1000.0f, maxLatG / 1000.0f,
        rmsVib / 10000.0f, avgG / 1000.0f,
        (int)valid,
        ax / 1000.0f, ay / 1000.0f, az / 1000.0f,
        gx / 10.0f, gy / 10.0f, gz / 10.0f,
        longG / 1000.0f, latG / 1000.0f, vertG / 1000.0f,
        yaw / 10.0f, mountYaw / 10.0f,
        mountRoll / 100.0f, mountPitch / 100.0f,
        (unsigned int)mountBits, peakJerk / 1000.0f);
    return (n > 0 && n < (int)outBufLen) ? n : -1;
}

// ── SD init ───────────────────────────────────────────────────────────────────

bool initSD() {
    sdMounted = false;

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

    static const uint32_t kSdRetryHz[] = { 4000000, 1000000, 400000 };
    for (size_t i = 0; i < (sizeof(kSdRetryHz) / sizeof(kSdRetryHz[0])); i++) {
        const uint32_t frequencyHz = kSdRetryHz[i];
        SD.end();

        if (SD.begin(SD_CS_PIN, spiSD, frequencyHz)) {
            sdMounted = true;
#ifndef UNIT_TEST
            Serial.printf("SD init succeeded at %lu Hz\n", (unsigned long)frequencyHz);
#endif
            return true;
        }

#ifndef UNIT_TEST
        Serial.printf("SD init failed at %lu Hz\n", (unsigned long)frequencyHz);
        delay(SD_RETRY_DELAY_MS);
#endif
    }

    return false;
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
#ifdef UNIT_TEST
    return true;
#else
    if (!sdMounted) return false;
    const String rootDir = getStorageRootDir();
    const String logDir = getTypeDir("log");
    const String probePaths[] = {
        String("/boot_probe.tmp"),
        rootDir + "/boot_probe.tmp",
        logDir + "/boot_probe.tmp",
    };

    bool allPassed = true;
    for (const String &probePath : probePaths) {
        const bool ok = tryWriteProbeFile(probePath);
        Serial.printf("probe path result: path='/sd%s' ok=%d\n",
                      probePath.c_str(),
                      ok ? 1 : 0);
        if (!ok) {
            allPassed = false;
        }
    }
    return allPassed;
#endif
}

String getLogPath(int year, uint8_t month, uint8_t day, uint8_t hour, uint32_t bootSessionId) {
    const String logDir = getTypeDir("log");
    char buf[96];
    if (bootSessionId == 0) {
        snprintf(buf, sizeof(buf), "%s/%04d-%02d-%02d-%02d%s",
                 logDir.c_str(), year, month, day, hour, LOG_EXTENSION);
    } else {
        snprintf(buf, sizeof(buf), "%s/%04d-%02d-%02d-%02d-b%08lu%s",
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
            snprintf(buf, sizeof(buf), "%s/%04d-%02d-%02d-%02d-c%03u%s",
                     logDir.c_str(), year, month, day, hour,
                     static_cast<unsigned int>(collision), LOG_EXTENSION);
        } else {
            snprintf(buf, sizeof(buf), "%s/%04d-%02d-%02d-%02d-b%08lu-c%03u%s",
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

String getUploadManifestPath() {
    return getStorageRootDir() + "/upload_manifest.jsonl";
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

    const String probePath = logDir + "/open_probe.tmp";
    size_t probeBytesWritten = 0;
    const bool probeOpenOk = tryWriteProbeFile(probePath, &probeBytesWritten);

    Serial.printf(
        "openLogFile diag: root='%s' had=%d mkdir=%d now=%d log='%s' had=%d mkdir=%d now=%d probe='%s' open=%d write=%u\n",
        rootDir.c_str(), hadRootDir ? 1 : 0, mkdirRootOk ? 1 : 0, hasRootDirNow ? 1 : 0,
        logDir.c_str(), hadLogDir ? 1 : 0, mkdirLogOk ? 1 : 0, hasLogDirNow ? 1 : 0,
        probePath.c_str(), probeOpenOk ? 1 : 0, (unsigned int)probeBytesWritten);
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

    // Set up HMAC-SHA256 context (re-started per file in openLogFile)
    mbedtls_md_init(&hmacCtx);
    if (mbedtls_md_setup(&hmacCtx,
                         mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 1) != 0) {
        return false;
    }

    // Set up read-path AES context
    mbedtls_aes_init(&aesCtrReadCtx);
    ctrReadTotal = -1;

    return true;
}

// Finalize HMAC and close the current log file. Called from closeLogFile()
// and from openLogFile() when switching to a new path.
static void finalizeAndCloseLogFile() {
    if (!logFile) return;
    uint8_t hmac[32];
    mbedtls_md_hmac_finish(&hmacCtx, hmac);
    logFile.write(hmac, 32);
    logFile.flush();
    logFile.close();
}
#else
bool initEncryption(const String &aesKeyHex) {
    (void)aesKeyHex;
    return true;
}
#endif

// ── Log file management ───────────────────────────────────────────────────────

bool openLogFile(const String &logPath) {
#ifdef UNIT_TEST
    return true;
#else
    if (logFile && openLogPath == logPath) {
        return true;
    }
    if (logFile) {
        finalizeAndCloseLogFile();
    }

    const bool fileExists = SD.exists(logPath.c_str());
    logFile = SD.open(logPath, fileExists ? FILE_APPEND : FILE_WRITE);
    if (!logFile) {
        reportLogOpenDiagnostics();
        openLogPath = "";
        return false;
    }
    openLogPath = logPath;
    lastLogFlushMs = millis();

    if (logFile.size() == 0) {
        // New file: generate random IV, write it, initialize CTR and HMAC
        uint8_t iv[AES_IV_LEN];
        esp_fill_random(iv, AES_IV_LEN);
        logFile.write(iv, AES_IV_LEN);

        mbedtls_aes_init(&aesCtrCtx);
        mbedtls_aes_setkey_enc(&aesCtrCtx, aesKeyBytes, ENCRYPTION_KEY_LEN * 8);
        memcpy(ctrNonceCounter, iv, AES_IV_LEN);
        memset(ctrStreamBlock, 0, AES_IV_LEN);
        ctrOffset = 0;

        mbedtls_md_hmac_starts(&hmacCtx, aesKeyBytes, ENCRYPTION_KEY_LEN);
        mbedtls_md_hmac_update(&hmacCtx, iv, AES_IV_LEN);
    } else {
        // Non-empty file opened unexpectedly — per-boot-session filenames
        // should prevent this, but refuse to append to avoid CTR reuse.
        Serial.printf("openLogFile: non-empty file %s — refusing to append\n",
                      logPath.c_str());
        logFile.close();
        openLogPath = "";
        return false;
    }
    return true;
#endif
}

void flushLogFile() {
#ifndef UNIT_TEST
    if (logFile) {
        logFile.flush();
        lastLogFlushMs = millis();
    }
#endif
}

void closeLogFile() {
#ifndef UNIT_TEST
    if (logFile) {
        finalizeAndCloseLogFile();
    }
    openLogPath = "";
    lastLogFlushMs = 0;
#endif
}

// ── writeRecord ───────────────────────────────────────────────────────────────

bool writeRecord(const String &logPath, const GPSRecord &gps, const AccelSummary &accel) {
    if (!sdMounted) return false;
#ifdef UNIT_TEST
    File file = SD.open(logPath, FILE_APPEND);
    if (!file) return false;
#else
    (void)logPath;
    if (!logFile) return false;
#endif

    int64_t epochMs = 0;
    if (buildRecordEpochMs(gps, epochMs)) {
        if (lastLoggedEpochMs >= 0 && epochMs <= lastLoggedEpochMs) {
            epochMs = lastLoggedEpochMs + LOOP_INTERVAL_MS;
        }
        lastLoggedEpochMs = epochMs;
    } else {
#ifdef UNIT_TEST
        file.close();
#endif
        return false;
    }

    uint32_t seq = nextRecordSequence++;

    // Build 66-byte packed binary record
    uint8_t pt[RECORD_BYTES];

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
    writeI16(pt, 31, (int16_t)((accel.valid ? accel.max_g_force    : 0.0f) * 1000.0f));
    writeI16(pt, 33, (int16_t)((accel.valid ? accel.max_lateral_g  : 0.0f) * 1000.0f));
    writeU16(pt, 35, (uint16_t)((accel.valid ? accel.rms_vibration : 0.0f) * 10000.0f));
    writeI16(pt, 37, (int16_t)((accel.valid ? accel.avg_g_force    : 0.0f) * 1000.0f));
    writeI16(pt, 39, (int16_t)((accel.valid ? accel.avg_x          : 0.0f) * 1000.0f));
    writeI16(pt, 41, (int16_t)((accel.valid ? accel.avg_y          : 0.0f) * 1000.0f));
    writeI16(pt, 43, (int16_t)((accel.valid ? accel.avg_z          : 0.0f) * 1000.0f));
    writeI16(pt, 45, (int16_t)((accel.valid ? accel.gyro_x         : 0.0f) * 10.0f));
    writeI16(pt, 47, (int16_t)((accel.valid ? accel.gyro_y         : 0.0f) * 10.0f));
    writeI16(pt, 49, (int16_t)((accel.valid ? accel.gyro_z         : 0.0f) * 10.0f));
    writeI16(pt, 51, (int16_t)((accel.valid ? accel.longitudinal_g : 0.0f) * 1000.0f));
    writeI16(pt, 53, (int16_t)((accel.valid ? accel.lateral_g      : 0.0f) * 1000.0f));
    writeI16(pt, 55, (int16_t)((accel.valid ? accel.vertical_g     : 0.0f) * 1000.0f));
    writeI16(pt, 57, (int16_t)((accel.valid ? accel.yaw_rate_dps   : 0.0f) * 10.0f));
    writeI16(pt, 59, (int16_t)((accel.valid ? accel.mount_yaw_offset_deg   : 0.0f) * 10.0f));
    writeI16(pt, 61, (int16_t)((accel.valid ? accel.mount_roll_offset_deg  : 0.0f) * 100.0f));
    writeI16(pt, 63, (int16_t)((accel.valid ? accel.mount_pitch_offset_deg : 0.0f) * 100.0f));
    writeU8 (pt, 65, accel.valid ? accel.mount_status_bits : 0);
    writeI16(pt, 66, (int16_t)((accel.valid ? accel.peak_jerk : 0.0f) * 1000.0f));

#ifdef UNIT_TEST
    // Native test build: write raw binary (no encryption)
    file.write(pt, RECORD_BYTES);
    file.close();
#else
    // Device build: AES-CTR encrypt and update HMAC
    uint8_t ct[RECORD_BYTES];
    mbedtls_aes_crypt_ctr(&aesCtrCtx, RECORD_BYTES,
                          &ctrOffset, ctrNonceCounter, ctrStreamBlock, pt, ct);
    mbedtls_md_hmac_update(&hmacCtx, ct, RECORD_BYTES);
    logFile.write(ct, RECORD_BYTES);

    unsigned long nowMs = millis();
    if ((unsigned long)(nowMs - lastLogFlushMs) >= LOG_FLUSH_INTERVAL_MS) {
        logFile.flush();
        lastLogFlushMs = nowMs;
    }
#endif

    return true;
}

// ── readAndDecryptRecord ──────────────────────────────────────────────────────

#ifdef UNIT_TEST
int readAndDecryptRecord(File &file, char *outBuf, size_t outBufLen) {
    // Native test build: read raw 66-byte binary record, decode to CSV
    uint8_t pt[RECORD_BYTES];
    if (file.read(pt, RECORD_BYTES) != (int)RECORD_BYTES) return -1;
    return binaryRecordToCsv(pt, outBuf, outBufLen);
}
#else
int readAndDecryptRecord(File &file, char *outBuf, size_t outBufLen) {
    // File format: [16-byte IV][66*N bytes ciphertext][optional 32-byte HMAC]
    // Missing trailing HMAC is tolerated so power-loss-truncated files can still be read.
    if (file.position() == 0) {
        // First call for this file: read IV, initialize read-path CTR state
        uint8_t iv[AES_IV_LEN];
        if (file.read(iv, AES_IV_LEN) != (int)AES_IV_LEN) return -1;

        uint32_t fileSize  = file.size();
        if (fileSize < AES_IV_LEN) return -1;
        uint32_t remainder = fileSize - (uint32_t)AES_IV_LEN;
        if (remainder % RECORD_BYTES == 32) {
            ctrReadTotal = (int32_t)((remainder - 32) / RECORD_BYTES);
        } else if (remainder % RECORD_BYTES == 0) {
            ctrReadTotal = (int32_t)(remainder / RECORD_BYTES);
        } else {
            return -1;
        }
        ctrReadCurrent = 0;

        mbedtls_aes_setkey_enc(&aesCtrReadCtx, aesKeyBytes, ENCRYPTION_KEY_LEN * 8);
        memcpy(ctrReadCounter, iv, AES_IV_LEN);
        memset(ctrReadStreamBlock, 0, AES_IV_LEN);
        ctrReadOffset = 0;
    }

    if (ctrReadCurrent >= ctrReadTotal) return -1;  // EOF

    uint8_t ct[RECORD_BYTES];
    if (file.read(ct, RECORD_BYTES) != (int)RECORD_BYTES) return -1;

    uint8_t pt[RECORD_BYTES];
    mbedtls_aes_crypt_ctr(&aesCtrReadCtx, RECORD_BYTES,
                          &ctrReadOffset, ctrReadCounter, ctrReadStreamBlock, ct, pt);
    ctrReadCurrent++;

    return binaryRecordToCsv(pt, outBuf, outBufLen);
}
#endif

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

int getUnsyncedFiles(String *paths, int maxFiles) {
    return getUnsyncedFilesPage(paths, maxFiles, 0);
}

bool getNextUnsyncedClosedLogFile(String *pathOut, const String &activeLogPath) {
    if (pathOut == nullptr) return false;
    *pathOut = "";

    String paths[16];
    for (int skip = 0;; skip += 16) {
        int count = getUnsyncedFilesPage(paths, 16, skip);
        if (count <= 0) {
            return false;
        }
        for (int i = 0; i < count; i++) {
            if (paths[i].length() == 0) continue;
            if (activeLogPath.length() > 0 && paths[i] == activeLogPath) continue;
            *pathOut = paths[i];
            return true;
        }
    }
}

String getCurrentOpenLogPath() {
#ifdef UNIT_TEST
    return String();
#else
    return openLogPath;
#endif
}
