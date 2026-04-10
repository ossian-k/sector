#include "gps.h"
#include "config.h"
#include "power.h"

static HardwareSerial GPSSerial(GPS_UART_NUM);

static constexpr uint8_t UBX_SYNC_1 = 0xB5;
static constexpr uint8_t UBX_SYNC_2 = 0x62;
static constexpr uint8_t UBX_CLASS_ACK = 0x05;
static constexpr uint8_t UBX_ID_ACK_NAK = 0x00;
static constexpr uint8_t UBX_ID_ACK_ACK = 0x01;
static constexpr uint8_t UBX_CLASS_NAV = 0x01;
static constexpr uint8_t UBX_ID_NAV_DOP = 0x04;
static constexpr uint8_t UBX_ID_NAV_PVT = 0x07;
static constexpr uint8_t UBX_CLASS_CFG = 0x06;
static constexpr uint8_t UBX_ID_CFG_VALSET = 0x8A;
static constexpr uint8_t UBX_VALSET_VERSION = 0x00;
static constexpr uint8_t UBX_VALSET_LAYER_RAM = 0x01;
static constexpr uint8_t UBX_VALSET_TRANSACTION_NONE = 0x00;
static constexpr uint32_t UBX_CFG_KEY_RATE_MEAS = 0x30210001UL;
static constexpr uint32_t UBX_CFG_KEY_MSGOUT_UBX_NAV_PVT_UART1 = 0x20910007UL;
static constexpr uint32_t UBX_CFG_KEY_MSGOUT_UBX_NAV_DOP_UART1 = 0x20910039UL;
static constexpr uint32_t UBX_CFG_KEY_MSGOUT_NMEA_GGA_UART1 = 0x209100BBUL;
static constexpr uint32_t UBX_CFG_KEY_MSGOUT_NMEA_GLL_UART1 = 0x209100CAUL;
static constexpr uint32_t UBX_CFG_KEY_MSGOUT_NMEA_GSA_UART1 = 0x209100C0UL;
static constexpr uint32_t UBX_CFG_KEY_MSGOUT_NMEA_GSV_UART1 = 0x209100C5UL;
static constexpr uint32_t UBX_CFG_KEY_MSGOUT_NMEA_RMC_UART1 = 0x209100ACUL;
static constexpr uint32_t UBX_CFG_KEY_MSGOUT_NMEA_VTG_UART1 = 0x209100B1UL;
static constexpr uint32_t UBX_CFG_KEY_INFMSG_NMEA_UART1 = 0x20920007UL;
static constexpr uint8_t NAV_PVT_VALID_DATE = 0x01;
static constexpr uint8_t NAV_PVT_VALID_TIME = 0x02;
static constexpr uint8_t NAV_PVT_FLAG_GNSSFIXOK = 0x01;
static constexpr uint16_t NAV_PVT_FLAG3_INVALID_LLH = 0x0001;
static constexpr float MMPS_TO_MPH = 0.0022369363f;
static constexpr uint32_t HDOP_MAX_ITOW_DELTA_MS = 150;

struct UbxParserState {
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
    } state = WAIT_SYNC1;

    uint8_t msgClass = 0;
    uint8_t msgId = 0;
    uint16_t payloadLen = 0;
    uint16_t payloadPos = 0;
    uint8_t payload[128] = {};
    uint8_t ckA = 0;
    uint8_t ckB = 0;
    uint8_t rxCkA = 0;
};

static UbxParserState navParser;
static GPSRecord latestRecord = {};
static bool hasLatestRecord = false;
static bool latestRecordFresh = false;
static GPSDebugStats gpsDebugStats = {};
static unsigned long gpsUartBaud = 0;
static uint32_t lastNavITow = 0;
static bool hasLastNavITow = false;
static float latestHdop = -1.0f;
static uint32_t latestHdopITow = 0;

struct GPSProfile {
    const char *name;
    unsigned long runtimeBaud;
    uint16_t measRateMs;
    uint8_t navPvtRate;
    uint8_t navDopRate;
    bool switchBaud;
};

struct GPSProfileResult {
    bool configured;
    bool sawValidFix;
    uint32_t freshUpdates;
    uint32_t validFixSamples;
    int maxSatellites;
    GPSDebugStats stats;
};

static const GPSProfile GPS_PRODUCTION_PROFILE = {
    "prod_115200_10Hz_PVT_DOP",
    GPS_BAUD,
    100,
    1,
    1,
    false
};

static bool configureGPSProfile(const GPSProfile &profile);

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

static uint16_t readLeU2(const uint8_t *buf, size_t offset) {
    return (uint16_t)buf[offset] | ((uint16_t)buf[offset + 1] << 8);
}

static void writeLeU2(uint8_t *buf, size_t offset, uint16_t value) {
    buf[offset] = (uint8_t)(value & 0xFF);
    buf[offset + 1] = (uint8_t)(value >> 8);
}

static void writeLeU4(uint8_t *buf, size_t offset, uint32_t value) {
    buf[offset] = (uint8_t)(value & 0xFF);
    buf[offset + 1] = (uint8_t)((value >> 8) & 0xFF);
    buf[offset + 2] = (uint8_t)((value >> 16) & 0xFF);
    buf[offset + 3] = (uint8_t)((value >> 24) & 0xFF);
}

static uint32_t readLeU4(const uint8_t *buf, size_t offset) {
    return (uint32_t)buf[offset] |
           ((uint32_t)buf[offset + 1] << 8) |
           ((uint32_t)buf[offset + 2] << 16) |
           ((uint32_t)buf[offset + 3] << 24);
}

static int32_t readLeI4(const uint8_t *buf, size_t offset) {
    return (int32_t)readLeU4(buf, offset);
}

static int16_t readLeI2(const uint8_t *buf, size_t offset) {
    return (int16_t)readLeU2(buf, offset);
}

static void clearRecordDynamicFields(GPSRecord &record) {
    record.latitude = 0.0;
    record.longitude = 0.0;
    record.altitude_m = 0.0f;
    record.speed_mph = 0.0f;
    record.heading_deg = 0.0f;
    record.satellites = 0;
    record.hdop = -1.0f;
    record.gps_valid = false;
    record.fix_type = 0;
    record.timestamp_ms = 0;
    record.year = 0;
    record.month = 0;
    record.day = 0;
    record.hour = 0;
    record.minute = 0;
    record.second = 0;
    record.centisecond = 0;
    record.fresh_update = false;
}

static void resetGpsState() {
    navParser = {};
    latestRecord = {};
    hasLatestRecord = false;
    latestRecordFresh = false;
    gpsDebugStats = {};
    lastNavITow = 0;
    hasLastNavITow = false;
    latestHdop = -1.0f;
    latestHdopITow = 0;
}

static bool isBadGpsSample(const GPSHealthSample &sample) {
    if (sample.fresh_updates >= 2 || sample.nav_pvt_messages >= 2) {
        return false;
    }

    const bool sparseOrCorrupt =
        sample.nav_dop_messages <= 1 ||
        sample.non_ubx_bytes > 0 ||
        sample.ubx_checksum_failures > 0 ||
        sample.ubx_overlength_resets > 0;

    return sparseOrCorrupt;
}

static void recordNonUbxByte(uint8_t b) {
    gpsDebugStats.non_ubx_bytes++;
    if (b == 0x00) {
        gpsDebugStats.zero_bytes++;
    }
    if (b == '$') {
        gpsDebugStats.non_ubx_dollar_signs++;
    }
    if (gpsDebugStats.non_ubx_hex_len < sizeof(gpsDebugStats.non_ubx_hex)) {
        gpsDebugStats.non_ubx_hex[gpsDebugStats.non_ubx_hex_len++] = b;
    }
    if (b >= 32 && b <= 126 && gpsDebugStats.non_ubx_prefix_len < sizeof(gpsDebugStats.non_ubx_prefix) - 1) {
        gpsDebugStats.non_ubx_prefix[gpsDebugStats.non_ubx_prefix_len++] = (char)b;
        gpsDebugStats.non_ubx_prefix[gpsDebugStats.non_ubx_prefix_len] = '\0';
    }
}

static bool waitForUbxAck(uint8_t expectedClass, uint8_t expectedId, unsigned long timeoutMs) {
    UbxParserState parser = {};
    unsigned long start = millis();

    while (millis() - start < timeoutMs) {
        if (GPSSerial.available() <= 0) {
            delay(1);
            continue;
        }

        uint8_t b = (uint8_t)GPSSerial.read();

        switch (parser.state) {
            case UbxParserState::WAIT_SYNC1:
                if (b == UBX_SYNC_1) parser.state = UbxParserState::WAIT_SYNC2;
                break;

            case UbxParserState::WAIT_SYNC2:
                if (b == UBX_SYNC_2) {
                    parser.state = UbxParserState::WAIT_CLASS;
                    parser.ckA = 0;
                    parser.ckB = 0;
                } else {
                    parser.state = UbxParserState::WAIT_SYNC1;
                }
                break;

            case UbxParserState::WAIT_CLASS:
                parser.msgClass = b;
                parser.ckA = (uint8_t)(parser.ckA + b);
                parser.ckB = (uint8_t)(parser.ckB + parser.ckA);
                parser.state = UbxParserState::WAIT_ID;
                break;

            case UbxParserState::WAIT_ID:
                parser.msgId = b;
                parser.ckA = (uint8_t)(parser.ckA + b);
                parser.ckB = (uint8_t)(parser.ckB + parser.ckA);
                parser.state = UbxParserState::WAIT_LEN1;
                break;

            case UbxParserState::WAIT_LEN1:
                parser.payloadLen = b;
                parser.ckA = (uint8_t)(parser.ckA + b);
                parser.ckB = (uint8_t)(parser.ckB + parser.ckA);
                parser.state = UbxParserState::WAIT_LEN2;
                break;

            case UbxParserState::WAIT_LEN2:
                parser.payloadLen |= (uint16_t)b << 8;
                parser.ckA = (uint8_t)(parser.ckA + b);
                parser.ckB = (uint8_t)(parser.ckB + parser.ckA);
                parser.payloadPos = 0;
                if (parser.payloadLen > sizeof(parser.payload)) {
                    parser.state = UbxParserState::WAIT_SYNC1;
                } else if (parser.payloadLen == 0) {
                    parser.state = UbxParserState::WAIT_CKA;
                } else {
                    parser.state = UbxParserState::WAIT_PAYLOAD;
                }
                break;

            case UbxParserState::WAIT_PAYLOAD:
                parser.payload[parser.payloadPos++] = b;
                parser.ckA = (uint8_t)(parser.ckA + b);
                parser.ckB = (uint8_t)(parser.ckB + parser.ckA);
                if (parser.payloadPos >= parser.payloadLen) {
                    parser.state = UbxParserState::WAIT_CKA;
                }
                break;

            case UbxParserState::WAIT_CKA:
                parser.rxCkA = b;
                parser.state = UbxParserState::WAIT_CKB;
                break;

            case UbxParserState::WAIT_CKB:
                if (parser.rxCkA == parser.ckA && b == parser.ckB &&
                    parser.msgClass == UBX_CLASS_ACK &&
                    parser.payloadLen == 2 &&
                    parser.payload[0] == expectedClass &&
                    parser.payload[1] == expectedId) {
                    return parser.msgId == UBX_ID_ACK_ACK;
                }
                parser.state = UbxParserState::WAIT_SYNC1;
                break;
        }
    }

    return false;
}

static bool sendUbxCommandAndWaitForAck(const uint8_t *command, size_t len) {
    if (len < 8) return false;

    GPSSerial.write(command, len);
    GPSSerial.flush();
    return waitForUbxAck(command[2], command[3], 500);
}

static void sendUbxCommandNoAck(const uint8_t *command, size_t len) {
    GPSSerial.write(command, len);
    GPSSerial.flush();
}

static bool sendUbxCommandAndWaitForAckWithRetry(const uint8_t *command, size_t len,
                                                 uint8_t attempts = 3,
                                                 unsigned long retryDelayMs = 100) {
    for (uint8_t attempt = 0; attempt < attempts; ++attempt) {
        if (sendUbxCommandAndWaitForAck(command, len)) {
            return true;
        }
        if (attempt + 1 < attempts) {
            delay(retryDelayMs);
            flushGPSInput();
        }
    }
    return false;
}

static bool sendValsetU1(uint32_t keyId, uint8_t value) {
    uint8_t cmd[17] = {
        UBX_SYNC_1, UBX_SYNC_2,
        UBX_CLASS_CFG, UBX_ID_CFG_VALSET,
        0x09, 0x00,
        UBX_VALSET_VERSION, UBX_VALSET_LAYER_RAM,
        UBX_VALSET_TRANSACTION_NONE, 0x00,
        0x00, 0x00, 0x00, 0x00,
        value,
        0x00, 0x00
    };
    writeLeU4(cmd, 10, keyId);
    appendUbxChecksum(cmd, 9);
    return sendUbxCommandAndWaitForAck(cmd, sizeof(cmd));
}

static bool sendValsetU2(uint32_t keyId, uint16_t value) {
    uint8_t cmd[18] = {
        UBX_SYNC_1, UBX_SYNC_2,
        UBX_CLASS_CFG, UBX_ID_CFG_VALSET,
        0x0A, 0x00,
        UBX_VALSET_VERSION, UBX_VALSET_LAYER_RAM,
        UBX_VALSET_TRANSACTION_NONE, 0x00,
        0x00, 0x00, 0x00, 0x00,
        0x00, 0x00,
        0x00, 0x00
    };
    writeLeU4(cmd, 10, keyId);
    writeLeU2(cmd, 14, value);
    appendUbxChecksum(cmd, 10);
    return sendUbxCommandAndWaitForAck(cmd, sizeof(cmd));
}

static bool sendCfgPrtUart(unsigned long baudRate, uint16_t inProtoMask, uint16_t outProtoMask) {
    uint8_t cmd[28] = {
        UBX_SYNC_1, UBX_SYNC_2,
        0x06, 0x00,
        0x14, 0x00,
        0x01,
        0x00,
        0x00, 0x00,
        0xC0, 0x08, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00,
        (uint8_t)(inProtoMask & 0xFF),  (uint8_t)(inProtoMask >> 8),
        (uint8_t)(outProtoMask & 0xFF), (uint8_t)(outProtoMask >> 8),
        0x00, 0x00,
        0x00, 0x00,
        0x00, 0x00
    };

    cmd[14] = (uint8_t)(baudRate & 0xFF);
    cmd[15] = (uint8_t)((baudRate >> 8) & 0xFF);
    cmd[16] = (uint8_t)((baudRate >> 16) & 0xFF);
    cmd[17] = (uint8_t)((baudRate >> 24) & 0xFF);
    appendUbxChecksum(cmd, 20);
    sendUbxCommandNoAck(cmd, sizeof(cmd));
    return true;
}

static bool sendValsetU1WithRetry(uint32_t keyId, uint8_t value,
                                  uint8_t attempts = 3, unsigned long retryDelayMs = 100) {
    uint8_t cmd[17] = {
        UBX_SYNC_1, UBX_SYNC_2,
        UBX_CLASS_CFG, UBX_ID_CFG_VALSET,
        0x09, 0x00,
        UBX_VALSET_VERSION, UBX_VALSET_LAYER_RAM,
        UBX_VALSET_TRANSACTION_NONE, 0x00,
        0x00, 0x00, 0x00, 0x00,
        value,
        0x00, 0x00
    };
    writeLeU4(cmd, 10, keyId);
    appendUbxChecksum(cmd, 9);
    return sendUbxCommandAndWaitForAckWithRetry(cmd, sizeof(cmd), attempts, retryDelayMs);
}

static bool sendValsetU2WithRetry(uint32_t keyId, uint16_t value,
                                  uint8_t attempts = 3, unsigned long retryDelayMs = 100) {
    uint8_t cmd[18] = {
        UBX_SYNC_1, UBX_SYNC_2,
        UBX_CLASS_CFG, UBX_ID_CFG_VALSET,
        0x0A, 0x00,
        UBX_VALSET_VERSION, UBX_VALSET_LAYER_RAM,
        UBX_VALSET_TRANSACTION_NONE, 0x00,
        0x00, 0x00, 0x00, 0x00,
        0x00, 0x00,
        0x00, 0x00
    };
    writeLeU4(cmd, 10, keyId);
    writeLeU2(cmd, 14, value);
    appendUbxChecksum(cmd, 10);
    return sendUbxCommandAndWaitForAckWithRetry(cmd, sizeof(cmd), attempts, retryDelayMs);
}

static bool logConfigStepResult(bool ok, const char *stepName) {
    if (!ok) {
        Serial.printf("GPS config failed: %s\n", stepName);
    }
    return ok;
}

static bool logOptionalConfigStepResult(bool ok, const char *stepName) {
    if (!ok) {
        Serial.printf("GPS config warning: %s\n", stepName);
    }
    return ok;
}

static void settleAndFlushGPS(unsigned long settleMs) {
    if (settleMs > 0) {
        delay(settleMs);
    }
#ifndef UNIT_TEST
    flushGPSInput();
#endif
}

static void beginGpsUart(unsigned long baud) {
    gpsUartBaud = baud;
    GPSSerial.begin(baud, SERIAL_8N1, GPS_RX_PIN, GPS_TX_PIN);
}

static bool initGPSAtBaud(unsigned long baud) {
    resetGpsState();
    beginGpsUart(baud);

    unsigned long start = millis();
    while (millis() - start < 2000) {
        if (GPSSerial.available()) {
            return true;
        }
        delay(10);
    }
    return false;
}

static uint8_t normaliseFixType(uint8_t fixType) {
    if (fixType == 2) return 2;
    if (fixType >= 3 && fixType <= 4) return 3;
    return 0;
}

static uint8_t centisecondFromNano(int32_t nano) {
    if (nano <= 0) return 0;
    uint32_t centisecond = (uint32_t)nano / 10000000UL;
    if (centisecond > 99U) centisecond = 99U;
    return (uint8_t)centisecond;
}

static void handleNavDop(const uint8_t *payload, uint16_t payloadLen) {
    if (payloadLen != 18) return;
    gpsDebugStats.nav_dop_messages++;

    latestHdopITow = readLeU4(payload, 0);
    latestHdop = (float)readLeU2(payload, 12) / 100.0f;
}

static bool hdopMatchesITow(uint32_t iTow) {
    if (latestHdop < 0.0f) return false;

    uint32_t delta = (iTow >= latestHdopITow)
        ? (iTow - latestHdopITow)
        : (latestHdopITow - iTow);
    return delta <= HDOP_MAX_ITOW_DELTA_MS;
}

static void handleNavPvt(const uint8_t *payload, uint16_t payloadLen) {
    if (payloadLen != 92) return;
    gpsDebugStats.nav_pvt_messages++;

    GPSRecord record = {};
    clearRecordDynamicFields(record);

    uint32_t iTow = readLeU4(payload, 0);
    uint16_t year = readLeU2(payload, 4);
    uint8_t month = payload[6];
    uint8_t day = payload[7];
    uint8_t hour = payload[8];
    uint8_t minute = payload[9];
    uint8_t second = payload[10];
    uint8_t valid = payload[11];
    int32_t nano = readLeI4(payload, 16);
    uint8_t rawFixType = payload[20];
    uint8_t flags = payload[21];
    uint8_t numSv = payload[23];
    int32_t lon = readLeI4(payload, 24);
    int32_t lat = readLeI4(payload, 28);
    int32_t hMsl = readLeI4(payload, 36);
    int32_t gSpeed = readLeI4(payload, 60);
    int32_t headMot = readLeI4(payload, 64);
    uint16_t flags3 = readLeU2(payload, 78);

    record.satellites = (int)numSv;
    record.fix_type = normaliseFixType(rawFixType);
    record.hdop = hdopMatchesITow(iTow) ? latestHdop : -1.0f;

    bool timeValid = (valid & (NAV_PVT_VALID_DATE | NAV_PVT_VALID_TIME)) ==
                     (NAV_PVT_VALID_DATE | NAV_PVT_VALID_TIME);
    if (timeValid) {
        record.year = year;
        record.month = month;
        record.day = day;
        record.hour = hour;
        record.minute = minute;
        record.second = second;
        record.centisecond = centisecondFromNano(nano);
    }

    bool llhValid = (flags3 & NAV_PVT_FLAG3_INVALID_LLH) == 0;
    bool fixOk = (flags & NAV_PVT_FLAG_GNSSFIXOK) != 0;
    record.gps_valid = llhValid && fixOk && record.fix_type >= 2 &&
                       record.satellites >= MIN_SATELLITES;

    if (record.gps_valid) {
        record.longitude = (double)lon / 10000000.0;
        record.latitude = (double)lat / 10000000.0;
        record.altitude_m = (float)hMsl / 1000.0f;
        record.speed_mph = (float)gSpeed * MMPS_TO_MPH;
        record.heading_deg = (float)headMot / 100000.0f;
    }

    bool fresh = !hasLastNavITow || iTow != lastNavITow;
    lastNavITow = iTow;
    hasLastNavITow = true;
    latestRecord = record;
    hasLatestRecord = true;
    latestRecordFresh = fresh;
}

static void dispatchUbxMessage(uint8_t msgClass, uint8_t msgId,
                               const uint8_t *payload, uint16_t payloadLen) {
    if (msgClass != UBX_CLASS_NAV) return;

    if (msgId == UBX_ID_NAV_DOP) {
        handleNavDop(payload, payloadLen);
    } else if (msgId == UBX_ID_NAV_PVT) {
        handleNavPvt(payload, payloadLen);
    }
}

static void processGpsByte(uint8_t b) {
    switch (navParser.state) {
        case UbxParserState::WAIT_SYNC1:
            if (b == UBX_SYNC_1) {
                navParser.state = UbxParserState::WAIT_SYNC2;
            } else {
                recordNonUbxByte(b);
            }
            break;

        case UbxParserState::WAIT_SYNC2:
            if (b == UBX_SYNC_2) {
                navParser.state = UbxParserState::WAIT_CLASS;
                navParser.ckA = 0;
                navParser.ckB = 0;
            } else {
                gpsDebugStats.sync2_mismatches++;
                recordNonUbxByte(b);
                navParser.state = UbxParserState::WAIT_SYNC1;
            }
            break;

        case UbxParserState::WAIT_CLASS:
            navParser.msgClass = b;
            navParser.ckA = (uint8_t)(navParser.ckA + b);
            navParser.ckB = (uint8_t)(navParser.ckB + navParser.ckA);
            navParser.state = UbxParserState::WAIT_ID;
            break;

        case UbxParserState::WAIT_ID:
            navParser.msgId = b;
            navParser.ckA = (uint8_t)(navParser.ckA + b);
            navParser.ckB = (uint8_t)(navParser.ckB + navParser.ckA);
            navParser.state = UbxParserState::WAIT_LEN1;
            break;

        case UbxParserState::WAIT_LEN1:
            navParser.payloadLen = b;
            navParser.ckA = (uint8_t)(navParser.ckA + b);
            navParser.ckB = (uint8_t)(navParser.ckB + navParser.ckA);
            navParser.state = UbxParserState::WAIT_LEN2;
            break;

        case UbxParserState::WAIT_LEN2:
            navParser.payloadLen |= (uint16_t)b << 8;
            navParser.ckA = (uint8_t)(navParser.ckA + b);
            navParser.ckB = (uint8_t)(navParser.ckB + navParser.ckA);
            navParser.payloadPos = 0;
            if (navParser.payloadLen > sizeof(navParser.payload)) {
                gpsDebugStats.ubx_overlength_resets++;
                navParser.state = UbxParserState::WAIT_SYNC1;
            } else if (navParser.payloadLen == 0) {
                navParser.state = UbxParserState::WAIT_CKA;
            } else {
                navParser.state = UbxParserState::WAIT_PAYLOAD;
            }
            break;

        case UbxParserState::WAIT_PAYLOAD:
            navParser.payload[navParser.payloadPos++] = b;
            navParser.ckA = (uint8_t)(navParser.ckA + b);
            navParser.ckB = (uint8_t)(navParser.ckB + navParser.ckA);
            if (navParser.payloadPos >= navParser.payloadLen) {
                navParser.state = UbxParserState::WAIT_CKA;
            }
            break;

        case UbxParserState::WAIT_CKA:
            navParser.rxCkA = b;
            navParser.state = UbxParserState::WAIT_CKB;
            break;

        case UbxParserState::WAIT_CKB:
            if (navParser.rxCkA == navParser.ckA && b == navParser.ckB) {
                dispatchUbxMessage(navParser.msgClass, navParser.msgId,
                                   navParser.payload, navParser.payloadLen);
            } else {
                gpsDebugStats.ubx_checksum_failures++;
            }
            navParser.state = UbxParserState::WAIT_SYNC1;
            break;
    }
}

bool initGPS() {
    return initGPSAtBaud(GPS_BAUD);
}

bool configureGPS10Hz() {
    return configureGPSProfile(GPS_PRODUCTION_PROFILE);
}

static bool configureGPSProfile(const GPSProfile &profile) {
    settleAndFlushGPS(200);

    logOptionalConfigStepResult(sendValsetU1WithRetry(UBX_CFG_KEY_MSGOUT_NMEA_GGA_UART1, 0),
                                "VALSET disable NMEA-GGA on UART1");
    logOptionalConfigStepResult(sendValsetU1WithRetry(UBX_CFG_KEY_MSGOUT_NMEA_GLL_UART1, 0),
                                "VALSET disable NMEA-GLL on UART1");
    logOptionalConfigStepResult(sendValsetU1WithRetry(UBX_CFG_KEY_MSGOUT_NMEA_GSA_UART1, 0),
                                "VALSET disable NMEA-GSA on UART1");
    logOptionalConfigStepResult(sendValsetU1WithRetry(UBX_CFG_KEY_MSGOUT_NMEA_GSV_UART1, 0),
                                "VALSET disable NMEA-GSV on UART1");
    logOptionalConfigStepResult(sendValsetU1WithRetry(UBX_CFG_KEY_MSGOUT_NMEA_RMC_UART1, 0),
                                "VALSET disable NMEA-RMC on UART1");
    logOptionalConfigStepResult(sendValsetU1WithRetry(UBX_CFG_KEY_MSGOUT_NMEA_VTG_UART1, 0),
                                "VALSET disable NMEA-VTG on UART1");
    logOptionalConfigStepResult(sendValsetU1WithRetry(UBX_CFG_KEY_INFMSG_NMEA_UART1, 0),
                                "VALSET disable NMEA info messages on UART1");

    if (!logConfigStepResult(sendValsetU1(UBX_CFG_KEY_MSGOUT_UBX_NAV_PVT_UART1, profile.navPvtRate),
                             "VALSET enable NAV-PVT on UART1")) return false;
    if (!logConfigStepResult(sendValsetU2WithRetry(UBX_CFG_KEY_RATE_MEAS, profile.measRateMs),
                             "VALSET CFG-RATE-MEAS")) return false;
    if (!logConfigStepResult(sendValsetU1(UBX_CFG_KEY_MSGOUT_UBX_NAV_DOP_UART1, profile.navDopRate),
                             "VALSET set NAV-DOP rate on UART1")) return false;

    if (profile.switchBaud && profile.runtimeBaud != gpsUartBaud) {
        sendCfgPrtUart(profile.runtimeBaud, 0x0007, 0x0001);
        delay(100);
        beginGpsUart(profile.runtimeBaud);
        settleAndFlushGPS(50);
    }

    resetGpsState();
    return true;
}

static bool initAndConfigureGPSProfile(const GPSProfile &profile) {
    const unsigned long initCandidates[2] = { profile.runtimeBaud, GPS_BAUD };
    for (size_t i = 0; i < 2; ++i) {
        const unsigned long initBaud = initCandidates[i];
        if ((i == 1) && initBaud == initCandidates[0]) {
            continue;
        }

        if (!initGPSAtBaud(initBaud)) {
            continue;
        }

        if (configureGPSProfile(profile)) {
            return true;
        }
    }
    return false;
}

static GPSProfileResult observeGPSProfile(const GPSProfile &profile, unsigned long windowMs) {
    GPSProfileResult result = {};
    result.maxSatellites = -1;
    result.configured = initAndConfigureGPSProfile(profile);
    if (!result.configured) {
        result.stats = takeGPSDebugStats();
        return result;
    }

    unsigned long start = millis();
    while (millis() - start < windowMs) {
        GPSRecord record = {};
        readGPS(record);

        if (record.fresh_update) {
            result.freshUpdates++;
        }
        if (record.gps_valid) {
            result.sawValidFix = true;
            result.validFixSamples++;
        }
        if (record.satellites > result.maxSatellites) {
            result.maxSatellites = record.satellites;
        }
        delay(20);
    }

    result.stats = takeGPSDebugStats();
    return result;
}

void runGPSCapabilitySweep(unsigned long windowMs) {
    static const GPSProfile profiles[] = {
        { "115200_1Hz_PVT",          GPS_BAUD,      1000, 1, 0,  false },
        { "115200_5Hz_PVT_DOP",      GPS_BAUD,      200, 1, 1,  false },
        { "115200_10Hz_PVT",         GPS_BAUD,      100, 1, 0,  false },
        { "115200_10Hz_PVT_DOP",     GPS_BAUD,      100, 1, 1,  false },
    };

    Serial.printf("GPS sweep: %u profile(s), %lu ms each\n",
                  (unsigned)(sizeof(profiles) / sizeof(profiles[0])),
                  windowMs);

    for (size_t i = 0; i < (sizeof(profiles) / sizeof(profiles[0])); ++i) {
        const GPSProfile &profile = profiles[i];
        Serial.printf("GPS sweep: begin %s\n", profile.name);
        GPSProfileResult result = observeGPSProfile(profile, windowMs);
        Serial.printf("GPS sweep: %s configured=%d baud=%lu fresh=%lu valid=%lu fix=%d maxSat=%d pvt=%lu dop=%lu nonUbx=%lu zero=%lu dollars=%lu sync2bad=%lu cksumErr=%lu overlen=%lu sig='%s'\n",
                      profile.name,
                      result.configured ? 1 : 0,
                      getGPSUartBaud(),
                      (unsigned long)result.freshUpdates,
                      (unsigned long)result.validFixSamples,
                      result.sawValidFix ? 1 : 0,
                      result.maxSatellites,
                      (unsigned long)result.stats.nav_pvt_messages,
                      (unsigned long)result.stats.nav_dop_messages,
                      (unsigned long)result.stats.non_ubx_bytes,
                      (unsigned long)result.stats.zero_bytes,
                      (unsigned long)result.stats.non_ubx_dollar_signs,
                      (unsigned long)result.stats.sync2_mismatches,
                      (unsigned long)result.stats.ubx_checksum_failures,
                      (unsigned long)result.stats.ubx_overlength_resets,
                      result.stats.non_ubx_prefix);
    }
}

void readGPS(GPSRecord &record) {
    latestRecordFresh = false;

    const unsigned long startMs = millis();
    uint32_t bytesProcessed = 0;
    while (GPSSerial.available() > 0) {
        processGpsByte((uint8_t)GPSSerial.read());
        gpsDebugStats.bytes_read++;
        bytesProcessed++;

        if (bytesProcessed >= GPS_MAX_BYTES_PER_LOOP) {
            break;
        }

        if ((millis() - startMs) >= GPS_MAX_PARSE_MS_PER_LOOP) {
            break;
        }
    }

    if (hasLatestRecord) {
        record = latestRecord;
    } else {
        clearRecordDynamicFields(record);
    }

    record.fresh_update = latestRecordFresh;
    record.timestamp_ms = millis();
}

GPSDebugStats takeGPSDebugStats() {
    GPSDebugStats stats = gpsDebugStats;
    gpsDebugStats = {};
    return stats;
}

unsigned long getGPSUartBaud() {
    return gpsUartBaud;
}

GPSRecoveryAction updateGPSRecoveryState(GPSRecoveryState &state,
                                         const GPSHealthSample &sample) {
    const bool coolingDown = state.cooldown_seconds > 0;
    if (coolingDown) {
        state.cooldown_seconds--;
    }

    if (!isBadGpsSample(sample)) {
        state.consecutive_bad_seconds = 0;
        state.parser_reset_attempted = false;
        return GPS_RECOVERY_NONE;
    }

    if (state.consecutive_bad_seconds < 255) {
        state.consecutive_bad_seconds++;
    }

    if (coolingDown) {
        return GPS_RECOVERY_NONE;
    }

    if (state.consecutive_bad_seconds >= GPS_BAD_SECONDS_FULL_REINIT) {
        state.consecutive_bad_seconds = 0;
        state.cooldown_seconds = GPS_RECOVERY_COOLDOWN_S;
        state.parser_reset_attempted = false;
        return GPS_RECOVERY_FULL_REINIT;
    }

    if (!state.parser_reset_attempted &&
        state.consecutive_bad_seconds >= GPS_BAD_SECONDS_PARSER_RESET) {
        state.cooldown_seconds = GPS_RECOVERY_COOLDOWN_S;
        state.parser_reset_attempted = true;
        return GPS_RECOVERY_PARSER_RESET;
    }

    return GPS_RECOVERY_NONE;
}

GPSWatchdogResult runGPSWatchdog(GPSRecoveryState &state,
                                 uint32_t freshUpdates,
                                 bool gpsAvailable) {
    GPSWatchdogResult result = {};
    result.stats = takeGPSDebugStats();
    result.gps_available = gpsAvailable;

    GPSHealthSample sample = {
        freshUpdates,
        result.stats.nav_pvt_messages,
        result.stats.nav_dop_messages,
        result.stats.non_ubx_bytes,
        result.stats.ubx_checksum_failures,
        result.stats.ubx_overlength_resets
    };
    result.action = updateGPSRecoveryState(state, sample);

    if (result.action == GPS_RECOVERY_PARSER_RESET) {
        Serial.printf("GPS watchdog: parser reset\n");
        recoverGPS(false);
    } else if (result.action == GPS_RECOVERY_FULL_REINIT) {
        Serial.printf("GPS watchdog: full reinit\n");
        result.gps_available = recoverGPS(true);
        Serial.printf("GPS watchdog: reinit %s\n",
                      result.gps_available ? "OK" : "failed");
    }

    return result;
}

bool recoverGPS(bool fullReinit) {
    flushGPSInput();
    resetGpsState();

    if (!fullReinit) {
        return true;
    }

    settleAndFlushGPS(100);
    if (!initGPSAtBaud(GPS_BAUD)) {
        return false;
    }

    return configureGPS10Hz();
}

bool waitForFix(unsigned long timeoutMs, void (*onSatUpdate)(int satCount),
                bool (*shouldAbort)()) {
    unsigned long start = millis();
    int lastSatCount = -1;
    unsigned long lastWatchdogMs = start;
    unsigned long lastStatusMs = start;
    uint32_t freshUpdatesThisWindow = 0;
    GPSRecoveryState recoveryState = {};
    GPSRecord lastRecord = {};

    auto hasBootUsableFix = [](const GPSRecord &r) -> bool {
        return r.fix_type >= 2 && r.satellites >= MIN_SATELLITES;
    };

    while (millis() - start < timeoutMs) {
        serviceStatusLed();
        if (shouldAbort && shouldAbort()) {
            return false;
        }

        GPSRecord record = {};
        readGPS(record);
        lastRecord = record;

        if (record.satellites != lastSatCount) {
            lastSatCount = record.satellites;
            if (onSatUpdate) {
                onSatUpdate(record.satellites);
            }
        }

        if (record.fresh_update) {
            freshUpdatesThisWindow++;
        }

        if (record.gps_valid || hasBootUsableFix(record)) {
            return true;
        }

        if (millis() - lastStatusMs >= 1000) {
            Serial.printf("GPS wait: sats=%d fixType=%u valid=%d fresh=%d date=%04d-%02u-%02u %02u:%02u:%02u hdop=%.2f\n",
                          lastRecord.satellites,
                          (unsigned)lastRecord.fix_type,
                          lastRecord.gps_valid ? 1 : 0,
                          lastRecord.fresh_update ? 1 : 0,
                          lastRecord.year,
                          (unsigned)lastRecord.month,
                          (unsigned)lastRecord.day,
                          (unsigned)lastRecord.hour,
                          (unsigned)lastRecord.minute,
                          (unsigned)lastRecord.second,
                          lastRecord.hdop);
            lastStatusMs += 1000;
        }

        if (millis() - lastWatchdogMs >= 1000) {
            GPSWatchdogResult watchdog = runGPSWatchdog(recoveryState,
                                                       freshUpdatesThisWindow,
                                                       true);
            freshUpdatesThisWindow = 0;
            lastWatchdogMs += 1000;

            if (!watchdog.gps_available) {
                return false;
            }
        }

        delay(100);
    }
    return false;
}
