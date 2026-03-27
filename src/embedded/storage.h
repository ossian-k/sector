#pragma once

#include <Arduino.h>
#include <SD.h>
#include "gps.h"
#include "accel.h"

// SD mutex — set true immediately before SD.open() in the write path,
// false immediately after file.close(). Background sync checks this
// before touching the SD card and skips its iteration if true.
extern volatile bool sdBusy;

// Initialise SD card via SPI
// Returns false on failure
bool initSD();

// True when the SD card filesystem was mounted successfully.
bool isSDMounted();

// Create /logs directory if missing
// Returns false on failure
bool initLogsDir();

// Get the log file path for a given date: /logs/YYYY-MM-DD.log
String getLogPath(int year, uint8_t month, uint8_t day);

// Get the metrics file path for a given date: /logs/YYYY-MM-DD.metrics
String getMetricsPath(int year, uint8_t month, uint8_t day);

// Open (or reopen) the log file for persistent appending.
// Must be called before writeRecord(). Call again on day rollover.
bool openLogFile(const String &logPath);

// Flush the log file to SD — call on shutdown or day rollover.
void flushLogFile();

// Flush and close the log file — call before deep sleep.
void closeLogFile();

// Write a single CSV record to the open log file.
// Stored plaintext columns: seq,timestamp,latitude,longitude,altitude_m,
// speed_mph,heading_deg,satellites,hdop,max_g,max_lateral_g,rms_vibration,
// avg_g,gps_valid,avg_x,avg_y,avg_z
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

// Call once at boot after loading NVS. Decodes hex key, initialises mbedTLS
// GCM context, generates per-boot nonce salt via esp_fill_random().
// Returns false if key is missing, wrong length, or mbedTLS init fails.
bool initEncryption(const String &aesKeyHex);

// Read and decrypt one record from an open File at its current position.
// Writes decrypted CSV line (null-terminated) into outBuf (max outBufLen bytes).
// Returns number of plaintext bytes written, or -1 on EOF or auth failure.
int readAndDecryptRecord(File &file, char *outBuf, size_t outBufLen);
