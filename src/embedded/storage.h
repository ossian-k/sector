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

// Configure the per-device on-card layout root.
void configureStoragePaths(const String &deviceId);

// Create the per-device directories if missing.
// Returns false on failure
bool initLogsDir();

// Get the encrypted log path for a given UTC date/hour and boot session:
// /<device-id>/log/YYYY-MM-DD-HH-bNNNNNNNN.logenc
// If bootSessionId is zero, the legacy hourly filename is returned.
String getLogPath(int year, uint8_t month, uint8_t day, uint8_t hour, uint32_t bootSessionId = 0);

// Get the metrics file path for a given date: /<device-id>/metrics/YYYY-MM-DD.metrics
String getMetricsPath(int year, uint8_t month, uint8_t day);

// Get the upload manifest path for the configured device root.
String getUploadManifestPath();

// Open (or reopen) the log file for persistent appending.
// Must be called before writeRecord(). Call again on day rollover.
bool openLogFile(const String &logPath);

// Flush the log file to SD — call on shutdown or day rollover.
void flushLogFile();

// Flush and close the log file — call before deep sleep.
void closeLogFile();

// Write one packed binary telemetry record to the open encrypted .logenc file.
// Decrypted CSV columns: seq,timestamp,latitude,longitude,altitude_m,
// speed_mph,heading_deg,satellites,hdop,max_g,max_lateral_g,rms_vibration,
// avg_g,gps_valid,avg_x,avg_y,avg_z,gyro_x,gyro_y,gyro_z,longitudinal_g,
// lateral_g,vertical_g,yaw_rate_dps,mount_yaw_offset_deg,mount_roll_offset_deg,
// mount_pitch_offset_deg,mount_status_bits
bool writeRecord(const String &logPath, const GPSRecord &gps, const AccelSummary &accel);

// Get SD card free space in GB
float getSDFreeSpaceGB();

// Count closed .logenc files in the configured log directory.
int countUnsyncedFiles();

// Count .metrics files in the configured metrics directory.
int countSyncedFiles();

// Get list of closed .logenc file paths.
int getUnsyncedFiles(String *paths, int maxFiles);
int getUnsyncedFilesPage(String *paths, int maxFiles, int skipFiles);
bool getNextUnsyncedClosedLogFile(String *pathOut, const String &activeLogPath);

// Get list of .metrics file paths that haven't been synced
int getUnsyncedMetricsFiles(String *paths, int maxFiles);
int getUnsyncedMetricsFilesPage(String *paths, int maxFiles, int skipFiles);

// Return the currently open log path, or an empty string if no file is open.
String getCurrentOpenLogPath();

// Call once at boot after loading NVS. Decodes the AES-128 key and initialises
// AES-CTR/HMAC-SHA256 contexts used by the .logenc file format.
// Returns false if key is missing, wrong length, or mbedTLS init fails.
bool initEncryption(const String &aesKeyHex);

// Read and decrypt one record from an open File at its current position.
// Writes a decoded CSV line (null-terminated) into outBuf (max outBufLen bytes).
// Returns number of plaintext bytes written, or -1 on EOF/format failure.
int readAndDecryptRecord(File &file, char *outBuf, size_t outBufLen);
