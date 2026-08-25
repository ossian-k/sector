// Native coverage for the SD qualification ladder and the bounded restart
// budget that recovers a wedged card.
//
// BENCH_TEST_CHECKLIST.md's "Fault injection" section asks for the ladder to
// be walked at 20/10/4/1/0.4 MHz on real media. The rungs themselves need a
// bench, but everything the checklist actually wanted recorded — which rung
// gets selected, that qualification latency is measured, and that a card
// which mounts but cannot be written falls back to read-only rather than
// being reported as healthy — is decision logic, and decision logic belongs
// here where all five rungs run on every commit instead of once a year on a
// bench. The mock card can behave differently at different clocks (see
// stubs/SD.h's _mock_sd_*_max_hz), which is what makes a ladder testable at
// all.

#include <Arduino.h>
#include <SD.h>
#include <SPI.h>

unsigned long _mock_millis_val = 0;
SDClass SD;

#include "config.h"
#include "gps.h"
#include "accel.h"
#include "storage.cpp"

#include <unity.h>

static const uint32_t k20MHz = 20000000;
static const uint32_t k10MHz = 10000000;
static const uint32_t k4MHz  = 4000000;
static const uint32_t k1MHz  = 1000000;
static const uint32_t k400kHz = 400000;

void setUp() {
    SD.reset();
    _mock_millis_val = 0;
    sdRecoveryResetBudget();
}
void tearDown() {}

// ── The ladder itself ────────────────────────────────────────────────────

void test_ladder_runs_every_rung_fastest_first_at_the_default_cap() {
    uint32_t rungs[kSdClockLadderMax] = {};
    TEST_ASSERT_EQUAL(5, sdClockLadder(k20MHz, rungs, kSdClockLadderMax));
    TEST_ASSERT_EQUAL_UINT32(k20MHz, rungs[0]);
    TEST_ASSERT_EQUAL_UINT32(k10MHz, rungs[1]);
    TEST_ASSERT_EQUAL_UINT32(k4MHz, rungs[2]);
    TEST_ASSERT_EQUAL_UINT32(k1MHz, rungs[3]);
    TEST_ASSERT_EQUAL_UINT32(k400kHz, rungs[4]);
}

void test_ladder_deduplicates_a_cap_that_lands_on_a_lower_rung() {
    // The cap is also the top rung, so a 10 MHz cap would otherwise mount
    // 10 MHz twice — wasting a whole qualification probe on a rung already
    // known to have failed.
    uint32_t rungs[kSdClockLadderMax] = {};
    TEST_ASSERT_EQUAL(4, sdClockLadder(k10MHz, rungs, kSdClockLadderMax));
    TEST_ASSERT_EQUAL_UINT32(k10MHz, rungs[0]);
    TEST_ASSERT_EQUAL_UINT32(k4MHz, rungs[1]);
    TEST_ASSERT_EQUAL_UINT32(k1MHz, rungs[2]);
    TEST_ASSERT_EQUAL_UINT32(k400kHz, rungs[3]);
}

void test_ladder_never_attempts_a_rung_above_the_cap() {
    uint32_t rungs[kSdClockLadderMax] = {};
    TEST_ASSERT_EQUAL(2, sdClockLadder(k1MHz, rungs, kSdClockLadderMax));
    TEST_ASSERT_EQUAL_UINT32(k1MHz, rungs[0]);
    TEST_ASSERT_EQUAL_UINT32(k400kHz, rungs[1]);
}

void test_ladder_keeps_a_raised_cap_as_its_own_top_rung() {
    // config.h documents raising SD_MAX_CLOCK_HZ as safe to try, which only
    // holds if the raised value is actually attempted before the fixed rungs.
    uint32_t rungs[kSdClockLadderMax] = {};
    TEST_ASSERT_EQUAL(5, sdClockLadder(25000000, rungs, kSdClockLadderMax));
    TEST_ASSERT_EQUAL_UINT32(25000000, rungs[0]);
    TEST_ASSERT_EQUAL_UINT32(k10MHz, rungs[1]);
}

void test_ladder_at_the_slowest_rung_yields_only_that_rung() {
    uint32_t rungs[kSdClockLadderMax] = {};
    TEST_ASSERT_EQUAL(1, sdClockLadder(k400kHz, rungs, kSdClockLadderMax));
    TEST_ASSERT_EQUAL_UINT32(k400kHz, rungs[0]);
}

// ── Rung selection through initSD ────────────────────────────────────────

void test_init_sd_selects_the_fastest_rung_the_card_can_mount() {
    _mock_sd_mount_max_hz = k4MHz;
    TEST_ASSERT_TRUE(initSD());
    TEST_ASSERT_TRUE(getSdInitStatus().writable());
    TEST_ASSERT_EQUAL_UINT32(k4MHz, getSdInitStatus().selectedClockHz);
    // Descended rather than jumping: both faster rungs were genuinely tried.
    TEST_ASSERT_EQUAL(3, _mock_sd_begin_attempt_count);
    TEST_ASSERT_EQUAL_UINT32(k20MHz, _mock_sd_begin_attempts[0]);
    TEST_ASSERT_EQUAL_UINT32(k10MHz, _mock_sd_begin_attempts[1]);
    TEST_ASSERT_EQUAL_UINT32(k4MHz, _mock_sd_begin_attempts[2]);
}

void test_init_sd_descends_past_a_rung_that_mounts_but_fails_readback_crc() {
    // The interesting marginal card: it mounts happily at every rung and
    // accepts writes, but reads back the wrong bytes until the clock drops.
    // Only the qualification CRC catches this, which is precisely why
    // mounting successfully is not treated as qualifying.
    _mock_sd_readback_max_hz = k1MHz;
    TEST_ASSERT_TRUE(initSD());
    TEST_ASSERT_TRUE(getSdInitStatus().writable());
    TEST_ASSERT_EQUAL_UINT32(k1MHz, getSdInitStatus().selectedClockHz);
}

void test_init_sd_reports_read_only_when_every_write_probe_fails() {
    // A locked or full card. The plan requires this to be reported separately
    // from "card unavailable" and to keep the readable mount for diagnostics.
    _mock_sd_write_max_hz = 0;
    TEST_ASSERT_TRUE(initSD());
    TEST_ASSERT_TRUE(getSdInitStatus().mounted());
    TEST_ASSERT_FALSE(getSdInitStatus().writable());
    TEST_ASSERT_EQUAL(SdAccessMode::read_only, getSdInitStatus().mode);
    // Retained at the first rung that mounted, not the slowest one tried.
    TEST_ASSERT_EQUAL_UINT32(k20MHz, getSdInitStatus().selectedClockHz);
    TEST_ASSERT_EQUAL_STRING("qualification write", getSdInitStatus().failureReason.c_str());
}

void test_init_sd_reports_unavailable_when_no_rung_mounts() {
    _mock_sd_mount_max_hz = 0;
    TEST_ASSERT_FALSE(initSD());
    TEST_ASSERT_FALSE(getSdInitStatus().mounted());
    TEST_ASSERT_EQUAL_STRING("mount", getSdInitStatus().failureReason.c_str());
}

void test_init_sd_records_qualification_latency() {
    // The checklist asks for qualification latency to be recorded per rung.
    // The probe reads its 16 KiB back in 512-byte chunks, so charging 1 ms a
    // read pins both that the figure is measured and how big the probe is.
    _mock_sd_read_cost_ms = 1;
    TEST_ASSERT_TRUE(initSD());
    TEST_ASSERT_EQUAL_UINT32(32, getSdInitStatus().qualificationLatencyMs);
}

// ── Bounded restart budget ───────────────────────────────────────────────

void test_recovery_budget_allows_exactly_the_configured_restarts() {
    for (int i = 0; i < SD_RECOVERY_REBOOT_LIMIT; ++i) {
        TEST_ASSERT_TRUE(sdRecoveryConsumeRebootBudget());
    }
    TEST_ASSERT_EQUAL_UINT8(SD_RECOVERY_REBOOT_LIMIT, sdRecoveryRebootsUsed());
    // Past the allowance a dead card must stop restarting rather than loop.
    TEST_ASSERT_FALSE(sdRecoveryConsumeRebootBudget());
    TEST_ASSERT_FALSE(sdRecoveryConsumeRebootBudget());
    TEST_ASSERT_EQUAL_UINT8(SD_RECOVERY_REBOOT_LIMIT, sdRecoveryRebootsUsed());
}

void test_recovery_budget_is_restored_only_by_an_explicit_reset() {
    TEST_ASSERT_TRUE(sdRecoveryConsumeRebootBudget());
    TEST_ASSERT_EQUAL_UINT8(1, sdRecoveryRebootsUsed());
    // A successful mount must not restore it — only a complete
    // seal-and-register cycle does, or a card that qualifies at boot and then
    // faults under load would restart forever.
    TEST_ASSERT_TRUE(initSD());
    TEST_ASSERT_EQUAL_UINT8(1, sdRecoveryRebootsUsed());
    sdRecoveryResetBudget();
    TEST_ASSERT_EQUAL_UINT8(0, sdRecoveryRebootsUsed());
}

int main(int, char **) {
    UNITY_BEGIN();
    RUN_TEST(test_ladder_runs_every_rung_fastest_first_at_the_default_cap);
    RUN_TEST(test_ladder_deduplicates_a_cap_that_lands_on_a_lower_rung);
    RUN_TEST(test_ladder_never_attempts_a_rung_above_the_cap);
    RUN_TEST(test_ladder_keeps_a_raised_cap_as_its_own_top_rung);
    RUN_TEST(test_ladder_at_the_slowest_rung_yields_only_that_rung);
    RUN_TEST(test_init_sd_selects_the_fastest_rung_the_card_can_mount);
    RUN_TEST(test_init_sd_descends_past_a_rung_that_mounts_but_fails_readback_crc);
    RUN_TEST(test_init_sd_reports_read_only_when_every_write_probe_fails);
    RUN_TEST(test_init_sd_reports_unavailable_when_no_rung_mounts);
    RUN_TEST(test_init_sd_records_qualification_latency);
    RUN_TEST(test_recovery_budget_allows_exactly_the_configured_restarts);
    RUN_TEST(test_recovery_budget_is_restored_only_by_an_explicit_reset);
    return UNITY_END();
}
