#pragma once

#include <Arduino.h>
#include "storage.h"

struct WiFiCredential {
    String ssid;
    String password;
};

void setSyncBaseUrl(const String &baseUrl);
bool connectWiFi(const WiFiCredential *networks, size_t count, String *connectedSsidOut = nullptr);
void disconnectWiFi();

// Selects pending rows from the fixed v3 catalogue, uploads them in bounded
// batches, then commits via .done rename plus catalogue tombstone.
int syncLogFiles(const String &deviceId, const String &mac,
                 void (*displayCallback)(const char *filename, int current, int total));

void resetSyncOffset(int year, uint8_t month, uint8_t day);
void ensureSyncDate(int year, uint8_t month, uint8_t day);

// Tiny single-file v3 recovery journal for an active/closing car log.
bool beginActiveLogJournal(const String &path);
bool sealActiveLogJournal(const String &path, const LogSlotSummary &summary);
void clearActiveLogJournal(const String &path);
typedef bool (*ActiveJournalRecoveredFn)(const String &path, const LogSlotSummary &summary, void *ctx);
void recoverActiveLogJournal(ActiveJournalRecoveredFn recovered = nullptr, void *ctx = nullptr);
