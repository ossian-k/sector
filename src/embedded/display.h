#pragma once

#include <Arduino.h>
#include "gps.h"
#include "accel.h"
#include "metrics.h"

enum DisplayState {
    DISPLAY_MAIN,           // State 1: Normal logging
    DISPLAY_BOOT_SYNC,      // State 2: WiFi sync in progress
    DISPLAY_WAITING_FIX,    // State 3: Waiting for GPS fix
    DISPLAY_NO_FIX,         // State 4: No fix, logging with gps_valid=0
    DISPLAY_ERROR,          // State 5: Error screen
    DISPLAY_SHUTDOWN        // State 6: Shutdown triggered
};

extern bool displayEnabled;

// Initialise SSD1315 OLED display
// Returns false on failure (non-critical — continue without display)
bool initDisplay();
bool setDisplayPower(bool enabled);

// Show boot splash screen
void displayBootSplash();

// Advance one incremental OLED update step. Returns true if work was done.
bool serviceDisplay();

// State 1 — Main screen: satellites, REC, sync status, SD free space, speed, distance, voltage
// bgSyncActive: true = show "SYNCING... Nk rec"; false = show "SYNC X done Y left"
void displayMainScreen(int satellites, int fixType, unsigned long elapsedSec,
                       int syncedCount, int pendingCount, float sdFreeGB,
                       float speedMph, float distanceMiles,
                       bool bgSyncActive, uint32_t recordsSynced,
                       bool imuOk, bool gpsOk,
                       float inputVoltage);

// Queue a main-screen redraw and let serviceDisplay() flush it incrementally.
void queueDisplayMainScreen(int satellites, int fixType, unsigned long elapsedSec,
                            int syncedCount, int pendingCount, float sdFreeGB,
                            float speedMph, float distanceMiles,
                            bool bgSyncActive, uint32_t recordsSynced,
                            bool imuOk, bool gpsOk,
                            float inputVoltage);

// State 2 — Boot sync screen: WiFi status, current file, progress
void displayBootSync(const char *wifiStatus, const char *currentFile,
                     int currentFileNum, int totalFiles);

// State 3 — Waiting for GPS fix: live satellite count
void displayWaitingForFix(int satellites);

// State 4 — No fix screen: NO FIX + REC indicator
void displayNoFix(int satellites);

// Queue a no-fix redraw and let serviceDisplay() flush it incrementally.
void queueDisplayNoFix(int satellites);

// State 5 — Error screen: error message
void displayError(const char *errorMsg);

// State 6 — Shutdown screen: triggered on power loss
void displayShutdown(float voltage);

// Check if display is available
bool isDisplayAvailable();
