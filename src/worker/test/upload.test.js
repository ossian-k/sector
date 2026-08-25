import { test, describe } from "node:test";
import assert from "node:assert/strict";
import { handleSyncCommit, handleUploadQueue } from "../upload.js";
import { freshDb } from "./helpers/d1.js";

// Hand-rolled fakes matching how upload.js actually calls env.DB / env.RAW_UPLOADS /
// env.UPLOAD_INGEST_QUEUE — see handleSyncCommit in ../upload.js.

function makeDb({ tokenRow = { upload_token: "tok1" }, rows = {} } = {}) {
  const updates = [];
  return {
    updates,
    prepare(sql) {
      return {
        bind(...args) {
          return {
            async first() {
              if (sql.includes("SELECT upload_token")) {
                return tokenRow;
              }
              if (sql.includes("SELECT file_type, mac, source_device_id")) {
                const objectKey = args[2];
                return rows[objectKey] ?? null;
              }
              return null;
            },
            async run() {
              if (sql.includes("UPDATE upload_objects")) {
                updates.push({ deviceId: args[1], sessionId: args[2], objectKey: args[3] });
              }
              return {};
            },
          };
        },
      };
    },
  };
}

function makeR2(sizesByKey) {
  return {
    async head(key) {
      const size = sizesByKey[key];
      if (size === undefined) return null;
      return { size };
    },
  };
}

function makeQueue() {
  const sent = [];
  return {
    sent,
    async send(msg) {
      sent.push(msg);
    },
  };
}

function baseBody(overrides = {}) {
  return {
    device_id: "device-1",
    session_id: "sess-1",
    commit_token: "tok1",
    ...overrides,
  };
}

function makeRequest(body) {
  return { json: async () => body };
}

describe("handleSyncCommit", () => {
  test("v2 mixed batch: only the matching file commits, D1 and queue fire only for it", async () => {
    const db = makeDb({
      rows: {
        "obj-a": { file_type: "log", mac: "AA", source_device_id: null },
        "obj-b": { file_type: "log", mac: "AA", source_device_id: null },
      },
    });
    const r2 = makeR2({ "obj-a": 100 });
    const queue = makeQueue();
    const env = { DB: db, RAW_UPLOADS: r2, UPLOAD_INGEST_QUEUE: queue };

    const response = await handleSyncCommit(
      makeRequest(
        baseBody({
          protocol: 2,
          files: [
            { path: "/device-1/log/a.logenc", object_key: "obj-a", size_bytes: 100 },
            { path: "/device-1/log/b.logenc", object_key: "obj-b", size_bytes: 200 },
          ],
        }),
      ),
      env,
    );

    assert.equal(response.status, 200);
    const payload = await response.json();
    assert.equal(payload.committed, 1);
    assert.deepEqual(payload.results, [
      { path: "/device-1/log/a.logenc", status: "committed" },
      { path: "/device-1/log/b.logenc", status: "error", error: "size_mismatch" },
    ]);
    assert.equal(db.updates.length, 1);
    assert.equal(db.updates[0].objectKey, "obj-a");
    assert.equal(queue.sent.length, 1);
    assert.equal(queue.sent[0].objectKey, "obj-a");
  });

  test("v2 unknown object_key (no D1 row) reports unknown_object, not committed", async () => {
    const db = makeDb({ rows: {} });
    const r2 = makeR2({ "obj-x": 50 });
    const queue = makeQueue();
    const env = { DB: db, RAW_UPLOADS: r2, UPLOAD_INGEST_QUEUE: queue };

    const response = await handleSyncCommit(
      makeRequest(
        baseBody({
          protocol: 2,
          files: [{ path: "/device-1/log/x.logenc", object_key: "obj-x", size_bytes: 50 }],
        }),
      ),
      env,
    );

    assert.equal(response.status, 200);
    const payload = await response.json();
    assert.equal(payload.committed, 0);
    assert.deepEqual(payload.results, [
      { path: "/device-1/log/x.logenc", status: "error", error: "unknown_object" },
    ]);
    assert.equal(db.updates.length, 0);
    assert.equal(queue.sent.length, 0);
  });

  test("v2 malformed file entry (missing object_key) still receives a result", async () => {
    const db = makeDb();
    const r2 = makeR2({});
    const queue = makeQueue();
    const env = { DB: db, RAW_UPLOADS: r2, UPLOAD_INGEST_QUEUE: queue };

    const response = await handleSyncCommit(
      makeRequest(
        baseBody({
          protocol: 2,
          files: [{ path: "/device-1/log/y.logenc", size_bytes: 50 }],
        }),
      ),
      env,
    );

    assert.equal(response.status, 200);
    const payload = await response.json();
    assert.equal(payload.committed, 0);
    assert.deepEqual(payload.results, [
      { path: "/device-1/log/y.logenc", status: "error", error: "bad_request" },
    ]);
  });

  test("v2 all-succeed: committed equals file count, every result is committed", async () => {
    const db = makeDb({
      rows: {
        "obj-a": { file_type: "log", mac: "AA", source_device_id: null },
        "obj-b": { file_type: "log", mac: "AA", source_device_id: null },
      },
    });
    const r2 = makeR2({ "obj-a": 100, "obj-b": 200 });
    const queue = makeQueue();
    const env = { DB: db, RAW_UPLOADS: r2, UPLOAD_INGEST_QUEUE: queue };

    const response = await handleSyncCommit(
      makeRequest(
        baseBody({
          protocol: 2,
          files: [
            { path: "/device-1/log/a.logenc", object_key: "obj-a", size_bytes: 100 },
            { path: "/device-1/log/b.logenc", object_key: "obj-b", size_bytes: 200 },
          ],
        }),
      ),
      env,
    );

    assert.equal(response.status, 200);
    const payload = await response.json();
    assert.equal(payload.committed, 2);
    assert.ok(payload.results.every((r) => r.status === "committed"));
    assert.equal(db.updates.length, 2);
    assert.equal(queue.sent.length, 2);
  });

  test("v2 retry of an already committed object is acknowledged without another queue message", async () => {
    const db = makeDb({
      rows: {
        "obj-a": { file_type: "log", mac: "AA", source_device_id: null, upload_state: "committed" },
      },
    });
    const queue = makeQueue();
    const env = { DB: db, RAW_UPLOADS: makeR2({}), UPLOAD_INGEST_QUEUE: queue };

    const response = await handleSyncCommit(
      makeRequest(baseBody({
        protocol: 2,
        files: [{ path: "/device-1/log/a.logenc", object_key: "obj-a", size_bytes: 100 }],
      })),
      env,
    );

    assert.equal(response.status, 200);
    assert.deepEqual(await response.json(), {
      committed: 1,
      results: [{ path: "/device-1/log/a.logenc", status: "committed" }],
    });
    assert.equal(db.updates.length, 0);
    assert.equal(queue.sent.length, 0);
  });

  // Regression guard on the rollout gate: a client that doesn't send
  // "protocol":2 must keep getting the legacy abort-on-first-error behavior,
  // even when the request would otherwise look like a v2 mixed batch.
  test("legacy (no protocol field): 409s on first mismatch, no results key, later files untouched", async () => {
    const db = makeDb({
      rows: {
        "obj-a": { file_type: "log", mac: "AA", source_device_id: null },
        "obj-b": { file_type: "log", mac: "AA", source_device_id: null },
      },
    });
    const r2 = makeR2({ "obj-a": 100 });
    const queue = makeQueue();
    const env = { DB: db, RAW_UPLOADS: r2, UPLOAD_INGEST_QUEUE: queue };

    const response = await handleSyncCommit(
      makeRequest(
        baseBody({
          files: [
            { path: "/device-1/log/a.logenc", object_key: "obj-a", size_bytes: 100 },
            { path: "/device-1/log/b.logenc", object_key: "obj-b", size_bytes: 200 },
          ],
        }),
      ),
      env,
    );

    assert.equal(response.status, 409);
    const payload = await response.json();
    assert.equal("results" in payload, false);
    // File A precedes the mismatched file B in the array, so the legacy loop
    // already committed it before hitting B's 409 — this is the existing bug
    // this plan's v2 path fixes, preserved byte-for-byte on the legacy branch.
    assert.equal(db.updates.length, 1);
    assert.equal(queue.sent.length, 1);
  });

  test("invalid commit token → 401 under both protocols, no results emitted", async () => {
    const db = makeDb({ tokenRow: { upload_token: "some-other-token" } });
    const env = { DB: db, RAW_UPLOADS: makeR2({}), UPLOAD_INGEST_QUEUE: makeQueue() };

    for (const protocol of [undefined, 2]) {
      const response = await handleSyncCommit(
        makeRequest(
          baseBody({
            protocol,
            files: [{ path: "/device-1/log/a.logenc", object_key: "obj-a", size_bytes: 100 }],
          }),
        ),
        env,
      );
      assert.equal(response.status, 401);
      const payload = await response.json();
      assert.equal("results" in payload, false);
    }
  });
});

// The tests below exercise handleUploadQueue/processUpload's duplicate-message
// safety (claim + lease) and failure_class recording, against the real
// d1/schema.sql rather than hand-rolled fakes — the conditional claim and
// conditional final UPDATE need real WHERE-clause semantics to prove out.

function minutesAgoIso(minutes) {
  return new Date(Date.now() - minutes * 60 * 1000).toISOString();
}

function minutesFromNowIso(minutes) {
  return new Date(Date.now() + minutes * 60 * 1000).toISOString();
}

function fakeR2WithGet(objectsByKey) {
  return {
    async get(key) {
      const buf = objectsByKey[key];
      if (buf === undefined) return null;
      return { arrayBuffer: async () => buf };
    },
    async head(key) {
      const buf = objectsByKey[key];
      if (buf === undefined) return null;
      return { size: buf.byteLength };
    },
  };
}

function fakeQueue() {
  const sent = [];
  return { sent, async send(msg) { sent.push(msg); } };
}

async function sealedRecord(keyHex, { seq = 42, tsMs = 1_700_000_000_000 } = {}) {
  const key = Uint8Array.from(keyHex.match(/../g), (pair) => parseInt(pair, 16));
  const iv = new Uint8Array(16);
  const record = new Uint8Array(68);
  const view = new DataView(record.buffer);
  view.setUint8(0, 0x02);
  view.setUint32(1, seq, true);
  view.setBigInt64(5, BigInt(tsMs), true);

  const aes = await crypto.subtle.importKey("raw", key, { name: "AES-CTR" }, false, ["encrypt"]);
  const ciphertext = new Uint8Array(await crypto.subtle.encrypt(
    { name: "AES-CTR", counter: iv, length: 128 }, aes, record,
  ));
  const authenticated = new Uint8Array(iv.length + ciphertext.length);
  authenticated.set(iv);
  authenticated.set(ciphertext, iv.length);
  const hmac = await crypto.subtle.importKey("raw", key, { name: "HMAC", hash: "SHA-256" }, false, ["sign"]);
  const tag = new Uint8Array(await crypto.subtle.sign("HMAC", hmac, authenticated));
  const file = new Uint8Array(authenticated.length + tag.length);
  file.set(authenticated);
  file.set(tag, authenticated.length);
  return file.buffer;
}

let uploadRowCounter = 0;
function insertUploadRow(db, overrides = {}) {
  uploadRowCounter += 1;
  const row = {
    device_id: `dev-${uploadRowCounter}`,
    mac: "AA",
    path: `/dev-${uploadRowCounter}/log/file-${uploadRowCounter}.logenc`,
    file_type: "log",
    size_bytes: 100,
    mtime_epoch: 0,
    session_id: `sess-${uploadRowCounter}`,
    object_key: `obj-${uploadRowCounter}`,
    upload_token: `tok-${uploadRowCounter}`,
    upload_state: "committed",
    ingest_status: "queued",
    ingested_row_count: 0,
    source_device_id: null,
    content_key_device_id: null,
    file_id: null,
    processing_lease_expires_at: null,
    failure_class: null,
    ...overrides,
  };

  db.sqlite.prepare(`
    INSERT INTO upload_objects
      (device_id, mac, path, file_type, size_bytes, mtime_epoch, session_id,
       object_key, upload_token, upload_state, ingest_status, ingested_row_count,
       source_device_id, content_key_device_id, file_id,
       processing_lease_expires_at, failure_class)
    VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
  `).run(
    row.device_id, row.mac, row.path, row.file_type, row.size_bytes, row.mtime_epoch,
    row.session_id, row.object_key, row.upload_token, row.upload_state, row.ingest_status,
    row.ingested_row_count, row.source_device_id, row.content_key_device_id, row.file_id,
    row.processing_lease_expires_at, row.failure_class,
  );

  return db.sqlite.prepare(`SELECT * FROM upload_objects WHERE object_key = ?`).get(row.object_key);
}

function insertDeviceKey(db, deviceId, keyHex) {
  db.sqlite.prepare(`INSERT INTO device_keys (device_id, aes_key_hex) VALUES (?, ?)`).run(deviceId, keyHex);
}

function batchFor(row, { ack, retry }) {
  return {
    messages: [{
      body: {
        deviceId: row.device_id, sessionId: row.session_id, objectKey: row.object_key,
        path: row.path, fileType: row.file_type, mac: row.mac,
        sourceDeviceId: row.source_device_id ?? null,
        contentKeyDeviceId: row.content_key_device_id ?? null,
        fileId: row.file_id ?? null,
      },
      ack, retry,
    }],
  };
}

describe("handleUploadQueue duplicate-message safety and failure_class", () => {
  test("duplicate message against an already-ingested row is acked without fetching R2", async () => {
    const db = freshDb();
    const row = insertUploadRow(db, { ingest_status: "ingested" });
    let getCalled = false;
    let acked = false, retried = false;
    const env = {
      DB: db,
      RAW_UPLOADS: { async get() { getCalled = true; return null; } },
      UPLOAD_INGEST_QUEUE: fakeQueue(),
    };

    await handleUploadQueue(
      batchFor(row, { ack: () => { acked = true; }, retry: () => { retried = true; } }),
      env,
    );

    assert.equal(acked, true);
    assert.equal(retried, false);
    assert.equal(getCalled, false);
  });

  test("duplicate message against a live processing lease is acked without decrypting", async () => {
    const db = freshDb();
    const row = insertUploadRow(db, {
      ingest_status: "processing", processing_lease_expires_at: minutesFromNowIso(10),
    });
    let getCalled = false;
    let acked = false, retried = false;
    const env = {
      DB: db,
      RAW_UPLOADS: { async get() { getCalled = true; return null; } },
      UPLOAD_INGEST_QUEUE: fakeQueue(),
    };

    await handleUploadQueue(
      batchFor(row, { ack: () => { acked = true; }, retry: () => { retried = true; } }),
      env,
    );

    assert.equal(acked, true);
    assert.equal(retried, false);
    assert.equal(getCalled, false);
  });

  test("message against an expired processing lease claims and processes normally", async () => {
    const db = freshDb();
    const keyHex = "00112233445566778899aabbccddeeff";
    insertDeviceKey(db, "car-1", keyHex);
    const row = insertUploadRow(db, {
      device_id: "car-1", ingest_status: "processing", processing_lease_expires_at: minutesAgoIso(30),
    });
    const encrypted = await sealedRecord(keyHex, { seq: 1 });
    let acked = false, retried = false;
    const env = {
      DB: db,
      RAW_UPLOADS: fakeR2WithGet({ [row.object_key]: encrypted }),
      UPLOAD_INGEST_QUEUE: fakeQueue(),
    };

    await handleUploadQueue(
      batchFor(row, { ack: () => { acked = true; }, retry: () => { retried = true; } }),
      env,
    );

    assert.equal(acked, true);
    assert.equal(retried, false);
    const updated = db.sqlite.prepare(`SELECT * FROM upload_objects WHERE id = ?`).get(row.id);
    assert.equal(updated.ingest_status, "ingested");
    assert.equal(updated.processing_lease_expires_at, null);
  });

  test("a session mixing a by-reference skip with a real upload still completes", async () => {
    // The load-bearing consequence of adding 'ingested_by_reference' to
    // TERMINAL_INGEST_STATUSES. isSessionComplete requires committedCount ===
    // ingestedCount across the session's committed rows; a cross-route skip
    // row is committed but never physically ingested, so if it did not count
    // as terminal the session would never complete, markSessionReadyForSync
    // would never fire, and the drive would silently produce no
    // trip_metrics_full/corners_full refresh. That is exactly the
    // end-of-driving-day case the cross-route skip exists to speed up, so it
    // is the regression most likely to go unnoticed.
    const db = freshDb();
    const keyHex = "00112233445566778899aabbccddeeff";
    insertDeviceKey(db, "car-1", keyHex);
    const real = insertUploadRow(db, {
      device_id: "car-1", session_id: "mixed-sess", ingest_status: "queued",
    });
    insertUploadRow(db, {
      device_id: "car-1", session_id: "mixed-sess", upload_state: "committed",
      ingest_status: "ingested_by_reference",
    });

    const encrypted = await sealedRecord(keyHex, { seq: 1 });
    const env = {
      DB: db,
      RAW_UPLOADS: fakeR2WithGet({ [real.object_key]: encrypted }),
      UPLOAD_INGEST_QUEUE: fakeQueue(),
    };

    await handleUploadQueue(batchFor(real, { ack: () => {}, retry: () => {} }), env);

    const scopes = db.sqlite.prepare(
      "SELECT scope_type FROM motherduck_dirty_scopes WHERE source_session_id = ? ORDER BY scope_type",
    ).all("mixed-sess").map((scopeRow) => scopeRow.scope_type);
    assert.deepEqual(scopes, ["corners_full", "trip_metrics_full"]);
  });

  test("a duplicate ingest that inserts 0 new rows never overwrites a real ingested_row_count", async () => {
    const db = freshDb();
    const keyHex = "00112233445566778899aabbccddeeff";
    insertDeviceKey(db, "car-1", keyHex);
    const row = insertUploadRow(db, {
      device_id: "car-1", ingest_status: "queued", ingested_row_count: 100,
    });

    // Pre-insert the exact gps_logs row this file's one record would produce,
    // so INSERT OR IGNORE dedupes it to 0 newly inserted rows.
    const seq = 7;
    const tsMs = 1_700_000_000_000;
    db.sqlite.prepare(
      `INSERT INTO gps_logs (device_id, seq, timestamp) VALUES (?, ?, ?)`
    ).run("car-1", seq, new Date(tsMs).toISOString());

    const encrypted = await sealedRecord(keyHex, { seq, tsMs });
    const env = {
      DB: db,
      RAW_UPLOADS: fakeR2WithGet({ [row.object_key]: encrypted }),
      UPLOAD_INGEST_QUEUE: fakeQueue(),
    };

    await handleUploadQueue(batchFor(row, { ack: () => {}, retry: () => {} }), env);

    const updated = db.sqlite.prepare(`SELECT * FROM upload_objects WHERE id = ?`).get(row.id);
    assert.equal(updated.ingest_status, "ingested");
    assert.equal(updated.ingested_row_count, 100);
  });

  test("a transient ingest failure sets failure_class='transient', clears the lease, and retries", async () => {
    const db = freshDb();
    const row = insertUploadRow(db, { ingest_status: "queued" });
    let acked = false, retried = false;
    const env = {
      // No R2 object at all -> "Uploaded object not found in R2", transient.
      DB: db,
      RAW_UPLOADS: { async get() { return null; } },
      UPLOAD_INGEST_QUEUE: fakeQueue(),
    };

    await handleUploadQueue(
      batchFor(row, { ack: () => { acked = true; }, retry: () => { retried = true; } }),
      env,
    );

    assert.equal(acked, false);
    assert.equal(retried, true);
    const updated = db.sqlite.prepare(`SELECT * FROM upload_objects WHERE id = ?`).get(row.id);
    assert.equal(updated.ingest_status, "failed");
    assert.equal(updated.failure_class, "transient");
    assert.equal(updated.processing_lease_expires_at, null);
    assert.match(updated.error_text, /not found in R2/);
  });

  test("a permanent ingest failure sets failure_class='permanent', clears the lease, and acks", async () => {
    const db = freshDb();
    // No device_keys row for this device -> "Missing device key for X", permanent.
    const row = insertUploadRow(db, { ingest_status: "queued" });
    let acked = false, retried = false;
    const env = {
      DB: db,
      RAW_UPLOADS: fakeR2WithGet({ [row.object_key]: new ArrayBuffer(32) }),
      UPLOAD_INGEST_QUEUE: fakeQueue(),
    };

    await handleUploadQueue(
      batchFor(row, { ack: () => { acked = true; }, retry: () => { retried = true; } }),
      env,
    );

    assert.equal(acked, true);
    assert.equal(retried, false);
    const updated = db.sqlite.prepare(`SELECT * FROM upload_objects WHERE id = ?`).get(row.id);
    assert.equal(updated.ingest_status, "failed");
    assert.equal(updated.failure_class, "permanent");
    assert.equal(updated.processing_lease_expires_at, null);
    assert.match(updated.error_text, /Missing device key/);
  });
});
