#include <Arduino.h>
#include <Wire.h>
#include <Preferences.h>
#include <WiFi.h>
#include <time.h>

#include "config.h"
#include "power.h"
#include "gps.h"
#include "accel.h"
#include "storage.h"
#include "metrics.h"
#include "display.h"
#include "sync.h"

// ── Global State ─────────────────────────────────────────────────────
static Preferences preferences;
static String deviceId;
static String deviceMac;
static String wifiSSID;
static String wifiPassword;
static String aesKeyHex;
static uint32_t bootSessionId = 0;

static bool gpsFixAcquired = false;
static bool displayAvailable = false;
static bool sdAvailable = false;
static bool imuAvailable = false;
static bool gpsAvailable = false;
static int loopCounter = 0;
static String currentLogPath;
static AccelSummary lastAccelSummary = {};  // retained for display (updated every tick)
static uint32_t writesAttemptedThisSecond = 0;
static uint32_t writesSucceededThisSecond = 0;
static uint32_t openFailuresThisSecond = 0;
static uint32_t writeFailuresThisSecond = 0;
static uint32_t gpsFreshUpdatesThisSecond = 0;
static GPSDebugStats gpsDebugStatsThisSecond = {};
static uint32_t gpsReadMsThisSecond = 0;
static uint32_t imuReadMsThisSecond = 0;
static uint32_t metricsMsThisSecond = 0;
static uint32_t sdWriteMsThisSecond = 0;
static uint32_t displayMsThisSecond = 0;
static uint32_t loopMsThisSecond = 0;
static GPSRecoveryState gpsRecoveryState = {};

// Current date tracking for day rollover
static int currentYear = 0;
static uint8_t currentMonth = 0, currentDay = 0, currentHour = 0;

// ── Boot Error Handler ───────────────────────────────────────────────
static void bootError(const char *msg, int flashCount) {
    Serial.printf("BOOT ERROR: %s\n", msg);
    if (displayAvailable) {
        displayError(msg);
    }
    // Flash LED pattern and halt
    while (true) {
        ledFlashPattern(flashCount);
    }
}

// ── Device Provisioning (Section 3.3) ────────────────────────────────
static void runProvisioning() {
    Serial.println("\n=== GPS Logger Device Provisioning ===");
    Serial.println("No device configuration found. Please enter the following:\n");

    // Device ID
    Serial.print("Device ID (e.g. example-car): ");
    while (!Serial.available()) { delay(10); }
    deviceId = Serial.readStringUntil('\n');
    deviceId.trim();
    Serial.println(deviceId);

    // WiFi SSID
    Serial.print("WiFi SSID (phone hotspot name): ");
    while (!Serial.available()) { delay(10); }
    wifiSSID = Serial.readStringUntil('\n');
    wifiSSID.trim();
    Serial.println(wifiSSID);

    // WiFi Password
    Serial.print("WiFi Password: ");
    while (!Serial.available()) { delay(10); }
    wifiPassword = Serial.readStringUntil('\n');
    wifiPassword.trim();
    Serial.println("********");

    // Save to NVS
    preferences.begin(NVS_NAMESPACE, false);
    preferences.putString(NVS_KEY_DEVICE_ID, deviceId);
    preferences.putString(NVS_KEY_WIFI_SSID, wifiSSID);
    preferences.putString(NVS_KEY_WIFI_PASS, wifiPassword);
    preferences.end();

    Serial.println("\nConfiguration saved to NVS. Continuing boot...\n");
}

// ── Sync display callback ────────────────────────────────────────────
static void syncDisplayCallback(const char *filename, int current, int total) {
    displayBootSync("connected", filename, current, total);
}

// ── Satellite update callback for fix wait ───────────────────────────
static void satUpdateCallback(int satCount) {
    displayWaitingForFix(satCount);
    // Slow flash LED while waiting
    ledOn();
    delay(50);
    ledOff();
}

// ── Power loss abort check — used during blocking waitForFix() ───────
// Called every 100ms by waitForFix(); never returns if power loss is detected.
static bool powerLossAbortCheck() {
    if (!isPowerLost()) return false;
    executeShutdown();
    return true;  // unreachable — executeShutdown() never returns
}

// ── Day rollover check ──────────────────────────────────────────────
static bool isNewLogSegment(const GPSRecord &gps) {
    if (!gps.gps_valid || gps.year == 0) return false;
    if (currentYear == 0) return false;  // Not initialised yet
    return (gps.day != currentDay || gps.month != currentMonth ||
            gps.year != currentYear || gps.hour != currentHour);
}

static bool isPlausibleDate(int year, int month, int day) {
    return year >= 2020 && year <= 2100 &&
           month >= 1 && month <= 12 &&
           day >= 1 && day <= 31;
}

static void setFallbackLogDate() {
    currentYear = 2026;
    currentMonth = 1;
    currentDay = 1;
    currentHour = 0;
}

static uint32_t reserveBootSessionId() {
    preferences.begin(NVS_NAMESPACE, false);
    uint32_t nextBootId = preferences.getUInt(NVS_KEY_BOOT_COUNT, 0) + 1;
    preferences.putUInt(NVS_KEY_BOOT_COUNT, nextBootId);
    preferences.end();
    return nextBootId;
}

static void resetPerSecondLoopStats() {
    writesAttemptedThisSecond = 0;
    writesSucceededThisSecond = 0;
    openFailuresThisSecond = 0;
    writeFailuresThisSecond = 0;
    gpsFreshUpdatesThisSecond = 0;
    gpsReadMsThisSecond = 0;
    imuReadMsThisSecond = 0;
    metricsMsThisSecond = 0;
    sdWriteMsThisSecond = 0;
    displayMsThisSecond = 0;
    loopMsThisSecond = 0;
}

// ── Sync RTC from GPS UTC time ──────────────────────────────────────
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

// ══════════════════════════════════════════════════════════════════════
//  SETUP — Boot Sequence (Section 3.4)
// ══════════════════════════════════════════════════════════════════════
void setup() {
    Serial.begin(115200);
    delay(500);  // Allow USB CDC to enumerate
    Serial.println("GPS Data Logger v2.1 — Booting...");

    // ── Step 0: Initialise I2C + OLED (first for boot diagnostics) ───
    #if GPS_ISOLATION_MODE && !GPS_TEST_ENABLE_DISPLAY
    displayAvailable = false;
    Serial.println("GPS isolation mode: display disabled");
    #else
    Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN);
    displayAvailable = initDisplay();
    if (displayAvailable) {
        displayBootSplash();
        Serial.println("OLED OK");
    } else {
        Serial.println("WARNING: OLED not detected, continuing without display");
    }
    #endif

    // ── Step 1: Check NVS for device provisioning ────────────────────
    preferences.begin(NVS_NAMESPACE, true);  // Read-only
    deviceId = preferences.getString(NVS_KEY_DEVICE_ID, "");
    wifiSSID = preferences.getString(NVS_KEY_WIFI_SSID, "");
    wifiPassword = preferences.getString(NVS_KEY_WIFI_PASS, "");
    aesKeyHex = preferences.getString(NVS_KEY_AES_KEY, "");
    preferences.end();

    bootSessionId = reserveBootSessionId();
    Serial.printf("Boot session: %lu\n", (unsigned long)bootSessionId);

    if (deviceId.length() == 0 || wifiSSID.length() == 0 || wifiPassword.length() == 0) {
        runProvisioning();
    }
    // Derive hardware MAC from eFuse — unique per chip, used as stable device identifier
    uint64_t efuseMac = ESP.getEfuseMac();
    char macBuf[13];
    snprintf(macBuf, sizeof(macBuf), "%04x%08x",
             (uint16_t)(efuseMac >> 32), (uint32_t)(efuseMac & 0xFFFFFFFF));
    deviceMac = String(macBuf);

    Serial.printf("Device: %s (MAC: %s)\n", deviceId.c_str(), deviceMac.c_str());

    // ── Step 1b: Initialise AES-128-GCM encryption ───────────────────
    if (aesKeyHex.length() == 0) {
        if (displayAvailable) displayError("NO AES KEY");
        bootError("NO AES KEY", 7);
    }
    if (!initEncryption(aesKeyHex)) {
        if (displayAvailable) displayError("ENCRYPT FAIL");
        bootError("ENCRYPT FAIL", 7);
    }
    Serial.println("AES-128-GCM encryption OK");

    // ── Step 2: Initialise power monitor ─────────────────────────────
    if (!initPower()) {
        bootError("POWER MONITOR FAIL", 6);
    }
    Serial.println("Power monitor OK");

    // ── Step 3: Initialise SD card ───────────────────────────────────
    #if GPS_ISOLATION_MODE && !GPS_TEST_ENABLE_SD
    sdAvailable = false;
    Serial.println("GPS isolation mode: SD disabled");
    if (displayAvailable) {
        displayBootSplash();
    }
    #else
    sdAvailable = initSD();
    if (!sdAvailable) {
        Serial.println("WARNING: SD card not found, logging disabled");
        if (displayAvailable) displayError("NO SD CARD");
        delay(2000);
        if (displayAvailable) displayBootSplash();
    } else {
        Serial.println("SD card OK");

        // ── Step 4: Create /logs directory ───────────────────────────
        if (!initLogsDir()) {
            bootError("MKDIR FAILED", 2);
        }
        Serial.println("/logs directory OK");
    }
    #endif

    // ── Step 5: Initialise BMI160 ────────────────────────────────────
    #if GPS_ISOLATION_MODE && !GPS_TEST_ENABLE_IMU
    imuAvailable = false;
    Serial.println("GPS isolation mode: IMU disabled");
    #else
    imuAvailable = initAccel();
    if (imuAvailable) {
        Serial.println("BMI160 OK");
    } else {
        Serial.println("WARNING: IMU not detected, continuing without accelerometer");
        if (displayAvailable) displayError("IMU FAILED");
        delay(2000);
        if (displayAvailable) displayBootSplash();
    }
    #endif

    // ── Step 7: Attempt WiFi connection ──────────────────────────────
    #if GPS_ISOLATION_MODE
    Serial.println("GPS isolation mode: WiFi/sync disabled");
    #else
    Serial.printf("Connecting to WiFi: %s\n", wifiSSID.c_str());
    bool wifiConnected = connectWiFi(wifiSSID, wifiPassword);

    if (wifiConnected) {
        Serial.println("WiFi connected");

        // ── Step 8: Batch sync unsynced files ────────────────────────
        if (displayAvailable) {
            displayBootSync("connected", "", 0, 0);
        }
        int synced = syncLogFiles(deviceId, deviceMac, displayAvailable ? syncDisplayCallback : nullptr);
        Serial.printf("Synced %d log files\n", synced);

        // Also sync metrics files
        int metricsSynced = syncMetricsFiles(deviceId, deviceMac);
        Serial.printf("Synced %d metrics files\n", metricsSynced);

        if (displayAvailable && synced > 0) {
            displayBootSync("connected", "SYNC COMPLETE", synced, synced);
            delay(1500);
        }

        // Leave radio initialised for background sync — only release the connection
        WiFi.disconnect();
        Serial.println("WiFi disconnected (radio active for background sync)");
    } else {
        Serial.println("WiFi: no hotspot found, skipping sync");
        if (displayAvailable) {
            displayBootSync("no hotspot found", "", 0, 0);
            delay(1500);
        }
    }
    #endif

    // Initialise background sync state machine (always, regardless of boot sync result)
    #if ENABLE_BACKGROUND_SYNC
    initBackgroundSync(deviceId, deviceMac, wifiSSID, wifiPassword);
    #endif

    // ── Step 9: Initialise GPS ───────────────────────────────────────
    gpsAvailable = initGPS();
    if (gpsAvailable) {
        Serial.println("GPS UART OK");
    } else {
        Serial.println("WARNING: GPS not detected, continuing without GPS");
    }

    if (!gpsAvailable && !imuAvailable) {
        bootError("NO SENSORS", 3);
    } else if (!gpsAvailable) {
        if (displayAvailable) displayError("GPS FAILED");
        delay(2000);
        if (displayAvailable) displayBootSplash();
    }

    // ── Step 10: Wait for GPS fix ────────────────────────────────────
    if (gpsAvailable) {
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

        Serial.println("Waiting for GPS fix...");
        if (displayAvailable) {
            displayWaitingForFix(0);
        }
        gpsFixAcquired = waitForFix(GPS_FIX_TIMEOUT_MS, satUpdateCallback, powerLossAbortCheck);
    }

    if (gpsFixAcquired) {
        Serial.println("GPS fix acquired");

        // ── Step 11: Sync RTC from GPS ───────────────────────────────
        GPSRecord initialRecord;
        readGPS(initialRecord);
        if (isPlausibleDate(initialRecord.year, initialRecord.month, initialRecord.day)) {
            syncRTCFromGPS(initialRecord);
            currentYear = initialRecord.year;
            currentMonth = initialRecord.month;
            currentDay = initialRecord.day;
            currentHour = initialRecord.hour;
        } else {
            Serial.println("WARNING: GPS fix acquired without a valid date, using fallback log date");
            setFallbackLogDate();
        }
    } else {
        if (gpsAvailable) {
            Serial.println("GPS fix timeout — logging with gps_valid=0");
            ledFlashPattern(4);  // 4 flashes = fix timeout
        }

        // Use RTC time if available, otherwise fallback
        struct tm timeinfo;
        if (getLocalTime(&timeinfo, 0)) {
            currentYear = timeinfo.tm_year + 1900;
            currentMonth = timeinfo.tm_mon + 1;
            currentDay = timeinfo.tm_mday;
            currentHour = timeinfo.tm_hour;
        } else {
            // Fallback: use a placeholder date — will correct when fix acquired
            currentYear = 2026;
            currentMonth = 1;
            currentDay = 1;
            currentHour = 0;
        }

        if (!isPlausibleDate(currentYear, currentMonth, currentDay)) {
            Serial.printf("WARNING: Boot date %04d-%02d-%02d is implausible, using fallback log date\n",
                          currentYear, currentMonth, currentDay);
            setFallbackLogDate();
        }

        if (displayAvailable) {
            displayNoFix(0);
        }
    }

    // ── Step 12: Configure GPS 10Hz ──────────────────────────────────
    // ── Step 13: Begin logging ───────────────────────────────────────
    initMetrics();
    ensureSyncDate(currentYear, currentMonth, currentDay);
    if (sdAvailable) {
        setMetricsDate(currentYear, currentMonth, currentDay);
        currentLogPath = getLogPath(currentYear, currentMonth, currentDay, currentHour, bootSessionId);
        Serial.printf("Logging to: %s\n", currentLogPath.c_str());
    } else {
        Serial.println("Logging disabled — no SD card");
    }

    updateLoggingLed(false);
    Serial.println("=== Main loop starting ===");
}

// ══════════════════════════════════════════════════════════════════════
//  MAIN LOOP — 10Hz (Section 3.5)
// ══════════════════════════════════════════════════════════════════════
void loop() {
    unsigned long loopStart = millis();

    // ── Check for power loss ─────────────────────────────────────────
    if (isPowerLost()) {
        Serial.println("Power loss detected — shutting down");
        executeShutdown();
        // Never returns
    }

    // ── Background sync (one state-machine step per tick) ────────────
    #if ENABLE_BACKGROUND_SYNC
    syncTick();
    #endif

    // ── Read GPS ─────────────────────────────────────────────────────
    GPSRecord gpsRecord;
    unsigned long sectionStart = millis();
    readGPS(gpsRecord);
    gpsReadMsThisSecond += millis() - sectionStart;
    GPSRecord logRecord = gpsRecord;

    // Check if GPS fix was acquired after initial timeout
    if (!gpsFixAcquired && gpsRecord.gps_valid) {
        gpsFixAcquired = true;
        syncRTCFromGPS(gpsRecord);
        Serial.println("GPS fix acquired (post-timeout)");
    }

    // Update date tracking from fresh GPS samples only
    if (gpsRecord.fresh_update && gpsRecord.gps_valid && gpsRecord.year > 2000) {
        // ── Day rollover check ───────────────────────────────────────
        if (isNewLogSegment(gpsRecord)) {
            bool newDay = (gpsRecord.day != currentDay ||
                           gpsRecord.month != currentMonth ||
                           gpsRecord.year != currentYear);
            Serial.println(newDay ? "Day rollover detected" : "Hour rollover detected");
            if (sdAvailable && newDay) saveMetrics();
            if (newDay) resetDailyMetrics();
            currentYear = gpsRecord.year;
            currentMonth = gpsRecord.month;
            currentDay = gpsRecord.day;
            currentHour = gpsRecord.hour;
            if (newDay) {
                setMetricsDate(currentYear, currentMonth, currentDay);
            }
            if (sdAvailable) {
                closeLogFile();
                currentLogPath = getLogPath(currentYear, currentMonth, currentDay, currentHour, bootSessionId);
                if (newDay) {
                    resetSyncOffset(currentYear, currentMonth, currentDay);
                }
            }
        }
    }

    // ── Read BMI160 FIFO ─────────────────────────────────────────────
    if (imuAvailable) {
        sectionStart = millis();
        readAccelFIFO();  // ~5 samples accumulated
        imuReadMsThisSecond += millis() - sectionStart;
    }

    // ── Accel summary: computed every tick so each GPS record gets its own window ──
    lastAccelSummary = computeAccelSummary();
    resetAccelBuffer();

    loopCounter++;
    bool perSecondTick = (loopCounter >= DISPLAY_UPDATE_INTERVAL);
    bool shouldLog = gpsRecord.fresh_update || imuAvailable;

    if (!gpsRecord.fresh_update) {
        logRecord.latitude = 0.0;
        logRecord.longitude = 0.0;
        logRecord.altitude_m = 0.0f;
        logRecord.speed_mph = 0.0f;
        logRecord.heading_deg = 0.0f;
        logRecord.satellites = 0;
        logRecord.hdop = -1.0f;
        logRecord.gps_valid = false;
        logRecord.fix_type = 0;
        logRecord.year = 0;
        logRecord.month = 0;
        logRecord.day = 0;
        logRecord.hour = 0;
        logRecord.minute = 0;
        logRecord.second = 0;
        logRecord.centisecond = 0;
    }

    // ── Update metrics ───────────────────────────────────────────────
    if (gpsRecord.fresh_update) {
        gpsFreshUpdatesThisSecond++;
        sectionStart = millis();
        updateMetrics(gpsRecord, lastAccelSummary);
        metricsMsThisSecond += millis() - sectionStart;
    }

    // ── Write record to SD card ──────────────────────────────────────
    bool logWriteSucceeded = false;
    if (sdAvailable && shouldLog) {
        writesAttemptedThisSecond++;
        sectionStart = millis();
        if (!openLogFile(currentLogPath)) {
            openFailuresThisSecond++;
            sdWriteMsThisSecond += millis() - sectionStart;
        } else {
            logWriteSucceeded = writeRecord(currentLogPath, logRecord, lastAccelSummary);
            sdWriteMsThisSecond += millis() - sectionStart;
            if (logWriteSucceeded) {
                writesSucceededThisSecond++;
            } else {
                writeFailuresThisSecond++;
            }
        }
    }

    updateLoggingLed(logWriteSucceeded);

    // ── Per-second display and speed updates ─────────────────────────
    if (perSecondTick) {
        GPSWatchdogResult gpsWatchdog = runGPSWatchdog(gpsRecoveryState,
                                                       gpsFreshUpdatesThisSecond,
                                                       gpsAvailable);
        gpsDebugStatsThisSecond = gpsWatchdog.stats;
        gpsAvailable = gpsWatchdog.gps_available;
        if (LOG_RATE_DEBUG) {
            Serial.printf("[%lu] log_rate: loop=%d gpsFresh=%lu gpsBytes=%lu pvt=%lu dop=%lu nonUbx=%lu dollars=%lu sig='%s' cksumErr=%lu overlen=%lu writes=%lu/%lu openFail=%lu writeFail=%lu gpsMs=%lu imuMs=%lu metricsMs=%lu sdMs=%lu displayMs=%lu loopMs=%lu\n",
                          millis(),
                          loopCounter,
                          (unsigned long)gpsFreshUpdatesThisSecond,
                          (unsigned long)gpsDebugStatsThisSecond.bytes_read,
                          (unsigned long)gpsDebugStatsThisSecond.nav_pvt_messages,
                          (unsigned long)gpsDebugStatsThisSecond.nav_dop_messages,
                          (unsigned long)gpsDebugStatsThisSecond.non_ubx_bytes,
                          (unsigned long)gpsDebugStatsThisSecond.non_ubx_dollar_signs,
                          gpsDebugStatsThisSecond.non_ubx_prefix,
                          (unsigned long)gpsDebugStatsThisSecond.ubx_checksum_failures,
                          (unsigned long)gpsDebugStatsThisSecond.ubx_overlength_resets,
                          (unsigned long)writesSucceededThisSecond,
                          (unsigned long)writesAttemptedThisSecond,
                          (unsigned long)openFailuresThisSecond,
                          (unsigned long)writeFailuresThisSecond,
                          (unsigned long)gpsReadMsThisSecond,
                          (unsigned long)imuReadMsThisSecond,
                          (unsigned long)metricsMsThisSecond,
                          (unsigned long)sdWriteMsThisSecond,
                          (unsigned long)displayMsThisSecond,
                          (unsigned long)loopMsThisSecond);
        }

        resetPerSecondLoopStats();

        updateSpeedBands(gpsRecord.speed_mph);

        if (displayAvailable) {
            sectionStart = millis();
            if (gpsFixAcquired || gpsRecord.gps_valid) {
                const TripMetrics &m = getCurrentMetrics();
                displayMainScreen(
                    gpsRecord.satellites,
                    gpsRecord.fix_type,
                    getLoggingElapsedSec(),
                    countSyncedFiles(),
                    countUnsyncedFiles(),
                    getSDFreeSpaceGB(),
                    gpsRecord.speed_mph,
                    m.total_distance_miles,
                    backgroundSyncActive,
                    recordsSyncedToday,
                    imuAvailable,
                    gpsAvailable,
                    readVoltage()
                );
            } else {
                displayNoFix(gpsRecord.satellites);
            }
            displayMsThisSecond += millis() - sectionStart;
        }

        loopCounter = 0;
    }

    // ── Maintain 10Hz loop timing ────────────────────────────────────
    unsigned long elapsed = millis() - loopStart;
    loopMsThisSecond += elapsed;
    if (elapsed < LOOP_INTERVAL_MS) {
        delay(LOOP_INTERVAL_MS - elapsed);
    }
}
