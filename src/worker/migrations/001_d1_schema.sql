-- GPS Data Logger — D1/SQLite schema migration
-- Apply locally:     wrangler d1 migrations apply sector-db --local
-- Apply production:  wrangler d1 migrations apply sector-db

-- ============================================================
-- devices
-- ============================================================
CREATE TABLE IF NOT EXISTS devices (
  device_id  TEXT PRIMARY KEY,
  name       TEXT NOT NULL,
  car        TEXT,
  created_at TEXT DEFAULT (strftime('%Y-%m-%dT%H:%M:%SZ', 'now'))  -- ISO8601
);

-- ============================================================
-- gps_logs
-- ============================================================
-- Note: device_id references devices(device_id) for documentation purposes.
-- SQLite does not enforce foreign key constraints unless PRAGMA foreign_keys = ON
-- is issued per connection. D1 does not guarantee this pragma is set.
CREATE TABLE IF NOT EXISTS gps_logs (
  id             INTEGER PRIMARY KEY,
  device_id      TEXT,
  timestamp      TEXT,          -- ISO8601
  latitude       REAL,
  longitude      REAL,
  altitude       REAL,          -- metres
  speed          REAL,          -- mph
  heading        REAL,          -- degrees
  satellites     INTEGER,
  max_g_force    REAL,
  max_lateral_g  REAL,
  rms_vibration  REAL,
  avg_g_force    REAL,
  gps_valid      INTEGER,       -- 0 or 1
  avg_x          REAL,          -- average raw longitudinal axis G (device frame)
  avg_y          REAL,          -- average raw lateral axis G (device frame)
  avg_z          REAL,          -- average raw vertical axis G (device frame)
  longitudinal_g REAL,          -- GPS-heading-rotated longitudinal G (null if speed ≤ 5 or gps_valid = 0)
  lateral_g      REAL,          -- GPS-heading-rotated lateral G
  braking_g      REAL,          -- magnitude of longitudinal_g when negative, else 0
  UNIQUE (device_id, timestamp)
);

CREATE INDEX IF NOT EXISTS idx_gps_device_time
  ON gps_logs (device_id, timestamp);

CREATE INDEX IF NOT EXISTS idx_gps_valid
  ON gps_logs (device_id, gps_valid, timestamp);

-- ============================================================
-- trip_metrics
-- ============================================================
-- Note: device_id references devices(device_id) for documentation purposes.
-- SQLite does not enforce foreign key constraints unless PRAGMA foreign_keys = ON
-- is issued per connection. D1 does not guarantee this pragma is set.
CREATE TABLE IF NOT EXISTS trip_metrics (
  id                        INTEGER PRIMARY KEY,
  device_id                 TEXT,
  date                      TEXT,    -- YYYY-MM-DD
  total_distance            REAL,    -- miles
  top_speed                 REAL,    -- mph
  zero_to_60                REAL,    -- seconds
  zero_to_100               REAL,    -- seconds
  quarter_mile              REAL,    -- seconds
  quarter_trap              REAL,    -- mph
  peak_accel_g              REAL,
  peak_braking_g            REAL,
  peak_lateral_g            REAL,
  peak_jerk                 REAL,    -- G/s
  peak_throttle_aggression  REAL,    -- mph/s
  seconds_under_30          INTEGER, -- speed band time (mph ranges)
  seconds_30_to_60          INTEGER,
  seconds_60_to_100         INTEGER,
  seconds_over_100          INTEGER,
  moving_seconds            INTEGER,
  stationary_seconds        INTEGER,
  UNIQUE (device_id, date)
);

-- No views are defined in the operational database.
-- Analytical queries (leaderboard, G-G diagrams, corner analysis) are run
-- post-trip using DuckDB against a local export:
--   wrangler d1 export sector-db --output=trip_data.sql
