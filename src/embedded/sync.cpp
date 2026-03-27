#include "sync.h"
#include "config.h"
#include "storage.h"
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <SD.h>
#include <Preferences.h>
#include <time.h>
#include <ctype.h>

bool connectWiFi(const String &ssid, const String &password) {
    WiFi.mode(WIFI_STA);
    WiFi.begin(ssid.c_str(), password.c_str());

    unsigned long start = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - start < WIFI_CONNECT_TIMEOUT_MS) {
        delay(250);
    }

    return WiFi.status() == WL_CONNECTED;
}

void disconnectWiFi() {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
}

static const char *httpErrorToString(int httpCode) {
    switch (httpCode) {
        case -1: return "connection refused";
        case -2: return "send header failed";
        case -3: return "send payload failed";
        case -4: return "not connected";
        case -5: return "connection lost";
        case -6: return "no stream";
        case -7: return "no HTTP server";
        case -8: return "too little RAM";
        case -9: return "encoding";
        case -10: return "stream write";
        case -11: return "read timeout";
        default: return "unknown transport error";
    }
}

static void addSyncHeaders(HTTPClient &http) {
    http.addHeader("Content-Type", "text/csv");
    if (String(SYNC_API_KEY).length() > 0) {
        http.addHeader("X-API-Key", SYNC_API_KEY);
    }
}

struct SyncBatchResult {
    bool ok = false;
    bool reachedEof = false;
    bool hadData = false;
    int inserted = 0;
    int skipped = 0;
    uint32_t bytesAdvanced = 0;
    int recordsUploaded = 0;
    String responseBody;
};

static uint32_t syncOffset = 0;
static String syncDate = "";

static String buildLogPathForDate(const String &date) {
    return String(LOG_DIR) + "/" + date + LOG_EXTENSION;
}

static bool extractLogDateFromPath(const String &path, String &dateOut) {
    int lastSlash = path.lastIndexOf('/');
    String filename = (lastSlash >= 0) ? path.substring(lastSlash + 1) : path;
    if (!filename.endsWith(LOG_EXTENSION) || filename.length() < 14) {
        return false;
    }

    String date = filename.substring(0, 10);
    if (date.length() != 10 || date[4] != '-' || date[7] != '-') {
        return false;
    }

    dateOut = date;
    return true;
}

static String inferActiveLogPathFromFiles(String *files, int fileCount, String &dateOut) {
    String bestPath;
    String bestDate;

    for (int i = 0; i < fileCount; i++) {
        String candidateDate;
        if (!extractLogDateFromPath(files[i], candidateDate)) {
            continue;
        }
        if (bestPath.length() == 0 || candidateDate > bestDate) {
            bestPath = files[i];
            bestDate = candidateDate;
        }
    }

    if (bestPath.length() > 0) {
        dateOut = bestDate;
    }
    return bestPath;
}

static String getTodayDateString() {
    struct tm timeinfo = {};
    if (!getLocalTime(&timeinfo, 0)) {
        return String();
    }

    char buf[11];
    snprintf(buf, sizeof(buf), "%04d-%02d-%02d",
             timeinfo.tm_year + 1900, timeinfo.tm_mon + 1, timeinfo.tm_mday);
    return String(buf);
}

static void loadSyncProgress() {
    Preferences prefs;
    prefs.begin(NVS_NAMESPACE, true);
    syncDate = prefs.getString(NVS_KEY_SYNC_DATE, "");
    syncOffset = prefs.getUInt(NVS_KEY_SYNC_OFFSET, 0);
    prefs.end();
}

static void persistSyncProgress() {
    Preferences prefs;
    prefs.begin(NVS_NAMESPACE, false);
    prefs.putString(NVS_KEY_SYNC_DATE, syncDate);
    prefs.putUInt(NVS_KEY_SYNC_OFFSET, syncOffset);
    prefs.end();
}

static bool extractJsonInt(const String &json, const char *key, int &valueOut) {
    String pattern = String("\"") + key + "\"";
    const char *jsonStr = json.c_str();
    const char *keyPosPtr = strstr(jsonStr, pattern.c_str());
    if (keyPosPtr == nullptr) return false;
    size_t keyPos = (size_t)(keyPosPtr - jsonStr);

    const char *colonPosPtr = strchr(jsonStr + keyPos + pattern.length(), ':');
    if (colonPosPtr == nullptr) return false;
    size_t colonPos = (size_t)(colonPosPtr - jsonStr);

    size_t pos = colonPos + 1;
    while (pos < json.length() && isspace((unsigned char)json[pos])) {
        pos++;
    }
    if (pos >= json.length()) return false;

    bool negative = false;
    if (json[pos] == '-') {
        negative = true;
        pos++;
    }
    if (pos >= json.length() || !isdigit((unsigned char)json[pos])) {
        return false;
    }

    long value = 0;
    while (pos < json.length() && isdigit((unsigned char)json[pos])) {
        value = (value * 10L) + (json[pos] - '0');
        pos++;
    }

    valueOut = negative ? -(int)value : (int)value;
    return true;
}

static bool parseSyncResponseBody(const String &body, int &insertedOut, int &skippedOut) {
    if (body.length() == 0) return false;
    return extractJsonInt(body, "inserted", insertedOut) &&
           extractJsonInt(body, "skipped", skippedOut);
}

static int postCsv(const String &url, const String &body, uint32_t timeoutMs, uint8_t maxAttempts,
                   String *responseBody = nullptr) {
    int lastCode = 0;

    for (uint8_t attempt = 1; attempt <= maxAttempts; attempt++) {
        WiFiClientSecure client;
        client.setInsecure();

        HTTPClient http;
        http.begin(client, url);
        http.useHTTP10(true);
        addSyncHeaders(http);
        http.setTimeout((int)timeoutMs);

        lastCode = http.POST(reinterpret_cast<uint8_t *>(const_cast<char *>(body.c_str())), body.length());
        if (responseBody != nullptr) {
            *responseBody = http.getString();
        }
        http.end();

        if (lastCode == 200) {
            return lastCode;
        }

        if (lastCode < 0) {
            Serial.printf("[sync] HTTP transport error %d (%s), body=%u bytes, attempt %u/%u\n",
                          lastCode, httpErrorToString(lastCode), (unsigned)body.length(), attempt, maxAttempts);
            if (attempt < maxAttempts) {
                delay(1000 * attempt);
                continue;
            }
        }

        return lastCode;
    }

    return lastCode;
}

static SyncBatchResult uploadLogBatch(const String &logPath, uint32_t startOffset, int batchSize,
                                      const String &deviceId, const String &mac) {
    SyncBatchResult result = {};
    if (!isSDMounted()) return result;

    Serial.printf("[sync] Active log path=%s startOffset=%lu batchSize=%d\n",
                  logPath.c_str(), (unsigned long)startOffset, batchSize);

    File file = SD.open(logPath, FILE_READ);
    if (!file) {
        Serial.printf("[sync] Failed to open log: %s\n", logPath.c_str());
        return result;
    }

    file.seek(startOffset);
    if (!file.available()) {
        result.ok = true;
        result.reachedEof = true;
        file.close();
        if (startOffset == 0) {
            Serial.printf("[sync] Empty log file, skipping upload: %s\n", logPath.c_str());
        }
        return result;
    }

    String batch;
    batch.reserve(batchSize * 140);
    uint32_t batchStart = file.position();

    while (file.available() && result.recordsUploaded < batchSize) {
        char decrypted[256];
        int len = readAndDecryptRecord(file, decrypted, sizeof(decrypted));
        if (len < 0) break;

        if (batch.length() > 0) batch += "\n";
        batch += String(decrypted);
        result.recordsUploaded++;

        if (result.recordsUploaded % YIELD_EVERY_RECORDS == 0) {
            yield();
        }
    }

    result.bytesAdvanced = file.position() - batchStart;
    result.reachedEof = !file.available();
    result.hadData = (result.recordsUploaded > 0);
    file.close();

    if (!result.hadData) {
        result.ok = true;
        return result;
    }

    const String url = String(SYNC_ENDPOINT) + "?device_id=" + deviceId + "&mac=" + mac;
    int httpCode = postCsv(url, batch, 30000, 3, &result.responseBody);
    Serial.printf("[sync] Worker response JSON: %s\n",
                  result.responseBody.length() > 0 ? result.responseBody.c_str() : "<empty>");

    if (httpCode != 200) {
        if (httpCode > 0) {
            Serial.printf("[sync] HTTP %d on batch upload\n", httpCode);
        }
        return result;
    }

    if (!parseSyncResponseBody(result.responseBody, result.inserted, result.skipped)) {
        Serial.printf("[sync] Sync response invalid: missing numeric inserted/skipped\n");
        return result;
    }

    if ((result.inserted + result.skipped) != result.recordsUploaded) {
        Serial.printf("[sync] Sync response invalid: inserted(%d) + skipped(%d) != recordsUploaded(%d)\n",
                      result.inserted, result.skipped, result.recordsUploaded);
        return result;
    }

    result.ok = true;
    Serial.printf("[sync] Batch confirmed: records=%d inserted=%d skipped=%d bytesAdvanced=%lu reachedEof=%d\n",
                  result.recordsUploaded, result.inserted, result.skipped,
                  (unsigned long)result.bytesAdvanced, result.reachedEof ? 1 : 0);
    return result;
}

int syncLogFiles(const String &deviceId, const String &mac,
                 void (*displayCallback)(const char *filename, int current, int total)) {
    if (!isSDMounted()) return 0;

    loadSyncProgress();
    String today = getTodayDateString();
    if (today.length() > 0 && syncDate != today) {
        syncDate = today;
        syncOffset = 0;
        persistSyncProgress();
    }

    String files[32];
    int fileCount = getUnsyncedFiles(files, 32);
    if (fileCount == 0) return 0;

    Serial.printf("[sync] Found %d unsynced log file(s)\n", fileCount);
    String activeLogPath = syncDate.length() > 0 ? buildLogPathForDate(syncDate) : String();
    bool activePathPresent = false;
    for (int i = 0; i < fileCount; i++) {
        if (files[i] == activeLogPath) {
            activePathPresent = true;
            break;
        }
    }
    if (!activePathPresent) {
        String inferredDate;
        String inferredPath = inferActiveLogPathFromFiles(files, fileCount, inferredDate);
        if (inferredPath.length() > 0) {
            activeLogPath = inferredPath;
            if (syncDate != inferredDate) {
                syncDate = inferredDate;
                syncOffset = 0;
                persistSyncProgress();
            }
            Serial.printf("[sync] Boot sync inferred active log: date=%s path=%s offset=%lu\n",
                          syncDate.c_str(), activeLogPath.c_str(), (unsigned long)syncOffset);
        }
    }

    int synced = 0;
    for (int i = 0; i < fileCount; i++) {
        int lastSlash = files[i].lastIndexOf('/');
        String filename = (lastSlash >= 0) ? files[i].substring(lastSlash + 1) : files[i];

        Serial.printf("[sync] Uploading %s\n", filename.c_str());
        if (displayCallback) {
            displayCallback(filename.c_str(), i + 1, fileCount);
        }

        if (files[i] == activeLogPath) {
            Serial.printf("[sync] Current-day incremental sync: date=%s path=%s startingOffset=%lu\n",
                          syncDate.c_str(), files[i].c_str(), (unsigned long)syncOffset);

            bool currentDayOk = true;
            bool uploadedData = false;
            while (true) {
                SyncBatchResult batch = uploadLogBatch(files[i], syncOffset, UPLOAD_BATCH_SIZE, deviceId, mac);
                if (!batch.ok) {
                    currentDayOk = false;
                    break;
                }
                if (!batch.hadData) {
                    break;
                }

                uploadedData = true;
                syncOffset += batch.bytesAdvanced;
                persistSyncProgress();
                Serial.printf("[sync] Current-day progress: records=%d bytesAdvanced=%lu finalOffset=%lu\n",
                              batch.recordsUploaded,
                              (unsigned long)batch.bytesAdvanced,
                              (unsigned long)syncOffset);

                if (batch.reachedEof) {
                    break;
                }

                delay(BATCH_DELAY_MS);
                yield();
            }

            if (currentDayOk && uploadedData) {
                synced++;
                Serial.printf("[sync] Upload OK: %s (final offset %lu)\n",
                              filename.c_str(), (unsigned long)syncOffset);
            } else if (currentDayOk) {
                Serial.printf("[sync] No new data uploaded: %s (offset %lu)\n",
                              filename.c_str(), (unsigned long)syncOffset);
            } else {
                Serial.printf("[sync] Upload FAILED: %s (offset remains %lu)\n",
                              filename.c_str(), (unsigned long)syncOffset);
            }
            continue;
        }

        bool uploadOk = true;
        uint32_t immutableOffset = 0;
        bool sawData = false;

        while (true) {
            SyncBatchResult batch = uploadLogBatch(files[i], immutableOffset, UPLOAD_BATCH_SIZE, deviceId, mac);
            if (!batch.ok) {
                uploadOk = false;
                break;
            }
            if (!batch.hadData) {
                break;
            }

            sawData = true;
            immutableOffset += batch.bytesAdvanced;
            Serial.printf("[sync] Immutable log progress: path=%s records=%d bytesAdvanced=%lu offset=%lu\n",
                          files[i].c_str(), batch.recordsUploaded,
                          (unsigned long)batch.bytesAdvanced, (unsigned long)immutableOffset);

            if (batch.reachedEof) {
                break;
            }

            delay(BATCH_DELAY_MS);
            yield();
        }

        if (!sawData) {
            Serial.printf("[sync] No uploadable immutable data: %s\n", filename.c_str());
            continue;
        }

        if (uploadOk && markFileSynced(files[i])) {
            synced++;
            Serial.printf("[sync] Upload OK: %s\n", filename.c_str());
        } else if (uploadOk) {
            Serial.printf("[sync] Upload FAILED: %s (archive rename failed)\n", filename.c_str());
        } else {
            Serial.printf("[sync] Upload FAILED: %s\n", filename.c_str());
        }
    }

    return synced;
}

static bool uploadMetricsFile(const String &filePath, const String &deviceId, const String &mac) {
    if (!isSDMounted()) return false;
    File file = SD.open(filePath, FILE_READ);
    if (!file) return false;

    String content = file.readString();
    file.close();
    if (content.length() == 0) return false;

    int lastSlash = filePath.lastIndexOf('/');
    String filename = (lastSlash >= 0) ? filePath.substring(lastSlash + 1) : filePath;
    String date = filename.substring(0, 10);

    const String url = String(METRICS_ENDPOINT) + "?device_id=" + deviceId + "&mac=" + mac + "&date=" + date;
    int httpCode = postCsv(url, content, 15000, 3);
    return httpCode == 200;
}

int syncMetricsFiles(const String &deviceId, const String &mac) {
    if (!isSDMounted()) return 0;
    String files[32];
    int fileCount = getUnsyncedMetricsFiles(files, 32);

    int synced = 0;
    for (int i = 0; i < fileCount; i++) {
        if (uploadMetricsFile(files[i], deviceId, mac)) {
            synced++;
        }
    }

    return synced;
}

enum SyncState {
    SYNC_IDLE,
    SYNC_SCANNING,
    SYNC_CONNECTING,
    SYNC_UPLOADING_BATCH,
    SYNC_DISCONNECTING
};

static SyncState syncState = SYNC_IDLE;
static bool stateEntryFlag = true;
static int idleCountdownMs = 0;
static unsigned long connectStartMs = 0;
static SyncBatchResult lastBatchResult = {};

static String bgDeviceId;
static String bgMac;
static String bgSSID;
static String bgPassword;

bool backgroundSyncActive = false;
uint32_t recordsSyncedToday = 0;

static void transitionTo(SyncState newState) {
    syncState = newState;
    stateEntryFlag = true;
    backgroundSyncActive = (newState != SYNC_IDLE);
}

static void resetToIdle() {
    idleCountdownMs = BACKGROUND_SYNC_INTERVAL_S * 1000;
    lastBatchResult = {};
    transitionTo(SYNC_IDLE);
}

void initBackgroundSync(const String &deviceId, const String &mac, const String &ssid, const String &password) {
    bgDeviceId = deviceId;
    bgMac = mac;
    bgSSID = ssid;
    bgPassword = password;

    loadSyncProgress();

    String todayStr = getTodayDateString();
    if (todayStr.length() > 0 && syncDate != todayStr) {
        syncDate = todayStr;
        syncOffset = 0;
        persistSyncProgress();
    }

    recordsSyncedToday = 0;
    resetToIdle();
}

void resetSyncOffset(int year, uint8_t month, uint8_t day) {
    char buf[11];
    snprintf(buf, sizeof(buf), "%04d-%02d-%02d", year, month, day);
    syncDate = String(buf);
    syncOffset = 0;
    recordsSyncedToday = 0;
    persistSyncProgress();
}

void ensureSyncDate(int year, uint8_t month, uint8_t day) {
    char buf[11];
    snprintf(buf, sizeof(buf), "%04d-%02d-%02d", year, month, day);
    String desiredDate = String(buf);
    if (syncDate != desiredDate) {
        resetSyncOffset(year, month, day);
    }
}

void syncTick() {
    if (!isSDMounted()) {
        if (backgroundSyncActive) {
            resetToIdle();
        }
        return;
    }

    switch (syncState) {
        case SYNC_IDLE: {
            if (idleCountdownMs > 0) {
                idleCountdownMs -= LOOP_INTERVAL_MS;
            }
            if (idleCountdownMs <= 0) {
                transitionTo(SYNC_SCANNING);
            }
            return;
        }

        case SYNC_SCANNING: {
            if (stateEntryFlag) {
                stateEntryFlag = false;
                WiFi.scanNetworks(/*async=*/true, /*show_hidden=*/false);
                return;
            }

            int scanResult = WiFi.scanComplete();
            if (scanResult == WIFI_SCAN_RUNNING) {
                return;
            }

            bool found = false;
            if (scanResult > 0) {
                for (int i = 0; i < scanResult; i++) {
                    if (WiFi.SSID(i) == bgSSID) {
                        found = true;
                        break;
                    }
                }
            }

            WiFi.scanDelete();
            if (found) {
                transitionTo(SYNC_CONNECTING);
            } else {
                resetToIdle();
            }
            return;
        }

        case SYNC_CONNECTING: {
            if (stateEntryFlag) {
                stateEntryFlag = false;
                WiFi.begin(bgSSID.c_str(), bgPassword.c_str());
                connectStartMs = millis();
                return;
            }

            if (WiFi.status() == WL_CONNECTED) {
                transitionTo(SYNC_UPLOADING_BATCH);
                return;
            }

            if (millis() - connectStartMs > BACKGROUND_SYNC_CONNECT_TIMEOUT_MS) {
                WiFi.disconnect();
                resetToIdle();
            }
            return;
        }

        case SYNC_UPLOADING_BATCH: {
            if (sdBusy) return;

            if (WiFi.status() != WL_CONNECTED) {
                resetToIdle();
                return;
            }

            if (syncDate.length() == 0) {
                transitionTo(SYNC_DISCONNECTING);
                return;
            }

            String logPath = buildLogPathForDate(syncDate);
            Serial.printf("[sync] Background sync date=%s path=%s startingOffset=%lu\n",
                          syncDate.c_str(), logPath.c_str(), (unsigned long)syncOffset);
            lastBatchResult = uploadLogBatch(logPath, syncOffset, BACKGROUND_SYNC_BATCH_SIZE, bgDeviceId, bgMac);

            if (!lastBatchResult.ok) {
                Serial.printf("[sync] Background sync failed, finalOffset=%lu\n", (unsigned long)syncOffset);
                transitionTo(SYNC_DISCONNECTING);
                return;
            }

            if (!lastBatchResult.hadData) {
                Serial.printf("[sync] Background sync caught up, finalOffset=%lu\n", (unsigned long)syncOffset);
                transitionTo(SYNC_DISCONNECTING);
                return;
            }

            syncOffset += lastBatchResult.bytesAdvanced;
            recordsSyncedToday += (uint32_t)lastBatchResult.recordsUploaded;
            persistSyncProgress();
            Serial.printf("[sync] Background batch committed: records=%d bytesAdvanced=%lu finalOffset=%lu\n",
                          lastBatchResult.recordsUploaded,
                          (unsigned long)lastBatchResult.bytesAdvanced,
                          (unsigned long)syncOffset);

            if (lastBatchResult.reachedEof) {
                transitionTo(SYNC_DISCONNECTING);
            } else {
                delay(BATCH_DELAY_MS);
            }
            return;
        }

        case SYNC_DISCONNECTING: {
            WiFi.disconnect();
            resetToIdle();
            return;
        }
    }
}
