#pragma once

#include <Arduino.h>
#include <SD.h>
#include "gps.h"
#include "accel.h"

extern volatile bool sdBusy;

bool initSD();
bool isSDMounted();
void configureStoragePaths(const String &deviceId);
bool initLogsDir();
bool probeSDWriteAccess();

// /<device-id>/log/YYYY-MM-DD-HH-bNNNNNNNN.logenc
String getLogPath(int year, uint8_t month, uint8_t day, uint8_t hour, uint32_t bootSessionId = 0);
String getAvailableLogPath(int year, uint8_t month, uint8_t day, uint8_t hour, uint32_t bootSessionId = 0);

String getUploadManifestPath();

bool openLogFile(const String &logPath);
void flushLogFile();
void closeLogFile();

bool writeRecord(const String &logPath, const GPSRecord &gps, const AccelSummary &accel);

float getSDFreeSpaceGB();

int countUnsyncedFiles();
int getUnsyncedFiles(String *paths, int maxFiles);
int getUnsyncedFilesPage(String *paths, int maxFiles, int skipFiles);
bool getNextUnsyncedClosedLogFile(String *pathOut, const String &activeLogPath);

String getCurrentOpenLogPath();

bool initEncryption(const String &aesKeyHex);
int readAndDecryptRecord(File &file, char *outBuf, size_t outBufLen);
