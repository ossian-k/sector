#include <Arduino.h>
#include <SD.h>
#include <unity.h>
unsigned long _mock_millis_val = 0;
SDClass SD;
#include "closed_file_catalog.cpp"
#include "closed_file_catalog_store.cpp"
void setUp(){SD.reset();} void tearDown(){}
void test_catalog_store_commits_wal_then_selects_latest_active_rows() {
    ClosedFileCatalogStore store; TEST_ASSERT_TRUE(store.begin("/car"));
    CatalogRow row; catalogInitializeRow(row); row.revision=1; row.fileId[0]=1;
    TEST_ASSERT_TRUE(store.commit(4,row));
    row.revision=2; row.fileId[0]=2; TEST_ASSERT_TRUE(store.commit(4,row));
    CatalogRow latest; TEST_ASSERT_TRUE(store.loadLatest(4,latest)); TEST_ASSERT_EQUAL_UINT32(2,latest.revision);
    CatalogRow selected[2]; TEST_ASSERT_EQUAL(1,store.loadActive(selected,2)); TEST_ASSERT_EQUAL_UINT8(2,selected[0].fileId[0]);
    File wal=SD.open(store.walPath(0),FILE_READ); TEST_ASSERT_TRUE(wal); TEST_ASSERT_EQUAL_UINT32(1024,wal.size());
}

void test_catalog_store_allocates_indices_persistently() {
    ClosedFileCatalogStore first; TEST_ASSERT_TRUE(first.begin("/car"));
    CatalogRow row; catalogInitializeRow(row); row.revision=1; TEST_ASSERT_TRUE(first.commitNew(row));
    ClosedFileCatalogStore afterBoot; TEST_ASSERT_TRUE(afterBoot.begin("/car"));
    row.revision=2; row.fileId[0]=8; TEST_ASSERT_TRUE(afterBoot.commitNew(row));
    CatalogRow selected[3]; TEST_ASSERT_EQUAL(2,afterBoot.loadActive(selected,3));
}

void test_catalog_store_replays_a_durable_wal_when_row_append_was_lost() {
    ClosedFileCatalogStore first; TEST_ASSERT_TRUE(first.begin("/car"));
    CatalogRow row; catalogInitializeRow(row); row.revision=7; row.fileId[0]=0x55;
    TEST_ASSERT_TRUE(first.commit(3,row));
    // Model a reset after the final WAL CRC but before the catalogue append.
    TEST_ASSERT_TRUE(SD.remove(first.catalogPath().c_str()));
    ClosedFileCatalogStore recovered; TEST_ASSERT_TRUE(recovered.begin("/car"));
    CatalogRow restored; TEST_ASSERT_TRUE(recovered.loadLatest(3,restored));
    TEST_ASSERT_EQUAL_UINT32(7,restored.revision);
    TEST_ASSERT_EQUAL_UINT8(0x55,restored.fileId[0]);
}
void test_catalog_store_reuses_fixed_wal_slots_and_latest_survives_table_loss() {
    ClosedFileCatalogStore store; TEST_ASSERT_TRUE(store.begin("/car"));
    CatalogRow row; catalogInitializeRow(row);
    for (uint32_t revision = 1; revision <= 4; ++revision) {
        row.revision = revision;
        row.fileId[0] = static_cast<uint8_t>(revision);
        TEST_ASSERT_TRUE(store.commit(0, row));
    }
    File wal0 = SD.open(store.walPath(0), FILE_READ);
    File wal1 = SD.open(store.walPath(1), FILE_READ);
    TEST_ASSERT_TRUE(wal0); TEST_ASSERT_TRUE(wal1);
    TEST_ASSERT_EQUAL_UINT32(1024, wal0.size());
    TEST_ASSERT_EQUAL_UINT32(1024, wal1.size());
    wal0.close(); wal1.close();

    // Reset after the newest WAL commit but before/without its table sector:
    // the newest of the two fixed slots must reconstruct revision four.
    TEST_ASSERT_TRUE(SD.remove(store.catalogPath().c_str()));
    ClosedFileCatalogStore recovered; TEST_ASSERT_TRUE(recovered.begin("/car"));
    CatalogRow latest;
    TEST_ASSERT_TRUE(recovered.loadLatest(0, latest));
    TEST_ASSERT_EQUAL_UINT32(4, latest.revision);
    TEST_ASSERT_EQUAL_UINT8(4, latest.fileId[0]);
}
void test_catalog_store_flags_corrupt_row_for_integrity_sweep() {
    ClosedFileCatalogStore first; TEST_ASSERT_TRUE(first.begin("/car"));
    CatalogRow row; catalogInitializeRow(row); TEST_ASSERT_TRUE(first.commitNew(row));
    File table = SD.open(first.catalogPath(), FILE_WRITE); TEST_ASSERT_TRUE(table);
    const uint8_t corrupt = 0xA5; TEST_ASSERT_EQUAL(1, table.write(&corrupt, 1)); table.close();
    ClosedFileCatalogStore afterBoot; TEST_ASSERT_TRUE(afterBoot.begin("/car"));
    TEST_ASSERT_TRUE(afterBoot.integritySweepRequired());
    // The durable WAL is newer than the damaged table sector and repairs it.
    CatalogRow active[1]; TEST_ASSERT_EQUAL(1, afterBoot.loadActive(active, 1));
}

void test_catalog_store_excludes_a_corrupt_row_when_no_committed_wal_can_repair_it() {
    ClosedFileCatalogStore first; TEST_ASSERT_TRUE(first.begin("/car"));
    CatalogRow row; catalogInitializeRow(row); TEST_ASSERT_TRUE(first.commitNew(row));
    TEST_ASSERT_TRUE(SD.remove(first.walPath(0).c_str()) || !SD.exists(first.walPath(0).c_str()));
    TEST_ASSERT_TRUE(SD.remove(first.walPath(1).c_str()) || !SD.exists(first.walPath(1).c_str()));
    File table = SD.open(first.catalogPath(), FILE_WRITE); TEST_ASSERT_TRUE(table);
    const uint8_t corrupt = 0xA5; TEST_ASSERT_EQUAL(1, table.write(&corrupt, 1)); table.close();
    ClosedFileCatalogStore afterBoot; TEST_ASSERT_TRUE(afterBoot.begin("/car"));
    TEST_ASSERT_TRUE(afterBoot.integritySweepRequired());
    CatalogRow active[1]; TEST_ASSERT_EQUAL(0, afterBoot.loadActive(active, 1));
}

void test_streaming_pending_selector_reaches_rows_beyond_sixty_four() {
    ClosedFileCatalogStore store; TEST_ASSERT_TRUE(store.begin("/car"));
    for (uint32_t i = 0; i < 70; ++i) {
        CatalogRow row; catalogInitializeRow(row); row.bootId = i + 1;
        row.sizeBytes = 128;  // selectors withhold zero-length rows
        if (i < 64) row.espNowState = static_cast<uint8_t>(CatalogEspNowState::gateway_stored);
        TEST_ASSERT_TRUE(store.commitNew(row));
    }
    CatalogRow selected = {};
    TEST_ASSERT_TRUE(store.loadOldestPending(ClosedFileCatalogStore::PendingRoute::esp_now, selected));
    TEST_ASSERT_EQUAL_UINT32(65, selected.bootId);
}
void test_wifi_selector_withholds_integrity_blocked_but_not_relay_blocked() {
    // integrity_blocked means the boot sweep independently recomputed the CRC
    // and the on-SD bytes no longer match the catalogued size/crc32. Uploading
    // those bytes would publish them under stale metadata, so the Wi-Fi
    // selector must withhold them exactly as the ESP-NOW selector does.
    // relay_blocked is a route-specific delivery-proof failure and must stay
    // ESP-NOW-only: those bytes are still believed good and Wi-Fi is the only
    // remaining way off the device.
    ClosedFileCatalogStore store; TEST_ASSERT_TRUE(store.begin("/car"));
    const CatalogEspNowState states[3] = {
        CatalogEspNowState::pending,
        CatalogEspNowState::integrity_blocked,
        CatalogEspNowState::relay_blocked,
    };
    for (uint32_t i = 0; i < 3; ++i) {
        CatalogRow row; catalogInitializeRow(row);
        row.bootId = i + 1;
        row.sizeBytes = 128;  // selectors withhold zero-length rows
        row.wifiState = static_cast<uint8_t>(CatalogWifiState::pending);
        row.espNowState = static_cast<uint8_t>(states[i]);
        TEST_ASSERT_TRUE(store.commitNew(row));
    }
    CatalogRow first = {};
    TEST_ASSERT_TRUE(store.loadOldestPending(ClosedFileCatalogStore::PendingRoute::wifi, first));
    TEST_ASSERT_EQUAL_UINT32(1, first.bootId);
    CatalogRow second = {};
    TEST_ASSERT_TRUE(store.loadOldestPending(ClosedFileCatalogStore::PendingRoute::wifi, second, &first));
    TEST_ASSERT_EQUAL_UINT32(3, second.bootId);
    CatalogRow third = {};
    TEST_ASSERT_FALSE(store.loadOldestPending(ClosedFileCatalogStore::PendingRoute::wifi, third, &second));

    // The ESP-NOW selector is unchanged: it requires espNowState == pending,
    // so both blocked values were already excluded there.
    CatalogRow relay = {};
    TEST_ASSERT_TRUE(store.loadOldestPending(ClosedFileCatalogStore::PendingRoute::esp_now, relay));
    TEST_ASSERT_EQUAL_UINT32(1, relay.bootId);
    CatalogRow relayNext = {};
    TEST_ASSERT_FALSE(store.loadOldestPending(ClosedFileCatalogStore::PendingRoute::esp_now, relayNext, &relay));
}
void test_zero_length_rows_are_withheld_from_both_routes() {
    // Nothing in a zero-length log to deliver, and no route can ever retire
    // the row by delivering it: the Worker drops offers with a falsy
    // size_bytes before assigning an upload, so the car would re-offer it
    // every boot for ever. Withhold it from both selectors instead.
    ClosedFileCatalogStore store; TEST_ASSERT_TRUE(store.begin("/car"));
    CatalogRow empty; catalogInitializeRow(empty);
    empty.bootId = 1; empty.sizeBytes = 0;
    TEST_ASSERT_TRUE(store.commitNew(empty));
    CatalogRow real; catalogInitializeRow(real);
    real.bootId = 2; real.sizeBytes = 128;
    TEST_ASSERT_TRUE(store.commitNew(real));

    CatalogRow selected = {};
    TEST_ASSERT_TRUE(store.loadOldestPending(ClosedFileCatalogStore::PendingRoute::wifi, selected));
    TEST_ASSERT_EQUAL_UINT32(2, selected.bootId);
    CatalogRow next = {};
    TEST_ASSERT_FALSE(store.loadOldestPending(ClosedFileCatalogStore::PendingRoute::wifi, next, &selected));

    CatalogRow relay = {};
    TEST_ASSERT_TRUE(store.loadOldestPending(ClosedFileCatalogStore::PendingRoute::esp_now, relay));
    TEST_ASSERT_EQUAL_UINT32(2, relay.bootId);
}
void test_scan_cost_counts_every_slot_including_tombstones() {
    // The claim the compaction threshold rests on: the pending walk is a
    // min-search with no early exit, so its cost is O(total row slots) and is
    // *not* reduced by rows being tombstoned or ineligible. Only compaction
    // shrinks it. If this ever becomes O(pending), the threshold argument in
    // TODO.md needs redoing.
    ClosedFileCatalogStore store; TEST_ASSERT_TRUE(store.begin("/car"));
    for (uint32_t i = 0; i < 10; ++i) {
        CatalogRow row; catalogInitializeRow(row);
        row.bootId = i + 1; row.sizeBytes = 128;
        TEST_ASSERT_TRUE(store.commitNew(row));
    }
    CatalogRow selected = {};
    TEST_ASSERT_TRUE(store.loadOldestPending(ClosedFileCatalogStore::PendingRoute::wifi, selected));
    TEST_ASSERT_EQUAL_UINT32(10, store.lastScanRows());

    // Tombstone all but one. The walk still reads every slot.
    for (uint32_t i = 0; i < 9; ++i) {
        CatalogRow row;
        TEST_ASSERT_TRUE(store.loadLatest(i, row));
        row.active = 0; ++row.revision;
        TEST_ASSERT_TRUE(store.commit(i, row));
    }
    TEST_ASSERT_TRUE(store.loadOldestPending(ClosedFileCatalogStore::PendingRoute::wifi, selected));
    TEST_ASSERT_EQUAL_UINT32(10, store.lastScanRows());
    TEST_ASSERT_EQUAL_UINT32(10, selected.bootId);
}
void test_blocked_row_count_is_reportable_and_ignores_tombstones() {
    // A blocked file is withheld from every route and never tombstoned, so
    // this count is the only routine signal an operator gets at boot.
    ClosedFileCatalogStore store; TEST_ASSERT_TRUE(store.begin("/car"));
    CatalogRow blocked; catalogInitializeRow(blocked);
    blocked.espNowState = static_cast<uint8_t>(CatalogEspNowState::integrity_blocked);
    TEST_ASSERT_TRUE(store.commit(0, blocked));
    CatalogRow alsoBlocked; catalogInitializeRow(alsoBlocked);
    alsoBlocked.espNowState = static_cast<uint8_t>(CatalogEspNowState::integrity_blocked);
    TEST_ASSERT_TRUE(store.commit(1, alsoBlocked));
    TEST_ASSERT_EQUAL(2, store.countActiveEspNowState(CatalogEspNowState::integrity_blocked));

    alsoBlocked.active = 0; ++alsoBlocked.revision;
    TEST_ASSERT_TRUE(store.commit(1, alsoBlocked));
    TEST_ASSERT_EQUAL(1, store.countActiveEspNowState(CatalogEspNowState::integrity_blocked));
    TEST_ASSERT_EQUAL(0, store.countActiveEspNowState(CatalogEspNowState::relay_blocked));
}
void test_catalog_store_finds_only_latest_active_canonical_path() {
    ClosedFileCatalogStore store; TEST_ASSERT_TRUE(store.begin("/car"));
    CatalogRow row; catalogInitializeRow(row); TEST_ASSERT_TRUE(catalogSetText(row.canonicalPath, sizeof(row.canonicalPath), "car/log/a-v3.logenc"));
    TEST_ASSERT_TRUE(store.commit(4, row));
    TEST_ASSERT_TRUE(store.hasActiveCanonicalPath("car/log/a-v3.logenc"));
    row.active = 0; row.revision = 1; TEST_ASSERT_TRUE(store.commit(4, row));
    TEST_ASSERT_FALSE(store.hasActiveCanonicalPath("car/log/a-v3.logenc"));
}
// Compaction is what bounds loadOldestPending's walk, and that walk has no
// internal deadline -- so the threshold is a loop-timing guarantee, not a
// storage one. Pin it from both sides so it can't drift back up unnoticed.
static void seedTombstones(ClosedFileCatalogStore &store, uint32_t count) {
    CatalogRow row;
    for (uint32_t i = 0; i < count; ++i) {
        catalogInitializeRow(row);
        row.sizeBytes = 128;
        TEST_ASSERT_TRUE(store.commit(i, row));
    }
    for (uint32_t i = 0; i < count; ++i) {
        TEST_ASSERT_TRUE(store.loadLatest(i, row));
        row.active = 0;
        ++row.revision;
        TEST_ASSERT_TRUE(store.commit(i, row));
    }
}
void test_compaction_fires_at_the_tombstone_threshold() {
    ClosedFileCatalogStore store; TEST_ASSERT_TRUE(store.begin("/car"));
    seedTombstones(store, 64);
    const String original = store.catalogPath();
    TEST_ASSERT_TRUE(store.compactIfNeeded());
    TEST_ASSERT_TRUE(original != store.catalogPath());
}
void test_compaction_holds_off_below_the_tombstone_threshold() {
    ClosedFileCatalogStore store; TEST_ASSERT_TRUE(store.begin("/car"));
    seedTombstones(store, 63);
    const String original = store.catalogPath();
    TEST_ASSERT_TRUE(store.compactIfNeeded());
    TEST_ASSERT_TRUE(original == store.catalogPath());
}
void test_catalogue_compaction_publishes_an_alternate_generation() {
    ClosedFileCatalogStore store; TEST_ASSERT_TRUE(store.begin("/car"));
    CatalogRow row;
    for (uint32_t i = 0; i < 257; ++i) {
        catalogInitializeRow(row);
        row.fileId[0] = i == 256 ? 0xA5 : static_cast<uint8_t>(i);
        TEST_ASSERT_TRUE(store.commit(i, row));
    }
    for (uint32_t i = 0; i < 256; ++i) {
        TEST_ASSERT_TRUE(store.loadLatest(i, row));
        row.active = 0;
        ++row.revision;
        TEST_ASSERT_TRUE(store.commit(i, row));
    }
    const String original = store.catalogPath();
    TEST_ASSERT_TRUE(store.compactIfNeeded());
    TEST_ASSERT_TRUE(original != store.catalogPath());
    ClosedFileCatalogStore afterBoot; TEST_ASSERT_TRUE(afterBoot.begin("/car"));
    TEST_ASSERT_EQUAL_STRING(store.catalogPath().c_str(), afterBoot.catalogPath().c_str());
    CatalogRow selected[2]; TEST_ASSERT_EQUAL(1, afterBoot.loadActive(selected, 2));
    TEST_ASSERT_EQUAL_UINT8(0xA5, selected[0].fileId[0]);
    catalogInitializeRow(row); row.fileId[0] = 0x5A;
    TEST_ASSERT_TRUE(afterBoot.commitNew(row));
    TEST_ASSERT_EQUAL(2, afterBoot.loadActive(selected, 2));
}
int main(int,char**){UNITY_BEGIN();RUN_TEST(test_catalog_store_commits_wal_then_selects_latest_active_rows);RUN_TEST(test_catalog_store_allocates_indices_persistently);RUN_TEST(test_catalog_store_replays_a_durable_wal_when_row_append_was_lost);RUN_TEST(test_catalog_store_reuses_fixed_wal_slots_and_latest_survives_table_loss);RUN_TEST(test_catalog_store_flags_corrupt_row_for_integrity_sweep);RUN_TEST(test_catalog_store_excludes_a_corrupt_row_when_no_committed_wal_can_repair_it);RUN_TEST(test_streaming_pending_selector_reaches_rows_beyond_sixty_four);RUN_TEST(test_wifi_selector_withholds_integrity_blocked_but_not_relay_blocked);RUN_TEST(test_zero_length_rows_are_withheld_from_both_routes);RUN_TEST(test_scan_cost_counts_every_slot_including_tombstones);RUN_TEST(test_blocked_row_count_is_reportable_and_ignores_tombstones);RUN_TEST(test_catalog_store_finds_only_latest_active_canonical_path);RUN_TEST(test_compaction_fires_at_the_tombstone_threshold);RUN_TEST(test_compaction_holds_off_below_the_tombstone_threshold);RUN_TEST(test_catalogue_compaction_publishes_an_alternate_generation);return UNITY_END();}
