// Native unit tests for src/embedded/gps.cpp
//
// Run with:  pio test -e native
//
// Strategy: include gps.cpp directly into this translation unit so that the
// static TinyGPSPlus and HardwareSerial instances, and all mock globals, share
// the same TU.  Mock state is driven by the _mock_* globals defined in the
// extended stubs/TinyGPSPlus.h and stubs/Arduino.h — no real NMEA bytes are
// needed.

// ── Stub globals (defined once, here, for the whole TU) ───────────────
#include <Arduino.h>   // found in stubs/ — provides HardwareSerial, millis()

unsigned long _mock_millis_val = 0;  // backs millis() in Arduino.h stub

// ── Unit under test ───────────────────────────────────────────────────
#include "config.h"
#include "gps.cpp"   // brings in: static TinyGPSPlus gps, static HardwareSerial GPSSerial(0)
                     // also pulls in gps.h → TinyGPSPlus.h (mock globals)

// ── Test framework ────────────────────────────────────────────────────
#include <unity.h>

// ── Unity lifecycle ───────────────────────────────────────────────────

void setUp() {
    stub_reset();              // zero all TinyGPSPlus mock globals
    _mock_serial_rx_len   = 0;
    _mock_serial_rx_pos   = 0;
    _mock_serial_tx_len   = 0;
    _mock_serial_last_baud = 0;
    _mock_millis_val      = 0;
    hasLastTimeSignature = false;
    lastTimeSignature = 0;
    hasLastFallbackSignature = false;
    lastLat = 0.0;
    lastLon = 0.0;
    lastSatellites = -1;
}

void tearDown() {}

static void appendAck(uint8_t cls, uint8_t id, bool ack = true) {
    uint8_t packet[10] = {
        0xB5, 0x62,
        0x05, (uint8_t)(ack ? 0x01 : 0x00),
        0x02, 0x00,
        cls, id,
        0x00, 0x00
    };

    uint8_t ckA = 0;
    uint8_t ckB = 0;
    for (int i = 2; i < 8; i++) {
        ckA = (uint8_t)(ckA + packet[i]);
        ckB = (uint8_t)(ckB + ckA);
    }
    packet[8] = ckA;
    packet[9] = ckB;

    for (int i = 0; i < 10; i++) {
        _mock_serial_rx_buf[_mock_serial_rx_len++] = packet[i];
    }
}

static void queueConfigureAcks() {
    appendAck(0x06, 0x01);  // CFG-MSG GGA
    appendAck(0x06, 0x01);  // CFG-MSG RMC
    appendAck(0x06, 0x01);  // CFG-MSG VTG
    appendAck(0x06, 0x01);  // CFG-MSG GLL
    appendAck(0x06, 0x01);  // CFG-MSG GSA
    appendAck(0x06, 0x01);  // CFG-MSG GSV
    appendAck(0x06, 0x08);  // CFG-RATE
}

// ── Tests: knots-to-mph conversion ───────────────────────────────────

// With a valid fix, speed_mph must equal knots * KNOTS_TO_MPH.
void test_knots_to_mph_1knot() {
    _mock_location_valid   = true;
    _mock_satellites_valid = true;
    _mock_satellites_value = MIN_SATELLITES;
    _mock_speed_valid      = true;
    _mock_speed_knots      = 1.0f;

    GPSRecord r = {};
    readGPS(r);
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, (float)KNOTS_TO_MPH, r.speed_mph);
}

void test_knots_to_mph_60knots() {
    _mock_location_valid   = true;
    _mock_satellites_valid = true;
    _mock_satellites_value = MIN_SATELLITES;
    _mock_speed_valid      = true;
    _mock_speed_knots      = 60.0f;

    GPSRecord r = {};
    readGPS(r);
    // 60 × 1.15078 = 69.0468 mph
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 60.0f * (float)KNOTS_TO_MPH, r.speed_mph);
}

// ── Tests: gps_valid satellite threshold ─────────────────────────────

void test_gps_valid_below_min_satellites() {
    _mock_location_valid   = true;
    _mock_satellites_valid = true;
    _mock_satellites_value = MIN_SATELLITES - 1;  // 3

    GPSRecord r = {};
    readGPS(r);
    TEST_ASSERT_FALSE(r.gps_valid);
}

void test_gps_valid_at_min_satellites() {
    _mock_location_valid   = true;
    _mock_satellites_valid = true;
    _mock_satellites_value = MIN_SATELLITES;  // 4

    GPSRecord r = {};
    readGPS(r);
    TEST_ASSERT_TRUE(r.gps_valid);
}

// ── Tests: gps_valid when location is invalid ─────────────────────────

void test_gps_valid_false_when_location_invalid() {
    _mock_satellites_valid = true;
    _mock_satellites_value = 8;
    _mock_location_valid   = false;

    GPSRecord r = {};
    readGPS(r);
    TEST_ASSERT_FALSE(r.gps_valid);
}

// ── Tests: fix_type assignment ────────────────────────────────────────

void test_fix_type_3_when_valid() {
    _mock_location_valid   = true;
    _mock_satellites_valid = true;
    _mock_satellites_value = MIN_SATELLITES;

    GPSRecord r = {};
    readGPS(r);
    TEST_ASSERT_EQUAL(3, (int)r.fix_type);
}

// satellites > 0 but location invalid → fix_type 0 (tracking sats ≠ 2D fix)
void test_fix_type_0_when_location_invalid_with_satellites() {
    _mock_location_valid   = false;
    _mock_satellites_valid = true;
    _mock_satellites_value = 8;

    GPSRecord r = {};
    readGPS(r);
    TEST_ASSERT_EQUAL(0, (int)r.fix_type);
}

// no satellites → fix_type 0
void test_fix_type_0_when_no_satellites() {
    _mock_location_valid   = false;
    _mock_satellites_valid = true;
    _mock_satellites_value = 0;

    GPSRecord r = {};
    readGPS(r);
    TEST_ASSERT_EQUAL(0, (int)r.fix_type);
}

// ── Tests: zero-fill of position/speed fields when invalid ────────────

void test_zero_fill_when_gps_invalid() {
    // satellites = 0 → gps_valid = false regardless of speed/altitude mocks
    _mock_satellites_valid = true;
    _mock_satellites_value = 0;
    _mock_location_valid   = false;
    _mock_speed_valid      = true;
    _mock_speed_knots      = 10.0f;
    _mock_altitude_valid   = true;
    _mock_altitude_metres  = 100.0f;
    _mock_course_valid     = true;
    _mock_course_deg       = 45.0f;

    GPSRecord r = {};
    r.latitude  = 99.0;  // pre-dirty to confirm zero-fill overwrites
    r.longitude = 99.0;
    readGPS(r);

    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 0.0f, (float)r.latitude);
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 0.0f, (float)r.longitude);
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 0.0f, r.speed_mph);
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 0.0f, r.heading_deg);
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 0.0f, r.altitude_m);
}

// ── Tests: time field population ─────────────────────────────────────

void test_time_population() {
    _mock_location_valid   = true;
    _mock_satellites_valid = true;
    _mock_satellites_value = MIN_SATELLITES;
    _mock_date_valid       = true;
    _mock_date_year        = 2026;
    _mock_date_month       = 3;
    _mock_date_day         = 18;
    _mock_time_valid       = true;
    _mock_time_hour        = 14;
    _mock_time_minute      = 30;
    _mock_time_second      = 45;
    _mock_time_centisecond = 7;

    GPSRecord r = {};
    readGPS(r);

    TEST_ASSERT_EQUAL(2026, r.year);
    TEST_ASSERT_EQUAL(3,    (int)r.month);
    TEST_ASSERT_EQUAL(18,   (int)r.day);
    TEST_ASSERT_EQUAL(14,   (int)r.hour);
    TEST_ASSERT_EQUAL(30,   (int)r.minute);
    TEST_ASSERT_EQUAL(45,   (int)r.second);
    TEST_ASSERT_EQUAL(7,    (int)r.centisecond);
    TEST_ASSERT_TRUE(r.fresh_update);
}

// When date or time is invalid all time fields must be zero-filled.
void test_time_zero_fill_when_invalid() {
    _mock_date_valid = false;
    _mock_time_valid = false;

    GPSRecord r = {};
    r.year  = 2099;  // pre-dirty
    r.month = 12;
    readGPS(r);

    TEST_ASSERT_EQUAL(0, r.year);
    TEST_ASSERT_EQUAL(0, (int)r.month);
    TEST_ASSERT_EQUAL(0, (int)r.day);
    TEST_ASSERT_EQUAL(0, (int)r.hour);
    TEST_ASSERT_EQUAL(0, (int)r.minute);
    TEST_ASSERT_EQUAL(0, (int)r.second);
    TEST_ASSERT_EQUAL(0, (int)r.centisecond);
    TEST_ASSERT_FALSE(r.fresh_update);
}

// ── Tests: UBX command sequence from configureGPS10Hz() ───────────────

// configureGPS10Hz() must first send UBX-CFG-PRT (baud → 115200, 28 bytes)
// then UBX-CFG-RATE (10Hz, 14 bytes) — 42 bytes total in that order.
void test_configure_gps_10hz_ubx_bytes() {
    queueConfigureAcks();
    TEST_ASSERT_TRUE(configureGPS10Hz());

    uint8_t expected[108] = {
        // UBX-CFG-PRT: switch UART1 to 115200 baud, 8N1 (28 bytes)
        0xB5, 0x62,                         // UBX sync chars
        0x06, 0x00,                         // CFG-PRT class/id
        0x14, 0x00,                         // payload length = 20
        0x01,                               // portID = 1 (UART1)
        0x00,                               // reserved1
        0x00, 0x00,                         // txReady = disabled
        0xC0, 0x08, 0x00, 0x00,             // mode = 8N1
        0x00, 0xC2, 0x01, 0x00,             // baudRate = 115200
        0x07, 0x00,                         // inProtoMask = UBX|NMEA|RTCM
        0x03, 0x00,                         // outProtoMask = UBX|NMEA
        0x00, 0x00,                         // flags
        0x00, 0x00,                         // reserved2
        0xB0, 0x7E                          // checksum
    };

    uint8_t cfgMsg[11] = { 0xB5, 0x62, 0x06, 0x01, 0x03, 0x00, 0xF0, 0x00, 0x01, 0x00, 0x00 };
    appendUbxChecksum(cfgMsg, 3);
    memcpy(expected + 28, cfgMsg, sizeof(cfgMsg));
    cfgMsg[7] = 0x04; cfgMsg[8] = 0x01; appendUbxChecksum(cfgMsg, 3);
    memcpy(expected + 39, cfgMsg, sizeof(cfgMsg));
    cfgMsg[7] = 0x05; cfgMsg[8] = 0x01; appendUbxChecksum(cfgMsg, 3);
    memcpy(expected + 50, cfgMsg, sizeof(cfgMsg));
    cfgMsg[7] = 0x01; cfgMsg[8] = 0x00; appendUbxChecksum(cfgMsg, 3);
    memcpy(expected + 61, cfgMsg, sizeof(cfgMsg));
    cfgMsg[7] = 0x02; cfgMsg[8] = 0x00; appendUbxChecksum(cfgMsg, 3);
    memcpy(expected + 72, cfgMsg, sizeof(cfgMsg));
    cfgMsg[7] = 0x03; cfgMsg[8] = 0x00; appendUbxChecksum(cfgMsg, 3);
    memcpy(expected + 83, cfgMsg, sizeof(cfgMsg));
    memcpy(expected + 94, UBX_CFG_RATE_10HZ, sizeof(UBX_CFG_RATE_10HZ));

    TEST_ASSERT_EQUAL(108, _mock_serial_tx_len);
    for (int i = 0; i < 108; i++) {
        TEST_ASSERT_EQUAL_HEX8(expected[i], _mock_serial_tx_buf[i]);
    }
}

// configureGPS10Hz() must reinitialise the UART at GPS_BAUD_HIGH (115200),
// not at the initial 9600 default — wrong baud here means garbled comms at 10Hz.
void test_configure_gps_10hz_reinits_uart_at_high_baud() {
    queueConfigureAcks();
    TEST_ASSERT_TRUE(configureGPS10Hz());
    TEST_ASSERT_EQUAL(GPS_BAUD_HIGH, (int)_mock_serial_last_baud);
}

void test_configure_gps_10hz_returns_false_on_missing_ack() {
    TEST_ASSERT_FALSE(configureGPS10Hz());
}

// ── Tests: HDOP ───────────────────────────────────────────────────────

void test_hdop_populated_when_valid() {
    _mock_location_valid   = true;
    _mock_satellites_valid = true;
    _mock_satellites_value = MIN_SATELLITES;
    _mock_hdop_valid       = true;
    _mock_hdop_value       = 120;  // 1.2 × 100 — matches TinyGPSDecimal::value() scale

    GPSRecord r = {};
    readGPS(r);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1.2f, r.hdop);
}

void test_hdop_minus_one_when_invalid() {
    _mock_hdop_valid = false;

    GPSRecord r = {};
    readGPS(r);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, -1.0f, r.hdop);
}

// ── Tests: timestamp_ms ───────────────────────────────────────────────

void test_timestamp_ms_from_millis() {
    _mock_millis_val = 12345;
    _mock_date_valid = true;
    _mock_date_year = 2026;
    _mock_date_month = 3;
    _mock_date_day = 18;
    _mock_time_valid = true;
    _mock_time_hour = 12;
    _mock_time_minute = 0;
    _mock_time_second = 0;
    _mock_time_centisecond = 0;

    GPSRecord r = {};
    readGPS(r);

    TEST_ASSERT_EQUAL(12345UL, r.timestamp_ms);
}

void test_fresh_update_false_when_time_repeats() {
    _mock_location_valid   = true;
    _mock_satellites_valid = true;
    _mock_satellites_value = MIN_SATELLITES;
    _mock_date_valid       = true;
    _mock_date_year        = 2026;
    _mock_date_month       = 3;
    _mock_date_day         = 18;
    _mock_time_valid       = true;
    _mock_time_hour        = 14;
    _mock_time_minute      = 30;
    _mock_time_second      = 45;
    _mock_time_centisecond = 7;

    GPSRecord first = {};
    readGPS(first);
    TEST_ASSERT_TRUE(first.fresh_update);

    GPSRecord second = {};
    readGPS(second);
    TEST_ASSERT_FALSE(second.fresh_update);
}

// ── Tests: waitForFix shouldAbort callback ────────────────────────────

static bool _abort_called = false;
static int  _abort_call_count = 0;

static bool abortImmediately() {
    _abort_called = true;
    _abort_call_count++;
    return true;
}

static bool abortNever() { return false; }

void test_wait_for_fix_exits_when_abort_returns_true() {
    // No fix available; abort callback returns true immediately
    _abort_called      = false;
    _abort_call_count  = 0;
    _mock_location_valid   = false;
    _mock_satellites_value = 0;

    bool result = waitForFix(5000, nullptr, abortImmediately);

    TEST_ASSERT_FALSE(result);
    TEST_ASSERT_TRUE(_abort_called);
}

void test_wait_for_fix_succeeds_when_abort_returns_false() {
    // Fix available immediately; abort callback returns false
    _mock_location_valid   = true;
    _mock_satellites_valid = true;
    _mock_satellites_value = MIN_SATELLITES;

    bool result = waitForFix(5000, nullptr, abortNever);

    TEST_ASSERT_TRUE(result);
}

// ── Entry point ───────────────────────────────────────────────────────

int main(int /*argc*/, char** /*argv*/) {
    UNITY_BEGIN();
    RUN_TEST(test_knots_to_mph_1knot);
    RUN_TEST(test_knots_to_mph_60knots);
    RUN_TEST(test_gps_valid_below_min_satellites);
    RUN_TEST(test_gps_valid_at_min_satellites);
    RUN_TEST(test_gps_valid_false_when_location_invalid);
    RUN_TEST(test_fix_type_3_when_valid);
    RUN_TEST(test_fix_type_0_when_location_invalid_with_satellites);
    RUN_TEST(test_fix_type_0_when_no_satellites);
    RUN_TEST(test_zero_fill_when_gps_invalid);
    RUN_TEST(test_time_population);
    RUN_TEST(test_time_zero_fill_when_invalid);
    RUN_TEST(test_configure_gps_10hz_ubx_bytes);
    RUN_TEST(test_configure_gps_10hz_reinits_uart_at_high_baud);
    RUN_TEST(test_configure_gps_10hz_returns_false_on_missing_ack);
    RUN_TEST(test_timestamp_ms_from_millis);
    RUN_TEST(test_hdop_populated_when_valid);
    RUN_TEST(test_hdop_minus_one_when_invalid);
    RUN_TEST(test_fresh_update_false_when_time_repeats);
    RUN_TEST(test_wait_for_fix_exits_when_abort_returns_true);
    RUN_TEST(test_wait_for_fix_succeeds_when_abort_returns_false);
    return UNITY_END();
}
