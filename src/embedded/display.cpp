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
    unsigned long elapsedSec;
    float sdFreeGB;
    float speedMph;
    float distanceMiles;
    bool imuOk;
    bool gpsOk;
    bool sdOk;
    bool sdLoggingDisabled;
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

static MainScreenState makeMainScreenState(int satellites, unsigned long elapsedSec,
                                           float sdFreeGB, float speedMph, float distanceMiles,
                                           bool imuOk, bool gpsOk,
                                           bool sdOk, bool sdLoggingDisabled,
                                           float inputVoltage) {
    MainScreenState state;
    state.satellites = satellites;
    state.elapsedSec = elapsedSec;
    state.sdFreeGB = sdFreeGB;
    state.speedMph = speedMph;
    state.distanceMiles = distanceMiles;
    state.imuOk = imuOk;
    state.gpsOk = gpsOk;
    state.sdOk = sdOk;
    state.sdLoggingDisabled = sdLoggingDisabled;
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
    bool anyFail = !state.gpsOk || !state.imuOk || !state.sdOk || state.sdLoggingDisabled;

    if (anyFail) {
        char failStr[32];
        snprintf(failStr, sizeof(failStr), "FAIL:%s%s%s%s",
                 !state.gpsOk                            ? " GPS"    : "",
                 !state.imuOk                            ? " IMU"    : "",
                 !state.sdOk                             ? " NO SD"  : "",
                 (state.sdOk && state.sdLoggingDisabled) ? " SD ERR" : "");
        u8g2.setFont(u8g2_font_helvB08_tr);
        u8g2.setDrawColor(1);
        u8g2.drawBox(0, 0, 128, 14);
        u8g2.setDrawColor(0);
        int fw = u8g2.getStrWidth(failStr);
        u8g2.drawStr((128 - fw) / 2, 11, failStr);
        u8g2.setDrawColor(1);
    }

    int yRow1  = anyFail ? 26 : 12;
    int ySpeed = anyFail ? 48 : 40;
    int yRow4  = anyFail ? 60 : 56;

    // Row 1: satellites, REC disc, elapsed time
    u8g2.setFont(u8g2_font_helvR08_tr);
    char satBuf[12];
    snprintf(satBuf, sizeof(satBuf), "%d SAT", state.satellites);
    u8g2.drawStr(0, yRow1, satBuf);
    u8g2.drawDisc(68, yRow1 - 3, 3);
    char timeBuf[12];
    unsigned long h = state.elapsedSec / 3600;
    unsigned long m = (state.elapsedSec % 3600) / 60;
    unsigned long s = state.elapsedSec % 60;
    snprintf(timeBuf, sizeof(timeBuf), "%02lu:%02lu:%02lu", h, m, s);
    u8g2.drawStr(76, yRow1, timeBuf);

    // Row 2: speed (large font)
    char speedBuf[12];
    snprintf(speedBuf, sizeof(speedBuf), "%d mph", (int)state.speedMph);
    u8g2.setFont(!anyFail ? u8g2_font_helvB24_tr : u8g2_font_helvB18_tr);
    u8g2.drawStr(0, ySpeed, speedBuf);

    // Row 4: distance, voltage; SD warning only when < 1 GB
    u8g2.setFont(u8g2_font_helvR08_tr);
    char row4Buf[32];
    if (state.sdFreeGB < 1.0f) {
        snprintf(row4Buf, sizeof(row4Buf), "%.1fmi  %.1fV  SD LOW",
                 state.distanceMiles, state.inputVoltage);
    } else {
        snprintf(row4Buf, sizeof(row4Buf), "%.1fmi  %.1fV",
                 state.distanceMiles, state.inputVoltage);
    }
    u8g2.drawStr(0, yRow4, row4Buf);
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

static const char *bootSplashDeviceId = "";

static void renderBootSplashFrame() {
    u8g2.setFont(u8g2_font_helvB18_tr);
    u8g2.drawStr(10, 28, "sector");
    u8g2.setFont(u8g2_font_helvR08_tr);
    u8g2.drawStr(10, 44, bootSplashDeviceId);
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

void displayBootSplash(const char *deviceId) {
    if (!displayEnabled) return;
    if (deviceId && deviceId[0]) bootSplashDeviceId = deviceId;
    renderBlocking(renderBootSplashFrame);
}

void displayMainScreen(int satellites, unsigned long elapsedSec, float sdFreeGB,
                       float speedMph, float distanceMiles,
                       bool imuOk, bool gpsOk,
                       bool sdOk, bool sdLoggingDisabled, float inputVoltage) {
    if (!displayOk || !displayEnabled) return;

    MainScreenState state = makeMainScreenState(
        satellites, elapsedSec, sdFreeGB,
        speedMph, distanceMiles,
        imuOk, gpsOk, sdOk, sdLoggingDisabled, inputVoltage
    );

    activeFrame.screen = SCREEN_MAIN;
    activeFrame.main = state;
    renderBlocking(drawActiveIncrementalFrame);
}

void queueDisplayMainScreen(int satellites, unsigned long elapsedSec, float sdFreeGB,
                            float speedMph, float distanceMiles,
                            bool imuOk, bool gpsOk,
                            bool sdOk, bool sdLoggingDisabled, float inputVoltage) {
    if (!displayOk || !displayEnabled) return;

    IncrementalFrameState frame = makeEmptyFrame();
    frame.screen = SCREEN_MAIN;
    frame.main = makeMainScreenState(
        satellites, elapsedSec, sdFreeGB,
        speedMph, distanceMiles,
        imuOk, gpsOk, sdOk, sdLoggingDisabled, inputVoltage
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
