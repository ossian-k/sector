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
    _mock_serial_rx_len = 0;
    _mock_serial_rx_pos = 0;
    _mock_serial_tx_len = 0;
    _mock_millis_val    = 0;
}

void tearDown() {}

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

// satellites > 0 but location invalid → fix_type 2
void test_fix_type_2_when_location_invalid_with_satellites() {
    _mock_location_valid   = false;
    _mock_satellites_valid = true;
    _mock_satellites_value = 8;

    GPSRecord r = {};
    readGPS(r);
    TEST_ASSERT_EQUAL(2, (int)r.fix_type);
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
}

// ── Tests: UBX-CFG-RATE-10HZ byte sequence ────────────────────────────

// configureGPS10Hz() must write exactly 14 bytes matching the UBX message.
void test_configure_gps_10hz_ubx_bytes() {
    configureGPS10Hz();

    static const uint8_t expected[14] = {
        0xB5, 0x62,             // UBX sync chars
        0x06, 0x08,             // CFG-RATE class/id
        0x06, 0x00,             // payload length = 6
        0x64, 0x00,             // measRate = 100 ms (little-endian)
        0x01, 0x00,             // navRate = 1
        0x01, 0x00,             // timeRef = UTC
        0x7A, 0x12              // checksum CK_A, CK_B
    };

    TEST_ASSERT_EQUAL(14, _mock_serial_tx_len);
    for (int i = 0; i < 14; i++) {
        TEST_ASSERT_EQUAL_HEX8(expected[i], _mock_serial_tx_buf[i]);
    }
}

// ── Tests: HDOP ───────────────────────────────────────────────────────

void test_hdop_populated_when_valid() {
    _mock_location_valid   = true;
    _mock_satellites_valid = true;
    _mock_satellites_value = MIN_SATELLITES;
    _mock_hdop_valid       = true;
    _mock_hdop_value       = 1.2f;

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

    GPSRecord r = {};
    readGPS(r);

    TEST_ASSERT_EQUAL(12345UL, r.timestamp_ms);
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
    RUN_TEST(test_fix_type_2_when_location_invalid_with_satellites);
    RUN_TEST(test_fix_type_0_when_no_satellites);
    RUN_TEST(test_zero_fill_when_gps_invalid);
    RUN_TEST(test_time_population);
    RUN_TEST(test_time_zero_fill_when_invalid);
    RUN_TEST(test_configure_gps_10hz_ubx_bytes);
    RUN_TEST(test_timestamp_ms_from_millis);
    RUN_TEST(test_hdop_populated_when_valid);
    RUN_TEST(test_hdop_minus_one_when_invalid);
    RUN_TEST(test_wait_for_fix_exits_when_abort_returns_true);
    RUN_TEST(test_wait_for_fix_succeeds_when_abort_returns_false);
    return UNITY_END();
}
