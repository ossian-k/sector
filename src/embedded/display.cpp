#include "display.h"
#include "config.h"
#include <U8g2lib.h>
#include <Wire.h>

// SSD1315 128x64 I2C — compatible with SSD1306 driver
static U8G2_SSD1306_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, /* reset=*/ U8X8_PIN_NONE);
static bool displayOk = false;

bool initDisplay() {
    u8g2.setI2CAddress(OLED_I2C_ADDR << 1);  // U8g2 expects 8-bit address
    if (!u8g2.begin()) {
        displayOk = false;
        return false;
    }
    displayOk = true;
    u8g2.setContrast(128);
    return true;
}

bool isDisplayAvailable() {
    return displayOk;
}

void displayBootSplash() {
    if (!displayOk) return;
    u8g2.clearBuffer();
    u8g2.setFont(u8g2_font_helvB12_tr);
    u8g2.drawStr(10, 28, "GPS Logger");
    u8g2.setFont(u8g2_font_helvR08_tr);
    u8g2.drawStr(30, 48, "Booting...");
    u8g2.sendBuffer();
}

void displayMainScreen(int satellites, int fixType, unsigned long elapsedSec,
                       int syncedCount, int pendingCount, float sdFreeGB,
                       float speedMph, float distanceMiles,
                       bool bgSyncActive, uint32_t recordsSynced,
                       bool imuOk, bool gpsOk,
                       float inputVoltage) {
    if (!displayOk) return;
    u8g2.clearBuffer();

    // Row 1: Satellite count (large) + fix badge
    u8g2.setFont(u8g2_font_helvB14_tr);
    char satBuf[8];
    snprintf(satBuf, sizeof(satBuf), "%d", satellites);
    u8g2.drawStr(0, 15, satBuf);

    u8g2.setFont(u8g2_font_helvR08_tr);
    u8g2.drawStr(u8g2.getStrWidth(satBuf) + 4, 10, "SAT");

    // Fix badge
    const char *fixStr = (fixType == 3) ? "[3D]" : (fixType == 2) ? "[2D]" : "[--]";
    u8g2.drawStr(100, 10, fixStr);

    // Row 2: REC dot + elapsed time
    u8g2.drawDisc(4, 26, 3);  // Recording dot (solid at 10Hz)
    u8g2.drawStr(12, 29, "REC");

    char timeBuf[12];
    unsigned long h = elapsedSec / 3600;
    unsigned long m = (elapsedSec % 3600) / 60;
    unsigned long s = elapsedSec % 60;
    snprintf(timeBuf, sizeof(timeBuf), "%02lu:%02lu:%02lu", h, m, s);
    u8g2.drawStr(76, 29, timeBuf);

    // Row 3: Sensor warnings if any, otherwise sync status
    char row3Buf[28];
    if (!imuOk || !gpsOk) {
        snprintf(row3Buf, sizeof(row3Buf), "FAIL:%s%s",
                 !gpsOk ? " GPS" : "",
                 !imuOk ? " IMU" : "");
    } else if (bgSyncActive) {
        snprintf(row3Buf, sizeof(row3Buf), "SYNCING... %uk rec", (unsigned)(recordsSynced / 1000));
    } else {
        snprintf(row3Buf, sizeof(row3Buf), "SYNC %d done %d left", syncedCount, pendingCount);
    }
    u8g2.drawStr(0, 44, row3Buf);

    // Row 4: input voltage, SD free space, speed, distance
    char row4Buf[32];
    snprintf(row4Buf, sizeof(row4Buf), "%.1fV SD%.1fG %dmph %dmi",
             inputVoltage, sdFreeGB, (int)speedMph, (int)distanceMiles);
    u8g2.drawStr(0, 60, row4Buf);

    u8g2.sendBuffer();
}

void displayBootSync(const char *wifiStatus, const char *currentFile,
                     int currentFileNum, int totalFiles) {
    if (!displayOk) return;
    u8g2.clearBuffer();
    u8g2.setFont(u8g2_font_helvR08_tr);

    char line1[28];
    snprintf(line1, sizeof(line1), "WiFi: %s", wifiStatus);
    u8g2.drawStr(0, 12, line1);

    u8g2.drawStr(0, 28, "SYNCING");

    if (currentFile) {
        // Truncate filename if needed
        u8g2.drawStr(0, 44, currentFile);
    }

    char progBuf[20];
    snprintf(progBuf, sizeof(progBuf), "%d / %d files", currentFileNum, totalFiles);
    u8g2.drawStr(0, 60, progBuf);

    u8g2.sendBuffer();
}

void displayWaitingForFix(int satellites) {
    if (!displayOk) return;
    u8g2.clearBuffer();
    u8g2.setFont(u8g2_font_helvR08_tr);
    u8g2.drawStr(0, 20, "WAITING FOR FIX");

    char satBuf[24];
    snprintf(satBuf, sizeof(satBuf), "%d SAT...    need %d", satellites, MIN_SATELLITES);
    u8g2.drawStr(0, 40, satBuf);

    u8g2.sendBuffer();
}

void displayNoFix(int satellites) {
    if (!displayOk) return;
    u8g2.clearBuffer();
    u8g2.setFont(u8g2_font_helvR08_tr);

    char buf[32];
    snprintf(buf, sizeof(buf), "%d SAT  NO FIX", satellites);
    u8g2.drawStr(0, 30, buf);

    // REC dot
    u8g2.drawDisc(108, 27, 3);
    u8g2.drawStr(116, 30, "REC");

    u8g2.sendBuffer();
}

void displayError(const char *errorMsg) {
    if (!displayOk) return;
    u8g2.clearBuffer();

    // Inverted [ERROR] badge
    u8g2.setFont(u8g2_font_helvB08_tr);
    u8g2.setDrawColor(1);
    u8g2.drawBox(0, 0, 128, 16);
    u8g2.setDrawColor(0);
    u8g2.drawStr(36, 12, "[ERROR]");
    u8g2.setDrawColor(1);

    // Error message
    u8g2.setFont(u8g2_font_helvR08_tr);
    u8g2.drawStr(0, 40, errorMsg);

    u8g2.sendBuffer();
}

void displayShutdown(float voltage) {
    if (!displayOk) return;
    u8g2.clearBuffer();

    // Inverted [SHUTDOWN] badge
    u8g2.setFont(u8g2_font_helvB08_tr);
    u8g2.setDrawColor(1);
    u8g2.drawBox(0, 0, 128, 16);
    u8g2.setDrawColor(0);
    u8g2.drawStr(20, 12, "[SHUTDOWN]");
    u8g2.setDrawColor(1);

    u8g2.setFont(u8g2_font_helvR08_tr);
    u8g2.drawStr(0, 34, "Power loss detected");
    u8g2.drawStr(0, 48, "Saving data...");

    char vBuf[16];
    snprintf(vBuf, sizeof(vBuf), "V_in: %.2fV", voltage);
    u8g2.drawStr(0, 62, vBuf);

    u8g2.sendBuffer();
}
