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
#include <stdint.h>
#ifndef UNIT_TEST
#include <esp_system.h>
#endif
#if SYNC_PIPELINED_UPLOAD && !defined(UNIT_TEST)
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#endif

namespace {

static String gSyncBaseUrl = "";

#ifndef UNIT_TEST
extern const uint8_t sync_root_ca_start[] asm("_binary_cacert_pem_start");
#else
static const char sync_root_ca_pem[] = "-----BEGIN CERTIFICATE-----\nTEST\n-----END CERTIFICATE-----\n";
#endif

struct Sha256Context {
    uint32_t state[8];
    uint64_t bitLen = 0;
    uint8_t buffer[64];
    size_t bufferLen = 0;
};

static const uint32_t kSha256RoundConstants[64] = {
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
    0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
    0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
    0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
    0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
    0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
    0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
    0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U
};

struct SignedRequestContext {
    String deviceId;
    String challenge;
    String bodyHashHex;
    String signatureHex;
};

static bool gAuthKeyLoaded = false;
static bool gAuthKeyValid = false;
static uint8_t gAuthKey[32] = {};

static uint32_t rotr32(uint32_t value, uint32_t bits) {
    return (value >> bits) | (value << (32U - bits));
}

static void sha256Transform(Sha256Context &ctx, const uint8_t *chunk) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)chunk[i * 4] << 24) |
               ((uint32_t)chunk[i * 4 + 1] << 16) |
               ((uint32_t)chunk[i * 4 + 2] << 8) |
               (uint32_t)chunk[i * 4 + 3];
    }
    for (int i = 16; i < 64; i++) {
        const uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = ctx.state[0];
    uint32_t b = ctx.state[1];
    uint32_t c = ctx.state[2];
    uint32_t d = ctx.state[3];
    uint32_t e = ctx.state[4];
    uint32_t f = ctx.state[5];
    uint32_t g = ctx.state[6];
    uint32_t h = ctx.state[7];

    for (int i = 0; i < 64; i++) {
        const uint32_t s1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        const uint32_t ch = (e & f) ^ ((~e) & g);
        const uint32_t temp1 = h + s1 + ch + kSha256RoundConstants[i] + w[i];
        const uint32_t s0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t temp2 = s0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    ctx.state[0] += a;
    ctx.state[1] += b;
    ctx.state[2] += c;
    ctx.state[3] += d;
    ctx.state[4] += e;
    ctx.state[5] += f;
    ctx.state[6] += g;
    ctx.state[7] += h;
}

static void sha256Init(Sha256Context &ctx) {
    ctx.state[0] = 0x6a09e667U;
    ctx.state[1] = 0xbb67ae85U;
    ctx.state[2] = 0x3c6ef372U;
    ctx.state[3] = 0xa54ff53aU;
    ctx.state[4] = 0x510e527fU;
    ctx.state[5] = 0x9b05688cU;
    ctx.state[6] = 0x1f83d9abU;
    ctx.state[7] = 0x5be0cd19U;
    ctx.bitLen = 0;
    ctx.bufferLen = 0;
}

static void sha256Update(Sha256Context &ctx, const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; i++) {
        ctx.buffer[ctx.bufferLen++] = data[i];
        if (ctx.bufferLen == 64) {
            sha256Transform(ctx, ctx.buffer);
            ctx.bitLen += 512;
            ctx.bufferLen = 0;
        }
    }
}

static void sha256Final(Sha256Context &ctx, uint8_t out[32]) {
    ctx.bitLen += (uint64_t)ctx.bufferLen * 8ULL;
    ctx.buffer[ctx.bufferLen++] = 0x80;
    if (ctx.bufferLen > 56) {
        while (ctx.bufferLen < 64) ctx.buffer[ctx.bufferLen++] = 0x00;
        sha256Transform(ctx, ctx.buffer);
        ctx.bufferLen = 0;
    }
    while (ctx.bufferLen < 56) ctx.buffer[ctx.bufferLen++] = 0x00;
    for (int i = 7; i >= 0; i--) {
        ctx.buffer[ctx.bufferLen++] = (uint8_t)((ctx.bitLen >> (i * 8)) & 0xffU);
    }
    sha256Transform(ctx, ctx.buffer);
    for (int i = 0; i < 8; i++) {
        out[i * 4] = (uint8_t)((ctx.state[i] >> 24) & 0xffU);
        out[i * 4 + 1] = (uint8_t)((ctx.state[i] >> 16) & 0xffU);
        out[i * 4 + 2] = (uint8_t)((ctx.state[i] >> 8) & 0xffU);
        out[i * 4 + 3] = (uint8_t)(ctx.state[i] & 0xffU);
    }
}

static void sha256Bytes(const uint8_t *data, size_t len, uint8_t out[32]) {
    Sha256Context ctx;
    sha256Init(ctx);
    sha256Update(ctx, data, len);
    sha256Final(ctx, out);
}

static void hmacSha256(const uint8_t *key, size_t keyLen, const uint8_t *data, size_t dataLen, uint8_t out[32]) {
    uint8_t keyBlock[64];
    memset(keyBlock, 0, sizeof(keyBlock));
    if (keyLen > 64) {
        sha256Bytes(key, keyLen, keyBlock);
    } else if (keyLen > 0) {
        memcpy(keyBlock, key, keyLen);
    }

    uint8_t innerPad[64];
    uint8_t outerPad[64];
    for (int i = 0; i < 64; i++) {
        innerPad[i] = (uint8_t)(keyBlock[i] ^ 0x36U);
        outerPad[i] = (uint8_t)(keyBlock[i] ^ 0x5cU);
    }

    uint8_t innerHash[32];
    Sha256Context innerCtx;
    sha256Init(innerCtx);
    sha256Update(innerCtx, innerPad, sizeof(innerPad));
    sha256Update(innerCtx, data, dataLen);
    sha256Final(innerCtx, innerHash);

    Sha256Context outerCtx;
    sha256Init(outerCtx);
    sha256Update(outerCtx, outerPad, sizeof(outerPad));
    sha256Update(outerCtx, innerHash, sizeof(innerHash));
    sha256Final(outerCtx, out);
}

static String bytesToHex(const uint8_t *data, size_t len) {
    static const char *hex = "0123456789abcdef";
    String out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; i++) {
        out += hex[(data[i] >> 4) & 0x0f];
        out += hex[data[i] & 0x0f];
    }
    return out;
}

static bool parseHexBytes(const String &hex, uint8_t *out, size_t outLen) {
    if ((hex.length() != (outLen * 2)) || out == nullptr) return false;
    auto hexVal = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    for (size_t i = 0; i < outLen; i++) {
        int hi = hexVal(hex[i * 2]);
        int lo = hexVal(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

static void configureSecureClient(WiFiClientSecure &client) {
#ifndef UNIT_TEST
    client.setCACert(reinterpret_cast<const char *>(sync_root_ca_start));
#else
    client.setCACert(sync_root_ca_pem);
#endif
}

static bool loadAuthKey() {
    if (gAuthKeyLoaded) return gAuthKeyValid;

    gAuthKeyLoaded = true;
    gAuthKeyValid = false;
    Preferences prefs;
    prefs.begin(NVS_NAMESPACE, true);
    const String aesKeyHex = prefs.getString(NVS_KEY_AES_KEY, "");
    prefs.end();
    if (aesKeyHex.length() != 32) {
        Serial.println("Sync auth init failed: AES key missing or invalid length");
        return false;
    }

    uint8_t aesKeyBytes[ENCRYPTION_KEY_LEN];
    if (!parseHexBytes(aesKeyHex, aesKeyBytes, sizeof(aesKeyBytes))) {
        Serial.println("Sync auth init failed: AES key hex parse failed");
        return false;
    }

    hmacSha256(aesKeyBytes, sizeof(aesKeyBytes),
               reinterpret_cast<const uint8_t *>(SYNC_AUTH_CONTEXT),
               strlen(SYNC_AUTH_CONTEXT),
               gAuthKey);
    gAuthKeyValid = true;
    return true;
}

static String computeSha256Hex(const String &body) {
    uint8_t digest[32];
    sha256Bytes(reinterpret_cast<const uint8_t *>(body.c_str()), body.length(), digest);
    return bytesToHex(digest, sizeof(digest));
}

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
    String commitToken;
    String objectKey;
    String putUrl;
    String lastError;
};

struct UploadAssignment {
    bool hasUpload = false;
    String sessionId;
    String commitToken;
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

static bool writeFully(WiFiClientSecure &client,
                       const uint8_t *data,
                       size_t len,
                       unsigned long timeoutMs,
                       size_t *bytesWrittenOut = nullptr,
                       size_t *lastWriteOut = nullptr) {
    size_t written = 0;
    size_t lastWrite = 0;
    unsigned long lastProgressMs = millis();

    while (written < len) {
        serviceStatusLed();
        const size_t remaining = len - written;
        const size_t n = client.write(data + written, remaining);
        lastWrite = n;
        if (n > 0) {
            written += n;
            lastProgressMs = millis();
            continue;
        }

        if (!client.connected() || (millis() - lastProgressMs) >= timeoutMs) {
            if (bytesWrittenOut) *bytesWrittenOut = written;
            if (lastWriteOut) *lastWriteOut = lastWrite;
            return false;
        }
        delay(1);
    }

    if (bytesWrittenOut) *bytesWrittenOut = written;
    if (lastWriteOut) *lastWriteOut = lastWrite;
    return true;
}

static bool writeStringFully(WiFiClientSecure &client, const String &value, unsigned long timeoutMs) {
    return writeFully(client,
                      reinterpret_cast<const uint8_t *>(value.c_str()),
                      value.length(),
                      timeoutMs);
}

static void drainHttpResponseHeaders(WiFiClientSecure &client, unsigned long timeoutMs) {
    unsigned long deadline = millis() + timeoutMs;
    while (millis() < deadline) {
        if (!client.connected() && !client.available()) break;
        if (!client.available()) { delay(1); continue; }
        String line = client.readStringUntil('\n');
        if (line == "\r" || line.length() == 0) break;
    }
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
                  "\",\"commit_token\":\"" + escapeJson(entry.commitToken) +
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
        extractJsonString(line, "commit_token", parsed.commitToken);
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
}

static bool requestChallenge(const String &deviceId, String &challengeOut,
                             WiFiClientSecure *sharedClient = nullptr) {
    const String body = String("{\"device_id\":\"") + escapeJson(deviceId) + "\"}";
    WiFiClientSecure localClient;
    WiFiClientSecure &clientRef = sharedClient ? *sharedClient : localClient;
    if (!sharedClient) configureSecureClient(localClient);

    HTTPClient http;
    http.begin(clientRef, gSyncBaseUrl + "/sync/challenge");
    if (sharedClient) http.setReuse(true);
    http.setTimeout(SYNC_HTTP_TIMEOUT_MS);
    addJsonHeaders(http);

    int code = http.POST(reinterpret_cast<uint8_t *>(const_cast<char *>(body.c_str())), body.length());
    const String response = http.getString();
    http.end();
    if (code != 200) {
        Serial.printf("Sync auth challenge failed for %s: HTTP %d\n", deviceId.c_str(), code);
        return false;
    }
    if (!extractJsonString(response, "challenge", challengeOut)) {
        Serial.printf("Sync auth challenge parse failed for %s\n", deviceId.c_str());
        return false;
    }
    return true;
}

static bool buildSignedRequestContext(const String &deviceId, const String &path,
                                      const String &body, SignedRequestContext &ctxOut,
                                      WiFiClientSecure *sharedClient = nullptr) {
    if (!loadAuthKey()) {
        return false;
    }

    ctxOut = SignedRequestContext();
    ctxOut.deviceId = deviceId;
    ctxOut.bodyHashHex = computeSha256Hex(body);
    if (!requestChallenge(deviceId, ctxOut.challenge, sharedClient)) {
        return false;
    }

    const String canonical = String(SYNC_AUTH_VERSION) + "\nPOST\n" + path +
                             "\n" + deviceId + "\n" + ctxOut.challenge +
                             "\n" + ctxOut.bodyHashHex;
    uint8_t signature[32];
    hmacSha256(gAuthKey, sizeof(gAuthKey),
               reinterpret_cast<const uint8_t *>(canonical.c_str()), canonical.length(),
               signature);
    ctxOut.signatureHex = bytesToHex(signature, sizeof(signature));
    return true;
}

static int postJson(const String &url, const String &path, const String &deviceId,
                    const String &body, String *responseBody, bool requireAuth = true,
                    WiFiClientSecure *sharedClient = nullptr) {
    WiFiClientSecure localClient;
    WiFiClientSecure &clientRef = sharedClient ? *sharedClient : localClient;
    if (!sharedClient) configureSecureClient(localClient);

    HTTPClient http;
    http.begin(clientRef, url);
    if (sharedClient) http.setReuse(true);
    http.setTimeout(SYNC_HTTP_TIMEOUT_MS);
    addJsonHeaders(http);

    if (requireAuth) {
        SignedRequestContext requestContext;
        if (!buildSignedRequestContext(deviceId, path, body, requestContext, sharedClient)) {
            if (responseBody != nullptr) *responseBody = "";
            return -1;
        }
        http.addHeader("X-Auth-Version", SYNC_AUTH_VERSION);
        http.addHeader("X-Device-Id", requestContext.deviceId);
        http.addHeader("X-Challenge", requestContext.challenge);
        http.addHeader("X-Body-SHA256", requestContext.bodyHashHex);
        http.addHeader("X-Signature", requestContext.signatureHex);
    }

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
    int code = postJson(gSyncBaseUrl + "/sync/session", "/sync/session", deviceId, body, &response);
    if (code != 200) {
        Serial.printf("Sync %s session request failed for %s: HTTP %d\n",
                      entry.type.c_str(), entry.path.c_str(), code);
        entry.lastError = "session_failed";
        appendManifestEntry(entry);
        return false;
    }

    extractJsonString(response, "session_id", assignmentOut.sessionId);
    extractJsonString(response, "commit_token", assignmentOut.commitToken);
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

// Metrics for one file-body streaming pass. sdReadMs/netWriteMs are cumulative
// per-phase times; with the serial implementation they sum to uploadMs. When
// the pipelined (producer/consumer) path lands, these are replaced by
// overlap-aware counters (see SYNC_PIPELINED_UPLOAD).
struct StreamMetrics {
    unsigned long uploadMs = 0;
    unsigned long sdReadMs = 0;
    unsigned long netWriteMs = 0;
    unsigned long bytesSent = 0;
};

// The pipelined path uses FreeRTOS, whose headers are only included outside
// UNIT_TEST builds (see above); route native tests through the non-pipelined
// fallback below so they compile without the RTOS symbols.
#if SYNC_PIPELINED_UPLOAD && !defined(UNIT_TEST)

// ── Pipelined upload (producer/consumer) ────────────────────────────────────
// A producer task pre-reads SD chunks into a small ring of buffers while the
// consumer (this calling context) writes the previous chunk to TLS. On a single
// core the producer runs during the consumer's TCP-backpressure stalls, hiding
// SD-read latency behind network waits. The same structure is what the dual-core
// ESP32-S3 needs for concurrent sync-while-logging (pin producer/consumer to
// separate cores). NOTE: when logging runs concurrently (S3), SD bus access from
// the producer and the logging task must be serialised with a mutex — not needed
// today because foreground sync runs only while logging is paused.

struct PipelineBuffer {
    uint8_t data[SYNC_UPLOAD_BUFFER_SIZE];
    size_t  len;
    bool    eof;
    bool    error;
};

static PipelineBuffer gPipelineBuffers[SYNC_PIPELINE_BUFFERS];
static QueueHandle_t  gPipelineFreeQ  = nullptr;  // empty buffers -> producer
static QueueHandle_t  gPipelineReadyQ = nullptr;  // filled buffers -> consumer

struct PipelineProducer {
    File *file = nullptr;
    volatile bool stopRequested = false;
    volatile bool done = false;
    unsigned long sdReadMs = 0;
};
static PipelineProducer gPipelineProducer;

// Creates the queues on first use, then drains them and loads every buffer into
// the free queue so each upload starts from a known state. Returns false on
// allocation failure.
static bool pipelineReset() {
    if (gPipelineFreeQ == nullptr) {
        gPipelineFreeQ  = xQueueCreate(SYNC_PIPELINE_BUFFERS, sizeof(PipelineBuffer *));
        gPipelineReadyQ = xQueueCreate(SYNC_PIPELINE_BUFFERS, sizeof(PipelineBuffer *));
    }
    if (gPipelineFreeQ == nullptr || gPipelineReadyQ == nullptr) {
        return false;
    }
    PipelineBuffer *buf = nullptr;
    while (xQueueReceive(gPipelineFreeQ,  &buf, 0) == pdTRUE) {}
    while (xQueueReceive(gPipelineReadyQ, &buf, 0) == pdTRUE) {}
    for (int i = 0; i < SYNC_PIPELINE_BUFFERS; i++) {
        gPipelineBuffers[i].len = 0;
        gPipelineBuffers[i].eof = false;
        gPipelineBuffers[i].error = false;
        PipelineBuffer *ptr = &gPipelineBuffers[i];
        xQueueSend(gPipelineFreeQ, &ptr, 0);
    }
    return true;
}

// Producer task: pull a free buffer, fill it from SD, hand it to the consumer.
// Exits after posting a terminal (eof or error) buffer, or when the consumer
// requests stop during teardown.
static void pipelineProducerTask(void *param) {
    PipelineProducer *p = (PipelineProducer *)param;
    for (;;) {
        PipelineBuffer *buf = nullptr;
        if (xQueueReceive(gPipelineFreeQ, &buf, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (p->stopRequested) {
            break;  // abandon buffer; the static pool is owned by teardown
        }
        const unsigned long readStartMs = millis();
        const int readBytes = p->file->available()
                                  ? p->file->read(buf->data, SYNC_UPLOAD_BUFFER_SIZE)
                                  : 0;
        p->sdReadMs += millis() - readStartMs;

        buf->len   = (readBytes > 0) ? (size_t)readBytes : 0;
        buf->error = (readBytes < 0);
        buf->eof   = (readBytes == 0);
        xQueueSend(gPipelineReadyQ, &buf, portMAX_DELAY);
        if (readBytes <= 0) {
            break;  // terminal buffer posted; stop producing
        }
    }
    p->done = true;
    vTaskDelete(nullptr);
}

static bool streamFileBody(WiFiClientSecure &client, File &file,
                           const String &filePath, StreamMetrics &metrics) {
    const unsigned long uploadStartMs = millis();

    if (!pipelineReset()) {
        Serial.printf("Sync pipeline queue alloc failed for %s\n", filePath.c_str());
        file.close();
        client.stop();
        metrics.uploadMs = millis() - uploadStartMs;
        return false;
    }

    gPipelineProducer.file = &file;
    gPipelineProducer.stopRequested = false;
    gPipelineProducer.done = false;
    gPipelineProducer.sdReadMs = 0;

    TaskHandle_t producerTask = nullptr;
    const UBaseType_t prio = uxTaskPriorityGet(nullptr);
    if (xTaskCreatePinnedToCore(pipelineProducerTask, "sync_sd_rd",
                                SYNC_PIPELINE_TASK_STACK, &gPipelineProducer,
                                prio, &producerTask, tskNO_AFFINITY) != pdPASS) {
        Serial.printf("Sync pipeline producer spawn failed for %s\n", filePath.c_str());
        file.close();
        client.stop();
        metrics.uploadMs = millis() - uploadStartMs;
        return false;
    }

    bool ok = true;
    for (;;) {
        serviceStatusLed();
        PipelineBuffer *buf = nullptr;
        if (xQueueReceive(gPipelineReadyQ, &buf, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (buf->error) {
            Serial.printf("Sync read failed while uploading %s\n", filePath.c_str());
            xQueueSend(gPipelineFreeQ, &buf, 0);
            ok = false;
            break;
        }
        if (buf->eof) {
            xQueueSend(gPipelineFreeQ, &buf, 0);
            break;  // success: whole file streamed
        }
        size_t accepted = 0;
        size_t lastWrite = 0;
        const unsigned long writeStartMs = millis();
        const bool writeOk = writeFully(client, buf->data, buf->len,
                                        SYNC_HTTP_TIMEOUT_MS, &accepted, &lastWrite);
        metrics.netWriteMs += millis() - writeStartMs;
        if (!writeOk) {
            Serial.printf("Sync socket write failed while uploading %s offset=%lu chunk=%u accepted=%u lastWrite=%u connected=%d heap=%lu\n",
                          filePath.c_str(), metrics.bytesSent, (unsigned)buf->len,
                          (unsigned)accepted, (unsigned)lastWrite,
                          client.connected() ? 1 : 0, getFreeHeapBytes());
            xQueueSend(gPipelineFreeQ, &buf, 0);
            ok = false;
            break;
        }
        metrics.bytesSent += (unsigned long)buf->len;
        xQueueSend(gPipelineFreeQ, &buf, 0);
    }

    // Teardown: request stop and drain readyQ back to freeQ until the producer
    // exits, so a producer blocked on either queue can unblock and self-delete.
    gPipelineProducer.stopRequested = true;
    while (!gPipelineProducer.done) {
        PipelineBuffer *buf = nullptr;
        if (xQueueReceive(gPipelineReadyQ, &buf, pdMS_TO_TICKS(5)) == pdTRUE) {
            xQueueSend(gPipelineFreeQ, &buf, 0);
        }
    }

    file.close();
    metrics.sdReadMs = gPipelineProducer.sdReadMs;
    metrics.uploadMs = millis() - uploadStartMs;
    if (!ok) {
        client.stop();
    }
    return ok;
}

#else  // !SYNC_PIPELINED_UPLOAD

// Streams the open file's body to the connected client. Owns the file for the
// duration: closes it on every exit path, and stops the client on error.
// Returns false on SD-read or socket-write failure (caller should abort).
static bool streamFileBody(WiFiClientSecure &client, File &file,
                           const String &filePath, StreamMetrics &metrics) {
    const unsigned long uploadStartMs = millis();
    bool ok = true;
    while (file.available()) {
        serviceStatusLed();
        const unsigned long readStartMs = millis();
        const int readBytes = file.read(gSyncUploadBuffer, sizeof(gSyncUploadBuffer));
        metrics.sdReadMs += millis() - readStartMs;
        if (readBytes <= 0) {
            Serial.printf("Sync read failed while uploading %s\n", filePath.c_str());
            client.stop();
            ok = false;
            break;
        }
        size_t accepted = 0;
        size_t lastWrite = 0;
        const unsigned long writeStartMs = millis();
        const bool writeOk = writeFully(client,
                                        gSyncUploadBuffer,
                                        (size_t)readBytes,
                                        SYNC_HTTP_TIMEOUT_MS,
                                        &accepted,
                                        &lastWrite);
        metrics.netWriteMs += millis() - writeStartMs;
        if (!writeOk) {
            Serial.printf("Sync socket write failed while uploading %s offset=%lu chunk=%d accepted=%u lastWrite=%u connected=%d heap=%lu\n",
                          filePath.c_str(),
                          metrics.bytesSent,
                          readBytes,
                          (unsigned)accepted,
                          (unsigned)lastWrite,
                          client.connected() ? 1 : 0,
                          getFreeHeapBytes());
            client.stop();
            ok = false;
            break;
        }
        metrics.bytesSent += (unsigned long)readBytes;
    }
    file.close();
    metrics.uploadMs = millis() - uploadStartMs;
    return ok;
}

#endif  // SYNC_PIPELINED_UPLOAD

static bool uploadFileToSignedUrl(const String &putUrl, const String &filePath,
                                  WiFiClientSecure *sharedR2Client = nullptr) {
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

    WiFiClientSecure localClient;
    WiFiClientSecure *clientPtr = nullptr;
    bool usingShared = false;
    bool freshConnect = false;

    unsigned long connectStartMs = millis();
    if (sharedR2Client != nullptr) {
        if (!sharedR2Client->connected()) {
            configureSecureClient(*sharedR2Client);
            if (sharedR2Client->connect(host.c_str(), port)) {
                clientPtr = sharedR2Client;
                usingShared = true;
                freshConnect = true;
            } else {
                configureSecureClient(localClient);
                clientPtr = &localClient;
            }
        } else {
            clientPtr = sharedR2Client;
            usingShared = true;
        }
    } else {
        configureSecureClient(localClient);
        clientPtr = &localClient;
    }
    WiFiClientSecure &client = *clientPtr;

    if (!usingShared) {
        if (!client.connect(host.c_str(), port)) {
            Serial.printf("Sync TLS connect failed for %s\n", filePath.c_str());
            file.close();
            return false;
        }
    }
    unsigned long connectMs = (usingShared && !freshConnect) ? 0UL : (millis() - connectStartMs);

    const String headers =
        String("PUT ") + path + " HTTP/1.1\r\n" +
        "Host: " + host + "\r\n" +
        "Content-Length: " + String(fileSize) + "\r\n" +
        "Content-Type: application/octet-stream\r\n" +
        "Connection: " + String(usingShared ? "keep-alive" : "close") + "\r\n\r\n";
    if (!writeStringFully(client, headers, SYNC_HTTP_TIMEOUT_MS)) {
        Serial.printf("Sync header write failed while uploading %s connected=%d heap=%lu\n",
                      filePath.c_str(), client.connected() ? 1 : 0, getFreeHeapBytes());
        file.close();
        client.stop();
        return false;
    }

    StreamMetrics metrics;
    if (!streamFileBody(client, file, filePath, metrics)) {
        return false;
    }
    const unsigned long uploadMs = metrics.uploadMs;
    const unsigned long sdReadMs = metrics.sdReadMs;
    const unsigned long netWriteMs = metrics.netWriteMs;

    unsigned long responseStartMs = millis();
    String statusLine = client.readStringUntil('\n');
    unsigned long responseMs = millis() - responseStartMs;

    if (usingShared) {
        drainHttpResponseHeaders(client, SYNC_HTTP_TIMEOUT_MS);
    } else {
        client.stop();
    }

    const bool ok =
        statusLine.indexOf("200") >= 0 || statusLine.indexOf("201") >= 0 || statusLine.indexOf("204") >= 0;
    double kibPerSec = 0.0;
    if (uploadMs > 0) {
        kibPerSec = ((double)fileSize / 1024.0) / ((double)uploadMs / 1000.0);
    }
    Serial.printf("Sync upload timing for %s: connect=%lums upload=%lums (sd_read=%lums net_write=%lums) response=%lums throughput=%.1f KiB/s buffer=%d\n",
                  filePath.c_str(), connectMs, uploadMs, sdReadMs, netWriteMs, responseMs, kibPerSec, SYNC_UPLOAD_BUFFER_SIZE);
    Serial.printf("Sync upload %s for %s: %s\n",
                  ok ? "succeeded" : "failed", filePath.c_str(), statusLine.c_str());
    if (!ok && usingShared) {
        sharedR2Client->stop();
    }
    return ok;
}

static bool parseBatchAssignmentForPath(const String &response, const String &path, UploadAssignment &assignmentOut) {
    assignmentOut = UploadAssignment();
    if (!extractJsonString(response, "session_id", assignmentOut.sessionId)) {
        return false;
    }
    if (!extractJsonString(response, "commit_token", assignmentOut.commitToken)) {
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
                                         const String &type, UploadEntry **entries, int entryCount,
                                         WiFiClientSecure *sharedClient = nullptr) {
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
    int code = postJson(gSyncBaseUrl + "/sync/session", "/sync/session", deviceId, body, &response,
                        true, sharedClient);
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
        entry.commitToken = assignment.commitToken;
        entry.lastError = "";
        entry.objectKey = assignment.objectKey;
        entry.putUrl = assignment.putUrl;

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

static bool commitUploadBatch(const String &deviceId, const String &type, UploadEntry **entries, int entryCount,
                              WiFiClientSecure *sharedClient = nullptr) {
    if (entryCount <= 0) return true;

    const String sessionId = entries[0]->sessionId;
    const String commitToken = entries[0]->commitToken;
    String body = String("{\"device_id\":\"") + escapeJson(deviceId) +
                  "\",\"session_id\":\"" + escapeJson(sessionId) +
                  "\",\"commit_token\":\"" + escapeJson(commitToken) +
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

    int code = postJson(gSyncBaseUrl + "/sync/commit", "/sync/commit", deviceId, body, nullptr, false,
                        sharedClient);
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

    WiFiClientSecure workerClient;
    configureSecureClient(workerClient);
    WiFiClientSecure r2Client;
    configureSecureClient(r2Client);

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
        int readyCount = requestUploadAssignmentsBatch(deviceId, mac, type, batchEntries, batchCount,
                                                        &workerClient);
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
            bool putOk = uploadFileToSignedUrl(entry.putUrl, entry.path, &r2Client);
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
            bool commitOk = commitUploadBatch(deviceId, type, commitEntries, commitCount,
                                              &workerClient);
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
    BG_SYNC_WIFI_SCAN,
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

static int pickNetworkFromScan(const WiFiCredential *networks, size_t count) {
    int n = WiFi.scanComplete();
    if (n <= 0) return -1;
    int bestIdx = -1;
    int bestRssi = INT_MIN;
    for (int s = 0; s < n; s++) {
        String visible = WiFi.SSID(s);
        int rssi = WiFi.RSSI(s);
        for (size_t i = 0; i < count; i++) {
            if (networks[i].ssid == visible && rssi > bestRssi) {
                bestIdx = (int)i;
                bestRssi = rssi;
            }
        }
    }
    return bestIdx;
}

}  // namespace

void setSyncBaseUrl(const String &baseUrl) {
    gSyncBaseUrl = baseUrl;
    gSyncBaseUrl.trim();
    // Strip trailing slashes so path concatenation ("/sync/...") can never
    // produce a double slash, which the Worker would 404 on.
    while (gSyncBaseUrl.endsWith("/")) {
        gSyncBaseUrl.remove(gSyncBaseUrl.length() - 1);
    }
    // Tolerate a schemeless host by defaulting to https:// so http.begin()
    // doesn't reject it at request time.
    if (gSyncBaseUrl.length() > 0 &&
        !gSyncBaseUrl.startsWith("http://") && !gSyncBaseUrl.startsWith("https://")) {
        gSyncBaseUrl = "https://" + gSyncBaseUrl;
    }
}

bool connectWiFi(const WiFiCredential *networks, size_t count, String *connectedSsidOut) {
    if (connectedSsidOut != nullptr) {
        *connectedSsidOut = "";
    }
    if (networks == nullptr || count == 0) {
        return false;
    }

    WiFi.mode(WIFI_STA);
    WiFi.disconnect(false);

    Serial.println("Scanning for WiFi networks...");
    WiFi.scanNetworks();
    int idx = pickNetworkFromScan(networks, count);
    WiFi.scanDelete();

    if (idx < 0) {
        Serial.println("No known networks in range.");
        return false;
    }

    Serial.printf("Connecting to: %s (best signal)\n", networks[idx].ssid.c_str());
    setStatusLedSyncMode();
    WiFi.begin(networks[idx].ssid.c_str(), networks[idx].password.c_str());
    if (waitForConnection(WIFI_CONNECT_TIMEOUT_MS)) {
        if (connectedSsidOut != nullptr) {
            *connectedSsidOut = networks[idx].ssid;
        }
        return true;
    }

    return false;
}

void disconnectWiFi() {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
}

int syncLogFiles(const String &deviceId, const String &mac,
                 void (*displayCallback)(const char *filename, int current, int total)) {
    if (gSyncBaseUrl.length() == 0) {
        Serial.println("Sync skipped: no sync_base_url configured");
        return 0;
    }
    int totalLocalFiles = countUnsyncedFiles();
    return syncEntriesOfType(deviceId, mac, "log", totalLocalFiles, getUnsyncedFilesPage, displayCallback);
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
    if (gSyncBaseUrl.length() == 0) return;
    if (gBgSync.networkCount == 0 || !isSDMounted()) return;
    if (sdBusy) return;

    if (gBgSync.state >= BG_SYNC_WIFI_SCAN && shouldAbortForMovement()) {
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
            WiFi.mode(WIFI_STA);
            WiFi.disconnect(false);
            WiFi.scanNetworks(true);
            setBackgroundState(BG_SYNC_WIFI_SCAN);
            return;
        }

        case BG_SYNC_WIFI_SCAN: {
            int result = WiFi.scanComplete();
            if (result == WIFI_SCAN_RUNNING) return;

            int idx = pickNetworkFromScan(gBgSync.networks, gBgSync.networkCount);
            WiFi.scanDelete();

            if (idx < 0) {
                startBackoff(backoffMs(SYNC_CONNECT_BACKOFF_S));
                return;
            }
            gBgSync.wifiIndex = (size_t)idx;
            gBgSync.wifiAttemptStarted = false;
            setBackgroundState(BG_SYNC_WIFI_CONNECT);
            return;
        }

        case BG_SYNC_WIFI_CONNECT: {
            if (!gBgSync.wifiAttemptStarted) {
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
                startBackoff(backoffMs(SYNC_CONNECT_BACKOFF_S));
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
            configureSecureClient(gBgSync.client);
            if (!gBgSync.client.connect(gBgSync.putHost.c_str(), gBgSync.putPort)) {
                markPendingFailure("put_connect_failed");
                startBackoff(backoffMs(SYNC_RETRY_BACKOFF_S));
                return;
            }
            setBackgroundState(BG_SYNC_PUT_HEADERS);
            return;

        case BG_SYNC_PUT_HEADERS:
            if (!writeStringFully(gBgSync.client,
                                  String("PUT ") + gBgSync.putPath + " HTTP/1.1\r\n" +
                                  "Host: " + gBgSync.putHost + "\r\n" +
                                  "Content-Length: " + String((unsigned long)gBgSync.fileSize) + "\r\n" +
                                  "Content-Type: application/octet-stream\r\n" +
                                  "Connection: close\r\n\r\n",
                                  SYNC_HTTP_TIMEOUT_MS)) {
                markPendingFailure("put_header_write_failed");
                startBackoff(backoffMs(SYNC_RETRY_BACKOFF_S));
                return;
            }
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
            if (!writeFully(gBgSync.client,
                            gSyncUploadBuffer,
                            (size_t)readBytes,
                            SYNC_HTTP_TIMEOUT_MS)) {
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
