import { test } from "node:test";
import assert from "node:assert/strict";
import { DatabaseSync } from "node:sqlite";
import { readFileSync } from "node:fs";
import { fileURLToPath } from "node:url";
import { dirname, join } from "node:path";

const here = dirname(fileURLToPath(import.meta.url));
const schemaPath = join(here, "..", "d1", "schema.sql");

test("schema.sql provisions a fresh database with the current shape", () => {
  const db = new DatabaseSync(":memory:");
  db.exec(readFileSync(schemaPath, "utf8"));

  const uploadColumns = new Set(
    db.prepare("PRAGMA table_info(upload_objects)").all().map((row) => row.name),
  );
  for (const column of [
    "source_device_id", "attributed_device_id", "first_seq", "last_seq",
    "first_ts", "last_ts", "identity_device_id", "file_id", "crc32",
    "content_key_device_id", "reference_object_key",
    "ingest_attempts", "reconcile_attempts",
    "last_attempt_at", "processing_lease_expires_at", "failure_class",
  ]) assert.ok(uploadColumns.has(column), column);

  const keyColumns = new Set(
    db.prepare("PRAGMA table_info(device_keys)").all().map((row) => row.name),
  );
  assert.ok(keyColumns.has("role"));

  const tables = new Set(
    db.prepare("SELECT name FROM sqlite_master WHERE type = 'table'").all().map((row) => row.name),
  );
  assert.ok(tables.has("gateway_sources"));
  assert.ok(tables.has("upload_identity_conflicts"));
  assert.ok(tables.has("reconciler_state"));
  assert.equal(
    db.prepare("SELECT COUNT(*) AS count FROM reconciler_state").get().count, 1,
    "reconciler_state must seed its singleton row",
  );

  const indexes = new Set(
    db.prepare("SELECT name FROM sqlite_master WHERE type = 'index'").all().map((row) => row.name),
  );
  assert.ok(indexes.has("idx_upload_objects_identity_file"));
  assert.ok(indexes.has("idx_upload_coverage"));
  assert.ok(indexes.has("idx_upload_objects_pending_expiry"));
  assert.ok(indexes.has("idx_upload_objects_ingest_status"));
  assert.equal(indexes.has("idx_gps_device_time"), false);
  assert.equal(indexes.has("idx_upload_objects_expiry"), false);
  const identityIndex = db.prepare("PRAGMA index_list(upload_objects)").all()
    .find((row) => row.name === "idx_upload_objects_identity_file");
  assert.equal(identityIndex.unique, 0, "identity index must allow one row per delivery route");

  const insertDelivery = db.prepare(`
    INSERT INTO upload_objects
      (device_id, path, file_type, size_bytes, mtime_epoch, session_id,
       object_key, upload_token, identity_device_id, file_id, crc32)
    VALUES (?, ?, 'log', 1024, 0, ?, ?, ?, 'car-1', '00112233445566778899aabbccddeeff', 123)
  `);
  insertDelivery.run("car-1", "/car/log/file.logenc", "s-car", "o-car", "t-car");
  insertDelivery.run("gateway-1", "/gateway/log/car/file.logenc", "s-gw", "o-gw", "t-gw");
  assert.equal(db.prepare(
    "SELECT COUNT(*) AS count FROM upload_objects WHERE identity_device_id = 'car-1' AND file_id IS NOT NULL",
  ).get().count, 2);

  db.prepare("INSERT INTO device_keys(device_id, aes_key_hex) VALUES (?, ?)")
    .run("car-1", "00".repeat(16));
  assert.equal(
    db.prepare("SELECT role FROM device_keys WHERE device_id = ?").get("car-1").role,
    "car",
  );

  // schema.sql must stay safe to apply twice against the same fresh database
  // (CREATE TABLE/INDEX IF NOT EXISTS, DROP INDEX IF EXISTS, INSERT OR
  // IGNORE) — this is the property that makes it safe as a local dry run.
  assert.doesNotThrow(() => db.exec(readFileSync(schemaPath, "utf8")));
});
