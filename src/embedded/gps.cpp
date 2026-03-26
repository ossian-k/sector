#include "gps.h"
#include "config.h"

static TinyGPSPlus gps;
static HardwareSerial GPSSerial(0);  // UART0
static uint64_t lastTimeSignature = 0;
static bool hasLastTimeSignature = false;
static double lastLat = 0.0;
static double lastLon = 0.0;
static int lastSatellites = -1;
static bool hasLastFallbackSignature = false;

static constexpr uint8_t UBX_SYNC_1 = 0xB5;
static constexpr uint8_t UBX_SYNC_2 = 0x62;
static constexpr uint8_t UBX_CLASS_ACK = 0x05;
static constexpr uint8_t UBX_ID_ACK_NAK = 0x00;
static constexpr uint8_t UBX_ID_ACK_ACK = 0x01;

// UBX-CFG-PRT: switch UART1 to 115200 baud, 8N1, UBX+NMEA in/out
// 9600 baud cannot sustain 10Hz NMEA output (~4-5 KB/s needed vs ~960 bytes/s available)
static const uint8_t UBX_CFG_PRT_115200[] = {
    0xB5, 0x62,                   // UBX sync chars
    0x06, 0x00,                   // CFG-PRT class/id
    0x14, 0x00,                   // payload length = 20
    0x01,                         // portID = 1 (UART1)
    0x00,                         // reserved1
    0x00, 0x00,                   // txReady = disabled
    0xC0, 0x08, 0x00, 0x00,       // mode = 8N1 (0x000008C0)
    0x00, 0xC2, 0x01, 0x00,       // baudRate = 115200 (0x0001C200 LE)
    0x07, 0x00,                   // inProtoMask = UBX|NMEA|RTCM
    0x03, 0x00,                   // outProtoMask = UBX|NMEA
    0x00, 0x00,                   // flags
    0x00, 0x00,                   // reserved2
    0xB0, 0x7E                    // checksum (CK_A, CK_B)
};

// UBX-CFG-RATE command: measRate=100ms (10Hz), navRate=1, timeRef=UTC
static const uint8_t UBX_CFG_RATE_10HZ[] = {
    0xB5, 0x62,       // UBX sync chars
    0x06, 0x08,       // CFG-RATE class/id
    0x06, 0x00,       // payload length = 6
    0x64, 0x00,       // measRate = 100ms (little-endian)
    0x01, 0x00,       // navRate = 1
    0x01, 0x00,       // timeRef = 1 (UTC)
    0x7A, 0x12        // checksum (CK_A, CK_B)
};

static void flushGPSInput() {
    while (GPSSerial.available() > 0) {
        GPSSerial.read();
    }
}

static void appendUbxChecksum(uint8_t *buf, size_t payloadLen) {
    uint8_t ckA = 0;
    uint8_t ckB = 0;

    for (size_t i = 2; i < payloadLen + 6; i++) {
        ckA = (uint8_t)(ckA + buf[i]);
        ckB = (uint8_t)(ckB + ckA);
    }

    buf[payloadLen + 6] = ckA;
    buf[payloadLen + 7] = ckB;
}

static bool waitForUbxAck(uint8_t expectedClass, uint8_t expectedId, unsigned long timeoutMs) {
    enum ParseState {
        WAIT_SYNC1,
        WAIT_SYNC2,
        WAIT_CLASS,
        WAIT_ID,
        WAIT_LEN1,
        WAIT_LEN2,
        WAIT_PAYLOAD,
        WAIT_CKA,
        WAIT_CKB
    };

    ParseState state = WAIT_SYNC1;
    uint8_t msgClass = 0;
    uint8_t msgId = 0;
    uint16_t payloadLen = 0;
    uint16_t payloadPos = 0;
    uint8_t payload[8] = {};
    uint8_t ckA = 0;
    uint8_t ckB = 0;
    uint8_t rxCkA = 0;
    unsigned long start = millis();

    while (millis() - start < timeoutMs) {
        if (GPSSerial.available() <= 0) {
            delay(1);
            continue;
        }

        uint8_t b = (uint8_t)GPSSerial.read();

        switch (state) {
            case WAIT_SYNC1:
                if (b == UBX_SYNC_1) state = WAIT_SYNC2;
                break;

            case WAIT_SYNC2:
                if (b == UBX_SYNC_2) {
                    state = WAIT_CLASS;
                    ckA = 0;
                    ckB = 0;
                } else {
                    state = WAIT_SYNC1;
                }
                break;

            case WAIT_CLASS:
                msgClass = b;
                ckA = (uint8_t)(ckA + b);
                ckB = (uint8_t)(ckB + ckA);
                state = WAIT_ID;
                break;

            case WAIT_ID:
                msgId = b;
                ckA = (uint8_t)(ckA + b);
                ckB = (uint8_t)(ckB + ckA);
                state = WAIT_LEN1;
                break;

            case WAIT_LEN1:
                payloadLen = b;
                ckA = (uint8_t)(ckA + b);
                ckB = (uint8_t)(ckB + ckA);
                state = WAIT_LEN2;
                break;

            case WAIT_LEN2:
                payloadLen |= (uint16_t)b << 8;
                ckA = (uint8_t)(ckA + b);
                ckB = (uint8_t)(ckB + ckA);
                payloadPos = 0;
                if (payloadLen > sizeof(payload)) {
                    state = WAIT_SYNC1;
                } else if (payloadLen == 0) {
                    state = WAIT_CKA;
                } else {
                    state = WAIT_PAYLOAD;
                }
                break;

            case WAIT_PAYLOAD:
                payload[payloadPos++] = b;
                ckA = (uint8_t)(ckA + b);
                ckB = (uint8_t)(ckB + ckA);
                if (payloadPos >= payloadLen) {
                    state = WAIT_CKA;
                }
                break;

            case WAIT_CKA:
                rxCkA = b;
                state = WAIT_CKB;
                break;

            case WAIT_CKB:
                if (rxCkA == ckA && b == ckB &&
                    msgClass == UBX_CLASS_ACK &&
                    payloadLen == 2 &&
                    payload[0] == expectedClass &&
                    payload[1] == expectedId) {
                    return msgId == UBX_ID_ACK_ACK;
                }
                state = WAIT_SYNC1;
                break;
        }
    }

    return false;
}

static bool sendUbxCommandAndWaitForAck(const uint8_t *command, size_t len) {
    if (len < 8) return false;

    GPSSerial.write(command, len);
    GPSSerial.flush();
    return waitForUbxAck(command[2], command[3], 250);
}

static bool sendCfgMsgRate(uint8_t msgClass, uint8_t msgId, uint8_t rate) {
    uint8_t cmd[11] = {
        UBX_SYNC_1, UBX_SYNC_2,
        0x06, 0x01,
        0x03, 0x00,
        msgClass, msgId, rate,
        0x00, 0x00
    };
    appendUbxChecksum(cmd, 3);
    return sendUbxCommandAndWaitForAck(cmd, sizeof(cmd));
}

static uint64_t buildTimeSignature(const GPSRecord &record) {
    uint64_t signature = 0;
    signature |= ((uint64_t)(uint16_t)record.year) << 40;
    signature |= ((uint64_t)record.month) << 32;
    signature |= ((uint64_t)record.day) << 24;
    signature |= ((uint64_t)record.hour) << 16;
    signature |= ((uint64_t)record.minute) << 8;
    signature |= (uint64_t)record.second;
    signature = (signature << 8) | record.centisecond;
    return signature;
}

static bool isFreshGPSUpdate(const GPSRecord &record) {
    if (record.year > 2000 && record.month > 0 && record.day > 0) {
        uint64_t signature = buildTimeSignature(record);
        bool fresh = !hasLastTimeSignature || signature != lastTimeSignature;
        lastTimeSignature = signature;
        hasLastTimeSignature = true;
        return fresh;
    }

    if (!record.gps_valid) return false;

    bool fresh = !hasLastFallbackSignature ||
                 record.latitude != lastLat ||
                 record.longitude != lastLon ||
                 record.satellites != lastSatellites;
    lastLat = record.latitude;
    lastLon = record.longitude;
    lastSatellites = record.satellites;
    hasLastFallbackSignature = true;
    return fresh;
}

bool initGPS() {
    GPSSerial.begin(GPS_BAUD, SERIAL_8N1, GPS_RX_PIN, GPS_TX_PIN);

    // Brief check: wait up to 2s for any data from GPS module
    unsigned long start = millis();
    while (millis() - start < 2000) {
        if (GPSSerial.available()) {
            return true;
        }
        delay(10);
    }
    return false;
}

bool configureGPS10Hz() {
    // Step 1: Tell the module to switch from 9600 to 115200 baud
    GPSSerial.write(UBX_CFG_PRT_115200, sizeof(UBX_CFG_PRT_115200));
    GPSSerial.flush();
    delay(100);  // Allow the module to apply the new baud rate

    // Step 2: Re-initialise the ESP32 UART to match
    GPSSerial.begin(GPS_BAUD_HIGH, SERIAL_8N1, GPS_RX_PIN, GPS_TX_PIN);
    delay(10);

    // Step 3: Reduce NMEA traffic to only the messages TinyGPSPlus needs.
    if (!sendCfgMsgRate(0xF0, 0x00, 1)) return false;  // GGA
    if (!sendCfgMsgRate(0xF0, 0x04, 1)) return false;  // RMC
    if (!sendCfgMsgRate(0xF0, 0x05, 1)) return false;  // VTG
    if (!sendCfgMsgRate(0xF0, 0x01, 0)) return false;  // GLL
    if (!sendCfgMsgRate(0xF0, 0x02, 0)) return false;  // GSA
    if (!sendCfgMsgRate(0xF0, 0x03, 0)) return false;  // GSV

    // Step 4: Set 10Hz navigation rate
    return sendUbxCommandAndWaitForAck(UBX_CFG_RATE_10HZ, sizeof(UBX_CFG_RATE_10HZ));
}

void readGPS(GPSRecord &record) {
    // Feed all available bytes to TinyGPSPlus parser
    while (GPSSerial.available() > 0) {
        gps.encode(GPSSerial.read());
    }

    record.satellites = gps.satellites.isValid() ? gps.satellites.value() : 0;
    record.hdop = gps.hdop.isValid() ? gps.hdop.value() / 100.0f : -1.0f;
    record.gps_valid = (record.satellites >= MIN_SATELLITES) && gps.location.isValid();

    if (record.gps_valid) {
        record.latitude = gps.location.lat();
        record.longitude = gps.location.lng();
        record.altitude_m = gps.altitude.isValid() ? gps.altitude.meters() : 0.0f;
        record.speed_mph = gps.speed.isValid() ? gps.speed.knots() * KNOTS_TO_MPH : 0.0f;
        record.heading_deg = gps.course.isValid() ? gps.course.deg() : 0.0f;
        record.fix_type = 3;  // TinyGPSPlus doesn't expose fix type; assume 3D if valid
    } else {
        record.latitude = 0.0;
        record.longitude = 0.0;
        record.altitude_m = 0.0f;
        record.speed_mph = 0.0f;
        record.heading_deg = 0.0f;
        record.fix_type = 0;
    }

    // Time data
    if (gps.date.isValid() && gps.time.isValid()) {
        record.year = gps.date.year();
        record.month = gps.date.month();
        record.day = gps.date.day();
        record.hour = gps.time.hour();
        record.minute = gps.time.minute();
        record.second = gps.time.second();
        record.centisecond = gps.time.centisecond();
    } else {
        record.year = 0;
        record.month = 0;
        record.day = 0;
        record.hour = 0;
        record.minute = 0;
        record.second = 0;
        record.centisecond = 0;
    }

    record.fresh_update = isFreshGPSUpdate(record);
    record.timestamp_ms = millis();
}

bool waitForFix(unsigned long timeoutMs, void (*onSatUpdate)(int satCount),
                bool (*shouldAbort)()) {
    unsigned long start = millis();
    int lastSatCount = -1;

    while (millis() - start < timeoutMs) {
        if (shouldAbort && shouldAbort()) {
            return false;
        }

        while (GPSSerial.available() > 0) {
            gps.encode(GPSSerial.read());
        }

        int satCount = gps.satellites.isValid() ? gps.satellites.value() : 0;
        bool hasFix = (satCount >= MIN_SATELLITES) && gps.location.isValid();

        if (satCount != lastSatCount) {
            lastSatCount = satCount;
            if (onSatUpdate) {
                onSatUpdate(satCount);
            }
        }

        if (hasFix) {
            return true;
        }

        delay(100);
    }
    return false;
}

TinyGPSPlus& getGPS() {
    return gps;
}
