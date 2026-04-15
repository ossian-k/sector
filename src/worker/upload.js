import { AwsClient } from "aws4fetch";

const encoder = new TextEncoder();
const UPLOAD_URL_TTL_MS = 15 * 60 * 1000;
const UPLOAD_URL_TTL_S = Math.floor(UPLOAD_URL_TTL_MS / 1000);
const RECORD_BYTES = 66;
const RECORD_VERSION = 0x01;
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

function parseBinaryRecord(buf) {
  // buf is a Uint8Array of exactly RECORD_BYTES bytes (plaintext)
  const v = new DataView(buf.buffer, buf.byteOffset, buf.byteLength);
  if (buf.byteLength !== RECORD_BYTES) {
    throw new Error(`Unexpected record size ${buf.byteLength}`);
  }
  const version = v.getUint8(0);
  if (version !== RECORD_VERSION) {
    throw new Error(`Unsupported record version ${version}`);
  }
  const tsMs = Number(v.getBigInt64(5, true)); // safe: epoch ms well within MAX_SAFE_INTEGER
  return {
    seq:                    v.getUint32(1,  true),
    timestamp:              new Date(tsMs).toISOString(),
    latitude:               v.getInt32(13,  true) / 1e7,
    longitude:              v.getInt32(17,  true) / 1e7,
    altitude:               v.getInt16(21,  true),
    speed:                  v.getUint16(23, true) / 10,
    heading:                v.getUint16(25, true) / 10,
    satellites:             v.getUint8(27),
    hdop:                   v.getInt16(28,  true) / 10,
    gps_valid:              v.getUint8(30),
    max_g_force:            v.getInt16(31,  true) / 1000,
    max_lateral_g:          v.getInt16(33,  true) / 1000,
    rms_vibration:          v.getUint16(35, true) / 10000,
    avg_g_force:            v.getInt16(37,  true) / 1000,
    avg_x:                  v.getInt16(39,  true) / 1000,
    avg_y:                  v.getInt16(41,  true) / 1000,
    avg_z:                  v.getInt16(43,  true) / 1000,
    gyro_x:                 v.getInt16(45,  true) / 10,
    gyro_y:                 v.getInt16(47,  true) / 10,
    gyro_z:                 v.getInt16(49,  true) / 10,
    longitudinal_g:         v.getInt16(51,  true) / 1000,
    lateral_g:              v.getInt16(53,  true) / 1000,
    vertical_g:             v.getInt16(55,  true) / 1000,
    yaw_rate_dps:           v.getInt16(57,  true) / 10,
    mount_yaw_offset_deg:   v.getInt16(59,  true) / 10,
    mount_roll_offset_deg:  v.getInt16(61,  true) / 100,
    mount_pitch_offset_deg: v.getInt16(63,  true) / 100,
    mount_status_bits:      v.getUint8(65),
  };
}

async function ingestBinaryRecords(db, deviceId, mac, records) {
  await upsertDevice(db, deviceId, mac);

  if (records.length === 0) {
    return { inserted: 0, skipped: 0 };
  }

  // UNIQUE(device_id, seq, timestamp) provides idempotent deduplication.
  const stmt = db.prepare(
    `INSERT OR IGNORE INTO gps_logs
       (device_id, seq, timestamp, latitude, longitude, altitude, speed, heading,
        satellites, hdop, max_g_force, max_lateral_g, rms_vibration, avg_g_force,
        gps_valid, avg_x, avg_y, avg_z, gyro_x, gyro_y, gyro_z, longitudinal_g, lateral_g,
        vertical_g, yaw_rate_dps, mount_yaw_offset_deg, mount_roll_offset_deg,
        mount_pitch_offset_deg, mount_status_bits)
     VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)`
  );

  let inserted = 0;
  for (let i = 0; i < records.length; i += 500) {
    const chunk = records.slice(i, i + 500);
    const results = await db.batch(
      chunk.map((r) =>
        stmt.bind(
          deviceId, r.seq, r.timestamp, r.latitude, r.longitude, r.altitude,
          r.speed, r.heading, r.satellites, r.hdop, r.max_g_force, r.max_lateral_g,
          r.rms_vibration, r.avg_g_force, r.gps_valid, r.avg_x, r.avg_y, r.avg_z,
          r.gyro_x, r.gyro_y, r.gyro_z, r.longitudinal_g, r.lateral_g,
          r.vertical_g, r.yaw_rate_dps, r.mount_yaw_offset_deg, r.mount_roll_offset_deg,
          r.mount_pitch_offset_deg, r.mount_status_bits
        )
      )
    );
    inserted += results.reduce((sum, r) => sum + (r.meta?.changes ?? 0), 0);
  }

  const skipped = records.length - inserted;
  return { inserted, skipped };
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
  // File format: [16-byte CTR IV][N × 66-byte ciphertext][optional 32-byte HMAC-SHA256]
  // Files without the trailing HMAC are accepted to salvage records from power-loss truncation.
  const keyBytes = hexToBytes(keyHex);

  const [cryptoKey, hmacKey] = await Promise.all([
    crypto.subtle.importKey("raw", keyBytes, { name: "AES-CTR" }, false, ["decrypt"]),
    crypto.subtle.importKey("raw", keyBytes, { name: "HMAC", hash: "SHA-256" }, false, ["verify"]),
  ]);

  const bytes = new Uint8Array(arrayBuffer);
  if (bytes.length < 16) throw new Error("File too short to contain IV");

  const iv = bytes.slice(0, 16);
  const remainder = bytes.length - 16;
  const hasHmac = remainder % RECORD_BYTES === 32;
  let nRecords = 0;
  if (hasHmac) {
    nRecords = (remainder - 32) / RECORD_BYTES;
  } else if (remainder % RECORD_BYTES === 0) {
    nRecords = remainder / RECORD_BYTES;
  } else {
    throw new Error(`Unexpected encrypted log size ${bytes.length}`);
  }
  const ciphertextEnd = 16 + nRecords * RECORD_BYTES;

  if (hasHmac) {
    const valid = await crypto.subtle.verify(
      "HMAC",
      hmacKey,
      bytes.slice(ciphertextEnd),     // 32-byte HMAC tag
      bytes.slice(0, ciphertextEnd),  // IV + ciphertext
    );
    if (!valid) throw new Error("HMAC verification failed — file may be corrupt or key wrong");
  }

  const plaintext = new Uint8Array(
    await crypto.subtle.decrypt(
      { name: "AES-CTR", counter: iv, length: 128 },
      cryptoKey,
      bytes.slice(16, ciphertextEnd),
    )
  );

  const records = [];
  for (let i = 0; i < nRecords; i++) {
    records.push(parseBinaryRecord(plaintext.slice(i * RECORD_BYTES, (i + 1) * RECORD_BYTES)));
  }
  return records;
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
  const commitToken = crypto.randomUUID().replace(/-/g, "");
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
    const putUrl = await createPresignedUploadUrl(env, objectKey);

    await env.DB.prepare(
      `INSERT OR REPLACE INTO upload_objects
         (device_id, mac, path, file_type, size_bytes, mtime_epoch, session_id,
          object_key, upload_token, upload_expires_at, upload_state, ingest_status)
       VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 'pending', 'pending')`
    ).bind(deviceId, mac, path, fileType, sizeBytes, mtimeEpoch, sessionId, objectKey, commitToken, uploadExpiresAt).run();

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

      const records = await decryptLogObject(await object.arrayBuffer(), keyRow.aes_key_hex);
      const result = await ingestBinaryRecords(env.DB, payload.deviceId, payload.mac, records);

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
