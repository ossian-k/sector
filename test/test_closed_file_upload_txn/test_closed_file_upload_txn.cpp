#include <Arduino.h>
#include <SD.h>
#include <unity.h>

unsigned long _mock_millis_val = 0;
SDClass SD;

#include "closed_file_catalog.cpp"
#include "closed_file_upload_txn.cpp"

void setUp() { SD.reset(); }
void tearDown() {}

static CatalogRow makeRow(uint8_t id, uint32_t size = 1234, uint32_t crc = 0x11223344) {
    CatalogRow row;
    catalogInitializeRow(row);
    row.fileId[0] = id;
    row.sizeBytes = size;
    row.crc32 = crc;
    return row;
}

void test_put_ok_survives_reboot_and_clear_is_durable() {
    const CatalogRow row = makeRow(7);
    ClosedFileUploadTxnStore first;
    TEST_ASSERT_TRUE(first.begin("/car"));
    TEST_ASSERT_TRUE(first.rememberPutOk(row, "session-1", "token-1", "car/log/file.logenc"));

    ClosedFileUploadTxnStore afterBoot;
    TEST_ASSERT_TRUE(afterBoot.begin("/car"));
    String session, token, object;
    TEST_ASSERT_TRUE(afterBoot.restorePutOk(row, session, token, object));
    TEST_ASSERT_EQUAL_STRING("session-1", session.c_str());
    TEST_ASSERT_EQUAL_STRING("token-1", token.c_str());
    TEST_ASSERT_EQUAL_STRING("car/log/file.logenc", object.c_str());
    TEST_ASSERT_TRUE(afterBoot.clear(row));

    ClosedFileUploadTxnStore afterClear;
    TEST_ASSERT_TRUE(afterClear.begin("/car"));
    TEST_ASSERT_FALSE(afterClear.restorePutOk(row, session, token, object));
}

void test_torn_newer_snapshot_falls_back_to_previous_complete_slot() {
    const CatalogRow firstRow = makeRow(1);
    const CatalogRow secondRow = makeRow(2);
    ClosedFileUploadTxnStore store;
    TEST_ASSERT_TRUE(store.begin("/car"));
    TEST_ASSERT_TRUE(store.rememberPutOk(firstRow, "session-a", "token-a", "a"));

    // Sequence 1 selected slot 1. Model a reset while the next write is
    // replacing slot 0; the intact older snapshot must remain authoritative.
    File torn = SD.open("/car/wifi-v3.txn0", FILE_WRITE);
    TEST_ASSERT_TRUE(torn);
    const uint8_t byte = 0xA5;
    TEST_ASSERT_EQUAL(1, torn.write(&byte, 1));
    torn.close();

    ClosedFileUploadTxnStore recovered;
    TEST_ASSERT_TRUE(recovered.begin("/car"));
    String session, token, object;
    TEST_ASSERT_TRUE(recovered.restorePutOk(firstRow, session, token, object));
    TEST_ASSERT_FALSE(recovered.restorePutOk(secondRow, session, token, object));
}

void test_prune_removes_transactions_without_a_pending_catalogue_row() {
    const CatalogRow keep = makeRow(3);
    const CatalogRow drop = makeRow(4);
    ClosedFileUploadTxnStore store;
    TEST_ASSERT_TRUE(store.begin("/car"));
    TEST_ASSERT_TRUE(store.rememberPutOk(keep, "s1", "t1", "one"));
    TEST_ASSERT_TRUE(store.rememberPutOk(drop, "s2", "t2", "two"));
    const CatalogRow *pending[] = { &keep };
    TEST_ASSERT_TRUE(store.pruneToPending(pending, 1));

    ClosedFileUploadTxnStore recovered;
    TEST_ASSERT_TRUE(recovered.begin("/car"));
    String session, token, object;
    TEST_ASSERT_TRUE(recovered.restorePutOk(keep, session, token, object));
    TEST_ASSERT_FALSE(recovered.restorePutOk(drop, session, token, object));
}

int main(int, char **) {
    UNITY_BEGIN();
    RUN_TEST(test_put_ok_survives_reboot_and_clear_is_durable);
    RUN_TEST(test_torn_newer_snapshot_falls_back_to_previous_complete_slot);
    RUN_TEST(test_prune_removes_transactions_without_a_pending_catalogue_row);
    return UNITY_END();
}
