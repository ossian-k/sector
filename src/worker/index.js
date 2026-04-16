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
 * MotherDuck (synced every 5 minutes by the scheduled handler below).
 */

import { scheduledSync } from "./sync.js";
import { createMotherDuckClient } from "./motherduck.js";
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
// Read-only enforcement: The handler rejects SQL containing INSERT, UPDATE,
// DELETE, DROP, CREATE, ALTER, TRUNCATE, REPLACE, ATTACH, DETACH, COPY,
// VACUUM, or PRAGMA as whole words before the query is sent.
//
// Note: MotherDuck previously allowed `SET motherduck_readonly = true`, but
// that session setting is no longer accepted for this connection path.
// The keyword guard is therefore the only read-only enforcement layer here.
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
