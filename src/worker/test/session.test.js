import { test, describe } from "node:test";
import assert from "node:assert/strict";
import { DatabaseSync } from "node:sqlite";
import { handleSyncSession, upsertDevice } from "../upload.js";
import { freshDb } from "./helpers/d1.js";

const FILE_ID = "00112233445566778899aabbccddeeff";

function request(body) {
  return { json: async () => body };
}

function baseFile(overrides = {}) {
  return {
    path: "/car-1/log/2026-08-14-12-b00000042-v3.logenc",
    type: "log",
    size_bytes: 1024,
    mtime_epoch: 0,
    file_id: FILE_ID,
    crc32: 0xfedcba98,
    ...overrides,
  };
}

function makeSessionDb({
  roles = { "car-1": "car", "car-2": "car", "gateway-1": "gateway" },
  authorized = new Set(["gateway-1\0car-1"]),
  identities = new Map(),
  coverageRows = [],
} = {}) {
  const writes = [];
  const conflicts = [];

  function bound(sql, args) {
    return {
      async first() {
        if (sql.includes("SELECT role FROM device_keys")) {
          return roles[args[0]] ? { role: roles[args[0]] } : null;
        }
        if (sql.includes("FROM gateway_sources")) {
          return authorized.has(`${args[0]}\0${args[1]}`) ? { authorized: 1 } : null;
        }
        if (sql.includes("WHERE device_id = ? AND path = ?")) return null;
        return null;
      },
      async all() {
        if (sql.includes("WHERE identity_device_id = ? AND file_id = ?")) {
          const value = identities.get(`${args[0]}\0${args[1]}`);
          return { results: value == null ? [] : Array.isArray(value) ? value : [value] };
        }
        if (sql.includes("WHERE attributed_device_id = ?")) {
          return { results: coverageRows };
        }
        return { results: [] };
      },
      async run() {
        if (sql.includes("INSERT INTO upload_identity_conflicts")) conflicts.push(args);
        else if (sql.includes("upload_objects")) writes.push({ sql, args });
        return { meta: { changes: 1 } };
      },
    };
  }

  return {
    writes,
    conflicts,
    prepare(sql) {
      return { bind: (...args) => bound(sql, args) };
    },
    async batch(statements) {
      for (const statement of statements) await statement.run();
      return statements.map(() => ({ meta: { changes: 1 } }));
    },
  };
}

function envFor(db) {
  return {
    DB: db,
    R2_ACCOUNT_ID: "test-account",
    R2_BUCKET_NAME: "test-bucket",
    R2_ACCESS_KEY_ID: "test-access-key",
    R2_SECRET_ACCESS_KEY: "test-secret-key",
  };
}

describe("handleSyncSession v3 identity semantics", () => {
  test("pending identity gets a fresh PUT assignment instead of false commit", async () => {
    const db = makeSessionDb({
      identities: new Map([[`car-1\0${FILE_ID}`, {
        device_id: "car-1",
        path: baseFile().path,
        size_bytes: 1024,
        crc32: 0xfedcba98,
        object_key: "car-1/log/original.logenc",
        upload_state: "pending",
        ingest_status: "pending",
      }]]),
    });
    const response = await handleSyncSession(
      request({ device_id: "car-1", files: [baseFile()] }),
      envFor(db),
    );

    assert.equal(response.status, 200);
    const body = await response.json();
    assert.equal(body.uploads[0].object_key, "car-1/log/original.logenc");
    assert.match(body.uploads[0].put_url, /^https:\/\//);
    assert.equal(body.uploads[0].already_committed, undefined);
  });

  test("failed ingest gets another PUT while a durable committed object is skipped", async () => {
    for (const [ingestStatus, expectsPut] of [["failed", true], ["queued", false], ["ingested", false]]) {
      const db = makeSessionDb({
        identities: new Map([[`car-1\0${FILE_ID}`, {
          device_id: "car-1",
          path: baseFile().path,
          size_bytes: 1024,
          crc32: 0xfedcba98,
          object_key: "car-1/log/existing.logenc",
          upload_state: "committed",
          ingest_status: ingestStatus,
        }]]),
      });
      const response = await handleSyncSession(
        request({ device_id: "car-1", files: [baseFile()] }),
        envFor(db),
      );
      const assignment = (await response.json()).uploads[0];
      assert.equal(Boolean(assignment.put_url), expectsPut, ingestStatus);
      assert.equal(Boolean(assignment.already_committed), !expectsPut, ingestStatus);
    }
  });

  test("an ingested gateway delivery skips the direct-car PUT under its own object key", async () => {
    const gatewayObjectKey = "gateway-1/closed-v3/existing.logenc";
    const db = makeSessionDb({
      identities: new Map([[`car-1\0${FILE_ID}`, {
        device_id: "gateway-1",
        path: "/gateway/log/car-1/existing.logenc",
        size_bytes: 1024,
        crc32: 0xfedcba98,
        object_key: gatewayObjectKey,
        upload_state: "committed",
        ingest_status: "ingested",
      }]]),
      // Never consulted: the identity skip runs before the Phase-H coverage
      // block, and requiresPhysicalV3Put disables coverage whenever
      // identityRows is non-empty anyway. Left in place to pin that ordering.
      coverageRows: [{
        first_seq: 10,
        last_seq: 20,
        first_ts: "2026-08-14T12:00:00.000Z",
        last_ts: "2026-08-14T12:00:01.000Z",
        ingested_row_count: 11,
      }],
    });
    const response = await handleSyncSession(
      request({
        device_id: "car-1",
        files: [baseFile({
          first_seq: 10,
          last_seq: 20,
          first_ts: "2026-08-14T12:00:00.000Z",
          last_ts: "2026-08-14T12:00:01.000Z",
          record_count: 11,
        })],
      }),
      envFor(db),
    );

    const assignment = (await response.json()).uploads[0];
    assert.equal(assignment.put_url, undefined, "no second PUT of already-ingested bytes");
    assert.equal(assignment.already_committed, true);
    // Still this route's own key, not the gateway's: one R2 object per
    // route/device stays true even when this route never PUT anything.
    assert.notEqual(assignment.object_key, gatewayObjectKey);
    assert.match(assignment.object_key, /^car-1\/closed-v3\//);
  });

  test("an ingested direct-car delivery skips the gateway-route PUT under its own object key", async () => {
    const directPath = baseFile().path;
    const directObjectKey = "car-1/closed-v3/existing.logenc";
    const gatewayPath = "/gateway/log/car-1/00112233445566778899aabbccddeeff.logenc";
    const db = makeSessionDb({
      identities: new Map([[`car-1\0${FILE_ID}`, {
        device_id: "car-1",
        path: directPath,
        size_bytes: 1024,
        crc32: 0xfedcba98,
        object_key: directObjectKey,
        upload_state: "committed",
        ingest_status: "ingested",
      }]]),
    });
    const response = await handleSyncSession(
      request({
        device_id: "gateway-1",
        files: [baseFile({
          path: gatewayPath,
          source_device_id: "car-1",
          content_key_device_id: "car-1",
        })],
      }),
      envFor(db),
    );

    const assignment = (await response.json()).uploads[0];
    assert.equal(assignment.put_url, undefined, "no second PUT of already-ingested bytes");
    assert.equal(assignment.already_committed, true);
    assert.notEqual(assignment.object_key, directObjectKey);
    assert.match(assignment.object_key, /^gateway-1\/closed-v3\//);
  });

  test("only an ingested cross-route identity skips; every other status still PUTs", async () => {
    // The same-route status matrix above is covered, but a cross-route row in
    // a non-terminal state had no coverage at all. Anything short of a
    // genuine ingest means no HMAC-verified copy exists yet, so this route
    // must still physically upload.
    for (const ingestStatus of ["pending", "queued", "processing", "failed"]) {
      const db = makeSessionDb({
        identities: new Map([[`car-1\0${FILE_ID}`, {
          device_id: "gateway-1",
          path: "/gateway/log/car-1/existing.logenc",
          size_bytes: 1024,
          crc32: 0xfedcba98,
          object_key: "gateway-1/closed-v3/existing.logenc",
          upload_state: "committed",
          ingest_status: ingestStatus,
        }]]),
      });
      const response = await handleSyncSession(
        request({ device_id: "car-1", files: [baseFile()] }),
        envFor(db),
      );
      const assignment = (await response.json()).uploads[0];
      assert.ok(assignment.put_url, ingestStatus);
      assert.equal(assignment.already_committed, undefined, ingestStatus);
    }
  });

  test("a by-reference row never licenses a third route's skip", async () => {
    // Guards the exact-literal match in handleSyncSession against being
    // "tidied" into TERMINAL_INGEST_STATUSES.has(). A by-reference row has no
    // R2 object of its own, so accepting one would chain references to
    // nothing -- reference_object_key pointing at a key that was never PUT.
    const db = makeSessionDb({
      identities: new Map([[`car-1\0${FILE_ID}`, {
        device_id: "gateway-1",
        path: "/gateway/log/car-1/existing.logenc",
        size_bytes: 1024,
        crc32: 0xfedcba98,
        object_key: "gateway-1/closed-v3/existing.logenc",
        upload_state: "committed",
        ingest_status: "ingested_by_reference",
      }]]),
    });
    const response = await handleSyncSession(
      request({ device_id: "car-1", files: [baseFile()] }),
      envFor(db),
    );
    const assignment = (await response.json()).uploads[0];
    assert.ok(assignment.put_url, "only a genuine ingest proves an object exists");
  });

  test("a route whose own delivery failed still skips when another route ingested", async () => {
    // The real field case: the gateway relays a car file, its own upload dies
    // and the reconciler exhausts the row (upload_state pending,
    // ingest_status failed), while the car's direct upload of the same
    // identity ingested fine. Re-PUTting half a megabyte the Worker already
    // has is exactly the waste this change exists to remove, so the skip must
    // fire even though this route does have a row of its own.
    const carObjectKey = "test1/closed-v3/direct.logenc";
    const gatewayPath = "/gateway/log/test1/00112233445566778899aabbccddeeff.logenc";
    const db = makeSessionDb({
      roles: { "gateway-1": "gateway", "test1": "car" },
      authorized: new Set(["gateway-1\0test1"]),
      identities: new Map([[`test1\0${FILE_ID}`, [
        {
          device_id: "gateway-1", path: gatewayPath,
          size_bytes: 1024, crc32: 0xfedcba98,
          object_key: "gateway-1/closed-v3/relayed.logenc",
          upload_state: "pending", ingest_status: "failed",
        },
        {
          device_id: "test1", path: "/test1/log/direct-v3.logenc",
          size_bytes: 1024, crc32: 0xfedcba98,
          object_key: carObjectKey,
          upload_state: "committed", ingest_status: "ingested",
        },
      ]]]),
    });
    const response = await handleSyncSession(
      request({
        device_id: "gateway-1",
        files: [baseFile({
          path: gatewayPath,
          source_device_id: "test1",
          content_key_device_id: "test1",
        })],
      }),
      envFor(db),
    );

    const assignment = (await response.json()).uploads[0];
    assert.equal(assignment.put_url, undefined, "no re-PUT of already-ingested bytes");
    assert.equal(assignment.already_committed, true);
    const insert = db.writes.find((write) => write.sql.includes("ingested_by_reference"));
    assert.ok(insert);
    assert.ok(insert.args.includes(carObjectKey), "must reference the car's ingested object");
  });

  test("a route is never accepted on the strength of its own row", async () => {
    // reference_object_key must always name another route's object. If the
    // search could match this route's own row, the written row would point at
    // its own key -- which by definition has nothing behind it, since this
    // route is the one being told not to upload.
    const db = makeSessionDb({
      identities: new Map([[`car-1\0${FILE_ID}`, {
        device_id: "car-1",
        path: baseFile().path,
        size_bytes: 1024,
        crc32: 0xfedcba98,
        object_key: "car-1/closed-v3/own.logenc",
        // Not safely stored (upload_state is pending), so the retry shortcut
        // above does not fire and execution reaches the cross-route skip.
        upload_state: "pending",
        ingest_status: "ingested",
      }]]),
    });
    const response = await handleSyncSession(
      request({ device_id: "car-1", files: [baseFile()] }),
      envFor(db),
    );

    const assignment = (await response.json()).uploads[0];
    assert.ok(assignment.put_url, "no other route has this identity, so this one must upload");
    assert.equal(
      db.writes.some((write) => write.sql.includes("ingested_by_reference")), false,
    );
  });

  test("the skip writes ingested_by_reference, a reference key, and no row count", async () => {
    const gatewayObjectKey = "gateway-1/closed-v3/existing.logenc";
    const db = makeSessionDb({
      identities: new Map([[`car-1\0${FILE_ID}`, {
        device_id: "gateway-1",
        path: "/gateway/log/car-1/existing.logenc",
        size_bytes: 1024,
        crc32: 0xfedcba98,
        object_key: gatewayObjectKey,
        upload_state: "committed",
        ingest_status: "ingested",
        attributed_device_id: "car-1",
        first_seq: 10,
        last_seq: 20,
        first_ts: "2026-08-14T12:00:00.000Z",
        last_ts: "2026-08-14T12:00:01.000Z",
      }]]),
    });
    await handleSyncSession(
      request({ device_id: "car-1", files: [baseFile()] }),
      envFor(db),
    );

    const insert = db.writes.find((write) => write.sql.includes("ingested_by_reference"));
    assert.ok(insert, "the skip must persist a row for this route");
    assert.match(insert.sql, /upload_state, ingest_status/);
    assert.match(insert.sql, /'committed', 'ingested_by_reference'/);
    // ingested_row_count is absent from the column list entirely, so it keeps
    // its 0 default: those records are counted under the route that actually
    // ingested them and must never feed coversRange's row-count backstop.
    assert.equal(insert.sql.includes("ingested_row_count"), false);
    assert.ok(insert.args.includes(gatewayObjectKey), "reference_object_key carried forward");
    // Seq/ts bounds and attribution come from the referenced row.
    assert.deepEqual(insert.args.slice(-5), [
      "car-1", 10, 20, "2026-08-14T12:00:00.000Z", "2026-08-14T12:00:01.000Z",
    ]);
  });

  test("the skip's INSERT executes against the real schema", async () => {
    // The fake db above never parses SQL, so a column/placeholder mismatch or
    // a missing reference_object_key column would pass unnoticed until
    // production. Run the same request against d1/schema.sql for real.
    const db = freshDb();
    db.sqlite.prepare(`
      INSERT INTO upload_objects
        (device_id, path, file_type, size_bytes, mtime_epoch, session_id, object_key,
         upload_token, upload_state, ingest_status, identity_device_id, file_id, crc32,
         attributed_device_id, first_seq, last_seq, first_ts, last_ts)
      VALUES ('gateway-1', '/gateway/log/car-1/existing.logenc', 'log', 1024, 0, 's-gw',
              'gateway-1/closed-v3/existing.logenc', 't-gw', 'committed', 'ingested',
              'car-1', ?, 4275878552, 'car-1', 10, 20,
              '2026-08-14T12:00:00.000Z', '2026-08-14T12:00:01.000Z')
    `).run(FILE_ID);

    const response = await handleSyncSession(
      request({ device_id: "car-1", files: [baseFile()] }),
      envFor(db),
    );
    const assignment = (await response.json()).uploads[0];
    assert.equal(assignment.put_url, undefined);
    assert.equal(assignment.already_committed, true);

    const row = db.sqlite.prepare(
      "SELECT * FROM upload_objects WHERE device_id = 'car-1' AND file_id = ?",
    ).get(FILE_ID);
    assert.equal(row.ingest_status, "ingested_by_reference");
    assert.equal(row.upload_state, "committed");
    assert.equal(row.reference_object_key, "gateway-1/closed-v3/existing.logenc");
    assert.equal(row.object_key, assignment.object_key);
    assert.notEqual(row.object_key, "gateway-1/closed-v3/existing.logenc");
    assert.equal(row.ingested_row_count, 0);
    assert.ok(row.committed_at, "committed_at is stamped, unlike the Phase-H skip");
    assert.equal(row.attributed_device_id, "car-1");
    assert.equal(row.last_seq, 20);
  });

  test("identity conflict is durable and per-file; other files still receive assignments", async () => {
    const secondId = "ffeeddccbbaa99887766554433221100";
    const db = makeSessionDb({
      identities: new Map([[`car-1\0${FILE_ID}`, {
        size_bytes: 999,
        crc32: 123,
        object_key: "existing",
        upload_state: "committed",
        ingest_status: "ingested",
      }]]),
    });
    const response = await handleSyncSession(
      request({
        device_id: "car-1",
        files: [baseFile(), baseFile({ path: "/car-1/log/second-v3.logenc", file_id: secondId })],
      }),
      envFor(db),
    );

    assert.equal(response.status, 200);
    const body = await response.json();
    assert.deepEqual(body.uploads[0], {
      path: baseFile().path,
      file_id: FILE_ID,
      error: "identity_conflict",
    });
    assert.ok(body.uploads[1].put_url);
    assert.equal(db.conflicts.length, 1);
  });

  test("authorized gateway sends one bound source/key identity", async () => {
    const db = makeSessionDb();
    const response = await handleSyncSession(
      request({
        device_id: "gateway-1",
        files: [baseFile({ source_device_id: "car-1", content_key_device_id: "car-1" })],
      }),
      envFor(db),
    );

    assert.equal(response.status, 200);
    assert.ok((await response.json()).uploads[0].put_url);
    const insert = db.writes.find((write) => write.sql.includes("INSERT OR REPLACE INTO upload_objects"));
    assert.ok(insert);
    assert.deepEqual(insert.args.slice(-5), ["car-1", "car-1", FILE_ID, 0xfedcba98, "car-1"]);
  });

  test("rejects an unassigned source and source/key disagreement", async () => {
    const unassigned = await handleSyncSession(
      request({
        device_id: "gateway-1",
        files: [baseFile({ source_device_id: "car-2", content_key_device_id: "car-2" })],
      }),
      envFor(makeSessionDb()),
    );
    assert.equal(unassigned.status, 403);

    const disagreeing = await handleSyncSession(
      request({
        device_id: "gateway-1",
        files: [baseFile({ source_device_id: "car-1", content_key_device_id: "car-2" })],
      }),
      envFor(makeSessionDb({ authorized: new Set(["gateway-1\0car-1", "gateway-1\0car-2"]) })),
    );
    assert.equal(disagreeing.status, 403);
  });
});

test("upsertDevice keeps one row when mac is NULL", async () => {
  const sqlite = new DatabaseSync(":memory:");
  sqlite.exec(`
    CREATE TABLE devices (
      id INTEGER PRIMARY KEY,
      device_id TEXT NOT NULL,
      mac TEXT,
      first_seen TEXT,
      last_seen TEXT,
      UNIQUE(device_id, mac)
    )
  `);
  const adapter = {
    prepare(sql) {
      return {
        bind(...args) {
          return {
            async run() {
              const result = sqlite.prepare(sql).run(...args);
              return { meta: { changes: Number(result.changes) } };
            },
          };
        },
      };
    },
    async batch(statements) {
      for (const statement of statements) await statement.run();
      return statements.map(() => ({ meta: { changes: 1 } }));
    },
  };

  await upsertDevice(adapter, "gateway-1", null);
  await upsertDevice(adapter, "gateway-1", null);
  assert.equal(sqlite.prepare(
    "SELECT COUNT(*) AS count FROM devices WHERE device_id = ? AND mac IS NULL",
  ).get("gateway-1").count, 1);
});
