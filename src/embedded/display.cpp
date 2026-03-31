#include "display.h"
#include "config.h"
#include <U8g2lib.h>
#include <Wire.h>
#include <stdio.h>
#include <string.h>

// SSD1315 128x64 I2C — page buffer mode keeps each I2C burst small enough to
// service incrementally from the main loop.
static U8G2_SSD1306_128X64_NONAME_1_HW_I2C u8g2(U8G2_R0, /* reset=*/ U8X8_PIN_NONE);
static bool displayOk = false;
bool displayEnabled = true;

enum IncrementalScreen {
    SCREEN_NONE,
    SCREEN_MAIN,
    SCREEN_NO_FIX
};

struct MainScreenState {
    int satellites;
    int fixType;
    unsigned long elapsedSec;
    int syncedCount;
    int pendingCount;
    float sdFreeGB;
    float speedMph;
    float distanceMiles;
    bool bgSyncActive;
    uint32_t recordsSynced;
    bool imuOk;
    bool gpsOk;
    float inputVoltage;
};

struct IncrementalFrameState {
    IncrementalScreen screen;
    MainScreenState main;
    int satellites;
};

static IncrementalFrameState pendingFrame;
static IncrementalFrameState activeFrame;
static bool hasPendingFrame = false;
static bool renderInProgress = false;

static MainScreenState makeMainScreenState(int satellites, int fixType, unsigned long elapsedSec,
                                           int syncedCount, int pendingCount, float sdFreeGB,
                                           float speedMph, float distanceMiles,
                                           bool bgSyncActive, uint32_t recordsSynced,
                                           bool imuOk, bool gpsOk,
                                           float inputVoltage) {
    MainScreenState state;
    state.satellites = satellites;
    state.fixType = fixType;
    state.elapsedSec = elapsedSec;
    state.syncedCount = syncedCount;
    state.pendingCount = pendingCount;
    state.sdFreeGB = sdFreeGB;
    state.speedMph = speedMph;
    state.distanceMiles = distanceMiles;
    state.bgSyncActive = bgSyncActive;
    state.recordsSynced = recordsSynced;
    state.imuOk = imuOk;
    state.gpsOk = gpsOk;
    state.inputVoltage = inputVoltage;
    return state;
}

static IncrementalFrameState makeEmptyFrame() {
    IncrementalFrameState frame;
    memset(&frame, 0, sizeof(frame));
    frame.screen = SCREEN_NONE;
    return frame;
}

static void drawMainScreenFrame(const MainScreenState &state) {
    u8g2.setFont(u8g2_font_helvB14_tr);
    char satBuf[8];
    snprintf(satBuf, sizeof(satBuf), "%d", state.satellites);
    u8g2.drawStr(0, 15, satBuf);

    u8g2.setFont(u8g2_font_helvR08_tr);
    u8g2.drawStr(u8g2.getStrWidth(satBuf) + 4, 10, "SAT");

    const char *fixStr = (state.fixType == 3) ? "[3D]" : (state.fixType == 2) ? "[2D]" : "[--]";
    u8g2.drawStr(100, 10, fixStr);

    u8g2.drawDisc(4, 26, 3);
    u8g2.drawStr(12, 29, "REC");

    char timeBuf[12];
    unsigned long h = state.elapsedSec / 3600;
    unsigned long m = (state.elapsedSec % 3600) / 60;
    unsigned long s = state.elapsedSec % 60;
    snprintf(timeBuf, sizeof(timeBuf), "%02lu:%02lu:%02lu", h, m, s);
    u8g2.drawStr(76, 29, timeBuf);

    char row3Buf[28];
    if (!state.imuOk || !state.gpsOk) {
        snprintf(row3Buf, sizeof(row3Buf), "FAIL:%s%s",
                 !state.gpsOk ? " GPS" : "",
                 !state.imuOk ? " IMU" : "");
    } else if (state.bgSyncActive) {
        if (state.recordsSynced >= 1000) {
            snprintf(row3Buf, sizeof(row3Buf), "SYNCING... %uk rec", (unsigned)(state.recordsSynced / 1000));
        } else {
            snprintf(row3Buf, sizeof(row3Buf), "SYNCING...");
        }
    } else {
        snprintf(row3Buf, sizeof(row3Buf), "SYNC %d done %d left", state.syncedCount, state.pendingCount);
    }
    u8g2.drawStr(0, 44, row3Buf);

    char row4Buf[32];
    snprintf(row4Buf, sizeof(row4Buf), "%.1fV SD%.1fG %dmph %dmi",
             state.inputVoltage, state.sdFreeGB, (int)state.speedMph, (int)state.distanceMiles);
    u8g2.drawStr(0, 60, row4Buf);
}

static void drawNoFixFrame(int satellites) {
    u8g2.setFont(u8g2_font_helvR08_tr);

    char buf[32];
    snprintf(buf, sizeof(buf), "%d SAT  NO FIX", satellites);
    u8g2.drawStr(0, 30, buf);

    u8g2.drawDisc(108, 27, 3);
    u8g2.drawStr(116, 30, "REC");
}

static void drawActiveIncrementalFrame() {
    switch (activeFrame.screen) {
        case SCREEN_MAIN:
            drawMainScreenFrame(activeFrame.main);
            break;
        case SCREEN_NO_FIX:
            drawNoFixFrame(activeFrame.satellites);
            break;
        case SCREEN_NONE:
        default:
            break;
    }
}

static void renderBlocking(void (*drawFn)()) {
    if (!displayOk) return;
    renderInProgress = false;
    hasPendingFrame = false;
    u8g2.firstPage();
    do {
        drawFn();
    } while (u8g2.nextPage());
}

static void renderBootSplashFrame() {
    u8g2.setFont(u8g2_font_helvB12_tr);
    u8g2.drawStr(10, 28, "GPS Logger");
    u8g2.setFont(u8g2_font_helvR08_tr);
    u8g2.drawStr(30, 48, "Booting...");
}

static const char *bootSyncWifiStatus = nullptr;
static const char *bootSyncCurrentFile = nullptr;
static int bootSyncCurrentFileNum = 0;
static int bootSyncTotalFiles = 0;

static void renderBootSyncFrame() {
    u8g2.setFont(u8g2_font_helvR08_tr);

    char line1[28];
    snprintf(line1, sizeof(line1), "WiFi: %s", bootSyncWifiStatus ? bootSyncWifiStatus : "");
    u8g2.drawStr(0, 12, line1);
    u8g2.drawStr(0, 28, "SYNCING");

    if (bootSyncCurrentFile) {
        u8g2.drawStr(0, 44, bootSyncCurrentFile);
    }

    char progBuf[20];
    snprintf(progBuf, sizeof(progBuf), "%d / %d files", bootSyncCurrentFileNum, bootSyncTotalFiles);
    u8g2.drawStr(0, 60, progBuf);
}

static int waitingFixSatellites = 0;

static void renderWaitingFixFrame() {
    u8g2.setFont(u8g2_font_helvR08_tr);
    u8g2.drawStr(0, 20, "WAITING FOR FIX");

    char satBuf[24];
    snprintf(satBuf, sizeof(satBuf), "%d SAT...    need %d", waitingFixSatellites, MIN_SATELLITES);
    u8g2.drawStr(0, 40, satBuf);
}

static const char *errorMessage = nullptr;

static void renderErrorFrame() {
    u8g2.setFont(u8g2_font_helvB08_tr);
    u8g2.setDrawColor(1);
    u8g2.drawBox(0, 0, 128, 16);
    u8g2.setDrawColor(0);
    u8g2.drawStr(36, 12, "[ERROR]");
    u8g2.setDrawColor(1);

    u8g2.setFont(u8g2_font_helvR08_tr);
    u8g2.drawStr(0, 40, errorMessage ? errorMessage : "");
}

static float shutdownVoltage = 0.0f;

static void renderShutdownFrame() {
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
    snprintf(vBuf, sizeof(vBuf), "V_in: %.2fV", shutdownVoltage);
    u8g2.drawStr(0, 62, vBuf);
}

static void queueFrame(const IncrementalFrameState &frame) {
    pendingFrame = frame;
    hasPendingFrame = true;
}

static void resetFrameState() {
    pendingFrame = makeEmptyFrame();
    activeFrame = makeEmptyFrame();
    hasPendingFrame = false;
    renderInProgress = false;
}

static bool probeDisplayAddress() {
    Wire.beginTransmission(OLED_I2C_ADDR);
    return Wire.endTransmission() == 0;
}

static bool sendDisplayCommand(uint8_t command) {
    Wire.beginTransmission(OLED_I2C_ADDR);
    Wire.write(0x00);
    Wire.write(command);
    return Wire.endTransmission() == 0;
}

bool initDisplay() {
    if (!probeDisplayAddress()) {
        displayOk = false;
        return false;
    }
    u8g2.setI2CAddress(OLED_I2C_ADDR << 1);
    if (!u8g2.begin()) {
        displayOk = false;
        return false;
    }
    displayOk = true;
    u8g2.setContrast(128);
    return true;
}

bool setDisplayPower(bool enabled) {
    if (!displayOk) return false;

    resetFrameState();

    if (!enabled) {
        return sendDisplayCommand(0xAE);
    }

    u8g2.setI2CAddress(OLED_I2C_ADDR << 1);
    if (!u8g2.begin()) {
        displayOk = false;
        return false;
    }
    u8g2.setContrast(128);
    return sendDisplayCommand(0xAF);
}

bool isDisplayAvailable() {
    return displayOk;
}

bool serviceDisplay() {
    if (!displayOk || !displayEnabled) return false;

    if (!renderInProgress) {
        if (!hasPendingFrame) {
            return false;
        }
        activeFrame = pendingFrame;
        hasPendingFrame = false;
        u8g2.firstPage();
        renderInProgress = true;
    }

    drawActiveIncrementalFrame();
    if (!u8g2.nextPage()) {
        renderInProgress = false;
    }
    return true;
}

void displayBootSplash() {
    if (!displayEnabled) return;
    renderBlocking(renderBootSplashFrame);
}

void displayMainScreen(int satellites, int fixType, unsigned long elapsedSec,
                       int syncedCount, int pendingCount, float sdFreeGB,
                       float speedMph, float distanceMiles,
                       bool bgSyncActive, uint32_t recordsSynced,
                       bool imuOk, bool gpsOk,
                       float inputVoltage) {
    if (!displayOk || !displayEnabled) return;

    MainScreenState state = makeMainScreenState(
        satellites, fixType, elapsedSec,
        syncedCount, pendingCount, sdFreeGB,
        speedMph, distanceMiles,
        bgSyncActive, recordsSynced,
        imuOk, gpsOk,
        inputVoltage
    );

    activeFrame.screen = SCREEN_MAIN;
    activeFrame.main = state;
    renderBlocking(drawActiveIncrementalFrame);
}

void queueDisplayMainScreen(int satellites, int fixType, unsigned long elapsedSec,
                            int syncedCount, int pendingCount, float sdFreeGB,
                            float speedMph, float distanceMiles,
                            bool bgSyncActive, uint32_t recordsSynced,
                            bool imuOk, bool gpsOk,
                            float inputVoltage) {
    if (!displayOk || !displayEnabled) return;

    IncrementalFrameState frame = makeEmptyFrame();
    frame.screen = SCREEN_MAIN;
    frame.main = makeMainScreenState(
        satellites, fixType, elapsedSec,
        syncedCount, pendingCount, sdFreeGB,
        speedMph, distanceMiles,
        bgSyncActive, recordsSynced,
        imuOk, gpsOk,
        inputVoltage
    );
    queueFrame(frame);
}

void displayBootSync(const char *wifiStatus, const char *currentFile,
                     int currentFileNum, int totalFiles) {
    if (!displayOk || !displayEnabled) return;
    bootSyncWifiStatus = wifiStatus;
    bootSyncCurrentFile = currentFile;
    bootSyncCurrentFileNum = currentFileNum;
    bootSyncTotalFiles = totalFiles;
    renderBlocking(renderBootSyncFrame);
}

void displayWaitingForFix(int satellites) {
    if (!displayOk || !displayEnabled) return;
    waitingFixSatellites = satellites;
    renderBlocking(renderWaitingFixFrame);
}

void displayNoFix(int satellites) {
    if (!displayOk || !displayEnabled) return;
    activeFrame.screen = SCREEN_NO_FIX;
    activeFrame.satellites = satellites;
    renderBlocking(drawActiveIncrementalFrame);
}

void queueDisplayNoFix(int satellites) {
    if (!displayOk || !displayEnabled) return;
    IncrementalFrameState frame = makeEmptyFrame();
    frame.screen = SCREEN_NO_FIX;
    frame.satellites = satellites;
    queueFrame(frame);
}

void displayError(const char *errorMsg) {
    if (!displayOk || !displayEnabled) return;
    errorMessage = errorMsg;
    renderBlocking(renderErrorFrame);
}

void displayShutdown(float voltage) {
    if (!displayOk || !displayEnabled) return;
    shutdownVoltage = voltage;
    renderBlocking(renderShutdownFrame);
}
