#include "storage.h"
#include "config.h"
#include <SD.h>
#include <SPI.h>

static SPIClass spiSD(FSPI);

volatile bool sdBusy = false;

bool initSD() {
    spiSD.begin(SD_CLK_PIN, SD_MISO_PIN, SD_MOSI_PIN, SD_CS_PIN);
    if (!SD.begin(SD_CS_PIN, spiSD)) {
        return false;
    }
    return true;
}

bool initLogsDir() {
    if (!SD.exists(LOG_DIR)) {
        return SD.mkdir(LOG_DIR);
    }
    return true;
}

String getLogPath(int year, uint8_t month, uint8_t day) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%s/%04d-%02d-%02d%s", LOG_DIR, year, month, day, LOG_EXTENSION);
    return String(buf);
}

String getMetricsPath(int year, uint8_t month, uint8_t day) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%s/%04d-%02d-%02d%s", LOG_DIR, year, month, day, METRICS_EXTENSION);
    return String(buf);
}

bool writeRecord(const String &logPath, const GPSRecord &gps, const AccelSummary &accel) {
    sdBusy = true;
    File file = SD.open(logPath, FILE_APPEND);
    if (!file) {
        sdBusy = false;
        return false;
    }

    // CSV: timestamp, lat, lon, alt_m, speed_mph, heading_deg,
    //      satellites, max_g, max_lat_g, rms_vib, avg_g, gps_valid,
    //      avg_x, avg_y, avg_z
    char timestamp[32];
    snprintf(timestamp, sizeof(timestamp), "%04d-%02d-%02dT%02d:%02d:%02d.%02dZ",
             gps.year, gps.month, gps.day,
             gps.hour, gps.minute, gps.second, gps.centisecond);

    file.printf("%s,%.7f,%.7f,%.1f,%.1f,%.1f,%d,%.3f,%.3f,%.4f,%.3f,%d,%.4f,%.4f,%.4f\n",
                timestamp,
                gps.latitude, gps.longitude,
                gps.altitude_m, gps.speed_mph, gps.heading_deg,
                gps.satellites,
                accel.valid ? accel.max_g_force : 0.0f,
                accel.valid ? accel.max_lateral_g : 0.0f,
                accel.valid ? accel.rms_vibration : 0.0f,
                accel.valid ? accel.avg_g_force : 0.0f,
                gps.gps_valid ? 1 : 0,
                accel.valid ? accel.avg_x : 0.0f,
                accel.valid ? accel.avg_y : 0.0f,
                accel.valid ? accel.avg_z : 0.0f);

    file.close();  // Close after every write
    sdBusy = false;
    return true;
}

float getSDFreeSpaceGB() {
    uint64_t totalBytes = SD.totalBytes();
    uint64_t usedBytes = SD.usedBytes();
    return (float)(totalBytes - usedBytes) / (1024.0f * 1024.0f * 1024.0f);
}

int countUnsyncedFiles() {
    int count = 0;
    File dir = SD.open(LOG_DIR);
    if (!dir) return 0;

    File entry;
    while ((entry = dir.openNextFile())) {
        String name = entry.name();
        if (name.endsWith(LOG_EXTENSION) && !name.endsWith(SYNCED_EXTENSION)) {
            count++;
        }
        entry.close();
    }
    dir.close();
    return count;
}

int countSyncedFiles() {
    int count = 0;
    File dir = SD.open(LOG_DIR);
    if (!dir) return 0;

    File entry;
    while ((entry = dir.openNextFile())) {
        String name = entry.name();
        if (name.endsWith(SYNCED_EXTENSION)) {
            count++;
        }
        entry.close();
    }
    dir.close();
    return count;
}

int getUnsyncedFiles(String *paths, int maxFiles) {
    int count = 0;
    File dir = SD.open(LOG_DIR);
    if (!dir) return 0;

    File entry;
    while ((entry = dir.openNextFile()) && count < maxFiles) {
        String name = entry.name();
        if (name.endsWith(LOG_EXTENSION) && !name.endsWith(SYNCED_EXTENSION)) {
            paths[count++] = String(LOG_DIR) + "/" + name;
        }
        entry.close();
    }
    dir.close();
    return count;
}

bool markFileSynced(const String &logPath) {
    String syncedPath = logPath + ".synced";
    // SD library rename: remove leading slash issues
    return SD.rename(logPath.c_str(), syncedPath.c_str());
}

int getUnsyncedMetricsFiles(String *paths, int maxFiles) {
    int count = 0;
    File dir = SD.open(LOG_DIR);
    if (!dir) return 0;

    File entry;
    while ((entry = dir.openNextFile()) && count < maxFiles) {
        String name = entry.name();
        if (name.endsWith(METRICS_EXTENSION)) {
            // Check if there's a corresponding .synced marker
            // Metrics don't get renamed, so we track via a simple approach:
            // upload all .metrics files each boot (server upserts)
            paths[count++] = String(LOG_DIR) + "/" + name;
        }
        entry.close();
    }
    dir.close();
    return count;
}
