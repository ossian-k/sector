// Native unit tests for src/embedded/power.cpp
//
// Run with:  pio test -e native

// ── Stub globals (defined once, here, for the whole TU) ───────────────────────
#include <Arduino.h>   // found in stubs/ — also provides GPIO and ADC mocks
#include <esp_sleep.h> // found in stubs/ — provides _mock_deep_sleep_called
#include <Wire.h>

TwoWire Wire;
unsigned long _mock_millis_val = 0;

// ── Stubs for functions called by power.cpp but defined elsewhere ─────────────
void saveMetrics() {}
void closeLogFile() {}

// display.cpp is pulled in transitively via power.cpp → display.h
#include "display.cpp"

// ── Unit under test ───────────────────────────────────────────────────────────
#include "power.cpp"

// ── Test framework ────────────────────────────────────────────────────────────
#include <unity.h>

// ── Unity lifecycle ───────────────────────────────────────────────────────────

void setUp() {
    displayEnabled = true;
    _mock_deep_sleep_called           = false;
    _mock_analog_set_atten_called     = false;
    _mock_adc_value                   = 4095;  // healthy rail (above threshold)
    _mock_digital_writes.pin          = -1;
    _mock_digital_writes.value        = -1;
    _mock_serial_output               = "";
    g_consecutiveLowPowerReads        = 0;
}

void tearDown() {}

// ── Tests ─────────────────────────────────────────────────────────────────────

void test_init_power_configures_adc_attenuation() {
    initPower();

    TEST_ASSERT_TRUE(_mock_analog_set_atten_called);
}

void test_is_power_lost_returns_false_above_threshold() {
    // ADC raw well above POWER_LOSS_THRESHOLD — rail healthy
    _mock_adc_value = 3200;

    TEST_ASSERT_FALSE(isPowerLost());
}

void test_is_power_lost_returns_false_at_threshold() {
    // ADC raw exactly at threshold — not yet lost
    _mock_adc_value = POWER_LOSS_THRESHOLD;

    TEST_ASSERT_FALSE(isPowerLost());
}

void test_is_power_lost_returns_true_below_threshold() {
    // ADC raw one count below threshold — first low sample is not enough
    _mock_adc_value = POWER_LOSS_THRESHOLD - 1;

    TEST_ASSERT_FALSE(isPowerLost());
    TEST_ASSERT_TRUE(isPowerLost());
}

void test_is_power_lost_returns_true_at_zero() {
    // ADC raw at zero — rail collapsed after consecutive low samples
    _mock_adc_value = 0;

    TEST_ASSERT_FALSE(isPowerLost());
    TEST_ASSERT_TRUE(isPowerLost());
}

void test_execute_shutdown_calls_deep_sleep() {
    executeShutdown();

    TEST_ASSERT_TRUE(_mock_deep_sleep_called);
    TEST_ASSERT_NOT_EQUAL(-1, _mock_serial_output.indexOf("Shutdown initiated at"));
}

void test_led_on_sets_pin_low() {
    setStatusLedLoggingMode();
    ledOn();

    TEST_ASSERT_EQUAL(STATUS_LED_PIN, _mock_digital_writes.pin);
    TEST_ASSERT_EQUAL(LOW,     _mock_digital_writes.value);
}

void test_led_off_sets_pin_high() {
    ledOff();

    TEST_ASSERT_EQUAL(STATUS_LED_PIN, _mock_digital_writes.pin);
    TEST_ASSERT_EQUAL(HIGH,    _mock_digital_writes.value);
}

void test_update_logging_led_toggles_on_every_two_successful_writes() {
    setStatusLedLoggingMode();

    updateLoggingLed(true);
    TEST_ASSERT_EQUAL(-1, _mock_digital_writes.pin);
    TEST_ASSERT_EQUAL(-1, _mock_digital_writes.value);

    updateLoggingLed(true);
    TEST_ASSERT_EQUAL(STATUS_LED_PIN, _mock_digital_writes.pin);
    TEST_ASSERT_EQUAL(LOW, _mock_digital_writes.value);

    updateLoggingLed(true);
    TEST_ASSERT_EQUAL(STATUS_LED_PIN, _mock_digital_writes.pin);
    TEST_ASSERT_EQUAL(LOW, _mock_digital_writes.value);

    updateLoggingLed(true);
    TEST_ASSERT_EQUAL(STATUS_LED_PIN, _mock_digital_writes.pin);
    TEST_ASSERT_EQUAL(HIGH, _mock_digital_writes.value);
}

void test_read_voltage_at_threshold_is_approx_loss_voltage() {
    // ADC at POWER_LOSS_THRESHOLD → voltage should be ~POWER_LOSS_VOLTAGE
    _mock_adc_value = POWER_LOSS_THRESHOLD;
    float v = readVoltage();
    // Allow ±0.05V for integer truncation in the threshold constant
    TEST_ASSERT_FLOAT_WITHIN(0.05f, POWER_LOSS_VOLTAGE, v);
}

void test_read_voltage_at_max_adc_returns_max_rail() {
    // ADC at 4095 → V_gpio = 3.1V → V_rail = 6.2V
    _mock_adc_value = 4095;
    float v = readVoltage();
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 6.2f, v);
}

void test_read_voltage_at_zero_returns_zero() {
    _mock_adc_value = 0;
    float v = readVoltage();
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 0.0f, v);
}

void test_led_respects_display_enabled_gate() {
    displayEnabled = false;
    setStatusLedLoggingMode();

    ledOn();

    TEST_ASSERT_EQUAL(STATUS_LED_PIN, _mock_digital_writes.pin);
    TEST_ASSERT_EQUAL(HIGH, _mock_digital_writes.value);
}

// ── Entry point ───────────────────────────────────────────────────────────────

int main(int /*argc*/, char** /*argv*/) {
    UNITY_BEGIN();
    RUN_TEST(test_init_power_configures_adc_attenuation);
    RUN_TEST(test_is_power_lost_returns_false_above_threshold);
    RUN_TEST(test_is_power_lost_returns_false_at_threshold);
    RUN_TEST(test_is_power_lost_returns_true_below_threshold);
    RUN_TEST(test_is_power_lost_returns_true_at_zero);
    RUN_TEST(test_execute_shutdown_calls_deep_sleep);
    RUN_TEST(test_led_on_sets_pin_low);
    RUN_TEST(test_led_off_sets_pin_high);
    RUN_TEST(test_update_logging_led_toggles_on_every_two_successful_writes);
    RUN_TEST(test_read_voltage_at_threshold_is_approx_loss_voltage);
    RUN_TEST(test_read_voltage_at_max_adc_returns_max_rail);
    RUN_TEST(test_read_voltage_at_zero_returns_zero);
    RUN_TEST(test_led_respects_display_enabled_gate);
    return UNITY_END();
}
