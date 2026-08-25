#include <Arduino.h>
#include <SD.h>
#include <SPI.h>
#include <Preferences.h>
#include <unity.h>

unsigned long _mock_millis_val = 0;
SDClass SD;

#include "config.h"
#include "app_state.h"

void loadWiFiNetworks(Preferences &, WiFiCredential *, size_t, size_t &) {}
void setSyncBaseUrl(const String &) {}

#include "storage.cpp"
#include "closed_file_catalog.cpp"
#include "closed_file_catalog_store.cpp"
#include "closed_file_id.cpp"
#include "provisioning.cpp"
#include "closed_file_integrity.cpp"

void setUp() {
    SD.reset();
    _prefs_clear();
    _mock_millis_val = 0;
    gIntegrityCatalogRoot = "";
    configureStoragePaths("car");
    const char *entries[] = { "2026-08-14-10-b00000001-v3.logenc" };
    _mock_set_dir("/car/log", entries, 1);
}
void tearDown() {}

void test_sweep_registers_a_sealed_v3_orphan_on_fresh_catalogue() {
    const String path = "/car/log/2026-08-14-10-b00000001-v3.logenc";
    File file = SD.open(path, FILE_WRITE);
    TEST_ASSERT_TRUE(file);
    const uint8_t bytes[] = { 1, 2, 3, 4, 5, 6 };
    TEST_ASSERT_EQUAL(sizeof(bytes), file.write(bytes, sizeof(bytes)));
    file.close();

    ProvisioningState provisioning;
    provisioning.activeDeviceId = "car";
    provisioning.aesKeyHex = "00112233445566778899aabbccddeeff";
    provisioning.integritySweepDue = true;
    TEST_ASSERT_TRUE(runClosedFileIntegritySweep(provisioning, CLOSED_FILE_INTEGRITY_SWEEP_BUDGET_MS));

    ClosedFileCatalogStore store;
    TEST_ASSERT_TRUE(store.begin("/car"));
    CatalogRow rows[1];
    TEST_ASSERT_EQUAL(1, store.loadActive(rows, 1));
    TEST_ASSERT_EQUAL_STRING("car/log/2026-08-14-10-b00000001-v3.logenc", rows[0].canonicalPath);
    TEST_ASSERT_EQUAL_UINT32(sizeof(bytes), rows[0].sizeBytes);
}

void test_zero_length_orphan_is_catalogued_but_never_offered() {
    // Two rules meeting. The sweep must still make a zero-length sealed log
    // *visible* -- that is a deliberate decision, so a broken file is not
    // silently invisible to an operator. But the selectors must never offer
    // it: there is no IV, no records and no HMAC to deliver, and the Worker
    // drops any offer with a falsy size_bytes before assigning an upload, so
    // the row could never be retired by delivering it.
    const String empty = "/car/log/2026-08-14-10-b00000002-v3.logenc";
    File file = SD.open(empty, FILE_WRITE);
    TEST_ASSERT_TRUE(file);
    file.close();
    const char *entries[] = { "2026-08-14-10-b00000002-v3.logenc" };
    _mock_set_dir("/car/log", entries, 1);

    ProvisioningState provisioning;
    provisioning.activeDeviceId = "car";
    provisioning.aesKeyHex = "00112233445566778899aabbccddeeff";
    provisioning.integritySweepDue = true;
    TEST_ASSERT_TRUE(runClosedFileIntegritySweep(provisioning, CLOSED_FILE_INTEGRITY_SWEEP_BUDGET_MS));

    ClosedFileCatalogStore store;
    TEST_ASSERT_TRUE(store.begin("/car"));
    CatalogRow rows[1];
    TEST_ASSERT_EQUAL(1, store.loadActive(rows, 1));
    TEST_ASSERT_EQUAL_UINT32(0, rows[0].sizeBytes);

    CatalogRow selected = {};
    TEST_ASSERT_FALSE(store.loadOldestPending(ClosedFileCatalogStore::PendingRoute::wifi, selected));
    TEST_ASSERT_FALSE(store.loadOldestPending(ClosedFileCatalogStore::PendingRoute::esp_now, selected));
}

void test_sweep_checkpoints_an_unfinished_orphan_walk() {
    const String path = "/car/log/2026-08-14-10-b00000001-v3.logenc";
    File file = SD.open(path, FILE_WRITE);
    TEST_ASSERT_TRUE(file);
    const uint8_t byte = 7;
    TEST_ASSERT_EQUAL(1, file.write(&byte, 1));
    file.close();

    ProvisioningState provisioning;
    provisioning.activeDeviceId = "car";
    provisioning.aesKeyHex = "00112233445566778899aabbccddeeff";
    TEST_ASSERT_FALSE(runClosedFileIntegritySweep(provisioning, 0));
    ClosedFileSweepCheckpoint checkpoint;
    TEST_ASSERT_TRUE(loadClosedFileSweepCheckpoint(provisioning, checkpoint));
    TEST_ASSERT_EQUAL_UINT8((uint8_t)ClosedFileSweepReason::transient_io, (uint8_t)checkpoint.reason);
    TEST_ASSERT_EQUAL_UINT8(1, checkpoint.directory);
    TEST_ASSERT_TRUE(runClosedFileIntegritySweep(provisioning, CLOSED_FILE_INTEGRITY_SWEEP_BUDGET_MS));
}

void test_sweep_recognises_same_hour_collision_v3_names() {
    SD.reset();
    configureStoragePaths("car");
    const char *entries[] = { "2026-08-14-10-b00000001-v3-c001.logenc" };
    _mock_set_dir("/car/log", entries, 1);
    const String path = "/car/log/2026-08-14-10-b00000001-v3-c001.logenc";
    File file = SD.open(path, FILE_WRITE);
    const uint8_t byte = 9;
    TEST_ASSERT_EQUAL(1, file.write(&byte, 1));
    file.close();

    ProvisioningState provisioning;
    provisioning.activeDeviceId = "car";
    provisioning.aesKeyHex = "00112233445566778899aabbccddeeff";
    provisioning.integritySweepDue = true;
    TEST_ASSERT_TRUE(runClosedFileIntegritySweep(provisioning, CLOSED_FILE_INTEGRITY_SWEEP_BUDGET_MS));
    ClosedFileCatalogStore store;
    TEST_ASSERT_TRUE(store.begin("/car"));
    CatalogRow row;
    TEST_ASSERT_EQUAL(1, store.loadActive(&row, 1));
    TEST_ASSERT_EQUAL_STRING("car/log/2026-08-14-10-b00000001-v3-c001.logenc", row.canonicalPath);
}

int main(int, char **) {
    UNITY_BEGIN();
    RUN_TEST(test_sweep_registers_a_sealed_v3_orphan_on_fresh_catalogue);
    RUN_TEST(test_zero_length_orphan_is_catalogued_but_never_offered);
    RUN_TEST(test_sweep_checkpoints_an_unfinished_orphan_walk);
    RUN_TEST(test_sweep_recognises_same_hour_collision_v3_names);
    return UNITY_END();
}
