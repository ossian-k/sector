/**
 * GPS Data Logger — Cloudflare Worker (D1 backend)
 *
 * Endpoints:
 *   POST /sync     — ingest batch GPS log records from ESP32
 *   POST /metrics  — ingest daily trip metrics from ESP32
 *   POST /query    — execute read-only SQL against MotherDuck (browser web app)
 *
 * Ingest only for device endpoints. Post-trip analytics are run via
 * MotherDuck (synced every 5 minutes by the scheduled handler below).
 */

import { scheduledSync } from "./sync.js";
import { createMotherDuckClient } from "./motherduck.js";
import {
  handleSyncSession,
  handleUploadPut,
  handleSyncCommit,
  handleUploadQueue,
} from "./upload.js";


export default {
  async scheduled(_event, env, ctx) {
    ctx.waitUntil(scheduledSync(env));
  },

  async queue(batch, env, ctx) {
    ctx.waitUntil(handleUploadQueue(batch, env));
  },

  async fetch(request, env) {
    const url = new URL(request.url);

    if (url.pathname === "/sync/session") {
      if (request.method !== "POST") {
        return new Response("Method Not Allowed", { status: 405 });
      }
      if (!checkAuth(request, env)) {
        return new Response("Unauthorized", { status: 401 });
      }
      return handleSyncSession(request, env);
    }

    if (url.pathname === "/sync/commit") {
      if (request.method !== "POST") {
        return new Response("Method Not Allowed", { status: 405 });
      }
      if (!checkAuth(request, env)) {
        return new Response("Unauthorized", { status: 401 });
      }
      return handleSyncCommit(request, env);
    }

    if (url.pathname.startsWith("/upload/")) {
      if (request.method !== "PUT") {
        return new Response("Method Not Allowed", { status: 405 });
      }
      return handleUploadPut(request, env, url);
    }

    if (url.pathname === "/sync") {
      if (request.method !== "POST") {
        return new Response("Method Not Allowed", { status: 405 });
      }
      if (!checkAuth(request, env)) {
        return new Response("Unauthorized", { status: 401 });
      }
      return handleSync(request, env.DB);
    }

    if (url.pathname === "/metrics") {
      if (request.method !== "POST") {
        return new Response("Method Not Allowed", { status: 405 });
      }
      if (!checkAuth(request, env)) {
        return new Response("Unauthorized", { status: 401 });
      }
      return handleMetrics(request, env.DB);
    }

    if (url.pathname === "/query") {
      return handleQuery(request, env);
    }

    return new Response("Not Found", { status: 404 });
  },
};

// ---------------------------------------------------------------------------
// Auth
//
// If env.API_KEY is set, require a matching X-API-Key header on all POST
// requests. If env.API_KEY is not set, all requests are accepted (dev mode).
// ---------------------------------------------------------------------------
function checkAuth(request, env) {
  if (!env.API_KEY) return true;
  return request.headers.get("X-API-Key") === env.API_KEY;
}

// ---------------------------------------------------------------------------
// decomposeG
//
// avg_x and avg_y arrive already in vehicle frame: the firmware's
// ACCEL_FORWARD_AXIS / ACCEL_LATERAL_AXIS remapping in readAccelFIFO()
// converts raw device axes into the vehicle's forward/lateral axes before
// the AccelSummary is computed. No GPS-heading rotation is needed here.
//
// Returns null for all three values when GPS is invalid (no reliable fix).
// ---------------------------------------------------------------------------
function decomposeG(avgX, avgY, gpsValid) {
  if (!gpsValid) {
    return { longitudinal_g: null, lateral_g: null, braking_g: null };
  }

  const braking = avgX < 0 ? Math.abs(avgX) : 0;

  return {
    longitudinal_g: Math.round(avgX * 1000) / 1000,
    lateral_g: Math.round(avgY * 1000) / 1000,
    braking_g: Math.round(braking * 1000) / 1000,
  };
}

// ---------------------------------------------------------------------------
// upsertDevice
//
// Each unique (device_id, mac) pair gets its own row — so reflashing a
// device with a new name, or provisioning a new device with an existing
// name, both produce a new row. INSERT OR IGNORE preserves first_seen;
// the UPDATE refreshes last_seen for that exact provisioning pair.
// ---------------------------------------------------------------------------
async function upsertDevice(db, deviceId, mac) {
  const now = new Date().toISOString();
  await db.batch([
    db.prepare(
      `INSERT OR IGNORE INTO devices (device_id, mac, first_seen, last_seen)
       VALUES (?, ?, ?, ?)`
    ).bind(deviceId, mac ?? null, now, now),
    db.prepare(
      `UPDATE devices SET last_seen = ? WHERE device_id = ? AND mac IS ?`
    ).bind(now, deviceId, mac ?? null),
  ]);
}

async function hashRecord(deviceId, normalizedLine) {
  const data = new TextEncoder().encode(`${deviceId}|${normalizedLine}`);
  const digest = await crypto.subtle.digest("SHA-256", data);
  return Array.from(new Uint8Array(digest))
    .map((b) => b.toString(16).padStart(2, "0"))
    .join("");
}

// ---------------------------------------------------------------------------
// POST /sync
//
// Body: newline-delimited CSV, exactly 17 fields per line:
//   seq, timestamp, latitude, longitude, altitude_m, speed_mph, heading_deg,
//   satellites, hdop, max_g_force, max_lateral_g, rms_vibration, avg_g_force,
//   gps_valid, avg_x, avg_y, avg_z
//
// Query params: device_id (required), mac (optional — eFuse MAC address)
//
// INSERT OR IGNORE silently skips duplicate (device_id, record_hash) pairs —
// safe to retry the same batch on network error without producing duplicates.
//
// Batched in groups of 500 to stay within D1's per-call execution limits.
// ---------------------------------------------------------------------------
async function handleSync(request, db) {
  const url = new URL(request.url);
  const deviceId = url.searchParams.get("device_id");
  const mac = url.searchParams.get("mac");

  if (!deviceId) {
    return new Response("Missing device_id query parameter", { status: 400 });
  }

  await upsertDevice(db, deviceId, mac);

  const body = await request.text();
  if (!body.trim()) {
    return new Response("Empty body", { status: 400 });
  }

  const lines = body.trim().split("\n");
  console.log("/sync ingest start", {
    deviceId,
    mac,
    lineCount: lines.length,
    bodyBytes: body.length,
  });
  const records = [];
  let skipped = 0;
  let invalidSkipped = 0;
  let firstInvalid = null;

  const rejectLine = (reason, line, extra = {}) => {
    invalidSkipped++;
    skipped++;
    if (!firstInvalid) {
      firstInvalid = {
        reason,
        sample: line.slice(0, 200),
        ...extra,
      };
    }
  };

  const parseFiniteFloat = (raw) => {
    const value = parseFloat(raw);
    return Number.isFinite(value) ? value : null;
  };

  const parseFiniteInt = (raw) => {
    const value = parseInt(raw, 10);
    return Number.isFinite(value) ? value : null;
  };

  for (const line of lines) {
    const trimmed = line.trim();
    if (!trimmed) continue;

    const parts = trimmed.split(",").map((s) => s.trim());
    if (parts.length !== 17) {
      rejectLine("wrong_field_count", trimmed, { fieldCount: parts.length });
      continue;
    }

    const [
      seq,
      timestamp,
      latitude,
      longitude,
      altitude,
      speed,
      heading,
      satellites,
      hdop,
      max_g_force,
      max_lateral_g,
      rms_vibration,
      avg_g_force,
      gps_valid_raw,
      avg_x_raw,
      avg_y_raw,
      avg_z_raw,
    ] = parts;

    const seqNum = parseFiniteInt(seq);
    const latitudeNum = parseFiniteFloat(latitude);
    const longitudeNum = parseFiniteFloat(longitude);
    const altitudeNum = parseFiniteFloat(altitude);
    const speedMph = parseFiniteFloat(speed);
    const headingDeg = parseFiniteFloat(heading);
    const satellitesNum = parseFiniteInt(satellites);
    const hdopNum = parseFiniteFloat(hdop);
    const maxGForceNum = parseFiniteFloat(max_g_force);
    const maxLateralGNum = parseFiniteFloat(max_lateral_g);
    const rmsVibrationNum = parseFiniteFloat(rms_vibration);
    const avgGForceNum = parseFiniteFloat(avg_g_force);
    const avgX = parseFiniteFloat(avg_x_raw);
    const avgY = parseFiniteFloat(avg_y_raw);
    const avgZ = parseFiniteFloat(avg_z_raw);

    if (seqNum === null) {
      rejectLine("invalid_seq", trimmed);
      continue;
    }
    if (!timestamp) {
      rejectLine("missing_timestamp", trimmed);
      continue;
    }
    if (latitudeNum === null) {
      rejectLine("invalid_latitude", trimmed, { latitude });
      continue;
    }
    if (longitudeNum === null) {
      rejectLine("invalid_longitude", trimmed, { longitude });
      continue;
    }
    if (altitudeNum === null || speedMph === null || headingDeg === null ||
        satellitesNum === null || hdopNum === null || maxGForceNum === null ||
        maxLateralGNum === null || rmsVibrationNum === null || avgGForceNum === null ||
        avgX === null || avgY === null || avgZ === null) {
      rejectLine("invalid_numeric_field", trimmed);
      continue;
    }

    const gps_valid = gps_valid_raw === "1" || gps_valid_raw === "true" ? 1 : 0;
    const decomposed = decomposeG(avgX, avgY, gps_valid === 1);

    const normalizedLine = parts.join(",");
    const record_hash = await hashRecord(deviceId, normalizedLine);

    records.push({
      device_id: deviceId,
      record_hash,
      seq: seqNum,
      timestamp,
      latitude: latitudeNum,
      longitude: longitudeNum,
      altitude: altitudeNum,
      speed: speedMph,
      heading: headingDeg,
      satellites: satellitesNum,
      hdop: hdopNum,
      max_g_force: maxGForceNum,
      max_lateral_g: maxLateralGNum,
      rms_vibration: rmsVibrationNum,
      avg_g_force: avgGForceNum,
      gps_valid,
      avg_x: avgX,
      avg_y: avgY,
      avg_z: avgZ,
      ...decomposed,
    });
  }

  if (records.length === 0) {
    console.warn("/sync rejected batch", {
      deviceId,
      mac,
      lineCount: lines.length,
      parsed: records.length,
      invalidSkipped,
      skipped,
      firstInvalid,
    });
    return new Response(
      JSON.stringify({ error: "No valid records parsed", skipped, firstInvalid }),
      { status: 400, headers: { "Content-Type": "application/json" } }
    );
  }

  const stmt = db.prepare(
    `INSERT OR IGNORE INTO gps_logs
       (device_id, record_hash, seq, timestamp, latitude, longitude, altitude, speed, heading,
        satellites, hdop, max_g_force, max_lateral_g, rms_vibration, avg_g_force,
        gps_valid, avg_x, avg_y, avg_z, longitudinal_g, lateral_g, braking_g)
     VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)`
  );

  // D1 db.batch() is limited to 500 statements per call — chunk accordingly.
  const BATCH_SIZE = 500;
  let inserted = 0;

  try {
    for (let i = 0; i < records.length; i += BATCH_SIZE) {
      const chunk = records.slice(i, i + BATCH_SIZE);
      const results = await db.batch(
        chunk.map((r) =>
          stmt.bind(
            r.device_id, r.record_hash, r.seq, r.timestamp, r.latitude, r.longitude, r.altitude,
            r.speed, r.heading, r.satellites, r.hdop, r.max_g_force, r.max_lateral_g,
            r.rms_vibration, r.avg_g_force, r.gps_valid, r.avg_x, r.avg_y, r.avg_z,
            r.longitudinal_g, r.lateral_g, r.braking_g
          )
        )
      );
      // meta.changes reflects rows actually written; INSERT OR IGNORE sets it to
      // 0 for silently skipped duplicates, so this count is accurate.
      inserted += results.reduce((sum, r) => sum + (r.meta?.changes ?? 0), 0);
    }
  } catch (err) {
    console.error("D1 /sync error:", err);
    return new Response(
      JSON.stringify({ error: err.message }),
      { status: 500, headers: { "Content-Type": "application/json" } }
    );
  }

  const duplicateSkipped = records.length - inserted;
  skipped += duplicateSkipped;

  console.log("/sync accounting", {
    deviceId,
    mac,
    lineCount: lines.length,
    parsed: records.length,
    invalidSkipped,
    duplicateSkipped,
    inserted,
    skipped,
    accountedTotal: inserted + skipped,
    accountingMatchesParsed: (inserted + skipped) === records.length,
    accountingMatchesLines: (inserted + skipped) === lines.length,
    firstInvalid,
  });

  console.log("/sync ingest complete", {
    deviceId,
    mac,
    lineCount: lines.length,
    parsed: records.length,
    inserted,
    invalidSkipped,
    duplicateSkipped,
    skipped,
  });

  return new Response(
    JSON.stringify({ inserted, skipped }),
    { status: 200, headers: { "Content-Type": "application/json" } }
  );
}

// ---------------------------------------------------------------------------
// POST /metrics
//
// Body: single CSV line, exactly 17 fields:
//   total_distance_miles, top_speed_mph, zero_to_60_sec, zero_to_100_sec,
//   quarter_mile_sec, quarter_trap_mph, peak_accel_g, peak_braking_g,
//   peak_lateral_g, peak_jerk, peak_throttle_aggression, seconds_under_30,
//   seconds_30_to_60, seconds_60_to_100, seconds_over_100, moving_seconds,
//   stationary_seconds
//
// Query params: device_id (required), date as YYYY-MM-DD (required),
//              mac (optional — eFuse MAC address)
//
// INSERT OR REPLACE upserts on (device_id, date) — safe to re-send updated
// end-of-day metrics without leaving stale rows.
// ---------------------------------------------------------------------------
async function handleMetrics(request, db) {
  const url = new URL(request.url);
  const deviceId = url.searchParams.get("device_id");
  const date = url.searchParams.get("date");
  const mac = url.searchParams.get("mac");

  if (!deviceId) {
    return new Response("Missing device_id query parameter", { status: 400 });
  }
  if (!date) {
    return new Response("Missing date query parameter", { status: 400 });
  }

  await upsertDevice(db, deviceId, mac);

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
    await db
      .prepare(
        `INSERT OR REPLACE INTO trip_metrics
           (device_id, date, total_distance, top_speed, zero_to_60, zero_to_100,
            quarter_mile, quarter_trap, peak_accel_g, peak_braking_g, peak_lateral_g,
            peak_jerk, peak_throttle_aggression, seconds_under_30, seconds_30_to_60,
            seconds_60_to_100, seconds_over_100, moving_seconds, stationary_seconds)
         VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)`
      )
      .bind(
        deviceId,
        date,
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

// ---------------------------------------------------------------------------
// POST /query
//
// Purpose: Execute arbitrary read-only SQL against MotherDuck from a browser
//          hosted on a different origin (e.g. Cloudflare Pages web app).
//
// Auth: Requires X-Query-Password header matching env.QUERY_PASSWORD secret.
//       Always enforced — no unauthenticated access is permitted.
//
// Read-only enforcement: Two layers —
//   1. Write keyword guard: rejects SQL containing INSERT, UPDATE, DELETE,
//      DROP, CREATE, ALTER, TRUNCATE, REPLACE, ATTACH, DETACH, COPY, VACUUM,
//      or PRAGMA as whole words before the query is sent.
//   2. Session-level: immediately after connect(), the handler executes
//      SET motherduck_readonly = true, enforcing read-only mode at the
//      MotherDuck session level independent of the keyword guard.
//   Uses the shared MOTHERDUCK_CONNECTION_STRING (same as the sync handler).
//
// CORS: All responses include Access-Control-Allow-Origin: * so the endpoint
//       can be called from any browser origin. OPTIONS preflight returns 204.
// ---------------------------------------------------------------------------
const WRITE_KEYWORD_RE = /\b(INSERT|UPDATE|DELETE|DROP|CREATE|ALTER|TRUNCATE|REPLACE|ATTACH|DETACH|COPY|VACUUM|PRAGMA)\b/;

async function handleQuery(request, env) {
  const corsHeaders = {
    "Access-Control-Allow-Origin": "*",
    "Access-Control-Allow-Methods": "POST, OPTIONS",
    "Access-Control-Allow-Headers": "Content-Type, X-Query-Password",
  };

  // Handle CORS preflight.
  if (request.method === "OPTIONS") {
    return new Response(null, { status: 204, headers: corsHeaders });
  }

  const jsonError = (message, status) =>
    new Response(JSON.stringify({ error: message }), {
      status,
      headers: { ...corsHeaders, "Content-Type": "application/json" },
    });

  // Check QUERY_PASSWORD secret is configured.
  if (!env.QUERY_PASSWORD) {
    return jsonError("QUERY_PASSWORD secret not configured", 500);
  }

  // Authenticate via X-Query-Password header.
  const provided = request.headers.get("X-Query-Password");
  if (!provided || provided !== env.QUERY_PASSWORD) {
    return new Response("Unauthorized", { status: 401, headers: corsHeaders });
  }

  // Read SQL from plain-text body.
  const sql = await request.text();

  if (!sql || !sql.trim()) {
    return jsonError("Empty query", 400);
  }
  if (sql.length > 4000) {
    return jsonError("Query too long", 400);
  }

  // Read-only guard — reject any SQL containing write keywords as whole words.
  if (WRITE_KEYWORD_RE.test(sql.toUpperCase())) {
    return jsonError("Write operations are not permitted", 400);
  }

  // Execute against MotherDuck using the shared connection string.
  const client = createMotherDuckClient(env, {
    connectionTimeoutMillis: 10_000,
    query_timeout: 25_000,
  });

  try {
    await client.connect();
    // Enforce read-only mode at the session level as a second layer of defence.
    await client.query("SET motherduck_readonly = true");
    const result = await client.query(sql);
    return new Response(JSON.stringify(result.rows), {
      status: 200,
      headers: { ...corsHeaders, "Content-Type": "application/json" },
    });
  } catch (err) {
    // Log the message only — never log env vars, connection strings, or passwords.
    console.error("/query error:", err.message);
    return jsonError(err.message, 500);
  } finally {
    await client.end();
  }
}
