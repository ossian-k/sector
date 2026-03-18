#pragma once

#include <Arduino.h>
#include "gps.h"
#include "accel.h"

// SD mutex — set true immediately before SD.open() in the write path,
// false immediately after file.close(). Background sync checks this
// before touching the SD card and skips its iteration if true.
extern volatile bool sdBusy;

// Initialise SD card via SPI
// Returns false on failure
bool initSD();

// Create /logs directory if missing
// Returns false on failure
bool initLogsDir();

// Get the log file path for a given date: /logs/YYYY-MM-DD.log
String getLogPath(int year, uint8_t month, uint8_t day);

// Get the metrics file path for a given date: /logs/YYYY-MM-DD.metrics
String getMetricsPath(int year, uint8_t month, uint8_t day);

// Write a single CSV record to the log file (open, append, close pattern)
bool writeRecord(const String &logPath, const GPSRecord &gps, const AccelSummary &accel);

// Get SD card free space in GB
float getSDFreeSpaceGB();

// Count .log files (unsynced) in /logs
int countUnsyncedFiles();

// Count .log.synced files in /logs
int countSyncedFiles();

// Get list of unsynced .log file paths
int getUnsyncedFiles(String *paths, int maxFiles);

// Rename .log to .log.synced after successful upload
bool markFileSynced(const String &logPath);

// Get list of .metrics file paths that haven't been synced
int getUnsyncedMetricsFiles(String *paths, int maxFiles);
