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

int main(int /*argc*/, char** /*argv*/) {
    UNITY_BEGIN();
    RUN_TEST(test_load_wifi_networks_skips_missing_numbered_slots);
    RUN_TEST(test_load_wifi_networks_falls_back_to_legacy_keys);
    return UNITY_END();
}
