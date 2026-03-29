#include "sync.h"
#include "config.h"
#include "storage.h"
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <SD.h>
#include <ctype.h>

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
    String lastError;
};

struct UploadAssignment {
    bool hasUpload = false;
    String sessionId;
    String objectKey;
    String putUrl;
};

static const int MAX_UPLOAD_ENTRIES = 64;
static UploadEntry gUploadEntries[MAX_UPLOAD_ENTRIES];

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
    if (!SD.exists(UPLOAD_MANIFEST_PATH)) {
        File createFile = SD.open(UPLOAD_MANIFEST_PATH, FILE_WRITE);
        if (!createFile) return false;
        createFile.close();
    }

    File file = SD.open(UPLOAD_MANIFEST_PATH, FILE_APPEND);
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
    if (!SD.exists(UPLOAD_MANIFEST_PATH)) {
        return 0;
    }

    File file = SD.open(UPLOAD_MANIFEST_PATH, FILE_READ);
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
    Serial.printf("Sync uploading %s to %s:%u%s (%lu bytes)\n",
                  filePath.c_str(), host.c_str(), port, path.c_str(), fileSize);

    WiFiClientSecure client;
    client.setInsecure();
    if (!client.connect(host.c_str(), port)) {
        Serial.printf("Sync TLS connect failed for %s\n", filePath.c_str());
        file.close();
        return false;
    }

    client.print(String("PUT ") + path + " HTTP/1.1\r\n");
    client.print(String("Host: ") + host + "\r\n");
    client.print(String("Content-Length: ") + String(fileSize).c_str() + "\r\n");
    client.print("Connection: close\r\n\r\n");

    uint8_t buffer[SYNC_UPLOAD_BUFFER_SIZE];
    while (file.available()) {
        int readBytes = file.read(buffer, sizeof(buffer));
        if (readBytes <= 0) {
            Serial.printf("Sync read failed while uploading %s\n", filePath.c_str());
            file.close();
            client.stop();
            return false;
        }
        if (client.write(buffer, (size_t)readBytes) != (size_t)readBytes) {
            Serial.printf("Sync socket write failed while uploading %s\n", filePath.c_str());
            file.close();
            client.stop();
            return false;
        }
    }
    file.close();

    String statusLine = client.readStringUntil('\n');
    client.stop();
    const bool ok =
        statusLine.indexOf("200") >= 0 || statusLine.indexOf("201") >= 0 || statusLine.indexOf("204") >= 0;
    Serial.printf("Sync upload %s for %s: %s\n",
                  ok ? "succeeded" : "failed", filePath.c_str(), statusLine.c_str());
    return ok;
}

static bool commitUpload(const String &deviceId, UploadEntry &entry) {
    Serial.printf("Sync %s committing %s (session %s)\n",
                  entry.type.c_str(), entry.path.c_str(), entry.sessionId.c_str());

    String body = String("{\"device_id\":\"") + escapeJson(deviceId) +
                  "\",\"session_id\":\"" + escapeJson(entry.sessionId) +
                  "\",\"files\":[{\"path\":\"" + escapeJson(entry.path) +
                  "\",\"object_key\":\"" + escapeJson(entry.objectKey) +
                  "\",\"size_bytes\":" + String((unsigned long)entry.sizeBytes).c_str() + "}]}";

    int code = postJson(SYNC_COMMIT_ENDPOINT, body, nullptr);
    if (code != 200) {
        Serial.printf("Sync %s commit failed for %s: HTTP %d\n",
                      entry.type.c_str(), entry.path.c_str(), code);
        entry.lastError = "commit_failed";
        appendManifestEntry(entry);
        return false;
    }

    entry.state = UPLOAD_COMMITTED;
    entry.lastError = "";
    appendManifestEntry(entry);
    Serial.printf("Sync %s committed %s successfully\n",
                  entry.type.c_str(), entry.path.c_str());
    return true;
}

static int syncEntriesOfType(const String &deviceId, const String &mac, const String &type,
                             String *files, int fileCount,
                             void (*displayCallback)(const char *filename, int current, int total)) {
    if (!isSDMounted()) {
        Serial.printf("Sync %s skipped: SD not mounted\n", type.c_str());
        return 0;
    }

    for (int i = 0; i < MAX_UPLOAD_ENTRIES; i++) {
        gUploadEntries[i] = UploadEntry();
    }
    int entryCount = loadManifestEntries(gUploadEntries, MAX_UPLOAD_ENTRIES);
    reconcileLocalFiles(type, files, fileCount, gUploadEntries, entryCount);

    int synced = 0;
    int total = 0;
    for (int i = 0; i < entryCount; i++) {
        if (gUploadEntries[i].type == type && gUploadEntries[i].state != UPLOAD_COMMITTED) {
            total++;
        }
    }

    Serial.printf("Sync %s starting: %d local file(s), %d pending upload(s)\n",
                  type.c_str(), fileCount, total);

    int current = 0;
    for (int i = 0; i < entryCount; i++) {
        UploadEntry &entry = gUploadEntries[i];
        if (entry.type != type || entry.state == UPLOAD_COMMITTED) {
            continue;
        }

        current++;
        int lastSlash = entry.path.lastIndexOf('/');
        String filename = (lastSlash >= 0) ? entry.path.substring((unsigned int)lastSlash + 1) : entry.path;
        if (displayCallback) {
            displayCallback(filename.c_str(), current, total);
        }

        Serial.printf("Sync %s progress %d/%d: %s (state=%s)\n",
                      type.c_str(), current, total, entry.path.c_str(), uploadStateToString(entry.state));

        UploadAssignment assignment = {};
        if (entry.state == UPLOAD_PENDING) {
            if (!requestUploadAssignment(deviceId, mac, entry, assignment)) {
                recordFailure(entry, "session_failed");
                continue;
            }

            if (!assignment.hasUpload) {
                synced++;
                continue;
            }

            entry.sessionId = assignment.sessionId;
            entry.objectKey = assignment.objectKey;
            entry.lastError = "";
            entry.state = UPLOAD_PENDING;
            appendManifestEntry(entry);

            if (!uploadFileToSignedUrl(assignment.putUrl, entry.path)) {
                recordFailure(entry, "put_failed");
                continue;
            }

            entry.state = UPLOAD_PUT_OK;
            appendManifestEntry(entry);
        }

        if (entry.state == UPLOAD_PUT_OK && commitUpload(deviceId, entry)) {
            synced++;
        } else if (entry.state == UPLOAD_PUT_OK) {
            recordFailure(entry, "commit_failed");
        }
    }

    Serial.printf("Sync %s complete: %d/%d file(s) synced this run\n",
                  type.c_str(), synced, total);
    return synced;
}

static bool waitForConnection(unsigned long timeoutMs) {
    unsigned long start = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - start < timeoutMs) {
        delay(250);
    }
    return WiFi.status() == WL_CONNECTED;
}

static bool ssidVisible(const String &ssid, String *visibleSSIDs, int visibleCount) {
    for (int i = 0; i < visibleCount; i++) {
        if (visibleSSIDs[i] == ssid) return true;
    }
    return false;
}

static int scanVisibleNetworks(String *visibleSSIDs, int maxVisible) {
    int started = WiFi.scanNetworks(true, false);
    if (started == WIFI_SCAN_FAILED) {
        Serial.printf("WiFi scan failed to start\n");
        return WIFI_SCAN_FAILED;
    }

    unsigned long start = millis();
    int scanCount = started;
    while (scanCount == WIFI_SCAN_RUNNING && millis() - start < WIFI_SCAN_TIMEOUT_MS) {
        delay(100);
        scanCount = WiFi.scanComplete();
    }

    if (scanCount == WIFI_SCAN_RUNNING) {
        Serial.printf("WiFi scan timed out\n");
        WiFi.scanDelete();
        return WIFI_SCAN_FAILED;
    }
    if (scanCount == WIFI_SCAN_FAILED) {
        Serial.printf("WiFi scan failed\n");
        WiFi.scanDelete();
        return WIFI_SCAN_FAILED;
    }

    int visibleCount = 0;
    for (int i = 0; i < scanCount && visibleCount < maxVisible; i++) {
        visibleSSIDs[visibleCount++] = WiFi.SSID(i);
    }
    WiFi.scanDelete();
    return visibleCount;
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

    static const int MAX_SCANNED_SSIDS = 16;
    String visibleSSIDs[MAX_SCANNED_SSIDS];
    int visibleCount = scanVisibleNetworks(visibleSSIDs, MAX_SCANNED_SSIDS);
    bool scanSucceeded = visibleCount >= 0;

    if (scanSucceeded) {
        Serial.printf("WiFi scan found %d visible SSID(s)\n", visibleCount);
        for (size_t i = 0; i < count; i++) {
            if (!ssidVisible(networks[i].ssid, visibleSSIDs, visibleCount)) {
                continue;
            }

            Serial.printf("Trying visible WiFi: %s\n", networks[i].ssid.c_str());
            WiFi.disconnect(false);
            WiFi.begin(networks[i].ssid.c_str(), networks[i].password.c_str());
            if (waitForConnection(WIFI_CONNECT_TIMEOUT_MS)) {
                if (connectedSsidOut != nullptr) {
                    *connectedSsidOut = networks[i].ssid;
                }
                return true;
            }
        }

        Serial.printf("No stored WiFi networks are currently visible\n");
        return false;
    }

    Serial.printf("Falling back to sequential WiFi connection attempts\n");
    for (size_t i = 0; i < count; i++) {
        Serial.printf("Trying WiFi without scan match: %s\n", networks[i].ssid.c_str());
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
    String files[32];
    int fileCount = getUnsyncedFiles(files, 32);
    return syncEntriesOfType(deviceId, mac, "log", files, fileCount, displayCallback);
}

int syncMetricsFiles(const String &deviceId, const String &mac) {
    String files[32];
    int fileCount = getUnsyncedMetricsFiles(files, 32);
    return syncEntriesOfType(deviceId, mac, "metrics", files, fileCount, nullptr);
}

void initBackgroundSync(const String &, const String &, const WiFiCredential *, size_t) {
    backgroundSyncActive = false;
    recordsSyncedToday = 0;
}

void syncTick() {}

void resetSyncOffset(int, uint8_t, uint8_t) {}

void ensureSyncDate(int, uint8_t, uint8_t) {}

bool backgroundSyncActive = false;
uint32_t recordsSyncedToday = 0;
