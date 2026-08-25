// Hourly reconciliation of upload_objects (plan: reconcile dropped commits and
// lost ingest-queue handoffs). Upload is two independent steps — a direct R2
// PUT, then /sync/commit — and D1/Queues cannot share one transaction, so
// four distinct handoffs can silently strand a row:
//
//   1. dropped commit    — PUT succeeded, /sync/commit never landed
//   2. lost queue send   — committed in D1 but UPLOAD_INGEST_QUEUE.send() failed
//   3. expired lease     — processUpload's claim was taken, the Worker died mid-ingest
//   4. stranded transient — a transient ingest error exhausted Queues' own retries
//
// Split out of upload.js for the same reason skip.js and attribution.js were:
// this state machine is testable without a Workers runtime.

import { TERMINAL_INGEST_STATUSES, buildIngestMessage, verifyObjectSize, commitAndEnqueue } from "./upload.js";

const MAX_RECONCILE_ATTEMPTS = 5;
const LANE_LIMIT = 50;
const LANE1_PENDING_GRACE_MS = 5 * 60 * 1000;
const LANE2_QUEUED_STALE_MS = 15 * 60 * 1000;

// Uniform attempt accounting for all four lanes: bump reconcile_attempts,
// stamp last_attempt_at and error_text (every attempt, not just the last —
// otherwise a row can sit through four silent passes with "no error
// recorded anywhere", the exact gap this reconciler exists to close), and on
// cap exhaustion move the row to a terminal failed/permanent state. No lane
// hand-rolls its own counter update — that is exactly how the four lanes
// would drift apart.
//
// `reason` is the bare description of what's currently wrong (no "after N
// attempts" baked in) — that suffix is only true once exhaustion actually
// happens, and this function is what appends it, so a row read mid-flight
// (attempt 1 of 5) can't be misread as one that has already run out of
// retries.
//
// Callers MUST check `exhausted` before taking any further action (sending
// a queue message, resetting state) for this row on this pass. Exhaustion
// has to be decided before anything is dispatched — deciding it after (e.g.
// after the message is already sent) means a row can be declared
// permanently failed while a live ingest for it is in flight, which very
// likely resolves the row correctly and makes the terminal verdict wrong.
async function markAttempted(db, row, reason) {
  const now = new Date().toISOString();
  const attempts = (row.reconcile_attempts ?? 0) + 1;
  const exhausted = attempts >= MAX_RECONCILE_ATTEMPTS;
  const errorText = exhausted
    ? `reconcile: ${reason} after ${MAX_RECONCILE_ATTEMPTS} attempts`
    : `reconcile: ${reason} (attempt ${attempts}/${MAX_RECONCILE_ATTEMPTS})`;

  if (exhausted) {
    await db.prepare(
      `UPDATE upload_objects
          SET reconcile_attempts = ?, last_attempt_at = ?, error_text = ?,
              ingest_status = 'failed', failure_class = 'permanent'
        WHERE id = ?`
    ).bind(attempts, now, errorText, row.id).run();
  } else {
    await db.prepare(
      `UPDATE upload_objects
          SET reconcile_attempts = ?, last_attempt_at = ?, error_text = ?
        WHERE id = ?`
    ).bind(attempts, now, errorText, row.id).run();
  }

  return { exhausted };
}

function routeParams(row) {
  return { deviceId: row.device_id, sessionId: row.session_id, objectKey: row.object_key, path: row.path };
}

// Lane 1 — dropped commit. upload_state stays 'pending' forever if
// /sync/commit never lands. The 5-minute grace past the already-15-minute
// upload_expires_at avoids racing a commit that's still in flight.
async function reconcileDroppedCommits(env, db, nowIso, counters) {
  const cutoff = new Date(Date.parse(nowIso) - LANE1_PENDING_GRACE_MS).toISOString();
  const { results } = await db.prepare(
    `SELECT * FROM upload_objects
      WHERE upload_state = 'pending'
        AND upload_expires_at < ?
        AND reconcile_attempts < ?
      ORDER BY upload_expires_at ASC
      LIMIT ?`
  ).bind(cutoff, MAX_RECONCILE_ATTEMPTS, LANE_LIMIT).all();
  const rows = results ?? [];
  counters.scanned += rows.length;

  for (const row of rows) {
    if (TERMINAL_INGEST_STATUSES.has(row.ingest_status)) continue;

    const sizeOk = await verifyObjectSize(env, row.object_key, row.size_bytes);
    if (sizeOk) {
      await commitAndEnqueue(env, row, routeParams(row));
      counters.recovered++;
      continue;
    }

    const { exhausted } = await markAttempted(
      db, row, "object missing or size-mismatched in R2",
    );
    if (exhausted) counters.failed++;
  }
}

// Lane 2 — lost queue send. Both commit branches flip D1 to
// committed/queued before calling UPLOAD_INGEST_QUEUE.send(); if that send
// is lost, the row is no longer 'pending' and lane 1 will never see it.
async function reconcileLostQueueSend(env, db, nowIso, counters) {
  const cutoff = new Date(Date.parse(nowIso) - LANE2_QUEUED_STALE_MS).toISOString();
  const { results } = await db.prepare(
    `SELECT * FROM upload_objects
      WHERE upload_state = 'committed' AND ingest_status = 'queued'
        AND committed_at < ?
        AND reconcile_attempts < ?
      ORDER BY committed_at ASC
      LIMIT ?`
  ).bind(cutoff, MAX_RECONCILE_ATTEMPTS, LANE_LIMIT).all();
  const rows = results ?? [];
  counters.scanned += rows.length;

  for (const row of rows) {
    if (TERMINAL_INGEST_STATUSES.has(row.ingest_status)) continue;

    const { exhausted } = await markAttempted(db, row, "queue delivery not observed");
    if (exhausted) {
      counters.failed++;
      continue;
    }

    // Re-enqueue only — never re-commit or rewrite committed_at, the row is
    // already durably committed.
    await env.UPLOAD_INGEST_QUEUE.send(buildIngestMessage(row, routeParams(row)));
    counters.requeued++;
  }
}

// Lane 3 — expired processing lease. processUpload's conditional claim holds
// a 15-minute lease; a Worker crash after dequeue leaves ingest_status
// 'processing' with nothing behind it once that lease lapses.
async function reconcileExpiredLease(env, db, nowIso, counters) {
  const { results } = await db.prepare(
    `SELECT * FROM upload_objects
      WHERE ingest_status = 'processing'
        AND (processing_lease_expires_at IS NULL OR processing_lease_expires_at < ?)
        AND reconcile_attempts < ?
      ORDER BY processing_lease_expires_at ASC
      LIMIT ?`
  ).bind(nowIso, MAX_RECONCILE_ATTEMPTS, LANE_LIMIT).all();
  const rows = results ?? [];
  counters.scanned += rows.length;

  for (const row of rows) {
    if (TERMINAL_INGEST_STATUSES.has(row.ingest_status)) continue;

    const { exhausted } = await markAttempted(
      db, row, "processing lease expired without completing",
    );
    if (exhausted) {
      counters.failed++;
      continue;
    }

    await db.prepare(
      `UPDATE upload_objects
          SET ingest_status = 'queued', processing_lease_expires_at = NULL
        WHERE id = ?`
    ).bind(row.id).run();

    await env.UPLOAD_INGEST_QUEUE.send(buildIngestMessage(row, routeParams(row)));
    counters.requeued++;
  }
}

// Lane 4 — stranded transient failure. A transient error that exhausts
// Queues' own retries lands here identically to a dropped commit. Permanent
// failures (and rows written before failure_class existed, i.e. NULL) are
// never touched.
async function reconcileStrandedTransient(env, db, nowIso, counters) {
  const { results } = await db.prepare(
    `SELECT * FROM upload_objects
      WHERE ingest_status = 'failed' AND failure_class = 'transient'
        AND reconcile_attempts < ?
      ORDER BY last_attempt_at ASC
      LIMIT ?`
  ).bind(MAX_RECONCILE_ATTEMPTS, LANE_LIMIT).all();
  const rows = results ?? [];
  counters.scanned += rows.length;

  for (const row of rows) {
    if (TERMINAL_INGEST_STATUSES.has(row.ingest_status)) continue;

    const { exhausted } = await markAttempted(
      db, row, "transient failure not resolved",
    );
    if (exhausted) {
      counters.failed++;
      continue;
    }

    await db.prepare(
      `UPDATE upload_objects
          SET ingest_status = 'queued', failure_class = NULL
        WHERE id = ?`
    ).bind(row.id).run();

    await env.UPLOAD_INGEST_QUEUE.send(buildIngestMessage(row, routeParams(row)));
    counters.requeued++;
  }
}

export async function runReconciliation(env, { now = Date.now() } = {}) {
  const db = env.DB;
  const nowIso = new Date(now).toISOString();
  const counters = { scanned: 0, recovered: 0, requeued: 0, failed: 0 };

  try {
    await reconcileDroppedCommits(env, db, nowIso, counters);
    await reconcileLostQueueSend(env, db, nowIso, counters);
    await reconcileExpiredLease(env, db, nowIso, counters);
    await reconcileStrandedTransient(env, db, nowIso, counters);

    await db.prepare(
      `UPDATE reconciler_state
          SET last_run_at = ?, last_success_at = ?, last_error = NULL,
              scanned = ?, recovered = ?, requeued = ?, failed = ?
        WHERE id = 1`
    ).bind(nowIso, nowIso, counters.scanned, counters.recovered, counters.requeued, counters.failed).run();

    console.log(
      `reconciler run: scanned=${counters.scanned} recovered=${counters.recovered} ` +
      `requeued=${counters.requeued} failed=${counters.failed}`
    );
    return counters;
  } catch (err) {
    console.error("reconciler run failed:", err.message || err);
    // If the D1 write itself is what failed (this catch's likeliest cause),
    // let that secondary error stay a log line rather than replace the
    // original err — matches sync.js's failWave.
    try {
      await db.prepare(
        `UPDATE reconciler_state
            SET last_run_at = ?, last_error = ?,
                scanned = ?, recovered = ?, requeued = ?, failed = ?
          WHERE id = 1`
      ).bind(nowIso, String(err.message || err), counters.scanned, counters.recovered, counters.requeued, counters.failed).run();
    } catch (writeErr) {
      console.error("reconciler_state failure write also failed:", writeErr.message || writeErr);
    }
    throw err;
  }
}
