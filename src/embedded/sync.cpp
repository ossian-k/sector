#include "sync.h"
#include "config.h"
#include "power.h"
#include "storage.h"
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <SD.h>
#include <Preferences.h>
#include <ctype.h>
#ifndef UNIT_TEST
#include <esp_system.h>
#endif

namespace {

enum UploadState {
    UPLOAD_PENDING,
    UPLOAD_PUT_OK,
    UPLOAD_COMMITTED
};

struct UploadEntry {
    String path;
    String type;
    UploadState state = UPLOAD_PENDING;
    uint32_t sizeBytes = 0;
    int retryCount = 0;
    String sessionId;
    String objectKey;
    String putUrl;
    String lastError;
};

struct UploadAssignment {
    bool hasUpload = false;
    String sessionId;
    String objectKey;
    String putUrl;
};

struct SyncRunStats {
    unsigned long startedAtMs = 0;
    unsigned long sessionMs = 0;
    unsigned long putMs = 0;
    unsigned long commitMs = 0;
    unsigned long uploadedBytes = 0;
};

static const int MAX_UPLOAD_ENTRIES = 256;
static const int SYNC_FILE_BATCH_SIZE = 32;
static const int SYNC_CONTROL_BATCH_SIZE = 8;
static UploadEntry gUploadEntries[MAX_UPLOAD_ENTRIES];
static uint8_t gSyncUploadBuffer[SYNC_UPLOAD_BUFFER_SIZE];

static unsigned long getFreeHeapBytes() {
#ifdef UNIT_TEST
    return 0;
#else
    return (unsigned long)esp_get_free_heap_size();
#endif
}

static bool extractJsonString(const String &json, const char *key, String &valueOut) {
    String pattern = String("\"") + key + "\":\"";
    int start = json.indexOf(pattern.c_str());
    if (start < 0) return false;
    start += (int)pattern.length();
    int end = json.indexOf("\"", (unsigned int)start);
    if (end < 0) return false;
    valueOut = json.substring((unsigned int)start, (unsigned int)end);
    return true;
}

static bool extractJsonStringFromRange(const String &json, int startPos, int endPos, const char *key, String &valueOut) {
    if (startPos < 0 || endPos <= startPos || startPos >= json.length()) return false;

    String pattern = String("\"") + key + "\":\"";
    int start = json.indexOf(pattern.c_str(), (unsigned int)startPos);
    if (start < 0 || start >= endPos) return false;

    start += (int)pattern.length();
    int end = json.indexOf("\"", (unsigned int)start);
    if (end < 0 || end > endPos) return false;

    valueOut = json.substring((unsigned int)start, (unsigned int)end);
    return true;
}

static bool extractJsonUInt(const String &json, const char *key, uint32_t &valueOut) {
    String pattern = String("\"") + key + "\":";
    int start = json.indexOf(pattern.c_str());
    if (start < 0) return false;
    start += (int)pattern.length();
    while (start < json.length() && isspace((unsigned char)json[start])) start++;
    if (start >= json.length() || !isdigit((unsigned char)json[start])) return false;

    unsigned long value = 0;
    while (start < json.length() && isdigit((unsigned char)json[start])) {
        value = (value * 10UL) + (unsigned long)(json[start] - '0');
        start++;
    }
    valueOut = (uint32_t)value;
    return true;
}

static UploadState parseUploadState(const String &raw) {
    if (raw == "put_ok") return UPLOAD_PUT_OK;
    if (raw == "committed") return UPLOAD_COMMITTED;
    return UPLOAD_PENDING;
}

static const char *uploadStateToString(UploadState state) {
    switch (state) {
        case UPLOAD_PUT_OK: return "put_ok";
        case UPLOAD_COMMITTED: return "committed";
        case UPLOAD_PENDING:
        default: return "pending";
    }
}

static String escapeJson(const String &value) {
    String out;
    for (size_t i = 0; i < value.length(); i++) {
        char c = value[i];
        if (c == '\\' || c == '"') {
            out += '\\';
        }
        out += c;
    }
    return out;
}

static bool appendManifestEntry(const UploadEntry &entry) {
    const String manifestPath = getUploadManifestPath();
    if (!SD.exists(manifestPath.c_str())) {
        File createFile = SD.open(manifestPath, FILE_WRITE);
        if (!createFile) return false;
        createFile.close();
    }

    File file = SD.open(manifestPath, FILE_APPEND);
    if (!file) return false;

    String line = String("{\"path\":\"") + escapeJson(entry.path) +
                  "\",\"type\":\"" + entry.type +
                  "\",\"state\":\"" + uploadStateToString(entry.state) +
                  "\",\"size_bytes\":" + String((unsigned long)entry.sizeBytes).c_str() +
                  ",\"retry_count\":" + String((unsigned long)entry.retryCount).c_str() +
                  ",\"session_id\":\"" + escapeJson(entry.sessionId) +
                  "\",\"object_key\":\"" + escapeJson(entry.objectKey) +
                  "\",\"last_error\":\"" + escapeJson(entry.lastError) + "\"}\n";
    file.printf("%s", line.c_str());
    file.close();
    return true;
}

static int findEntryIndex(UploadEntry *entries, int entryCount, const String &path, const String &type) {
    for (int i = 0; i < entryCount; i++) {
        if (entries[i].path == path && entries[i].type == type) {
            return i;
        }
    }
    return -1;
}

static int loadManifestEntries(UploadEntry *entries, int maxEntries) {
    const String manifestPath = getUploadManifestPath();
    if (!SD.exists(manifestPath.c_str())) {
        return 0;
    }

    File file = SD.open(manifestPath, FILE_READ);
    if (!file) return 0;

    int entryCount = 0;
    while (file.available()) {
        String line = file.readStringUntil('\n');
        if (line.length() == 0) continue;

        UploadEntry parsed = {};
        if (!extractJsonString(line, "path", parsed.path) ||
            !extractJsonString(line, "type", parsed.type)) {
            continue;
        }

        String state;
        extractJsonString(line, "state", state);
        parsed.state = parseUploadState(state);
        extractJsonUInt(line, "size_bytes", parsed.sizeBytes);
        uint32_t retries = 0;
        extractJsonUInt(line, "retry_count", retries);
        parsed.retryCount = (int)retries;
        extractJsonString(line, "session_id", parsed.sessionId);
        extractJsonString(line, "object_key", parsed.objectKey);
        extractJsonString(line, "last_error", parsed.lastError);

        int idx = findEntryIndex(entries, entryCount, parsed.path, parsed.type);
        if (idx >= 0) {
            entries[idx] = parsed;
        } else if (entryCount < maxEntries) {
            entries[entryCount++] = parsed;
        }
    }

    file.close();
    return entryCount;
}

static void reconcileLocalFiles(const String &type, String *paths, int fileCount,
                                UploadEntry *entries, int &entryCount) {
    for (int i = 0; i < fileCount && entryCount < MAX_UPLOAD_ENTRIES; i++) {
        int idx = findEntryIndex(entries, entryCount, paths[i], type);
        if (idx >= 0) continue;

        File file = SD.open(paths[i], FILE_READ);
        if (!file) continue;

        UploadEntry entry = {};
        entry.path = paths[i];
        entry.type = type;
        entry.state = UPLOAD_PENDING;
        entry.sizeBytes = file.size();
        file.close();
        entries[entryCount++] = entry;
        appendManifestEntry(entry);
    }
}

static void recordFailure(UploadEntry &entry, const String &error) {
    Serial.printf("Sync %s failed for %s: %s (retry %d)\n",
                  entry.type.c_str(), entry.path.c_str(), error.c_str(), entry.retryCount + 1);
    entry.retryCount++;
    entry.lastError = error;
    appendManifestEntry(entry);
}

static void addJsonHeaders(HTTPClient &http) {
    http.addHeader("Content-Type", "application/json");
    if (String(SYNC_API_KEY).length() > 0) {
        http.addHeader("X-API-Key", SYNC_API_KEY);
    }
}

static int postJson(const String &url, const String &body, String *responseBody) {
    WiFiClientSecure client;
    client.setInsecure();

    HTTPClient http;
    http.begin(client, url);
    http.setTimeout(SYNC_HTTP_TIMEOUT_MS);
    addJsonHeaders(http);

    int code = http.POST(reinterpret_cast<uint8_t *>(const_cast<char *>(body.c_str())), body.length());
    if (responseBody != nullptr) {
        *responseBody = http.getString();
    }
    http.end();
    return code;
}

static bool requestUploadAssignment(const String &deviceId, const String &mac,
                                    UploadEntry &entry, UploadAssignment &assignmentOut) {
    Serial.printf("Sync %s requesting session for %s (%lu bytes)\n",
                  entry.type.c_str(), entry.path.c_str(), (unsigned long)entry.sizeBytes);

    String body = String("{\"device_id\":\"") + escapeJson(deviceId) +
                  "\",\"mac\":\"" + escapeJson(mac) +
                  "\",\"files\":[{\"path\":\"" + escapeJson(entry.path) +
                  "\",\"type\":\"" + entry.type +
                  "\",\"size_bytes\":" + String((unsigned long)entry.sizeBytes).c_str() +
                  ",\"mtime_epoch\":0}]}";

    String response;
    int code = postJson(SYNC_SESSION_ENDPOINT, body, &response);
    if (code != 200) {
        Serial.printf("Sync %s session request failed for %s: HTTP %d\n",
                      entry.type.c_str(), entry.path.c_str(), code);
        entry.lastError = "session_failed";
        appendManifestEntry(entry);
        return false;
    }

    extractJsonString(response, "session_id", assignmentOut.sessionId);
    assignmentOut.hasUpload = extractJsonString(response, "put_url", assignmentOut.putUrl);
    extractJsonString(response, "object_key", assignmentOut.objectKey);

    if (!assignmentOut.hasUpload) {
        Serial.printf("Sync %s already committed upstream for %s (session %s)\n",
                      entry.type.c_str(), entry.path.c_str(), assignmentOut.sessionId.c_str());
        entry.state = UPLOAD_COMMITTED;
        entry.sessionId = assignmentOut.sessionId;
        entry.objectKey = assignmentOut.objectKey;
        entry.lastError = "";
        appendManifestEntry(entry);
    } else {
        Serial.printf("Sync %s received upload assignment for %s (session %s)\n",
                      entry.type.c_str(), entry.path.c_str(), assignmentOut.sessionId.c_str());
    }

    return true;
}

static bool parseUrl(const String &url, String &hostOut, String &pathOut, uint16_t &portOut) {
    const String prefix = "https://";
    if (!url.startsWith(prefix.c_str())) return false;

    String remainder = url.substring((unsigned int)prefix.length());
    int hostEnd = remainder.indexOf("/");
    if (hostEnd < 0) return false;

    hostOut = remainder.substring(0, (unsigned int)hostEnd);
    pathOut = remainder.substring((unsigned int)hostEnd);
    portOut = 443;
    return hostOut.length() > 0 && pathOut.length() > 0;
}

static bool uploadFileToSignedUrl(const String &putUrl, const String &filePath) {
    String host;
    String path;
    uint16_t port = 443;
    if (!parseUrl(putUrl, host, path, port)) {
        Serial.printf("Sync upload URL parse failed for %s\n", filePath.c_str());
        return false;
    }

    File file = SD.open(filePath, FILE_READ);
    if (!file) {
        Serial.printf("Sync file open failed for %s\n", filePath.c_str());
        return false;
    }

    const unsigned long fileSize = (unsigned long)file.size();
    Serial.printf("Sync uploading %s to %s:%u (%lu bytes)\n",
                  filePath.c_str(), host.c_str(), port, fileSize);
    Serial.printf("Sync upload heap before %s: %lu bytes free\n",
                  filePath.c_str(), getFreeHeapBytes());

    WiFiClientSecure client;
    client.setInsecure();
    unsigned long connectStartMs = millis();
    if (!client.connect(host.c_str(), port)) {
        Serial.printf("Sync TLS connect failed for %s\n", filePath.c_str());
        file.close();
        return false;
    }
    unsigned long connectMs = millis() - connectStartMs;

    client.print(String("PUT ") + path + " HTTP/1.1\r\n");
    client.print(String("Host: ") + host + "\r\n");
    client.print(String("Content-Length: ") + String(fileSize).c_str() + "\r\n");
    client.print("Connection: close\r\n\r\n");

    unsigned long uploadStartMs = millis();
    while (file.available()) {
        serviceStatusLed();
        int readBytes = file.read(gSyncUploadBuffer, sizeof(gSyncUploadBuffer));
        if (readBytes <= 0) {
            Serial.printf("Sync read failed while uploading %s\n", filePath.c_str());
            file.close();
            client.stop();
            return false;
        }
        if (client.write(gSyncUploadBuffer, (size_t)readBytes) != (size_t)readBytes) {
            Serial.printf("Sync socket write failed while uploading %s\n", filePath.c_str());
            file.close();
            client.stop();
            return false;
        }
    }
    file.close();
    unsigned long uploadMs = millis() - uploadStartMs;

    unsigned long responseStartMs = millis();
    String statusLine = client.readStringUntil('\n');
    unsigned long responseMs = millis() - responseStartMs;
    client.stop();
    const bool ok =
        statusLine.indexOf("200") >= 0 || statusLine.indexOf("201") >= 0 || statusLine.indexOf("204") >= 0;
    double kibPerSec = 0.0;
    if (uploadMs > 0) {
        kibPerSec = ((double)fileSize / 1024.0) / ((double)uploadMs / 1000.0);
    }
    Serial.printf("Sync upload timing for %s: connect=%lums upload=%lums response=%lums throughput=%.1f KiB/s buffer=%d\n",
                  filePath.c_str(), connectMs, uploadMs, responseMs, kibPerSec, SYNC_UPLOAD_BUFFER_SIZE);
    Serial.printf("Sync upload %s for %s: %s\n",
                  ok ? "succeeded" : "failed", filePath.c_str(), statusLine.c_str());
    return ok;
}

static bool parseBatchAssignmentForPath(const String &response, const String &path, UploadAssignment &assignmentOut) {
    assignmentOut = UploadAssignment();
    if (!extractJsonString(response, "session_id", assignmentOut.sessionId)) {
        return false;
    }

    String pathPattern = String("\"path\":\"") + escapeJson(path) + "\"";
    int pathPos = response.indexOf(pathPattern.c_str());
    if (pathPos < 0) {
        return false;
    }

    int objectStart = response.substring(0, (unsigned int)pathPos).lastIndexOf('{');
    int objectEnd = response.indexOf("}", (unsigned int)pathPos);
    if (objectStart < 0 || objectEnd < 0 || objectEnd <= objectStart) {
        return false;
    }

    if (!extractJsonStringFromRange(response, objectStart, objectEnd, "object_key", assignmentOut.objectKey)) {
        return false;
    }

    assignmentOut.hasUpload = extractJsonStringFromRange(response, objectStart, objectEnd, "put_url", assignmentOut.putUrl);
    return true;
}

static int requestUploadAssignmentsBatch(const String &deviceId, const String &mac,
                                         const String &type, UploadEntry **entries, int entryCount) {
    if (entryCount <= 0) return 0;

    String body = String("{\"device_id\":\"") + escapeJson(deviceId) +
                  "\",\"mac\":\"" + escapeJson(mac) + "\",\"files\":[";
    for (int i = 0; i < entryCount; i++) {
        UploadEntry &entry = *entries[i];
        Serial.printf("Sync %s requesting session for %s (%lu bytes)\n",
                      type.c_str(), entry.path.c_str(), (unsigned long)entry.sizeBytes);
        if (i > 0) body += ",";
        body += String("{\"path\":\"") + escapeJson(entry.path) +
                "\",\"type\":\"" + entry.type +
                "\",\"size_bytes\":" + String((unsigned long)entry.sizeBytes).c_str() +
                ",\"mtime_epoch\":0}";
    }
    body += "]}";

    String response;
    int code = postJson(SYNC_SESSION_ENDPOINT, body, &response);
    if (code != 200) {
        for (int i = 0; i < entryCount; i++) {
            UploadEntry &entry = *entries[i];
            Serial.printf("Sync %s session request failed for %s: HTTP %d\n",
                          type.c_str(), entry.path.c_str(), code);
            entry.lastError = "session_failed";
            appendManifestEntry(entry);
        }
        return 0;
    }

    int readyCount = 0;
    for (int i = 0; i < entryCount; i++) {
        UploadEntry &entry = *entries[i];
        UploadAssignment assignment = {};
        if (!parseBatchAssignmentForPath(response, entry.path, assignment)) {
            entry.lastError = "session_parse_failed";
            appendManifestEntry(entry);
            continue;
        }

        entry.sessionId = assignment.sessionId;
        entry.objectKey = assignment.objectKey;
        entry.putUrl = assignment.putUrl;
        entry.lastError = "";

        if (!assignment.hasUpload) {
            Serial.printf("Sync %s already committed upstream for %s (session %s)\n",
                          type.c_str(), entry.path.c_str(), entry.sessionId.c_str());
            entry.state = UPLOAD_COMMITTED;
            appendManifestEntry(entry);
            continue;
        }

        Serial.printf("Sync %s received upload assignment for %s (session %s)\n",
                      type.c_str(), entry.path.c_str(), entry.sessionId.c_str());
        entries[readyCount++] = &entry;
    }
    return readyCount;
}

static bool commitUploadBatch(const String &deviceId, const String &type, UploadEntry **entries, int entryCount) {
    if (entryCount <= 0) return true;

    const String sessionId = entries[0]->sessionId;
    String body = String("{\"device_id\":\"") + escapeJson(deviceId) +
                  "\",\"session_id\":\"" + escapeJson(sessionId) +
                  "\",\"files\":[";
    for (int i = 0; i < entryCount; i++) {
        UploadEntry &entry = *entries[i];
        Serial.printf("Sync %s committing %s (session %s)\n",
                      type.c_str(), entry.path.c_str(), entry.sessionId.c_str());
        if (i > 0) body += ",";
        body += String("{\"path\":\"") + escapeJson(entry.path) +
                "\",\"object_key\":\"" + escapeJson(entry.objectKey) +
                "\",\"size_bytes\":" + String((unsigned long)entry.sizeBytes).c_str() + "}";
    }
    body += "]}";

    int code = postJson(SYNC_COMMIT_ENDPOINT, body, nullptr);
    if (code != 200) {
        for (int i = 0; i < entryCount; i++) {
            Serial.printf("Sync %s commit failed for %s: HTTP %d\n",
                          type.c_str(), entries[i]->path.c_str(), code);
        }
        return false;
    }

    for (int i = 0; i < entryCount; i++) {
        UploadEntry &entry = *entries[i];
        entry.state = UPLOAD_COMMITTED;
        entry.lastError = "";
        appendManifestEntry(entry);
        Serial.printf("Sync %s committed %s successfully\n",
                      type.c_str(), entry.path.c_str());
    }
    return true;
}

static int syncEntriesOfType(const String &deviceId, const String &mac, const String &type,
                             int totalLocalFiles,
                             int (*listFilesPage)(String *paths, int maxFiles, int skipFiles),
                             void (*displayCallback)(const char *filename, int current, int total)) {
    if (!isSDMounted()) {
        Serial.printf("Sync %s skipped: SD not mounted\n", type.c_str());
        return 0;
    }

    for (int i = 0; i < MAX_UPLOAD_ENTRIES; i++) {
        gUploadEntries[i] = UploadEntry();
    }
    int entryCount = loadManifestEntries(gUploadEntries, MAX_UPLOAD_ENTRIES);
    String files[SYNC_FILE_BATCH_SIZE];
    for (int offset = 0; offset < totalLocalFiles && entryCount < MAX_UPLOAD_ENTRIES; offset += SYNC_FILE_BATCH_SIZE) {
        int fileCount = listFilesPage(files, SYNC_FILE_BATCH_SIZE, offset);
        if (fileCount <= 0) {
            break;
        }
        reconcileLocalFiles(type, files, fileCount, gUploadEntries, entryCount);
    }

    int synced = 0;
    int total = 0;
    SyncRunStats stats = {};
    stats.startedAtMs = millis();
    for (int i = 0; i < entryCount; i++) {
        if (gUploadEntries[i].type == type && gUploadEntries[i].state != UPLOAD_COMMITTED) {
            total++;
        }
    }

    Serial.printf("Sync %s starting: %d local file(s), %d pending upload(s)\n",
                  type.c_str(), totalLocalFiles, total);
    if (entryCount >= MAX_UPLOAD_ENTRIES && totalLocalFiles > entryCount) {
        Serial.printf("Sync %s manifest capacity reached: tracking first %d of %d local file(s)\n",
                      type.c_str(), MAX_UPLOAD_ENTRIES, totalLocalFiles);
    }

    UploadEntry *pendingEntries[MAX_UPLOAD_ENTRIES];
    int pendingCount = 0;
    for (int i = 0; i < entryCount; i++) {
        UploadEntry &entry = gUploadEntries[i];
        if (entry.type == type && entry.state != UPLOAD_COMMITTED) {
            pendingEntries[pendingCount++] = &entry;
        }
    }

    for (int batchStart = 0; batchStart < pendingCount; batchStart += SYNC_CONTROL_BATCH_SIZE) {
        serviceStatusLed();
        int batchCount = pendingCount - batchStart;
        if (batchCount > SYNC_CONTROL_BATCH_SIZE) batchCount = SYNC_CONTROL_BATCH_SIZE;

        for (int i = 0; i < batchCount; i++) {
            UploadEntry &entry = *pendingEntries[batchStart + i];
            int current = batchStart + i + 1;
            int lastSlash = entry.path.lastIndexOf('/');
            String filename = (lastSlash >= 0) ? entry.path.substring((unsigned int)lastSlash + 1) : entry.path;
            if (displayCallback) {
                displayCallback(filename.c_str(), current, total);
            }
            Serial.printf("Sync %s progress %d/%d: %s (state=%s)\n",
                          type.c_str(), current, total, entry.path.c_str(), uploadStateToString(entry.state));
        }

        UploadEntry *batchEntries[SYNC_CONTROL_BATCH_SIZE];
        for (int i = 0; i < batchCount; i++) {
            batchEntries[i] = pendingEntries[batchStart + i];
        }

        unsigned long sessionStartMs = millis();
        int readyCount = requestUploadAssignmentsBatch(deviceId, mac, type, batchEntries, batchCount);
        unsigned long sessionElapsedMs = millis() - sessionStartMs;
        stats.sessionMs += sessionElapsedMs;
        for (int i = 0; i < batchCount; i++) {
            Serial.printf("Sync %s session stage took %lums for %s\n",
                          type.c_str(), sessionElapsedMs, batchEntries[i]->path.c_str());
            if (batchEntries[i]->state == UPLOAD_COMMITTED) {
                synced++;
            }
        }

        UploadEntry *commitEntries[SYNC_CONTROL_BATCH_SIZE];
        int commitCount = 0;
        for (int i = 0; i < readyCount; i++) {
            UploadEntry &entry = *batchEntries[i];
            appendManifestEntry(entry);

            unsigned long putStartMs = millis();
            bool putOk = uploadFileToSignedUrl(entry.putUrl, entry.path);
            unsigned long putElapsedMs = millis() - putStartMs;
            stats.putMs += putElapsedMs;
            Serial.printf("Sync %s put stage took %lums for %s\n",
                          type.c_str(), putElapsedMs, entry.path.c_str());
            if (!putOk) {
                recordFailure(entry, "put_failed");
                continue;
            }

            entry.state = UPLOAD_PUT_OK;
            entry.putUrl = "";
            appendManifestEntry(entry);
            stats.uploadedBytes += entry.sizeBytes;
            commitEntries[commitCount++] = &entry;
        }

        if (commitCount > 0) {
            unsigned long commitStartMs = millis();
            bool commitOk = commitUploadBatch(deviceId, type, commitEntries, commitCount);
            unsigned long commitElapsedMs = millis() - commitStartMs;
            stats.commitMs += commitElapsedMs;
            for (int i = 0; i < commitCount; i++) {
                Serial.printf("Sync %s commit stage took %lums for %s\n",
                              type.c_str(), commitElapsedMs, commitEntries[i]->path.c_str());
            }
            if (commitOk) {
                synced += commitCount;
            } else {
                for (int i = 0; i < commitCount; i++) {
                    commitEntries[i]->putUrl = "";
                    recordFailure(*commitEntries[i], "commit_failed");
                }
            }
        }
    }

    unsigned long totalMs = millis() - stats.startedAtMs;
    double avgKiBSec = 0.0;
    if (stats.putMs > 0) {
        avgKiBSec = ((double)stats.uploadedBytes / 1024.0) / ((double)stats.putMs / 1000.0);
    }
    Serial.printf("Sync %s summary: files=%d uploaded=%lu bytes total=%lums session=%lums put=%lums commit=%lums avg_put=%.1f KiB/s buffer=%d batch=%d\n",
                  type.c_str(), synced, (unsigned long)stats.uploadedBytes, totalMs,
                  stats.sessionMs, stats.putMs, stats.commitMs, avgKiBSec,
                  SYNC_UPLOAD_BUFFER_SIZE, SYNC_CONTROL_BATCH_SIZE);
    Serial.printf("Sync %s complete: %d/%d file(s) synced this run\n",
                  type.c_str(), synced, total);
    return synced;
}

static bool waitForConnection(unsigned long timeoutMs) {
    unsigned long start = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - start < timeoutMs) {
        serviceStatusLed();
        delay(250);
    }
    return WiFi.status() == WL_CONNECTED;
}

enum BackgroundSyncState : uint8_t {
    BG_SYNC_IDLE = 0,
    BG_SYNC_WAIT_STATIONARY,
    BG_SYNC_WIFI_CONNECT,
    BG_SYNC_SESSION_REQUEST,
    BG_SYNC_FILE_OPEN,
    BG_SYNC_PUT_CONNECT,
    BG_SYNC_PUT_HEADERS,
    BG_SYNC_PUT_BODY,
    BG_SYNC_PUT_RESPONSE,
    BG_SYNC_COMMIT,
    BG_SYNC_CLEANUP,
    BG_SYNC_BACKOFF
};

struct BackgroundSyncRuntime {
    String deviceId;
    String mac;
    WiFiCredential networks[WIFI_MAX_NETWORKS];
    size_t networkCount = 0;

    BackgroundSyncState state = BG_SYNC_IDLE;
    UploadEntry entry = {};
    File file;
    WiFiClientSecure client;
    String putHost;
    String putPath;
    uint16_t putPort = 443;
    unsigned long stateStartedMs = 0;
    unsigned long backoffUntilMs = 0;
    unsigned long stationarySinceMs = 0;
    unsigned long movingSinceMs = 0;
    unsigned long lastLoopElapsedMs = 0;
    float latestSpeedMph = 0.0f;
    bool latestGpsValid = false;
    String activeLogPath;
    bool wifiAttemptStarted = false;
    size_t wifiIndex = 0;
    bool headersSent = false;
    uint32_t bytesSent = 0;
    uint32_t fileSize = 0;
};

static BackgroundSyncRuntime gBgSync;

static void setBackgroundState(BackgroundSyncState state) {
    gBgSync.state = state;
    gBgSync.stateStartedMs = millis();
    backgroundSyncActive = (state != BG_SYNC_IDLE && state != BG_SYNC_WAIT_STATIONARY && state != BG_SYNC_BACKOFF);
    if (backgroundSyncActive) {
        setStatusLedSyncMode();
    }
}

static unsigned long backoffMs(unsigned long seconds) {
    return seconds * 1000UL;
}

static void clearActiveUploadState() {
    if (gBgSync.file) {
        gBgSync.file.close();
    }
    gBgSync.client.stop();
    gBgSync.putHost = "";
    gBgSync.putPath = "";
    gBgSync.putPort = 443;
    gBgSync.headersSent = false;
    gBgSync.bytesSent = 0;
    gBgSync.fileSize = 0;
    gBgSync.entry.putUrl = "";
}

static void startBackoff(unsigned long durationMs) {
    clearActiveUploadState();
    gBgSync.backoffUntilMs = millis() + durationMs;
    setBackgroundState(BG_SYNC_BACKOFF);
}

static bool shouldAbortForMovement() {
    if (!gBgSync.latestGpsValid) return true;
    if (gBgSync.latestSpeedMph <= STATIONARY_SPEED_THRESHOLD_MPH) {
        gBgSync.movingSinceMs = 0;
        return false;
    }

    const unsigned long now = millis();
    if (gBgSync.movingSinceMs == 0) {
        gBgSync.movingSinceMs = now;
        return false;
    }
    return (now - gBgSync.movingSinceMs) >= (STATIONARY_EXIT_SECONDS * 1000UL);
}

static bool canSpendSyncBudget() {
    if (gBgSync.lastLoopElapsedMs >= (LOOP_INTERVAL_MS - SYNC_TICK_BUDGET_MS)) {
        return false;
    }
    return true;
}

static size_t chooseChunkSize() {
    if (!canSpendSyncBudget()) return 0;

    const unsigned long spareMs =
        (gBgSync.lastLoopElapsedMs < LOOP_INTERVAL_MS) ? (LOOP_INTERVAL_MS - gBgSync.lastLoopElapsedMs) : 0;
    if (spareMs <= SYNC_TICK_BUDGET_MS) return 0;

    size_t chunk = SYNC_DEFAULT_CHUNK_BYTES;
    const unsigned long usableMs = spareMs - SYNC_TICK_BUDGET_MS;
    if (usableMs >= 70) chunk = 8192;
    else if (usableMs >= 55) chunk = 6144;
    else if (usableMs >= 35) chunk = 4096;
    else if (usableMs >= 20) chunk = 2048;
    else chunk = 1024;

    if (chunk > SYNC_MAX_CHUNK_BYTES) chunk = SYNC_MAX_CHUNK_BYTES;
    if (chunk > sizeof(gSyncUploadBuffer)) chunk = sizeof(gSyncUploadBuffer);
    return chunk;
}

static void markPendingFailure(const char *error) {
    gBgSync.entry.state = UPLOAD_PENDING;
    gBgSync.entry.lastError = error;
    appendManifestEntry(gBgSync.entry);
}

static bool loadBackgroundEntryForPath(const String &path, UploadEntry &entryOut) {
    for (int i = 0; i < MAX_UPLOAD_ENTRIES; i++) {
        gUploadEntries[i] = UploadEntry();
    }
    int entryCount = loadManifestEntries(gUploadEntries, MAX_UPLOAD_ENTRIES);
    for (int i = 0; i < entryCount; i++) {
        if (gUploadEntries[i].path == path && gUploadEntries[i].type == "log") {
            entryOut = gUploadEntries[i];
            break;
        }
    }

    if (entryOut.path.length() == 0) {
        File file = SD.open(path, FILE_READ);
        if (!file) return false;
        entryOut.path = path;
        entryOut.type = "log";
        entryOut.state = UPLOAD_PENDING;
        entryOut.sizeBytes = file.size();
        file.close();
        appendManifestEntry(entryOut);
    }

    return entryOut.state != UPLOAD_COMMITTED;
}

static bool selectNextBackgroundFile() {
    String path;
    if (!getNextUnsyncedClosedLogFile(&path, gBgSync.activeLogPath)) {
        return false;
    }

    UploadEntry entry = {};
    if (!loadBackgroundEntryForPath(path, entry)) {
        return false;
    }
    if (entry.state == UPLOAD_COMMITTED) {
        return false;
    }

    gBgSync.entry = entry;
    gBgSync.fileSize = entry.sizeBytes;
    return true;
}

static bool requestBackgroundUploadAssignment() {
    UploadEntry *entries[1] = { &gBgSync.entry };
    int readyCount = requestUploadAssignmentsBatch(gBgSync.deviceId, gBgSync.mac, "log", entries, 1);
    if (gBgSync.entry.state == UPLOAD_COMMITTED) {
        return false;
    }
    if (readyCount != 1) {
        return false;
    }
    appendManifestEntry(gBgSync.entry);
    return true;
}

static bool finishPutResponse() {
    String statusLine = gBgSync.client.readStringUntil('\n');
    const bool ok =
        statusLine.indexOf("200") >= 0 || statusLine.indexOf("201") >= 0 || statusLine.indexOf("204") >= 0;
    gBgSync.client.stop();
    return ok;
}

static void maybeUpdateStationaryTimer() {
    const unsigned long now = millis();
    if (gBgSync.latestGpsValid && gBgSync.latestSpeedMph <= STATIONARY_SPEED_THRESHOLD_MPH) {
        gBgSync.movingSinceMs = 0;
        if (gBgSync.stationarySinceMs == 0) {
            gBgSync.stationarySinceMs = now;
        }
    } else {
        gBgSync.stationarySinceMs = 0;
    }
}

}  // namespace

bool connectWiFi(const WiFiCredential *networks, size_t count, String *connectedSsidOut) {
    if (connectedSsidOut != nullptr) {
        *connectedSsidOut = "";
    }
    if (networks == nullptr || count == 0) {
        return false;
    }

    WiFi.mode(WIFI_STA);
    for (size_t i = 0; i < count; i++) {
        Serial.printf("Trying WiFi: %s\n", networks[i].ssid.c_str());
        setStatusLedSyncMode();
        WiFi.disconnect(false);
        WiFi.begin(networks[i].ssid.c_str(), networks[i].password.c_str());
        if (waitForConnection(WIFI_CONNECT_TIMEOUT_MS)) {
            if (connectedSsidOut != nullptr) {
                *connectedSsidOut = networks[i].ssid;
            }
            return true;
        }
    }

    return false;
}

void disconnectWiFi() {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
}

int syncLogFiles(const String &deviceId, const String &mac,
                 void (*displayCallback)(const char *filename, int current, int total)) {
    int totalLocalFiles = countUnsyncedFiles();
    return syncEntriesOfType(deviceId, mac, "log", totalLocalFiles, getUnsyncedFilesPage, displayCallback);
}

int syncMetricsFiles(const String &deviceId, const String &mac) {
    int totalLocalFiles = countSyncedFiles();
    return syncEntriesOfType(deviceId, mac, "metrics", totalLocalFiles, getUnsyncedMetricsFilesPage, nullptr);
}

void initBackgroundSync(const String &deviceId, const String &mac,
                        const WiFiCredential *networks, size_t count) {
    gBgSync = BackgroundSyncRuntime();
    gBgSync.deviceId = deviceId;
    gBgSync.mac = mac;
    if (networks != nullptr) {
        for (size_t i = 0; i < count && i < WIFI_MAX_NETWORKS; i++) {
            gBgSync.networks[i] = networks[i];
            gBgSync.networkCount++;
        }
    }
    gBgSync.state = BG_SYNC_WAIT_STATIONARY;
    backgroundSyncActive = false;
    recordsSyncedToday = 0;
}

void updateBackgroundSyncInputs(float speedMph, bool gpsValid,
                                const String &activeLogPath,
                                unsigned long lastLoopElapsedMs) {
    gBgSync.latestSpeedMph = speedMph;
    gBgSync.latestGpsValid = gpsValid;
    gBgSync.activeLogPath = activeLogPath;
    gBgSync.lastLoopElapsedMs = lastLoopElapsedMs;
    maybeUpdateStationaryTimer();
}

void syncTick() {
    if (!ENABLE_BACKGROUND_SYNC) return;
    if (gBgSync.networkCount == 0 || !isSDMounted()) return;
    if (sdBusy) return;

    if (gBgSync.state >= BG_SYNC_WIFI_CONNECT && shouldAbortForMovement()) {
        markPendingFailure("aborted_motion");
        startBackoff(backoffMs(SYNC_RETRY_BACKOFF_S));
        return;
    }

    switch (gBgSync.state) {
        case BG_SYNC_IDLE:
        case BG_SYNC_WAIT_STATIONARY: {
            backgroundSyncActive = false;
            if (gBgSync.backoffUntilMs != 0 && millis() < gBgSync.backoffUntilMs) {
                setBackgroundState(BG_SYNC_BACKOFF);
                return;
            }
            if (gBgSync.stationarySinceMs == 0) {
                setBackgroundState(BG_SYNC_WAIT_STATIONARY);
                return;
            }
            if ((millis() - gBgSync.stationarySinceMs) < (STATIONARY_ENTER_SECONDS * 1000UL)) {
                setBackgroundState(BG_SYNC_WAIT_STATIONARY);
                return;
            }
            if (!selectNextBackgroundFile()) {
                setBackgroundState(BG_SYNC_IDLE);
                return;
            }
            gBgSync.wifiAttemptStarted = false;
            gBgSync.wifiIndex = 0;
            setBackgroundState(BG_SYNC_WIFI_CONNECT);
            return;
        }

        case BG_SYNC_WIFI_CONNECT: {
            if (!gBgSync.wifiAttemptStarted) {
                if (gBgSync.wifiIndex >= gBgSync.networkCount) {
                    startBackoff(backoffMs(SYNC_CONNECT_BACKOFF_S));
                    return;
                }
                WiFi.mode(WIFI_STA);
                WiFi.disconnect(false);
                WiFi.begin(gBgSync.networks[gBgSync.wifiIndex].ssid.c_str(),
                           gBgSync.networks[gBgSync.wifiIndex].password.c_str());
                gBgSync.wifiAttemptStarted = true;
                gBgSync.stateStartedMs = millis();
                return;
            }

            if (WiFi.status() == WL_CONNECTED) {
                setBackgroundState(BG_SYNC_SESSION_REQUEST);
                return;
            }

            if ((millis() - gBgSync.stateStartedMs) >= BACKGROUND_SYNC_CONNECT_TIMEOUT_MS) {
                gBgSync.wifiIndex++;
                gBgSync.wifiAttemptStarted = false;
            }
            return;
        }

        case BG_SYNC_SESSION_REQUEST:
            if (!requestBackgroundUploadAssignment()) {
                if (gBgSync.entry.state == UPLOAD_COMMITTED) {
                    setBackgroundState(BG_SYNC_CLEANUP);
                } else {
                    markPendingFailure("session_failed");
                    startBackoff(backoffMs(SYNC_RETRY_BACKOFF_S));
                }
                return;
            }
            setBackgroundState(BG_SYNC_FILE_OPEN);
            return;

        case BG_SYNC_FILE_OPEN:
            gBgSync.file = SD.open(gBgSync.entry.path, FILE_READ);
            if (!gBgSync.file) {
                markPendingFailure("file_open_failed");
                startBackoff(backoffMs(SYNC_RETRY_BACKOFF_S));
                return;
            }
            gBgSync.fileSize = gBgSync.entry.sizeBytes;
            setBackgroundState(BG_SYNC_PUT_CONNECT);
            return;

        case BG_SYNC_PUT_CONNECT:
            if (!parseUrl(gBgSync.entry.putUrl, gBgSync.putHost, gBgSync.putPath, gBgSync.putPort)) {
                markPendingFailure("url_parse_failed");
                startBackoff(backoffMs(SYNC_RETRY_BACKOFF_S));
                return;
            }
            gBgSync.client.setInsecure();
            if (!gBgSync.client.connect(gBgSync.putHost.c_str(), gBgSync.putPort)) {
                markPendingFailure("put_connect_failed");
                startBackoff(backoffMs(SYNC_RETRY_BACKOFF_S));
                return;
            }
            setBackgroundState(BG_SYNC_PUT_HEADERS);
            return;

        case BG_SYNC_PUT_HEADERS:
            gBgSync.client.print(String("PUT ") + gBgSync.putPath + " HTTP/1.1\r\n");
            gBgSync.client.print(String("Host: ") + gBgSync.putHost + "\r\n");
            gBgSync.client.print(String("Content-Length: ") + String((unsigned long)gBgSync.fileSize).c_str() + "\r\n");
            gBgSync.client.print("Connection: close\r\n\r\n");
            gBgSync.headersSent = true;
            setBackgroundState(BG_SYNC_PUT_BODY);
            return;

        case BG_SYNC_PUT_BODY: {
            size_t chunkSize = chooseChunkSize();
            if (chunkSize == 0) {
                return;
            }

            if (!gBgSync.file.available()) {
                setBackgroundState(BG_SYNC_PUT_RESPONSE);
                return;
            }

            int readBytes = gBgSync.file.read(gSyncUploadBuffer, chunkSize);
            if (readBytes <= 0) {
                markPendingFailure("put_read_failed");
                startBackoff(backoffMs(SYNC_RETRY_BACKOFF_S));
                return;
            }
            if (gBgSync.client.write(gSyncUploadBuffer, (size_t)readBytes) != (size_t)readBytes) {
                markPendingFailure("put_write_failed");
                startBackoff(backoffMs(SYNC_RETRY_BACKOFF_S));
                return;
            }
            gBgSync.bytesSent += (uint32_t)readBytes;
            if (!gBgSync.file.available()) {
                setBackgroundState(BG_SYNC_PUT_RESPONSE);
            }
            return;
        }

        case BG_SYNC_PUT_RESPONSE:
            if (!finishPutResponse()) {
                markPendingFailure("put_failed");
                startBackoff(backoffMs(SYNC_RETRY_BACKOFF_S));
                return;
            }
            gBgSync.entry.state = UPLOAD_PUT_OK;
            gBgSync.entry.putUrl = "";
            gBgSync.entry.lastError = "";
            appendManifestEntry(gBgSync.entry);
            setBackgroundState(BG_SYNC_COMMIT);
            return;

        case BG_SYNC_COMMIT: {
            UploadEntry *entries[1] = { &gBgSync.entry };
            if (!commitUploadBatch(gBgSync.deviceId, "log", entries, 1)) {
                markPendingFailure("commit_failed");
                startBackoff(backoffMs(SYNC_RETRY_BACKOFF_S));
                return;
            }
            recordsSyncedToday++;
            setBackgroundState(BG_SYNC_CLEANUP);
            return;
        }

        case BG_SYNC_CLEANUP:
            clearActiveUploadState();
            WiFi.disconnect(false);
            gBgSync.entry = UploadEntry();
            if (gBgSync.stationarySinceMs != 0 &&
                (millis() - gBgSync.stationarySinceMs) >= (STATIONARY_ENTER_SECONDS * 1000UL) &&
                selectNextBackgroundFile()) {
                gBgSync.wifiAttemptStarted = false;
                gBgSync.wifiIndex = 0;
                setBackgroundState(BG_SYNC_WIFI_CONNECT);
                return;
            }
            setBackgroundState(BG_SYNC_WAIT_STATIONARY);
            return;

        case BG_SYNC_BACKOFF:
            backgroundSyncActive = false;
            if (millis() >= gBgSync.backoffUntilMs) {
                gBgSync.backoffUntilMs = 0;
                gBgSync.entry = UploadEntry();
                setBackgroundState(BG_SYNC_WAIT_STATIONARY);
            }
            return;
    }
}

void resetSyncOffset(int year, uint8_t month, uint8_t day) {
    char dateBuf[16];
    snprintf(dateBuf, sizeof(dateBuf), "%04d-%02u-%02u", year, (unsigned)month, (unsigned)day);
    Preferences prefs;
    prefs.begin(NVS_NAMESPACE, false);
    prefs.putString(NVS_KEY_SYNC_DATE, String(dateBuf));
    prefs.putUInt(NVS_KEY_SYNC_OFFSET, 0);
    prefs.end();
}

void ensureSyncDate(int year, uint8_t month, uint8_t day) {
    char dateBuf[16];
    snprintf(dateBuf, sizeof(dateBuf), "%04d-%02u-%02u", year, (unsigned)month, (unsigned)day);
    const String desired(dateBuf);
    Preferences prefs;
    prefs.begin(NVS_NAMESPACE, false);
    const String current = prefs.getString(NVS_KEY_SYNC_DATE, "");
    if (current != desired) {
        prefs.putString(NVS_KEY_SYNC_DATE, desired);
        prefs.putUInt(NVS_KEY_SYNC_OFFSET, 0);
    }
    prefs.end();
}

bool backgroundSyncActive = false;
uint32_t recordsSyncedToday = 0;
