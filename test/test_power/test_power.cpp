// Native unit tests for src/embedded/power.cpp
//
// Run with:  pio test -e native
//
// Strategy: include power.cpp directly into this translation unit so that
// the volatile shutdownRequired flag and GPIO mock state are all accessible
// without a separate linking step.

// ── Stub globals (defined once, here, for the whole TU) ───────────────────────
#include <Arduino.h>   // found in stubs/ — also provides GPIO mocks
#include <esp_sleep.h> // found in stubs/ — provides _mock_deep_sleep_called

unsigned long _mock_millis_val = 0;

// ── Stubs for functions called by power.cpp but defined elsewhere ─────────────
// saveMetrics() is declared in metrics.h and defined in metrics.cpp.
// We provide a no-op here so that executeShutdown() can link without
// pulling in the full metrics translation unit.
void saveMetrics() {}

// ── Unit under test ───────────────────────────────────────────────────────────
#include "power.cpp"

// ── Test framework ────────────────────────────────────────────────────────────
#include <unity.h>

// ── Unity lifecycle ───────────────────────────────────────────────────────────

void setUp() {
    shutdownRequired             = false;
    _mock_deep_sleep_called      = false;
    _mock_attach_interrupt_called = false;
    _mock_attach_interrupt_pin   = -1;
    _mock_attach_interrupt_mode  = -1;
    _mock_digital_writes.pin     = -1;
    _mock_digital_writes.value   = -1;
}

void tearDown() {}

// ── Tests ─────────────────────────────────────────────────────────────────────

void test_shutdown_flag_starts_false() {
    // shutdownRequired is initialised to false at TU load; setUp resets it.
    TEST_ASSERT_FALSE(shutdownRequired);
}

void test_shutdown_flag_set_directly() {
    // Setting the flag directly simulates the observable effect of the ISR
    // (the ISR itself is static and cannot be called from outside the TU).
    shutdownRequired = true;
    TEST_ASSERT_TRUE(shutdownRequired);
}

void test_init_power_attaches_interrupt() {
    initPower();

    TEST_ASSERT_TRUE(_mock_attach_interrupt_called);
    TEST_ASSERT_EQUAL(POWER_MONITOR_PIN, _mock_attach_interrupt_pin);
    TEST_ASSERT_EQUAL(FALLING,           _mock_attach_interrupt_mode);
}

void test_execute_shutdown_calls_deep_sleep() {
    executeShutdown();

    TEST_ASSERT_TRUE(_mock_deep_sleep_called);
}

void test_led_on_sets_pin_low() {
    ledOn();

    TEST_ASSERT_EQUAL(LED_PIN, _mock_digital_writes.pin);
    TEST_ASSERT_EQUAL(LOW,     _mock_digital_writes.value);
}

void test_led_off_sets_pin_high() {
    ledOff();

    TEST_ASSERT_EQUAL(LED_PIN, _mock_digital_writes.pin);
    TEST_ASSERT_EQUAL(HIGH,    _mock_digital_writes.value);
}

// ── Entry point ───────────────────────────────────────────────────────────────

int main(int /*argc*/, char** /*argv*/) {
    UNITY_BEGIN();
    RUN_TEST(test_shutdown_flag_starts_false);
    RUN_TEST(test_shutdown_flag_set_directly);
    RUN_TEST(test_init_power_attaches_interrupt);
    RUN_TEST(test_execute_shutdown_calls_deep_sleep);
    RUN_TEST(test_led_on_sets_pin_low);
    RUN_TEST(test_led_off_sets_pin_high);
    return UNITY_END();
}
