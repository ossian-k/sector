/**
 * GPS Data Logger — Cloudflare Worker
 *
 * Endpoints:
 *   POST /sync     — ingest batch GPS log records from ESP32
 *   POST /metrics  — ingest daily trip metrics from ESP32
 */

const SUPABASE_URL = "https://YOUR_PROJECT.supabase.co";
const SUPABASE_KEY = "YOUR_SERVICE_ROLE_KEY"; // set via wrangler secret

export default {
  async fetch(request, env) {
    const url = new URL(request.url);

    if (request.method !== "POST") {
      return new Response("Method Not Allowed", { status: 405 });
    }

    // Use env secrets if available (set via `wrangler secret put`)
    const supabaseUrl = env.SUPABASE_URL ?? SUPABASE_URL;
    const supabaseKey = env.SUPABASE_KEY ?? SUPABASE_KEY;

    if (url.pathname === "/sync") {
      return handleSync(request, supabaseUrl, supabaseKey);
    }

    if (url.pathname === "/metrics") {
      return handleMetrics(request, supabaseUrl, supabaseKey);
    }

    return new Response("Not Found", { status: 404 });
  },
};

// ---------------------------------------------------------------------------
// POST /sync
//
// Body: CSV text — one record per line, matching the firmware CSV format:
//   timestamp,latitude,longitude,altitude_m,speed_mph,heading_deg,
//   satellites,max_g_force,max_lateral_g,rms_vibration,avg_g_force,gps_valid,
//   avg_x,avg_y,avg_z
//
// Query params: device_id=<id>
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

async function handleSync(request, supabaseUrl, supabaseKey) {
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
  const records = [];

  for (const line of lines) {
    const trimmed = line.trim();
    if (!trimmed) continue;

    const parts = trimmed.split(",").map((s) => s.trim());
    if (parts.length < 15) continue; // skip malformed lines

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

    const gps_valid = gps_valid_raw === "1" || gps_valid_raw === "true";
    const avg_x = parseFloat(avg_x_raw);
    const avg_y = parseFloat(avg_y_raw);
    const avg_z = parseFloat(avg_z_raw);
    const speedMph = parseFloat(speed);
    const headingDeg = parseFloat(heading);

    const decomposed = decomposeG(avg_x, avg_y, headingDeg, speedMph, gps_valid);

    records.push({
      device_id: deviceId,
      timestamp,
      latitude: parseFloat(latitude),
      longitude: parseFloat(longitude),
      altitude: parseFloat(altitude),
      speed: speedMph,
      heading: headingDeg,
      satellites: parseInt(satellites, 10),
      max_g_force: parseFloat(max_g_force),
      max_lateral_g: parseFloat(max_lateral_g),
      rms_vibration: parseFloat(rms_vibration),
      avg_g_force: parseFloat(avg_g_force),
      gps_valid,
      avg_x,
      avg_y,
      avg_z,
      ...decomposed,
    });
  }

  if (records.length === 0) {
    return new Response("No valid records parsed", { status: 400 });
  }

  // Upsert to Supabase — ignore duplicates on (device_id, timestamp)
  const response = await fetch(`${supabaseUrl}/rest/v1/gps_logs`, {
    method: "POST",
    headers: {
      apikey: supabaseKey,
      Authorization: `Bearer ${supabaseKey}`,
      "Content-Type": "application/json",
      Prefer: "resolution=ignore-duplicates",
    },
    body: JSON.stringify(records),
  });

  if (!response.ok) {
    const detail = await response.text();
    console.error("Supabase /sync error:", response.status, detail);
    return new Response(`Upstream error: ${response.status}`, { status: 502 });
  }

  return new Response(
    JSON.stringify({ inserted: records.length }),
    {
      status: 200,
      headers: { "Content-Type": "application/json" },
    }
  );
}

// ---------------------------------------------------------------------------
// POST /metrics
//
// Body: CSV text — single line matching the firmware metrics format:
//   total_distance_miles,top_speed_mph,zero_to_60_sec,zero_to_100_sec,
//   quarter_mile_sec,quarter_trap_mph,peak_accel_g,peak_braking_g,
//   peak_lateral_g,seconds_under_30,seconds_30_to_60,seconds_60_to_100,
//   seconds_over_100,moving_seconds,stationary_seconds
//
// Query params: device_id=<id>  date=<YYYY-MM-DD>
// ---------------------------------------------------------------------------
async function handleMetrics(request, supabaseUrl, supabaseKey) {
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
  if (parts.length < 15) {
    return new Response("Malformed metrics line", { status: 400 });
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
    seconds_under_30,
    seconds_30_to_60,
    seconds_60_to_100,
    seconds_over_100,
    moving_seconds,
    stationary_seconds,
  ] = parts;

  const record = {
    device_id: deviceId,
    date,
    total_distance: parseFloat(total_distance),
    top_speed: parseFloat(top_speed),
    zero_to_60: parseFloat(zero_to_60),
    zero_to_100: parseFloat(zero_to_100),
    quarter_mile: parseFloat(quarter_mile),
    quarter_trap: parseFloat(quarter_trap),
    peak_accel_g: parseFloat(peak_accel_g),
    peak_braking_g: parseFloat(peak_braking_g),
    peak_lateral_g: parseFloat(peak_lateral_g),
    seconds_under_30: parseInt(seconds_under_30, 10),
    seconds_30_to_60: parseInt(seconds_30_to_60, 10),
    seconds_60_to_100: parseInt(seconds_60_to_100, 10),
    seconds_over_100: parseInt(seconds_over_100, 10),
    moving_seconds: parseInt(moving_seconds, 10),
    stationary_seconds: parseInt(stationary_seconds, 10),
  };

  // Upsert to Supabase — ignore duplicates on (device_id, date)
  const response = await fetch(`${supabaseUrl}/rest/v1/trip_metrics`, {
    method: "POST",
    headers: {
      apikey: supabaseKey,
      Authorization: `Bearer ${supabaseKey}`,
      "Content-Type": "application/json",
      Prefer: "resolution=ignore-duplicates",
    },
    body: JSON.stringify([record]),
  });

  if (!response.ok) {
    const detail = await response.text();
    console.error("Supabase /metrics error:", response.status, detail);
    return new Response(`Upstream error: ${response.status}`, { status: 502 });
  }

  return new Response(
    JSON.stringify({ ok: true }),
    {
      status: 200,
      headers: { "Content-Type": "application/json" },
    }
  );
}
