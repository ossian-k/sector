#pragma once

#include <Arduino.h>

struct WiFiCredential {
    String ssid;
    String password;
};

// Set the sync server base URL (e.g. https://sector.example.workers.dev),
// read from NVS at boot. Endpoint paths are appended to this at request time.
void setSyncBaseUrl(const String &baseUrl);

// Connect to WiFi hotspot using stored credentials.
bool connectWiFi(const WiFiCredential *networks, size_t count, String *connectedSsidOut = nullptr);

// Disconnect WiFi and power off radio.
void disconnectWiFi();

// Sync all unsynced .log files via chunked HTTP upload.
int syncLogFiles(const String &deviceId, const String &mac,
                 void (*displayCallback)(const char *filename, int current, int total));

// Initialise background sync state machine with WiFi credentials.
void initBackgroundSync(const String &deviceId, const String &mac,
                        const WiFiCredential *networks, size_t count);

// Update per-loop inputs used by the background sync state machine.
void updateBackgroundSyncInputs(float speedMph, bool gpsValid,
                                const String &activeLogPath,
                                unsigned long lastLoopElapsedMs);

// Advance the background sync state machine by one step.
void syncTick();

// Reset the NVS sync offset for a new day.
void resetSyncOffset(int year, uint8_t month, uint8_t day);

// Ensure background sync is tracking the supplied date.
void ensureSyncDate(int year, uint8_t month, uint8_t day);

extern bool backgroundSyncActive;
extern uint32_t recordsSyncedToday;
