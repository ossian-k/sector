#include <Arduino.h>
#include <SD.h>
#include <unity.h>
unsigned long _mock_millis_val=0; SDClass SD;
#include "closed_file_catalog.cpp"
#include "closed_file_catalog_store.cpp"
#include "closed_file_wifi_queue.cpp"
void setUp(){SD.reset();}void tearDown(){}
void test_selects_oldest_pending_rows(){ClosedFileWifiQueue q;TEST_ASSERT_TRUE(q.begin("/car"));for(uint32_t b:{9u,2u,5u}){CatalogRow r;catalogInitializeRow(r);r.bootId=b;r.sizeBytes=128;TEST_ASSERT_TRUE(q.catalog().commitNew(r));}CatalogRow rows[2];TEST_ASSERT_EQUAL(2,q.loadPending(rows,2));TEST_ASSERT_EQUAL_UINT32(2,rows[0].bootId);TEST_ASSERT_EQUAL_UINT32(5,rows[1].bootId);}
void test_commit_renames_then_tombstones_the_catalogue_row(){ClosedFileWifiQueue q;TEST_ASSERT_TRUE(q.begin("/car"));File f=SD.open("/car/log/a-v3.logenc",FILE_WRITE);TEST_ASSERT_TRUE(f);const uint8_t b=1;TEST_ASSERT_EQUAL(1,f.write(&b,1));f.close();CatalogRow row;catalogInitializeRow(row);row.sizeBytes=1;TEST_ASSERT_TRUE(catalogSetText(row.canonicalPath,sizeof(row.canonicalPath),"car/log/a-v3.logenc"));TEST_ASSERT_TRUE(q.catalog().commitNew(row));CatalogRow pending[1];TEST_ASSERT_EQUAL(1,q.loadPending(pending,1));TEST_ASSERT_TRUE(q.markCommitted(pending[0]));TEST_ASSERT_FALSE(SD.exists("/car/log/a-v3.logenc"));TEST_ASSERT_TRUE(SD.exists("/car/log/a-v3.logenc.done"));CatalogRow active[1];TEST_ASSERT_EQUAL(0,q.catalog().loadActive(active,1));}
void test_identity_conflict_stays_pending_but_does_not_block_later_files(){ClosedFileWifiQueue q;TEST_ASSERT_TRUE(q.begin("/car"));CatalogRow a;catalogInitializeRow(a);a.bootId=1;a.firstSeq=1;a.sizeBytes=128;TEST_ASSERT_TRUE(q.catalog().commitNew(a));CatalogRow b;catalogInitializeRow(b);b.bootId=2;b.firstSeq=1;b.sizeBytes=128;TEST_ASSERT_TRUE(q.catalog().commitNew(b));CatalogRow selected;TEST_ASSERT_TRUE(q.loadNextPending(selected));TEST_ASSERT_TRUE(q.recordIdentityConflict(selected,"identity_conflict"));CatalogRow next;TEST_ASSERT_TRUE(q.loadNextPending(next,&selected));TEST_ASSERT_EQUAL_UINT32(2,next.bootId);ClosedFileWifiQueue afterBoot;TEST_ASSERT_TRUE(afterBoot.begin("/car"));TEST_ASSERT_TRUE(afterBoot.loadNextPending(selected));TEST_ASSERT_EQUAL_UINT32(1,selected.bootId);TEST_ASSERT_EQUAL_STRING("identity_conflict",selected.diagnostics);}
void test_begin_finishes_power_loss_after_done_rename_before_tombstone(){ClosedFileWifiQueue first;TEST_ASSERT_TRUE(first.begin("/car"));File f=SD.open("/car/log/power-v3.logenc",FILE_WRITE);TEST_ASSERT_TRUE(f);const uint8_t b=2;TEST_ASSERT_EQUAL(1,f.write(&b,1));f.close();CatalogRow row;catalogInitializeRow(row);row.sizeBytes=1;TEST_ASSERT_TRUE(catalogSetText(row.canonicalPath,sizeof(row.canonicalPath),"car/log/power-v3.logenc"));TEST_ASSERT_TRUE(first.catalog().commitNew(row));CatalogRow pending;TEST_ASSERT_EQUAL(1,first.loadPending(&pending,1));pending.wifiState=(uint8_t)CatalogWifiState::committed;++pending.revision;uint32_t index=0;memcpy(&index,pending.reserved,sizeof(index));TEST_ASSERT_TRUE(first.catalog().commit(index,pending));TEST_ASSERT_TRUE(SD.rename("/car/log/power-v3.logenc","/car/log/power-v3.logenc.done"));ClosedFileWifiQueue recovered;TEST_ASSERT_TRUE(recovered.begin("/car"));CatalogRow active;TEST_ASSERT_EQUAL(0,recovered.catalog().loadActive(&active,1));TEST_ASSERT_TRUE(SD.exists("/car/log/power-v3.logenc.done"));}
void test_committed_row_awaiting_rename_is_not_pending_and_stays_active(){
    ClosedFileWifiQueue q;TEST_ASSERT_TRUE(q.begin("/car"));
    File f=SD.open("/car/log/p-v3.logenc",FILE_WRITE);TEST_ASSERT_TRUE(f);
    const uint8_t b=3;TEST_ASSERT_EQUAL(1,f.write(&b,1));f.close();
    CatalogRow row;catalogInitializeRow(row);
    row.sizeBytes=1;TEST_ASSERT_TRUE(catalogSetText(row.canonicalPath,sizeof(row.canonicalPath),"car/log/p-v3.logenc"));
    TEST_ASSERT_TRUE(q.catalog().commitNew(row));
    CatalogRow pending;TEST_ASSERT_TRUE(q.loadNextPending(pending));

    // Park the row mid-markCommitted: state committed, rename not yet done.
    // It must not be offered for upload again, but selecting must not
    // tombstone it either: only begin() completes the rename.
    pending.wifiState=(uint8_t)CatalogWifiState::committed;++pending.revision;
    uint32_t index=0;memcpy(&index,pending.reserved,sizeof(index));
    TEST_ASSERT_TRUE(q.catalog().commit(index,pending));
    CatalogRow next;TEST_ASSERT_FALSE(q.loadNextPending(next));
    CatalogRow active;TEST_ASSERT_EQUAL(1,q.catalog().loadActive(&active,1));
    TEST_ASSERT_TRUE(SD.exists("/car/log/p-v3.logenc"));
}
void test_integrity_blocked_rows_are_not_pending(){
    ClosedFileWifiQueue q;TEST_ASSERT_TRUE(q.begin("/car"));
    CatalogRow row;catalogInitializeRow(row);row.sizeBytes=128;
    row.espNowState=(uint8_t)CatalogEspNowState::integrity_blocked;
    TEST_ASSERT_TRUE(q.catalog().commitNew(row));
    CatalogRow next;TEST_ASSERT_FALSE(q.loadNextPending(next));
}
int main(int,char**){UNITY_BEGIN();RUN_TEST(test_committed_row_awaiting_rename_is_not_pending_and_stays_active);RUN_TEST(test_integrity_blocked_rows_are_not_pending);RUN_TEST(test_selects_oldest_pending_rows);RUN_TEST(test_commit_renames_then_tombstones_the_catalogue_row);RUN_TEST(test_identity_conflict_stays_pending_but_does_not_block_later_files);RUN_TEST(test_begin_finishes_power_loss_after_done_rename_before_tombstone);return UNITY_END();}
