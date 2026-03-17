-- GPS Data Logger — Supabase schema migration
-- Run this in the Supabase SQL editor or via the Supabase CLI

-- ============================================================
-- devices
-- ============================================================
CREATE TABLE IF NOT EXISTS devices (
  device_id  TEXT PRIMARY KEY,
  name       TEXT NOT NULL,
  car        TEXT,
  created_at TIMESTAMPTZ DEFAULT NOW()
);

-- ============================================================
-- gps_logs
-- ============================================================
CREATE TABLE IF NOT EXISTS gps_logs (
  id            BIGSERIAL PRIMARY KEY,
  device_id     TEXT NOT NULL REFERENCES devices(device_id),
  timestamp     TIMESTAMPTZ NOT NULL,
  latitude      DOUBLE PRECISION,
  longitude     DOUBLE PRECISION,
  altitude      REAL,       -- metres
  speed         REAL,       -- mph
  heading       REAL,       -- degrees
  satellites    INTEGER,
  max_g_force   REAL,
  max_lateral_g REAL,
  rms_vibration REAL,
  avg_g_force   REAL,
  gps_valid     BOOLEAN NOT NULL DEFAULT true,
  UNIQUE (device_id, timestamp)
);

CREATE INDEX IF NOT EXISTS idx_gps_device_time
  ON gps_logs (device_id, timestamp);

CREATE INDEX IF NOT EXISTS idx_gps_valid
  ON gps_logs (device_id, gps_valid, timestamp);

-- ============================================================
-- trip_metrics
-- ============================================================
CREATE TABLE IF NOT EXISTS trip_metrics (
  id                 BIGSERIAL PRIMARY KEY,
  device_id          TEXT NOT NULL REFERENCES devices(device_id),
  date               DATE NOT NULL,
  total_distance     REAL,      -- miles
  top_speed          REAL,      -- mph
  zero_to_60         REAL,      -- seconds
  zero_to_100        REAL,      -- seconds
  quarter_mile       REAL,      -- seconds
  quarter_trap       REAL,      -- mph
  peak_accel_g       REAL,
  peak_braking_g     REAL,
  peak_lateral_g     REAL,
  seconds_under_30   INTEGER,   -- speed band time (mph ranges)
  seconds_30_to_60   INTEGER,
  seconds_60_to_100  INTEGER,
  seconds_over_100   INTEGER,
  moving_seconds     INTEGER,
  stationary_seconds INTEGER,
  UNIQUE (device_id, date)
);

-- ============================================================
-- Leaderboard view (convenience — mirrors spec section 7.3)
-- ============================================================
CREATE OR REPLACE VIEW leaderboard AS
SELECT
  d.name              AS driver,
  d.car,
  tm.date,
  tm.zero_to_60,
  tm.top_speed,
  tm.peak_lateral_g,
  tm.quarter_mile,
  ROUND(
    (100 - (AVG(gl.rms_vibration) * 100))::numeric,
    1
  )                   AS smoothness_score
FROM trip_metrics tm
JOIN devices  d  ON d.device_id  = tm.device_id
JOIN gps_logs gl ON gl.device_id = tm.device_id
  AND gl.timestamp::date = tm.date
  AND gl.gps_valid = true
GROUP BY
  d.name, d.car, tm.date,
  tm.zero_to_60, tm.top_speed, tm.peak_lateral_g, tm.quarter_mile
ORDER BY tm.zero_to_60 ASC NULLS LAST;
