-- ============================================================
-- Sector — MotherDuck analytics macros
--
-- Run this whole file in MotherDuck to register the macros and rebuild the
-- derived tables. The Worker rebuilds the same tables per sync wave via
-- CREATE OR REPLACE TABLE ... AS SELECT * FROM macro().
--
-- ORDERING IS LOAD-BEARING. Each macro is defined and then IMMEDIATELY
-- materialised, in dependency order, because DuckDB binds a table macro's body
-- EAGERLY at CREATE MACRO time — not lazily at execution. trip_metrics() and
-- corners_detected() select FROM the gps_logs_corrected TABLE, and
-- corners_matched() selects FROM the corners_detected TABLE, so each upstream
-- table must already exist WITH ITS CURRENT COLUMN SET before the downstream
-- macro can even be created.
--
-- Concretely: adding a column to gps_logs is not enough. Until
-- gps_logs_corrected is re-materialised, it still has the old shape, and
-- `CREATE MACRO trip_metrics` fails with
--   Binder Error: Referenced column "peak_jerk_x" not found in FROM clause!
-- That is what this ordering prevents.
--
-- Dependency order:
--   1a. correction_settings        (tunables)
--   1b. stationary_episodes        <- gps_logs
--   1c. gyro_bias                  <- stationary_episodes
--   1d. mount_tilt_day             <- stationary_episodes
--   1e. mount_yaw(tilts)           <- gps_logs, gyro_bias
--   1e-bis. orientation_epochs     <- gps_logs, mount_tilt_day, mount_yaw
--   1e-ter. mount_tilt             <- stationary_episodes, mount_tilt_day,
--                                     orientation_epochs
--   1f. orientation_calibration    <- gyro_bias, mount_yaw, orientation_epochs,
--                                     mount_tilt
--                                     MATERIALISED as a table here
--   1g. orientation_diagnostics    <- orientation_calibration (table)
--   1h. gps_logs_corrected         <- gps_logs, orientation_calibration (table)
--   2.  trip_metrics               <- gps_logs_corrected
--   3.  corners_detected           <- gps_logs_corrected
--   4.  corners_matched            <- corners_detected
--   5.  gps_tracks_display         <- gps_logs
--
-- Two of these are TABLES that downstream macros read as tables, so both must be
-- rebuilt in order on every sync wave: orientation_calibration first, then
-- gps_logs_corrected. sync.js does this — if you add another such table, add it
-- there too or newly synced sessions will silently use a stale calibration.
-- ============================================================


-- ============================================================
-- Macros 1a-1g: server-side mount correction
--
-- Replaces the original single-CTE correction. The old estimator recovered
-- mount yaw as atan2(CORR(gyro_z, avg_x), CORR(gyro_z, avg_y)). CORR divides
-- each argument by its own standard deviation, so that expression is really
-- atan2(cov_x/sd_x, cov_y/sd_y) — the two components of the angle scaled by
-- DIFFERENT numbers, which is not a rotation. It inflated the recovered angle
-- by sd_y/sd_x, measured 1.78-3.03 across this fleet. It also corrected in 2D
-- only (subtract a per-day median offset, rotate in the xy-plane), so a tilted
-- mount kept leaking gravity into the horizontal plane, and it ignored
-- per-device accelerometer scale error entirely.
--
-- Measured against the old estimator on 2026-08-16, whole fleet, before cutover:
--
--   row preservation   7,982,269 = 7,982,269, zero device-days dropped
--   regression gain    0.86-1.08 on every accepted day. This is a physical unit
--                      check, not a fit statistic: both sides of the regression
--                      are accelerations in G, so ||b|| must be ~1. A
--                      misspecified levelling, a sign error, or a bad gyro bias
--                      all move it off unity.
--   yaw stability      rigid mounts (car1/car2/car3, known not to have
--                      moved over 2026-05-23..31) now spread 2.3-3.4 deg
--                      day-to-day, against 4.8-6.2 deg under the old estimator.
--   stop residual      median |corrected horizontal| at genuine stops improved
--                      on 21 of 31 device-days. Wins are large (car4
--                      0.071 -> 0.027 G, car1 0.046 -> 0.008 G); the six
--                      losses are all <= 0.005 G.
--   vertical residual  0.001-0.014 G at stops. This is the gravity_scale term
--                      working: car3 reads 4% low and would otherwise sit
--                      ~0.04 G off zero.
--
-- Honest limit of that stop test: roll/pitch/gravity_scale are ESTIMATED from
-- stationary rows, so evaluating them on stationary rows is partly in-sample,
-- and a stop cannot test yaw at all (rotating a zero vector by any angle gives
-- zero). The yaw fix rests on the gain check and the stability numbers above,
-- plus the held-out RMSE comparison recorded in
-- IMU_ORIENTATION_CORRECTION_PLAN.md.
--
-- Coordinate contract. avg_x/y/z and gyro_x/y/z are REMAPPED SENSOR FRAME; a
-- level device at rest reads [0, 0, +1] G. The transform is applied in this
-- order and nowhere varied:
--   (a) divide by gravity_scale     accelerometer only, never the gyro
--   (b) level: roll phi about X, then pitch theta about Y
--   (c) rotate by yaw psi about Z into the vehicle frame
--   (d) subtract [0,0,1] G          only after (b) and (c)
--
-- Ordering is load-bearing, for the same eager-binding reason as the rest of
-- this file: each helper must exist before its callers.
-- ============================================================


-- ── Tunables ────────────────────────────────────────────────────────────────
-- Sized from the MEASURED rigid-mount noise floor, not from intuition. Three
-- devices whose mounts did not move over 2026-05-23..31 still showed 2.3-3.4
-- deg of day-to-day yaw spread, plus ~1-2 deg of roll spread from
-- route-correlated stop camber. A step threshold below those fires constantly
-- on stationary hardware.
--
-- tilt_step_threshold_deg is the total tilt change that counts on its own:
-- solid mounts reach 3.56 deg between anchor days, and the loose mount's
-- smallest change is 11.26 deg.
CREATE OR REPLACE MACRO correction_settings() AS TABLE
SELECT
  0.4    AS stationary_max_speed_mph,
  0.05   AS stationary_max_rms,
  0.15   AS stationary_max_g_deviation,   -- |‖a‖ - 1| bound while stopped
  1.5    AS stationary_max_gyro_dps,
  200    AS min_stationary_rows,          -- per device-day, for tilt + bias
  10.0   AS turn_min_speed_mph,
  5.0    AS turn_min_yaw_rate_dps,
  2000   AS min_turn_rows,
  0.85   AS min_regression_gain,          -- ‖b‖ must be ~1: both sides are in G
  1.15   AS max_regression_gain,
  0.60   AS min_regression_r2,
  4.0    AS yaw_step_threshold_deg,       -- > measured 2.3-3.4 deg rigid floor
  2.0    AS roll_step_threshold_deg,      -- > measured ~1-2 deg camber floor
  6.0    AS tilt_step_threshold_deg;


-- ── 1a. Stationary episodes ─────────────────────────────────────────────────
-- The independent population the whole estimator rests on. Missing GPS must not
-- masquerade as zero speed, hence the explicit gps_valid = 1.
--
-- The gyro gates are written as "NULL or within bound" rather than "NOT NULL
-- and within bound". Record v1 carries no gyro at all, so a strict NOT NULL
-- test silently excluded every v1 row from the gravity population — which cost
-- test1's 2026-03-30/31 days their roll/pitch/scale correction even though
-- their accelerometer data is perfectly usable. Yaw still requires the gyro and
-- is simply not estimated for v1; see mount_yaw() below.
CREATE OR REPLACE MACRO stationary_episodes() AS TABLE
SELECT
  g.device_id,
  g.timestamp::DATE AS day,
  g.timestamp,
  g.avg_x, g.avg_y, g.avg_z,
  g.gyro_x, g.gyro_y, g.gyro_z
FROM gps_logs g
CROSS JOIN correction_settings() s
WHERE g.gps_valid = 1
  AND g.speed < s.stationary_max_speed_mph
  AND g.avg_x IS NOT NULL AND g.avg_y IS NOT NULL AND g.avg_z IS NOT NULL
  AND g.rms_vibration < s.stationary_max_rms
  AND ABS(SQRT(g.avg_x*g.avg_x + g.avg_y*g.avg_y + g.avg_z*g.avg_z) - 1.0)
        < s.stationary_max_g_deviation
  AND (g.gyro_x IS NULL OR ABS(g.gyro_x) < s.stationary_max_gyro_dps)
  AND (g.gyro_y IS NULL OR ABS(g.gyro_y) < s.stationary_max_gyro_dps)
  AND (g.gyro_z IS NULL OR ABS(g.gyro_z) < s.stationary_max_gyro_dps);


-- ── 1b. Gyro bias ───────────────────────────────────────────────────────────
-- Robust medians per device-day, with a device-level fallback. Never silently
-- zero: the source is recorded so a fallback is visible downstream. MEDIAN
-- skips NULLs, so a v1 device-day yields NULL bias rather than a wrong one.
CREATE OR REPLACE MACRO gyro_bias() AS TABLE
WITH day_level AS (
  SELECT device_id, day,
    MEDIAN(gyro_x) AS bias_x, MEDIAN(gyro_y) AS bias_y, MEDIAN(gyro_z) AS bias_z,
    COUNT(gyro_z)  AS stationary_rows
  FROM stationary_episodes()
  GROUP BY device_id, day
),
device_level AS (
  SELECT device_id,
    MEDIAN(gyro_x) AS bias_x, MEDIAN(gyro_y) AS bias_y, MEDIAN(gyro_z) AS bias_z,
    COUNT(gyro_z)  AS stationary_rows
  FROM stationary_episodes()
  GROUP BY device_id
)
SELECT
  d.device_id, d.day,
  CASE WHEN d.stationary_rows >= s.min_stationary_rows THEN d.bias_x ELSE v.bias_x END AS gyro_bias_x,
  CASE WHEN d.stationary_rows >= s.min_stationary_rows THEN d.bias_y ELSE v.bias_y END AS gyro_bias_y,
  CASE WHEN d.stationary_rows >= s.min_stationary_rows THEN d.bias_z ELSE v.bias_z END AS gyro_bias_z,
  d.stationary_rows,
  CASE
    WHEN d.stationary_rows >= s.min_stationary_rows THEN 'device_day'
    WHEN v.stationary_rows > 0                      THEN 'device_pooled'
    ELSE 'none'
  END                                                                                  AS gyro_bias_source
FROM day_level d
JOIN device_level v USING (device_id)
CROSS JOIN correction_settings() s;


-- ── 1c. Per-day tilt ────────────────────────────────────────────────────────
-- Each day's tilt from its own stationary rows, with no pooling. Separate from
-- mount_tilt() because deciding which days may share a pool needs the unpooled
-- values first. A day that is not `powered` has too few rows to be believed.
CREATE OR REPLACE MACRO mount_tilt_day() AS TABLE
WITH day_level AS (
  SELECT device_id, day,
    MEDIAN(avg_x) AS gx, MEDIAN(avg_y) AS gy, MEDIAN(avg_z) AS gz,
    COUNT(*) AS stop_rows,
    STDDEV(avg_y) AS spread_y, STDDEV(avg_x) AS spread_x
  FROM stationary_episodes()
  GROUP BY device_id, day
)
SELECT
  d.device_id, d.day, d.gx, d.gy, d.gz, d.stop_rows, d.spread_y, d.spread_x,
  d.stop_rows >= s.min_stationary_rows              AS powered,
  SQRT(gx*gx + gy*gy + gz*gz)                       AS gravity_scale,
  ATAN2(gy, gz)                                     AS roll_rad,
  ATAN2(-gx, SQRT(gy*gy + gz*gz))                   AS pitch_rad
FROM day_level d
CROSS JOIN correction_settings() s;


-- ── 1d. Yaw ─────────────────────────────────────────────────────────────────
-- The ordering — bias, then roll/pitch, then yaw — is NOT circular, and the
-- reason is load-bearing: yaw rate about the vehicle vertical axis is invariant
-- to the unknown yaw mount offset, because a rotation about Z cannot change a
-- vector's Z component. So once roll/pitch have levelled the frame, the levelled
-- gyro Z *is* the vehicle yaw rate, and the lateral reference is computable
-- before the yaw angle is known. Any implementation that needs yaw to compute
-- the yaw reference has a bug.
--
-- Gravity also resolves the Z-sign ambiguity in the same step, so an inverted
-- mount yields a correctly signed solution rather than a mirrored one.
--
-- Estimator: solve the full 2x2 normal equations for
--     a_lat_ref ~ b_x * x_level + b_y * y_level
-- then psi = atan2(-b_x, b_y). Neither atan2(CORR,..) nor a naive
-- atan2(COVAR,..) is correct — both ignore cov(x,y), and CORR additionally
-- divides out exactly the relative magnitude the angle depends on.
--
-- Record v1 has no gyro, so no yaw is produced for it. That is correct rather
-- than a gap: without a rate signal there is no independent reference to
-- regress against, and a fabricated angle would be worse than none.
--
-- The tilt to level with is passed in, as a list of {device_id, day,
-- gravity_scale, roll_rad, pitch_rad}: orientation_epochs() needs yaw from
-- per-day tilt, before mount_tilt() exists.
CREATE OR REPLACE MACRO mount_yaw(tilts) AS TABLE
WITH levelled AS (
  SELECT
    g.device_id, g.timestamp::DATE AS day, g.speed,
    -- Level the accelerometer: roll about X, then pitch about Y.
    ( g.avg_x / t.gravity_scale) * COS(t.pitch_rad)
      + (( g.avg_y / t.gravity_scale) * SIN(t.roll_rad)
       + ( g.avg_z / t.gravity_scale) * COS(t.roll_rad)) * SIN(t.pitch_rad)   AS lx,
    ( g.avg_y / t.gravity_scale) * COS(t.roll_rad)
      - ( g.avg_z / t.gravity_scale) * SIN(t.roll_rad)                        AS ly,
    -- Level the gyro identically. No gravity_scale: it is an accelerometer
    -- error and has no bearing on rate output. Z is the vehicle yaw rate.
    -(g.gyro_x - COALESCE(b.gyro_bias_x, 0.0)) * SIN(t.pitch_rad)
      + ((g.gyro_y - COALESCE(b.gyro_bias_y, 0.0)) * SIN(t.roll_rad)
       + (g.gyro_z - COALESCE(b.gyro_bias_z, 0.0)) * COS(t.roll_rad)) * COS(t.pitch_rad)  AS wz
  FROM gps_logs g
  JOIN (SELECT UNNEST(tilts, recursive := true)) t
    ON t.device_id = g.device_id AND t.day = g.timestamp::DATE
  LEFT JOIN gyro_bias() b ON b.device_id = g.device_id AND b.day = g.timestamp::DATE
  WHERE g.gps_valid = 1 AND g.avg_x IS NOT NULL AND g.gyro_x IS NOT NULL
),
turning AS (
  SELECT l.*,
    -- Vehicle lateral-acceleration reference from GPS speed and yaw rate.
    -- Shares NO input with the accelerometer path, which is what makes it a
    -- valid comparator. Bicycle-model approximation: neglects tyre slip angle.
    l.speed * 0.44704 * RADIANS(l.wz) / 9.80665 AS ref
  FROM levelled l
  CROSS JOIN correction_settings() s
  WHERE l.speed > s.turn_min_speed_mph
    AND ABS(l.wz) > s.turn_min_yaw_rate_dps
),
moments AS (
  SELECT device_id, day, COUNT(*) AS turn_rows,
    VAR_POP(lx) AS vxx, VAR_POP(ly) AS vyy, COVAR_POP(lx, ly) AS vxy,
    COVAR_POP(ref, lx) AS crx, COVAR_POP(ref, ly) AS cry, VAR_POP(ref) AS vrr,
    SUM(CASE WHEN wz > 0 THEN 1 ELSE 0 END) AS left_rows,
    SUM(CASE WHEN wz < 0 THEN 1 ELSE 0 END) AS right_rows
  FROM turning
  GROUP BY device_id, day
),
solved AS (
  SELECT *,
    (vxx*vyy - vxy*vxy)                                AS det,
    (vyy*crx - vxy*cry) / NULLIF(vxx*vyy - vxy*vxy, 0) AS bx,
    (vxx*cry - vxy*crx) / NULLIF(vxx*vyy - vxy*vxy, 0) AS by_
  FROM moments
)
SELECT
  device_id, day, turn_rows, left_rows, right_rows,
  DEGREES(ATAN2(-bx, by_))                          AS yaw_deg,
  ATAN2(-bx, by_)                                   AS yaw_rad,
  SQRT(bx*bx + by_*by_)                             AS regression_gain,
  (bx*crx + by_*cry) / NULLIF(vrr, 0)               AS regression_r2,
  -- Left/right balance: a day of only left turns cannot separate a genuine
  -- mount yaw from a systematic cornering asymmetry.
  LEAST(left_rows, right_rows) / NULLIF(GREATEST(left_rows, right_rows), 0)
                                                    AS turn_balance,
  -- Whether this day's own estimate can be believed. See the gain check in the
  -- comment on orientation_calibration() below.
  COALESCE(
        turn_rows       >= s.min_turn_rows
    AND regression_gain BETWEEN s.min_regression_gain AND s.max_regression_gain
    AND regression_r2   >= s.min_regression_r2,
    FALSE)                                          AS yaw_accepted
FROM solved CROSS JOIN correction_settings() s;


-- ── 1d-bis. Orientation epochs ──────────────────────────────────────────────
-- Which days share a mount position. Only anchors, days with their own good
-- tilt and yaw, are compared, each with the one before it. A change is either
-- roll AND yaw both moving, or total tilt moving further than a solid mount does.
--
-- A day strictly between two anchors that disagree gets a NULL epoch: the mount
-- moved somewhere in that gap and nothing says on which side of the day.
CREATE OR REPLACE MACRO orientation_epochs() AS TABLE
WITH anchors AS (
  SELECT t.device_id, t.day,
    DEGREES(t.roll_rad)       AS roll_deg,
    y.yaw_deg,
    -- Unit gravity vector, so the accelerometer scale cannot look like tilt.
    t.gx / t.gravity_scale    AS ux,
    t.gy / t.gravity_scale    AS uy,
    t.gz / t.gravity_scale    AS uz
  FROM mount_tilt_day() t
  JOIN mount_yaw((
    SELECT LIST({'device_id': device_id, 'day': day, 'gravity_scale': gravity_scale,
                 'roll_rad': roll_rad, 'pitch_rad': pitch_rad})
    FROM mount_tilt_day() WHERE powered
  )) y ON y.device_id = t.device_id AND y.day = t.day
  WHERE t.powered AND y.yaw_accepted
),
compared AS (
  SELECT device_id,
    LAG(day) OVER w AS prev_day,
    day             AS new_day,
    -- Wrap-safe circular differences, so 179 deg -> -179 deg reads as 2.
    ABS(((roll_deg - LAG(roll_deg) OVER w) + 540.0) % 360.0 - 180.0) AS roll_delta_deg,
    ABS(((yaw_deg  - LAG(yaw_deg)  OVER w) + 540.0) % 360.0 - 180.0) AS yaw_delta_deg,
    -- Clamped because rounding can push the dot product just past 1, which
    -- ACOS rejects (1.5) or turns into a NaN that exceeds any threshold (2.0).
    -- A device's first anchor has a NULL LAG. LEAST/GREATEST skip NULLs, so
    -- this nesting gives 0 and no boundary. Swapped, it would give 180 deg and
    -- a false boundary.
    DEGREES(ACOS(GREATEST(-1.0, LEAST(1.0,
      ux*LAG(ux) OVER w + uy*LAG(uy) OVER w + uz*LAG(uz) OVER w)))) AS tilt_delta_deg
  FROM anchors
  WINDOW w AS (PARTITION BY device_id ORDER BY day)
),
boundaries AS (
  SELECT device_id, prev_day, new_day
  FROM compared CROSS JOIN correction_settings() s
  WHERE (roll_delta_deg > s.roll_step_threshold_deg
         AND yaw_delta_deg > s.yaw_step_threshold_deg)
     OR tilt_delta_deg > s.tilt_step_threshold_deg
),
all_days AS (
  SELECT DISTINCT device_id, timestamp::DATE AS day FROM gps_logs
)
SELECT
  d.device_id, d.day,
  CASE WHEN COALESCE(BOOL_OR(d.day > b.prev_day AND d.day < b.new_day), FALSE) THEN NULL
       ELSE 1 + COUNT(*) FILTER (b.new_day <= d.day) END AS orientation_epoch,
  COALESCE(BOOL_OR(d.day = b.new_day), FALSE)            AS mount_change_detected
FROM all_days d
LEFT JOIN boundaries b ON b.device_id = d.device_id
GROUP BY d.device_id, d.day;


-- ── 1d-ter. Roll, pitch, and accelerometer scale ────────────────────────────
-- gravity_scale is the magnitude the stationary vector is normalised BY, and it
-- is kept rather than discarded. Measured across the fleet: car3 0.952-0.970
-- (-4%, stable), car2 1.013-1.027, car1 0.991-1.010 and drifting ~1.9% over
-- nine days. That is a ~6% spread between cars on every G metric, on a
-- leaderboard that ranks peak G.
--
-- It is also the discriminator between sensor drift and mount movement: ‖g‖ is
-- rotation-invariant, so it CANNOT move when a mount rotates. A change in
-- direction at constant magnitude is geometry; a change in magnitude is the
-- sensor. A piecewise-static model has no term for the latter.
--
-- A day with too few rows of its own borrows from its orientation epoch only,
-- never across a detected mount change. With a NULL epoch there is nothing to
-- borrow from: angles and scale are NULL and tilt_source is 'none'.
-- Only days with both their own tilt and an accepted yaw are compared, so a day
-- with good tilt but no accepted yaw can still be pooled with days from another
-- mount position.
CREATE OR REPLACE MACRO mount_tilt() AS TABLE
WITH epochs AS MATERIALIZED (SELECT * FROM orientation_epochs()),
epoch_level AS (
  SELECT e.device_id, e.orientation_epoch,
    MEDIAN(se.avg_x) AS gx, MEDIAN(se.avg_y) AS gy, MEDIAN(se.avg_z) AS gz
  FROM stationary_episodes() se
  JOIN epochs e ON e.device_id = se.device_id AND e.day = se.day
  WHERE e.orientation_epoch IS NOT NULL
  GROUP BY e.device_id, e.orientation_epoch
),
picked AS (
  SELECT d.device_id, d.day, d.stop_rows, d.spread_x, d.spread_y,
    CASE WHEN d.powered THEN d.gx ELSE v.gx END AS gx,
    CASE WHEN d.powered THEN d.gy ELSE v.gy END AS gy,
    CASE WHEN d.powered THEN d.gz ELSE v.gz END AS gz,
    CASE WHEN d.powered                 THEN 'device_day'
         WHEN v.device_id IS NOT NULL   THEN 'device_pooled'
         ELSE                                'none' END AS tilt_source
  FROM mount_tilt_day() d
  JOIN epochs e ON e.device_id = d.device_id AND e.day = d.day
  -- LEFT: a powered day with a NULL epoch has no pool but keeps its own tilt.
  LEFT JOIN epoch_level v
    ON v.device_id = e.device_id AND v.orientation_epoch = e.orientation_epoch
)
SELECT
  device_id, day, stop_rows, spread_x, spread_y, tilt_source,
  SQRT(gx*gx + gy*gy + gz*gz)                       AS gravity_scale,
  ATAN2(gy, gz)                                     AS roll_rad,
  ATAN2(-gx, SQRT(gy*gy + gz*gz))                   AS pitch_rad,
  DEGREES(ATAN2(gy, gz))                            AS roll_deg,
  DEGREES(ATAN2(-gx, SQRT(gy*gy + gz*gz)))          AS pitch_deg
FROM picked;


-- ── 1e. Calibration, confidence, and the fallback hierarchy ─────────────────
-- EVERY device-day present in gps_logs gets exactly one row here, including one
-- with no usable stationary data at all. Starting this macro FROM mount_tilt()
-- instead of from the full day list was a real defect found in validation: it
-- dropped three test1 device-days (142,614 rows) whose rows then arrived in the
-- corrected table with a NULL correction_status — silently uncorrected, which
-- is precisely what an explicit status column exists to prevent.
--
-- The gain check is the load-bearing acceptance test and it is free: ‖b‖ must be
-- ~1 because both sides of the regression are accelerations in G. A segment that
-- "corrects well" at a gain of 1.4 is misspecified, not merely uncertain.
CREATE OR REPLACE MACRO orientation_calibration() AS TABLE
WITH tilt AS MATERIALIZED (SELECT * FROM mount_tilt()),
-- Built in a CTE, not inline in the mount_yaw() argument. mount_tilt() reaches
-- mount_yaw() through orientation_epochs(), and DuckDB 2.x rejects a macro
-- nested inside its own argument as infinite recursion.
tilt_list AS MATERIALIZED (
  SELECT LIST({'device_id': device_id, 'day': day, 'gravity_scale': gravity_scale,
               'roll_rad': roll_rad, 'pitch_rad': pitch_rad}) AS tilts
  FROM tilt
),
base AS (
  SELECT
    a.device_id, a.day, a.orientation_epoch, a.mount_change_detected,
    t.roll_rad, t.pitch_rad, t.roll_deg, t.pitch_deg,
    t.gravity_scale, t.stop_rows, t.tilt_source,
    b.gyro_bias_x, b.gyro_bias_y, b.gyro_bias_z, b.gyro_bias_source,
    y.yaw_rad, y.yaw_deg, y.turn_rows, y.regression_gain, y.regression_r2, y.turn_balance,
    COALESCE(y.yaw_accepted, FALSE) AS yaw_accepted
  FROM orientation_epochs() a    -- one row for every device-day in gps_logs
  LEFT JOIN tilt t ON t.device_id = a.device_id AND t.day = a.day
  LEFT JOIN gyro_bias()  b ON b.device_id = a.device_id AND b.day = a.day
  LEFT JOIN mount_yaw((SELECT tilts FROM tilt_list)) y ON y.device_id = a.device_id AND y.day = a.day
),
-- Pooled yaw per orientation epoch, used only where a day's own estimate is
-- rejected. Bounded to accepted days so a bad day cannot poison the pool.
pooled AS (
  SELECT device_id, orientation_epoch, MEDIAN(yaw_rad) AS yaw_rad_pooled, COUNT(*) AS accepted_days
  FROM base WHERE yaw_accepted AND orientation_epoch IS NOT NULL
  GROUP BY device_id, orientation_epoch
)
SELECT
  j.device_id, j.day,
  -- Identity defaults so a day with no tilt is passed through unrotated and
  -- unscaled rather than turned into NULLs: a day with no stationary data, or a
  -- sparse one in the gap around a mount change. correction_status below is
  -- what makes that visible; it must never be read as "corrected".
  COALESCE(j.roll_rad,  0.0)                          AS roll_rad,
  COALESCE(j.pitch_rad, 0.0)                          AS pitch_rad,
  COALESCE(j.gravity_scale, 1.0)                      AS gravity_scale,
  j.roll_deg, j.pitch_deg,
  j.stop_rows,
  COALESCE(j.tilt_source, 'none')                     AS tilt_source,
  COALESCE(j.gyro_bias_x, 0.0)                        AS gyro_bias_x,
  COALESCE(j.gyro_bias_y, 0.0)                        AS gyro_bias_y,
  COALESCE(j.gyro_bias_z, 0.0)                        AS gyro_bias_z,
  COALESCE(j.gyro_bias_source, 'none')                AS gyro_bias_source,
  j.turn_rows, j.regression_gain, j.regression_r2, j.turn_balance,
  COALESCE(
    CASE WHEN j.yaw_accepted THEN j.yaw_rad END,
    p.yaw_rad_pooled,
    0.0
  )                                                   AS yaw_rad_applied,
  DEGREES(COALESCE(
    CASE WHEN j.yaw_accepted THEN j.yaw_rad END,
    p.yaw_rad_pooled,
    0.0
  ))                                                  AS yaw_deg_applied,
  j.yaw_deg                                           AS yaw_deg_raw,
  -- Four distinct outcomes, not two. 'yaw_unavailable' is levelled and scaled
  -- but unrotated; 'uncorrected' is neither rotated nor scaled, though a day in
  -- the gap around a mount change still has gyro bias removed. Collapsing them
  -- would hide the difference between "we know which way is down" and "we don't".
  CASE
    WHEN j.roll_rad IS NULL             THEN 'uncorrected'
    WHEN j.yaw_accepted                 THEN 'ok'
    WHEN p.yaw_rad_pooled IS NOT NULL   THEN 'fallback_device_pooled'
    ELSE                                     'yaw_unavailable'
  END                                                 AS correction_status,
  CASE
    -- Stationary rows exist, but the day sits in the gap around a mount change.
    WHEN j.roll_rad IS NULL AND j.orientation_epoch IS NULL AND j.stop_rows > 0
                                        THEN 'identity_mount_change_ambiguous'
    WHEN j.roll_rad IS NULL             THEN 'identity_no_stationary_data'
    WHEN j.yaw_accepted                 THEN 'device_day_regression'
    WHEN p.yaw_rad_pooled IS NOT NULL   THEN 'device_pooled_median'
    ELSE                                     'level_only_no_yaw'
  END                                                 AS correction_source,
  -- Diagnostic only, not a gate. Distance of this day's tilt from the median
  -- across the days of its orientation epoch. Above roll_step_threshold_deg it
  -- is a mount-change CANDIDATE, to be corroborated before it is believed — a
  -- stable-but-biased estimator must not be its own ground truth.
  CASE WHEN j.orientation_epoch IS NOT NULL THEN
    ABS(j.roll_deg - MEDIAN(j.roll_deg) OVER (PARTITION BY j.device_id, j.orientation_epoch))
  END                                                 AS roll_step_deg,
  CASE WHEN j.orientation_epoch IS NOT NULL THEN
    ABS(j.yaw_deg  - MEDIAN(j.yaw_deg)  OVER (PARTITION BY j.device_id, j.orientation_epoch))
  END                                                 AS yaw_step_deg,
  j.orientation_epoch, j.mount_change_detected
FROM base j
LEFT JOIN pooled p
  ON p.device_id = j.device_id AND p.orientation_epoch = j.orientation_epoch;


-- Materialised deliberately. It is one row per device-day (tens of rows), but
-- building it scans gps_logs several times through the helper chain. Every
-- consumer below reads the TABLE, so that cost is paid once per sync wave
-- rather than once per consumer. sync.js rebuilds this FIRST.
CREATE OR REPLACE TABLE orientation_calibration AS SELECT * FROM orientation_calibration();


-- ── 1f. Diagnostics ─────────────────────────────────────────────────────────
-- Every active device, not a hard-coded list. gravity_scale and regression_gain
-- are the two self-validating quantities: both have a known correct value, so
-- they are the cheapest alerting signals here.
CREATE OR REPLACE MACRO orientation_diagnostics() AS TABLE
SELECT
  device_id, day,
  roll_deg, pitch_deg, yaw_deg_applied, yaw_deg_raw,
  gravity_scale,
  -- ‖g‖ is rotation-invariant, so its drift is the SENSOR, never the mount.
  gravity_scale - MEDIAN(gravity_scale) OVER (PARTITION BY device_id) AS gravity_scale_drift,
  regression_gain, regression_r2, turn_balance,
  stop_rows, turn_rows,
  gyro_bias_x, gyro_bias_y, gyro_bias_z, gyro_bias_source, tilt_source,
  roll_step_deg, yaw_step_deg,
  correction_status, correction_source,
  orientation_epoch, mount_change_detected
FROM orientation_calibration;


-- ── 1g. Apply the transform ─────────────────────────────────────────────────
-- Row-preserving by construction: LEFT JOIN from gps_logs, so every source row
-- appears exactly once and carries an explicit correction_status. Verified
-- 2026-08-16 at 7,982,269 = 7,982,269.
CREATE OR REPLACE MACRO gps_logs_corrected() AS TABLE
-- Defence in depth at the join. orientation_calibration is a separate TABLE
-- with its own rebuild, so a device-day can reach this macro before its
-- calibration row exists — which is exactly the ordering slip behind the
-- 829k-row incident, and which we reproduced by hand when re-running only part
-- of this file. A bare LEFT JOIN would then feed NULL into every expression
-- below and publish a row carrying no correction AND no explanation, because
-- NULL cannot distinguish "not computed yet" from "broken".
--
-- Coalescing to the identity transform (no rotation, unit scale, zero bias)
-- plus an explicit status makes that case self-describing instead. It is a
-- no-op whenever the calibration row exists, so healthy data is byte-identical
-- — this only converts a silent failure into a loud one.
WITH cal AS (
  SELECT
    g.*,
    COALESCE(c.roll_rad,           0.0)  AS roll_rad,
    COALESCE(c.pitch_rad,          0.0)  AS pitch_rad,
    COALESCE(c.yaw_rad_applied,    0.0)  AS yaw_rad_applied,
    COALESCE(c.gravity_scale,      1.0)  AS gravity_scale,
    COALESCE(c.gyro_bias_x,        0.0)  AS gyro_bias_x,
    COALESCE(c.gyro_bias_y,        0.0)  AS gyro_bias_y,
    COALESCE(c.gyro_bias_z,        0.0)  AS gyro_bias_z,
    COALESCE(c.yaw_deg_applied,    0.0)  AS yaw_deg_applied,
    COALESCE(c.tilt_source,      'none') AS tilt_source,
    COALESCE(c.gyro_bias_source, 'none') AS gyro_bias_source,
    -- Deliberately NOT one of orientation_calibration's own four statuses.
    -- Those describe a calibration that was attempted and reached some verdict.
    -- This one means no calibration row was found at all, which is an
    -- operational fault rather than a property of the data, and the two must
    -- stay distinguishable — collapsing them would hide a broken rebuild order
    -- inside a legitimate-looking 'uncorrected'.
    COALESCE(c.correction_status, 'no_calibration_row')          AS correction_status,
    COALESCE(c.correction_source, 'identity_no_calibration_row') AS correction_source,
    -- Left nullable on purpose: these are diagnostics, and a fabricated number
    -- is worse than an absent one.
    c.roll_deg, c.pitch_deg, c.regression_gain, c.regression_r2,
    c.stop_rows, c.turn_rows, c.turn_balance,
    c.roll_step_deg, c.yaw_step_deg
  FROM gps_logs g
  LEFT JOIN orientation_calibration c
    ON c.device_id = g.device_id AND c.day = g.timestamp::DATE
),
lv AS (
  SELECT
    j.*,
    -- (a) scale, (b) level: roll about X then pitch about Y
    (j.avg_x / j.gravity_scale) * COS(j.pitch_rad)
      + ((j.avg_y / j.gravity_scale) * SIN(j.roll_rad)
       + (j.avg_z / j.gravity_scale) * COS(j.roll_rad)) * SIN(j.pitch_rad)    AS lx,
    (j.avg_y / j.gravity_scale) * COS(j.roll_rad)
      - (j.avg_z / j.gravity_scale) * SIN(j.roll_rad)                         AS ly,
    -(j.avg_x / j.gravity_scale) * SIN(j.pitch_rad)
      + ((j.avg_y / j.gravity_scale) * SIN(j.roll_rad)
       + (j.avg_z / j.gravity_scale) * COS(j.roll_rad)) * COS(j.pitch_rad)    AS lz,
    -- gyro, bias-corrected then levelled (no gravity_scale)
    (j.gyro_x - j.gyro_bias_x) * COS(j.pitch_rad)
      + ((j.gyro_y - j.gyro_bias_y) * SIN(j.roll_rad)
       + (j.gyro_z - j.gyro_bias_z) * COS(j.roll_rad)) * SIN(j.pitch_rad)     AS wx,
    (j.gyro_y - j.gyro_bias_y) * COS(j.roll_rad)
      - (j.gyro_z - j.gyro_bias_z) * SIN(j.roll_rad)                          AS wy,
    -(j.gyro_x - j.gyro_bias_x) * SIN(j.pitch_rad)
      + ((j.gyro_y - j.gyro_bias_y) * SIN(j.roll_rad)
       + (j.gyro_z - j.gyro_bias_z) * COS(j.roll_rad)) * COS(j.pitch_rad)     AS wz,
    -- peak-jerk vector, levelled. No gravity_scale and no gravity subtraction:
    -- it is already a difference, so gravity cancelled when it was formed.
    (j.peak_jerk_x) * COS(j.pitch_rad)
      + ((j.peak_jerk_y) * SIN(j.roll_rad)
       + (j.peak_jerk_z) * COS(j.roll_rad)) * SIN(j.pitch_rad)                AS jx,
    (j.peak_jerk_y) * COS(j.roll_rad) - (j.peak_jerk_z) * SIN(j.roll_rad)     AS jy,
    -(j.peak_jerk_x) * SIN(j.pitch_rad)
      + ((j.peak_jerk_y) * SIN(j.roll_rad)
       + (j.peak_jerk_z) * COS(j.roll_rad)) * COS(j.pitch_rad)                AS jz
  FROM cal j
)
SELECT
  -- yaw_rate_dps is EXCLUDEd from the passthrough and republished below from the
  -- rotated gyro, so downstream consumers keep one stable semantic input across
  -- all three record versions. On v3 the source column is NULL; on v1/v2 it was
  -- gyro_z minus an on-device bias and was never rotated.
  lv.* EXCLUDE (lx, ly, lz, wx, wy, wz, jx, jy, jz,
                roll_rad, pitch_rad, yaw_rad_applied, yaw_rate_dps),
  -- (c) yaw into the vehicle frame, then (d) subtract gravity.
  ROUND(( COS(lv.yaw_rad_applied) * lv.lx + SIN(lv.yaw_rad_applied) * lv.ly)::NUMERIC, 4)
                                                    AS corrected_longitudinal_g,
  ROUND((-SIN(lv.yaw_rad_applied) * lv.lx + COS(lv.yaw_rad_applied) * lv.ly)::NUMERIC, 4)
                                                    AS corrected_lateral_g,
  ROUND((lv.lz - 1.0)::NUMERIC, 4)                  AS corrected_vertical_g,
  -- Rotated vehicle Z rate, published under the record-v1/v2 column name so
  -- corners_detected() keeps a stable semantic input even though record v3 no
  -- longer stores the field. A yaw rotation cannot change a Z component, so this
  -- is exactly the levelled gyro Z.
  ROUND(lv.wz::NUMERIC, 4)                          AS yaw_rate_dps,
  ROUND(( COS(lv.yaw_rad_applied) * lv.jx + SIN(lv.yaw_rad_applied) * lv.jy)::NUMERIC, 3)
                                                    AS corrected_peak_jerk_long,
  ROUND((-SIN(lv.yaw_rad_applied) * lv.jx + COS(lv.yaw_rad_applied) * lv.jy)::NUMERIC, 3)
                                                    AS corrected_peak_jerk_lat,
  -- Vertical jerk is road/suspension rather than driver input — the separation
  -- the stored ARROW makes possible and a stored magnitude would not. Note the
  -- selection caveat in IMU_ORIENTATION_CORRECTION_PLAN.md: firmware picks the
  -- step maximising the full 3D ||da||, so this decomposition is exact for the
  -- step that was kept but does not make the horizontal channel a true peak.
  ROUND(lv.jz::NUMERIC, 3)                          AS corrected_peak_jerk_vert,
  -- accel_path passes through unrotated: it is already mount-independent, and
  -- rotating a distance would be meaningless.
  lv.accel_path                                     AS accel_path_g,
  DEGREES(lv.roll_rad)                              AS applied_roll_deg,
  DEGREES(lv.pitch_rad)                             AS applied_pitch_deg,
  DEGREES(lv.yaw_rad_applied)                       AS applied_yaw_deg
FROM lv;


CREATE OR REPLACE TABLE gps_logs_corrected AS SELECT * FROM gps_logs_corrected();


CREATE OR REPLACE MACRO trip_metrics() AS TABLE
WITH settings AS (
  SELECT
    5.0 AS max_dt_sec,
    500.0 AS max_segment_dist_m,
    1.0 AS launch_start_speed_mph,
    60.0 AS zero_to_60_speed_mph,
    100.0 AS zero_to_100_speed_mph,
    402.336 AS quarter_mile_dist_m,
    30.0 AS band_30_mph,
    60.0 AS band_60_mph,
    100.0 AS band_100_mph
),

ordered AS (
  SELECT
    id,
    device_id,
    seq,
    timestamp::TIMESTAMP AS ts,
    timestamp::DATE      AS date,
    latitude,
    longitude,
    speed,
    gps_valid,
    max_g_force,
    ABS(corrected_lateral_g)         AS max_lateral_g,
    -- v3 ONLY. The v1/v2 peak_jerk scalar is deliberately not published, and
    -- deliberately not repaired — it is unrecoverable, for two independent
    -- reasons:
    --
    --   1. Overflow. Pre-2026-06-08 firmware packed it as
    --      (int16_t)(v * 1000.0f) with no saturation, so any window above
    --      32.767 G/s wrapped. On car1 2026-05-28, 59,969 of 347,314 records
    --      are NEGATIVE (min -32.768) — impossible for a magnitude, and direct
    --      evidence that 17% of windows overflowed. Commit 25f0312 changed the
    --      pack to * 10.0f; see archive/peak_jerk_integer_overflow_fix.md.
    --   2. Timebase. The old code divided by an unguarded millis() delta
    --      (accel.cpp guarded only `dtMs == 0`), so 1 ms of jitter inflates a
    --      step 20x. p99 sits at 31.4-32.0 on 21 of 23 device-days against a
    --      median of 4-5, which is that defect's signature.
    --
    -- A MAX() over that reads 32.77 on essentially every trip. NULL is the
    -- honest answer; the leaderboard renders a dash until v3 data accumulates.
    --
    -- No version CASE is needed: peak_jerk_x/y/z are non-NULL only on v3 rows
    -- and must never be backfilled from the v2 scalar (see
    -- motherduck_schema.sql), so this SQRT is NULL for v1/v2 by construction.
    --
    -- The norm is also a better quantity, not merely a replacement: it is
    -- rotation-invariant and gravity-free, where v2's peak_jerk was
    -- max |d||a_horiz||/dt| — a magnitude-of-derivative carrying uncorrectable
    -- tilt contamination. v3 firmware saturates rather than wraps and rejects
    -- implausible sample intervals, closing both defects above. Semantics
    -- therefore change at the v2/v3 boundary; that is intended.
    -- (The "no scalars" rule governs what FIRMWARE stores, while the mount
    -- transform is still unknown; deriving a norm server-side from a stored
    -- vector discards nothing.)
    SQRT(peak_jerk_x * peak_jerk_x
       + peak_jerk_y * peak_jerk_y
       + peak_jerk_z * peak_jerk_z)  AS peak_jerk,
    corrected_longitudinal_g         AS longitudinal_g,
    corrected_lateral_g              AS lateral_g,
    LAG(timestamp::TIMESTAMP) OVER w AS prev_ts,
    LAG(latitude)             OVER w AS prev_lat,
    LAG(longitude)            OVER w AS prev_lon,
    LAG(speed)                OVER w AS prev_speed,
    LAG(gps_valid)            OVER w AS prev_gps_valid,
    LAG(max_g_force)          OVER w AS prev_max_g_force,
    LAG(corrected_longitudinal_g) OVER w AS prev_longitudinal_g,
    LAG(corrected_lateral_g)      OVER w AS prev_lateral_g
  FROM gps_logs_corrected
  WINDOW w AS (
    PARTITION BY device_id, timestamp::DATE
    ORDER BY timestamp::TIMESTAMP, seq, id
  )
),

deltas AS (
  SELECT
    *,
    CASE
      WHEN prev_ts IS NULL THEN 0.0
      ELSE GREATEST(0.0, LEAST((epoch_ms(ts) - epoch_ms(prev_ts)) / 1000.0, s.max_dt_sec))
    END AS dt_sec,
    CASE
      WHEN prev_ts IS NULL
        OR prev_lat IS NULL
        OR prev_lon IS NULL
        OR gps_valid IS DISTINCT FROM TRUE
        OR prev_gps_valid IS DISTINCT FROM TRUE
      THEN NULL
      ELSE 2 * 6371000 * ASIN(SQRT(
        POWER(SIN(RADIANS(latitude  - prev_lat) / 2), 2) +
        COS(RADIANS(prev_lat)) * COS(RADIANS(latitude)) *
        POWER(SIN(RADIANS(longitude - prev_lon) / 2), 2)
      ))
    END AS dist_m_raw,
    peak_jerk AS peak_jerk_sample,
    CASE
      WHEN prev_longitudinal_g IS NULL OR dt_sec <= 0
        OR longitudinal_g >= 0 OR prev_longitudinal_g >= 0
      THEN NULL
      ELSE ABS(longitudinal_g - prev_longitudinal_g) / dt_sec
    END AS braking_jerk_sample,
    CASE
      WHEN prev_longitudinal_g IS NULL OR dt_sec <= 0
        OR longitudinal_g <= 0 OR prev_longitudinal_g <= 0
      THEN NULL
      ELSE ABS(longitudinal_g - prev_longitudinal_g) / dt_sec
    END AS accel_jerk_sample,
    CASE
      WHEN prev_lateral_g IS NULL OR dt_sec <= 0
      THEN NULL
      ELSE ABS(lateral_g - prev_lateral_g) / dt_sec
    END AS lateral_jerk_sample,
    CASE
      WHEN prev_speed IS NULL
        OR (epoch_ms(ts) - epoch_ms(prev_ts)) <= 0
        OR speed <= prev_speed THEN 0.0
      ELSE (speed - prev_speed) / ((epoch_ms(ts) - epoch_ms(prev_ts)) / 1000.0)
    END AS throttle_sample
  FROM ordered
  CROSS JOIN settings s
),

launch_starts AS (
  SELECT
    device_id,
    date,
    ts AS start_ts,
    ROW_NUMBER() OVER (PARTITION BY device_id, date ORDER BY ts)          AS launch_id,
    LEAD(ts)     OVER (PARTITION BY device_id, date ORDER BY ts)          AS next_start_ts
  FROM deltas
  CROSS JOIN settings s
  WHERE gps_valid IS TRUE
    AND speed < s.launch_start_speed_mph
    AND COALESCE(prev_speed, 9999.0) >= s.launch_start_speed_mph
),

launch_points AS (
  SELECT
    l.device_id,
    l.date,
    l.launch_id,
    l.start_ts,
    d.ts,
    d.speed,
    (epoch_ms(d.ts) - epoch_ms(l.start_ts)) / 1000.0 AS elapsed_sec,
    SUM(
      CASE
        WHEN d.dist_m_raw IS NOT NULL AND d.dist_m_raw < s.max_segment_dist_m THEN d.dist_m_raw
        ELSE 0.0
      END
    ) OVER (
      PARTITION BY l.device_id, l.date, l.launch_id
      ORDER BY d.ts, d.seq, d.id
      ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW
    ) AS cumulative_dist_m
  FROM launch_starts l
  CROSS JOIN settings s
  JOIN deltas d
    ON  d.device_id  = l.device_id
    AND d.date       = l.date
    AND d.gps_valid IS TRUE
    AND d.ts        >= l.start_ts
    AND (l.next_start_ts IS NULL OR d.ts < l.next_start_ts)
),

launch_results AS (
  SELECT
    device_id,
    date,
    launch_id,
    MIN(CASE WHEN speed >= s.zero_to_60_speed_mph  THEN elapsed_sec END) AS zero_to_60,
    MIN(CASE WHEN speed >= s.zero_to_100_speed_mph THEN elapsed_sec END) AS zero_to_100,
    MIN(CASE WHEN cumulative_dist_m >= s.quarter_mile_dist_m THEN elapsed_sec END) AS quarter_mile
  FROM launch_points
  CROSS JOIN settings s
  GROUP BY device_id, date, launch_id
),

quarter_traps AS (
  SELECT
    lp.device_id,
    lp.date,
    lp.launch_id,
    lp.speed AS quarter_trap,
    ROW_NUMBER() OVER (
      PARTITION BY lp.device_id, lp.date, lp.launch_id
      ORDER BY lp.ts, lp.speed
    ) AS rn
  FROM launch_points lp
  CROSS JOIN settings s
  JOIN launch_results lr
    ON  lr.device_id  = lp.device_id
    AND lr.date       = lp.date
    AND lr.launch_id  = lp.launch_id
  WHERE lr.quarter_mile IS NOT NULL
    AND lp.cumulative_dist_m >= s.quarter_mile_dist_m
),

best_launches AS (
  SELECT
    device_id,
    date,
    MIN(zero_to_60)  AS zero_to_60,
    MIN(zero_to_100) AS zero_to_100
  FROM launch_results
  GROUP BY device_id, date
),

best_quarters AS (
  SELECT
    lr.device_id,
    lr.date,
    lr.quarter_mile,
    qt.quarter_trap,
    ROW_NUMBER() OVER (
      PARTITION BY lr.device_id, lr.date
      ORDER BY lr.quarter_mile, qt.quarter_trap DESC
    ) AS rn
  FROM launch_results lr
  LEFT JOIN quarter_traps qt
    ON  qt.device_id = lr.device_id
    AND qt.date      = lr.date
    AND qt.launch_id = lr.launch_id
    AND qt.rn        = 1
  WHERE lr.quarter_mile IS NOT NULL
),

daily AS (
  SELECT
    device_id,
    date,
    COALESCE(SUM(CASE WHEN dist_m_raw IS NOT NULL AND dist_m_raw < s.max_segment_dist_m THEN dist_m_raw ELSE 0.0 END) / 1609.344, 0.0) AS total_distance,
    MAX(CASE WHEN gps_valid IS TRUE THEN speed END)                                              AS top_speed,
    MAX(COALESCE(max_g_force,   0.0))                                                            AS peak_accel_g,
    MAX(COALESCE(max_lateral_g, 0.0))                                                            AS peak_lateral_g,
    MAX(CASE WHEN longitudinal_g < 0 THEN ABS(longitudinal_g) ELSE 0.0 END)                     AS peak_braking_g,
    -- Not COALESCE(..., 0.0) like its neighbours: a trip with no v3 records
    -- must publish NULL, not a fabricated 0.0 that reads as a real measurement.
    -- MAX ignores NULLs, so a mixed v2/v3 trip still reports the v3 peak.
    MAX(peak_jerk_sample)                                                                        AS peak_jerk,
    AVG(braking_jerk_sample)                                                                     AS mean_braking_jerk,
    AVG(accel_jerk_sample)                                                                       AS mean_accel_jerk,
    AVG(lateral_jerk_sample)                                                                     AS mean_lateral_jerk,
    MAX(COALESCE(throttle_sample,      0.0))                                                     AS peak_throttle_aggression,
    CAST(ROUND(SUM(CASE WHEN gps_valid IS TRUE AND speed <  s.launch_start_speed_mph                                THEN dt_sec ELSE 0.0 END)) AS INTEGER) AS stationary_seconds,
    CAST(ROUND(SUM(CASE WHEN gps_valid IS TRUE AND speed >= s.launch_start_speed_mph                                THEN dt_sec ELSE 0.0 END)) AS INTEGER) AS moving_seconds,
    CAST(ROUND(SUM(CASE WHEN gps_valid IS TRUE AND speed >= s.launch_start_speed_mph AND speed <  s.band_30_mph    THEN dt_sec ELSE 0.0 END)) AS INTEGER) AS seconds_under_30,
    CAST(ROUND(SUM(CASE WHEN gps_valid IS TRUE AND speed >= s.band_30_mph          AND speed <  s.band_60_mph      THEN dt_sec ELSE 0.0 END)) AS INTEGER) AS seconds_30_to_60,
    CAST(ROUND(SUM(CASE WHEN gps_valid IS TRUE AND speed >= s.band_60_mph          AND speed <  s.band_100_mph     THEN dt_sec ELSE 0.0 END)) AS INTEGER) AS seconds_60_to_100,
    CAST(ROUND(SUM(CASE WHEN gps_valid IS TRUE AND speed >= s.band_100_mph                                     THEN dt_sec ELSE 0.0 END)) AS INTEGER) AS seconds_over_100
  FROM deltas
  CROSS JOIN settings s
  GROUP BY device_id, date
)

SELECT
  ROW_NUMBER() OVER (ORDER BY d.date, d.device_id) AS id,
  d.device_id,
  d.date,
  ROUND(d.total_distance, 2)                    AS total_distance,
  ROUND(COALESCE(d.top_speed,        0.0), 1)   AS top_speed,
  ROUND(COALESCE(bl.zero_to_60,      0.0), 2)   AS zero_to_60,
  ROUND(COALESCE(bl.zero_to_100,     0.0), 2)   AS zero_to_100,
  ROUND(COALESCE(bq.quarter_mile,    0.0), 2)   AS quarter_mile,
  ROUND(COALESCE(bq.quarter_trap,    0.0), 1)   AS quarter_trap,
  ROUND(d.peak_accel_g,              3)          AS peak_accel_g,
  ROUND(d.peak_braking_g,            3)          AS peak_braking_g,
  ROUND(d.peak_lateral_g,            3)          AS peak_lateral_g,
  ROUND(d.peak_jerk,                 2)          AS peak_jerk,
  ROUND(d.mean_braking_jerk,         3)          AS mean_braking_jerk,
  ROUND(d.mean_accel_jerk,           3)          AS mean_accel_jerk,
  ROUND(d.mean_lateral_jerk,         3)          AS mean_lateral_jerk,
  ROUND(d.peak_throttle_aggression,  2)          AS peak_throttle_aggression,
  d.seconds_under_30,
  d.seconds_30_to_60,
  d.seconds_60_to_100,
  d.seconds_over_100,
  d.moving_seconds,
  d.stationary_seconds
FROM daily d
LEFT JOIN best_launches bl ON bl.device_id = d.device_id AND bl.date = d.date
LEFT JOIN best_quarters bq ON bq.device_id = d.device_id AND bq.date = d.date AND bq.rn = 1
ORDER BY d.date, d.device_id;


CREATE OR REPLACE TABLE trip_metrics AS SELECT * FROM trip_metrics();


-- ============================================================
-- Macro 3: corners_detected
-- Detects per-device corners from gps_logs.
-- ============================================================

CREATE OR REPLACE MACRO corners_detected() AS TABLE
WITH
settings AS (
  SELECT
    15.0 AS min_speed_mph,
    2 AS yaw_smooth_rows,
    0.15 AS min_lateral_g,
    3.0 AS min_yaw_rate_with_lat_g,
    15.0 AS min_yaw_rate,
    4 AS corner_open_lookback_rows,
    2 AS corner_close_lookahead_rows,
    1.5 AS max_corner_gap_sec,
    5 AS min_corner_records,
    15.0 AS min_total_rotation_deg,
    5.0 AS min_sample_density_hz,
    0.90 AS apex_near_peak_frac
),

base AS (
  SELECT
    id,
    device_id,
    timestamp::TIMESTAMP                              AS ts,
    latitude,
    longitude,
    speed,
    heading,
    corrected_lateral_g                               AS lateral_g,
    corrected_longitudinal_g                          AS longitudinal_g,
    CASE
      WHEN corrected_longitudinal_g < 0 THEN ABS(corrected_longitudinal_g)
      ELSE 0
    END                                               AS braking_g,
    ABS(corrected_lateral_g)                          AS max_lateral_g,
    yaw_rate_dps,
    LAG(heading) OVER w                               AS prev_heading,
    -- Curvature proxy (∝ 1/turn_radius): a_lat = v²/R, so 1/R = a_lat/v².
    -- Used to pick the apex as the point of tightest curvature rather than
    -- of minimum speed — see apex_lat/apex_lon below. speed is mph; convert
    -- to m/s. NULLIF guards div-by-zero as defense in depth even though this
    -- CTE already filters speed > min_speed_mph.
    ABS(corrected_lateral_g)
      / NULLIF(POWER(speed * 0.44704, 2), 0)            AS curvature_proxy
  FROM gps_logs_corrected
  CROSS JOIN settings s
  WHERE gps_valid = 1
    AND speed > s.min_speed_mph
  WINDOW w AS (PARTITION BY device_id ORDER BY timestamp)
),

heading_deltas AS (
  SELECT
    *,
    CASE
      WHEN prev_heading IS NULL THEN NULL
      WHEN (heading - prev_heading) >  180 THEN (heading - prev_heading) - 360
      WHEN (heading - prev_heading) < -180 THEN (heading - prev_heading) + 360
      ELSE (heading - prev_heading)
    END                                               AS raw_heading_delta_deg
  FROM base
),

heading_smoothed AS (
  SELECT
    *,
    AVG(raw_heading_delta_deg) OVER (
      PARTITION BY device_id
      ORDER BY ts
      ROWS BETWEEN s.yaw_smooth_rows PRECEDING AND s.yaw_smooth_rows FOLLOWING
    )                                                 AS smoothed_heading_delta_deg,
    ABS(
      AVG(yaw_rate_dps) OVER (
        PARTITION BY device_id
        ORDER BY ts
        ROWS BETWEEN s.yaw_smooth_rows PRECEDING AND s.yaw_smooth_rows FOLLOWING
      )
    )                                                 AS heading_rate
  FROM heading_deltas
  CROSS JOIN settings s
),

flagged AS (
  SELECT
    *,
    CASE WHEN
      (ABS(lateral_g) > s.min_lateral_g AND heading_rate > s.min_yaw_rate_with_lat_g)
      OR heading_rate > s.min_yaw_rate
    THEN 1 ELSE 0 END                                 AS in_corner_raw
  FROM heading_smoothed
  CROSS JOIN settings s
  WHERE heading_rate IS NOT NULL
),

smoothed AS (
  SELECT
    *,
    MAX(in_corner_raw) OVER (
      PARTITION BY device_id
      ORDER BY ts
      ROWS BETWEEN s.corner_open_lookback_rows PRECEDING AND CURRENT ROW
    )                                                 AS corner_open,
    MAX(in_corner_raw) OVER (
      PARTITION BY device_id
      ORDER BY ts
      ROWS BETWEEN CURRENT ROW AND s.corner_close_lookahead_rows FOLLOWING
    )                                                 AS corner_close_pending,
    -- Direction of the nearest STRONGLY-qualifying sample (in_corner_raw=1)
    -- on either side, within the same bridge window. Scoped to in_corner_raw=1
    -- rows only, so a weak/noise wobble (which fails that threshold) is
    -- invisible here — IGNORE NULLS skips past it to the real qualifying
    -- sample on either side. Only a genuine, independently-qualifying
    -- direction reversal on both sides can produce disagreeing signs. Used
    -- below to stop the bridge from spanning a fast direction reversal (an
    -- S-bend) while still bridging brief noise within a single real corner.
    LAST_VALUE(
      CASE WHEN in_corner_raw = 1
           THEN NULLIF(SIGN(smoothed_heading_delta_deg), 0)
      END IGNORE NULLS
    ) OVER (
      PARTITION BY device_id
      ORDER BY ts
      ROWS BETWEEN s.corner_open_lookback_rows PRECEDING AND CURRENT ROW
    )                                                 AS corner_open_sign,
    FIRST_VALUE(
      CASE WHEN in_corner_raw = 1
           THEN NULLIF(SIGN(smoothed_heading_delta_deg), 0)
      END IGNORE NULLS
    ) OVER (
      PARTITION BY device_id
      ORDER BY ts
      ROWS BETWEEN CURRENT ROW AND s.corner_close_lookahead_rows FOLLOWING
    )                                                 AS corner_close_sign
  FROM flagged
  CROSS JOIN settings s
),

in_corner AS (
  SELECT
    *,
    CASE WHEN corner_open = 1 AND corner_close_pending = 1
     AND (
       corner_open_sign IS NULL
       OR corner_close_sign IS NULL
       OR corner_open_sign = corner_close_sign
     )
    THEN 1 ELSE 0 END                                 AS in_corner_final
  FROM smoothed
),

corner_starts AS (
  SELECT
    *,
    LAG(in_corner_final) OVER (
      PARTITION BY device_id
      ORDER BY ts
    )                                                 AS prev_in_corner_final,
    LAG(ts) OVER (
      PARTITION BY device_id
      ORDER BY ts
    )                                                 AS prev_ts,
    CASE
      WHEN in_corner_final = 1
       AND (
         COALESCE(LAG(in_corner_final) OVER (
           PARTITION BY device_id
           ORDER BY ts
         ), 0) = 0
         OR (
           LAG(ts) OVER (
           PARTITION BY device_id
             ORDER BY ts
           ) IS NOT NULL
           AND ABS(EPOCH(ts) - EPOCH(LAG(ts) OVER (
             PARTITION BY device_id
             ORDER BY ts
           ))) > s.max_corner_gap_sec
         )
       )
      THEN 1 ELSE 0
    END                                               AS start_of_corner
  FROM in_corner
  CROSS JOIN settings s
),

islands AS (
  SELECT
    *,
    SUM(start_of_corner)
      OVER (PARTITION BY device_id ORDER BY ts)       AS corner_group
  FROM corner_starts
  WHERE in_corner_final = 1
),

-- A single bridged island can still contain a mid-corner direction reversal
-- with NO gap between the two directions (the bridging-sign-guard above only
-- catches reversals separated by a brief dwell) — e.g. a fast sweeper flowing
-- straight into a hairpin. running_strong_sign tracks the most recent
-- independently-qualifying (in_corner_raw=1) direction seen so far in this
-- island; sub_group increments each time it flips. Split into three CTEs
-- because DuckDB does not allow nesting a window function inside another
-- window function's arguments.
islands_signed AS (
  SELECT
    *,
    LAST_VALUE(
      CASE WHEN in_corner_raw = 1
           THEN NULLIF(SIGN(smoothed_heading_delta_deg), 0)
      END IGNORE NULLS
    ) OVER (
      PARTITION BY device_id, corner_group
      ORDER BY ts
      ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW
    )                                                 AS running_strong_sign
  FROM islands
),

islands_prev_sign AS (
  SELECT
    *,
    LAG(running_strong_sign) OVER (
      PARTITION BY device_id, corner_group
      ORDER BY ts
    )                                                 AS prev_running_strong_sign
  FROM islands_signed
),

islands_subsplit AS (
  SELECT
    *,
    SUM(
      CASE WHEN running_strong_sign IS NOT NULL
            AND running_strong_sign <> prev_running_strong_sign
           THEN 1 ELSE 0 END
    ) OVER (
      PARTITION BY device_id, corner_group
      ORDER BY ts
    )                                                 AS sub_group
  FROM islands_prev_sign
),

-- Reabsorption guard: a sub_group split only "sticks" when BOTH resulting
-- pieces are independently substantial. Without this, any brief noise-sized
-- wobble at a corner's edge (too small to be its own corner) gets carved off
-- by the split above and silently dropped by the record/rotation floors
-- below, shaving its magnitude off the surviving piece and changing output
-- for corners that were never actually reversals. A fragment that fails the
-- floors on its own is folded into its nearest neighbour (previous in time,
-- falling back to next if it's the very first fragment in the island)
-- instead of being discarded, so the split fix is purely additive: it only
-- changes output where a genuine, independently-qualifying reversal exists.
fragment_stats AS (
  SELECT
    device_id, corner_group, sub_group,
    COUNT(*)                                          AS frag_record_count,
    SUM(ABS(smoothed_heading_delta_deg))              AS frag_total_rotation_deg
  FROM islands_subsplit
  GROUP BY device_id, corner_group, sub_group
),

fragment_flags AS (
  SELECT
    *,
    (frag_record_count       >= s.min_corner_records
     AND frag_total_rotation_deg >= s.min_total_rotation_deg)  AS frag_passes
  FROM fragment_stats
  CROSS JOIN settings s
),

fragment_final AS (
  SELECT
    *,
    COALESCE(
      LAST_VALUE(CASE WHEN frag_passes THEN sub_group END IGNORE NULLS)
        OVER (
          PARTITION BY device_id, corner_group
          ORDER BY sub_group
          ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW
        ),
      FIRST_VALUE(CASE WHEN frag_passes THEN sub_group END IGNORE NULLS)
        OVER (
          PARTITION BY device_id, corner_group
          ORDER BY sub_group
          ROWS BETWEEN CURRENT ROW AND UNBOUNDED FOLLOWING
        ),
      0
    )                                                 AS final_sub_group
  FROM fragment_flags
),

islands_final AS (
  SELECT
    isub.*,
    ff.final_sub_group
  FROM islands_subsplit isub
  JOIN fragment_final ff USING (device_id, corner_group, sub_group)
),

-- Apex = centroid of the samples at/near peak curvature, not a single
-- FIRST()-ranked row. A single max-curvature sample is unstable on flat,
-- gradual corners where many samples share near-equal curvature (it picks
-- essentially at random among them, sample to sample); averaging across the
-- plateau at the top of the curvature curve is stable there while degrading
-- to (effectively) the same point as a single max-pick on sharp corners
-- where the peak is narrow. group_max_curvature is scoped to the final
-- (post-reabsorption) sub-corner so a hairpin's two halves each get their
-- own apex.
islands_curv AS (
  SELECT
    *,
    MAX(curvature_proxy) OVER (
      PARTITION BY device_id, corner_group, final_sub_group
    )                                                 AS group_max_curvature
  FROM islands_final
),

islands_near_peak AS (
  SELECT
    *,
    (curvature_proxy >= s.apex_near_peak_frac * group_max_curvature) AS near_peak
  FROM islands_curv
  CROSS JOIN settings s
),

corners AS (
  SELECT
    device_id,
    ts::DATE                                          AS date,
    corner_group,
    final_sub_group,
    MIN(ts)                                           AS entry_time,
    MAX(ts)                                           AS exit_time,
    epoch_ms(MAX(ts)) - epoch_ms(MIN(ts))             AS duration_ms,
    (epoch_ms(MAX(ts)) - epoch_ms(MIN(ts))) / 1000.0  AS duration_sec_raw,
    COUNT(*)                                          AS record_count,
    FIRST(latitude ORDER BY ts)                       AS entry_lat,
    FIRST(longitude ORDER BY ts)                      AS entry_lon,
    -- Apex = centroid of the samples at/near peak curvature (max lateral_g /
    -- speed²), not minimum speed and not a single max-curvature row. The old
    -- min-speed proxy only pins a stable point when a driver brakes hard to
    -- a clear low; for a driver carrying speed through a long, shallow
    -- trough, the literal speed minimum is closer to noise than geometry.
    -- A single max-curvature FIRST() pick is itself unstable on flat,
    -- gradual corners with a wide plateau of near-equal curvature — it
    -- picks essentially at random among them, sample to sample. Averaging
    -- over near_peak rows (see islands_near_peak above) is stable there and
    -- degrades to effectively the same point on sharp corners where the
    -- peak is narrow. apex_speed_mph deliberately stays MIN(speed) below —
    -- it reports the minimum speed reached in the corner, not the speed at
    -- the apex location; the two may now describe different rows.
    AVG(CASE WHEN near_peak THEN latitude  END)       AS apex_lat,
    AVG(CASE WHEN near_peak THEN longitude END)       AS apex_lon,
    LAST(latitude ORDER BY ts)                        AS exit_lat,
    LAST(longitude ORDER BY ts)                       AS exit_lon,
    AVG(latitude)                                     AS corner_lat,
    AVG(longitude)                                    AS corner_lon,
    FIRST(speed ORDER BY ts)                          AS entry_speed_mph,
    MIN(speed)                                        AS apex_speed_mph,
    LAST(speed ORDER BY ts)                           AS exit_speed_mph,
    SUM(smoothed_heading_delta_deg)                   AS net_rotation_deg,
    -- Sum of magnitudes, not ABS(SUM(...)) — the old formula netted opposing
    -- rotation against itself, under-reporting steering effort on any corner
    -- with directional wobble. turn_direction (final SELECT) still derives
    -- from the signed net_rotation_deg, which is the right semantic for
    -- "which way did this corner turn" now that genuine reversals are split
    -- into their own corners by the bridging fix above.
    SUM(ABS(smoothed_heading_delta_deg))              AS total_rotation_deg,
    MAX(ABS(lateral_g))                               AS peak_lateral_g,
    MAX(ABS(longitudinal_g))                          AS peak_longitudinal_g,
    MAX(braking_g)                                    AS peak_braking_g,
    MAX(max_lateral_g)                                AS peak_max_lateral_g,
    STDDEV(speed)                                     AS speed_stddev,
    CASE
      WHEN (epoch_ms(MAX(ts)) - epoch_ms(MIN(ts))) > 0
      THEN COUNT(*) / ((epoch_ms(MAX(ts)) - epoch_ms(MIN(ts))) / 1000.0)
      ELSE COUNT(*)
    END                                               AS sample_density_hz
  FROM islands_near_peak
  GROUP BY device_id, ts::DATE, corner_group, final_sub_group
)

SELECT
  ROW_NUMBER() OVER (
    PARTITION BY device_id, date
    ORDER BY entry_time
  )                                                   AS corner_number,
  ROW_NUMBER() OVER (
    PARTITION BY device_id, date
    ORDER BY entry_time
  )                                                   AS route_corner_index,
  device_id,
  date,
  entry_time,
  exit_time,
  ROUND(duration_sec_raw, 1)                         AS duration_sec,
  record_count,
  CASE
    WHEN net_rotation_deg >= 0 THEN 'R'
    ELSE 'L'
  END                                                AS turn_direction,
  ROUND(entry_lat, 6)                                AS entry_lat,
  ROUND(entry_lon, 6)                                AS entry_lon,
  ROUND(apex_lat, 6)                                 AS apex_lat,
  ROUND(apex_lon, 6)                                 AS apex_lon,
  ROUND(exit_lat, 6)                                 AS exit_lat,
  ROUND(exit_lon, 6)                                 AS exit_lon,
  ROUND(corner_lat, 6)                               AS lat,
  ROUND(corner_lon, 6)                               AS lon,
  ROUND(entry_speed_mph, 1)                          AS entry_speed_mph,
  ROUND(apex_speed_mph, 1)                           AS apex_speed_mph,
  ROUND(exit_speed_mph, 1)                           AS exit_speed_mph,
  ROUND(total_rotation_deg, 1)                       AS total_rotation_deg,
  ROUND(peak_lateral_g, 3)                           AS peak_lateral_g,
  ROUND(peak_braking_g, 3)                           AS peak_braking_g,
  ROUND(peak_max_lateral_g, 3)                       AS peak_max_lateral_g,
  ROUND(speed_stddev, 1)                             AS speed_stddev,
  ROUND(sample_density_hz, 1)                        AS sample_density_hz
FROM corners
CROSS JOIN settings s
WHERE record_count       >= s.min_corner_records
  AND total_rotation_deg >= s.min_total_rotation_deg
  AND sample_density_hz  >= s.min_sample_density_hz
ORDER BY device_id, entry_time;


CREATE OR REPLACE TABLE corners_detected AS SELECT * FROM corners_detected();


-- ============================================================
-- Macro 4: corners_matched
-- Clusters corners_detected across devices by date.
-- Requires corners_detected table to be materialised first.
-- ============================================================

CREATE OR REPLACE MACRO corners_matched() AS TABLE
WITH RECURSIVE
settings AS (
  SELECT
    50 AS max_apex_dist_m,
    2  AS min_cars_required
),

nodes AS (
  SELECT
    ROW_NUMBER() OVER (
      ORDER BY date, device_id, corner_number
    )                                                AS node_id,
    *
  FROM corners_detected
),

candidate_links AS (
  SELECT
    a.node_id                                        AS node_a,
    b.node_id                                        AS node_b,
    a.date,
    a.device_id                                      AS device_a,
    b.device_id                                      AS device_b,
    2 * 6371000 * ASIN(SQRT(
      POWER(SIN(RADIANS(COALESCE(b.apex_lat, b.lat) - COALESCE(a.apex_lat, a.lat)) / 2), 2) +
      COS(RADIANS(COALESCE(a.apex_lat, a.lat))) * COS(RADIANS(COALESCE(b.apex_lat, b.lat))) *
      POWER(SIN(RADIANS(COALESCE(b.apex_lon, b.lon) - COALESCE(a.apex_lon, a.lon)) / 2), 2)
    ))                                               AS apex_dist_m
  FROM nodes a
  JOIN nodes b
    ON  a.date           = b.date
    AND a.device_id      < b.device_id
    AND a.turn_direction = b.turn_direction
),

valid_links AS (
  SELECT *
  FROM candidate_links
  CROSS JOIN settings s
  WHERE apex_dist_m <= s.max_apex_dist_m
),

edges AS (
  SELECT node_a AS src_node, node_b AS dst_node FROM valid_links
  UNION ALL
  SELECT node_b, node_a FROM valid_links
),

reachability AS (
  SELECT node_id AS seed_node, node_id AS reachable_node
  FROM nodes

  UNION

  SELECT
    r.seed_node,
    e.dst_node
  FROM reachability r
  JOIN edges e
    ON e.src_node = r.reachable_node
),

cluster_members AS (
  SELECT
    reachable_node                                    AS node_id,
    MIN(seed_node)                                    AS cluster_id
  FROM reachability
  GROUP BY reachable_node
),

cluster_stats AS (
  SELECT
    cm.cluster_id,
    n.date,
    AVG(COALESCE(n.apex_lat, n.lat))                  AS canonical_apex_lat,
    AVG(COALESCE(n.apex_lon, n.lon))                  AS canonical_apex_lon,
    AVG(n.route_corner_index)                         AS mean_route_corner_index,
    MIN(n.entry_time)                                 AS earliest_entry_time,
    COUNT(DISTINCT n.device_id)                       AS car_count
  FROM cluster_members cm
  JOIN nodes n
    ON n.node_id = cm.node_id
  GROUP BY cm.cluster_id, n.date
  HAVING COUNT(DISTINCT n.device_id) >= (SELECT min_cars_required FROM settings)
),

ranked_members AS (
  SELECT
    cs.cluster_id,
    cs.date,
    cs.canonical_apex_lat,
    cs.canonical_apex_lon,
    cs.mean_route_corner_index,
    cs.earliest_entry_time,
    cs.car_count,
    n.*,
    2 * 6371000 * ASIN(SQRT(
      POWER(SIN(RADIANS(cs.canonical_apex_lat - COALESCE(n.apex_lat, n.lat)) / 2), 2) +
      COS(RADIANS(COALESCE(n.apex_lat, n.lat))) * COS(RADIANS(cs.canonical_apex_lat)) *
      POWER(SIN(RADIANS(cs.canonical_apex_lon - COALESCE(n.apex_lon, n.lon)) / 2), 2)
    ))                                               AS cluster_apex_dist_m,
    ROW_NUMBER() OVER (
      PARTITION BY cs.cluster_id, n.device_id
      ORDER BY
        2 * 6371000 * ASIN(SQRT(
          POWER(SIN(RADIANS(cs.canonical_apex_lat - COALESCE(n.apex_lat, n.lat)) / 2), 2) +
          COS(RADIANS(COALESCE(n.apex_lat, n.lat))) * COS(RADIANS(cs.canonical_apex_lat)) *
          POWER(SIN(RADIANS(cs.canonical_apex_lon - COALESCE(n.apex_lon, n.lon)) / 2), 2)
        )),
        ABS(n.route_corner_index - cs.mean_route_corner_index),
        n.entry_time
    )                                                AS cluster_rank
  FROM cluster_stats cs
  JOIN cluster_members cm
    ON cm.cluster_id = cs.cluster_id
  JOIN nodes n
    ON  n.node_id = cm.node_id
    AND n.date    = cs.date
),

deduped AS (
  SELECT *
  FROM ranked_members
  WHERE cluster_rank = 1
),

canonical_clusters AS (
  SELECT
    cluster_id,
    date,
    canonical_apex_lat,
    canonical_apex_lon,
    mean_route_corner_index,
    earliest_entry_time,
    COUNT(DISTINCT device_id)                         AS car_count
  FROM deduped
  GROUP BY
    cluster_id,
    date,
    canonical_apex_lat,
    canonical_apex_lon,
    mean_route_corner_index,
    earliest_entry_time
  HAVING COUNT(DISTINCT device_id) >= (SELECT min_cars_required FROM settings)
),

final_rows AS (
  SELECT
    cc.cluster_id,
    cc.date,
    cc.canonical_apex_lat,
    cc.canonical_apex_lon,
    cc.mean_route_corner_index,
    cc.earliest_entry_time,
    cc.car_count,
    d.device_id,
    d.corner_number,
    d.route_corner_index,
    d.turn_direction,
    d.entry_time,
    d.exit_time,
    d.duration_sec,
    d.record_count,
    d.entry_lat,
    d.entry_lon,
    d.apex_lat,
    d.apex_lon,
    d.exit_lat,
    d.exit_lon,
    d.lat,
    d.lon,
    d.entry_speed_mph,
    d.apex_speed_mph,
    d.exit_speed_mph,
    d.speed_stddev,
    d.sample_density_hz,
    d.total_rotation_deg,
    d.peak_lateral_g,
    d.peak_braking_g,
    d.peak_max_lateral_g,
    d.cluster_apex_dist_m
  FROM canonical_clusters cc
  JOIN deduped d
    ON  d.cluster_id = cc.cluster_id
    AND d.date       = cc.date
)

SELECT
  ROW_NUMBER() OVER (
    PARTITION BY date
    ORDER BY mean_route_corner_index, earliest_entry_time, cluster_id
  )                                                  AS canonical_corner_number,
  cluster_id,
  earliest_entry_time                                AS canonical_entry_time,
  car_count,
  date,
  ROUND(canonical_apex_lat, 6)                       AS canonical_apex_lat,
  ROUND(canonical_apex_lon, 6)                       AS canonical_apex_lon,
  device_id,
  corner_number,
  route_corner_index,
  turn_direction,
  entry_time,
  exit_time,
  ROUND(duration_sec, 1)                             AS duration_sec,
  record_count,
  ROUND(entry_lat, 6)                                AS entry_lat,
  ROUND(entry_lon, 6)                                AS entry_lon,
  ROUND(apex_lat, 6)                                 AS apex_lat,
  ROUND(apex_lon, 6)                                 AS apex_lon,
  ROUND(exit_lat, 6)                                 AS exit_lat,
  ROUND(exit_lon, 6)                                 AS exit_lon,
  ROUND(lat, 6)                                      AS lat,
  ROUND(lon, 6)                                      AS lon,
  ROUND(entry_speed_mph, 1)                          AS entry_speed_mph,
  ROUND(apex_speed_mph, 1)                           AS apex_speed_mph,
  ROUND(exit_speed_mph, 1)                           AS exit_speed_mph,
  ROUND(speed_stddev, 1)                             AS speed_stddev,
  ROUND(sample_density_hz, 1)                        AS sample_density_hz,
  ROUND(total_rotation_deg, 1)                       AS total_rotation_deg,
  ROUND(peak_lateral_g, 3)                           AS peak_lateral_g,
  ROUND(peak_braking_g, 3)                           AS peak_braking_g,
  ROUND(peak_max_lateral_g, 3)                       AS peak_max_lateral_g,
  ROUND(cluster_apex_dist_m, 1)                      AS cluster_apex_dist_m
FROM final_rows
ORDER BY date, canonical_corner_number, device_id;


CREATE OR REPLACE TABLE corners_matched AS SELECT * FROM corners_matched();


-- ============================================================
-- Macro 5: gps_tracks_display
-- Builds simplified per-device display tracks for the map.
-- Display-only derivative of gps_logs.
-- ============================================================

-- Ramer-Douglas-Peucker simplification via WITH RECURSIVE.
-- Perpendicular distance is computed in metric space: longitude differences
-- are scaled by cos(avg_lat) before the cross-product, matching the effect
-- of ST_Transform→EPSG:3857.  Tolerance is in metres.
-- Consecutive duplicate coordinates are stripped first, then the stream is
-- subsampled to every 3rd point before RDP (~3.3 Hz effective) to keep
-- query time within MotherDuck's pg-wire connection window.
-- NOTE: ST_Simplify cannot be used here — MotherDuck blocks spatial extension
-- autoinstall over the pg wire protocol used by the Cloudflare Worker.
CREATE OR REPLACE MACRO gps_tracks_display() AS TABLE
WITH RECURSIVE
settings AS (
  SELECT
    1.0 AS tol_m,
    0.5 AS min_speed_mph
),

raw_pts AS (
  SELECT
    device_id,
    timestamp::DATE      AS date,
    timestamp::TIMESTAMP AS ts,
    seq, id,
    longitude            AS lon,
    latitude             AS lat,
    COUNT(*) OVER (PARTITION BY device_id, timestamp::DATE) AS raw_count
  FROM gps_logs CROSS JOIN settings
  WHERE gps_valid IS TRUE
    AND latitude   IS NOT NULL
    AND longitude  IS NOT NULL
    AND COALESCE(speed, 0.0) > min_speed_mph
),

-- Strip consecutive duplicate coordinates, then subsample to every 3rd point
-- before RDP to bound query time (~9x speedup, negligible display difference).
pts AS (
  SELECT
    device_id, date, lon, lat, raw_count,
    ROW_NUMBER() OVER (PARTITION BY device_id, date ORDER BY ts, seq, id) AS rn
  FROM (
    SELECT *,
      LAG(lon) OVER (PARTITION BY device_id, date ORDER BY ts, seq, id) AS prev_lon,
      LAG(lat) OVER (PARTITION BY device_id, date ORDER BY ts, seq, id) AS prev_lat,
      ROW_NUMBER() OVER (PARTITION BY device_id, date ORDER BY ts, seq, id) AS raw_rn
    FROM raw_pts
  )
  WHERE (prev_lon IS NULL OR lon != prev_lon OR lat != prev_lat)
    AND raw_rn % 3 = 1
),

rdp(device_id, date, lo, hi, depth) AS (
  SELECT device_id, date, MIN(rn) AS lo, MAX(rn) AS hi, 0
  FROM pts
  GROUP BY device_id, date
  HAVING COUNT(*) >= 2

  UNION ALL

  SELECT
    c.device_id, c.date,
    CASE side WHEN 1 THEN c.lo     ELSE c.mid_rn END,
    CASE side WHEN 1 THEN c.mid_rn ELSE c.hi    END,
    c.depth + 1
  FROM (
    SELECT
      rdp.device_id, rdp.date, rdp.lo, rdp.hi, rdp.depth,
      p.rn AS mid_rn,
      ABS(
        (hi_pt.lon - lo_pt.lon) * (p.lat - lo_pt.lat) -
        (hi_pt.lat - lo_pt.lat) * (p.lon - lo_pt.lon)
      ) / NULLIF(SQRT(
        POWER((hi_pt.lon - lo_pt.lon) * COS(RADIANS((lo_pt.lat + hi_pt.lat) / 2.0)), 2) +
        POWER( hi_pt.lat - lo_pt.lat, 2)
      ), 0) * 111320.0                                    AS dist_m,
      ROW_NUMBER() OVER (
        PARTITION BY rdp.device_id, rdp.date, rdp.lo, rdp.hi
        ORDER BY
          ABS(
            (hi_pt.lon - lo_pt.lon) * (p.lat - lo_pt.lat) -
            (hi_pt.lat - lo_pt.lat) * (p.lon - lo_pt.lon)
          ) / NULLIF(SQRT(
            POWER((hi_pt.lon - lo_pt.lon) * COS(RADIANS((lo_pt.lat + hi_pt.lat) / 2.0)), 2) +
            POWER( hi_pt.lat - lo_pt.lat, 2)
          ), 0) DESC,
          p.rn
      )                                                   AS dist_rank
    FROM rdp
    JOIN pts p     ON p.device_id     = rdp.device_id AND p.date     = rdp.date
                   AND p.rn > rdp.lo  AND p.rn < rdp.hi
    JOIN pts lo_pt ON lo_pt.device_id = rdp.device_id AND lo_pt.date = rdp.date
                   AND lo_pt.rn = rdp.lo
    JOIN pts hi_pt ON hi_pt.device_id = rdp.device_id AND hi_pt.date = rdp.date
                   AND hi_pt.rn = rdp.hi
  ) c
  CROSS JOIN (VALUES (1), (2)) sides(side)
  WHERE c.dist_rank = 1
    AND c.dist_m > (SELECT tol_m FROM settings)
    AND c.depth < 25
    AND (
      (side = 1 AND c.mid_rn > c.lo     + 1) OR
      (side = 2 AND c.hi     > c.mid_rn + 1)
    )
),

kept AS (
  SELECT device_id, date, lo AS rn FROM rdp
  UNION
  SELECT device_id, date, hi AS rn FROM rdp
)

SELECT
  p.device_id,
  p.date,
  MAX(p.raw_count)  AS point_count_raw,
  COUNT(*)          AS point_count_display,
  '{"type":"LineString","coordinates":[' ||
  STRING_AGG('[' || ROUND(p.lon, 6) || ',' || ROUND(p.lat, 6) || ']', ',' ORDER BY p.rn) ||
  ']}'              AS track_geojson
FROM kept k
JOIN pts p ON p.device_id = k.device_id AND p.date = k.date AND p.rn = k.rn
GROUP BY p.device_id, p.date
HAVING COUNT(*) >= 2
ORDER BY p.date, p.device_id;

CREATE OR REPLACE TABLE gps_tracks_display AS SELECT * FROM gps_tracks_display();
