// Native unit tests for display.cpp sensor warning and error rendering.
//
// Run with:  pio test -e native
//
// Strategy: include display.cpp directly into this translation unit so that
// the static u8g2 instance is accessible. The U8g2lib stub captures every
// drawStr call; tests assert on what was captured.

// ── Stub globals ──────────────────────────────────────────────────────────────
#include <Arduino.h>
#include <Wire.h>

TwoWire Wire;

// ── Unit under test ───────────────────────────────────────────────────────────
#include "display.cpp"

// ── Test framework ────────────────────────────────────────────────────────────
#include <unity.h>

// ── Helpers ───────────────────────────────────────────────────────────────────

// Row 3 is the sync/sensor-warning line, drawn at y=44 in displayMainScreen.
static const int ROW3_Y = 44;

// Convenience: call displayMainScreen with neutral values, overriding only the
// sensor flags under test.
static void callMainScreen(bool imuOk, bool gpsOk, float voltage = 5.0f) {
    displayMainScreen(
        /*satellites*/   8,
        /*fixType*/      3,
        /*elapsedSec*/   0,
        /*syncedCount*/  0,
        /*pendingCount*/ 0,
        /*sdFreeGB*/     16.0f,
        /*speedMph*/     0.0f,
        /*distanceMiles*/0.0f,
        /*bgSyncActive*/ false,
        /*recordsSynced*/0,
        imuOk,
        gpsOk,
        voltage
    );
}

// ── Unity lifecycle ───────────────────────────────────────────────────────────

void setUp() {
    TwoWire::resetTestState();
    displayEnabled = true;
    initDisplay();      // sets displayOk = true via stub begin()
    U8G2::reset();      // clear capture buffer before each test
}

void tearDown() {}

// ── Tests ─────────────────────────────────────────────────────────────────────

void test_both_sensors_ok_shows_sync_info() {
    callMainScreen(/*imuOk*/true, /*gpsOk*/true);
    const char* row3 = U8G2::drawnAtY(ROW3_Y);
    TEST_ASSERT_NOT_NULL(row3);
    TEST_ASSERT_NULL(strstr(row3, "FAIL"));
    TEST_ASSERT_NOT_NULL(strstr(row3, "SYNC"));
}

void test_imu_fail_shows_warning() {
    callMainScreen(/*imuOk*/false, /*gpsOk*/true);
    const char* row3 = U8G2::drawnAtY(ROW3_Y);
    TEST_ASSERT_NOT_NULL(row3);
    TEST_ASSERT_NOT_NULL(strstr(row3, "FAIL"));
    TEST_ASSERT_NOT_NULL(strstr(row3, "IMU"));
}

void test_gps_fail_shows_warning() {
    callMainScreen(/*imuOk*/true, /*gpsOk*/false);
    const char* row3 = U8G2::drawnAtY(ROW3_Y);
    TEST_ASSERT_NOT_NULL(row3);
    TEST_ASSERT_NOT_NULL(strstr(row3, "FAIL"));
    TEST_ASSERT_NOT_NULL(strstr(row3, "GPS"));
}

void test_both_fail_shows_both_warnings() {
    callMainScreen(/*imuOk*/false, /*gpsOk*/false);
    const char* row3 = U8G2::drawnAtY(ROW3_Y);
    TEST_ASSERT_NOT_NULL(row3);
    TEST_ASSERT_NOT_NULL(strstr(row3, "GPS"));
    TEST_ASSERT_NOT_NULL(strstr(row3, "IMU"));
}

void test_imu_fail_does_not_show_gps_warning() {
    callMainScreen(/*imuOk*/false, /*gpsOk*/true);
    const char* row3 = U8G2::drawnAtY(ROW3_Y);
    TEST_ASSERT_NOT_NULL(row3);
    TEST_ASSERT_NULL(strstr(row3, "GPS"));
}

void test_gps_fail_does_not_show_imu_warning() {
    callMainScreen(/*imuOk*/true, /*gpsOk*/false);
    const char* row3 = U8G2::drawnAtY(ROW3_Y);
    TEST_ASSERT_NOT_NULL(row3);
    TEST_ASSERT_NULL(strstr(row3, "IMU"));
}

void test_error_screen_shows_message() {
    displayError("NO SD CARD");
    TEST_ASSERT_TRUE(U8G2::drawnContains("NO SD CARD"));
}

void test_error_screen_shows_error_badge() {
    displayError("TEST");
    TEST_ASSERT_TRUE(U8G2::drawnContains("[ERROR]"));
}

void test_main_screen_shows_voltage() {
    callMainScreen(/*imuOk*/true, /*gpsOk*/true, /*voltage*/5.1f);
    // Row 4 (y=60) should contain the voltage string
    const char* row4 = U8G2::drawnAtY(60);
    TEST_ASSERT_NOT_NULL(row4);
    TEST_ASSERT_NOT_NULL(strstr(row4, "5.1V"));
}

void test_shutdown_screen_shows_badge() {
    displayShutdown(4.05f);
    TEST_ASSERT_TRUE(U8G2::drawnContains("[SHUTDOWN]"));
}

void test_shutdown_screen_shows_voltage() {
    displayShutdown(4.05f);
    TEST_ASSERT_TRUE(U8G2::drawnContains("V_in:"));
}

void test_init_display_fails_when_oled_does_not_ack() {
    TwoWire::resetTestState();
    TwoWire::setEndTransmissionResult(4);

    TEST_ASSERT_FALSE(initDisplay());
    TEST_ASSERT_FALSE(isDisplayAvailable());
    TEST_ASSERT_EQUAL_HEX8(0x3C, TwoWire::lastBeginTransmissionAddr);
}

void test_display_main_screen_returns_early_when_disabled() {
    displayEnabled = false;

    callMainScreen(/*imuOk*/true, /*gpsOk*/true);

    TEST_ASSERT_EQUAL(0, U8G2::drawnCount());
}

// ── Entry point ───────────────────────────────────────────────────────────────

int main(int /*argc*/, char** /*argv*/) {
    UNITY_BEGIN();
    RUN_TEST(test_both_sensors_ok_shows_sync_info);
    RUN_TEST(test_imu_fail_shows_warning);
    RUN_TEST(test_gps_fail_shows_warning);
    RUN_TEST(test_both_fail_shows_both_warnings);
    RUN_TEST(test_imu_fail_does_not_show_gps_warning);
    RUN_TEST(test_gps_fail_does_not_show_imu_warning);
    RUN_TEST(test_error_screen_shows_message);
    RUN_TEST(test_error_screen_shows_error_badge);
    RUN_TEST(test_main_screen_shows_voltage);
    RUN_TEST(test_shutdown_screen_shows_badge);
    RUN_TEST(test_shutdown_screen_shows_voltage);
    RUN_TEST(test_init_display_fails_when_oled_does_not_ack);
    RUN_TEST(test_display_main_screen_returns_early_when_disabled);
    return UNITY_END();
}
