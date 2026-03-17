#include "sync.h"
#include "config.h"
#include "storage.h"
#include <WiFi.h>
#include <HTTPClient.h>
#include <SD.h>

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
static bool uploadLogFile(const String &filePath, const String &deviceId) {
    File file = SD.open(filePath, FILE_READ);
    if (!file) return false;

    int recordCount = 0;
    String batch = "";
    batch.reserve(UPLOAD_BATCH_SIZE * 140);  // ~140 bytes per record estimate
    bool success = true;

    while (file.available()) {
        String line = file.readStringUntil('\n');
        if (line.length() == 0) continue;

        if (batch.length() > 0) batch += "\n";
        batch += line;
        recordCount++;

        if (recordCount % YIELD_EVERY_RECORDS == 0) {
            yield();
        }

        if (recordCount >= UPLOAD_BATCH_SIZE) {
            // Send this batch
            HTTPClient http;
            http.begin(SYNC_ENDPOINT);
            http.addHeader("Content-Type", "text/csv");
            http.addHeader("X-Device-ID", deviceId);
            http.setTimeout(30000);

            int httpCode = http.POST(batch);
            http.end();

            if (httpCode != 200) {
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
        http.begin(SYNC_ENDPOINT);
        http.addHeader("Content-Type", "text/csv");
        http.addHeader("X-Device-ID", deviceId);
        http.setTimeout(30000);

        int httpCode = http.POST(batch);
        http.end();

        if (httpCode != 200) {
            success = false;
        }
    }

    file.close();
    return success;
}

int syncLogFiles(const String &deviceId,
                 void (*displayCallback)(const char *filename, int current, int total)) {
    String files[32];
    int fileCount = getUnsyncedFiles(files, 32);

    if (fileCount == 0) return 0;

    int synced = 0;
    for (int i = 0; i < fileCount; i++) {
        // Extract filename from path for display
        int lastSlash = files[i].lastIndexOf('/');
        String filename = (lastSlash >= 0) ? files[i].substring(lastSlash + 1) : files[i];

        if (displayCallback) {
            displayCallback(filename.c_str(), i + 1, fileCount);
        }

        if (uploadLogFile(files[i], deviceId)) {
            markFileSynced(files[i]);
            synced++;
        }
    }

    return synced;
}

// Upload a single .metrics file
static bool uploadMetricsFile(const String &filePath, const String &deviceId) {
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
    http.begin(METRICS_ENDPOINT);
    http.addHeader("Content-Type", "text/csv");
    http.addHeader("X-Device-ID", deviceId);
    http.addHeader("X-Date", date);
    http.setTimeout(15000);

    int httpCode = http.POST(content);
    http.end();

    return httpCode == 200;
}

int syncMetricsFiles(const String &deviceId) {
    String files[32];
    int fileCount = getUnsyncedMetricsFiles(files, 32);

    int synced = 0;
    for (int i = 0; i < fileCount; i++) {
        if (uploadMetricsFile(files[i], deviceId)) {
            synced++;
        }
    }

    return synced;
}
