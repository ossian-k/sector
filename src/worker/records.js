// Pure, side-effect-free helpers for decoding the device binary record format
// and the encrypted .logenc file container. Split out of upload.js so they can
// be unit tested without a Workers runtime (D1/R2/queues).
//
// Three record versions exist. See IMU_ORIENTATION_CORRECTION_PLAN.md.
//
//   v1 (66 B)  original layout
//   v2 (68 B)  adds the peak_jerk scalar at offset 66
//   v3 (56 B)  drops all on-device orientation state (corrected G triple,
//              yaw_rate_dps, mount angles, status bits, max_lateral_g,
//              avg_g_force) and adds a rotatable three-axis peak-jerk vector
//              plus accel_path. 56 rather than 49 so that every second record
//              starts on an AES block boundary (lcm(56,16) = 112).

export const RECORD_BYTES_V1 = 66;
export const RECORD_BYTES_V2 = 68;
export const RECORD_BYTES_V3 = 56;

export const RECORD_BYTES_BY_VERSION = Object.freeze({
  1: RECORD_BYTES_V1,
  2: RECORD_BYTES_V2,
  3: RECORD_BYTES_V3,
});

const HMAC_LEN = 32;
const IV_LEN = 16;

// Structural sanity bounds used to reject a mis-framed container. Deliberately
// loose — this rejects garbage, it does not validate telemetry.
const MIN_EPOCH_MS = Date.UTC(2020, 0, 1);
const MAX_EPOCH_MS = Date.UTC(2100, 0, 1);

export function recordBytesForVersion(version) {
  const rb = RECORD_BYTES_BY_VERSION[version];
  return rb === undefined ? null : rb;
}

export function parseBinaryRecord(buf) {
  // buf is a Uint8Array of exactly one record's plaintext bytes.
  const v = new DataView(buf.buffer, buf.byteOffset, buf.byteLength);
  const version = v.getUint8(0);
  const expectedLen = recordBytesForVersion(version);
  if (expectedLen === null) throw new Error(`Unsupported record version ${version}`);
  if (buf.byteLength !== expectedLen) {
    throw new Error(`Record v${version} wrong size ${buf.byteLength}, expected ${expectedLen}`);
  }

  const tsMs = Number(v.getBigInt64(5, true)); // safe: epoch ms well within MAX_SAFE_INTEGER

  // Fields common to every version, at identical offsets.
  const common = {
    record_version: version,
    seq:            v.getUint32(1,  true),
    timestamp:      new Date(tsMs).toISOString(),
    latitude:       v.getInt32(13,  true) / 1e7,
    longitude:      v.getInt32(17,  true) / 1e7,
    altitude:       v.getInt16(21,  true),
    speed:          v.getUint16(23, true) / 10,
    heading:        v.getUint16(25, true) / 10,
    satellites:     v.getUint8(27),
    hdop:           v.getInt16(28,  true) / 10,
    gps_valid:      v.getUint8(30),
    max_g_force:    v.getInt16(31,  true) / 1000,
  };

  if (version === 0x03) {
    // v3 diverges from offset 33 onward. Every legacy measurement column is
    // explicitly null so the ingest statement writes SQL NULL rather than 0 —
    // a zero here would be indistinguishable from a real reading.
    return {
      ...common,
      rms_vibration:          v.getUint16(33, true) / 10000,
      avg_x:                  v.getInt16(35,  true) / 1000,
      avg_y:                  v.getInt16(37,  true) / 1000,
      avg_z:                  v.getInt16(39,  true) / 1000,
      gyro_x:                 v.getInt16(41,  true) / 10,
      gyro_y:                 v.getInt16(43,  true) / 10,
      gyro_z:                 v.getInt16(45,  true) / 10,
      peak_jerk_x:            v.getInt16(47,  true) / 10,
      peak_jerk_y:            v.getInt16(49,  true) / 10,
      peak_jerk_z:            v.getInt16(51,  true) / 10,
      accel_path:             v.getUint16(53, true) / 1000,
      // byte 55 is reserved, written as zero, and deliberately ignored here.
      max_lateral_g:          null,
      avg_g_force:            null,
      longitudinal_g:         null,
      lateral_g:              null,
      vertical_g:             null,
      yaw_rate_dps:           null,
      mount_yaw_offset_deg:   null,
      mount_roll_offset_deg:  null,
      mount_pitch_offset_deg: null,
      mount_status_bits:      null,
      peak_jerk:              null,
    };
  }

  // v1 / v2.
  return {
    ...common,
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
    // Firmware packs peak_jerk × 10 (storage.cpp), not × 1000 — the field has
    // a much smaller dynamic range than the ×1000 g-force fields.
    peak_jerk:              version === 0x02 ? v.getInt16(66, true) / 10 : null,
    peak_jerk_x:            null,
    peak_jerk_y:            null,
    peak_jerk_z:            null,
    accel_path:             null,
  };
}

// Container framing candidates for a payload of `remainder` bytes (file length
// minus the IV). Deliberately does NOT pick a record size: that comes from the
// decrypted version byte. Divisibility alone is ambiguous now that three sizes
// exist — a 952-byte payload is both 14 v2 records and 17 v3 records.
export function enumerateContainerInterpretations(remainder) {
  const candidates = [];
  if (remainder > HMAC_LEN) {
    candidates.push({ payloadLen: remainder - HMAC_LEN, hasHmac: true });
  }
  if (remainder > 0) {
    candidates.push({ payloadLen: remainder, hasHmac: false });
  }
  return candidates;
}

// Validates that `plaintext` really is a homogeneous run of records: the
// leading version byte maps to a known size, the payload divides exactly, every
// record boundary repeats that same version, and timestamps/coordinates are
// structurally plausible. Returns { recordBytes, version, nRecords } or throws.
export function validateRecordStream(plaintext) {
  const version = plaintext[0];
  const recordBytes = recordBytesForVersion(version);
  if (recordBytes === null) {
    throw new Error(`Unsupported record version ${version}`);
  }
  if (plaintext.length % recordBytes !== 0) {
    throw new Error(
      `Payload ${plaintext.length} B is not a multiple of the v${version} record size ${recordBytes}`
    );
  }
  const nRecords = plaintext.length / recordBytes;
  if (nRecords === 0) throw new Error("Payload contains no records");

  const view = new DataView(plaintext.buffer, plaintext.byteOffset, plaintext.byteLength);
  for (let i = 0; i < nRecords; i++) {
    const base = i * recordBytes;

    if (plaintext[base] !== version) {
      throw new Error(
        `Record ${i} carries version ${plaintext[base]}, expected ${version} — misframed container`
      );
    }

    const tsMs = Number(view.getBigInt64(base + 5, true));
    if (!Number.isFinite(tsMs) || tsMs < MIN_EPOCH_MS || tsMs > MAX_EPOCH_MS) {
      throw new Error(`Record ${i} timestamp ${tsMs} outside plausible range`);
    }

    const lat = view.getInt32(base + 13, true) / 1e7;
    const lon = view.getInt32(base + 17, true) / 1e7;
    if (lat < -90 || lat > 90 || lon < -180 || lon > 180) {
      throw new Error(`Record ${i} coordinates (${lat}, ${lon}) out of range`);
    }
  }

  return { recordBytes, version, nRecords };
}

export function hexToBytes(hex) {
  if (!hex || hex.length % 2 !== 0) throw new Error("Invalid AES key hex");
  const out = new Uint8Array(hex.length / 2);
  for (let i = 0; i < out.length; i++) {
    out[i] = parseInt(hex.slice(i * 2, i * 2 + 2), 16);
  }
  return out;
}

export async function decryptLogObject(arrayBuffer, keyHex, { requireHmac = false } = {}) {
  // File format: [16-byte CTR IV][N × recordBytes ciphertext][optional 32-byte HMAC-SHA256]
  //
  // Record size is chosen from the decrypted version byte, never from payload
  // divisibility. For each candidate framing we verify the HMAC (when the
  // framing claims one), decrypt, and validate the whole record stream. Exactly
  // one framing must survive; zero or several is an error with a diagnostic.
  const keyBytes = hexToBytes(keyHex);

  const [cryptoKey, hmacKey] = await Promise.all([
    crypto.subtle.importKey("raw", keyBytes, { name: "AES-CTR" }, false, ["decrypt"]),
    crypto.subtle.importKey("raw", keyBytes, { name: "HMAC", hash: "SHA-256" }, false, ["verify"]),
  ]);

  const bytes = new Uint8Array(arrayBuffer);
  if (bytes.length < IV_LEN) throw new Error("File too short to contain IV");

  const iv = bytes.slice(0, IV_LEN);
  const remainder = bytes.length - IV_LEN;

  const accepted = [];
  const rejections = [];

  for (const candidate of enumerateContainerInterpretations(remainder)) {
    const { payloadLen, hasHmac } = candidate;
    const label = hasHmac ? "with HMAC tag" : "without HMAC tag";

    if (requireHmac && !hasHmac) {
      rejections.push(`${label}: rejected, HMAC required for sealed file`);
      continue;
    }

    const ciphertextEnd = IV_LEN + payloadLen;

    if (hasHmac) {
      const valid = await crypto.subtle.verify(
        "HMAC",
        hmacKey,
        bytes.slice(ciphertextEnd),     // 32-byte HMAC tag
        bytes.slice(0, ciphertextEnd),  // IV + ciphertext
      );
      if (!valid) {
        rejections.push(`${label}: HMAC verification failed`);
        continue;
      }
    }

    let plaintext;
    try {
      plaintext = new Uint8Array(
        await crypto.subtle.decrypt(
          { name: "AES-CTR", counter: iv, length: 128 },
          cryptoKey,
          bytes.slice(IV_LEN, ciphertextEnd),
        )
      );
    } catch (err) {
      rejections.push(`${label}: decrypt failed (${err.message})`);
      continue;
    }

    try {
      const { recordBytes, version, nRecords } = validateRecordStream(plaintext);
      accepted.push({ plaintext, recordBytes, version, nRecords, hasHmac, label });
    } catch (err) {
      rejections.push(`${label}: ${err.message}`);
    }
  }

  if (accepted.length === 0) {
    throw new Error(
      `No valid container interpretation for a ${bytes.length}-byte file. ` +
      `Tried: ${rejections.join("; ")}`
    );
  }
  if (accepted.length > 1) {
    // A verified HMAC is cryptographically decisive, so this is reachable only
    // when no framing carried one. Refuse rather than guess.
    throw new Error(
      `Ambiguous container: ${accepted.length} interpretations validated ` +
      `(${accepted.map((a) => `${a.label} as v${a.version} × ${a.nRecords}`).join(", ")})`
    );
  }

  const { plaintext, recordBytes, nRecords } = accepted[0];
  const records = [];
  for (let i = 0; i < nRecords; i++) {
    records.push(parseBinaryRecord(plaintext.slice(i * recordBytes, (i + 1) * recordBytes)));
  }
  return records;
}
