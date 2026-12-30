-- Synthetic orientation correction fixtures — known-ground-truth rotation recovery.
--
-- Closes the gap flagged in IMU_ORIENTATION_CORRECTION_PLAN.md's coordinate contract and
-- completion checklist: real driving data (GPS heading cross-checks, corners_matched sign
-- agreement — see RECORD_V3_MIGRATION.md step 6) can validate that the correction is
-- self-consistent and correctly *signed*, but it can never supply an exactly known rotation
-- angle to check magnitude against, and it structurally cannot exercise an inverted mount (no
-- car flips upside-down mid-trip). Every fixture here inverts the pipeline's own formulas by
-- hand to construct raw sensor input for a chosen, exact (roll, pitch, yaw, scale), then re-runs
-- the pipeline's actual math (copied verbatim from motherduck_macros.sql's mount_tilt()/
-- mount_yaw()) and asserts the recovered values match.
--
-- Run by hand against sector-prod (or any MotherDuck database with no side effects — this file
-- creates no tables, only SELECTs). Every row's `result` column should read PASS.
--
-- A first draft of the second battery below failed with yaw errors up to 60° and regression
-- gain up to 2.1 — not a pipeline bug, but a degenerate fixture: it built every synthetic sample
-- as pure-lateral motion (zero longitudinal), which makes the regression's 2x2 design matrix
-- singular. Left as a cautionary note rather than deleted from history: it is a concrete example
-- of exactly the failure mode `min_regression_gain`/`max_regression_gain` (0.85-1.15) exists to
-- catch, and a reminder that a synthetic fixture can itself be wrong.


-- ── Battery 1: gravity / roll / pitch / scale recovery ──────────────────────────────────────
-- Inverts mount_tilt()'s decomposition:
--   roll  = atan2(gy, gz)
--   pitch = atan2(-gx, sqrt(gy^2+gz^2))
--   scale = sqrt(gx^2+gy^2+gz^2)
-- by constructing the raw stationary vector that must produce a chosen (roll, pitch, scale):
--   gx = -scale*sin(pitch)
--   gy =  scale*cos(pitch)*sin(roll)
--   gz =  scale*cos(pitch)*cos(roll)
-- Includes a fully inverted mount (roll = 180 deg) and a near-inverted, combined-tilt mount —
-- the case the plan specifically calls out as unprovable from real driving data.
WITH cases(name, roll_true_deg, pitch_true_deg, scale_true) AS (
  VALUES
    ('identity',        0.0,   0.0,  1.00),
    ('pure_roll',      30.0,   0.0,  1.00),
    ('pure_pitch',      0.0, -20.0,  1.00),
    ('combined',        25.0, -15.0, 0.97),
    ('inverted_mount', 180.0,   0.0,  1.00),
    ('near_inverted',  160.0,  10.0,  1.02)
),
constructed AS (
  SELECT *,
    -scale_true * SIN(RADIANS(pitch_true_deg))                                   AS gx,
     scale_true * COS(RADIANS(pitch_true_deg)) * SIN(RADIANS(roll_true_deg))     AS gy,
     scale_true * COS(RADIANS(pitch_true_deg)) * COS(RADIANS(roll_true_deg))     AS gz
  FROM cases
),
recovered AS (
  SELECT *,
    SQRT(gx*gx+gy*gy+gz*gz)                          AS scale_recovered,
    DEGREES(ATAN2(gy, gz))                           AS roll_recovered_deg,
    DEGREES(ATAN2(-gx, SQRT(gy*gy+gz*gz)))            AS pitch_recovered_deg
  FROM constructed
)
SELECT
  name,
  roll_true_deg,  ROUND(roll_recovered_deg, 4)  AS roll_recovered_deg,
  pitch_true_deg, ROUND(pitch_recovered_deg, 4) AS pitch_recovered_deg,
  scale_true,     ROUND(scale_recovered, 4)     AS scale_recovered,
  CASE WHEN ABS(roll_recovered_deg - roll_true_deg) < 0.01
        AND ABS(pitch_recovered_deg - pitch_true_deg) < 0.01
        AND ABS(scale_recovered - scale_true) < 0.001
       THEN 'PASS' ELSE 'FAIL' END AS result
FROM recovered
ORDER BY name;


-- ── Battery 2: combined roll + pitch + yaw, through the full regression pipeline ────────────
-- Exercises mount_tilt() -> mount_yaw()'s regression -> gps_logs_corrected()'s final rotation
-- together, with an independently-varying synthetic longitudinal component per sample (braking/
-- accelerating mixed with cornering) so the 2x2 regression is well-conditioned — see the note
-- above about the degenerate first draft. Stationary samples (for the tilt fit) and turning
-- samples (for the yaw fit) are generated separately, mirroring the real pipeline's separate
-- stationary_episodes()/turning-episode pools, rather than reusing one pool for both.
WITH cases(name, roll_true_deg, pitch_true_deg, yaw_true_deg, scale_true) AS (
  VALUES
    ('level_yaw_only',    0.0,   0.0,   12.0, 1.00),
    ('level_yaw_neg',     0.0,   0.0,  -35.0, 1.00),
    ('tilted_and_yawed', 18.0, -12.0,   40.0, 0.98),
    ('near_inverted_yaw',165.0,   8.0,  -60.0, 1.00)
),
-- Stationary pool: exact inversion of mount_tilt(), as in battery 1.
stationary AS (
  SELECT c.name, c.roll_true_deg, c.pitch_true_deg, c.yaw_true_deg, c.scale_true,
    -c.scale_true * SIN(RADIANS(c.pitch_true_deg))                                    AS avg_x,
     c.scale_true * COS(RADIANS(c.pitch_true_deg)) * SIN(RADIANS(c.roll_true_deg))    AS avg_y,
     c.scale_true * COS(RADIANS(c.pitch_true_deg)) * COS(RADIANS(c.roll_true_deg))    AS avg_z
  FROM cases c
),
tilt AS (
  SELECT name, roll_true_deg, pitch_true_deg, yaw_true_deg, scale_true,
    ATAN2(avg_y, avg_z)                              AS roll_rad,
    ATAN2(-avg_x, SQRT(avg_y*avg_y+avg_z*avg_z))      AS pitch_rad
  FROM stationary
),
-- Turning pool: independent (speed, yaw-rate) and independent longitudinal component per sample.
samples AS (
  SELECT c.*, s.i,
    20.0 + (s.i % 15) * 1.5                           AS speed_mph,
    CASE WHEN s.i % 2 = 0 THEN 1 ELSE -1 END
      * (5.5 + (s.i % 11) * 2.0)                       AS wz_true_dps,
    0.15 * ((s.i % 7) - 3.0)                           AS long_true_g
  FROM cases c CROSS JOIN generate_series(0, 79) AS s(i)
),
truth AS (
  SELECT *, speed_mph * 0.44704 * RADIANS(wz_true_dps) / 9.80665 AS lat_true_g
  FROM samples
),
-- Invert yaw: vehicle-frame (long_true_g, lat_true_g) -> level-frame (lx, ly); lz = 1 (gravity only).
level_frame AS (
  SELECT *,
    COS(RADIANS(yaw_true_deg)) * long_true_g - SIN(RADIANS(yaw_true_deg)) * lat_true_g AS lx,
    SIN(RADIANS(yaw_true_deg)) * long_true_g + COS(RADIANS(yaw_true_deg)) * lat_true_g AS ly,
    1.0                                                                                AS lz,
    RADIANS(wz_true_dps)                                                               AS wz_level_rad
  FROM truth
),
-- Invert roll/pitch leveling (M^T of mount_yaw()'s own leveling matrix) to get raw avg_x/y/z
-- and raw gyro_x/y/z that a sensor tilted by (roll_true, pitch_true) would have produced.
raw AS (
  SELECT *,
    scale_true * (COS(RADIANS(pitch_true_deg)) * lx - SIN(RADIANS(pitch_true_deg)) * lz) AS avg_x,
    scale_true * (SIN(RADIANS(pitch_true_deg))*SIN(RADIANS(roll_true_deg))*lx
                  + COS(RADIANS(roll_true_deg))*ly
                  + COS(RADIANS(pitch_true_deg))*SIN(RADIANS(roll_true_deg))*lz)         AS avg_y,
    scale_true * (SIN(RADIANS(pitch_true_deg))*COS(RADIANS(roll_true_deg))*lx
                  - SIN(RADIANS(roll_true_deg))*ly
                  + COS(RADIANS(pitch_true_deg))*COS(RADIANS(roll_true_deg))*lz)         AS avg_z,
    DEGREES(-SIN(RADIANS(pitch_true_deg)) * wz_level_rad)                                AS gyro_x,
    DEGREES(COS(RADIANS(pitch_true_deg))*SIN(RADIANS(roll_true_deg)) * wz_level_rad)     AS gyro_y,
    DEGREES(COS(RADIANS(pitch_true_deg))*COS(RADIANS(roll_true_deg)) * wz_level_rad)     AS gyro_z
  FROM level_frame
),
levelled AS (
  SELECT r.name, r.speed_mph,
    (r.avg_x) * COS(t.pitch_rad) + ((r.avg_y)*SIN(t.roll_rad)+(r.avg_z)*COS(t.roll_rad))*SIN(t.pitch_rad) AS lx,
    (r.avg_y) * COS(t.roll_rad) - (r.avg_z)*SIN(t.roll_rad)                                                AS ly,
    -(r.gyro_x)*SIN(t.pitch_rad) + ((r.gyro_y)*SIN(t.roll_rad)+(r.gyro_z)*COS(t.roll_rad))*COS(t.pitch_rad) AS wz
  FROM raw r JOIN tilt t USING (name)
),
turning AS (
  SELECT *, speed_mph * 0.44704 * RADIANS(wz) / 9.80665 AS ref
  FROM levelled
),
fit AS (
  SELECT name,
    VAR_POP(lx) AS vxx, VAR_POP(ly) AS vyy, COVAR_POP(lx,ly) AS vxy,
    COVAR_POP(ref,lx) AS crx, COVAR_POP(ref,ly) AS cry
  FROM turning GROUP BY name
),
solved AS (
  SELECT name,
    (vyy*crx - vxy*cry) / NULLIF(vxx*vyy - vxy*vxy, 0) AS bx,
    (vxx*cry - vxy*crx) / NULLIF(vxx*vyy - vxy*vxy, 0) AS by_
  FROM fit
)
SELECT
  t.name,
  t.roll_true_deg,  ROUND(DEGREES(t.roll_rad), 4)               AS roll_recovered_deg,
  t.pitch_true_deg, ROUND(DEGREES(t.pitch_rad), 4)              AS pitch_recovered_deg,
  t.yaw_true_deg,   ROUND(DEGREES(ATAN2(-so.bx, so.by_)), 4)    AS yaw_recovered_deg,
  ROUND(SQRT(so.bx*so.bx+so.by_*so.by_), 4)                     AS regression_gain,
  CASE WHEN ABS(DEGREES(t.roll_rad) - t.roll_true_deg) < 0.01
        AND ABS(DEGREES(t.pitch_rad) - t.pitch_true_deg) < 0.01
        AND ABS(DEGREES(ATAN2(-so.bx, so.by_)) - t.yaw_true_deg) < 0.05
        AND ABS(SQRT(so.bx*so.bx+so.by_*so.by_) - 1.0) < 0.03
       THEN 'PASS' ELSE 'FAIL' END AS result
FROM tilt t JOIN solved so USING (name)
ORDER BY t.name;
