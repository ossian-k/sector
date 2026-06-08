#include <Arduino.h>
#include <time.h>

#include "runtime.h"

#include "config.h"
#include "power.h"
#include "gps.h"
#include "accel.h"
#include "storage.h"
#include "metrics.h"
#include "display.h"
#include "sync.h"

namespace {

static constexpr unsigned long DISPLAY_SWITCH_DEBOUNCE_MS = 50;
static constexpr unsigned long LOG_OPEN_RETRY_BACKOFF_MS = 1000;
static constexpr uint8_t SD_OPEN_FAILURE_LIMIT = 3;

static void formatNonUbxHex(const GPSDebugStats &stats, char *out, size_t outLen) {
    if (outLen == 0) return;
    out[0] = '\0';

    size_t pos = 0;
    for (uint8_t i = 0; i < stats.non_ubx_hex_len; ++i) {
        int written = snprintf(out + pos, outLen - pos, "%s%02X",
                               (i == 0) ? "" : " ",
                               stats.non_ubx_hex[i]);
        if (written < 0 || static_cast<size_t>(written) >= (outLen - pos)) {
            break;
        }
        pos += static_cast<size_t>(written);
    }
}

static void resetPerSecondLoopStats(LoopStats &loopStats) {
    loopStats.writesAttemptedThisSecond = 0;
    loopStats.writesSucceededThisSecond = 0;
    loopStats.openFailuresThisSecond = 0;
    loopStats.writeFailuresThisSecond = 0;
    loopStats.gpsFreshUpdatesThisSecond = 0;
    loopStats.gpsReadMsThisSecond = 0;
    loopStats.imuReadMsThisSecond = 0;
    loopStats.metricsMsThisSecond = 0;
    loopStats.sdWriteMsThisSecond = 0;
    loopStats.displayMsThisSecond = 0;
    loopStats.loopMsThisSecond = 0;
}

static void applyDisplayEnabledState(HardwareState &hardware, bool enabled) {
    displayEnabled = enabled;

    if (hardware.displayAvailable) {
        setDisplayPower(enabled);
    }

    if (!enabled) {
        ledOff();
        return;
    }

    refreshStatusLed();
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

static bool isNewLogSegment(const LogClockState &logClock, const GPSRecord &gps) {
    if (!gps.gps_valid || gps.year == 0) return false;
    if (logClock.currentYear == 0) return false;
    return (gps.day != logClock.currentDay ||
            gps.month != logClock.currentMonth ||
            gps.year != logClock.currentYear ||
            gps.hour != logClock.currentHour);
}

static bool pollDisplaySwitch(HardwareState &hardware, DisplaySwitchState &displaySwitch) {
    const int rawState = digitalRead(DISPLAY_SWITCH_PIN);
    const unsigned long now = millis();

    if (rawState != displaySwitch.rawState) {
        displaySwitch.rawState = rawState;
        displaySwitch.lastTransitionMs = now;
    }

    bool nextDisplayEnabled = displaySwitch.stableHigh;
    if ((now - displaySwitch.lastTransitionMs) >= DISPLAY_SWITCH_DEBOUNCE_MS) {
        nextDisplayEnabled = (displaySwitch.rawState == HIGH);
    }

    if (nextDisplayEnabled != displaySwitch.stableHigh) {
        displaySwitch.stableHigh = nextDisplayEnabled;
        applyDisplayEnabledState(hardware, nextDisplayEnabled);
        return true;
    } else {
        displayEnabled = displaySwitch.stableHigh;
        return false;
    }
}

static void handleDriverSwitch(AppState &state) {
    const String &newId = state.displaySwitch.stableHigh
        ? state.provisioning.deviceId
        : state.provisioning.deviceIdAlt;

    if (newId.isEmpty()) {
        Serial.println("Driver switch ignored: alt device ID not configured");
        return;
    }

    state.provisioning.activeDeviceId = newId;
    Serial.printf("Driver switched to: %s\n", newId.c_str());

    closeLogFile();
    configureStoragePaths(newId);

    if (state.hardware.sdAvailable && !state.hardware.sdLoggingDisabledForSession) {
        state.logClock.currentLogPath = getAvailableLogPath(
            state.logClock.currentYear,
            state.logClock.currentMonth,
            state.logClock.currentDay,
            state.logClock.currentHour,
            state.provisioning.bootSessionId);
        Serial.printf("New log path: %s\n", state.logClock.currentLogPath.c_str());
    }

#if ENABLE_BACKGROUND_SYNC
    initBackgroundSync(newId,
                       state.provisioning.deviceMac,
                       state.provisioning.wifiNetworks,
                       state.provisioning.wifiNetworkCount);
#endif
}

static void handlePowerLoss() {
    if (isPowerLost()) {
        Serial.println("Power loss detected - shutting down");
        executeShutdown();
    }
}

static void tickBackgroundSync(BackgroundSyncInputs &backgroundSync,
                               const LogClockState &logClock) {
#if ENABLE_BACKGROUND_SYNC
    updateBackgroundSyncInputs(backgroundSync.speedMph,
                               backgroundSync.gpsValid,
                               logClock.currentLogPath,
                               backgroundSync.lastLoopElapsedMs);
    syncTick();
#endif
    if (backgroundSyncActive) {
        serviceStatusLed();
    }
}

static GPSRecord sampleGps(LoopStats &loopStats) {
    GPSRecord gpsRecord;
    unsigned long sectionStart = millis();
    readGPS(gpsRecord);
    loopStats.gpsReadMsThisSecond += millis() - sectionStart;
    return gpsRecord;
}

static void maybeAcquirePostTimeoutFix(HardwareState &hardware, const GPSRecord &gps) {
    if (!hardware.gpsFixAcquired && gps.gps_valid) {
        hardware.gpsFixAcquired = true;
        syncRTCFromGPS(gps);
        Serial.println("GPS fix acquired (post-timeout)");
    }
}

static void maybeRotateLogSegment(LogClockState &logClock,
                                  const HardwareState &hardware,
                                  const ProvisioningState &provisioning,
                                  const GPSRecord &gps) {
    if (!(gps.fresh_update && gps.gps_valid && gps.year > 2000)) {
        return;
    }
    if (!isNewLogSegment(logClock, gps)) {
        return;
    }

    bool newDay = (gps.day != logClock.currentDay ||
                   gps.month != logClock.currentMonth ||
                   gps.year != logClock.currentYear);
    Serial.println(newDay ? "Day rollover detected" : "Hour rollover detected");
    if (newDay) initMetrics();
    logClock.currentYear = gps.year;
    logClock.currentMonth = gps.month;
    logClock.currentDay = gps.day;
    logClock.currentHour = gps.hour;
    if (hardware.sdAvailable && !hardware.sdLoggingDisabledForSession) {
        closeLogFile();
        logClock.currentLogPath = getAvailableLogPath(logClock.currentYear,
                                                      logClock.currentMonth,
                                                      logClock.currentDay,
                                                      logClock.currentHour,
                                                      provisioning.bootSessionId);
        if (newDay) {
            resetSyncOffset(logClock.currentYear, logClock.currentMonth, logClock.currentDay);
        }
    }
}

static void sampleImu(const HardwareState &hardware, LoopStats &loopStats) {
    if (hardware.imuAvailable) {
        unsigned long sectionStart = millis();
        readAccelFIFO();
        loopStats.imuReadMsThisSecond += millis() - sectionStart;
    }
}

static void updatePerTickMetrics(LoopStats &loopStats, const GPSRecord &gps) {
    if (gps.fresh_update) {
        loopStats.gpsFreshUpdatesThisSecond++;
        unsigned long sectionStart = millis();
        updateMetrics(gps, loopStats.lastAccelSummary);
        loopStats.metricsMsThisSecond += millis() - sectionStart;
    }
}

static bool writeCurrentRecord(HardwareState &hardware,
                               const LogClockState &logClock,
                               LoopStats &loopStats,
                               const GPSRecord &gps) {
    bool shouldLog = gps.fresh_update || hardware.imuAvailable;
    bool logWriteSucceeded = false;

    if (!hardware.sdAvailable || hardware.sdLoggingDisabledForSession || !shouldLog) {
        return false;
    }

    loopStats.writesAttemptedThisSecond++;
#if GPS_TEST_DISABLE_SD_WRITES
    logWriteSucceeded = true;
#else
    const unsigned long nowMs = millis();
    if (hardware.lastSdOpenFailureMs != 0 &&
        (nowMs - hardware.lastSdOpenFailureMs) < LOG_OPEN_RETRY_BACKOFF_MS) {
        return false;
    }

    unsigned long sectionStart = millis();
    if (!openLogFile(logClock.currentLogPath)) {
        loopStats.openFailuresThisSecond++;
        hardware.lastSdOpenFailureMs = millis();
        if (hardware.consecutiveSdOpenFailures < 0xFF) {
            hardware.consecutiveSdOpenFailures++;
        }
        if (hardware.consecutiveSdOpenFailures >= SD_OPEN_FAILURE_LIMIT) {
            hardware.sdLoggingDisabledForSession = true;
            closeLogFile();
            Serial.println("SD logging disabled for this session after repeated open failures");
        }
        loopStats.sdWriteMsThisSecond += millis() - sectionStart;
    } else {
        hardware.lastSdOpenFailureMs = 0;
        hardware.consecutiveSdOpenFailures = 0;
        logWriteSucceeded = writeRecord(logClock.currentLogPath, gps, loopStats.lastAccelSummary);
        loopStats.sdWriteMsThisSecond += millis() - sectionStart;
        if (logWriteSucceeded) {
            loopStats.writesSucceededThisSecond++;
        } else {
            loopStats.writeFailuresThisSecond++;
        }
    }
#endif

    return logWriteSucceeded;
}

static void handlePerSecondTasks(HardwareState &hardware,
                                 LoopStats &loopStats,
                                 const GPSRecord &gps) {
    if (loopStats.loopCounter < DISPLAY_UPDATE_INTERVAL) {
        return;
    }

    GPSWatchdogResult gpsWatchdog = runGPSWatchdog(loopStats.gpsRecoveryState,
                                                   loopStats.gpsFreshUpdatesThisSecond,
                                                   hardware.gpsAvailable);
    loopStats.gpsDebugStatsThisSecond = gpsWatchdog.stats;
    hardware.gpsAvailable = gpsWatchdog.gps_available;
    if (LOG_RATE_DEBUG) {
        char sigHex[3 * 8] = {};
        formatNonUbxHex(loopStats.gpsDebugStatsThisSecond, sigHex, sizeof(sigHex));
        Serial.printf("[%lu] log_rate: loop=%d gpsBaud=%lu gpsFresh=%lu gpsBytes=%lu pvt=%lu dop=%lu nonUbx=%lu zero=%lu dollars=%lu sync2bad=%lu sig='%s' sigHex='%s' cksumErr=%lu overlen=%lu writes=%lu/%lu openFail=%lu writeFail=%lu gpsMs=%lu imuMs=%lu metricsMs=%lu sdMs=%lu displayMs=%lu loopMs=%lu\n",
                      millis(),
                      loopStats.loopCounter,
                      getGPSUartBaud(),
                      static_cast<unsigned long>(loopStats.gpsFreshUpdatesThisSecond),
                      static_cast<unsigned long>(loopStats.gpsDebugStatsThisSecond.bytes_read),
                      static_cast<unsigned long>(loopStats.gpsDebugStatsThisSecond.nav_pvt_messages),
                      static_cast<unsigned long>(loopStats.gpsDebugStatsThisSecond.nav_dop_messages),
                      static_cast<unsigned long>(loopStats.gpsDebugStatsThisSecond.non_ubx_bytes),
                      static_cast<unsigned long>(loopStats.gpsDebugStatsThisSecond.zero_bytes),
                      static_cast<unsigned long>(loopStats.gpsDebugStatsThisSecond.non_ubx_dollar_signs),
                      static_cast<unsigned long>(loopStats.gpsDebugStatsThisSecond.sync2_mismatches),
                      loopStats.gpsDebugStatsThisSecond.non_ubx_prefix,
                      sigHex,
                      static_cast<unsigned long>(loopStats.gpsDebugStatsThisSecond.ubx_checksum_failures),
                      static_cast<unsigned long>(loopStats.gpsDebugStatsThisSecond.ubx_overlength_resets),
                      static_cast<unsigned long>(loopStats.writesSucceededThisSecond),
                      static_cast<unsigned long>(loopStats.writesAttemptedThisSecond),
                      static_cast<unsigned long>(loopStats.openFailuresThisSecond),
                      static_cast<unsigned long>(loopStats.writeFailuresThisSecond),
                      static_cast<unsigned long>(loopStats.gpsReadMsThisSecond),
                      static_cast<unsigned long>(loopStats.imuReadMsThisSecond),
                      static_cast<unsigned long>(loopStats.metricsMsThisSecond),
                      static_cast<unsigned long>(loopStats.sdWriteMsThisSecond),
                      static_cast<unsigned long>(loopStats.displayMsThisSecond),
                      static_cast<unsigned long>(loopStats.loopMsThisSecond));
    }

    resetPerSecondLoopStats(loopStats);
    updateSpeedBands(gps.speed_mph);

    if (hardware.displayAvailable) {
        const float freeSpaceGb = hardware.sdAvailable ? hardware.cachedSDFreeSpaceGb : 0.0f;
        if (hardware.gpsFixAcquired || gps.gps_valid) {
            const TripMetrics &m = getCurrentMetrics();
            queueDisplayMainScreen(
                gps.satellites,
                getLoggingElapsedSec(),
                freeSpaceGb,
                gps.speed_mph,
                m.total_distance_miles,
                hardware.imuAvailable,
                hardware.gpsAvailable,
                hardware.sdAvailable,
                hardware.sdLoggingDisabledForSession,
                readVoltage()
            );
        } else {
            queueDisplayNoFix(gps.satellites);
        }
    }

    loopStats.loopCounter = 0;
}

static void serviceDisplayQueue(const HardwareState &hardware, LoopStats &loopStats) {
    if (hardware.displayAvailable
#if GPS_TEST_DISABLE_DISPLAY_SERVICE
        && false
#endif
        ) {
        unsigned long sectionStart = millis();
        if (serviceDisplay()) {
            loopStats.displayMsThisSecond += millis() - sectionStart;
        }
    }
}

static void maintainLoopTiming(BackgroundSyncInputs &backgroundSync,
                               LoopStats &loopStats,
                               unsigned long loopStart,
                               const GPSRecord &gps) {
    unsigned long elapsed = millis() - loopStart;
    backgroundSync.speedMph = gps.speed_mph;
    backgroundSync.gpsValid = gps.gps_valid;
    backgroundSync.lastLoopElapsedMs = elapsed;
    loopStats.loopMsThisSecond += elapsed;
    if (elapsed < LOOP_INTERVAL_MS) {
        delay(LOOP_INTERVAL_MS - elapsed);
    }
}

}  // namespace

namespace runtime {

void tick(AppState &state) {
#if SD_WRITE_ONLY_TEST_MODE
    (void)state;
    delay(1000);
    return;
#endif

    unsigned long loopStart = millis();
    if (pollDisplaySwitch(state.hardware, state.displaySwitch)) {
        handleDriverSwitch(state);
    }
    handlePowerLoss();
    tickBackgroundSync(state.backgroundSync, state.logClock);

    GPSRecord gpsRecord = sampleGps(state.loopStats);
    maybeAcquirePostTimeoutFix(state.hardware, gpsRecord);
    maybeRotateLogSegment(state.logClock, state.hardware, state.provisioning, gpsRecord);

    sampleImu(state.hardware, state.loopStats);
    state.loopStats.lastAccelSummary =
        computeAccelSummary(gpsRecord.gps_valid, gpsRecord.speed_mph, gpsRecord.heading_deg);
    resetAccelBuffer();

    state.loopStats.loopCounter++;
    updatePerTickMetrics(state.loopStats, gpsRecord);

    bool logWriteSucceeded = writeCurrentRecord(state.hardware,
                                                state.logClock,
                                                state.loopStats,
                                                gpsRecord);
    updateLoggingLed(logWriteSucceeded);

    handlePerSecondTasks(state.hardware, state.loopStats, gpsRecord);
    serviceDisplayQueue(state.hardware, state.loopStats);
    maintainLoopTiming(state.backgroundSync, state.loopStats, loopStart, gpsRecord);
}

}  // namespace runtime
