/**
 * GPS Data Logger — Cloudflare Worker (D1 backend)
 *
 * Endpoints:
 *   POST /sync/challenge — issue per-device auth challenge
 *   POST /sync/session   — assign upload session + presigned PUT URLs
 *   POST /sync/commit    — commit uploaded objects for queue ingest
 *   POST /query    — execute read-only SQL against MotherDuck (browser web app)
 *
 * Ingest only for device endpoints. Post-trip analytics are run via
 * queue-driven MotherDuck sync waves after session commit.
 */

import { createReadOnlyMotherDuckClient } from "./motherduck.js";
import {
  handleSyncSession,
  handleSyncCommit,
  handleUploadQueue,
} from "./upload.js";
import {
  issueSyncChallenge,
  verifySignedSyncRequest,
} from "./auth.js";


export default {
  async queue(batch, env, ctx) {
    ctx.waitUntil(handleUploadQueue(batch, env));
  },

  async fetch(request, env) {
    const url = new URL(request.url);

    if (url.pathname === "/sync/session") {
      if (request.method !== "POST") {
        return new Response("Method Not Allowed", { status: 405 });
      }
      const auth = await verifySignedSyncRequest(request, env);
      if (!auth.ok) {
        return new Response("Unauthorized", { status: 401 });
      }
      return handleSyncSession(request, env);
    }

    if (url.pathname === "/sync/commit") {
      if (request.method !== "POST") {
        return new Response("Method Not Allowed", { status: 405 });
      }
      return handleSyncCommit(request, env);
    }

    if (url.pathname === "/sync/challenge") {
      if (request.method !== "POST") {
        return new Response("Method Not Allowed", { status: 405 });
      }
      return issueSyncChallenge(request, env);
    }

    if (url.pathname === "/query") {
      return handleQuery(request, env);
    }

    return new Response("Not Found", { status: 404 });
  },
};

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

// ---------------------------------------------------------------------------
// POST /query
//
// Purpose: Execute arbitrary read-only SQL against MotherDuck from a browser
//          hosted on a different origin (e.g. Cloudflare Pages web app).
//
// Auth: Requires X-Query-Password header matching env.QUERY_PASSWORD secret.
//       Always enforced — no unauthenticated access is permitted.
//
// Read-only enforcement: Enforced by MotherDuck, not by inspecting the SQL.
// This handler connects with MOTHERDUCK_QUERY_TOKEN — a service-account token
// that cannot see the production database directly. Production data is exposed
// to it only through a MotherDuck share, which is attached in read-only mode,
// so the engine refuses INSERT/UPDATE/DELETE/CREATE against it outright:
//
//   Cannot execute statement of type "DELETE" on database "sector_share"
//   which is attached in read-only mode!
//
// This replaces an earlier keyword denylist, which was both bypassable (a
// plain SELECT over read_csv('https://…') needs none of the blocked words) and
// wrong in the other direction (REPLACE is an ordinary DuckDB read construct,
// so legitimate queries were rejected).
//
// Residual, accepted: the service account can still write to its OWN database
// (my_db) if a query fully qualifies the target. No telemetry lives there, so
// the worst case is junk tables in a scratch database, not data loss.
//
// Freshness: the share auto-updates (MotherDuck polls ~1/min), but a new
// session does not automatically observe the newest snapshot, so each request
// issues REFRESH DATABASE before running the caller's SQL.
//
// CORS: All responses include Access-Control-Allow-Origin: * so the endpoint
//       can be called from any browser origin. OPTIONS preflight returns 204.
// ---------------------------------------------------------------------------

// Share alias to select and refresh. Must be a bare SQL identifier.
const QUERY_SHARE_ALIAS_RE = /^[A-Za-z_][A-Za-z0-9_]*$/;

// Length-equalised comparison, so a wrong password does not leak its prefix
// length through response timing.
function constantTimeEqual(left, right) {
  if (typeof left !== "string" || typeof right !== "string") return false;
  if (left.length !== right.length) return false;
  let diff = 0;
  for (let i = 0; i < left.length; i++) {
    diff |= left.charCodeAt(i) ^ right.charCodeAt(i);
  }
  return diff === 0;
}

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
  if (!constantTimeEqual(provided, env.QUERY_PASSWORD)) {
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

  // Execute as the read-only service account. No keyword filtering: writes are
  // refused by MotherDuck because the share is attached in read-only mode.
  const shareAlias = env.MOTHERDUCK_QUERY_SHARE_ALIAS || "sector_share";
  if (!QUERY_SHARE_ALIAS_RE.test(shareAlias)) {
    return jsonError("Invalid share alias configured", 500);
  }

  const client = createReadOnlyMotherDuckClient(env, {
    connectionTimeoutMillis: 10_000,
    query_timeout: 25_000,
  });

  try {
    await client.connect();

    // The service account connects to its own database, so unqualified table
    // names (SELECT ... FROM gps_logs) would not resolve. Point the session at
    // the share, then pull the newest snapshot before serving the query.
    await client.query(`USE ${shareAlias}`);
    await client.query(`REFRESH DATABASE ${shareAlias}`);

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
