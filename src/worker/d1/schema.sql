-- GPS Data Logger — D1 (SQLite) schema. SINGLE SOURCE OF TRUTH.
--
-- This is the only schema file in the repo. There is no migrations/ folder
-- and no wrangler-managed migration chain — that was dropped deliberately
-- (see AGENTS.md "D1 schema workflow"). Workflow for a schema change:
--
--   1. Edit this file to describe the new desired end state (add/change the
--      column, table, or index below, in canonical position).
--   2. Open the Cloudflare dashboard D1 console for sector-prod-db and run
--      only the DELTA by hand — e.g. the one `ALTER TABLE ... ADD COLUMN`
--      or `CREATE TABLE IF NOT EXISTS ...` statement the change needs.
--      Verify the result in the GUI (schema browser / a SELECT) before
--      moving on. Do this locally first if you want a dry run
--      (`wrangler d1 execute sector-prod-db --local --file d1/schema.sql`).
--      A coding agent may run the delta itself only with the user's direct
--      permission for that change.
--   3. Never blindly re-run this whole file against an already-provisioned
--      database. `CREATE TABLE IF NOT EXISTS` is safe to repeat, but plain
--      SQLite has no `ADD COLUMN IF NOT EXISTS` — re-running an `ALTER
--      TABLE ... ADD COLUMN` against a column that already exists errors
--      with "duplicate column name". This file documents the target shape;
--      it is not a script you run unmodified against production twice.
--
-- Running this file in full is only correct against a genuinely fresh,
-- empty database — every statement is idempotent for that case
-- (IF NOT EXISTS / OR IGNORE / DROP … IF EXISTS).
--
-- Notes:
--  * PRAGMA foreign_keys is OFF by default; FK references are documentation only.
--  * Column order here is canonical for a fresh database. A database built up
--    incrementally by hand may have later-added columns in a different
--    physical order — harmless, since all access is by column name.

-- ============================================================
-- devices
-- ============================================================
CREATE TABLE IF NOT EXISTS devices (
  id         INTEGER PRIMARY KEY,
  device_id  TEXT NOT NULL,
  mac        TEXT,
  first_seen TEXT DEFAULT (strftime('%Y-%m-%dT%H:%M:%SZ', 'now')),
  last_seen  TEXT DEFAULT (strftime('%Y-%m-%dT%H:%M:%SZ', 'now')),
  UNIQUE (device_id, mac)
);

-- ============================================================
-- gps_logs
--
-- IMPORTANT — gps_logs is WRITE-ONLY on D1 and intentionally has NO secondary
-- indexes. The only D1 reader is the MotherDuck export (paged by the INTEGER
-- PRIMARY KEY); all analytical/read queries run against MotherDuck. Three
-- secondary indexes (device_id+timestamp, device_id+seq, device_id+gps_valid
-- +timestamp) were removed because maintaining them on every insert saturated
-- D1's single writer on this multi-million-row table and stalled the device
-- auth/session path (~26 s on /sync/challenge). DO NOT add secondary indexes
-- here — including for the Phase H skip check, which is deliberately answered
-- from upload_objects instead (see below). The only per-row index is the
-- UNIQUE(device_id, seq, timestamp) auto-index, retained because INSERT OR
-- IGNORE dedup depends on it.
-- ============================================================
CREATE TABLE IF NOT EXISTS gps_logs (
  id              INTEGER PRIMARY KEY,
  device_id       TEXT,
  seq             INTEGER NOT NULL,
  timestamp       TEXT,
  latitude        REAL,
  longitude       REAL,
  altitude        REAL,
  speed           REAL,
  heading         REAL,
  satellites      INTEGER,
  hdop            REAL,
  max_g_force     REAL,
  max_lateral_g   REAL,
  rms_vibration   REAL,
  avg_g_force     REAL,
  gps_valid       INTEGER,
  avg_x           REAL,
  avg_y           REAL,
  avg_z           REAL,
  gyro_x          REAL,
  gyro_y          REAL,
  gyro_z          REAL,
  longitudinal_g  REAL,
  lateral_g       REAL,
  vertical_g      REAL,
  yaw_rate_dps    REAL,
  mount_yaw_offset_deg   REAL,
  mount_roll_offset_deg  REAL,
  mount_pitch_offset_deg REAL,
  mount_status_bits INTEGER,
  peak_jerk       REAL,
  -- Record v3 (IMU_ORIENTATION_CORRECTION_PLAN.md). All nullable: a v3 record
  -- writes NULL into every legacy measurement column above, and v1/v2 rows
  -- write NULL into every column below.
  --
  -- record_version is nullable rather than defaulted because "unknown" is a
  -- real state for historical rows whose raw R2 object has been retired.
  -- peak_jerk_x/y/z must NEVER be backfilled from the v2 peak_jerk column:
  -- that column is a magnitude-of-derivative with uncorrectable tilt
  -- contamination, so treating it as a component of the new vector would
  -- inject exactly the error record v3 exists to remove.
  record_version  INTEGER,
  peak_jerk_x     REAL,
  peak_jerk_y     REAL,
  peak_jerk_z     REAL,
  accel_path      REAL,
  UNIQUE (device_id, seq, timestamp)
);

-- Enforce the no-secondary-index rule above, even on a database that predates
-- it or where one was mistakenly re-added. (Dropping an index is cheap, unlike
-- creating one — safe to run every time.)
DROP INDEX IF EXISTS idx_gps_device_time;
DROP INDEX IF EXISTS idx_gps_device_seq;
DROP INDEX IF EXISTS idx_gps_valid;

-- ============================================================
-- MotherDuck export bookkeeping
-- ============================================================
CREATE TABLE IF NOT EXISTS sync_state (
  table_name     TEXT PRIMARY KEY,
  last_synced_id INTEGER NOT NULL DEFAULT 0
);
INSERT OR IGNORE INTO sync_state (table_name, last_synced_id) VALUES ('gps_logs', 0);

CREATE TABLE IF NOT EXISTS motherduck_sync_state (
  id            INTEGER PRIMARY KEY CHECK (id = 1),
  status        TEXT NOT NULL DEFAULT 'idle',
  scheduled_at  TEXT,
  started_at    TEXT,
  completed_at  TEXT,
  last_error    TEXT
);
INSERT OR IGNORE INTO motherduck_sync_state (id, status) VALUES (1, 'idle');

CREATE TABLE IF NOT EXISTS motherduck_dirty_scopes (
  id                 INTEGER PRIMARY KEY,
  scope_type         TEXT NOT NULL,
  source_session_id  TEXT NOT NULL DEFAULT '',
  created_at         TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%SZ', 'now')),
  status             TEXT NOT NULL DEFAULT 'pending',
  claimed_at         TEXT,
  processed_at       TEXT
);
CREATE INDEX IF NOT EXISTS idx_motherduck_dirty_scopes_status
  ON motherduck_dirty_scopes (status, scope_type, created_at);

-- ============================================================
-- upload_objects — one row per uploaded file (the file-level ledger).
--
-- source_device_id supports gateway relay attribution: a gateway uploads a
-- car's file under its own identity but attributes rows to the car.
-- attributed_device_id + the seq/timestamp coverage columns back the
-- server-authoritative skip check ("Phase H") — "is an object covering this
-- content already ingested?" — answered here rather than against gps_logs.
-- idx_upload_coverage is cheap because this table takes one insert per FILE,
-- not per record, so it carries none of the gps_logs write-amplification risk.
--
-- identity_device_id/file_id/crc32/content_key_device_id are the closed-file
-- v3 identity columns: a car and its gateway relay each keep their own
-- physical delivery row/object for matching bytes (idx_upload_objects_identity_file
-- is deliberately non-unique), and the Worker checks all rows under that
-- index for size/CRC conflicts before issuing an assignment.
-- ============================================================
CREATE TABLE IF NOT EXISTS upload_objects (
  id                    INTEGER PRIMARY KEY,
  device_id             TEXT NOT NULL,
  mac                   TEXT,
  path                  TEXT NOT NULL,
  file_type             TEXT NOT NULL,
  size_bytes            INTEGER NOT NULL,
  mtime_epoch           INTEGER NOT NULL DEFAULT 0,
  session_id            TEXT NOT NULL,
  object_key            TEXT NOT NULL,
  upload_token          TEXT NOT NULL,
  upload_expires_at     TEXT,
  upload_state          TEXT NOT NULL DEFAULT 'pending',
  ingest_status         TEXT NOT NULL DEFAULT 'pending',
  ingested_row_count    INTEGER NOT NULL DEFAULT 0,
  uploaded_at           TEXT,
  committed_at          TEXT,
  error_text            TEXT,
  source_device_id      TEXT,
  attributed_device_id  TEXT,
  first_seq             INTEGER,
  last_seq              INTEGER,
  first_ts              TEXT,
  last_ts               TEXT,
  identity_device_id    TEXT NOT NULL DEFAULT '',
  file_id               TEXT,
  crc32                 INTEGER,
  content_key_device_id TEXT,
  -- Set only on rows accepted without a physical PUT because another delivery
  -- route had already ingested this exact identity (ingest_status =
  -- 'ingested_by_reference'). Points at that route's object_key: this row has
  -- no R2 object of its own, so this is the only thread back to the bytes it
  -- was accepted on the strength of, and the starting point for any manual
  -- recovery. NULL on every genuinely uploaded row.
  reference_object_key  TEXT,
  ingest_attempts               INTEGER NOT NULL DEFAULT 0,
  reconcile_attempts            INTEGER NOT NULL DEFAULT 0,
  last_attempt_at               TEXT,
  processing_lease_expires_at   TEXT,
  failure_class                 TEXT,
  UNIQUE (device_id, path, size_bytes, mtime_epoch)
);
CREATE INDEX IF NOT EXISTS idx_upload_objects_state
  ON upload_objects (upload_state, ingest_status, committed_at);
CREATE INDEX IF NOT EXISTS idx_upload_objects_object
  ON upload_objects (device_id, object_key);
CREATE INDEX IF NOT EXISTS idx_upload_coverage
  ON upload_objects (attributed_device_id, first_seq);
CREATE INDEX IF NOT EXISTS idx_upload_objects_identity_file
  ON upload_objects (identity_device_id, file_id);

-- idx_upload_objects_expiry (upload_expires_at alone) served no query — the
-- column is written at session creation and never filtered/ordered on its
-- own. The reconciler's dropped-commit lane filters upload_state='pending'
-- while ordering by expiry, so the compound index seeks the (small) pending
-- partition instead of walking the whole table's expiry range every hour.
DROP INDEX IF EXISTS idx_upload_objects_expiry;
CREATE INDEX IF NOT EXISTS idx_upload_objects_pending_expiry
  ON upload_objects (upload_state, upload_expires_at);

-- Reconciler lanes 3 (ingest_status='processing') and 4 (ingest_status=
-- 'failed' AND failure_class='transient') filter on ingest_status without an
-- upload_state prefix, so idx_upload_objects_state can't serve them —
-- verified via EXPLAIN QUERY PLAN to full-scan upload_objects every hour
-- without this. (idx_upload_objects_state stays as-is: lane 2 still prefix-
-- matches it on upload_state.)
CREATE INDEX IF NOT EXISTS idx_upload_objects_ingest_status
  ON upload_objects (ingest_status, failure_class);

-- ============================================================
-- reconciler_state — singleton health row for the hourly upload_objects
-- reconciliation cron (scheduled() in index.js / reconcile.js). Mirrors the
-- motherduck_sync_state singleton pattern above.
-- ============================================================
CREATE TABLE IF NOT EXISTS reconciler_state (
  id                INTEGER PRIMARY KEY CHECK (id = 1),
  last_run_at       TEXT,
  last_success_at   TEXT,
  last_error        TEXT,
  scanned           INTEGER NOT NULL DEFAULT 0,
  recovered         INTEGER NOT NULL DEFAULT 0,
  requeued          INTEGER NOT NULL DEFAULT 0,
  failed            INTEGER NOT NULL DEFAULT 0
);
INSERT OR IGNORE INTO reconciler_state (id) VALUES (1);

-- ============================================================
-- gateway_sources — explicit (gateway, car) authorization pairs. Only an
-- authenticated gateway listed here may select a provisioned car's content
-- key to decrypt and relay-upload that car's files.
-- ============================================================
CREATE TABLE IF NOT EXISTS gateway_sources (
  gateway_device_id TEXT NOT NULL,
  source_device_id  TEXT NOT NULL,
  created_at        TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%SZ', 'now')),
  PRIMARY KEY (gateway_device_id, source_device_id)
);

-- ============================================================
-- upload_identity_conflicts — durable record of a same-identity
-- (identity_device_id, file_id) delivery whose size/CRC disagreed with an
-- already-accepted row. The conflicting file is never marked committed.
-- ============================================================
CREATE TABLE IF NOT EXISTS upload_identity_conflicts (
  id                  INTEGER PRIMARY KEY,
  identity_device_id  TEXT NOT NULL,
  file_id             TEXT NOT NULL,
  existing_size_bytes INTEGER NOT NULL,
  existing_crc32      INTEGER NOT NULL,
  observed_size_bytes INTEGER NOT NULL,
  observed_crc32      INTEGER NOT NULL,
  requester_device_id TEXT NOT NULL,
  path                TEXT NOT NULL,
  observed_at         TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%SZ', 'now'))
);
CREATE INDEX IF NOT EXISTS idx_upload_identity_conflicts_identity
  ON upload_identity_conflicts (identity_device_id, file_id, observed_at);

-- ============================================================
-- device_keys — per-device AES file key + role. role='gateway' authorizes
-- source_device_id attribution on /sync/session; everything else defaults
-- to 'car'.
-- ============================================================
CREATE TABLE IF NOT EXISTS device_keys (
  device_id   TEXT PRIMARY KEY,
  aes_key_hex TEXT NOT NULL,
  role        TEXT NOT NULL DEFAULT 'car',
  created_at  TEXT DEFAULT (strftime('%Y-%m-%dT%H:%M:%SZ', 'now'))
);

-- ============================================================
-- sync_auth_challenges
-- ============================================================
CREATE TABLE IF NOT EXISTS sync_auth_challenges (
  device_id   TEXT NOT NULL,
  challenge   TEXT NOT NULL,
  issued_at   TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%SZ', 'now')),
  expires_at  TEXT NOT NULL,
  used_at     TEXT,
  PRIMARY KEY (device_id, challenge)
);
CREATE INDEX IF NOT EXISTS idx_sync_auth_challenges_expiry
  ON sync_auth_challenges (expires_at, used_at);
