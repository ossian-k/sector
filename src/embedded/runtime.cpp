#include <Arduino.h>
#include <time.h>
#include <ctype.h>
#include <string.h>

#ifndef UNIT_TEST
#include <esp_system.h>
#endif

#include "runtime.h"

#include "config.h"
#include "power.h"
#include "gps.h"
#include "accel.h"
#include "storage.h"
#include "metrics.h"
#include "display.h"
#include "sync.h"
#include "provisioning.h"
#include "espnow_sync.h"
#include "closed_file_catalog_store.h"
#include "closed_file_id.h"

namespace {

static constexpr unsigned long DISPLAY_SWITCH_DEBOUNCE_MS = 50;
static constexpr unsigned long LOG_OPEN_RETRY_BACKOFF_MS = 1000;
static constexpr uint8_t SD_OPEN_FAILURE_LIMIT = 3;
static ClosedFileCatalogStore gClosedFileCatalog;
static String gClosedFileCatalogRoot;

// Every runtime SD write fault funnels through here. CLOSED_FILE_SYNC_PLAN.md:
// "stop further SD writes, retain diagnostics, close what can safely be
// closed, and reboot into the qualification ladder. Never hot-remount." The
// restart is what re-runs initSD()'s ladder; re-probing in place is
// deliberately not attempted, because SD.end()/SD.begin() with handles
// possibly still live is the use-after-free path the vendored SD library is
// patched around (scripts/patch_sd_library.py).
//
// Logging is already disabled by the time control reaches here, so a restart
// costs only a GPS reacquisition - strictly less than staying wedged for the
// remainder of the session, which is what used to happen. Once the budget is
// spent the fault is absorbed and the device keeps running with logging off,
// exactly as it did before.
static void disableSdLoggingForSession(HardwareState &hardware, const char *reason) {
    hardware.sdLoggingDisabledForSession = true;
    closeLogFile();  // a faulted close deliberately writes no HMAC
    Serial.printf("SD logging disabled for this session: %s\n", reason);
    // handlePowerLoss() seals through this same path, so a fault there must
    // not divert into a restart: the caller is on its way to executeShutdown()
    // with only supercap hold-up left, and rebooting would spend that on a
    // boot the card is in no state to complete. Leaving the session unmarked
    // is the correct outcome anyway - it is the dirty-shutdown evidence that
    // schedules the next boot's integrity sweep.
    if (isPowerLost()) {
        Serial.println("SD recovery: power loss in progress, shutting down instead of restarting");
        return;
    }
    if (!sdRecoveryConsumeRebootBudget()) {
        Serial.printf("SD recovery: %u restarts already spent this power cycle, "
                      "staying disabled until the next power-on\n",
                      (unsigned)sdRecoveryRebootsUsed());
        return;
    }
    Serial.printf("SD recovery: restarting into the qualification ladder (%u of %u)\n",
                  (unsigned)sdRecoveryRebootsUsed(), (unsigned)SD_RECOVERY_REBOOT_LIMIT);
    Serial.flush();
#ifndef UNIT_TEST
    esp_restart();
#endif
}

static bool parseAesKey(const String &hex, uint8_t out[ENCRYPTION_KEY_LEN]) {
    if (hex.length() != ENCRYPTION_KEY_LEN * 2) return false;
    for (int i = 0; i < ENCRYPTION_KEY_LEN; ++i) {
        const char digits[] = "0123456789abcdef";
        char hi = (char)tolower((unsigned char)hex[i * 2]);
        char lo = (char)tolower((unsigned char)hex[i * 2 + 1]);
        const char *h = strchr(digits, hi);
        const char *l = strchr(digits, lo);
        if (!h || !l) return false;
        out[i] = (uint8_t)(((h - digits) << 4) | (l - digits));
    }
    return true;
}

static bool registerClosedFile(const String &path, const ProvisioningState &provisioning,
                               const LogSlotSummary &summary,
                               const uint32_t *sealedSize = nullptr,
                               const uint32_t *sealedCrc = nullptr) {
    uint8_t key[ENCRYPTION_KEY_LEN];
    uint8_t fileId[CLOSED_FILE_ID_BYTES];
    uint32_t size = 0, crc = 0;
    String relative = path;
    if (relative.startsWith("/")) relative = relative.substring(1);
    const String root = getClosedFileCatalogRoot();
    if (!parseAesKey(provisioning.aesKeyHex, key)) return false;
    if (sealedSize) size = *sealedSize;
    else if (!getClosedFileSize(path, size)) return false;
    if (sealedCrc) crc = *sealedCrc;
    else if (!computeClosedFileCrc(path, crc)) return false;
    if (!deriveClosedFileId(key, sizeof(key), relative.c_str(), fileId)) return false;
    CatalogRow row;
    catalogInitializeRow(row);
    memcpy(row.fileId, fileId, sizeof(row.fileId));
    row.sizeBytes = size;
    row.crc32 = crc;
    row.bootId = provisioning.bootSessionId;
    row.firstSeq = summary.firstSeq;
    row.lastSeq = summary.lastSeq;
    row.firstTsMs = summary.firstTsMs;
    row.lastTsMs = summary.lastTsMs;
    row.recordCount = summary.recordCount;
    if (!catalogSetText(row.canonicalPath, sizeof(row.canonicalPath), relative.c_str()) ||
        !catalogSetText(row.source, sizeof(row.source), provisioning.activeDeviceId.c_str())) return false;
    if (gClosedFileCatalogRoot != root) {
        if (!gClosedFileCatalog.begin(root)) return false;
        gClosedFileCatalogRoot = root;
    }
    if (gClosedFileCatalog.hasActiveCanonicalPath(relative.c_str())) return true;
    BENCH_FAULT_CHECKPOINT("catalogue WAL write");
    return gClosedFileCatalog.commitNew(row);
}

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
    loopStats.espNowSyncMsThisSecond = 0;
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

static bool rotateLogSegment(LogClockState &logClock,
                             HardwareState &hardware,
                             const ProvisioningState &provisioning);

static void handleDriverSwitch(AppState &state) {
    const String &newId = state.displaySwitch.stableHigh
        ? state.provisioning.deviceId
        : state.provisioning.deviceIdAlt;

    if (newId.isEmpty()) {
        Serial.println("Driver switch ignored: alt device ID not configured");
        return;
    }

    // The old driver's file must cross the journal -> HMAC -> catalogue
    // commit point while its old identity/root is still active. A bare close
    // here made the file permanently invisible to both closed-file routes.
    if (getCurrentOpenLogPath().length() > 0 &&
        !rotateLogSegment(state.logClock, state.hardware, state.provisioning)) {
        Serial.println("Driver switch deferred: previous log could not be sealed safely");
        return;
    }

    state.provisioning.activeDeviceId = newId;
    Serial.printf("Driver switched to: %s\n", newId.c_str());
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
}

static void handlePowerLoss(AppState &state) {
    if (isPowerLost()) {
        Serial.println("Power loss detected - shutting down");
        // This is the only orderly shutdown path. Seal through the same
        // journal -> HMAC -> catalogue sequence as normal rotation before
        // power.cpp enters deep sleep; a bare close would leave an otherwise
        // recoverable active file invisible to the closed-file catalogue.
        if (state.hardware.sdAvailable && !state.hardware.sdLoggingDisabledForSession &&
            state.logClock.currentLogPath.length() > 0) {
            if (rotateLogSegment(state.logClock, state.hardware, state.provisioning)) {
                markClosedFileSessionClean(state.provisioning);
            }
        } else {
            markClosedFileSessionClean(state.provisioning);
        }
        executeShutdown();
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

// Closes the active log segment, records its content summary, and opens the
// next path for logClock's current date-hour. Within the same hour
// getAvailableLogPath yields a -cNNN sibling, which carries the same
// -b%08lu boot token, so espnow_sync's isThisBootFile/extractBootIdFromPath
// match it either way.
static bool rotateLogSegment(LogClockState &logClock,
                             HardwareState &hardware,
                             const ProvisioningState &provisioning) {
    if (!hardware.sdAvailable || hardware.sdLoggingDisabledForSession) return false;

    if (getCurrentOpenLogPath().length() == 0) {
        logClock.currentLogPath = getAvailableLogPath(logClock.currentYear,
                                                      logClock.currentMonth,
                                                      logClock.currentDay,
                                                      logClock.currentHour,
                                                      provisioning.bootSessionId);
        return true;
    }

    const String closingLogPath = logClock.currentLogPath;
    // Persist the close summary before writing the final HMAC.  If power is
    // cut at any later point, boot can rebuild a valid encrypted file and
    // append it to the manifest without scanning the SD card.
    flushLogFile();
    LogSlotSummary closedSummary;
    getLogSlotSummary(0, closedSummary);
    BENCH_FAULT_CHECKPOINT("active-journal sealing");
    const bool journalSealed = sealActiveLogJournal(closingLogPath, closedSummary);
    BENCH_FAULT_CHECKPOINT("close");
    const bool fileSealed = closeLogFileSafely();
    uint32_t sealedSize = 0, sealedCrc = 0;
    const bool integrityReady = fileSealed && getSealedLogIntegrity(0, sealedSize, sealedCrc);
    if (!journalSealed || !integrityReady) {
        Serial.printf("Closed-file seal failed for %s (journal=%d file=%d)\n",
                      closingLogPath.c_str(), journalSealed ? 1 : 0, integrityReady ? 1 : 0);
        disableSdLoggingForSession(hardware, "closed-file seal failed");
        return false;
    }
    const bool catalogueRegistered = registerClosedFile(closingLogPath, provisioning, closedSummary,
                                                        &sealedSize, &sealedCrc);
    if (!catalogueRegistered) {
        Serial.printf("Closed-file catalogue registration failed for %s\n", closingLogPath.c_str());
    }
    // The catalogue transaction is the v3 sealing commit point. Keep the
    // recovery journal intact if it failed; there is no manifest side path.
    if (catalogueRegistered) {
        clearActiveLogJournal(closingLogPath);
        // A complete seal-and-register cycle is the only proof the card is
        // genuinely healthy, so it is the only thing that restores the restart
        // allowance. Resetting on a successful mount instead would let a card
        // that qualifies at boot and then faults under load restart forever.
        sdRecoveryResetBudget();
    } else {
        disableSdLoggingForSession(hardware, "closed-file catalogue registration failed");
        return false;
    }
    logClock.currentLogPath = getAvailableLogPath(logClock.currentYear,
                                                  logClock.currentMonth,
                                                  logClock.currentDay,
                                                  logClock.currentHour,
                                                  provisioning.bootSessionId);
    return catalogueRegistered;
}

static void maybeRotateLogSegment(LogClockState &logClock,
                                  HardwareState &hardware,
                                  const ProvisioningState &provisioning,
                                  const GPSRecord &gps) {
    // Size/age limits use monotonic time, so they still seal a full segment
    // while GPS is stale. Calendar boundaries remain GPS-authoritative.
    const bool closedFileLimit = activeLogNeedsRotation(millis());
    const bool calendarBoundary = gps.fresh_update && gps.gps_valid && gps.year > 2000 &&
                                  isNewLogSegment(logClock, gps);
    if (!closedFileLimit && !calendarBoundary) {
        return;
    }

    bool newDay = calendarBoundary && (gps.day != logClock.currentDay ||
                   gps.month != logClock.currentMonth ||
                   gps.year != logClock.currentYear);
    Serial.println(closedFileLimit && !calendarBoundary ? "Closed-file size/age rotation" :
                   (newDay ? "Day rollover detected" : "Hour rollover detected"));
    if (newDay) initMetrics();
    if (calendarBoundary) {
        logClock.currentYear = gps.year;
        logClock.currentMonth = gps.month;
        logClock.currentDay = gps.day;
        logClock.currentHour = gps.hour;
    }
    rotateLogSegment(logClock, hardware, provisioning);
    if (newDay && hardware.sdAvailable && !hardware.sdLoggingDisabledForSession) {
        resetSyncOffset(logClock.currentYear, logClock.currentMonth, logClock.currentDay);
    }
}

// Honors espnow_sync's requestLogRotation (storage.h). Runs before
// writeCurrentRecord so the write-first invariant below is preserved, and
// needs no GPS fix of its own — it reuses logClock's already-established
// date-hour rather than deriving a new one.
static void honorRequestedLogRotation(LogClockState &logClock,
                                      HardwareState &hardware,
                                      const ProvisioningState &provisioning) {
    if (!consumeLogRotationRequest()) return;
    if (logClock.currentYear == 0) return;  // no date established yet: nothing to name a file after
    Serial.println("On-demand log rotation requested");
    rotateLogSegment(logClock, hardware, provisioning);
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
    if (!beginActiveLogJournal(logClock.currentLogPath) ||
        !openLogFile(logClock.currentLogPath)) {
        loopStats.openFailuresThisSecond++;
        hardware.lastSdOpenFailureMs = millis();
        if (hardware.consecutiveSdOpenFailures < 0xFF) {
            hardware.consecutiveSdOpenFailures++;
        }
        if (hardware.consecutiveSdOpenFailures >= SD_OPEN_FAILURE_LIMIT) {
            disableSdLoggingForSession(hardware, "repeated log open failures");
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
            if (logSlotWriteFaulted(0)) {
                disableSdLoggingForSession(hardware, "record write fault");
            }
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
        Serial.printf("[%lu] log_rate: loop=%d gpsBaud=%lu gpsFresh=%lu gpsBytes=%lu pvt=%lu dop=%lu nonUbx=%lu zero=%lu dollars=%lu sync2bad=%lu sig='%s' sigHex='%s' cksumErr=%lu overlen=%lu writes=%lu/%lu openFail=%lu writeFail=%lu gpsMs=%lu imuMs=%lu metricsMs=%lu sdMs=%lu espNowMs=%lu displayMs=%lu loopMs=%lu\n",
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
                      static_cast<unsigned long>(loopStats.espNowSyncMsThisSecond),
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

static void maintainLoopTiming(LoopStats &loopStats,
                               unsigned long loopStart) {
    unsigned long elapsed = millis() - loopStart;
    loopStats.loopMsThisSecond += elapsed;
    if (elapsed < LOOP_INTERVAL_MS) {
        delay(LOOP_INTERVAL_MS - elapsed);
    }
}

}  // namespace

namespace runtime {

bool registerRecoveredClosedFile(const String &path, const ProvisioningState &provisioning,
                                 const LogSlotSummary &summary) {
    return registerClosedFile(path, provisioning, summary);
}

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
    handlePowerLoss(state);

    GPSRecord gpsRecord = sampleGps(state.loopStats);
    maybeAcquirePostTimeoutFix(state.hardware, gpsRecord);
    maybeRotateLogSegment(state.logClock, state.hardware, state.provisioning, gpsRecord);

    sampleImu(state.hardware, state.loopStats);
    state.loopStats.lastAccelSummary = computeAccelSummary();
    resetAccelBuffer();

    state.loopStats.loopCounter++;
    updatePerTickMetrics(state.loopStats, gpsRecord);

    // Invariant: writeCurrentRecord always runs, and completes, before
    // espnowSync::tick() on this one thread — an SD read inside tick()
    // (sendData()/refillReadAhead(), which are SD-backed) can therefore
    // never interleave with a log write within a tick. This is the real
    // guarantee protecting the write; it holds as long as tick()'s reads
    // stay synchronous on this thread — if they ever move to a background
    // task, that would need a real mutex, not the sdBusy flag this codebase
    // used to declare (removed: it was never actually set anywhere, see
    // espnow_sync.cpp).
    honorRequestedLogRotation(state.logClock, state.hardware, state.provisioning);
    bool logWriteSucceeded = writeCurrentRecord(state.hardware,
                                                state.logClock,
                                                state.loopStats,
                                                gpsRecord);
    updateLoggingLed(logWriteSucceeded);

    unsigned long espNowSyncStart = millis();
    espnowSync::tick(loopStart);
    state.loopStats.espNowSyncMsThisSecond += millis() - espNowSyncStart;

    handlePerSecondTasks(state.hardware, state.loopStats, gpsRecord);
    serviceDisplayQueue(state.hardware, state.loopStats);
    maintainLoopTiming(state.loopStats, loopStart);
}

}  // namespace runtime
