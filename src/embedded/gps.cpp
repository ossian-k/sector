#include "gps.h"
#include "config.h"

static TinyGPSPlus gps;
static HardwareSerial GPSSerial(0);  // UART0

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

void configureGPS10Hz() {
    GPSSerial.write(UBX_CFG_RATE_10HZ, sizeof(UBX_CFG_RATE_10HZ));
    GPSSerial.flush();
}

void readGPS(GPSRecord &record) {
    // Feed all available bytes to TinyGPSPlus parser
    while (GPSSerial.available() > 0) {
        gps.encode(GPSSerial.read());
    }

    record.satellites = gps.satellites.isValid() ? gps.satellites.value() : 0;
    record.hdop = gps.hdop.isValid() ? (float)gps.hdop.value() : -1.0f;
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
        record.fix_type = (record.satellites > 0) ? 2 : 0;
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
