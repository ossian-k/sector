#include <Arduino.h>
#include <Preferences.h>
#include <unity.h>

#include "config.h"
#include "sync.h"
#include "wifi_config.cpp"

unsigned long _mock_millis_val = 0;

void setUp() {
    _prefs_clear();
}

void tearDown() {}

void test_load_wifi_networks_skips_missing_numbered_slots() {
    Preferences preferences;
    WiFiCredential networks[WIFI_MAX_NETWORKS];
    size_t networkCount = 0;

    preferences.begin(NVS_NAMESPACE, false);
    preferences.putString("wifi_ssid_0", "alpha");
    preferences.putString("wifi_pass_0", "one");
    preferences.putString("wifi_ssid_1", "bravo");
    preferences.putString("wifi_pass_1", "two");
    preferences.end();

    preferences.begin(NVS_NAMESPACE, true);
    loadWiFiNetworks(preferences, networks, WIFI_MAX_NETWORKS, networkCount);
    preferences.end();

    TEST_ASSERT_EQUAL(2, networkCount);
    TEST_ASSERT_EQUAL_STRING("alpha", networks[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("one", networks[0].password.c_str());
    TEST_ASSERT_EQUAL_STRING("bravo", networks[1].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("two", networks[1].password.c_str());
}

void test_load_wifi_networks_falls_back_to_legacy_keys() {
    Preferences preferences;
    WiFiCredential networks[WIFI_MAX_NETWORKS];
    size_t networkCount = 0;

    preferences.begin(NVS_NAMESPACE, false);
    preferences.putString(NVS_KEY_WIFI_SSID, "legacy-hotspot");
    preferences.putString(NVS_KEY_WIFI_PASS, "secret");
    preferences.end();

    preferences.begin(NVS_NAMESPACE, true);
    loadWiFiNetworks(preferences, networks, WIFI_MAX_NETWORKS, networkCount);
    preferences.end();

    TEST_ASSERT_EQUAL(1, networkCount);
    TEST_ASSERT_EQUAL_STRING("legacy-hotspot", networks[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("secret", networks[0].password.c_str());
}

void test_run_alt_id_provisioning_saves_alt_id() {
    _mock_serial_rx_len = 1;
    _mock_serial_read_string_until_value = "driver2";
    Preferences preferences;
    String deviceIdAlt;
    runAltIdProvisioning(preferences, deviceIdAlt);
    _mock_serial_rx_len = 0;

    TEST_ASSERT_EQUAL_STRING("driver2", deviceIdAlt.c_str());
    TEST_ASSERT_EQUAL_STRING("driver2", _prefs_get_str(NVS_KEY_DEVICE_ID_ALT).c_str());
}

void test_run_alt_id_provisioning_skips_empty_input() {
    _mock_serial_rx_len = 1;
    _mock_serial_read_string_until_value = "";
    Preferences preferences;
    String deviceIdAlt;
    runAltIdProvisioning(preferences, deviceIdAlt);
    _mock_serial_rx_len = 0;

    TEST_ASSERT_TRUE(deviceIdAlt.empty());
    TEST_ASSERT_TRUE(_prefs_get_str(NVS_KEY_DEVICE_ID_ALT).empty());
}

void test_run_alt_id_provisioning_skips_whitespace_only_input() {
    _mock_serial_rx_len = 1;
    _mock_serial_read_string_until_value = "  \r";
    Preferences preferences;
    String deviceIdAlt;
    runAltIdProvisioning(preferences, deviceIdAlt);
    _mock_serial_rx_len = 0;

    TEST_ASSERT_TRUE(deviceIdAlt.empty());
    TEST_ASSERT_TRUE(_prefs_get_str(NVS_KEY_DEVICE_ID_ALT).empty());
}

void test_run_wifi_provisioning_saves_alt_id_when_provided() {
    _mock_serial_rx_len = 1;
    _mock_serial_read_string_until_value = "testval";
    Preferences preferences;
    String deviceId;
    String deviceIdAlt;
    String syncBaseUrl;
    WiFiCredential networks[WIFI_MAX_NETWORKS];
    size_t networkCount = 0;
    runWiFiProvisioning(preferences, deviceId, deviceIdAlt, syncBaseUrl, networks, WIFI_MAX_NETWORKS, networkCount);
    _mock_serial_rx_len = 0;

    TEST_ASSERT_EQUAL_STRING("testval", _prefs_get_str(NVS_KEY_DEVICE_ID).c_str());
    TEST_ASSERT_EQUAL_STRING("testval", _prefs_get_str(NVS_KEY_DEVICE_ID_ALT).c_str());
    TEST_ASSERT_EQUAL_STRING("testval", syncBaseUrl.c_str());
    TEST_ASSERT_EQUAL_STRING("testval", _prefs_get_str(NVS_KEY_SYNC_BASE_URL).c_str());
}

int main(int /*argc*/, char** /*argv*/) {
    UNITY_BEGIN();
    RUN_TEST(test_load_wifi_networks_skips_missing_numbered_slots);
    RUN_TEST(test_load_wifi_networks_falls_back_to_legacy_keys);
    RUN_TEST(test_run_alt_id_provisioning_saves_alt_id);
    RUN_TEST(test_run_alt_id_provisioning_skips_empty_input);
    RUN_TEST(test_run_alt_id_provisioning_skips_whitespace_only_input);
    RUN_TEST(test_run_wifi_provisioning_saves_alt_id_when_provided);
    return UNITY_END();
}
