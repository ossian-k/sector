#pragma once

#include <Arduino.h>

struct WiFiCredential {
    String ssid;
    String password;
};

// ── Boot sync ─────────────────────────────────────────────────────────

// Connect to WiFi hotspot using stored credentials
// Returns true if connected within timeout
bool connectWiFi(const WiFiCredential *networks, size_t count, String *connectedSsidOut = nullptr);

// Disconnect WiFi and power off radio
void disconnectWiFi();

// Sync all unsynced .log files via chunked HTTP upload
// Calls displayCallback with file progress for OLED updates
// Returns number of files successfully synced
int syncLogFiles(const String &deviceId, const String &mac,
                 void (*displayCallback)(const char *filename, int current, int total));

// Upload .metrics files to server
// Returns number of files successfully uploaded
int syncMetricsFiles(const String &deviceId, const String &mac);

// ── Background sync ───────────────────────────────────────────────────

// Initialise background sync state machine with WiFi credentials.
// Call once from setup() after the boot sync block.
void initBackgroundSync(const String &deviceId, const String &mac,
                        const WiFiCredential *networks, size_t count);

// Update per-loop inputs used by the background sync state machine.
void updateBackgroundSyncInputs(float speedMph, bool gpsValid,
                                const String &activeLogPath,
                                unsigned long lastLoopElapsedMs);

// Advance the background sync state machine by one step.
// Must be called once per main loop iteration. Returns within 80ms.
void syncTick();

// Reset the NVS sync offset for a new day (call on day rollover).
void resetSyncOffset(int year, uint8_t month, uint8_t day);

// Ensure background sync is tracking the supplied date. If the tracked date
// differs, reset the offset so the correct day's file is tailed.
void ensureSyncDate(int year, uint8_t month, uint8_t day);

// True when the state machine is in any state other than SYNC_IDLE
extern bool backgroundSyncActive;

// Running count of records successfully uploaded this session
extern uint32_t recordsSyncedToday;
