#include "espnow_link.h"

#include <string.h>

#include "heap_arena.h"

#ifdef UNIT_TEST
#include "esp_wifi.h"
#include "esp_now.h"
#include "WiFi.h"
#else
#include <esp_idf_version.h>
#include <esp_wifi.h>
#include <esp_now.h>
#include <WiFi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/portmacro.h>
#endif

namespace {

inline void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
inline void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (i * 8)); }
inline void put64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; ++i) p[i] = (uint8_t)(v >> (i * 8)); }
inline uint16_t get16(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
inline uint32_t get32(const uint8_t *p) { uint32_t v = 0; for (int i = 0; i < 4; ++i) v |= (uint32_t)p[i] << (i * 8); return v; }
inline uint64_t get64(const uint8_t *p) { uint64_t v = 0; for (int i = 0; i < 8; ++i) v |= (uint64_t)p[i] << (i * 8); return v; }
bool closedHeader(const uint8_t *frame, size_t len, uint8_t type, size_t exact) {
    return frame && len == exact && frame[0] == CLOSED_FILE_PROTO_VERSION && frame[1] == type;
}

LinkStats gStats;

// Guards gRxRing's head/count (and the tail slot they gate) between
// handleRecv (called from the WiFi driver task on real hardware) and
// popRxFrame (called from the main loop task) — both do read-modify-write on
// shared state, which FreeRTOS preemption can interleave into lost/corrupted
// frames without this. Native tests are single-threaded, so the lock is a
// no-op there.
#ifndef UNIT_TEST
static portMUX_TYPE gRxRingMux = portMUX_INITIALIZER_UNLOCKED;
#define RX_RING_ENTER_CRITICAL() portENTER_CRITICAL(&gRxRingMux)
#define RX_RING_EXIT_CRITICAL() portEXIT_CRITICAL(&gRxRingMux)
#else
#define RX_RING_ENTER_CRITICAL()
#define RX_RING_EXIT_CRITICAL()
#endif

// Lives in the shared arena on car firmware (heap_arena.h): these bytes are
// the boot WiFi upload's pipeline buffers until initEspNowSync() claims them,
// and only valid while heapArena::owner() == OWNER_ESPNOW. The gateway and the
// native tests keep their own copy — see SECTOR_HEAP_ARENA.
#if SECTOR_HEAP_ARENA
RxRing &gRxRing = heapArena::arena().espnow.rxRing;
#else
RxRing gRxRing = {};
#endif

// ── Hex / MAC parsing ─────────────────────────────────────────────────
// Mirrors the nibble parser in storage.cpp's initEncryption(); kept local
// since this module intentionally doesn't depend on storage.cpp.

int hexNibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool hexToBytes(const String &hex, uint8_t *out, size_t outLen) {
    if (hex.length() != outLen * 2) return false;
    for (size_t i = 0; i < outLen; i++) {
        int hi = hexNibble(hex[i * 2]);
        int lo = hexNibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

// Parses "AA:BB:CC:DD:EE:FF" into 6 raw bytes.
bool macFromString(const String &macStr, uint8_t *out) {
    if (macStr.length() != 17) return false;
    for (int i = 0; i < 6; i++) {
        int off = i * 3;
        if (i < 5 && macStr[off + 2] != ':') return false;
        int hi = hexNibble(macStr[off]);
        int lo = hexNibble(macStr[off + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

String peerMacKey(size_t index) {
    return String(NVS_KEY_ESPNOW_PEER_PREFIX) + "_" + String((unsigned long)(index + 1));
}

String peerLmkKey(size_t index) {
    return String(NVS_KEY_ESPNOW_LMK) + "_" + String((unsigned long)(index + 1));
}

// ── esp_now callbacks ─────────────────────────────────────────────────

void handleRecv(const uint8_t *mac, const uint8_t *data, int len) {
    if (len <= 0 || (size_t)len > ESPNOW_MAX_FRAME_BYTES) {
        gStats.rxMalformedDropped++;
        return;
    }

    RX_RING_ENTER_CRITICAL();
    if (gRxRing.count >= ESPNOW_RX_RING_SIZE) {
        RX_RING_EXIT_CRITICAL();
        gStats.rxRingOverflowDropped++;
        return;
    }

    size_t tail = (gRxRing.head + gRxRing.count) % ESPNOW_RX_RING_SIZE;
    RxFrame &slot = gRxRing.slots[tail];
    memcpy(slot.mac, mac, sizeof(slot.mac));
    memcpy(slot.data, data, (size_t)len);
    slot.len = (size_t)len;
    gRxRing.count++;
    RX_RING_EXIT_CRITICAL();
    gStats.framesReceived++;
}

// Nested so ESP_IDF_VERSION_VAL(...) is only ever parsed when ESP_IDF_VERSION
// is actually defined (esp_idf_version.h isn't pulled in for native tests) —
// a single `defined(X) && X >= Y(...)` line would still need Y(...) to be
// syntactically valid even when the left side short-circuits it away.
#if defined(ESP_IDF_VERSION)
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 0, 0)
void onRecv(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
    handleRecv(info->src_addr, data, len);
}
#else
// IDF 4.4.7 recv-cb signature (see platformio.ini's platform pin).
void onRecv(const uint8_t *mac_addr, const uint8_t *data, int len) {
    handleRecv(mac_addr, data, len);
}
#endif
#else
void onRecv(const uint8_t *mac_addr, const uint8_t *data, int len) {
    handleRecv(mac_addr, data, len);
}
#endif

void onSend(const uint8_t * /*mac_addr*/, esp_now_send_status_t status) {
    // Link-quality telemetry only, never a delivery signal (§3) — ACKs are
    // the only real delivery signal, tracked by the caller.
    if (status == ESP_NOW_SEND_SUCCESS) {
        gStats.sendCbSuccess++;
    } else {
        gStats.sendCbFailure++;
    }
}

bool addEncryptedPeer(const uint8_t *mac, const uint8_t *lmk, uint8_t channel) {
    esp_now_peer_info_t peer = {};
    memcpy(peer.peer_addr, mac, ESP_NOW_ETH_ALEN);
    memcpy(peer.lmk, lmk, ESP_NOW_KEY_LEN);
    peer.channel = channel;
    peer.ifidx = WIFI_IF_STA;
    peer.encrypt = true;
    return esp_now_add_peer(&peer) == ESP_OK;
}

// Brings the radio up before pinning the channel / bringing up ESP-NOW.
// Callers (car boot, gateway boot, gateway relink after an upload window) may
// be running right after a WiFi sync cycle left the radio fully off
// (WiFi.mode(WIFI_OFF)) — esp_wifi_set_channel/esp_now_init both fail unless
// the STA interface is started, so this can't be skipped even when the radio
// looks like it's already in the right state.
bool startLink(uint8_t channel, const uint8_t *pmk) {
    WiFi.mode(WIFI_STA);
    WiFi.disconnect(false);

    if (esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE) != ESP_OK) return false;
    if (esp_now_init() != ESP_OK) return false;
    if (esp_now_set_pmk(pmk) != ESP_OK) return false;
    esp_now_register_recv_cb(onRecv);
    esp_now_register_send_cb(onSend);
    return true;
}

} // namespace

// ── Frame codec ────────────────────────────────────────────────────────

// ── Closed-file v3 frame codec ────────────────────────────────────────────
// Exact lengths are intentional: they make malformed or old protocol traffic
// harmless before a receiver considers its handle, offset, or file identity.

size_t encodeClosedFileBegin(uint8_t *out, size_t capacity, const ClosedFileBeginFrame &in) {
    if (!out || capacity < CLOSED_FILE_BEGIN_BYTES) return 0;
    out[0] = CLOSED_FILE_PROTO_VERSION; out[1] = CLOSED_FILE_FRAME_BEGIN;
    memcpy(out + 2, in.fileId, CLOSED_FILE_ID_BYTES);
    put32(out + 18, in.size); put32(out + 22, in.crc32); put32(out + 26, in.bootId);
    put32(out + 30, in.firstSeq); put32(out + 34, in.lastSeq);
    put64(out + 38, (uint64_t)in.firstTsMs); put64(out + 46, (uint64_t)in.lastTsMs);
    put32(out + 54, in.recordCount);
    return CLOSED_FILE_BEGIN_BYTES;
}
bool decodeClosedFileBegin(const uint8_t *f, size_t n, ClosedFileBeginFrame &o) {
    if (!closedHeader(f, n, CLOSED_FILE_FRAME_BEGIN, CLOSED_FILE_BEGIN_BYTES)) return false;
    memcpy(o.fileId, f + 2, CLOSED_FILE_ID_BYTES);
    o.size=get32(f+18); o.crc32=get32(f+22); o.bootId=get32(f+26); o.firstSeq=get32(f+30); o.lastSeq=get32(f+34);
    o.firstTsMs=(int64_t)get64(f+38); o.lastTsMs=(int64_t)get64(f+46); o.recordCount=get32(f+54); return true;
}
size_t encodeClosedFileBeginAck(uint8_t *out, size_t capacity, const ClosedFileBeginAckFrame &in) {
    if (!out || capacity < CLOSED_FILE_BEGIN_ACK_BYTES) return 0;
    out[0]=CLOSED_FILE_PROTO_VERSION; out[1]=CLOSED_FILE_FRAME_BEGIN_ACK; memcpy(out+2,in.fileId,16);
    put16(out+18,in.handle); put32(out+20,in.retainedOffset); out[24]=in.status; out[25]=in.credits; return 26;
}
bool decodeClosedFileBeginAck(const uint8_t *f,size_t n,ClosedFileBeginAckFrame &o) {
    if(!closedHeader(f,n,CLOSED_FILE_FRAME_BEGIN_ACK,26)) return false;
    memcpy(o.fileId,f+2,16);
    o.handle=get16(f+18); o.retainedOffset=get32(f+20); o.status=f[24]; o.credits=f[25]; return true;
}
size_t encodeClosedFileData(uint8_t *out,size_t capacity,const ClosedFileDataFrame &in) {
    if(!out || !in.data || in.length > CLOSED_FILE_DATA_BYTES || capacity < 10u + in.length) return 0;
    out[0]=CLOSED_FILE_PROTO_VERSION; out[1]=CLOSED_FILE_FRAME_DATA; put16(out+2,in.handle); put32(out+4,in.offset);
    out[8]=in.length; out[9]=in.flags; memcpy(out+10,in.data,in.length); return 10u+in.length;
}
bool decodeClosedFileData(const uint8_t *f,size_t n,ClosedFileDataFrame &o) {
    if(!f || n < 10 || f[0]!=CLOSED_FILE_PROTO_VERSION || f[1]!=CLOSED_FILE_FRAME_DATA || f[8]>CLOSED_FILE_DATA_BYTES || n != 10u+f[8]) return false;
    o.handle=get16(f+2); o.offset=get32(f+4); o.length=f[8]; o.flags=f[9]; o.data=f+10; return true;
}
size_t encodeClosedFileProgressAck(uint8_t *out,size_t capacity,const ClosedFileProgressAckFrame &in) {
    if(!out || capacity<10) return 0;
    out[0]=CLOSED_FILE_PROTO_VERSION; out[1]=CLOSED_FILE_FRAME_PROGRESS_ACK;
    put16(out+2,in.handle); put32(out+4,in.contiguousOffset); out[8]=in.status; out[9]=in.credits; return 10;
}
bool decodeClosedFileProgressAck(const uint8_t *f,size_t n,ClosedFileProgressAckFrame &o) {
    if(!closedHeader(f,n,CLOSED_FILE_FRAME_PROGRESS_ACK,10)) return false;
    o.handle=get16(f+2); o.contiguousOffset=get32(f+4); o.status=f[8]; o.credits=f[9]; return true;
}
size_t encodeClosedFileComplete(uint8_t *out,size_t capacity,const ClosedFileCompleteFrame &in) {
    if(!out || capacity<28) return 0;
    out[0]=CLOSED_FILE_PROTO_VERSION; out[1]=CLOSED_FILE_FRAME_COMPLETE; memcpy(out+2,in.fileId,16);
    put16(out+18,in.handle); put32(out+20,in.size); put32(out+24,in.sourceCrc32); return 28;
}
bool decodeClosedFileComplete(const uint8_t *f,size_t n,ClosedFileCompleteFrame &o) {
    if(!closedHeader(f,n,CLOSED_FILE_FRAME_COMPLETE,28)) return false;
    memcpy(o.fileId,f+2,16); o.handle=get16(f+18); o.size=get32(f+20); o.sourceCrc32=get32(f+24); return true;
}
size_t encodeClosedFileStoredAck(uint8_t *out,size_t capacity,const ClosedFileStoredAckFrame &in) {
    if(!out || capacity<21) return 0;
    out[0]=CLOSED_FILE_PROTO_VERSION; out[1]=CLOSED_FILE_FRAME_STORED_ACK; memcpy(out+2,in.fileId,16); put16(out+18,in.handle); out[20]=in.durableStatus; return 21;
}
bool decodeClosedFileStoredAck(const uint8_t *f,size_t n,ClosedFileStoredAckFrame &o) {
    if(!closedHeader(f,n,CLOSED_FILE_FRAME_STORED_ACK,21)) return false;
    memcpy(o.fileId,f+2,16); o.handle=get16(f+18); o.durableStatus=f[20]; return true;
}
size_t encodeClosedFileRestart(uint8_t *out,size_t capacity,const ClosedFileRestartFrame &in) {
    if(!out || capacity<25) return 0;
    out[0]=CLOSED_FILE_PROTO_VERSION; out[1]=CLOSED_FILE_FRAME_RESTART; memcpy(out+2,in.fileId,16); put16(out+18,in.handle); put32(out+20,in.restartOffset); out[24]=in.reason; return 25;
}
bool decodeClosedFileRestart(const uint8_t *f,size_t n,ClosedFileRestartFrame &o) {
    if(!closedHeader(f,n,CLOSED_FILE_FRAME_RESTART,25)) return false;
    memcpy(o.fileId,f+2,16); o.handle=get16(f+18); o.restartOffset=get32(f+20); o.reason=f[24]; return true;
}

// ── NVS config loaders ───────────────────────────────────────────────

bool loadCarConfig(Preferences &preferences, EspNowCarConfig &out) {
    out = EspNowCarConfig();

    if (!preferences.isKey(NVS_KEY_ESPNOW_CHANNEL) ||
        !preferences.isKey(NVS_KEY_ESPNOW_GW_MAC) ||
        !preferences.isKey(NVS_KEY_ESPNOW_PMK) ||
        !preferences.isKey(NVS_KEY_ESPNOW_LMK)) {
        return false;
    }

    uint32_t channel = preferences.getUInt(NVS_KEY_ESPNOW_CHANNEL, 0);
    if (channel < 1 || channel > 13) return false;

    String gwMacStr = preferences.getString(NVS_KEY_ESPNOW_GW_MAC, "");
    String pmkHex   = preferences.getString(NVS_KEY_ESPNOW_PMK, "");
    String lmkHex    = preferences.getString(NVS_KEY_ESPNOW_LMK, "");

    if (!macFromString(gwMacStr, out.gatewayMac)) return false;
    if (!hexToBytes(pmkHex, out.pmk, sizeof(out.pmk))) return false;
    if (!hexToBytes(lmkHex, out.lmk, sizeof(out.lmk))) return false;

    out.channel = (uint8_t)channel;
    out.valid = true;
    return true;
}

bool loadGatewayConfig(Preferences &preferences, EspNowGatewayConfig &out) {
    out = EspNowGatewayConfig();

    if (!preferences.isKey(NVS_KEY_ESPNOW_CHANNEL) || !preferences.isKey(NVS_KEY_ESPNOW_PMK)) {
        return false;
    }

    uint32_t channel = preferences.getUInt(NVS_KEY_ESPNOW_CHANNEL, 0);
    if (channel < 1 || channel > 13) return false;

    String pmkHex = preferences.getString(NVS_KEY_ESPNOW_PMK, "");
    if (!hexToBytes(pmkHex, out.pmk, sizeof(out.pmk))) return false;
    out.channel = (uint8_t)channel;

    for (size_t i = 0; i < ESPNOW_MAX_PEERS; i++) {
        String macKey = peerMacKey(i);
        String lmkKey = peerLmkKey(i);
        if (!preferences.isKey(macKey.c_str()) || !preferences.isKey(lmkKey.c_str())) continue;

        String entry = preferences.getString(macKey.c_str(), "");
        int eq = entry.indexOf("=");
        if (eq < 0) continue;

        String macStr = entry.substring(0, (unsigned int)eq);
        String deviceId = entry.substring((unsigned int)eq + 1);
        String lmkHex = preferences.getString(lmkKey.c_str(), "");

        EspNowPeer peer;
        if (!macFromString(macStr, peer.mac)) continue;
        if (!hexToBytes(lmkHex, peer.lmk, sizeof(peer.lmk))) continue;

        peer.deviceId = deviceId;
        peer.valid = true;
        out.peers[out.peerCount++] = peer;
    }

    out.valid = out.peerCount > 0;
    return out.valid;
}

// ── Link setup / send / receive ───────────────────────────────────────

bool initCarLink(const EspNowCarConfig &cfg) {
    if (!cfg.valid) return false;
    if (!startLink(cfg.channel, cfg.pmk)) return false;
    return addEncryptedPeer(cfg.gatewayMac, cfg.lmk, cfg.channel);
}

bool initGatewayLink(const EspNowGatewayConfig &cfg) {
    if (!cfg.valid) return false;
    if (!heapArena::claim(heapArena::OWNER_ESPNOW)) return false;
    if (!startLink(cfg.channel, cfg.pmk)) return false;

    bool allOk = true;
    for (size_t i = 0; i < cfg.peerCount; i++) {
        const EspNowPeer &peer = cfg.peers[i];
        if (!peer.valid) continue;
        allOk = addEncryptedPeer(peer.mac, peer.lmk, cfg.channel) && allOk;
    }
    return allOk;
}

void stopEspNowLink() {
    esp_now_deinit();
    resetLinkState();
    heapArena::release(heapArena::OWNER_ESPNOW);
}

bool pinChannel(uint8_t channel) {
    return esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE) == ESP_OK;
}

bool restartGatewayLink(const EspNowGatewayConfig &cfg) {
    // A WiFi probe/upload window's disconnectWiFi() call (WIFI_OFF) tears down
    // the radio hardware ESP-NOW itself depends on — re-pinning the channel
    // alone can't bring frames flowing again afterward. esp_now_deinit() is
    // best-effort here (the WIFI_OFF cycle may have already invalidated it);
    // startLink() inside initGatewayLink() below is what actually restores
    // the radio (WiFi.mode(WIFI_STA)) before re-pinning + re-adding peers.
    esp_now_deinit();
    return initGatewayLink(cfg);
}

bool sendFrame(const uint8_t *peerMac, const uint8_t *frame, size_t frameLen) {
    if (esp_now_send(peerMac, frame, frameLen) != ESP_OK) {
        gStats.sendQueueFailures++;
        return false;
    }
    gStats.framesSent++;
    return true;
}

bool popRxFrame(RxFrame &out) {
    RX_RING_ENTER_CRITICAL();
    if (gRxRing.count == 0) {
        RX_RING_EXIT_CRITICAL();
        return false;
    }
    out = gRxRing.slots[gRxRing.head];
    gRxRing.head = (gRxRing.head + 1) % ESPNOW_RX_RING_SIZE;
    gRxRing.count--;
    RX_RING_EXIT_CRITICAL();
    return true;
}

size_t rxFrameCount() {
    RX_RING_ENTER_CRITICAL();
    size_t count = gRxRing.count;
    RX_RING_EXIT_CRITICAL();
    return count;
}

const LinkStats &linkStats() { return gStats; }

void resetLinkState() {
    gStats = LinkStats();
    gRxRing = RxRing();
}
