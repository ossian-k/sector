// Multi-boot completion coverage for the closed-file integrity sweep.
//
// BENCH_TEST_CHECKLIST.md's 2026-08-14 session proved the sweep *resumes*
// after an interruption but never watched one *finish*: the fault-injection
// checkpoint waits up to 4s, which is longer than the sweep's own ~1.9s
// per-boot budget, so an instrumented build crawls at roughly one row per
// boot whether or not anyone interrupts it. Watching a realistic multi-row
// sweep reach EOF that way would have meant dozens of manual reboots.
//
// Off the bench that constraint disappears. The budget is a plain parameter
// and the host clock is manual, so stubs/SD.h's _mock_sd_read_cost_ms buys
// deterministic budget exhaustion — which is exactly why that knob exists
// (see its comment: without it a deadline-governed loop never sees its
// deadline expire). These tests drive the sweep across as many simulated
// boots as it needs and assert the properties completion is actually made
// of: monotonic progress, EOF, a cleared checkpoint, a discharged trigger,
// and valid rows still serviceable the whole way through.
//
// What genuinely still needs a bench is whether 1.9s is enough per boot on
// real media, especially at the 1/0.4 MHz rungs. That is a timing question,
// not a logic one.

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

// Enough rows that no single budgeted boot can walk them all, while staying
// under _mock_set_dir's 32-entry listing cap.
static const int kFileCount = 12;
// The row phase gets budgetMs - 500, so this leaves a handful of milliseconds
// per boot against a per-row cost of a few charged reads.
static const unsigned long kBudgetMs = 505;
// Hard stop, so a sweep that stops making progress fails loudly instead of
// spinning forever.
static const int kMaxBoots = 60;

static char gNames[kFileCount][40];
static const char *gNamePtrs[kFileCount];

static ProvisioningState makeProvisioning() {
    ProvisioningState provisioning;
    provisioning.activeDeviceId = "car";
    provisioning.aesKeyHex = "00112233445566778899aabbccddeeff";
    return provisioning;
}

static String pathFor(int i) { return String("/car/log/") + gNames[i]; }

// One sealed file plus the catalogue row that correctly describes it, so the
// row phase has real work to do and should conclude "no mismatch".
static void seedFileAndRow(ClosedFileCatalogStore &store, int i) {
    File file = SD.open(pathFor(i), FILE_WRITE);
    TEST_ASSERT_TRUE(file);
    uint8_t bytes[64];
    for (size_t b = 0; b < sizeof(bytes); ++b) bytes[b] = (uint8_t)((b * 7u + (unsigned)i) & 0xFFu);
    TEST_ASSERT_EQUAL(sizeof(bytes), file.write(bytes, sizeof(bytes)));
    file.close();

    uint32_t size = 0, crc = 0;
    TEST_ASSERT_TRUE(getClosedFileSize(pathFor(i), size));
    TEST_ASSERT_TRUE(computeClosedFileCrc(pathFor(i), crc));

    CatalogRow row;
    catalogInitializeRow(row);
    row.bootId = (uint32_t)(i + 1);
    row.firstSeq = 1;
    row.sizeBytes = size;
    row.crc32 = crc;
    const String relative = String("car/log/") + gNames[i];
    TEST_ASSERT_TRUE(catalogSetText(row.canonicalPath, sizeof(row.canonicalPath), relative.c_str()));
    TEST_ASSERT_TRUE(catalogSetText(row.source, sizeof(row.source), "car"));
    TEST_ASSERT_TRUE(store.commitNew(row));
}

static void seedCatalogue(int count) {
    ClosedFileCatalogStore store;
    TEST_ASSERT_TRUE(store.begin(getClosedFileCatalogRoot()));
    for (int i = 0; i < count; ++i) seedFileAndRow(store, i);
    _mock_set_dir("/car/log", gNamePtrs, count);
}

// Counts rows the sweep has flagged as unreadable/mismatched.
static int blockedRowCount() {
    ClosedFileCatalogStore store;
    TEST_ASSERT_TRUE(store.begin(getClosedFileCatalogRoot()));
    CatalogRow rows[kFileCount + 4];
    const int active = store.loadActive(rows, kFileCount + 4);
    int blocked = 0;
    for (int i = 0; i < active; ++i) {
        if (rows[i].espNowState == (uint8_t)CatalogEspNowState::integrity_blocked) ++blocked;
    }
    return blocked;
}

static int activeRowCount() {
    ClosedFileCatalogStore store;
    TEST_ASSERT_TRUE(store.begin(getClosedFileCatalogRoot()));
    CatalogRow rows[kFileCount + 4];
    return store.loadActive(rows, kFileCount + 4);
}

void setUp() {
    SD.reset();
    _prefs_clear();
    _mock_millis_val = 0;
    gIntegrityCatalogRoot = "";
    configureStoragePaths("car");
    for (int i = 0; i < kFileCount; ++i) {
        snprintf(gNames[i], sizeof(gNames[i]), "2026-08-14-%02d-b%08d-v3.logenc", i, i + 1);
        gNamePtrs[i] = gNames[i];
    }
}
void tearDown() { _mock_sd_read_cost_ms = 0; }

// ── Multi-boot completion ────────────────────────────────────────────────

void test_sweep_spanning_many_boots_eventually_reaches_completion() {
    seedCatalogue(kFileCount);
    ProvisioningState provisioning = makeProvisioning();
    provisioning.integritySweepDue = true;
    _mock_sd_read_cost_ms = 1;  // make the budget bite

    int boots = 0;
    int deferredBoots = 0;
    uint32_t previousOffset = 0;
    bool complete = false;
    while (boots < kMaxBoots && !complete) {
        ++boots;
        complete = runClosedFileIntegritySweep(provisioning, kBudgetMs);
        if (complete) break;
        ++deferredBoots;
        const uint32_t offset = getClosedFileSweepOffset(provisioning);
        // Progress is the whole safety property: a resumable walk that reset
        // its cursor, or failed to advance it, would repeat forever and never
        // discharge the trigger. Offset returns to zero once the row phase
        // reaches EOF and the orphan walk takes over, which is progress too.
        if (offset != 0) TEST_ASSERT_TRUE(offset > previousOffset);
        previousOffset = offset;
        // A deferred sweep must keep announcing itself.
        TEST_ASSERT_TRUE(provisioning.integritySweepDue);
    }

    TEST_ASSERT_TRUE(complete);
    // The point of the exercise: it genuinely could not finish in one boot.
    // Measured at 6 deferred boots for 12 rows (~2 rows/boot). Asserting
    // "more than one" rather than the exact figure keeps this from breaking
    // on per-row cost changes, while still failing loudly if the budget stops
    // being honoured and the whole walk collapses into a single boot.
    TEST_ASSERT_TRUE(deferredBoots >= 2);
    // Completion discharges the trigger and clears the cursor.
    TEST_ASSERT_FALSE(provisioning.integritySweepDue);
    TEST_ASSERT_EQUAL_UINT32(0, getClosedFileSweepOffset(provisioning));
    ClosedFileSweepCheckpoint checkpoint;
    TEST_ASSERT_TRUE(loadClosedFileSweepCheckpoint(provisioning, checkpoint));
    TEST_ASSERT_EQUAL_UINT8((uint8_t)ClosedFileSweepReason::none, (uint8_t)checkpoint.reason);
    // Healthy files must survive the walk untouched: every row still active,
    // none of them blocked.
    TEST_ASSERT_EQUAL(kFileCount, activeRowCount());
    TEST_ASSERT_EQUAL(0, blockedRowCount());
}

void test_completed_sweep_stays_completed_on_the_next_boot() {
    seedCatalogue(kFileCount);
    ProvisioningState provisioning = makeProvisioning();
    provisioning.integritySweepDue = true;
    _mock_sd_read_cost_ms = 1;

    int boots = 0;
    while (boots < kMaxBoots && !runClosedFileIntegritySweep(provisioning, kBudgetMs)) ++boots;
    TEST_ASSERT_TRUE(boots < kMaxBoots);

    // A fresh generous boot after completion must not re-open the sweep.
    _mock_sd_read_cost_ms = 0;
    TEST_ASSERT_TRUE(runClosedFileIntegritySweep(provisioning, CLOSED_FILE_INTEGRITY_SWEEP_BUDGET_MS));
    TEST_ASSERT_FALSE(provisioning.integritySweepDue);
    TEST_ASSERT_EQUAL(kFileCount, activeRowCount());
    TEST_ASSERT_EQUAL(0, blockedRowCount());
}

void test_valid_rows_stay_selectable_throughout_a_multi_boot_sweep() {
    // The plan requires valid catalogue rows to keep syncing during a
    // multi-boot repair — a sweep that quarantined the whole catalogue while
    // it worked would stall uploads for as many boots as the walk takes.
    seedCatalogue(kFileCount);
    ProvisioningState provisioning = makeProvisioning();
    provisioning.integritySweepDue = true;
    _mock_sd_read_cost_ms = 1;

    int boots = 0;
    bool complete = false;
    while (boots < kMaxBoots && !complete) {
        ++boots;
        complete = runClosedFileIntegritySweep(provisioning, kBudgetMs);
        ClosedFileCatalogStore store;
        TEST_ASSERT_TRUE(store.begin(getClosedFileCatalogRoot()));
        CatalogRow oldest;
        TEST_ASSERT_TRUE(store.loadOldestPending(ClosedFileCatalogStore::PendingRoute::wifi, oldest));
        // Selection order must stay stable mid-sweep, not drift as rows are
        // revisited.
        TEST_ASSERT_EQUAL_UINT32(1, oldest.bootId);
    }
    TEST_ASSERT_TRUE(complete);
}

// ── Orphans that cannot be validated ─────────────────────────────────────

void test_unreadable_orphan_is_blocked_durably_without_wedging_the_sweep() {
    // A sealed v3 name with no readable content behind it. The plan wants it
    // visible as integrity_blocked rather than silently skipped, and above
    // all it must not stop the sweep from ever completing.
    ClosedFileCatalogStore store;
    TEST_ASSERT_TRUE(store.begin(getClosedFileCatalogRoot()));
    for (int i = 0; i < 3; ++i) seedFileAndRow(store, i);
    // Fourth entry appears in the listing but has no file behind it.
    _mock_set_dir("/car/log", gNamePtrs, 4);

    ProvisioningState provisioning = makeProvisioning();
    provisioning.integritySweepDue = true;

    int boots = 0;
    bool complete = false;
    while (boots < kMaxBoots && !complete) {
        ++boots;
        complete = runClosedFileIntegritySweep(provisioning, CLOSED_FILE_INTEGRITY_SWEEP_BUDGET_MS);
    }
    TEST_ASSERT_TRUE(complete);
    TEST_ASSERT_FALSE(provisioning.integritySweepDue);

    // The orphan is now represented, and marked as unusable for relay.
    ClosedFileCatalogStore after;
    TEST_ASSERT_TRUE(after.begin(getClosedFileCatalogRoot()));
    TEST_ASSERT_TRUE(after.hasActiveCanonicalPath((String("car/log/") + gNames[3]).c_str()));
    TEST_ASSERT_EQUAL(1, blockedRowCount());
}

// ── Directory entries the walk must never treat as orphans ───────────────

void test_sweep_completes_while_ignoring_done_and_unsupported_entries() {
    ClosedFileCatalogStore store;
    TEST_ASSERT_TRUE(store.begin(getClosedFileCatalogRoot()));
    seedFileAndRow(store, 0);

    // Committed archives and foreign artifacts share the directory. Neither
    // is a sealed v3 candidate, so neither may become a row — and crucially
    // neither may consume the walk's ordinal cursor.
    const char *entries[] = {
        gNames[0],
        "2026-08-14-09-b00000009-v3.logenc.done",
        "2026-08-14-08-b00000008-v2.logenc",
        "notes.txt",
    };
    _mock_set_dir("/car/log", entries, 4);

    ProvisioningState provisioning = makeProvisioning();
    provisioning.integritySweepDue = true;
    TEST_ASSERT_TRUE(runClosedFileIntegritySweep(provisioning, CLOSED_FILE_INTEGRITY_SWEEP_BUDGET_MS));
    TEST_ASSERT_FALSE(provisioning.integritySweepDue);
    // Only the one genuine sealed file has a row.
    TEST_ASSERT_EQUAL(1, activeRowCount());
    TEST_ASSERT_EQUAL(0, blockedRowCount());
}

int main(int, char **) {
    UNITY_BEGIN();
    RUN_TEST(test_sweep_spanning_many_boots_eventually_reaches_completion);
    RUN_TEST(test_completed_sweep_stays_completed_on_the_next_boot);
    RUN_TEST(test_valid_rows_stay_selectable_throughout_a_multi_boot_sweep);
    RUN_TEST(test_unreadable_orphan_is_blocked_durably_without_wedging_the_sweep);
    RUN_TEST(test_sweep_completes_while_ignoring_done_and_unsupported_entries);
    return UNITY_END();
}
