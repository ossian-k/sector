// Pure server-authoritative-skip helper for the /sync/session route (plan
// §8, Phase H). Answers "has an object covering this offered content range
// already been ingested?" entirely from upload_objects rows — never
// gps_logs, which is kept write-only on D1 (see the gps_logs note in
// d1/schema.sql).
//
// Split out of upload.js so the tiling/backstop logic can be unit tested
// without a Workers runtime (D1/R2/queues), like attribution.js.

// objectRows: candidate upload_objects rows for this device
//   ({ first_seq, last_seq, first_ts, last_ts, ingested_row_count }), already
//   narrowed by the caller's SQL WHERE to ingest_status = 'ingested' and
//   attributed_device_id = the offered file's source. requested: the file's
//   offered { firstSeq, lastSeq, firstTs, lastTs }.
//
// Two independent safety nets, both must pass:
//  1. Timestamp overlap per candidate row — the seq space resets every boot,
//     so two different boots can offer the same seq range; only rows whose
//     real-time span overlaps the requested span are eligible tiling
//     material. A row that matches on seq alone but not on time (a "boot
//     collision") is dropped from consideration entirely.
//  2. Seq-interval tiling with no gap — gateway relay objects rotate
//     independently of the car's own file boundaries, so one car file may
//     be tiled by several relay objects; a partial relay (a gap in the
//     middle) must not read as covered.
//  3. Row-count backstop — interval tiling alone only proves the *declared*
//     ranges touch with no gap between objects; it can't see a gap inside a
//     single object's declared range. Summing ingested_row_count over every
//     object that contributes to the tiling and requiring at least as many
//     rows as the requested range's length catches that case too. This can
//     under-count (cross-object INSERT OR IGNORE dedup means a row's
//     "ingested" count is only what that particular ingest newly inserted),
//     which only ever biases toward "not covered" — a safe direction, since
//     the cost of a wrongly-skipped upload is airtime, never data loss.
export function coversRange(objectRows, requested) {
  const { firstSeq, lastSeq, firstTs, lastTs } = requested || {};
  if (!Number.isFinite(firstSeq) || !Number.isFinite(lastSeq) || firstSeq > lastSeq) {
    return false;
  }

  const hasRequestedTs = firstTs != null && lastTs != null;

  const candidates = (objectRows || [])
    .filter((row) => {
      if (!Number.isFinite(row?.first_seq) || !Number.isFinite(row?.last_seq)) return false;
      if (row.last_seq < row.first_seq) return false;
      if (!hasRequestedTs || row.first_ts == null || row.last_ts == null) return true;
      return row.last_ts >= firstTs && row.first_ts <= lastTs;
    })
    .slice()
    .sort((a, b) => a.first_seq - b.first_seq);

  let coveredUpTo = firstSeq - 1;
  let rowCount = 0;
  for (const row of candidates) {
    if (row.first_seq > coveredUpTo + 1) {
      break; // gap before this object starts — tiling broken
    }
    if (row.last_seq > coveredUpTo) {
      rowCount += Number(row.ingested_row_count) || 0;
      coveredUpTo = row.last_seq;
    }
    if (coveredUpTo >= lastSeq) break;
  }

  if (coveredUpTo < lastSeq) return false;

  const requiredRows = lastSeq - firstSeq + 1;
  return rowCount >= requiredRows;
}
