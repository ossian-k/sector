#pragma once

#include <Arduino.h>
#include <Preferences.h>

#include "config.h"
#include "sync.h"
#include "accel.h"
#include "gps.h"

struct ProvisioningState {
    Preferences preferences;
    String deviceId;
    String deviceIdAlt;
    String syncBaseUrl;
    String activeDeviceId;
    String deviceMac;
    WiFiCredential wifiNetworks[WIFI_MAX_NETWORKS];
    size_t wifiNetworkCount = 0;
    String aesKeyHex;
    uint32_t bootSessionId = 0;
};

struct HardwareState {
    bool displayAvailable = false;
    bool sdAvailable = false;
    bool sdLoggingDisabledForSession = false;
    bool imuAvailable = false;
    bool gpsAvailable = false;
    bool gpsFixAcquired = false;
    uint8_t consecutiveSdOpenFailures = 0;
    unsigned long lastSdOpenFailureMs = 0;
    float cachedSDFreeSpaceGb = 0.0f;
};

struct LogClockState {
    int currentYear = 0;
    uint8_t currentMonth = 0;
    uint8_t currentDay = 0;
    uint8_t currentHour = 0;
    String currentLogPath;
};

struct LoopStats {
    uint32_t writesAttemptedThisSecond = 0;
    uint32_t writesSucceededThisSecond = 0;
    uint32_t openFailuresThisSecond = 0;
    uint32_t writeFailuresThisSecond = 0;
    uint32_t gpsFreshUpdatesThisSecond = 0;
    GPSDebugStats gpsDebugStatsThisSecond = {};
    uint32_t gpsReadMsThisSecond = 0;
    uint32_t imuReadMsThisSecond = 0;
    uint32_t metricsMsThisSecond = 0;
    uint32_t sdWriteMsThisSecond = 0;
    uint32_t displayMsThisSecond = 0;
    uint32_t loopMsThisSecond = 0;
    int loopCounter = 0;
    AccelSummary lastAccelSummary = {};
    GPSRecoveryState gpsRecoveryState = {};
};

struct BackgroundSyncInputs {
    float speedMph = 0.0f;
    bool gpsValid = false;
    unsigned long lastLoopElapsedMs = 0;
};

struct DisplaySwitchState {
    int rawState = HIGH;
    bool stableHigh = true;
    unsigned long lastTransitionMs = 0;
};

struct AppState {
    ProvisioningState provisioning;
    HardwareState hardware;
    LogClockState logClock;
    LoopStats loopStats;
    BackgroundSyncInputs backgroundSync;
    DisplaySwitchState displaySwitch;
};
