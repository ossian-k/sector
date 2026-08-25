import { test, describe } from "node:test";
import assert from "node:assert/strict";
import { runReconciliation } from "../reconcile.js";
import { freshDb } from "./helpers/d1.js";

function minutesAgoIso(minutes) {
  return new Date(Date.now() - minutes * 60 * 1000).toISOString();
}

function minutesFromNowIso(minutes) {
  return new Date(Date.now() + minutes * 60 * 1000).toISOString();
}

function fakeR2(sizesByKey) {
  return {
    async head(key) {
      const size = sizesByKey[key];
      if (size === undefined) return null;
      return { size };
    },
  };
}

function fakeQueue() {
  const sent = [];
  return { sent, async send(msg) { sent.push(msg); } };
}

let uniqueCounter = 0;

// Insert directly against the real schema (rather than through
// handleSyncSession) so each lane's precondition can be set up exactly,
// independent of the other three.
function insertRow(db, overrides = {}) {
  uniqueCounter += 1;
  const row = {
    device_id: `car-${uniqueCounter}`,
    mac: "AA",
    path: `/car-${uniqueCounter}/log/file-${uniqueCounter}.logenc`,
    file_type: "log",
    size_bytes: 100,
    mtime_epoch: 0,
    session_id: `sess-${uniqueCounter}`,
    object_key: `obj-${uniqueCounter}`,
    upload_token: `tok-${uniqueCounter}`,
    upload_expires_at: null,
    upload_state: "pending",
    ingest_status: "pending",
    committed_at: null,
    source_device_id: null,
    content_key_device_id: null,
    file_id: null,
    processing_lease_expires_at: null,
    failure_class: null,
    reconcile_attempts: 0,
    ...overrides,
  };

  db.sqlite.prepare(`
    INSERT INTO upload_objects
      (device_id, mac, path, file_type, size_bytes, mtime_epoch, session_id,
       object_key, upload_token, upload_expires_at, upload_state, ingest_status,
       committed_at, source_device_id, content_key_device_id, file_id,
       processing_lease_expires_at, failure_class, reconcile_attempts)
    VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
  `).run(
    row.device_id, row.mac, row.path, row.file_type, row.size_bytes, row.mtime_epoch,
    row.session_id, row.object_key, row.upload_token, row.upload_expires_at,
    row.upload_state, row.ingest_status, row.committed_at, row.source_device_id,
    row.content_key_device_id, row.file_id, row.processing_lease_expires_at,
    row.failure_class, row.reconcile_attempts,
  );

  return getRowByObjectKey(db, row.object_key);
}

function getRowByObjectKey(db, objectKey) {
  return db.sqlite.prepare(`SELECT * FROM upload_objects WHERE object_key = ?`).get(objectKey);
}

function getRowById(db, id) {
  return db.sqlite.prepare(`SELECT * FROM upload_objects WHERE id = ?`).get(id);
}

describe("reconcile.js lanes", () => {
  test("lane 1: expired pending row with matching R2 object recovers to committed/queued", async () => {
    const db = freshDb();
    const row = insertRow(db, {
      upload_state: "pending", ingest_status: "pending",
      upload_expires_at: minutesAgoIso(30), size_bytes: 100, object_key: "obj-lane1-ok",
    });
    const env = { DB: db, RAW_UPLOADS: fakeR2({ "obj-lane1-ok": 100 }), UPLOAD_INGEST_QUEUE: fakeQueue() };

    const counters = await runReconciliation(env);

    assert.equal(counters.recovered, 1);
    const updated = getRowById(db, row.id);
    assert.equal(updated.upload_state, "committed");
    assert.equal(updated.ingest_status, "queued");
    assert.equal(env.UPLOAD_INGEST_QUEUE.sent.length, 1);
    assert.deepEqual(env.UPLOAD_INGEST_QUEUE.sent[0], {
      deviceId: row.device_id,
      sessionId: row.session_id,
      objectKey: "obj-lane1-ok",
      path: row.path,
      fileType: row.file_type,
      mac: row.mac,
      sourceDeviceId: null,
      contentKeyDeviceId: null,
      fileId: null,
    });
  });

  test("lane 1: miss climbs reconcile_attempts and terminates at failed/permanent, never enqueued", async () => {
    const db = freshDb();
    const row = insertRow(db, {
      upload_state: "pending", ingest_status: "pending",
      upload_expires_at: minutesAgoIso(30), size_bytes: 100, object_key: "obj-lane1-miss",
    });
    const env = { DB: db, RAW_UPLOADS: fakeR2({}), UPLOAD_INGEST_QUEUE: fakeQueue() };

    for (let i = 1; i <= 5; i++) {
      await runReconciliation(env);
      const updated = getRowById(db, row.id);
      assert.equal(updated.reconcile_attempts, i);
      // error_text is written on every attempt, not just the terminal one —
      // the whole point of this reconciler is that nothing sits silent.
      assert.match(updated.error_text, /object missing or size-mismatched/);
      if (i < 5) {
        assert.equal(updated.upload_state, "pending");
        assert.equal(updated.ingest_status, "pending");
        // Must not read as exhausted before it actually is — a row on
        // attempt 1 of 5 has four retries left, not zero.
        assert.match(updated.error_text, new RegExp(`\\(attempt ${i}/5\\)`));
        assert.doesNotMatch(updated.error_text, /after 5 attempts/);
      } else {
        assert.equal(updated.ingest_status, "failed");
        assert.equal(updated.failure_class, "permanent");
      }
    }
    assert.equal(env.UPLOAD_INGEST_QUEUE.sent.length, 0);
  });

  test("lane 2: stale queued row re-enqueued once, committed_at not rewritten", async () => {
    const db = freshDb();
    const committedAt = minutesAgoIso(30);
    const row = insertRow(db, {
      upload_state: "committed", ingest_status: "queued", committed_at: committedAt,
      object_key: "obj-lane2",
    });
    const env = { DB: db, RAW_UPLOADS: fakeR2({}), UPLOAD_INGEST_QUEUE: fakeQueue() };

    const counters = await runReconciliation(env);

    assert.equal(counters.requeued, 1);
    assert.equal(env.UPLOAD_INGEST_QUEUE.sent.length, 1);
    assert.equal(env.UPLOAD_INGEST_QUEUE.sent[0].objectKey, "obj-lane2");
    const updated = getRowById(db, row.id);
    assert.equal(updated.committed_at, committedAt);
    assert.equal(updated.reconcile_attempts, 1);
    assert.match(updated.error_text, /queue delivery not observed \(attempt 1\/5\)/);
  });

  test("lane 3: expired lease re-enqueued and reset to queued; live lease untouched", async () => {
    const db = freshDb();
    const expired = insertRow(db, {
      ingest_status: "processing", processing_lease_expires_at: minutesAgoIso(30),
      object_key: "obj-lane3-expired",
    });
    const live = insertRow(db, {
      ingest_status: "processing", processing_lease_expires_at: minutesFromNowIso(10),
      object_key: "obj-lane3-live",
    });
    const env = { DB: db, RAW_UPLOADS: fakeR2({}), UPLOAD_INGEST_QUEUE: fakeQueue() };

    await runReconciliation(env);

    const updatedExpired = getRowById(db, expired.id);
    assert.equal(updatedExpired.ingest_status, "queued");
    assert.equal(updatedExpired.processing_lease_expires_at, null);
    assert.equal(updatedExpired.reconcile_attempts, 1);
    assert.match(updatedExpired.error_text, /processing lease expired without completing \(attempt 1\/5\)/);

    const updatedLive = getRowById(db, live.id);
    assert.equal(updatedLive.ingest_status, "processing");
    assert.equal(updatedLive.reconcile_attempts, 0);

    const sentKeys = env.UPLOAD_INGEST_QUEUE.sent.map((m) => m.objectKey);
    assert.deepEqual(sentKeys, ["obj-lane3-expired"]);
  });

  test("lane 4: transient revived and enqueued; permanent and NULL failure_class ignored", async () => {
    const db = freshDb();
    const transient = insertRow(db, {
      ingest_status: "failed", failure_class: "transient", object_key: "obj-lane4-transient",
    });
    const permanent = insertRow(db, {
      ingest_status: "failed", failure_class: "permanent", object_key: "obj-lane4-permanent",
    });
    const unset = insertRow(db, {
      ingest_status: "failed", failure_class: null, object_key: "obj-lane4-null",
    });
    const env = { DB: db, RAW_UPLOADS: fakeR2({}), UPLOAD_INGEST_QUEUE: fakeQueue() };

    await runReconciliation(env);

    const updatedTransient = getRowById(db, transient.id);
    assert.equal(updatedTransient.ingest_status, "queued");
    assert.equal(updatedTransient.failure_class, null);
    assert.equal(updatedTransient.reconcile_attempts, 1);
    assert.match(updatedTransient.error_text, /transient failure not resolved \(attempt 1\/5\)/);

    const updatedPermanent = getRowById(db, permanent.id);
    assert.equal(updatedPermanent.ingest_status, "failed");
    assert.equal(updatedPermanent.reconcile_attempts, 0);

    const updatedUnset = getRowById(db, unset.id);
    assert.equal(updatedUnset.ingest_status, "failed");
    assert.equal(updatedUnset.reconcile_attempts, 0);

    const sentKeys = env.UPLOAD_INGEST_QUEUE.sent.map((m) => m.objectKey);
    assert.deepEqual(sentKeys, ["obj-lane4-transient"]);
  });

  test("terminal exclusion: an ingested Phase-H skip row (committed, no R2 object) is never enqueued", async () => {
    const db = freshDb();
    const row = insertRow(db, {
      upload_state: "committed", ingest_status: "ingested",
      upload_expires_at: minutesAgoIso(30), committed_at: minutesAgoIso(30),
      object_key: "obj-terminal", size_bytes: 100,
    });
    const env = { DB: db, RAW_UPLOADS: fakeR2({}), UPLOAD_INGEST_QUEUE: fakeQueue() };

    const counters = await runReconciliation(env);

    assert.equal(env.UPLOAD_INGEST_QUEUE.sent.length, 0);
    assert.equal(counters.recovered, 0);
    assert.equal(counters.requeued, 0);
    const updated = getRowById(db, row.id);
    assert.equal(updated.ingest_status, "ingested");
    assert.equal(updated.reconcile_attempts, 0);
  });

  test("boundedness: 120 eligible pending rows -> exactly 50 handled, oldest-first", async () => {
    const db = freshDb();
    const r2Sizes = {};
    for (let i = 0; i < 120; i++) {
      const objectKey = `obj-bound-${String(i).padStart(3, "0")}`;
      r2Sizes[objectKey] = 100;
      // Larger i -> earlier (more negative) expiry -> "older" row.
      const expiresAt = new Date(Date.now() - 30 * 60 * 1000 - i * 1000).toISOString();
      insertRow(db, {
        upload_state: "pending", ingest_status: "pending",
        upload_expires_at: expiresAt, size_bytes: 100, object_key: objectKey,
      });
    }
    const env = { DB: db, RAW_UPLOADS: fakeR2(r2Sizes), UPLOAD_INGEST_QUEUE: fakeQueue() };

    const counters = await runReconciliation(env);

    assert.equal(counters.recovered, 50);
    assert.equal(env.UPLOAD_INGEST_QUEUE.sent.length, 50);

    const committedKeys = db.sqlite.prepare(
      `SELECT object_key FROM upload_objects WHERE upload_state = 'committed' ORDER BY object_key`
    ).all().map((r) => r.object_key);
    const expectedKeys = [];
    for (let i = 70; i <= 119; i++) expectedKeys.push(`obj-bound-${String(i).padStart(3, "0")}`);
    assert.deepEqual(committedKeys, expectedKeys);

    const pendingCount = db.sqlite.prepare(
      `SELECT COUNT(*) AS c FROM upload_objects WHERE upload_state = 'pending'`
    ).get().c;
    assert.equal(pendingCount, 70);
  });

  test("lane 3 and lane 4 queries use idx_upload_objects_ingest_status, not a full scan", () => {
    const db = freshDb();

    const lane3Plan = db.sqlite.prepare(
      `EXPLAIN QUERY PLAN
       SELECT * FROM upload_objects
        WHERE ingest_status = 'processing'
          AND (processing_lease_expires_at IS NULL OR processing_lease_expires_at < ?)
          AND reconcile_attempts < ?
        ORDER BY processing_lease_expires_at ASC
        LIMIT ?`
    ).all("2026-01-01T00:00:00.000Z", 5, 50).map((r) => r.detail).join(" | ");
    assert.match(lane3Plan, /SEARCH upload_objects USING INDEX idx_upload_objects_ingest_status/);

    const lane4Plan = db.sqlite.prepare(
      `EXPLAIN QUERY PLAN
       SELECT * FROM upload_objects
        WHERE ingest_status = 'failed' AND failure_class = 'transient'
          AND reconcile_attempts < ?
        ORDER BY last_attempt_at ASC
        LIMIT ?`
    ).all(5, 50).map((r) => r.detail).join(" | ");
    assert.match(lane4Plan, /SEARCH upload_objects USING INDEX idx_upload_objects_ingest_status/);
  });

  test("reconciler_state records run counters and last_success_at", async () => {
    const db = freshDb();
    insertRow(db, {
      upload_state: "pending", ingest_status: "pending",
      upload_expires_at: minutesAgoIso(30), size_bytes: 100, object_key: "obj-state",
    });
    const env = { DB: db, RAW_UPLOADS: fakeR2({ "obj-state": 100 }), UPLOAD_INGEST_QUEUE: fakeQueue() };

    await runReconciliation(env);

    const state = db.sqlite.prepare(`SELECT * FROM reconciler_state WHERE id = 1`).get();
    assert.equal(state.recovered, 1);
    assert.ok(state.last_success_at);
    assert.equal(state.last_error, null);
  });
});

describe("reconcile.js uniform attempt accounting", () => {
  // Table-driven across all four lanes: each must bump reconcile_attempts by
  // exactly one per run and terminate at failed/permanent on the 5th attempt,
  // with no lane re-enqueueing past the cap. This is the test that stops the
  // four lanes drifting apart (see reconcile.js's markAttempted).
  const scenarios = [
    {
      name: "lane 1 (dropped commit, R2 miss)",
      insert: (db) => insertRow(db, {
        upload_state: "pending", ingest_status: "pending",
        upload_expires_at: minutesAgoIso(30), size_bytes: 100, object_key: "obj-uni-1",
      }),
      reset: null,
      terminalError: "reconcile: object missing or size-mismatched in R2 after 5 attempts",
    },
    {
      name: "lane 2 (lost queue send)",
      insert: (db) => insertRow(db, {
        upload_state: "committed", ingest_status: "queued", committed_at: minutesAgoIso(30),
        object_key: "obj-uni-2",
      }),
      reset: null,
      terminalError: "reconcile: queue delivery not observed after 5 attempts",
    },
    {
      name: "lane 3 (expired processing lease)",
      insert: (db) => insertRow(db, {
        ingest_status: "processing", processing_lease_expires_at: minutesAgoIso(30),
        object_key: "obj-uni-3",
      }),
      reset: (db, id) => db.sqlite.prepare(
        `UPDATE upload_objects SET ingest_status = 'processing', processing_lease_expires_at = ? WHERE id = ?`
      ).run(minutesAgoIso(30), id),
      terminalError: "reconcile: processing lease expired without completing after 5 attempts",
    },
    {
      name: "lane 4 (stranded transient failure)",
      insert: (db) => insertRow(db, {
        ingest_status: "failed", failure_class: "transient", object_key: "obj-uni-4",
      }),
      reset: (db, id) => db.sqlite.prepare(
        `UPDATE upload_objects SET ingest_status = 'failed', failure_class = 'transient' WHERE id = ?`
      ).run(id),
      terminalError: "reconcile: transient failure not resolved after 5 attempts",
    },
  ];

  for (const scenario of scenarios) {
    test(scenario.name, async () => {
      const db = freshDb();
      const row = scenario.insert(db);
      const env = { DB: db, RAW_UPLOADS: fakeR2({}), UPLOAD_INGEST_QUEUE: fakeQueue() };

      for (let attempt = 1; attempt <= 5; attempt++) {
        const sentBefore = env.UPLOAD_INGEST_QUEUE.sent.length;
        await runReconciliation(env);
        const sentDuringThisRun = env.UPLOAD_INGEST_QUEUE.sent.length - sentBefore;
        const updated = getRowById(db, row.id);
        assert.equal(updated.reconcile_attempts, attempt, `attempt ${attempt}`);
        assert.ok(updated.error_text, `attempt ${attempt} must record a reason`);
        if (attempt < 5) {
          assert.notEqual(updated.failure_class, "permanent");
          // A row read mid-flight must not look like one that has already
          // run out of retries — that's the exact misreading this guards.
          assert.doesNotMatch(
            updated.error_text, /after 5 attempts/,
            `attempt ${attempt} must not claim exhaustion early`,
          );
          assert.match(updated.error_text, new RegExp(`\\(attempt ${attempt}/5\\)`));
          if (scenario.reset) scenario.reset(db, row.id);
        } else {
          // The run that trips the cap must declare the row terminal WITHOUT
          // dispatching a message for it — sending and then declaring
          // permanent failure in the same pass means a live ingest could be
          // in flight for a row already marked un-revivable.
          assert.equal(sentDuringThisRun, 0, "capping run must not enqueue");
          assert.equal(updated.ingest_status, "failed");
          assert.equal(updated.failure_class, "permanent");
          assert.equal(updated.error_text, scenario.terminalError);
        }
      }

      const before = getRowById(db, row.id);
      const sentBeforeExtraRun = env.UPLOAD_INGEST_QUEUE.sent.length;
      await runReconciliation(env);
      const after = getRowById(db, row.id);
      assert.equal(after.reconcile_attempts, before.reconcile_attempts, "no attempts past the cap");
      assert.equal(env.UPLOAD_INGEST_QUEUE.sent.length, sentBeforeExtraRun, "no send past the cap");
    });
  }
});
