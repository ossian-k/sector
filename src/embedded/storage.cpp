#include "storage.h"
#include "config.h"
#include <SD.h>
#include <SPI.h>
#include <time.h>

#ifndef UNIT_TEST
#include "mbedtls/gcm.h"
#include "esp_random.h"
static mbedtls_gcm_context gcmCtx;
static uint8_t nonceSalt[GCM_NONCE_SALT_LEN];
static uint32_t nonceCounter = 0;
#endif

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
    // getLocalTime() gives only second resolution and millis() % 1000 is not
    // aligned to the RTC second boundary, causing uneven gaps. Dead-reckoning
    // produces clean 100ms-spaced timestamps for IMU-only records.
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
    return SD.exists(path.c_str());
}

bool initSD() {
    sdMounted = false;

    // Put the SPI bus into a clean idle state before the SD library probes CMD0.
    pinMode(SD_CS_PIN, OUTPUT);
    digitalWrite(SD_CS_PIN, HIGH);
    pinMode(SD_CLK_PIN, OUTPUT);
    digitalWrite(SD_CLK_PIN, LOW);
    pinMode(SD_MOSI_PIN, OUTPUT);
    digitalWrite(SD_MOSI_PIN, HIGH);
    pinMode(SD_MISO_PIN, INPUT_PULLUP);

    spiSD.begin(SD_CLK_PIN, SD_MISO_PIN, SD_MOSI_PIN, SD_CS_PIN);

#ifndef UNIT_TEST
    delay(SD_INIT_DELAY_MS);
#endif

    static const uint32_t kSdRetryHz[] = { 400000, 1000000, 4000000 };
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
    const String metricsDir = getTypeDir("metrics");

    if (!SD.exists(rootDir.c_str()) && !SD.mkdir(rootDir.c_str())) {
        return false;
    }
    if (!SD.exists(logDir.c_str()) && !SD.mkdir(logDir.c_str())) {
        return false;
    }
    if (!SD.exists(metricsDir.c_str()) && !SD.mkdir(metricsDir.c_str())) {
        return false;
    }
    return true;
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

String getMetricsPath(int year, uint8_t month, uint8_t day) {
    const String metricsDir = getTypeDir("metrics");
    char buf[96];
    snprintf(buf, sizeof(buf), "%s/%04d-%02d-%02d%s", metricsDir.c_str(), year, month, day, METRICS_EXTENSION);
    return String(buf);
}

String getUploadManifestPath() {
    return getStorageRootDir() + "/upload_manifest.jsonl";
}

#ifndef UNIT_TEST
bool initEncryption(const String &aesKeyHex) {
    if (aesKeyHex.length() != 32) return false;

    uint8_t keyBytes[ENCRYPTION_KEY_LEN];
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
        keyBytes[i] = (uint8_t)((hv << 4) | lv);
    }

    mbedtls_gcm_init(&gcmCtx);
    int ret = mbedtls_gcm_setkey(&gcmCtx, MBEDTLS_CIPHER_ID_AES,
                                  keyBytes, ENCRYPTION_KEY_LEN * 8);
    if (ret != 0) return false;

    esp_fill_random(nonceSalt, GCM_NONCE_SALT_LEN);
    nonceCounter = 0;
    return true;
}

static void buildNonce(uint8_t nonce[GCM_NONCE_LEN]) {
    time_t now = time(nullptr);
    nonce[0] = (now >> 24) & 0xFF;
    nonce[1] = (now >> 16) & 0xFF;
    nonce[2] = (now >>  8) & 0xFF;
    nonce[3] = (now      ) & 0xFF;
    memcpy(&nonce[4], nonceSalt, GCM_NONCE_SALT_LEN);
    // XOR last byte with counter low byte to disambiguate within same second
    nonce[11] ^= (nonceCounter & 0xFF);
    nonceCounter++;
}
#else
bool initEncryption(const String &aesKeyHex) {
    (void)aesKeyHex;
    return true;
}
#endif

bool openLogFile(const String &logPath) {
#ifdef UNIT_TEST
    return true;
#else
    if (logFile && openLogPath == logPath) {
        return true;
    }
    if (logFile) {
        logFile.flush();
        logFile.close();
    }
    logFile = SD.open(logPath, FILE_APPEND);
    if (logFile) {
        openLogPath = logPath;
        lastLogFlushMs = millis();
    } else {
        openLogPath = "";
    }
    return (bool)logFile;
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
        logFile.flush();
        logFile.close();
    }
    openLogPath = "";
    lastLogFlushMs = 0;
#endif
}

bool writeRecord(const String &logPath, const GPSRecord &gps, const AccelSummary &accel) {
    if (!sdMounted) return false;
#ifdef UNIT_TEST
    File file = SD.open(logPath, FILE_APPEND);
    if (!file) return false;
#else
    (void)logPath;
    if (!logFile) return false;
#endif

    char timestamp[32];
    int64_t epochMs = 0;
    if (buildRecordEpochMs(gps, epochMs)) {
        if (lastLoggedEpochMs >= 0 && epochMs <= lastLoggedEpochMs) {
            epochMs = lastLoggedEpochMs + LOOP_INTERVAL_MS;
        }
        lastLoggedEpochMs = epochMs;
        formatEpochMsIso8601(epochMs, timestamp, sizeof(timestamp));
    } else {
        return false;
    }

    uint32_t seq = nextRecordSequence++;

    char plaintext[256];
    int ptLen = snprintf(plaintext, sizeof(plaintext),
                "%lu,%s,%.7f,%.7f,%.1f,%.1f,%.1f,%d,%.1f,%.3f,%.3f,%.4f,%.3f,%d,%.4f,%.4f,%.4f",
                (unsigned long)seq, timestamp,
                gps.latitude, gps.longitude,
                gps.altitude_m, gps.speed_mph, gps.heading_deg,
                gps.satellites, gps.hdop,
                accel.valid ? accel.max_g_force : 0.0f,
                accel.valid ? accel.max_lateral_g : 0.0f,
                accel.valid ? accel.rms_vibration : 0.0f,
                accel.valid ? accel.avg_g_force : 0.0f,
                gps.gps_valid ? 1 : 0,
                accel.valid ? accel.avg_x : 0.0f,
                accel.valid ? accel.avg_y : 0.0f,
                accel.valid ? accel.avg_z : 0.0f);
    if (ptLen < 0 || ptLen >= (int)sizeof(plaintext)) {
#ifdef UNIT_TEST
        file.close();
#endif
        return false;
    }

#ifdef UNIT_TEST
    // Native test build: write raw CSV so existing tests remain valid
    file.printf("%s\n", plaintext);
#else
    // Device build: encrypt with AES-128-GCM
    uint8_t nonce[GCM_NONCE_LEN];
    buildNonce(nonce);

    // Build length-prefixed plaintext: [uint16_le csvLen][CSV bytes]
    uint8_t ptWithLen[2 + 256];
    ptWithLen[0] = (uint8_t)(ptLen & 0xFF);
    ptWithLen[1] = (uint8_t)((ptLen >> 8) & 0xFF);
    memcpy(&ptWithLen[2], plaintext, ptLen);
    size_t totalPtLen = 2 + (size_t)ptLen;

    uint8_t ciphertext[2 + 256];
    uint8_t tag[GCM_TAG_LEN];

    mbedtls_gcm_crypt_and_tag(
        &gcmCtx,
        MBEDTLS_GCM_ENCRYPT,
        totalPtLen,
        nonce, GCM_NONCE_LEN,
        nullptr, 0,
        ptWithLen,
        ciphertext,
        GCM_TAG_LEN, tag
    );

    // On-disk layout:
    // [2 bytes: total_ct_len LE][12 bytes: nonce][total_ct_len bytes: ciphertext][16 bytes: tag]
    uint8_t ctLenBuf[2];
    ctLenBuf[0] = (uint8_t)(totalPtLen & 0xFF);
    ctLenBuf[1] = (uint8_t)((totalPtLen >> 8) & 0xFF);

    logFile.write(ctLenBuf, 2);
    logFile.write(nonce, GCM_NONCE_LEN);
    logFile.write(ciphertext, totalPtLen);
    logFile.write(tag, GCM_TAG_LEN);

    unsigned long nowMs = millis();
    if ((unsigned long)(nowMs - lastLogFlushMs) >= LOG_FLUSH_INTERVAL_MS) {
        logFile.flush();
        lastLogFlushMs = nowMs;
    }
#endif

#ifdef UNIT_TEST
    file.close();
#endif
    return true;
}

#ifdef UNIT_TEST
int readAndDecryptRecord(File &file, char *outBuf, size_t outBufLen) {
    // Native test build: read raw CSV line (no encryption)
    String line = file.readStringUntil('\n');
    if (line.length() == 0) return -1;
    size_t len = line.length();
    if (len >= outBufLen) len = outBufLen - 1;
    memcpy(outBuf, line.c_str(), len);
    outBuf[len] = '\0';
    return (int)len;
}
#else
int readAndDecryptRecord(File &file, char *outBuf, size_t outBufLen) {
    // On-disk layout:
    // [2 bytes: total_ct_len LE][12 bytes: nonce][total_ct_len bytes: ciphertext][16 bytes: tag]

    uint8_t ctLenBuf[2];
    if (file.read(ctLenBuf, 2) != 2) return -1;  // EOF
    uint16_t ctLen = (uint16_t)ctLenBuf[0] | ((uint16_t)ctLenBuf[1] << 8);

    uint8_t nonce[GCM_NONCE_LEN];
    if (file.read(nonce, GCM_NONCE_LEN) != GCM_NONCE_LEN) return -1;

    // ctLen is at most 2 + 255 = 257 bytes
    if (ctLen > 2 + 255) return -1;
    uint8_t ciphertext[2 + 255];
    if (file.read(ciphertext, ctLen) != (int)ctLen) return -1;

    uint8_t tag[GCM_TAG_LEN];
    if (file.read(tag, GCM_TAG_LEN) != GCM_TAG_LEN) return -1;

    uint8_t decrypted[2 + 255];
    if (mbedtls_gcm_auth_decrypt(
            &gcmCtx,
            ctLen,
            nonce, GCM_NONCE_LEN,
            nullptr, 0,
            tag, GCM_TAG_LEN,
            ciphertext, decrypted) != 0) {
        Serial.println("GCM auth failed — record skipped");
        return -1;
    }

    // First 2 bytes are the little-endian CSV length
    uint16_t csvLen = (uint16_t)decrypted[0] | ((uint16_t)decrypted[1] << 8);
    if (csvLen >= outBufLen || csvLen + 2 > ctLen) return -1;

    memcpy(outBuf, &decrypted[2], csvLen);
    outBuf[csvLen] = '\0';
    return (int)csvLen;
}
#endif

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
    return countMatchesInDir(fallbackDir);
}

int countSyncedFiles() {
    if (!sdMounted) return 0;
    const String primaryDir = getTypeDir("metrics");
    const String fallbackDir = String(LOG_DIR);

    auto countMatchesInDir = [&](const String &dirPath) -> int {
        if (!pathExists(dirPath)) return 0;
        int dirCount = 0;
        File dir = SD.open(dirPath);
        if (!dir) return 0;

        File entry;
        while ((entry = dir.openNextFile())) {
            if (String(entry.name()).endsWith(METRICS_EXTENSION)) {
                dirCount++;
            }
            entry.close();
        }
        dir.close();
        return dirCount;
    };

    int count = countMatchesInDir(primaryDir);
    if (count > 0) return count;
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

int getUnsyncedMetricsFilesPage(String *paths, int maxFiles, int skipFiles) {
    const String dirs[] = { getTypeDir("metrics"), String(LOG_DIR) };
    return getFilesPageAcrossDirs(METRICS_EXTENSION, paths, maxFiles, skipFiles, dirs, 2);
}

int getUnsyncedMetricsFiles(String *paths, int maxFiles) {
    return getUnsyncedMetricsFilesPage(paths, maxFiles, 0);
}

String getCurrentOpenLogPath() {
#ifdef UNIT_TEST
    return String();
#else
    return openLogPath;
#endif
}
