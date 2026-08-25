import { AwsClient } from "aws4fetch";
import { isSyncWakeupMessage, handleSyncWakeup, markSessionReadyForSync } from "./sync.js";
import { decryptLogObject } from "./records.js";
import { checkSourceAttribution } from "./attribution.js";
import { coversRange } from "./skip.js";

const encoder = new TextEncoder();
const UPLOAD_URL_TTL_MS = 15 * 60 * 1000;
const UPLOAD_URL_TTL_S = Math.floor(UPLOAD_URL_TTL_MS / 1000);
let presignClient = null;

function json(body, status = 200) {
  return new Response(JSON.stringify(body), {
    status,
    headers: { "Content-Type": "application/json" },
  });
}

function parseFiniteFloat(raw) {
  const value = parseFloat(raw);
  return Number.isFinite(value) ? value : null;
}

function parseFiniteInt(raw) {
  const value = parseInt(raw, 10);
  return Number.isFinite(value) ? value : null;
}

function isoNowPlus(ms) {
  return new Date(Date.now() + ms).toISOString();
}

function isPermanentIngestError(err) {
  const message = String(err?.message || err || "").toLowerCase();
  if (!message) {
    return false;
  }

  return [
    "no column named",
    "missing device key",
    "hmac verification failed",
    "unsupported record version",
    "wrong size",
    "unexpected encrypted log size",
    "file too short to contain iv",
  ].some((fragment) => message.includes(fragment));
}

// Statuses a duplicate queue message or the reconciler must never re-enqueue
// past. Single exported source of truth so the reconciler and any future
// terminal state only need to be added here once. See AGENTS.md's "Upload
// ingest reconciliation" section.
//
// 'ingested_by_reference' rows have no R2 object at all (see the cross-route
// skip in handleSyncSession), so they are terminal in the strongest sense:
// there is nothing to fetch, decrypt, or retry. Adding it here is
// load-bearing for isSessionComplete below, not just hygiene -- a session
// mixing one skipped file with one real upload would otherwise never reach
// committedCount === ingestedCount, markSessionReadyForSync would never fire,
// and the MotherDuck refresh for that drive would silently never happen.
//
// The Phase-H coverage query in handleSyncSession deliberately does NOT use
// this list and keeps its own hardcoded 'ingested' literal. Including
// by-reference rows there would be actively unsafe, not merely conservative:
// coversRange sums ingested_row_count across tiling rows, so a by-reference
// row overlapping real rows double-counts and biases toward "covered" -- the
// one direction skip.js:26-34 exists to prevent. Read that before widening
// the coverage filter.
export const TERMINAL_INGEST_STATUSES = new Set(["ingested", "ingested_by_reference"]);

// Every value here is a fixed code-defined literal (never user input), so
// splicing this directly into SQL is safe. This is what makes
// TERMINAL_INGEST_STATUSES an actual single source of truth rather than a
// decorative constant: the claim gate, the final UPDATE, and
// isSessionComplete below all build their terminal-state check from this
// string instead of re-hardcoding 'ingested'.
const TERMINAL_INGEST_STATUS_LIST = [...TERMINAL_INGEST_STATUSES].map((s) => `'${s}'`).join(", ");

const PROCESSING_LEASE_MS = 15 * 60 * 1000;

// The exact payload shape the queue consumer (handleUploadQueue/processUpload)
// expects. Shared by both commit branches and the reconciler's re-enqueue
// lanes so the message shape can't drift between callers.
export function buildIngestMessage(row, { deviceId, sessionId, objectKey, path }) {
  return {
    deviceId,
    sessionId,
    objectKey,
    path,
    fileType: row.file_type,
    mac: row.mac ?? null,
    sourceDeviceId: row.source_device_id ?? null,
    contentKeyDeviceId: row.content_key_device_id ?? null,
    fileId: row.file_id ?? null,
  };
}

// The identical check handleSyncCommit runs against the request body: an
// exact size match against R2's HEAD is what makes a commit safe to trust.
export async function verifyObjectSize(env, objectKey, sizeBytes) {
  const object = await env.RAW_UPLOADS.head(objectKey);
  return Boolean(object) && object.size === sizeBytes;
}

// Shared middle of the commit path: flip the row to committed and hand it to
// the ingest queue. Callers (handleSyncCommit's two protocol branches, and
// the reconciler's dropped-commit lane) decide what to do with a failed
// verifyObjectSize check — this only runs once that's already confirmed ok.
export async function commitAndEnqueue(env, row, { deviceId, sessionId, objectKey, path }) {
  await env.DB.prepare(
    `UPDATE upload_objects
        SET upload_state = 'committed', committed_at = ?, ingest_status = 'queued'
      WHERE device_id = ? AND session_id = ? AND object_key = ?`
  ).bind(new Date().toISOString(), deviceId, sessionId, objectKey).run();

  await env.UPLOAD_INGEST_QUEUE.send(
    buildIngestMessage(row, { deviceId, sessionId, objectKey, path })
  );
}


export async function upsertDevice(db, deviceId, mac) {
  const now = new Date().toISOString();
  const normalizedMac = mac ?? null;
  const insert = normalizedMac === null
    ? db.prepare(
      `INSERT INTO devices (device_id, mac, first_seen, last_seen)
       SELECT ?, NULL, ?, ?
        WHERE NOT EXISTS (
          SELECT 1 FROM devices WHERE device_id = ? AND mac IS NULL
        )`
    ).bind(deviceId, now, now, deviceId)
    : db.prepare(
      `INSERT OR IGNORE INTO devices (device_id, mac, first_seen, last_seen)
       VALUES (?, ?, ?, ?)`
    ).bind(deviceId, normalizedMac, now, now);
  const update = normalizedMac === null
    ? db.prepare(
      `UPDATE devices SET last_seen = ? WHERE device_id = ? AND mac IS NULL`
    ).bind(now, deviceId)
    : db.prepare(
      `UPDATE devices SET last_seen = ? WHERE device_id = ? AND mac = ?`
    ).bind(now, deviceId, normalizedMac);
  await db.batch([insert, update]);
}

async function getDeviceRole(db, deviceId) {
  const row = await db.prepare(
    `SELECT role FROM device_keys WHERE device_id = ?`
  ).bind(deviceId).first();
  return row?.role ?? null;
}

async function isGatewaySourceAuthorized(db, gatewayDeviceId, sourceDeviceId) {
  const row = await db.prepare(
    `SELECT 1 AS authorized
       FROM gateway_sources
      WHERE gateway_device_id = ? AND source_device_id = ?`
  ).bind(gatewayDeviceId, sourceDeviceId).first();
  return Boolean(row?.authorized);
}

function buildObjectKey(deviceId, fileType, path) {
  const normalizedPath = String(path || "")
    .replace(/\\/g, "/")
    .replace(/^\/+/, "")
    .replace(/\/+/g, "/");

  if (normalizedPath) {
    const safeSegments = normalizedPath
      .split("/")
      .filter(Boolean)
      .map((segment) => segment.replace(/[^A-Za-z0-9._-]/g, "_"));
    if (safeSegments.length > 0) {
      return safeSegments.join("/");
    }
  }

  const safeDeviceId = String(deviceId || "unknown").replace(/[^A-Za-z0-9._-]/g, "_");
  const safeFileType = String(fileType || "upload").replace(/[^A-Za-z0-9._-]/g, "_");
  return `${safeDeviceId}/${safeFileType}/upload.bin`;
}

function buildV3ObjectKey(deviceId, fileType, path, fileId) {
  const safeDeviceId = String(deviceId || "unknown").replace(/[^A-Za-z0-9._-]/g, "_");
  // Include the authenticated uploader as well as the content identity. This
  // deliberately gives the car and gateway separate R2 objects for the same
  // bytes while keeping retries by one route deterministic.
  return `${safeDeviceId}/closed-v3/${fileId}/${buildObjectKey(deviceId, fileType, path)}`;
}

function encodeObjectKey(objectKey) {
  return objectKey
    .split("/")
    .map((segment) => encodeURIComponent(segment))
    .join("/");
}

function getPresignClient(env) {
  if (!env.R2_ACCESS_KEY_ID || !env.R2_SECRET_ACCESS_KEY) {
    throw new Error("Missing R2 S3 credentials");
  }

  if (!presignClient) {
    presignClient = new AwsClient({
      service: "s3",
      region: "auto",
      accessKeyId: env.R2_ACCESS_KEY_ID,
      secretAccessKey: env.R2_SECRET_ACCESS_KEY,
    });
  }

  return presignClient;
}

async function createPresignedUploadUrl(env, objectKey) {
  if (!env.R2_ACCOUNT_ID || !env.R2_BUCKET_NAME) {
    throw new Error("Missing R2 account or bucket configuration");
  }

  const client = getPresignClient(env);
  const baseUrl =
    `https://${env.R2_ACCOUNT_ID}.r2.cloudflarestorage.com/` +
    `${encodeURIComponent(env.R2_BUCKET_NAME)}/${encodeObjectKey(objectKey)}` +
    `?X-Amz-Expires=${UPLOAD_URL_TTL_S}`;

  const signedRequest = await client.sign(
    new Request(baseUrl, { method: "PUT" }),
    {
      aws: { signQuery: true },
    },
  );

  return signedRequest.url.toString();
}

async function ingestBinaryRecords(db, deviceId, mac, records) {
  await upsertDevice(db, deviceId, mac);

  if (records.length === 0) {
    return { inserted: 0, skipped: 0 };
  }

  // UNIQUE(device_id, seq, timestamp) provides idempotent deduplication.
  //
  // Every measurement column is nullable, which is what lets one statement
  // serve all three record versions: a v3 record binds NULL into the legacy
  // orientation columns, and a v1/v2 record binds NULL into the v3 columns.
  // `?? null` throughout — never coalesce a missing field to 0, which would be
  // indistinguishable from a real reading.
  const stmt = db.prepare(
    `INSERT OR IGNORE INTO gps_logs
       (device_id, seq, timestamp, latitude, longitude, altitude, speed, heading,
        satellites, hdop, max_g_force, max_lateral_g, rms_vibration, avg_g_force,
        gps_valid, avg_x, avg_y, avg_z, gyro_x, gyro_y, gyro_z, longitudinal_g, lateral_g,
        vertical_g, yaw_rate_dps, mount_yaw_offset_deg, mount_roll_offset_deg,
        mount_pitch_offset_deg, mount_status_bits, peak_jerk,
        record_version, peak_jerk_x, peak_jerk_y, peak_jerk_z, accel_path)
     VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)`
  );

  let inserted = 0;
  for (let i = 0; i < records.length; i += 500) {
    const chunk = records.slice(i, i + 500);
    const results = await db.batch(
      chunk.map((r) =>
        stmt.bind(
          deviceId, r.seq, r.timestamp, r.latitude, r.longitude, r.altitude,
          r.speed, r.heading, r.satellites, r.hdop, r.max_g_force, r.max_lateral_g ?? null,
          r.rms_vibration, r.avg_g_force ?? null, r.gps_valid, r.avg_x, r.avg_y, r.avg_z,
          r.gyro_x, r.gyro_y, r.gyro_z, r.longitudinal_g ?? null, r.lateral_g ?? null,
          r.vertical_g ?? null, r.yaw_rate_dps ?? null, r.mount_yaw_offset_deg ?? null,
          r.mount_roll_offset_deg ?? null,
          r.mount_pitch_offset_deg ?? null, r.mount_status_bits ?? null, r.peak_jerk ?? null,
          r.record_version ?? null, r.peak_jerk_x ?? null, r.peak_jerk_y ?? null,
          r.peak_jerk_z ?? null, r.accel_path ?? null
        )
      )
    );
    inserted += results.reduce((sum, r) => sum + (r.meta?.changes ?? 0), 0);
  }

  const skipped = records.length - inserted;
  return { inserted, skipped };
}

export async function handleSyncSession(request, env) {
  const body = await request.json();
  const deviceId = body?.device_id;
  const mac = body?.mac ?? null;
  const files = Array.isArray(body?.files) ? body.files : [];

  if (!deviceId || files.length === 0) {
    return json({ error: "device_id and files are required" }, 400);
  }

  await upsertDevice(env.DB, deviceId, mac);

  const requesterRole = await getDeviceRole(env.DB, deviceId);

  const requestedSourceIds = [...new Set(files.flatMap((file) => [
    file?.source_device_id, file?.content_key_device_id,
  ]).filter((value) => typeof value === "string" && value.length > 0))];
  const sourceRoles = new Map();
  const authorizedSources = new Map();
  for (const sourceId of requestedSourceIds) {
    sourceRoles.set(sourceId, await getDeviceRole(env.DB, sourceId));
    authorizedSources.set(
      sourceId,
      requesterRole === "gateway" &&
        await isGatewaySourceAuthorized(env.DB, deviceId, sourceId),
    );
  }

  const sessionId = crypto.randomUUID();
  const commitToken = crypto.randomUUID().replace(/-/g, "");
  const uploads = [];
  const uploadExpiresAt = isoNowPlus(UPLOAD_URL_TTL_MS);

  for (const file of files) {
    const path = file?.path;
    const fileType = file?.type;
    const sizeBytes = Number(file?.size_bytes ?? 0);
    const mtimeEpoch = Number(file?.mtime_epoch ?? 0);
    const rawSourceId = file?.source_device_id ?? null;
    const rawContentKeyDeviceId = file?.content_key_device_id ?? null;
    const fileId = typeof file?.file_id === "string" && /^[0-9a-fA-F]{32}$/.test(file.file_id)
      ? file.file_id.toLowerCase()
      : null;
    const parsedCrc32 = Number(file?.crc32);
    const crc32 = file?.crc32 != null && Number.isInteger(parsedCrc32) &&
      parsedCrc32 >= 0 && parsedCrc32 <= 0xFFFFFFFF
      ? parsedCrc32
      : null;

    if (!path || !fileType || !sizeBytes || fileType === "metrics") {
      continue;
    }

    const attribution = checkSourceAttribution({
      requesterRole,
      sourceDeviceId: rawSourceId,
      contentKeyDeviceId: rawContentKeyDeviceId,
      sourceRole: rawSourceId ? sourceRoles.get(rawSourceId) ?? null : null,
      sourceAuthorized: rawSourceId ? authorizedSources.get(rawSourceId) ?? false : false,
    });
    if (!attribution.ok) {
      return json({ error: attribution.error }, 403);
    }
    const sourceDeviceId = attribution.sourceDeviceId;
    const contentKeyDeviceId = attribution.contentKeyDeviceId;
    const identityDeviceId = sourceDeviceId ?? deviceId;

    if (file?.file_id && !fileId) {
      uploads.push({ path, error: "invalid_file_id" });
      continue;
    }
    if (fileId && crc32 === null) {
      uploads.push({ path, file_id: fileId, error: "missing_crc32" });
      continue;
    }

    // A v3 duplicate is identity-based, not path-based. The same bytes are
    // safe to deliver by car Wi-Fi and gateway relay; mismatching bytes under
    // one identity are persistent conflicts, never silent replacement.
    let identityRows = [];
    let routeExisting = null;
    if (fileId) {
      const identityResult = await env.DB.prepare(
        `SELECT device_id, path, size_bytes, crc32, object_key, upload_state, ingest_status,
                first_seq, last_seq, first_ts, last_ts, attributed_device_id
           FROM upload_objects WHERE identity_device_id = ? AND file_id = ?`
      ).bind(identityDeviceId, fileId).all();
      identityRows = identityResult.results ?? [];
      const conflicting = identityRows.find((row) =>
        row.size_bytes == null || row.crc32 == null ||
        Number(row.size_bytes) !== sizeBytes || Number(row.crc32) !== crc32
      );
      if (conflicting) {
        await env.DB.prepare(
          `INSERT INTO upload_identity_conflicts
             (identity_device_id, file_id, existing_size_bytes, existing_crc32,
              observed_size_bytes, observed_crc32, requester_device_id, path)
           VALUES (?, ?, ?, ?, ?, ?, ?, ?)`
        ).bind(
          identityDeviceId, fileId,
          Number(conflicting.size_bytes ?? -1), Number(conflicting.crc32 ?? -1),
          sizeBytes, crc32, deviceId, path,
        ).run();
        uploads.push({ path, file_id: fileId, error: "identity_conflict" });
        continue;
      }

      routeExisting = identityRows.find((row) =>
        row.device_id === deviceId && row.path === path
      ) ?? null;
      if (routeExisting) {
        const safelyStored =
          (routeExisting.upload_state === "committed" || routeExisting.upload_state === "ingested") &&
          routeExisting.ingest_status !== "failed";
        if (safelyStored) {
          uploads.push({
            path,
            object_key: routeExisting.object_key,
            already_committed: true,
          });
          continue;
        }
      }

      // Cross-route no-PUT skip. This exact identity has already been
      // delivered and independently HMAC-verified by the *other* route (car
      // Wi-Fi vs. gateway relay). Re-PUTting the same bytes buys nothing but
      // airtime, which is the scarce resource at the end of a driving day on
      // a patchy 4G hotspot.
      //
      // This deliberately fires whether or not this route already has a row
      // of its own, so long as that row is not safely stored -- a route whose
      // own delivery is pending, failed, or reconciler-exhausted still has
      // nothing to gain from re-uploading bytes another route already got
      // ingested. (A safely-stored row never reaches here; the retry shortcut
      // above returns first.) The row searched for is always *another*
      // route's: a route may never be accepted on the strength of itself, or
      // reference_object_key would point at its own key, which by definition
      // has no object behind it.
      //
      // Match on the exact 'ingested' literal, NOT TERMINAL_INGEST_STATUSES.
      // Only a genuinely ingested row proves an R2 object exists; accepting a
      // row that was itself skipped would let a third route reference a key
      // with nothing behind it, and chain references to nothing.
      //
      // Safe because the conflicting check above already rejected any row
      // whose size_bytes/crc32 disagree with what this route is claiming, so
      // a surviving match is the same content by both identity and checksum.
      // The first-ever delivery of an identity is unaffected: identityRows is
      // empty for it, so every identity is still physically uploaded and
      // HMAC-verified at least once.
      //
      // The cost: this row is now terminal in D1 and the firmware renames its
      // file to .done, so neither the reconciler nor the device will ever
      // re-offer these bytes. reference_object_key is the only thread back to
      // the object this was accepted on the strength of.
      const referenced = identityRows.find((row) =>
        row.ingest_status === "ingested" &&
        !(row.device_id === deviceId && row.path === path)
      );
      if (referenced) {
        // This route's own key, never the referenced row's: the one-R2-object-
        // per-route/per-device invariant still holds, and a future audit can
        // tell "no object was ever PUT here" from "the object moved".
        const skipObjectKey = buildV3ObjectKey(deviceId, fileType, path, fileId);

        // INSERT OR REPLACE against UNIQUE (device_id, path, size_bytes,
        // mtime_epoch) is delete-then-insert: a pre-existing row with the same
        // path/size/mtime but a different file_id (the post-NVS-incident case
        // the comment below warns about) is silently clobbered, resetting
        // id/uploaded_at/error_text. That exposure predates this block -- the
        // Phase-H insert has it too -- but this path reaches it far more
        // often. Documented rather than fixed here so it isn't rediscovered
        // the hard way.
        //
        // ingested_row_count is deliberately left at its 0 default: those
        // records are already counted under the route that actually ingested
        // them, so this row must never contribute to coversRange's row-count
        // backstop. 0 is also the safe direction if that filter is ever
        // relaxed -- it under-counts, biasing toward re-upload.
        await env.DB.prepare(
          `INSERT OR REPLACE INTO upload_objects
             (device_id, mac, path, file_type, size_bytes, mtime_epoch, session_id,
              object_key, upload_token, upload_expires_at, upload_state, ingest_status,
              committed_at, reference_object_key, source_device_id, identity_device_id,
              file_id, crc32, content_key_device_id, attributed_device_id,
              first_seq, last_seq, first_ts, last_ts)
           VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 'committed', 'ingested_by_reference',
                   ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)`
        ).bind(
          deviceId, mac, path, fileType, sizeBytes, mtimeEpoch, sessionId,
          skipObjectKey, commitToken, uploadExpiresAt,
          new Date().toISOString(), referenced.object_key,
          sourceDeviceId, identityDeviceId, fileId, crc32, contentKeyDeviceId,
          referenced.attributed_device_id ?? sourceDeviceId ?? deviceId,
          referenced.first_seq ?? null, referenced.last_seq ?? null,
          referenced.first_ts ?? null, referenced.last_ts ?? null,
        ).run();

        uploads.push({ path, object_key: skipObjectKey, already_committed: true });
        continue;
      }
    }

    // Legacy uploads have no content identity, so retain the historical
    // path/size/mtime lookup. V3 files must never fall back to it: a repeated
    // path after an NVS incident is a different file unless file_id agrees.
    const existing = fileId ? null : await env.DB.prepare(
      `SELECT object_key, upload_state, ingest_status
         FROM upload_objects
        WHERE device_id = ? AND path = ? AND size_bytes = ? AND mtime_epoch = ?`
    ).bind(deviceId, path, sizeBytes, mtimeEpoch).first();

    if ((existing?.upload_state === "committed" || existing?.upload_state === "ingested") &&
        existing?.ingest_status !== "failed") {
      uploads.push({ path, object_key: existing.object_key, already_committed: true });
      continue;
    }

    // A pending/failed route receives a fresh PUT URL for its existing object.
    // A matching identity arriving by a different uploader/route receives its
    // own object key and PUT: double upload is deliberate, with D1 record-level
    // deduplication as the backstop rather than a session-time suppression.
    const objectKey = routeExisting?.object_key ?? (fileId
      ? buildV3ObjectKey(deviceId, fileType, path, fileId)
      : buildObjectKey(deviceId, fileType, path));

    // Server-authoritative skip (plan §8, Phase H): if the car offers a
    // content summary for this file, check whether that range is already
    // fully ingested — relayed via the gateway or uploaded by this car
    // earlier — from upload_objects alone. Never gps_logs (write-only on
    // D1, see d1/schema.sql). Attributed to the source
    // car for a gateway relay, same as ingest time.
    const firstSeq = Number.isFinite(Number(file?.first_seq)) ? Number(file.first_seq) : null;
    const lastSeq = Number.isFinite(Number(file?.last_seq)) ? Number(file.last_seq) : null;
    const firstTs = typeof file?.first_ts === "string" ? file.first_ts : null;
    const lastTs = typeof file?.last_ts === "string" ? file.last_ts : null;
    const recordCount = Number(file?.record_count ?? 0);
    const hasSummary = recordCount > 0 &&
      firstSeq !== null && lastSeq !== null && firstTs && lastTs;

    // Once another delivery of this exact identity exists, never let coverage
    // turn this route into a no-PUT shortcut. This preserves the deliberate
    // car + gateway double-delivery invariant and also guarantees retries of a
    // pending/failed route physically upload again.
    const requiresPhysicalV3Put = fileId && identityRows.length > 0;
    if (hasSummary && !requiresPhysicalV3Put) {
      const attributedForSkip = sourceDeviceId ?? deviceId;
      const coverageRows = await env.DB.prepare(
        `SELECT first_seq, last_seq, first_ts, last_ts, ingested_row_count
           FROM upload_objects
          WHERE attributed_device_id = ? AND ingest_status = 'ingested'
            AND first_seq IS NOT NULL
            AND last_seq >= ? AND first_seq <= ?
            AND last_ts >= ? AND first_ts <= ?`
      ).bind(attributedForSkip, firstSeq, lastSeq, firstTs, lastTs).all();

      if (coversRange(coverageRows.results ?? [], { firstSeq, lastSeq, firstTs, lastTs })) {
        // ingested_row_count carries the offered record_count forward so a
        // later file's coverage check can still use this row as tiling
        // material for its own row-count backstop — without it, the column
        // defaults to 0 and every future check spanning this row
        // under-counts, biasing toward unnecessary re-uploads.
        await env.DB.prepare(
          `INSERT OR REPLACE INTO upload_objects
             (device_id, mac, path, file_type, size_bytes, mtime_epoch, session_id,
              object_key, upload_token, upload_expires_at, upload_state, ingest_status,
              ingested_row_count, source_device_id, identity_device_id, file_id, crc32, content_key_device_id, attributed_device_id,
              first_seq, last_seq, first_ts, last_ts)
           VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 'committed', 'ingested', ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)`
        ).bind(
          deviceId, mac, path, fileType, sizeBytes, mtimeEpoch, sessionId,
          objectKey, commitToken, uploadExpiresAt, recordCount, sourceDeviceId, identityDeviceId, fileId, crc32, contentKeyDeviceId,
          attributedForSkip, firstSeq, lastSeq, firstTs, lastTs
        ).run();

        uploads.push({ path, object_key: objectKey, already_committed: true });
        continue;
      }
    }

    const putUrl = await createPresignedUploadUrl(env, objectKey);

    await env.DB.prepare(
      `INSERT OR REPLACE INTO upload_objects
         (device_id, mac, path, file_type, size_bytes, mtime_epoch, session_id,
          object_key, upload_token, upload_expires_at, upload_state, ingest_status,
          source_device_id, identity_device_id, file_id, crc32, content_key_device_id)
       VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 'pending', 'pending', ?, ?, ?, ?, ?)`
    ).bind(deviceId, mac, path, fileType, sizeBytes, mtimeEpoch, sessionId, objectKey, commitToken, uploadExpiresAt,
            sourceDeviceId, identityDeviceId, fileId, crc32, contentKeyDeviceId).run();

    uploads.push({
      path,
      object_key: objectKey,
      put_url: putUrl,
    });
  }

  return json({ session_id: sessionId, commit_token: commitToken, upload_expires_at: uploadExpiresAt, uploads });
}

export async function handleSyncCommit(request, env) {
  const body = await request.json();
  const deviceId = body?.device_id;
  const sessionId = body?.session_id;
  const commitToken = body?.commit_token;
  const files = Array.isArray(body?.files) ? body.files : [];
  const protocol = Number(body?.protocol ?? 1);

  if (!deviceId || !sessionId || !commitToken || files.length === 0) {
    return json({ error: "device_id, session_id, commit_token and files are required" }, 400);
  }

  const tokenRow = await env.DB.prepare(
    `SELECT upload_token
       FROM upload_objects
      WHERE device_id = ? AND session_id = ?
      LIMIT 1`
  ).bind(deviceId, sessionId).first();
  if (!tokenRow?.upload_token || tokenRow.upload_token !== commitToken) {
    return json({ error: "Invalid commit token" }, 401);
  }

  let committed = 0;

  // protocol < 2: legacy abort-on-first-error behavior, kept byte-for-byte so
  // devices that don't send "protocol":2 can't receive the new response
  // shape — a 200-with-per-file-results looks like total success to firmware
  // that discards the commit body, which would delete unacked files. Remove
  // this branch once all 5 cars and the gateway are confirmed on v2 firmware.
  if (protocol < 2) {
    for (const file of files) {
      const objectKey = file?.object_key;
      const path = file?.path;
      const sizeBytes = Number(file?.size_bytes ?? 0);

      if (!objectKey || !path || !sizeBytes) {
        continue;
      }

      const sizeOk = await verifyObjectSize(env, objectKey, sizeBytes);
      if (!sizeOk) {
        return json({ error: `Missing or size-mismatched object for ${path}` }, 409);
      }

      const row = await env.DB.prepare(
      `SELECT file_type, mac, source_device_id, content_key_device_id, file_id
           FROM upload_objects
          WHERE device_id = ? AND session_id = ? AND object_key = ?`
      ).bind(deviceId, sessionId, objectKey).first();

      if (!row) {
        return json({ error: `Unknown upload object ${objectKey}` }, 404);
      }

      await commitAndEnqueue(env, row, { deviceId, sessionId, objectKey, path });
      committed++;
    }

    return json({ committed });
  }

  const results = [];
  for (const file of files) {
    const objectKey = file?.object_key;
    const path = file?.path ?? null;
    const sizeBytes = Number(file?.size_bytes ?? 0);

    if (!objectKey || !path || !sizeBytes) {
      results.push({ path, status: "error", error: "bad_request" });
      continue;
    }

    const row = await env.DB.prepare(
      `SELECT file_type, mac, source_device_id, content_key_device_id, file_id, upload_state
         FROM upload_objects
        WHERE device_id = ? AND session_id = ? AND object_key = ?`
    ).bind(deviceId, sessionId, objectKey).first();

    if (!row) {
      results.push({ path, status: "error", error: "unknown_object" });
      continue;
    }

    // Commit requests are retried whenever the response is lost.  Once the
    // state transition is durable, acknowledge that retry without requiring
    // the object to still be available or enqueueing a duplicate ingest job.
    if (row.upload_state === "committed" || row.upload_state === "ingested") {
      committed++;
      results.push({ path, status: "committed" });
      continue;
    }

    const sizeOk = await verifyObjectSize(env, objectKey, sizeBytes);
    if (!sizeOk) {
      results.push({ path, status: "error", error: "size_mismatch" });
      continue;
    }

    await commitAndEnqueue(env, row, { deviceId, sessionId, objectKey, path });
    committed++;
    results.push({ path, status: "committed" });
  }

  return json({ committed, results });
}

async function processUpload(payload, env) {
  const now = new Date().toISOString();
  const leaseExpiresAt = isoNowPlus(PROCESSING_LEASE_MS);
  const claim = await env.DB.prepare(
    `UPDATE upload_objects
        SET ingest_status = 'processing',
            processing_lease_expires_at = ?,
            ingest_attempts = ingest_attempts + 1,
            last_attempt_at = ?
      WHERE device_id = ? AND object_key = ?
        AND ingest_status NOT IN (${TERMINAL_INGEST_STATUS_LIST})
        AND NOT (ingest_status = 'processing' AND processing_lease_expires_at > ?)`
  ).bind(leaseExpiresAt, now, payload.deviceId, payload.objectKey, now).run();

  if ((claim.meta?.changes ?? 0) === 0) {
    // Row is either terminal (ingested) or already being worked under a live
    // lease by another delivery of this at-least-once message. Never fetch
    // or decrypt in that case — reconcile.js lane 3 is the backstop if the
    // lease holder crashed without finishing.
    return { claimed: false };
  }

  const object = await env.RAW_UPLOADS.get(payload.objectKey);
  if (!object) {
    throw new Error("Uploaded object not found in R2");
  }

  const keyDeviceId = payload.contentKeyDeviceId ?? payload.deviceId;
  const keyRow = await env.DB.prepare(
    `SELECT aes_key_hex FROM device_keys WHERE device_id = ?`
  ).bind(keyDeviceId).first();
  if (!keyRow?.aes_key_hex) {
    throw new Error(`Missing device key for ${keyDeviceId}`);
  }

  const records = await decryptLogObject(await object.arrayBuffer(), keyRow.aes_key_hex,
                                         { requireHmac: Boolean(payload.fileId) });

  // A gateway-relayed file decrypts with the authorized source car key while
  // rows remain attributed to that car, with mac left
  // unset since the gateway — not the car — is the physical device that
  // authenticated and uploaded this object (plan §7).
  const attributedDeviceId = payload.sourceDeviceId ?? payload.deviceId;
  const attributedMac = payload.sourceDeviceId ? null : payload.mac;
  const result = await ingestBinaryRecords(env.DB, attributedDeviceId, attributedMac, records);

  // Coverage bounds (Phase H, §8) are grounded in what actually landed here,
  // not the car's offered claim — min/max seq and min/max ISO8601 timestamp
  // over the decrypted records, free since they're already in memory. NULL
  // for an empty file, which the skip query's `first_seq IS NOT NULL` guard
  // then correctly never matches.
  let firstSeq = null;
  let lastSeq = null;
  let firstTs = null;
  let lastTs = null;
  for (const r of records) {
    if (firstSeq === null || r.seq < firstSeq) firstSeq = r.seq;
    if (lastSeq === null || r.seq > lastSeq) lastSeq = r.seq;
    if (firstTs === null || r.timestamp < firstTs) firstTs = r.timestamp;
    if (lastTs === null || r.timestamp > lastTs) lastTs = r.timestamp;
  }

  // A slower duplicate re-processing an already-ingested object gets
  // inserted=0 from INSERT OR IGNORE; MAX() plus the ingest_status guard
  // stop it from overwriting a real row count with zero (breaks
  // coversRange's row-count backstop, skip.js:26-34) or resurrecting a row
  // another delivery already finished.
  await env.DB.prepare(
    `UPDATE upload_objects
        SET ingest_status = 'ingested', ingested_row_count = MAX(ingested_row_count, ?),
            attributed_device_id = ?, first_seq = ?, last_seq = ?, first_ts = ?, last_ts = ?,
            processing_lease_expires_at = NULL, error_text = NULL, failure_class = NULL
      WHERE device_id = ? AND object_key = ? AND ingest_status NOT IN (${TERMINAL_INGEST_STATUS_LIST})`
  ).bind(
    result.inserted, attributedDeviceId, firstSeq, lastSeq, firstTs, lastTs,
    payload.deviceId, payload.objectKey
  ).run();

  if (await isSessionComplete(env.DB, payload.deviceId, payload.sessionId)) {
    await markSessionReadyForSync(env.DB, env.UPLOAD_INGEST_QUEUE, payload.sessionId);
  }
}

export async function handleUploadQueue(batch, env) {
  for (const message of batch.messages) {
    const payload = message.body;

    if (isSyncWakeupMessage(payload)) {
      try {
        await handleSyncWakeup(env);
        message.ack();
      } catch (err) {
        console.error("sync wakeup failed:", err);
        message.retry();
      }
      continue;
    }

    if (Array.isArray(payload)) {
      let transientErr = null;
      for (const item of payload) {
        try {
          const result = await processUpload(item, env);
          if (result?.claimed === false) {
            console.log(`batch ingest claim skipped (terminal or live lease): ${item.objectKey}`);
          }
        } catch (err) {
          if (isPermanentIngestError(err)) {
            console.error(`batch requeue: permanent error skipped for ${item.objectKey}:`, err.message);
            await env.DB.prepare(
              `UPDATE upload_objects
                  SET ingest_status = 'failed', error_text = ?, failure_class = 'permanent',
                      processing_lease_expires_at = NULL, last_attempt_at = ?
                WHERE device_id = ? AND object_key = ?`
            ).bind(String(err.message), new Date().toISOString(), item.deviceId, item.objectKey).run();
          } else {
            transientErr = err;
            break;
          }
        }
      }
      if (transientErr) {
        console.error("batch requeue transient error:", transientErr.message);
        message.retry();
      } else {
        message.ack();
      }
      continue;
    }

    try {
      const result = await processUpload(payload, env);
      if (result?.claimed === false) {
        console.log(`ingest claim skipped (terminal or live lease): ${payload.objectKey}`);
      }
      message.ack();
    } catch (err) {
      const failureClass = isPermanentIngestError(err) ? "permanent" : "transient";
      await env.DB.prepare(
        `UPDATE upload_objects
            SET ingest_status = 'failed', error_text = ?, failure_class = ?,
                processing_lease_expires_at = NULL, last_attempt_at = ?
          WHERE device_id = ? AND object_key = ?`
      ).bind(String(err.message || err), failureClass, new Date().toISOString(), payload.deviceId, payload.objectKey).run();
      if (failureClass === "permanent") {
        message.ack();
      } else {
        message.retry();
      }
    }
  }
}

async function isSessionComplete(db, deviceId, sessionId) {
  const row = await db.prepare(
    `SELECT
        COUNT(*) AS committed_count,
        SUM(CASE WHEN ingest_status IN (${TERMINAL_INGEST_STATUS_LIST}) THEN 1 ELSE 0 END) AS ingested_count
       FROM upload_objects
      WHERE device_id = ?
        AND session_id = ?
        AND upload_state = 'committed'`
  ).bind(deviceId, sessionId).first();

  const committedCount = Number(row?.committed_count ?? 0);
  const ingestedCount = Number(row?.ingested_count ?? 0);
  return committedCount > 0 && committedCount === ingestedCount;
}
