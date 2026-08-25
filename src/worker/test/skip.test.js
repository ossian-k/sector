import { test, describe } from "node:test";
import assert from "node:assert/strict";
import { coversRange } from "../skip.js";

const TS_A = "2026-03-18T14:00:00.000Z";
const TS_B = "2026-03-18T14:05:00.000Z";
const TS_C = "2026-03-18T14:10:00.000Z";
const TS_OTHER_BOOT = "2026-04-01T09:00:00.000Z";

describe("coversRange", () => {
  test("full tiling by a single object covers the requested range", () => {
    const covered = coversRange(
      [{ first_seq: 1, last_seq: 100, first_ts: TS_A, last_ts: TS_C, ingested_row_count: 100 }],
      { firstSeq: 1, lastSeq: 100, firstTs: TS_A, lastTs: TS_C },
    );
    assert.equal(covered, true);
  });

  test("single-object exact match covers", () => {
    const covered = coversRange(
      [{ first_seq: 50, last_seq: 75, first_ts: TS_A, last_ts: TS_B, ingested_row_count: 26 }],
      { firstSeq: 50, lastSeq: 75, firstTs: TS_A, lastTs: TS_B },
    );
    assert.equal(covered, true);
  });

  test("multiple boundary-misaligned objects tile the full range", () => {
    // Gateway relay rotates independently of the car's own file boundaries,
    // so one car file's range can be covered by several relay objects whose
    // own boundaries don't line up with it.
    const covered = coversRange(
      [
        { first_seq: 1, last_seq: 40, first_ts: TS_A, last_ts: TS_A, ingested_row_count: 40 },
        { first_seq: 41, last_seq: 70, first_ts: TS_A, last_ts: TS_B, ingested_row_count: 30 },
        { first_seq: 71, last_seq: 100, first_ts: TS_B, last_ts: TS_C, ingested_row_count: 30 },
      ],
      { firstSeq: 10, lastSeq: 90, firstTs: TS_A, lastTs: TS_C },
    );
    assert.equal(covered, true);
  });

  test("a gap in the tiling is not covered", () => {
    const covered = coversRange(
      [
        { first_seq: 1, last_seq: 40, first_ts: TS_A, last_ts: TS_A, ingested_row_count: 40 },
        // gap: 41-49 never ingested
        { first_seq: 50, last_seq: 100, first_ts: TS_B, last_ts: TS_C, ingested_row_count: 51 },
      ],
      { firstSeq: 1, lastSeq: 100, firstTs: TS_A, lastTs: TS_C },
    );
    assert.equal(covered, false);
  });

  test("boot collision — same seq range, disjoint timestamps — is not covered", () => {
    // Seq resets every boot, so a different boot's ingested object can
    // claim the exact same [first_seq, last_seq] purely by coincidence.
    // Only a row whose real-time span overlaps the requested span may tile.
    const covered = coversRange(
      [{ first_seq: 1, last_seq: 100, first_ts: TS_OTHER_BOOT, last_ts: TS_OTHER_BOOT, ingested_row_count: 100 }],
      { firstSeq: 1, lastSeq: 100, firstTs: TS_A, lastTs: TS_C },
    );
    assert.equal(covered, false);
  });

  test("no coverage rows is not covered", () => {
    const covered = coversRange([], { firstSeq: 1, lastSeq: 100, firstTs: TS_A, lastTs: TS_C });
    assert.equal(covered, false);
  });

  test("row-count backstop rejects a tiling whose ingested rows undercount the range", () => {
    // Seq range is fully tiled with no gap, but cross-object dedup means
    // the summed ingested_row_count falls short of the range length — treat
    // as not covered rather than risk skipping a file that isn't fully in.
    const covered = coversRange(
      [{ first_seq: 1, last_seq: 100, first_ts: TS_A, last_ts: TS_C, ingested_row_count: 40 }],
      { firstSeq: 1, lastSeq: 100, firstTs: TS_A, lastTs: TS_C },
    );
    assert.equal(covered, false);
  });

  test("invalid requested range is not covered", () => {
    assert.equal(
      coversRange([{ first_seq: 1, last_seq: 100, first_ts: TS_A, last_ts: TS_C, ingested_row_count: 100 }],
        { firstSeq: 100, lastSeq: 1, firstTs: TS_A, lastTs: TS_C }),
      false,
    );
  });
});
