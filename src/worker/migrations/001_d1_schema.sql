-- GPS Data Logger — D1 (SQLite) schema migration
-- Apply locally:  wrangler d1 migrations apply sector-prod-db --local
-- Apply in prod:  wrangler d1 migrations apply sector-prod-db
--
-- Note: Foreign key references below are documentation only.
-- SQLite does not enforce FK constraints by default (PRAGMA foreign_keys is OFF).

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
-- ============================================================
CREATE TABLE IF NOT EXISTS gps_logs (
  id              INTEGER PRIMARY KEY,
  device_id       TEXT,               -- references devices(device_id)
  record_hash     TEXT NOT NULL,      -- SHA-256 over device_id + normalized CSV line
  seq             INTEGER NOT NULL,   -- per-device monotonic record sequence
  timestamp       TEXT,               -- ISO8601
  latitude        REAL,
  longitude       REAL,
  altitude        REAL,               -- metres
  speed           REAL,               -- mph
  heading         REAL,               -- degrees
  satellites      INTEGER,
  hdop            REAL,               -- horizontal dilution of precision (-1 if unavailable)
  max_g_force     REAL,
  max_lateral_g   REAL,
  rms_vibration   REAL,
  avg_g_force     REAL,
  gps_valid       INTEGER,            -- 0 or 1
  avg_x           REAL,               -- average raw longitudinal axis G (device frame)
  avg_y           REAL,               -- average raw lateral axis G (device frame)
  avg_z           REAL,               -- average raw vertical axis G (device frame)
  longitudinal_g  REAL,               -- GPS-heading-rotated longitudinal G (null if speed ≤ 5 or gps_valid = 0)
  lateral_g       REAL,               -- GPS-heading-rotated lateral G
  braking_g       REAL,               -- magnitude of longitudinal_g when negative, else 0
  UNIQUE (device_id, record_hash)
);

CREATE INDEX IF NOT EXISTS idx_gps_device_time
  ON gps_logs (device_id, timestamp);

CREATE INDEX IF NOT EXISTS idx_gps_device_seq
  ON gps_logs (device_id, seq);

CREATE INDEX IF NOT EXISTS idx_gps_device_hash
  ON gps_logs (device_id, record_hash);

CREATE INDEX IF NOT EXISTS idx_gps_valid
  ON gps_logs (device_id, gps_valid, timestamp);

-- ============================================================
-- trip_metrics
-- ============================================================
CREATE TABLE IF NOT EXISTS trip_metrics (
  id                       INTEGER PRIMARY KEY,
  device_id                TEXT,     -- references devices(device_id)
  date                     TEXT,     -- YYYY-MM-DD
  total_distance           REAL,     -- miles
  top_speed                REAL,     -- mph
  zero_to_60               REAL,     -- seconds
  zero_to_100              REAL,     -- seconds
  quarter_mile             REAL,     -- seconds
  quarter_trap             REAL,     -- mph
  peak_accel_g             REAL,
  peak_braking_g           REAL,
  peak_lateral_g           REAL,
  peak_jerk                REAL,     -- G/s
  peak_throttle_aggression REAL,     -- mph/s
  seconds_under_30         INTEGER,  -- speed band time (mph ranges)
  seconds_30_to_60         INTEGER,
  seconds_60_to_100        INTEGER,
  seconds_over_100         INTEGER,
  moving_seconds           INTEGER,
  stationary_seconds       INTEGER,
  UNIQUE (device_id, date)
);

-- Sync state table — tracks per-table D1 → MotherDuck sync position.
-- Applied via: wrangler d1 migrations apply sector-prod-db
CREATE TABLE IF NOT EXISTS sync_state (
  table_name     TEXT PRIMARY KEY,
  last_synced_id INTEGER NOT NULL DEFAULT 0
);

-- Seed one row per synced table so UPDATE always finds a row.
INSERT OR IGNORE INTO sync_state (table_name, last_synced_id)
  VALUES ('gps_logs', 0), ('trip_metrics', 0);
