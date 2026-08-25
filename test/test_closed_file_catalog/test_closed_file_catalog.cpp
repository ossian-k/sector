#include <unity.h>

#include "closed_file_catalog.cpp"

void setUp() {}
void tearDown() {}

void test_catalog_row_initializes_to_pending_and_validates() {
    CatalogRow row;
    catalogInitializeRow(row);
    TEST_ASSERT_TRUE(catalogSetText(row.canonicalPath, sizeof(row.canonicalPath), "/car/log/2026-08-13-b1-v3.logenc"));
    row.sizeBytes = 123;
    row.crc32 = 0x89ABCDEF;
    catalogFinalizeRow(row);

    TEST_ASSERT_TRUE(catalogRowIsValid(row));
    TEST_ASSERT_EQUAL_UINT8((uint8_t)CatalogWifiState::pending, row.wifiState);
    TEST_ASSERT_EQUAL_UINT8((uint8_t)CatalogEspNowState::pending, row.espNowState);
}

void test_catalog_row_rejects_any_corruption() {
    CatalogRow row;
    catalogInitializeRow(row);
    catalogFinalizeRow(row);
    TEST_ASSERT_TRUE(catalogRowIsValid(row));
    row.canonicalPath[0] = 'x';
    TEST_ASSERT_FALSE(catalogRowIsValid(row));
}

void test_catalog_text_rejects_truncation() {
    char target[4] = {};
    TEST_ASSERT_TRUE(catalogSetText(target, sizeof(target), "abc"));
    TEST_ASSERT_FALSE(catalogSetText(target, sizeof(target), "abcd"));
}

void test_catalog_crc32_matches_iso_hdlc_vector() {
    const char text[] = "123456789";
    TEST_ASSERT_EQUAL_HEX32(0xCBF43926, catalogCrc32(text, sizeof(text) - 1));
}

void test_catalog_wal_accepts_only_intact_payload_and_commit() {
    CatalogRow row;
    catalogInitializeRow(row);
    row.revision = 7;
    catalogFinalizeRow(row);
    CatalogWalCommit commit;
    catalogInitializeWalCommit(commit, 1, 12, row.revision, 99, row);
    TEST_ASSERT_TRUE(catalogWalCommitIsValid(commit, row));

    commit.operationSequence++;
    TEST_ASSERT_FALSE(catalogWalCommitIsValid(commit, row));
    catalogInitializeWalCommit(commit, 1, 12, row.revision, 99, row);
    row.recordCount++;
    TEST_ASSERT_FALSE(catalogWalCommitIsValid(commit, row));
}

int main(int, char **) {
    UNITY_BEGIN();
    RUN_TEST(test_catalog_row_initializes_to_pending_and_validates);
    RUN_TEST(test_catalog_row_rejects_any_corruption);
    RUN_TEST(test_catalog_text_rejects_truncation);
    RUN_TEST(test_catalog_crc32_matches_iso_hdlc_vector);
    RUN_TEST(test_catalog_wal_accepts_only_intact_payload_and_commit);
    return UNITY_END();
}
