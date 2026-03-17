#pragma once

#include <Arduino.h>

// Connect to WiFi hotspot using stored credentials
// Returns true if connected within timeout
bool connectWiFi(const String &ssid, const String &password);

// Disconnect WiFi and power off radio
void disconnectWiFi();

// Sync all unsynced .log files via chunked HTTP upload
// Calls displayCallback with file progress for OLED updates
// Returns number of files successfully synced
int syncLogFiles(const String &deviceId,
                 void (*displayCallback)(const char *filename, int current, int total));

// Upload .metrics files to server
// Returns number of files successfully uploaded
int syncMetricsFiles(const String &deviceId);
