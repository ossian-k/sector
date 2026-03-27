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
  device_id       TEXT,               
  record_hash     TEXT NOT NULL,      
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
  longitudinal_g  REAL,               
  lateral_g       REAL,               
  braking_g       REAL,               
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
  device_id                TEXT,     
  date                     TEXT,     
  total_distance           REAL,     
  top_speed                REAL,     
  zero_to_60               REAL,     
  zero_to_100              REAL,     
  quarter_mile             REAL,     
  quarter_trap             REAL,     
  peak_accel_g             REAL,
  peak_braking_g           REAL,
  peak_lateral_g           REAL,
  peak_jerk                REAL,     
  peak_throttle_aggression REAL,     
  seconds_under_30         INTEGER,  
  seconds_30_to_60         INTEGER,
  seconds_60_to_100        INTEGER,
  seconds_over_100         INTEGER,
  moving_seconds           INTEGER,
  stationary_seconds       INTEGER,
  UNIQUE (device_id, date)
);


CREATE TABLE IF NOT EXISTS sync_state (
  table_name     TEXT PRIMARY KEY,
  last_synced_id INTEGER NOT NULL DEFAULT 0
);

INSERT OR IGNORE INTO sync_state (table_name, last_synced_id)
  VALUES ('gps_logs', 0), ('trip_metrics', 0);
