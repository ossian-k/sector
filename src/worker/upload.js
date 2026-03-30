import { AwsClient } from "aws4fetch";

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

async function hashRecord(deviceId, normalizedLine) {
  const data = encoder.encode(`${deviceId}|${normalizedLine}`);
  const digest = await crypto.subtle.digest("SHA-256", data);
  return Array.from(new Uint8Array(digest))
    .map((b) => b.toString(16).padStart(2, "0"))
    .join("");
}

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

async function signUploadToken(env, sessionId, deviceId, objectKey) {
  const secret = env.UPLOAD_SIGNING_SECRET || env.API_KEY || "dev-upload-secret";
  const digest = await crypto.subtle.digest(
    "SHA-256",
    encoder.encode(`${secret}|${sessionId}|${deviceId}|${objectKey}`)
  );
  return Array.from(new Uint8Array(digest))
    .map((b) => b.toString(16).padStart(2, "0"))
    .join("");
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

async function ingestCsvLines(db, deviceId, mac, lines) {
  await upsertDevice(db, deviceId, mac);

  const records = [];
  let skipped = 0;
  let invalidSkipped = 0;

  for (const rawLine of lines) {
    const trimmed = rawLine.trim();
    if (!trimmed) continue;

    const parts = trimmed.split(",").map((s) => s.trim());
    if (parts.length !== 17) {
      invalidSkipped++;
      skipped++;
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

    if (
      seqNum === null || !timestamp || latitudeNum === null || longitudeNum === null ||
      altitudeNum === null || speedMph === null || headingDeg === null ||
      satellitesNum === null || hdopNum === null || maxGForceNum === null ||
      maxLateralGNum === null || rmsVibrationNum === null || avgGForceNum === null ||
      avgX === null || avgY === null || avgZ === null
    ) {
      invalidSkipped++;
      skipped++;
      continue;
    }

    const gpsValid = gps_valid_raw === "1" || gps_valid_raw === "true" ? 1 : 0;
    const normalizedLine = parts.join(",");
    const recordHash = await hashRecord(deviceId, normalizedLine);

    records.push({
      device_id: deviceId,
      record_hash: recordHash,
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
      gps_valid: gpsValid,
      avg_x: avgX,
      avg_y: avgY,
      avg_z: avgZ,
      ...decomposeG(avgX, avgY, gpsValid === 1),
    });
  }

  if (records.length === 0) {
    return { inserted: 0, skipped, invalidSkipped };
  }

  const stmt = db.prepare(
    `INSERT OR IGNORE INTO gps_logs
       (device_id, record_hash, seq, timestamp, latitude, longitude, altitude, speed, heading,
        satellites, hdop, max_g_force, max_lateral_g, rms_vibration, avg_g_force,
        gps_valid, avg_x, avg_y, avg_z, longitudinal_g, lateral_g, braking_g)
     VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)`
  );

  let inserted = 0;
  for (let i = 0; i < records.length; i += 500) {
    const chunk = records.slice(i, i + 500);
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
    inserted += results.reduce((sum, r) => sum + (r.meta?.changes ?? 0), 0);
  }

  skipped += (records.length - inserted);
  return { inserted, skipped, invalidSkipped };
}

async function ingestMetricsLine(db, deviceId, mac, date, body) {
  await upsertDevice(db, deviceId, mac);
  const parts = body.trim().split(",").map((s) => s.trim());
  if (parts.length !== 17) {
    throw new Error(`Malformed metrics line: expected 17 fields, got ${parts.length}`);
  }

  await db.prepare(
    `INSERT OR REPLACE INTO trip_metrics
       (device_id, date, total_distance, top_speed, zero_to_60, zero_to_100,
        quarter_mile, quarter_trap, peak_accel_g, peak_braking_g, peak_lateral_g,
        peak_jerk, peak_throttle_aggression, seconds_under_30, seconds_30_to_60,
        seconds_60_to_100, seconds_over_100, moving_seconds, stationary_seconds)
     VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)`
  ).bind(
    deviceId,
    date,
    parseFloat(parts[0]),
    parseFloat(parts[1]),
    parseFloat(parts[2]),
    parseFloat(parts[3]),
    parseFloat(parts[4]),
    parseFloat(parts[5]),
    parseFloat(parts[6]),
    parseFloat(parts[7]),
    parseFloat(parts[8]),
    parseFloat(parts[9]),
    parseFloat(parts[10]),
    parseInt(parts[11], 10),
    parseInt(parts[12], 10),
    parseInt(parts[13], 10),
    parseInt(parts[14], 10),
    parseInt(parts[15], 10),
    parseInt(parts[16], 10)
  ).run();
}

function hexToBytes(hex) {
  if (!hex || hex.length % 2 !== 0) throw new Error("Invalid AES key hex");
  const out = new Uint8Array(hex.length / 2);
  for (let i = 0; i < out.length; i++) {
    out[i] = parseInt(hex.slice(i * 2, i * 2 + 2), 16);
  }
  return out;
}

async function decryptLogObject(arrayBuffer, keyHex) {
  const keyBytes = hexToBytes(keyHex);
  const cryptoKey = await crypto.subtle.importKey(
    "raw",
    keyBytes,
    { name: "AES-GCM" },
    false,
    ["decrypt"]
  );

  const bytes = new Uint8Array(arrayBuffer);
  let offset = 0;
  const lines = [];

  while (offset + 2 <= bytes.length) {
    const ctLen = bytes[offset] | (bytes[offset + 1] << 8);
    offset += 2;
    if (offset + 12 + ctLen + 16 > bytes.length) {
      throw new Error("Truncated encrypted record");
    }

    const nonce = bytes.slice(offset, offset + 12);
    offset += 12;
    const ciphertext = bytes.slice(offset, offset + ctLen);
    offset += ctLen;
    const tag = bytes.slice(offset, offset + 16);
    offset += 16;

    const encrypted = new Uint8Array(ctLen + 16);
    encrypted.set(ciphertext, 0);
    encrypted.set(tag, ctLen);

    const decrypted = new Uint8Array(await crypto.subtle.decrypt(
      { name: "AES-GCM", iv: nonce, tagLength: 128 },
      cryptoKey,
      encrypted
    ));

    if (decrypted.length < 2) {
      throw new Error("Decrypted payload too short");
    }

    const csvLen = decrypted[0] | (decrypted[1] << 8);
    if (csvLen + 2 > decrypted.length) {
      throw new Error("Invalid decrypted CSV length");
    }

    const csvBytes = decrypted.slice(2, 2 + csvLen);
    lines.push(new TextDecoder().decode(csvBytes));
  }

  return lines;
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

  const sessionId = crypto.randomUUID();
  const uploads = [];
  const uploadExpiresAt = isoNowPlus(UPLOAD_URL_TTL_MS);

  for (const file of files) {
    const path = file?.path;
    const fileType = file?.type;
    const sizeBytes = Number(file?.size_bytes ?? 0);
    const mtimeEpoch = Number(file?.mtime_epoch ?? 0);

    if (!path || !fileType || !sizeBytes) {
      continue;
    }

    const existing = await env.DB.prepare(
      `SELECT object_key, upload_state
         FROM upload_objects
        WHERE device_id = ? AND path = ? AND size_bytes = ? AND mtime_epoch = ?`
    ).bind(deviceId, path, sizeBytes, mtimeEpoch).first();

    if (existing?.upload_state === "committed" || existing?.upload_state === "ingested") {
      uploads.push({ path, object_key: existing.object_key });
      continue;
    }

    const objectKey = buildObjectKey(deviceId, fileType, path);
    const token = await signUploadToken(env, sessionId, deviceId, objectKey);
    const putUrl = await createPresignedUploadUrl(env, objectKey);

    await env.DB.prepare(
      `INSERT OR REPLACE INTO upload_objects
         (device_id, mac, path, file_type, size_bytes, mtime_epoch, session_id,
          object_key, upload_token, upload_expires_at, upload_state, ingest_status)
       VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 'pending', 'pending')`
    ).bind(deviceId, mac, path, fileType, sizeBytes, mtimeEpoch, sessionId, objectKey, token, uploadExpiresAt).run();

    uploads.push({
      path,
      object_key: objectKey,
      put_url: putUrl,
    });
  }

  return json({ session_id: sessionId, upload_expires_at: uploadExpiresAt, uploads });
}

export async function handleUploadPut(request, env, url) {
  const objectKey = decodeURIComponent(url.pathname.replace(/^\/upload\//, ""));
  const deviceId = url.searchParams.get("device_id");
  const sessionId = url.searchParams.get("session_id");
  const token = url.searchParams.get("token");

  if (!objectKey || !deviceId || !sessionId || !token) {
    return new Response("Missing upload parameters", { status: 400 });
  }

  const row = await env.DB.prepare(
    `SELECT upload_token, upload_expires_at
       FROM upload_objects
      WHERE device_id = ? AND session_id = ? AND object_key = ?`
  ).bind(deviceId, sessionId, objectKey).first();

  if (!row || row.upload_token !== token) {
    return new Response("Unauthorized", { status: 401 });
  }

  if (row.upload_expires_at && Date.parse(row.upload_expires_at) < Date.now()) {
    return new Response("Upload URL expired", { status: 403 });
  }

  await env.RAW_UPLOADS.put(objectKey, request.body);
  await env.DB.prepare(
    `UPDATE upload_objects
        SET upload_state = 'put_ok', uploaded_at = ?
      WHERE device_id = ? AND session_id = ? AND object_key = ?`
  ).bind(new Date().toISOString(), deviceId, sessionId, objectKey).run();

  return new Response(null, { status: 200 });
}

export async function handleSyncCommit(request, env) {
  const body = await request.json();
  const deviceId = body?.device_id;
  const sessionId = body?.session_id;
  const files = Array.isArray(body?.files) ? body.files : [];

  if (!deviceId || !sessionId || files.length === 0) {
    return json({ error: "device_id, session_id and files are required" }, 400);
  }

  let committed = 0;
  for (const file of files) {
    const objectKey = file?.object_key;
    const path = file?.path;
    const sizeBytes = Number(file?.size_bytes ?? 0);

    if (!objectKey || !path || !sizeBytes) {
      continue;
    }

    const object = await env.RAW_UPLOADS.head(objectKey);
    if (!object || object.size !== sizeBytes) {
      return json({ error: `Missing or size-mismatched object for ${path}` }, 409);
    }

    const row = await env.DB.prepare(
      `SELECT file_type, mac
         FROM upload_objects
        WHERE device_id = ? AND session_id = ? AND object_key = ?`
    ).bind(deviceId, sessionId, objectKey).first();

    if (!row) {
      return json({ error: `Unknown upload object ${objectKey}` }, 404);
    }

    await env.DB.prepare(
      `UPDATE upload_objects
          SET upload_state = 'committed', committed_at = ?, ingest_status = 'queued'
        WHERE device_id = ? AND session_id = ? AND object_key = ?`
    ).bind(new Date().toISOString(), deviceId, sessionId, objectKey).run();

    await env.UPLOAD_INGEST_QUEUE.send({
      deviceId,
      sessionId,
      objectKey,
      path,
      fileType: row.file_type,
      mac: row.mac ?? null,
    });
    committed++;
  }

  return json({ committed });
}

export async function handleUploadQueue(batch, env) {
  for (const message of batch.messages) {
    const payload = message.body;

    try {
      await env.DB.prepare(
        `UPDATE upload_objects
            SET ingest_status = 'processing'
          WHERE device_id = ? AND object_key = ?`
      ).bind(payload.deviceId, payload.objectKey).run();

      const object = await env.RAW_UPLOADS.get(payload.objectKey);
      if (!object) {
        throw new Error("Uploaded object not found in R2");
      }

      if (payload.fileType === "metrics") {
        const body = await object.text();
        const match = payload.path.match(/(\d{4}-\d{2}-\d{2})/);
        const date = match ? match[1] : null;
        if (!date) throw new Error("Metrics path missing date");
        await ingestMetricsLine(env.DB, payload.deviceId, payload.mac, date, body);

        await env.DB.prepare(
          `UPDATE upload_objects
              SET ingest_status = 'ingested', ingested_row_count = 1
            WHERE device_id = ? AND object_key = ?`
        ).bind(payload.deviceId, payload.objectKey).run();
        message.ack();
        continue;
      }

      const keyRow = await env.DB.prepare(
        `SELECT aes_key_hex FROM device_keys WHERE device_id = ?`
      ).bind(payload.deviceId).first();
      if (!keyRow?.aes_key_hex) {
        throw new Error(`Missing device key for ${payload.deviceId}`);
      }

      const lines = await decryptLogObject(await object.arrayBuffer(), keyRow.aes_key_hex);
      const result = await ingestCsvLines(env.DB, payload.deviceId, payload.mac, lines);

      await env.DB.prepare(
        `UPDATE upload_objects
            SET ingest_status = 'ingested', ingested_row_count = ?
          WHERE device_id = ? AND object_key = ?`
      ).bind(result.inserted, payload.deviceId, payload.objectKey).run();

      message.ack();
    } catch (err) {
      await env.DB.prepare(
        `UPDATE upload_objects
            SET ingest_status = 'failed', error_text = ?
          WHERE device_id = ? AND object_key = ?`
      ).bind(String(err.message || err), payload.deviceId, payload.objectKey).run();
      message.retry();
    }
  }
}
