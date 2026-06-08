-- ============================================================
-- Sector — MotherDuck analytics macros
-- Run once in MotherDuck to register all four macros.
-- The Worker calls these via CREATE OR REPLACE TABLE ... AS SELECT * FROM macro().
-- ============================================================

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
    peak_jerk,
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
    MAX(COALESCE(peak_jerk_sample,     0.0))                                                     AS peak_jerk,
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


-- ============================================================
-- Macro 2: corners_detected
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
    5.0 AS min_sample_density_hz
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
    LAG(heading) OVER w                               AS prev_heading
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
    )                                                 AS corner_close_pending
  FROM flagged
  CROSS JOIN settings s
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
CROSS JOIN settings s
WHERE record_count       >= s.min_corner_records
  AND total_rotation_deg >= s.min_total_rotation_deg
  AND sample_density_hz  >= s.min_sample_density_hz
ORDER BY device_id, entry_time;


-- ============================================================
-- Macro 3: corners_matched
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


-- ============================================================
-- Macro 4: gps_tracks_display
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

-- ============================================================
-- Macro 5: gps_logs_corrected
-- Post-hoc correction for the firmware gravity-nudge bug.
--
-- The firmware's roll estimate drifts during driving because
-- the gravity nudge fires during mild cornering, treating lateral
-- inertial force as a gravity tilt. This corrupts lateral_g and
-- longitudinal_g for all sessions.
--
-- Correction approach:
--   1. Gravity bias: per-device-day median of avg_y / avg_x removes
--      the constant gravity projection from physical mount tilt.
--   2. Physical yaw: estimated per-device-day from the correlation
--      between yaw_rate_dps and the raw axes during active turning
--      (|yaw_rate_dps| > 5 dps). atan2(corr_x, corr_y) gives the
--      angle of the device's lateral axis relative to the vehicle.
--   3. Inverse rotation recovers vehicle-frame lateral and longitudinal:
--        corrected_lateral    =  cos(θ) × (avg_y − bias_y) − sin(θ) × (avg_x − bias_x)
--        corrected_longitudinal = sin(θ) × (avg_y − bias_y) + cos(θ) × (avg_x − bias_x)
--
-- avg_y and avg_x are the raw 10Hz sensor averages logged before
-- any firmware rotation is applied, so they are unaffected by the bug.
-- ============================================================

CREATE OR REPLACE MACRO gps_logs_corrected() AS TABLE
WITH

-- Per-device-day physical yaw from yaw_rate vs raw axis correlation.
-- Restricted to active-turning records so the regression captures
-- cornering dynamics rather than noise during straight driving.
yaw_cal AS (
  SELECT
    device_id,
    timestamp::DATE                                    AS day,
    DEGREES(ATAN2(
      CORR(yaw_rate_dps, avg_x),
      CORR(yaw_rate_dps, avg_y)
    ))                                                 AS est_yaw_deg
  FROM gps_logs
  WHERE avg_y        IS NOT NULL
    AND avg_x        IS NOT NULL
    AND yaw_rate_dps IS NOT NULL
    AND ABS(yaw_rate_dps) > 5
  GROUP BY device_id, timestamp::DATE
),

-- Per-device-day gravity bias from median of raw axes.
-- Median resists skew from route asymmetry (more left vs right turns).
gravity AS (
  SELECT
    device_id,
    timestamp::DATE                                    AS day,
    APPROX_QUANTILE(avg_y, 0.5)                        AS bias_y,
    APPROX_QUANTILE(avg_x, 0.5)                        AS bias_x
  FROM gps_logs
  WHERE avg_y IS NOT NULL
    AND avg_x IS NOT NULL
  GROUP BY device_id, timestamp::DATE
)

SELECT
  g.*,
  ROUND(yc.est_yaw_deg::NUMERIC,  2)                  AS mount_physical_yaw_deg,
  ROUND(gb.bias_y::NUMERIC,       4)                  AS gravity_bias_y,
  ROUND(gb.bias_x::NUMERIC,       4)                  AS gravity_bias_x,
  ROUND((
     COS(RADIANS(yc.est_yaw_deg)) * (g.avg_y - gb.bias_y)
    -SIN(RADIANS(yc.est_yaw_deg)) * (g.avg_x - gb.bias_x)
  )::NUMERIC, 3)                                      AS corrected_lateral_g,
  ROUND((
     SIN(RADIANS(yc.est_yaw_deg)) * (g.avg_y - gb.bias_y)
    +COS(RADIANS(yc.est_yaw_deg)) * (g.avg_x - gb.bias_x)
  )::NUMERIC, 3)                                      AS corrected_longitudinal_g
FROM gps_logs g
JOIN yaw_cal yc
  ON  yc.device_id = g.device_id
  AND yc.day       = g.timestamp::DATE
JOIN gravity gb
  ON  gb.device_id = g.device_id
  AND gb.day       = g.timestamp::DATE
ORDER BY g.device_id, g.timestamp, g.seq;


CREATE OR REPLACE TABLE gps_logs_corrected AS SELECT * FROM gps_logs_corrected();
CREATE OR REPLACE TABLE trip_metrics AS SELECT * FROM trip_metrics();
CREATE OR REPLACE TABLE corners_detected AS SELECT * FROM corners_detected();
CREATE OR REPLACE TABLE corners_matched AS SELECT * FROM corners_matched();
CREATE OR REPLACE TABLE gps_tracks_display AS SELECT * FROM gps_tracks_display();