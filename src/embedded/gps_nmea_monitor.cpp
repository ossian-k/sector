#include <Arduino.h>
#include <string.h>

#include "config.h"

namespace {

HardwareSerial GPSSerial(GPS_UART_NUM);

constexpr uint32_t USB_BAUD = 115200;
constexpr uint32_t GPS_BAUD_CANDIDATES[] = {9600, 115200, 38400};
constexpr size_t GPS_BAUD_COUNT = sizeof(GPS_BAUD_CANDIDATES) / sizeof(GPS_BAUD_CANDIDATES[0]);
constexpr unsigned long DETECT_WINDOW_MS = 2500;
constexpr size_t LINE_BUFFER_LEN = 128;

char lineBuffer[LINE_BUFFER_LEN];
size_t lineLen = 0;
size_t currentBaudIndex = 0;
uint32_t probingBaud = 0;
bool baudLocked = false;
unsigned long baudWindowStartMs = 0;
unsigned long lastStatusMs = 0;

bool looksLikeNmeaSentence(const char *line) {
    if (line[0] != '$') return false;
    const char *asterisk = strchr(line, '*');
    return asterisk != nullptr && asterisk > line + 6;
}

void beginGpsAtBaud(uint32_t baud) {
    GPSSerial.begin(baud, SERIAL_8N1, GPS_RX_PIN, GPS_TX_PIN);
    while (GPSSerial.available() > 0) {
        GPSSerial.read();
    }

    probingBaud = baud;
    baudLocked = false;
    baudWindowStartMs = millis();
    lineLen = 0;
    Serial.printf("\n[monitor] probing GPS UART at %lu baud\n", (unsigned long)baud);
}

void switchToNextBaud() {
    currentBaudIndex = (currentBaudIndex + 1) % GPS_BAUD_COUNT;
    beginGpsAtBaud(GPS_BAUD_CANDIDATES[currentBaudIndex]);
}

void printLine(const char *line) {
    Serial.printf("[%10lu ms] %s\n", millis(), line);
}

void handleCompletedLine() {
    lineBuffer[lineLen] = '\0';
    if (!looksLikeNmeaSentence(lineBuffer)) {
        lineLen = 0;
        return;
    }

    if (!baudLocked) {
        baudLocked = true;
        Serial.printf("[monitor] locked to %lu baud\n", (unsigned long)probingBaud);
    }

    printLine(lineBuffer);
    lineLen = 0;
}

void processGpsByte(char c) {
    if (c == '\r') return;

    if (c == '\n') {
        handleCompletedLine();
        return;
    }

    if (lineLen + 1 >= LINE_BUFFER_LEN) {
        lineLen = 0;
        return;
    }

    lineBuffer[lineLen++] = c;
}

}  // namespace

void setup() {
    Serial.begin(USB_BAUD);
    delay(500);

    Serial.println();
    Serial.println("GPS NMEA monitor");
    Serial.printf("USB serial: %lu baud\n", (unsigned long)USB_BAUD);
    Serial.printf("GPS pins: RX=%d TX=%d\n", GPS_RX_PIN, GPS_TX_PIN);
    Serial.println("This build only prints raw NMEA sentences from the GPS UART.");

    beginGpsAtBaud(GPS_BAUD_CANDIDATES[currentBaudIndex]);
}

void loop() {
    while (GPSSerial.available() > 0) {
        processGpsByte((char)GPSSerial.read());
    }

    if (!baudLocked && millis() - baudWindowStartMs >= DETECT_WINDOW_MS) {
        switchToNextBaud();
    }

    if (millis() - lastStatusMs >= 5000) {
        lastStatusMs = millis();
        if (!baudLocked) {
            Serial.println("[monitor] no NMEA detected yet");
        }
    }

    delay(5);
}
