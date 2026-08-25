#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <time.h>

#include "esp_log.h"

#include "boot.h"

#include "config.h"
#include "power.h"
#include "closed_file_integrity.h"
#include "closed_file_catalog_store.h"
#include "gps.h"
#include "accel.h"
#include "storage.h"
#include "metrics.h"
#include "display.h"
#include "sync.h"
#include "provisioning.h"
#include "espnow_sync.h"
#include "runtime.h"

namespace {
static constexpr int FALLBACK_LOG_YEAR = 2026;

static bool registerRecoveredJournalFile(const String &path, const LogSlotSummary &summary, void *ctx) {
    return runtime::registerRecoveredClosedFile(path, *static_cast<ProvisioningState *>(ctx), summary);
}

static void compactClosedFileCatalogAtBoot() {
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

static void bootError(const HardwareState &hardware, const char *msg, int flashCount) {
    Serial.printf("BOOT ERROR: %s\n", msg);
    if (hardware.displayAvailable) {
        displayError(msg);
    }
    while (true) {
        ledFlashPattern(flashCount);
    }
}

static void syncDisplayCallback(const char *filename, int current, int total) {
    displayBootSync("connected", filename, current, total);
}

static void satUpdateCallback(int satCount) {
    displayWaitingForFix(satCount);
}

static bool powerLossAbortCheck() {
    if (!isPowerLost()) return false;
    executeShutdown();
    return true;
}

static bool isPlausibleDate(int year, int month, int day) {
    return year >= 2020 && year <= 2100 &&
           month >= 1 && month <= 12 &&
           day >= 1 && day <= 31;
}

static void setFallbackLogDate(LogClockState &logClock) {
    logClock.currentYear = FALLBACK_LOG_YEAR;
    logClock.currentMonth = 1;
    logClock.currentDay = 1;
    logClock.currentHour = 0;
}

static void syncRTCFromGPS(const GPSRecord &gps) {
    struct tm timeinfo;
    timeinfo.tm_year = gps.year - 1900;
    timeinfo.tm_mon = gps.month - 1;
    timeinfo.tm_mday = gps.day;
    timeinfo.tm_hour = gps.hour;
    timeinfo.tm_min = gps.minute;
    timeinfo.tm_sec = gps.second;
    timeinfo.tm_isdst = 0;

    time_t epoch = mktime(&timeinfo);
    struct timeval tv = { .tv_sec = epoch, .tv_usec = 0 };
    settimeofday(&tv, NULL);

    Serial.printf("RTC synced: %04d-%02d-%02d %02d:%02d:%02d UTC\n",
                  gps.year, gps.month, gps.day, gps.hour, gps.minute, gps.second);
}

static void initDisplaySwitch(DisplaySwitchState &displaySwitch) {
    pinMode(DISPLAY_SWITCH_PIN, INPUT_PULLUP);
    displaySwitch.rawState = digitalRead(DISPLAY_SWITCH_PIN);
    displaySwitch.stableHigh = (displaySwitch.rawState == HIGH);
    displaySwitch.lastTransitionMs = millis();
    displayEnabled = displaySwitch.stableHigh;
}

static void initI2CAndDisplay(HardwareState &hardware) {
    // If the supercap kept the IMU/OLED powered across a reset, a slave may be
    // holding SDA low mid-transaction. Clock SCL 9 times to let it finish its
    // byte, then send a STOP, before handing the bus to the Wire peripheral.
    pinMode(I2C_SCL_PIN, OUTPUT);
    pinMode(I2C_SDA_PIN, INPUT_PULLUP);
    for (int i = 0; i < 9; i++) {
        digitalWrite(I2C_SCL_PIN, HIGH);
        delayMicroseconds(5);
        digitalWrite(I2C_SCL_PIN, LOW);
        delayMicroseconds(5);
    }
    pinMode(I2C_SDA_PIN, OUTPUT);
    digitalWrite(I2C_SDA_PIN, LOW);
    delayMicroseconds(5);
    digitalWrite(I2C_SCL_PIN, HIGH);
    delayMicroseconds(5);
    digitalWrite(I2C_SDA_PIN, HIGH);
    delayMicroseconds(5);

    Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN);
    Wire.setClock(I2C_BUS_HZ);
#if GPS_ISOLATION_MODE && !GPS_TEST_ENABLE_DISPLAY
    hardware.displayAvailable = false;
    Serial.println("GPS isolation mode: display disabled");
#else
    hardware.displayAvailable = initDisplay();
    if (hardware.displayAvailable) {
        if (!displayEnabled) {
            setDisplayPower(false);
        }
        Serial.println("OLED OK");
    } else {
        Serial.println("WARNING: OLED not detected, continuing without display");
    }
#endif
}

static void deriveDeviceMac(ProvisioningState &provisioning) {
    uint64_t efuseMac = ESP.getEfuseMac();
    char macBuf[13];
    snprintf(macBuf, sizeof(macBuf), "%04x%08x",
             static_cast<uint16_t>(efuseMac >> 32),
             static_cast<uint32_t>(efuseMac & 0xFFFFFFFF));
    provisioning.deviceMac = String(macBuf);

    Serial.printf("Device: %s (MAC: %s)\n",
                  provisioning.activeDeviceId.c_str(),
                  provisioning.deviceMac.c_str());
    configureStoragePaths(provisioning.activeDeviceId);
}

static void initEncryptionOrFail(const ProvisioningState &provisioning,
                                 const HardwareState &hardware) {
    if (provisioning.aesKeyHex.length() == 0) {
        if (hardware.displayAvailable) displayError("NO AES KEY");
        bootError(hardware, "NO AES KEY", 7);
    }
    if (!initEncryption(provisioning.aesKeyHex)) {
        if (hardware.displayAvailable) displayError("ENCRYPT FAIL");
        bootError(hardware, "ENCRYPT FAIL", 7);
    }
    Serial.println("AES-128-CTR encryption OK");
}

static void initPowerOrFail(const HardwareState &hardware) {
    if (!initPower()) {
        bootError(hardware, "POWER MONITOR FAIL", 6);
    }
    Serial.println("Power monitor OK");
    if (displayEnabled) {
        ledSelfTest();
    } else {
        ledOff();
    }
}

static void initStorage(HardwareState &hardware) {
#if GPS_ISOLATION_MODE && !GPS_TEST_ENABLE_SD
    hardware.sdAvailable = false;
    hardware.sdLoggingDisabledForSession = true;
    Serial.println("GPS isolation mode: SD disabled");
    if (hardware.displayAvailable) {
        displayBootSplash();
    }
#else
    hardware.sdAvailable = initSD();
    if (!hardware.sdAvailable) {
        hardware.sdLoggingDisabledForSession = true;
        Serial.println("WARNING: SD card not found, logging disabled");
        if (hardware.displayAvailable) displayError("NO SD CARD");
        delay(2000);
        if (hardware.displayAvailable) displayBootSplash();
    } else {
        hardware.sdLoggingDisabledForSession = !getSdInitStatus().writable();
        if (!getSdInitStatus().writable()) {
            Serial.printf("WARNING: SD is read-only (%s), logging disabled\n",
                          getSdInitStatus().failureReason.c_str());
            if (hardware.displayAvailable) displayError("SD READ ONLY");
            return;
        }
        Serial.println("SD card qualified for read-write logging");
        if (!initLogsDir()) {
            hardware.sdAvailable = false;
            hardware.sdLoggingDisabledForSession = true;
            Serial.println("WARNING: SD log directory unavailable, logging disabled");
            if (hardware.displayAvailable) displayError("MKDIR FAILED");
            delay(2000);
            if (hardware.displayAvailable) displayBootSplash();
            return;
        }
        hardware.cachedSDFreeSpaceGb = getSDFreeSpaceGB();
        Serial.println("/logs directory OK");

        // Boot-once manifest reconcile + RAM log index (sync.h) — must run
        // before runBootWifiSync/initEspNowSync below, both of which now
        // trust it instead of scanning the SD directory on every tick (the
        // root cause of a 2.8s-per-tick stall confirmed live 2026-07-30).
    }
#endif
}

static void runSdWriteOnlyTest(AppState &state) {
    loadProvisioning(state.provisioning);
    deriveDeviceMac(state.provisioning);
    state.hardware.sdAvailable = initSD();
    Serial.println("SD write-only test mode (Arduino SD path)");
    Serial.printf("SD init result: %s\n",
                  state.hardware.sdAvailable ? "PASS" : "FAIL");
    const bool dirsOk = state.hardware.sdAvailable && initLogsDir();
    Serial.printf("SD directory result: %s\n", dirsOk ? "PASS" : "FAIL");
    const bool writeOk = dirsOk && probeSDWriteAccess();
    Serial.printf("SD write probe result: %s\n", writeOk ? "PASS" : "FAIL");
}

static void initImu(HardwareState &hardware) {
#if GPS_ISOLATION_MODE && !GPS_TEST_ENABLE_IMU
    hardware.imuAvailable = false;
    Serial.println("GPS isolation mode: IMU disabled");
#else
    hardware.imuAvailable = initAccel();
    if (hardware.imuAvailable) {
        Serial.println("BMI160 OK");
    } else {
        Serial.println("WARNING: IMU not detected, continuing without accelerometer");
        if (hardware.displayAvailable) displayError("IMU FAILED");
        delay(2000);
        if (hardware.displayAvailable) displayBootSplash();
    }
#endif

#if GPS_TEST_DISABLE_IMU_RUNTIME
    if (hardware.imuAvailable) {
        Serial.println("GPS test mode: IMU runtime disabled");
    }
    hardware.imuAvailable = false;
#endif
}

static void runBootWifiSync(const ProvisioningState &provisioning,
                            const HardwareState &hardware) {
#if GPS_ISOLATION_MODE
    Serial.println("GPS isolation mode: WiFi/sync disabled");
#else
    if (!hardware.sdAvailable || !getSdInitStatus().writable()) {
        Serial.println("WiFi sync skipped: SD is not qualified for writes");
        return;
    }
    for (size_t i = 0; i < provisioning.wifiNetworkCount; i++) {
        Serial.printf("Stored WiFi %u: %s\n",
                      static_cast<unsigned int>(i + 1),
                      provisioning.wifiNetworks[i].ssid.c_str());
    }

    if (hardware.displayAvailable) {
        displayBootSync("searching...", "", 0, 0);
    }

    String connectedSSID;
    bool wifiConnected = connectWiFi(provisioning.wifiNetworks,
                                     provisioning.wifiNetworkCount,
                                     &connectedSSID);

    if (wifiConnected) {
        Serial.printf("WiFi connected: %s\n", connectedSSID.c_str());
        setStatusLedSyncMode();

        if (hardware.displayAvailable) {
            displayBootSync("connected", "", 0, 0);
        }
        int synced = syncLogFiles(provisioning.activeDeviceId,
                                  provisioning.deviceMac,
                                  hardware.displayAvailable ? syncDisplayCallback : nullptr);
        Serial.printf("Synced %d log files\n", synced);

        if (hardware.displayAvailable && synced > 0) {
            displayBootSync("connected", "SYNC COMPLETE", synced, synced);
            delay(1500);
        }

        disconnectWiFi();
        Serial.println("WiFi disconnected");
        setStatusLedLoggingMode();
        ledOff();
    } else {
        Serial.println("WiFi: no hotspot found, skipping sync");
        setStatusLedWaitingMode();
        if (hardware.displayAvailable) {
            displayBootSync("no hotspot found", "", 0, 0);
            delay(1500);
        }
        setStatusLedLoggingMode();
        ledOff();
    }
#endif
}

// Radio up + channel pin + link init. Runs after the boot WiFi sync so its
// connect/disconnect cycle isn't fighting over the radio channel with the
// fleet's fixed ESP-NOW channel.
static void initEspNowSync(const ProvisioningState &provisioning) {
    if (espnowSync::init(provisioning.bootSessionId)) {
        Serial.println("ESP-NOW peer link up");
    } else {
        Serial.println("ESP-NOW not provisioned, radio off");
    }
}

static void initGpsAvailability(HardwareState &hardware) {
    hardware.gpsAvailable = initGPS();
    if (hardware.gpsAvailable) {
        Serial.println("GPS UART OK");
    } else {
        Serial.println("WARNING: GPS not detected, continuing without GPS");
    }

    if (!hardware.gpsAvailable && !hardware.imuAvailable) {
        bootError(hardware, "NO SENSORS", 3);
    } else if (!hardware.gpsAvailable) {
        if (hardware.displayAvailable) displayError("GPS FAILED");
        delay(2000);
        if (hardware.displayAvailable) displayBootSplash();
    }

#if GPS_DIAGNOSTIC_SWEEP_MODE
    if (hardware.gpsAvailable) {
        runGPSCapabilitySweep(GPS_DIAGNOSTIC_WINDOW_MS);
    } else {
        Serial.println("GPS sweep skipped: GPS unavailable");
    }
    Serial.println("GPS sweep complete");
    while (true) {
        delay(1000);
    }
#endif
}

static void acquireInitialFixAndClock(HardwareState &hardware, LogClockState &logClock) {
    if (hardware.gpsAvailable) {
        bool gpsConfigured = configureGPS10Hz();
        if (!gpsConfigured) {
            Serial.println("Retrying GPS 10Hz configuration...");
            delay(250);
            gpsConfigured = configureGPS10Hz();
        }
        if (gpsConfigured) {
            Serial.println("GPS configured for 10Hz");
        } else {
            Serial.println("WARNING: GPS 10Hz configuration failed, continuing with receiver defaults");
        }

#if GPS_TEST_SKIP_FIX_WAIT
        Serial.println("GPS test mode: skipping initial fix wait");
        setStatusLedLoggingMode();
        ledOff();
#else
        Serial.println("Waiting for GPS fix...");
        if (hardware.displayAvailable) {
            displayWaitingForFix(0);
        }
        setStatusLedWaitingMode();
        hardware.gpsFixAcquired = waitForFix(GPS_FIX_TIMEOUT_MS,
                                             satUpdateCallback,
                                             powerLossAbortCheck);
#endif
    }

#if GPS_TEST_SKIP_FIX_WAIT
    struct tm timeinfo;
    if (getLocalTime(&timeinfo, 0)) {
        logClock.currentYear = timeinfo.tm_year + 1900;
        logClock.currentMonth = timeinfo.tm_mon + 1;
        logClock.currentDay = timeinfo.tm_mday;
        logClock.currentHour = timeinfo.tm_hour;
    } else {
        setFallbackLogDate(logClock);
    }
    if (hardware.displayAvailable) {
        displayNoFix(0);
    }
#else
    if (hardware.gpsFixAcquired) {
        Serial.println("GPS fix acquired");
        setStatusLedLoggingMode();
        ledOff();

        GPSRecord initialRecord;
        readGPS(initialRecord);
        if (isPlausibleDate(initialRecord.year, initialRecord.month, initialRecord.day)) {
            syncRTCFromGPS(initialRecord);
            logClock.currentYear = initialRecord.year;
            logClock.currentMonth = initialRecord.month;
            logClock.currentDay = initialRecord.day;
            logClock.currentHour = initialRecord.hour;
        } else {
            Serial.println("WARNING: GPS fix acquired without a valid date, using fallback log date");
            setFallbackLogDate(logClock);
        }
    } else {
        if (hardware.gpsAvailable) {
            Serial.println("GPS fix timeout - logging with gps_valid=0");
            ledFlashPattern(4);
        }

        struct tm timeinfo;
        if (getLocalTime(&timeinfo, 0)) {
            logClock.currentYear = timeinfo.tm_year + 1900;
            logClock.currentMonth = timeinfo.tm_mon + 1;
            logClock.currentDay = timeinfo.tm_mday;
            logClock.currentHour = timeinfo.tm_hour;
        } else {
            setFallbackLogDate(logClock);
        }

        if (!isPlausibleDate(logClock.currentYear, logClock.currentMonth, logClock.currentDay)) {
            Serial.printf("WARNING: Boot date %04d-%02d-%02d is implausible, using fallback log date\n",
                          logClock.currentYear, logClock.currentMonth, logClock.currentDay);
            setFallbackLogDate(logClock);
        }

        if (hardware.displayAvailable) {
            displayNoFix(0);
        }
    }
#endif
}

static void startLoggingSession(const HardwareState &hardware,
                                LogClockState &logClock,
                                const ProvisioningState &provisioning) {
    initMetrics();
    ensureSyncDate(logClock.currentYear, logClock.currentMonth, logClock.currentDay);
    if (hardware.sdAvailable && !hardware.sdLoggingDisabledForSession) {
        logClock.currentLogPath = getAvailableLogPath(logClock.currentYear,
                                                      logClock.currentMonth,
                                                      logClock.currentDay,
                                                      logClock.currentHour,
                                                      provisioning.bootSessionId);
        Serial.printf("Logging to: %s\n", logClock.currentLogPath.c_str());
    } else {
        Serial.println("Logging disabled - no SD card");
    }

    updateLoggingLed(false);
    setStatusLedLoggingMode();
    refreshStatusLed();
    Serial.println("=== Main loop starting ===");
}

}  // namespace

namespace boot {

void run(AppState &state) {
    Serial.begin(115200);
    esp_log_level_set("*", ESP_LOG_NONE);
    delay(500);
    initDisplaySwitch(state.displaySwitch);
    Serial.println("GPS Data Logger v2.1 - Booting...");

#if SD_WRITE_ONLY_TEST_MODE
    runSdWriteOnlyTest(state);
    return;
#endif

    initI2CAndDisplay(state.hardware);
    loadProvisioning(state.provisioning);
    if (!state.provisioning.bootSessionIdValid) {
        bootError(state.hardware, "BOOT ID NVS", 7);
    }

    if (state.displaySwitch.rawState == LOW && state.provisioning.deviceIdAlt.length() > 0) {
        state.provisioning.activeDeviceId = state.provisioning.deviceIdAlt;
        Serial.printf("Driver 2 selected (switch DOWN): %s\n", state.provisioning.activeDeviceId.c_str());
    } else {
        state.provisioning.activeDeviceId = state.provisioning.deviceId;
        Serial.printf("Driver 1 selected (switch UP): %s\n", state.provisioning.activeDeviceId.c_str());
    }

    if (state.hardware.displayAvailable && displayEnabled) {
        displayBootSplash(state.provisioning.activeDeviceId.c_str());
    }
    deriveDeviceMac(state.provisioning);
    initEncryptionOrFail(state.provisioning, state.hardware);
    initPowerOrFail(state.hardware);
    initStorage(state.hardware);
    if (state.hardware.sdAvailable && getSdInitStatus().writable()) {
        // Makes the SD manifest authoritative before either Wi-Fi sync or the
        // ESP-NOW index sees it, without a full log-directory scan.
        recoverActiveLogJournal(registerRecoveredJournalFile, &state.provisioning);
        if (state.provisioning.integritySweepDue) {
            Serial.printf("Closed-file integrity sweep due (%s previous session)\n",
                          state.provisioning.previousSessionClean ? "scheduled" : "unclean");
            if (!runClosedFileIntegritySweep(state.provisioning)) {
                Serial.println("Closed-file integrity sweep will resume next boot");
            }
        }
        compactClosedFileCatalogAtBoot();
    } else {
        // No SD state was mutated this session, so it is safe to discharge
        // the marker immediately. A writable session marks clean only after
        // the active file has been durably sealed during orderly shutdown.
        markClosedFileSessionClean(state.provisioning);
    }
    initImu(state.hardware);
    runBootWifiSync(state.provisioning, state.hardware);
    if (state.hardware.sdAvailable && getSdInitStatus().writable()) {
        initEspNowSync(state.provisioning);
    } else {
        Serial.println("ESP-NOW sync disabled: SD is not qualified for writes");
    }
    initGpsAvailability(state.hardware);
    acquireInitialFixAndClock(state.hardware, state.logClock);
    startLoggingSession(state.hardware, state.logClock, state.provisioning);
}

}  // namespace boot
