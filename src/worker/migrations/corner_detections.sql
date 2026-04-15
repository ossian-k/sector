-- ============================================================
-- Sector — Full corner pipeline
-- Run in MotherDuck query editor
-- Step 1 builds corners_detected, Step 2 builds corners_matched
-- ============================================================

-- —— Parameters ————————————————————————————————————————————————

SET VARIABLE lat_g_threshold        = 0.15;
SET VARIABLE heading_rate_confirm   = 3.0;
SET VARIABLE heading_rate_hairpin   = 15.0;
SET VARIABLE heading_smoothing_rows = 2;
SET VARIABLE min_speed_mph          = 15.0;
SET VARIABLE entry_settling         = 4;
SET VARIABLE exit_settling          = 2;
SET VARIABLE min_duration_records   = 5;
SET VARIABLE min_total_rotation_deg = 15.0;
SET VARIABLE max_gap_sec            = 1.5;
SET VARIABLE min_sample_density_hz  = 5.0;
SET VARIABLE match_radius_m         = 50;
SET VARIABLE apex_match_radius_m    = 40;
SET VARIABLE max_sequence_delta     = 2;
SET VARIABLE max_time_gap_sec       = 600;
SET VARIABLE min_cars_required      = 3;

-- ============================================================
-- Step 1: corners_detected
-- ============================================================

CREATE OR REPLACE TABLE corners_detected AS

WITH

base AS (
  SELECT
    id,
    device_id,
    timestamp::TIMESTAMP                              AS ts,
    latitude,
    longitude,
    speed,
    heading,
    lateral_g,
    longitudinal_g,
    CASE
      WHEN longitudinal_g < 0 THEN ABS(longitudinal_g)
      ELSE 0
    END                                               AS braking_g,
    max_lateral_g,
    LAG(heading) OVER w                               AS prev_heading
  FROM gps_logs
  WHERE gps_valid = 1
    AND speed > getvariable('min_speed_mph')::FLOAT
  WINDOW w AS (PARTITION BY device_id ORDER BY timestamp)
),

heading_deltas AS (
  SELECT
    *,
    CASE
      WHEN prev_heading IS NULL THEN NULL
      WHEN (heading - prev_heading) > 180 THEN (heading - prev_heading) - 360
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
      ROWS BETWEEN getvariable('heading_smoothing_rows')::INTEGER PRECEDING
               AND getvariable('heading_smoothing_rows')::INTEGER FOLLOWING
    )                                                 AS smoothed_heading_delta_deg,
    ABS(
      AVG(raw_heading_delta_deg) OVER (
        PARTITION BY device_id
        ORDER BY ts
        ROWS BETWEEN getvariable('heading_smoothing_rows')::INTEGER PRECEDING
                 AND getvariable('heading_smoothing_rows')::INTEGER FOLLOWING
      ) * 10.0
    )                                                 AS heading_rate
  FROM heading_deltas
),

flagged AS (
  SELECT
    *,
    CASE WHEN
      (ABS(lateral_g)  > getvariable('lat_g_threshold')::FLOAT
        AND heading_rate > getvariable('heading_rate_confirm')::FLOAT)
      OR heading_rate    > getvariable('heading_rate_hairpin')::FLOAT
    THEN 1 ELSE 0 END                                 AS in_corner_raw
  FROM heading_smoothed
  WHERE heading_rate IS NOT NULL
),

smoothed AS (
  SELECT
    *,
    MAX(in_corner_raw) OVER (
      PARTITION BY device_id
      ORDER BY ts
      ROWS BETWEEN getvariable('entry_settling')::INTEGER PRECEDING
               AND CURRENT ROW
    )                                                 AS corner_open,
    MAX(in_corner_raw) OVER (
      PARTITION BY device_id
      ORDER BY ts
      ROWS BETWEEN CURRENT ROW
               AND getvariable('exit_settling')::INTEGER FOLLOWING
    )                                                 AS corner_close_pending
  FROM flagged
),

in_corner AS (
  SELECT
    *,
    CASE WHEN corner_open = 1 AND corner_close_pending = 1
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
           ))) > getvariable('max_gap_sec')::FLOAT
         )
       )
      THEN 1 ELSE 0
    END                                               AS start_of_corner
  FROM in_corner
),

islands AS (
  SELECT
    *,
    SUM(start_of_corner)
      OVER (PARTITION BY device_id ORDER BY ts)       AS corner_group
  FROM corner_starts
  WHERE in_corner_final = 1
),

corners AS (
  SELECT
    device_id,
    ts::DATE                                          AS date,
    corner_group,
    MIN(ts)                                           AS entry_time,
    MAX(ts)                                           AS exit_time,
    epoch_ms(MAX(ts)) - epoch_ms(MIN(ts))             AS duration_ms,
    (epoch_ms(MAX(ts)) - epoch_ms(MIN(ts))) / 1000.0  AS duration_sec_raw,
    COUNT(*)                                          AS record_count,
    FIRST(latitude ORDER BY ts)                       AS entry_lat,
    FIRST(longitude ORDER BY ts)                      AS entry_lon,
    FIRST(latitude ORDER BY speed, ts)                AS apex_lat,
    FIRST(longitude ORDER BY speed, ts)               AS apex_lon,
    LAST(latitude ORDER BY ts)                        AS exit_lat,
    LAST(longitude ORDER BY ts)                       AS exit_lon,
    AVG(latitude)                                     AS corner_lat,
    AVG(longitude)                                    AS corner_lon,
    FIRST(speed ORDER BY ts)                          AS entry_speed_mph,
    MIN(speed)                                        AS apex_speed_mph,
    LAST(speed ORDER BY ts)                           AS exit_speed_mph,
    SUM(smoothed_heading_delta_deg)                   AS net_rotation_deg,
    ABS(SUM(smoothed_heading_delta_deg))              AS total_rotation_deg,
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
  FROM islands
  GROUP BY device_id, ts::DATE, corner_group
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
WHERE record_count       >= getvariable('min_duration_records')::INTEGER
  AND total_rotation_deg >= getvariable('min_total_rotation_deg')::FLOAT
  AND sample_density_hz  >= getvariable('min_sample_density_hz')::FLOAT
ORDER BY device_id, entry_time;


-- ============================================================
-- Step 2: corners_matched
-- ============================================================

CREATE OR REPLACE TABLE corners_matched AS

WITH RECURSIVE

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
    ))                                               AS apex_dist_m,
    ABS(a.route_corner_index - b.route_corner_index) AS sequence_delta
  FROM nodes a
  JOIN nodes b
    ON  a.date           = b.date
    AND a.device_id      < b.device_id
    AND a.turn_direction = b.turn_direction
),

valid_links AS (
  SELECT *
  FROM candidate_links
  WHERE apex_dist_m    <= getvariable('apex_match_radius_m')::FLOAT
    AND sequence_delta <= getvariable('max_sequence_delta')::INTEGER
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
  HAVING COUNT(DISTINCT n.device_id) >= getvariable('min_cars_required')::INTEGER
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
    ON n.node_id = cm.node_id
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
  HAVING COUNT(DISTINCT device_id) >= getvariable('min_cars_required')::INTEGER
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
    ON d.cluster_id = cc.cluster_id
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
