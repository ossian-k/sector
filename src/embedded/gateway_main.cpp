// ESP-NOW gateway firmware entry point (wiki/ESP_NOW_Sync_Plan.md §5, §8
// Phase E). Own setup()/loop(), independent of the car's
// main.cpp/boot.cpp/runtime.cpp — see env:gateway's build_src_filter.

#include <Arduino.h>
#include <Preferences.h>
#include <time.h>

#ifndef UNIT_TEST
#include <esp_system.h>
#include <esp_task_wdt.h>
#endif

#include "config.h"
#include "app_state.h"
#include "provisioning.h"
#include "storage.h"
#include "sync.h"
#include "espnow_link.h"
#include "gateway_store.h"
#include "closed_file_integrity.h"
#include "closed_file_catalog_store.h"
#include "closed_file_wifi_queue.h"

namespace {

enum GatewayState : uint8_t { GW_RELAY, GW_PROBE };

ProvisioningState gProvisioning;
EspNowGatewayConfig gEspNowConfig;
GatewayState gState = GW_RELAY;
unsigned long gLastProbeMs = 0;

void compactClosedFileCatalogAtBoot() {
    ClosedFileCatalogStore catalog;
    if (!catalog.begin(getClosedFileCatalogRoot())) {
        Serial.println("Closed-file catalogue compaction skipped: catalogue unavailable");
        return;
    }
    if (!catalog.compactIfNeeded()) {
        Serial.println("Closed-file catalogue compaction deferred after metadata fault");
    }
    // Reported here because the catalogue is already open and the integrity
    // sweep has just run, so the count reflects this boot's findings. An
    // integrity_blocked row is withheld from *both* delivery routes forever
    // and is never tombstoned, so this line is the only routine signal that
    // a file has stopped being deliverable. Non-zero means read the row's
    // diagnostics text ("sweep file mismatch" / "sweep orphan unreadable").
    const int blocked =
        catalog.countActiveEspNowState(CatalogEspNowState::integrity_blocked);
    if (blocked > 0) {
        Serial.printf("Closed-file integrity: %d file(s) blocked from all delivery routes\n",
                      blocked);
    }
}
unsigned long gLastStatsMs = 0;

void bootError(const char *msg) {
    Serial.printf("GATEWAY BOOT ERROR: %s\n", msg);
    // Unlike the car (which has a display/driver to see the flash pattern),
    // this is an always-on unattended node with no watchdog armed yet at this
    // point in setup() — hanging here bricks it until someone power-cycles it
    // by hand. Restart instead so a transient fault (e.g. SD card not yet
    // settled) gets retried on its own.
    Serial.println("Restarting in 5s...");
    delay(5000);
#ifndef UNIT_TEST
    esp_restart();
#endif
    while (true) {
        delay(1000);
    }
}

// Mirrors boot.cpp's deriveDeviceMac, minus the display/alt-driver concerns
// that don't apply to an always-on gateway.
void deriveGatewayIdentity(ProvisioningState &provisioning) {
    uint64_t efuseMac = ESP.getEfuseMac();
    char macBuf[13];
    snprintf(macBuf, sizeof(macBuf), "%04x%08x",
             static_cast<uint16_t>(efuseMac >> 32),
             static_cast<uint32_t>(efuseMac & 0xFFFFFFFF));
    provisioning.deviceMac = String(macBuf);
    provisioning.activeDeviceId = provisioning.deviceId;

    Serial.printf("Gateway: %s (MAC: %s)\n",
                  provisioning.activeDeviceId.c_str(), provisioning.deviceMac.c_str());
    configureStoragePaths(provisioning.activeDeviceId);
}

bool clockLooksStale() {
    struct tm timeinfo;
    if (!getLocalTime(&timeinfo, 100)) return true;
    return (timeinfo.tm_year + 1900) < 2024;
}

// Best-effort: ingest doesn't depend on the gateway's wall clock (records
// carry their own source-car timestamps), but a sane clock keeps relay file
// hour-bucketing and log timestamps meaningful.
void maybeSyncClock() {
    if (!clockLooksStale()) return;
    configTime(0, 0, "pool.ntp.org", "time.google.com");
    struct tm timeinfo;
    getLocalTime(&timeinfo, 5000);
}

// gatewayStore::init's progress hook: pets the watchdog armed just before it
// and turns an otherwise-silent boot scan into a timeline. Stage boundaries
// (count 0) always print; the two per-item stages print sparsely, since the
// point is the rate and the total, not each file.
void gatewayInitProgress(const char *stage, uint32_t count) {
#ifndef UNIT_TEST
    esp_task_wdt_reset();
#endif
    if (count == 0 || (count % 100) == 0) {
        Serial.printf("Gateway init: %s count=%lu t=%lums\n",
                      stage, (unsigned long)count, millis());
    }
}

void enterRelay() {
    // Always a full relink, not just pinChannel(): the common path into this
    // state just ran disconnectWiFi() (WIFI_OFF), which invalidates ESP-NOW's
    // own state, not just the channel. Cheap enough to also do this on the
    // "no hotspot found" path, where the radio was never torn down.
    if (!restartGatewayLink(gEspNowConfig)) {
        Serial.println("Gateway: ESP-NOW re-init failed entering relay");
    }
    gState = GW_RELAY;
    gLastProbeMs = millis();
}

#ifndef UNIT_TEST
// Fed to syncEntriesOfType (via gatewayStore::runUploadPass) so a
// large-backlog upload window keeps petting the task watchdog armed in
// setup() — GATEWAY_TASK_WDT_S is generous but a stuck TLS upload inside one
// runProbeAndMaybeUpload() call shouldn't take the always-on gateway down.
void feedGatewayWatchdogDuringUpload(const char * /*filename*/, int /*current*/, int /*total*/) {
    esp_task_wdt_reset();
}
#endif

// PROBE: try the provisioned SSIDs (home WiFi / phone hotspot). Absent ->
// straight back to RELAY. Present -> run the whole UPLOAD window inline,
// then return to RELAY — matching §5's "no peer logic for gateway modes"
// (cars just see gateway silence for the duration).
// The probe cadence is deliberately left alone (§2.2). A deaf window costs no
// data — every record is on the car's SD unconditionally, so dropping out of
// the car's send ring only means the live lane can't deliver it and the
// SD-backed lane does instead — and the upload is terminal delivery to R2,
// while ESP-NOW is only car->gateway staging. Trading upload progress for ACK
// availability would sacrifice a real delivery to optimize staging. What was
// missing is the measurement: this logs how long the radio was actually
// unavailable, split by whether a hotspot was found, so the deaf-window duty
// cycle is a number rather than an inference.
unsigned long gProbeCount = 0;
unsigned long gProbeDeafMsTotal = 0;
unsigned long gProbeDeafMsMax = 0;
// Counted separately from gProbeCount so an idle gateway is distinguishable
// from a wedged one: without this, "probes stopped incrementing" looks the
// same in the stats line whether there is simply nothing to upload or the
// relay loop has stopped running.
unsigned long gProbeSkipped = 0;

void runProbeAndMaybeUpload() {
    const unsigned long probeStartMs = millis();
    gProbeCount++;
    // The gateway deliberately cannot relay while WiFi is scanning/uploading.
    // Stop callbacks before overlaying the RX ring with TLS upload buffers.
    stopEspNowLink();

    String connectedSsid;
    if (!connectWiFi(gProvisioning.wifiNetworks, gProvisioning.wifiNetworkCount, &connectedSsid)) {
        const unsigned long deafMs = millis() - probeStartMs;
        gProbeDeafMsTotal += deafMs;
        if (deafMs > gProbeDeafMsMax) gProbeDeafMsMax = deafMs;
        Serial.printf("Gateway: probe #%lu found no hotspot — deaf for %lums (scan only)\n",
                      gProbeCount, deafMs);
        enterRelay();
        return;
    }

    Serial.printf("Gateway: hotspot in range (%s) — starting upload window\n", connectedSsid.c_str());
    maybeSyncClock();
#ifndef UNIT_TEST
    int synced = gatewayStore::runUploadPass(gProvisioning.activeDeviceId, gProvisioning.deviceMac,
                                             feedGatewayWatchdogDuringUpload);
#else
    int synced = gatewayStore::runUploadPass(gProvisioning.activeDeviceId, gProvisioning.deviceMac);
#endif
    Serial.printf("Gateway: upload window synced %d relay file(s)\n", synced);

    disconnectWiFi();
    const unsigned long deafMs = millis() - probeStartMs;
    gProbeDeafMsTotal += deafMs;
    if (deafMs > gProbeDeafMsMax) gProbeDeafMsMax = deafMs;
    Serial.printf("Gateway: probe #%lu uploaded — deaf for %lums (scan + connect + upload)\n",
                  gProbeCount, deafMs);
    enterRelay();
}

void relayTick() {
    RxFrame rx;
    while (popRxFrame(rx)) {
        gatewayStore::onFrame(rx.mac, rx.data, rx.len);
    }
    gatewayStore::tick();

    if ((millis() - gLastProbeMs) >= (GATEWAY_PROBE_INTERVAL_S * 1000UL)) {
        // A probe is never free: the radio must come down for the Wi-Fi scan,
        // so every one costs a full deaf window (~7.9 s typical, 88 s at the
        // worst measured) during which no car can relay. With nothing queued
        // to upload, that window buys nothing at all -- stay in RELAY and ask
        // again next interval. Reading the catalogue costs one bounded SD
        // pass per interval against seconds of lost relay time.
        //
        // The clock is the one thing besides uploads that only happens inside
        // a window: maybeSyncClock runs there and nowhere else, so a gateway
        // that boots with a stale clock and an empty queue would never
        // correct it, and every relay file it then received would land in the
        // wrong hour bucket. Probe anyway in that case.
        //
        // Rows awaiting only rename completion (the markCommitted crash
        // window) do not count as pending and so do not force a probe. They
        // are already committed upstream, and ClosedFileWifiQueue::begin
        // resolves them at the next real sync or the next boot.
        if (!closedFileWifiQueueHasPending(getClosedFileCatalogRoot()) && !clockLooksStale()) {
            ++gProbeSkipped;
            gLastProbeMs = millis();
            return;
        }
        gState = GW_PROBE;
    }
}

// ── Periodic stats line (bring-up monitoring, §10) ───────────────────────
// One throttled serial line so a bench operator can watch relay activity
// (which is otherwise silent during RELAY). framesUnknownPeer rising = a MAC
// mismatch; rx flat = a channel/PMK/LMK mismatch; skipped = probes skipped
// because the WiFi queue had nothing pending and the clock isn't stale (see
// gProbeSkipped above).
void maybePrintStats() {
    unsigned long now = millis();
    if ((now - gLastStatsMs) < ESPNOW_STATS_PRINT_INTERVAL_MS) return;
    gLastStatsMs = now;
    const gatewayStore::GatewayStoreStats &gs = gatewayStore::stats();
    const LinkStats &ls = linkStats();
    Serial.printf(
        "closed_file_stats[gw]: rx=%lu begun=%lu dupBegin=%lu data=%lu dup=%lu gap=%lu stored=%lu "
        "crcFail=%lu writeFail=%lu unknownPeer=%lu | txFail=%lu rxMalformed=%lu rxOverflow=%lu | "
        "probes=%lu skipped=%lu deafMsTotal=%lu deafMsMax=%lu\n",
        (unsigned long)ls.framesReceived, (unsigned long)gs.filesBegun,
        (unsigned long)gs.duplicateBegins,
        (unsigned long)gs.dataFramesAccepted, (unsigned long)gs.duplicateFrames,
        (unsigned long)gs.futureGaps, (unsigned long)gs.filesStored,
        (unsigned long)gs.crcFailures, (unsigned long)gs.writeFailures,
        (unsigned long)gs.framesUnknownPeerDropped,
        (unsigned long)ls.sendQueueFailures, (unsigned long)ls.rxMalformedDropped,
        (unsigned long)ls.rxRingOverflowDropped, gProbeCount, gProbeSkipped,
        gProbeDeafMsTotal, gProbeDeafMsMax);
}

}  // namespace

void setup() {
    Serial.begin(115200);
    delay(500);
    Serial.println("ESP-NOW Gateway - Booting...");

    loadProvisioning(gProvisioning);
    if (!gProvisioning.bootSessionIdValid) {
        bootError("BOOT ID NVS");
    }
    deriveGatewayIdentity(gProvisioning);

    if (gProvisioning.aesKeyHex.length() == 0 || !initEncryption(gProvisioning.aesKeyHex)) {
        bootError("NO AES KEY / ENCRYPT FAIL");
    }
    Serial.println("AES-128-CTR encryption OK");

    if (!initSD()) {
        bootError("NO SD CARD");
    }
    if (!getSdInitStatus().writable()) {
        bootError("SD READ ONLY");
    }
    if (!initLogsDir()) {
        bootError("MKDIR FAILED");
    }
    Serial.println("SD card OK");
    if (gProvisioning.integritySweepDue && !runClosedFileIntegritySweep(gProvisioning)) {
        Serial.println("Gateway closed-file integrity sweep will resume next boot");
    }
    compactClosedFileCatalogAtBoot();

    Preferences preferences;
    preferences.begin(NVS_NAMESPACE, true);
    bool cfgOk = loadGatewayConfig(preferences, gEspNowConfig);
    preferences.end();
    if (!cfgOk) {
        bootError("ESP-NOW GATEWAY CONFIG MISSING/INVALID");
    }

    if (!initGatewayLink(gEspNowConfig)) {
        bootError("ESP-NOW LINK INIT FAILED");
    }
    Serial.printf("ESP-NOW gateway link up: channel=%u peers=%u\n",
                  gEspNowConfig.channel, (unsigned)gEspNowConfig.peerCount);

    // Armed *before* the boot reconcile, not after. That scan is unbounded in
    // the number of relay files on the card, and it runs with no relay loop
    // and (previously) no watchdog: a stuck SD call there left the gateway
    // silently deaf forever while every source car wedged against it. Under
    // the watchdog a genuine stall now costs a restart instead of the fleet.
#ifndef UNIT_TEST
    esp_task_wdt_init(GATEWAY_TASK_WDT_S, true);
    esp_task_wdt_add(NULL);
#endif

    gatewayStore::init(gEspNowConfig, gProvisioning.bootSessionId,
                       gProvisioning.integritySweepDue || !gProvisioning.previousSessionClean,
                       gatewayInitProgress);

    gState = GW_RELAY;
    gLastProbeMs = millis();
    Serial.println("=== Gateway relay loop starting ===");
}

void loop() {
#ifndef UNIT_TEST
    esp_task_wdt_reset();
#endif

    switch (gState) {
        case GW_RELAY:
            relayTick();
            break;
        case GW_PROBE:
            runProbeAndMaybeUpload();
            break;
    }

    maybePrintStats();
    delay(10);
}
