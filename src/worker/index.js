/**
 * GPS Data Logger — Cloudflare Worker (D1 backend)
 *
 * Ingest only — no query endpoints. Raw data in, confirmation responses out.
 * Post-trip analytics are performed locally using DuckDB on an exported dump.
 *
 * Endpoints:
 *   POST /sync     — ingest a batch of GPS log records from ESP32
 *   POST /metrics  — ingest daily trip metrics from ESP32
 */

export default {
  async fetch(request, env) {
    const url = new URL(request.url);

    // Optional API key auth — set via `wrangler secret put API_KEY`
    // If env.API_KEY is not set the Worker runs in open development mode
    if (env.API_KEY) {
      const key = request.headers.get("X-API-Key");
      if (!key || key !== env.API_KEY) {
        return new Response("Unauthorized", { status: 401 });
      }
    }

    if (url.pathname === "/sync") {
      if (request.method !== "POST") {
        return new Response("Method Not Allowed", { status: 405 });
      }
      return handleSync(request, env.DB);
    }

    if (url.pathname === "/metrics") {
      if (request.method !== "POST") {
        return new Response("Method Not Allowed", { status: 405 });
      }
      return handleMetrics(request, env.DB);
    }

    return new Response("Not Found", { status: 404 });
  },
};

// ---------------------------------------------------------------------------
// decomposeG — copied verbatim from draft index.js (tested, do not modify)
//
// Decomposes device-frame average G readings into GPS-heading-aligned axes.
// Returns null for all components when GPS is invalid or speed is ≤ 5 mph
// (low-speed noise makes heading unreliable).
// ---------------------------------------------------------------------------
function decomposeG(avgX, avgY, headingDeg, speedMph, gpsValid) {
  if (!gpsValid || speedMph <= 5) {
    return { longitudinal_g: null, lateral_g: null, braking_g: null };
  }

  const headingRad = (headingDeg * Math.PI) / 180;
  const longitudinal = avgX * Math.cos(headingRad) + avgY * Math.sin(headingRad);
  const lateral = avgX * Math.sin(headingRad) - avgY * Math.cos(headingRad);
  const braking = longitudinal < 0 ? Math.abs(longitudinal) : 0;

  return {
    longitudinal_g: Math.round(longitudinal * 1000) / 1000,
    lateral_g: Math.round(lateral * 1000) / 1000,
    braking_g: Math.round(braking * 1000) / 1000,
  };
}

// ---------------------------------------------------------------------------
// POST /sync
//
// Body: newline-delimited CSV — one record per line, 15 fields per line:
//   timestamp, latitude, longitude, altitude_m, speed_mph, heading_deg,
//   satellites, max_g_force, max_lateral_g, rms_vibration, avg_g_force,
//   gps_valid, avg_x, avg_y, avg_z
//
// Query params: device_id (required)
//
// Malformed lines (wrong field count, unparseable numbers) are skipped and
// counted in the response — the batch is not rejected for one bad line.
//
// Uses INSERT OR IGNORE so retried batches silently skip records that were
// already inserted (idempotent on the UNIQUE(device_id, timestamp) constraint).
//
// D1 db.batch() is capped at 500 statements per call to stay within D1
// execution limits. Large batches are chunked automatically.
// ---------------------------------------------------------------------------
async function handleSync(request, db) {
  const url = new URL(request.url);
  const deviceId = url.searchParams.get("device_id");

  if (!deviceId) {
    return new Response("Missing device_id query parameter", { status: 400 });
  }

  const body = await request.text();
  if (!body.trim()) {
    return new Response("Empty body", { status: 400 });
  }

  const lines = body.trim().split("\n");
  const statements = [];
  let skipped = 0;

  for (const line of lines) {
    const trimmed = line.trim();
    if (!trimmed) continue;

    const parts = trimmed.split(",").map((s) => s.trim());
    if (parts.length !== 15) {
      skipped++;
      continue;
    }

    const [
      timestamp,
      latitude,
      longitude,
      altitude,
      speed,
      heading,
      satellites,
      max_g_force,
      max_lateral_g,
      rms_vibration,
      avg_g_force,
      gps_valid_raw,
      avg_x_raw,
      avg_y_raw,
      avg_z_raw,
    ] = parts;

    const latVal  = parseFloat(latitude);
    const lonVal  = parseFloat(longitude);
    const altVal  = parseFloat(altitude);
    const spdVal  = parseFloat(speed);
    const hdgVal  = parseFloat(heading);
    const satVal  = parseInt(satellites, 10);
    const maxG    = parseFloat(max_g_force);
    const maxLat  = parseFloat(max_lateral_g);
    const rmsVib  = parseFloat(rms_vibration);
    const avgG    = parseFloat(avg_g_force);
    const avgX    = parseFloat(avg_x_raw);
    const avgY    = parseFloat(avg_y_raw);
    const avgZ    = parseFloat(avg_z_raw);
    // gps_valid stored as INTEGER 0/1 in SQLite
    const gpsValidInt = gps_valid_raw === "1" || gps_valid_raw === "true" ? 1 : 0;

    // Skip lines where critical numeric fields did not parse
    if (
      isNaN(latVal) || isNaN(lonVal) || isNaN(spdVal) || isNaN(hdgVal) ||
      isNaN(avgX)   || isNaN(avgY)   || isNaN(avgZ)
    ) {
      skipped++;
      continue;
    }

    const { longitudinal_g, lateral_g, braking_g } = decomposeG(
      avgX, avgY, hdgVal, spdVal, gpsValidInt === 1
    );

    // INSERT OR IGNORE — duplicate (device_id, timestamp) pairs are silently
    // skipped, making sync retries safe without double-counting records
    statements.push(
      db.prepare(
        `INSERT OR IGNORE INTO gps_logs
           (device_id, timestamp, latitude, longitude, altitude, speed, heading,
            satellites, max_g_force, max_lateral_g, rms_vibration, avg_g_force,
            gps_valid, avg_x, avg_y, avg_z,
            longitudinal_g, lateral_g, braking_g)
         VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)`
      ).bind(
        deviceId, timestamp,
        latVal, lonVal, altVal, spdVal, hdgVal,
        satVal, maxG, maxLat, rmsVib, avgG,
        gpsValidInt, avgX, avgY, avgZ,
        longitudinal_g, lateral_g, braking_g
      )
    );
  }

  if (statements.length === 0) {
    return new Response(
      JSON.stringify({ inserted: 0, skipped }),
      { status: 400, headers: { "Content-Type": "application/json" } }
    );
  }

  // D1 batch() is limited to 500 statements per call — chunk to stay within limits
  const BATCH_SIZE = 500;
  let inserted = 0;

  try {
    for (let i = 0; i < statements.length; i += BATCH_SIZE) {
      const chunk = statements.slice(i, i + BATCH_SIZE);
      const results = await db.batch(chunk);
      for (const result of results) {
        inserted += result.meta?.changes ?? 0;
      }
    }
  } catch (err) {
    console.error("D1 /sync error:", err);
    return new Response(
      JSON.stringify({ error: err.message }),
      { status: 500, headers: { "Content-Type": "application/json" } }
    );
  }

  return new Response(
    JSON.stringify({ inserted, skipped }),
    { status: 200, headers: { "Content-Type": "application/json" } }
  );
}

// ---------------------------------------------------------------------------
// POST /metrics
//
// Body: single CSV line — exactly 17 fields:
//   total_distance_miles, top_speed_mph, zero_to_60_sec, zero_to_100_sec,
//   quarter_mile_sec, quarter_trap_mph, peak_accel_g, peak_braking_g,
//   peak_lateral_g, peak_jerk, peak_throttle_aggression,
//   seconds_under_30, seconds_30_to_60, seconds_60_to_100, seconds_over_100,
//   moving_seconds, stationary_seconds
//
// Query params: device_id (required), date as YYYY-MM-DD (required)
//
// Uses INSERT OR REPLACE so the firmware can re-send updated end-of-day
// metrics without creating duplicates on (device_id, date).
// ---------------------------------------------------------------------------
async function handleMetrics(request, db) {
  const url = new URL(request.url);
  const deviceId = url.searchParams.get("device_id");
  const date = url.searchParams.get("date");

  if (!deviceId) {
    return new Response("Missing device_id query parameter", { status: 400 });
  }
  if (!date) {
    return new Response("Missing date query parameter", { status: 400 });
  }

  const body = await request.text();
  if (!body.trim()) {
    return new Response("Empty body", { status: 400 });
  }

  const parts = body.trim().split(",").map((s) => s.trim());
  if (parts.length !== 17) {
    return new Response(
      `Malformed metrics line: expected 17 fields, got ${parts.length}`,
      { status: 400 }
    );
  }

  const [
    total_distance,
    top_speed,
    zero_to_60,
    zero_to_100,
    quarter_mile,
    quarter_trap,
    peak_accel_g,
    peak_braking_g,
    peak_lateral_g,
    peak_jerk,
    peak_throttle_aggression,
    seconds_under_30,
    seconds_30_to_60,
    seconds_60_to_100,
    seconds_over_100,
    moving_seconds,
    stationary_seconds,
  ] = parts;

  try {
    // INSERT OR REPLACE upserts on the UNIQUE(device_id, date) constraint,
    // allowing the firmware to resend corrected end-of-day totals safely
    await db
      .prepare(
        `INSERT OR REPLACE INTO trip_metrics
           (device_id, date, total_distance, top_speed, zero_to_60, zero_to_100,
            quarter_mile, quarter_trap, peak_accel_g, peak_braking_g,
            peak_lateral_g, peak_jerk, peak_throttle_aggression,
            seconds_under_30, seconds_30_to_60, seconds_60_to_100,
            seconds_over_100, moving_seconds, stationary_seconds)
         VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)`
      )
      .bind(
        deviceId, date,
        parseFloat(total_distance),
        parseFloat(top_speed),
        parseFloat(zero_to_60),
        parseFloat(zero_to_100),
        parseFloat(quarter_mile),
        parseFloat(quarter_trap),
        parseFloat(peak_accel_g),
        parseFloat(peak_braking_g),
        parseFloat(peak_lateral_g),
        parseFloat(peak_jerk),
        parseFloat(peak_throttle_aggression),
        parseInt(seconds_under_30, 10),
        parseInt(seconds_30_to_60, 10),
        parseInt(seconds_60_to_100, 10),
        parseInt(seconds_over_100, 10),
        parseInt(moving_seconds, 10),
        parseInt(stationary_seconds, 10)
      )
      .run();
  } catch (err) {
    console.error("D1 /metrics error:", err);
    return new Response(
      JSON.stringify({ error: err.message }),
      { status: 500, headers: { "Content-Type": "application/json" } }
    );
  }

  return new Response(
    JSON.stringify({ ok: true }),
    { status: 200, headers: { "Content-Type": "application/json" } }
  );
}
