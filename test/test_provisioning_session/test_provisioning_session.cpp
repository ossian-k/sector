#include <Arduino.h>
#include <Preferences.h>
#include <unity.h>

unsigned long _mock_millis_val = 0;

#include "config.h"
#include "app_state.h"

// Only the session-marker routines are exercised here; these satisfy the
// provisioning module's unrelated UI/sync dependencies without pulling a
// target Wi-Fi stack into the native test.
void loadWiFiNetworks(Preferences &, WiFiCredential *, size_t, size_t &) {}
void setSyncBaseUrl(const String &) {}

#include "provisioning.cpp"

void setUp() { _prefs_clear(); }
void tearDown() {}

void test_closed_file_session_marks_dirty_before_work() {
    ProvisioningState state;
    beginClosedFileSession(state);
    TEST_ASSERT_FALSE(state.previousSessionClean);
    TEST_ASSERT_TRUE(state.integritySweepDue);
    TEST_ASSERT_EQUAL_UINT32(0, _prefs_get_uint(NVS_KEY_CLOSED_FILE_CLEAN));
    TEST_ASSERT_EQUAL_UINT32(1, _prefs_get_uint(NVS_KEY_CLOSED_FILE_SWEEP_BOOT));
}

void test_clean_session_is_not_due_until_eighth_boot() {
    ProvisioningState state;
    for (int boot = 1; boot <= 7; ++boot) {
        beginClosedFileSession(state);
        TEST_ASSERT_TRUE(markClosedFileSessionClean(state));
        if (boot > 1) TEST_ASSERT_FALSE(state.integritySweepDue);
    }
    beginClosedFileSession(state);
    TEST_ASSERT_TRUE(state.previousSessionClean);
    TEST_ASSERT_TRUE(state.integritySweepDue);
    TEST_ASSERT_EQUAL_UINT32(8, _prefs_get_uint(NVS_KEY_CLOSED_FILE_SWEEP_BOOT));
}

void test_sweep_checkpoint_recovers_from_a_torn_newer_copy() {
    ProvisioningState state;
    ClosedFileSweepCheckpoint checkpoint;
    checkpoint.reason = ClosedFileSweepReason::transient_io;
    checkpoint.directory = 2;
    checkpoint.rowOffset = 512;
    checkpoint.ordinal = 17;
    TEST_ASSERT_TRUE(saveClosedFileSweepCheckpoint(state, checkpoint));
    ClosedFileSweepCheckpoint newer = checkpoint;
    newer.rowOffset = 1024;
    TEST_ASSERT_TRUE(saveClosedFileSweepCheckpoint(state, newer));
    Preferences prefs; prefs.begin(NVS_NAMESPACE, false);
    TEST_ASSERT_TRUE(prefs.putString(NVS_KEY_CLOSED_FILE_SWEEP_B, "torn"));
    prefs.end();
    ClosedFileSweepCheckpoint recovered;
    TEST_ASSERT_TRUE(loadClosedFileSweepCheckpoint(state, recovered));
    TEST_ASSERT_EQUAL_UINT8((uint8_t)ClosedFileSweepReason::transient_io, (uint8_t)recovered.reason);
    TEST_ASSERT_EQUAL_UINT32(512, recovered.rowOffset);
    TEST_ASSERT_EQUAL_UINT32(17, recovered.ordinal);
}

void test_boot_session_id_is_verified_and_write_failure_is_fatal() {
    ProvisioningState state;
    TEST_ASSERT_EQUAL_UINT32(1, reserveBootSessionId(state));
    TEST_ASSERT_TRUE(state.bootSessionIdValid);
    _mock_prefs_fail_put_uint = true;
    TEST_ASSERT_EQUAL_UINT32(0, reserveBootSessionId(state));
    TEST_ASSERT_FALSE(state.bootSessionIdValid);
    TEST_ASSERT_EQUAL_UINT32(1, _prefs_get_uint(NVS_KEY_BOOT_COUNT));
}

void test_boot_session_id_refuses_counter_wrap() {
    Preferences prefs;
    prefs.begin(NVS_NAMESPACE, false);
    TEST_ASSERT_TRUE(prefs.putUInt(NVS_KEY_BOOT_COUNT, UINT32_MAX));
    prefs.end();
    ProvisioningState state;
    TEST_ASSERT_EQUAL_UINT32(0, reserveBootSessionId(state));
    TEST_ASSERT_FALSE(state.bootSessionIdValid);
}

int main(int, char **) {
    UNITY_BEGIN();
    RUN_TEST(test_closed_file_session_marks_dirty_before_work);
    RUN_TEST(test_clean_session_is_not_due_until_eighth_boot);
    RUN_TEST(test_sweep_checkpoint_recovers_from_a_torn_newer_copy);
    RUN_TEST(test_boot_session_id_is_verified_and_write_failure_is_fatal);
    RUN_TEST(test_boot_session_id_refuses_counter_wrap);
    return UNITY_END();
}
