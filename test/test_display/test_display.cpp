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
static void callMainScreen(bool imuOk, bool gpsOk) {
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
        gpsOk
    );
}

// ── Unity lifecycle ───────────────────────────────────────────────────────────

void setUp() {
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
    return UNITY_END();
}
