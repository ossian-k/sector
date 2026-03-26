#include "sync.h"
#include "config.h"
#include "storage.h"
#include <WiFi.h>
#include <HTTPClient.h>
#include <SD.h>
#include <Preferences.h>
#include <time.h>

// ── Boot sync helpers ─────────────────────────────────────────────────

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

// Upload a single .log file in 500-record batches via chunked HTTP
static bool uploadLogFile(const String &filePath, const String &deviceId, const String &mac) {
    if (!isSDMounted()) return false;
    File file = SD.open(filePath, FILE_READ);
    if (!file) return false;

    int recordCount = 0;
    String batch = "";
    batch.reserve(UPLOAD_BATCH_SIZE * 140);  // ~140 bytes per record estimate
    bool success = true;

    while (file.available()) {
        char decrypted[256];
        int len = readAndDecryptRecord(file, decrypted, sizeof(decrypted));
        if (len < 0) break;

        if (batch.length() > 0) batch += "\n";
        batch += String(decrypted);
        recordCount++;

        if (recordCount % YIELD_EVERY_RECORDS == 0) {
            yield();
        }

        if (recordCount >= UPLOAD_BATCH_SIZE) {
            // Send this batch
            HTTPClient http;
            http.begin(SYNC_ENDPOINT + String("?device_id=") + deviceId + "&mac=" + mac);
            http.addHeader("Content-Type", "text/csv");
            http.setTimeout(30000);

            int httpCode = http.POST(batch);
            http.end();

            if (httpCode != 200) {
                Serial.printf("[sync] HTTP %d on batch upload\n", httpCode);
                success = false;
                break;
            }

            batch = "";
            recordCount = 0;
            delay(BATCH_DELAY_MS);  // 200ms between batches for CF free tier
            yield();
        }
    }

    // Send remaining records
    if (success && recordCount > 0) {
        HTTPClient http;
        http.begin(SYNC_ENDPOINT + String("?device_id=") + deviceId + "&mac=" + mac);
        http.addHeader("Content-Type", "text/csv");
        http.setTimeout(30000);

        int httpCode = http.POST(batch);
        http.end();

        if (httpCode != 200) {
            Serial.printf("[sync] HTTP %d on final batch upload\n", httpCode);
            success = false;
        }
    }

    file.close();
    return success;
}

int syncLogFiles(const String &deviceId, const String &mac,
                 void (*displayCallback)(const char *filename, int current, int total)) {
    if (!isSDMounted()) return 0;
    String files[32];
    int fileCount = getUnsyncedFiles(files, 32);

    if (fileCount == 0) return 0;

    Serial.printf("[sync] Found %d unsynced log file(s)\n", fileCount);

    int synced = 0;
    for (int i = 0; i < fileCount; i++) {
        // Extract filename from path for display
        int lastSlash = files[i].lastIndexOf('/');
        String filename = (lastSlash >= 0) ? files[i].substring(lastSlash + 1) : files[i];

        Serial.printf("[sync] Uploading %s\n", filename.c_str());

        if (displayCallback) {
            displayCallback(filename.c_str(), i + 1, fileCount);
        }

        if (uploadLogFile(files[i], deviceId, mac)) {
            markFileSynced(files[i]);
            synced++;
            Serial.printf("[sync] Upload OK: %s\n", filename.c_str());
        } else {
            Serial.printf("[sync] Upload FAILED: %s\n", filename.c_str());
        }
    }

    return synced;
}

// Upload a single .metrics file
static bool uploadMetricsFile(const String &filePath, const String &deviceId, const String &mac) {
    if (!isSDMounted()) return false;
    File file = SD.open(filePath, FILE_READ);
    if (!file) return false;

    String content = file.readString();
    file.close();

    if (content.length() == 0) return false;

    // Extract date from filename: /logs/YYYY-MM-DD.metrics
    int lastSlash = filePath.lastIndexOf('/');
    String filename = (lastSlash >= 0) ? filePath.substring(lastSlash + 1) : filePath;
    String date = filename.substring(0, 10);  // YYYY-MM-DD

    HTTPClient http;
    http.begin(METRICS_ENDPOINT + String("?device_id=") + deviceId + "&mac=" + mac + "&date=" + date);
    http.addHeader("Content-Type", "text/csv");
    http.setTimeout(15000);

    int httpCode = http.POST(content);
    http.end();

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

// ── Background sync state machine ────────────────────────────────────

enum SyncState {
    SYNC_IDLE,
    SYNC_SCANNING,
    SYNC_CONNECTING,
    SYNC_READING_BATCH,
    SYNC_UPLOADING,
    SYNC_CONFIRMING,
    SYNC_ADVANCING_OFFSET,
    SYNC_DISCONNECTING
};

static SyncState syncState = SYNC_IDLE;
static bool stateEntryFlag = true;
static int idleCountdownMs = 0;
static unsigned long connectStartMs = 0;

// Batch state
static String *batchBuffer = nullptr;
static uint32_t batchByteCount = 0;
static int batchRecordCount = 0;
static int bgHttpCode = 0;

// Credentials
static String bgDeviceId;
static String bgMac;
static String bgSSID;
static String bgPassword;

// NVS sync progress
static uint32_t syncOffset = 0;
static String syncDate = "";

// Public state
bool backgroundSyncActive = false;
uint32_t recordsSyncedToday = 0;

static void transitionTo(SyncState newState) {
    syncState = newState;
    stateEntryFlag = true;
    backgroundSyncActive = (newState != SYNC_IDLE);
}

static void resetToIdle() {
    idleCountdownMs = BACKGROUND_SYNC_INTERVAL_S * 1000;
    if (batchBuffer != nullptr) {
        delete batchBuffer;
        batchBuffer = nullptr;
    }
    transitionTo(SYNC_IDLE);
}

void initBackgroundSync(const String &deviceId, const String &mac, const String &ssid, const String &password) {
    bgDeviceId = deviceId;
    bgMac = mac;
    bgSSID = ssid;
    bgPassword = password;

    // Load NVS sync progress
    Preferences prefs;
    prefs.begin(NVS_NAMESPACE, true);
    syncDate = prefs.getString(NVS_KEY_SYNC_DATE, "");
    syncOffset = prefs.getUInt(NVS_KEY_SYNC_OFFSET, 0);
    prefs.end();

    // Reset offset if sync_date doesn't match today
    struct tm timeinfo;
    if (getLocalTime(&timeinfo, 0)) {
        char buf[11];
        snprintf(buf, sizeof(buf), "%04d-%02d-%02d",
                 timeinfo.tm_year + 1900, timeinfo.tm_mon + 1, timeinfo.tm_mday);
        String todayStr = String(buf);
        if (syncDate != todayStr) {
            syncDate = todayStr;
            syncOffset = 0;
            Preferences prefsW;
            prefsW.begin(NVS_NAMESPACE, false);
            prefsW.putString(NVS_KEY_SYNC_DATE, syncDate);
            prefsW.putUInt(NVS_KEY_SYNC_OFFSET, 0);
            prefsW.end();
        }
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

    Preferences prefs;
    prefs.begin(NVS_NAMESPACE, false);
    prefs.putString(NVS_KEY_SYNC_DATE, syncDate);
    prefs.putUInt(NVS_KEY_SYNC_OFFSET, 0);
    prefs.end();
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
                transitionTo(SYNC_READING_BATCH);
                return;
            }
            if (millis() - connectStartMs > BACKGROUND_SYNC_CONNECT_TIMEOUT_MS) {
                WiFi.disconnect();
                resetToIdle();
            }
            return;
        }

        case SYNC_READING_BATCH: {
            if (sdBusy) return;  // Retry next tick

            // Derive path from the tracked sync date
            String logPath = String(LOG_DIR) + "/" + syncDate + LOG_EXTENSION;

            File file = SD.open(logPath, FILE_READ);
            if (!file) {
                // File doesn't exist yet — nothing to sync
                WiFi.disconnect();
                resetToIdle();
                return;
            }

            file.seek(syncOffset);

            if (batchBuffer != nullptr) {
                delete batchBuffer;
                batchBuffer = nullptr;
            }
            batchBuffer = new String();
            batchBuffer->reserve(BACKGROUND_SYNC_BATCH_SIZE * 140);

            uint32_t startPos = file.position();
            int count = 0;

            while (file.available() && count < BACKGROUND_SYNC_BATCH_SIZE) {
                char decrypted[256];
                int len = readAndDecryptRecord(file, decrypted, sizeof(decrypted));
                if (len < 0) break;
                if (batchBuffer->length() > 0) *batchBuffer += "\n";
                *batchBuffer += String(decrypted);
                count++;
            }

            batchByteCount = file.position() - startPos;
            batchRecordCount = count;
            file.close();

            if (count == 0) {
                // Fully caught up
                delete batchBuffer;
                batchBuffer = nullptr;
                WiFi.disconnect();
                resetToIdle();
                return;
            }

            transitionTo(SYNC_UPLOADING);
            return;
        }

        case SYNC_UPLOADING: {
            if (WiFi.status() != WL_CONNECTED) {
                if (batchBuffer != nullptr) {
                    delete batchBuffer;
                    batchBuffer = nullptr;
                }
                resetToIdle();
                return;
            }

            HTTPClient http;
            http.begin(SYNC_ENDPOINT + String("?device_id=") + bgDeviceId + "&mac=" + bgMac);
            http.addHeader("Content-Type", "text/csv");
            http.setTimeout(30000);

            bgHttpCode = http.POST(*batchBuffer);
            http.end();

            transitionTo(SYNC_CONFIRMING);
            return;
        }

        case SYNC_CONFIRMING: {
            if (batchBuffer != nullptr) {
                delete batchBuffer;
                batchBuffer = nullptr;
            }
            if (bgHttpCode == 200) {
                transitionTo(SYNC_ADVANCING_OFFSET);
            } else {
                WiFi.disconnect();
                resetToIdle();
            }
            return;
        }

        case SYNC_ADVANCING_OFFSET: {
            syncOffset += batchByteCount;
            recordsSyncedToday += (uint32_t)batchRecordCount;

            Preferences prefs;
            prefs.begin(NVS_NAMESPACE, false);
            prefs.putUInt(NVS_KEY_SYNC_OFFSET, syncOffset);
            prefs.end();

            // Immediately attempt the next batch without disconnecting
            transitionTo(SYNC_READING_BATCH);
            return;
        }

        case SYNC_DISCONNECTING: {
            WiFi.disconnect();
            resetToIdle();
            return;
        }
    }
}
