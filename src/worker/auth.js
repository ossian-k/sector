const encoder = new TextEncoder();
const AUTH_CONTEXT = "sector-sync-auth-v1";
const AUTH_VERSION = "v1";
const CHALLENGE_TTL_MS = 5 * 60 * 1000;

function isoNowPlus(ms) {
  return new Date(Date.now() + ms).toISOString();
}

function hexToBytes(hex) {
  if (!hex || hex.length % 2 !== 0) throw new Error("Invalid hex");
  const out = new Uint8Array(hex.length / 2);
  for (let i = 0; i < out.length; i++) {
    out[i] = parseInt(hex.slice(i * 2, i * 2 + 2), 16);
  }
  return out;
}

function bytesToHex(bytes) {
  return Array.from(bytes).map((b) => b.toString(16).padStart(2, "0")).join("");
}

async function sha256Hex(input) {
  const bytes = typeof input === "string" ? encoder.encode(input) : input;
  const digest = await crypto.subtle.digest("SHA-256", bytes);
  return bytesToHex(new Uint8Array(digest));
}

async function hmacSha256(keyBytes, message) {
  const cryptoKey = await crypto.subtle.importKey(
    "raw",
    keyBytes,
    { name: "HMAC", hash: "SHA-256" },
    false,
    ["sign"],
  );
  const signature = await crypto.subtle.sign("HMAC", cryptoKey, encoder.encode(message));
  return new Uint8Array(signature);
}

async function deriveAuthKey(aesKeyHex) {
  const aesKeyBytes = hexToBytes(aesKeyHex);
  return hmacSha256(aesKeyBytes, AUTH_CONTEXT);
}

function constantTimeEqualHex(left, right) {
  if (!left || !right || left.length !== right.length) return false;
  let diff = 0;
  for (let i = 0; i < left.length; i++) {
    diff |= left.charCodeAt(i) ^ right.charCodeAt(i);
  }
  return diff === 0;
}

function canonicalString({ method, path, deviceId, challenge, bodyHash, version }) {
  return `${version}\n${method}\n${path}\n${deviceId}\n${challenge}\n${bodyHash}`;
}

export async function issueSyncChallenge(request, env) {
  let body;
  try {
    body = await request.json();
  } catch {
    return new Response(JSON.stringify({ error: "Invalid JSON" }), {
      status: 400,
      headers: { "Content-Type": "application/json" },
    });
  }

  const deviceId = body?.device_id;
  if (!deviceId) {
    return new Response(JSON.stringify({ error: "device_id is required" }), {
      status: 400,
      headers: { "Content-Type": "application/json" },
    });
  }

  const keyRow = await env.DB.prepare(
    `SELECT aes_key_hex FROM device_keys WHERE device_id = ?`
  ).bind(deviceId).first();
  if (!keyRow?.aes_key_hex) {
    return new Response("Unauthorized", { status: 401 });
  }

  // NOTE: challenge GC is intentionally NOT done here. This endpoint is on the
  // device's critical path, and D1 is a single-writer store that is frequently
  // saturated by the gps_logs ingest queue. Adding a DELETE write here made the
  // challenge request queue behind ingest (observed ~26s wall / 2ms CPU).
  // Expired/used challenges are still purged in verifySignedSyncRequest after a
  // successful session, which runs the same TTL DELETE off the hot path.
  const challenge = crypto.randomUUID().replace(/-/g, "");
  const expiresAt = isoNowPlus(CHALLENGE_TTL_MS);
  await env.DB.prepare(
    `INSERT OR REPLACE INTO sync_auth_challenges (device_id, challenge, expires_at)
     VALUES (?, ?, ?)`
  ).bind(deviceId, challenge, expiresAt).run();

  return new Response(JSON.stringify({
    auth_version: AUTH_VERSION,
    challenge,
    expires_at: expiresAt,
  }), {
    status: 200,
    headers: { "Content-Type": "application/json" },
  });
}

export async function verifySignedSyncRequest(request, env) {
  const version = request.headers.get("X-Auth-Version");
  const deviceIdHeader = request.headers.get("X-Device-Id");
  const challenge = request.headers.get("X-Challenge");
  const bodyHash = request.headers.get("X-Body-SHA256");
  const signature = request.headers.get("X-Signature");

  if (!version || !deviceIdHeader || !challenge || !bodyHash || !signature) {
    return { ok: false };
  }
  if (version !== AUTH_VERSION) {
    return { ok: false };
  }

  let rawBody = "";
  let parsedBody = null;
  try {
    const clone = request.clone();
    rawBody = await clone.text();
    parsedBody = rawBody.length > 0 ? JSON.parse(rawBody) : null;
  } catch {
    return { ok: false };
  }

  if (!parsedBody?.device_id || parsedBody.device_id !== deviceIdHeader) {
    return { ok: false };
  }

  const computedBodyHash = await sha256Hex(rawBody);
  if (!constantTimeEqualHex(bodyHash, computedBodyHash)) {
    return { ok: false };
  }

  const challengeRow = await env.DB.prepare(
    `SELECT expires_at, used_at
       FROM sync_auth_challenges
      WHERE device_id = ? AND challenge = ?`
  ).bind(deviceIdHeader, challenge).first();
  if (!challengeRow || challengeRow.used_at || challengeRow.expires_at <= new Date().toISOString()) {
    return { ok: false };
  }

  const keyRow = await env.DB.prepare(
    `SELECT aes_key_hex FROM device_keys WHERE device_id = ?`
  ).bind(deviceIdHeader).first();
  if (!keyRow?.aes_key_hex) {
    return { ok: false };
  }

  const authKey = await deriveAuthKey(keyRow.aes_key_hex);
  const canonical = canonicalString({
    version,
    method: request.method,
    path: new URL(request.url).pathname,
    deviceId: deviceIdHeader,
    challenge,
    bodyHash,
  });
  const expectedSignature = bytesToHex(await hmacSha256(authKey, canonical));
  if (!constantTimeEqualHex(signature, expectedSignature)) {
    return { ok: false };
  }

  const usedAt = new Date().toISOString();
  const consumeResult = await env.DB.prepare(
    `UPDATE sync_auth_challenges
        SET used_at = ?
      WHERE device_id = ? AND challenge = ? AND used_at IS NULL`
  ).bind(usedAt, deviceIdHeader, challenge).run();
  if ((consumeResult.meta?.changes ?? 0) !== 1) {
    return { ok: false };
  }

  await env.DB.prepare(
    `DELETE FROM sync_auth_challenges
      WHERE used_at IS NOT NULL OR expires_at <= ?`
  ).bind(usedAt).run();

  return { ok: true, body: parsedBody };
}
