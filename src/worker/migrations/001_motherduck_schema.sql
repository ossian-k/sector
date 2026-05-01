-- GPS Data Logger — MotherDuck schema
--
-- Run this ONCE manually in the MotherDuck web UI query editor.
-- This file is NOT applied by the Worker or wrangler — it is a manual
-- one-time setup step.
--
-- MotherDuck UI: https://app.motherduck.com → Query editor → paste and run.

-- ============================================================
-- devices
-- ============================================================
CREATE TABLE IF NOT EXISTS devices (
  id         INTEGER PRIMARY KEY,
  device_id  VARCHAR NOT NULL,
  mac        VARCHAR,
  first_seen TIMESTAMP DEFAULT now(),
  last_seen  TIMESTAMP DEFAULT now(),
  UNIQUE (device_id, mac)
);

-- ============================================================
-- gps_logs
-- ============================================================
CREATE TABLE IF NOT EXISTS gps_logs (
  id              INTEGER PRIMARY KEY,
  device_id       VARCHAR,
  seq             BIGINT NOT NULL,
  timestamp       TIMESTAMP,
  latitude        DOUBLE,            -- coordinate precision requires DOUBLE
  longitude       DOUBLE,
  altitude        FLOAT,             -- metres
  speed           FLOAT,             -- mph
  heading         FLOAT,             -- degrees
  satellites      INTEGER,
  hdop            FLOAT,             -- horizontal dilution of precision (-1 if unavailable)
  max_g_force     FLOAT,
  max_lateral_g   FLOAT,
  rms_vibration   FLOAT,
  avg_g_force     FLOAT,
  gps_valid       BOOLEAN,           -- stored as 0/1 in D1, cast on insert
  avg_x           FLOAT,             -- average raw longitudinal axis G (device frame)
  avg_y           FLOAT,             -- average raw lateral axis G (device frame)
  avg_z           FLOAT,             -- average raw vertical axis G (device frame)
  gyro_x          FLOAT,             -- average raw remapped gyro X (deg/s)
  gyro_y          FLOAT,             -- average raw remapped gyro Y (deg/s)
  gyro_z          FLOAT,             -- average raw remapped gyro Z (deg/s)
  longitudinal_g  FLOAT,             -- orientation-corrected longitudinal acceleration (G)
  lateral_g       FLOAT,             -- orientation-corrected lateral acceleration (G)
  vertical_g      FLOAT,             -- orientation-corrected vertical acceleration (G)
  yaw_rate_dps    FLOAT,             -- corrected yaw rate (deg/s)
  mount_yaw_offset_deg FLOAT,        -- debug yaw component of the session mount estimate (deg)
  mount_roll_offset_deg FLOAT,       -- debug roll component of the session mount estimate (deg)
  mount_pitch_offset_deg FLOAT,      -- debug pitch component of the session mount estimate (deg)
  mount_status_bits INTEGER,         -- session verification + calibration phase flags
  peak_jerk         FLOAT,           -- peak jerk magnitude (G/s) per record
  UNIQUE (device_id, seq, timestamp)
);

CREATE INDEX IF NOT EXISTS idx_gps_device_time
  ON gps_logs (device_id, timestamp);

CREATE INDEX IF NOT EXISTS idx_gps_device_seq
  ON gps_logs (device_id, seq);

CREATE INDEX IF NOT EXISTS idx_gps_valid
  ON gps_logs (device_id, gps_valid, timestamp);

-- ============================================================
-- trip_metrics
-- ============================================================
CREATE TABLE IF NOT EXISTS trip_metrics (
  id                       INTEGER PRIMARY KEY,
  device_id                VARCHAR,
  date                     DATE,     -- stored as YYYY-MM-DD text in D1, cast on insert
  total_distance           FLOAT,    -- miles
  top_speed                FLOAT,    -- mph
  zero_to_60               FLOAT,    -- seconds
  zero_to_100              FLOAT,    -- seconds
  quarter_mile             FLOAT,    -- seconds
  quarter_trap             FLOAT,    -- mph
  peak_accel_g             FLOAT,
  peak_braking_g           FLOAT,
  peak_lateral_g           FLOAT,
  peak_jerk                FLOAT,    -- G/s
  peak_throttle_aggression FLOAT,    -- mph/s
  mean_braking_jerk        FLOAT,    -- G/s, AVG rate of change of longitudinal_g when braking
  mean_accel_jerk          FLOAT,    -- G/s, AVG rate of change of longitudinal_g when accelerating
  mean_lateral_jerk        FLOAT,    -- G/s, AVG rate of change of lateral_g (steering smoothness)
  seconds_under_30         INTEGER,  -- speed band time (mph ranges)
  seconds_30_to_60         INTEGER,
  seconds_60_to_100        INTEGER,
  seconds_over_100         INTEGER,
  moving_seconds           INTEGER,
  stationary_seconds       INTEGER,
  UNIQUE (device_id, date)
);
