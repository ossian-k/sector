import { test, describe } from "node:test";
import assert from "node:assert/strict";
import {
  RECORD_BYTES_V1,
  RECORD_BYTES_V2,
  RECORD_BYTES_V3,
  recordBytesForVersion,
  parseBinaryRecord,
  enumerateContainerInterpretations,
  validateRecordStream,
  hexToBytes,
  decryptLogObject,
} from "../records.js";

const DEFAULTS = {
  seq: 1,
  tsMs: 1_700_000_000_000,
  latitude: 37.421,
  longitude: -122.084,
  altitude: 42,
  speed: 55.5,
  heading: 271.5,
  satellites: 9,
  hdop: 0.9,
  gps_valid: 1,
  max_g_force: 1.234,
  rms_vibration: 0.0123,
  avg_x: 0.1,
  avg_y: 0.2,
  avg_z: 0.98,
  gyro_x: 1.5,
  gyro_y: -1.5,
  gyro_z: 0.0,
  // v1/v2 only
  max_lateral_g: 0.567,
  avg_g_force: 1.0,
  longitudinal_g: 0.3,
  lateral_g: -0.4,
  vertical_g: 1.0,
  yaw_rate_dps: 12.3,
  mount_yaw_offset_deg: 2.5,
  mount_roll_offset_deg: 1.25,
  mount_pitch_offset_deg: -1.25,
  mount_status_bits: 0b101,
  peak_jerk: 2.5,
  // v3 only
  peak_jerk_x: 1.5,
  peak_jerk_y: -2.5,
  peak_jerk_z: 0.5,
  accel_path: 0.25,
};

// Header shared by all three versions (offsets 0..32).
function writeCommon(v, f, version) {
  v.setUint8(0, version);
  v.setUint32(1, f.seq, true);
  v.setBigInt64(5, BigInt(f.tsMs), true);
  v.setInt32(13, Math.round(f.latitude * 1e7), true);
  v.setInt32(17, Math.round(f.longitude * 1e7), true);
  v.setInt16(21, Math.round(f.altitude), true);
  v.setUint16(23, Math.round(f.speed * 10), true);
  v.setUint16(25, Math.round(f.heading * 10), true);
  v.setUint8(27, f.satellites);
  v.setInt16(28, Math.round(f.hdop * 10), true);
  v.setUint8(30, f.gps_valid);
  v.setInt16(31, Math.round(f.max_g_force * 1000), true);
}

// Mirrors the packed layout written by packRecord() in src/embedded/storage.cpp.
// Any drift between this and test/test_accel/test_accel.cpp's golden byte
// assertions means the two ends of the contract disagree.
function buildRecord(version, overrides = {}) {
  const len = recordBytesForVersion(version);
  const buf = new Uint8Array(len);
  const v = new DataView(buf.buffer);
  const f = { ...DEFAULTS, ...overrides };

  writeCommon(v, f, version);

  if (version === 0x03) {
    v.setUint16(33, Math.round(f.rms_vibration * 10000), true);
    v.setInt16(35, Math.round(f.avg_x * 1000), true);
    v.setInt16(37, Math.round(f.avg_y * 1000), true);
    v.setInt16(39, Math.round(f.avg_z * 1000), true);
    v.setInt16(41, Math.round(f.gyro_x * 10), true);
    v.setInt16(43, Math.round(f.gyro_y * 10), true);
    v.setInt16(45, Math.round(f.gyro_z * 10), true);
    v.setInt16(47, Math.round(f.peak_jerk_x * 10), true);
    v.setInt16(49, Math.round(f.peak_jerk_y * 10), true);
    v.setInt16(51, Math.round(f.peak_jerk_z * 10), true);
    v.setUint16(53, Math.round(f.accel_path * 1000), true);
    v.setUint8(55, 0); // reserved
    return buf;
  }

  v.setInt16(33, Math.round(f.max_lateral_g * 1000), true);
  v.setUint16(35, Math.round(f.rms_vibration * 10000), true);
  v.setInt16(37, Math.round(f.avg_g_force * 1000), true);
  v.setInt16(39, Math.round(f.avg_x * 1000), true);
  v.setInt16(41, Math.round(f.avg_y * 1000), true);
  v.setInt16(43, Math.round(f.avg_z * 1000), true);
  v.setInt16(45, Math.round(f.gyro_x * 10), true);
  v.setInt16(47, Math.round(f.gyro_y * 10), true);
  v.setInt16(49, Math.round(f.gyro_z * 10), true);
  v.setInt16(51, Math.round(f.longitudinal_g * 1000), true);
  v.setInt16(53, Math.round(f.lateral_g * 1000), true);
  v.setInt16(55, Math.round(f.vertical_g * 1000), true);
  v.setInt16(57, Math.round(f.yaw_rate_dps * 10), true);
  v.setInt16(59, Math.round(f.mount_yaw_offset_deg * 10), true);
  v.setInt16(61, Math.round(f.mount_roll_offset_deg * 100), true);
  v.setInt16(63, Math.round(f.mount_pitch_offset_deg * 100), true);
  v.setUint8(65, f.mount_status_bits);
  if (version === 0x02) {
    v.setInt16(66, Math.round(f.peak_jerk * 10), true);
  }
  return buf;
}

describe("record sizes", () => {
  test("v3 is 56 bytes — matches RECORD_BYTES in src/embedded/config.h", () => {
    assert.equal(RECORD_BYTES_V3, 56);
  });

  test("every second v3 record starts on an AES block boundary", () => {
    // lcm(56,16) = 112 = 2 records. This is why v3 is 56 and not 49: a
    // 49-byte record only aligns every 16th, which breaks seek-by-index CTR
    // arithmetic silently.
    assert.equal((RECORD_BYTES_V3 * 2) % 16, 0);
    assert.notEqual((RECORD_BYTES_V3 * 1) % 16, 0);
  });

  test("maps versions to sizes and rejects unknown ones", () => {
    assert.equal(recordBytesForVersion(1), RECORD_BYTES_V1);
    assert.equal(recordBytesForVersion(2), RECORD_BYTES_V2);
    assert.equal(recordBytesForVersion(3), RECORD_BYTES_V3);
    assert.equal(recordBytesForVersion(4), null);
    assert.equal(recordBytesForVersion(0), null);
  });
});

describe("parseBinaryRecord", () => {
  test("reports record_version rather than discarding the byte", () => {
    assert.equal(parseBinaryRecord(buildRecord(0x01)).record_version, 1);
    assert.equal(parseBinaryRecord(buildRecord(0x02)).record_version, 2);
    assert.equal(parseBinaryRecord(buildRecord(0x03)).record_version, 3);
  });

  test("decodes peak_jerk at the firmware's ×10 scale, not ×1000", () => {
    const record = parseBinaryRecord(buildRecord(0x02, { peak_jerk: 2.5 }));
    assert.equal(record.peak_jerk, 2.5);
  });

  test("v1 records have no peak_jerk field", () => {
    assert.equal(parseBinaryRecord(buildRecord(0x01)).peak_jerk, null);
  });

  test("decodes the rest of the v2 fields", () => {
    const record = parseBinaryRecord(buildRecord(0x02, { seq: 42 }));
    assert.equal(record.seq, 42);
    assert.ok(Math.abs(record.latitude - 37.421) < 1e-6);
    assert.ok(Math.abs(record.longitude - (-122.084)) < 1e-6);
    assert.equal(record.timestamp, new Date(1_700_000_000_000).toISOString());
  });

  test("decodes the v3 smoothness fields, sign included", () => {
    const record = parseBinaryRecord(buildRecord(0x03));
    assert.equal(record.peak_jerk_x, 1.5);
    assert.equal(record.peak_jerk_y, -2.5);
    assert.equal(record.peak_jerk_z, 0.5);
    assert.equal(record.accel_path, 0.25);
  });

  test("v3 shares the header offsets with v1/v2", () => {
    const v2 = parseBinaryRecord(buildRecord(0x02, { seq: 7 }));
    const v3 = parseBinaryRecord(buildRecord(0x03, { seq: 7 }));
    for (const field of ["seq", "timestamp", "latitude", "longitude", "altitude",
                         "speed", "heading", "satellites", "hdop", "gps_valid",
                         "max_g_force"]) {
      assert.equal(v3[field], v2[field], `field ${field} diverged`);
    }
  });

  test("v3 nulls every legacy orientation field rather than zeroing it", () => {
    // A zero here would be indistinguishable from a real reading once it
    // reaches SQL, and the correction macros treat NULL and 0 very differently.
    const record = parseBinaryRecord(buildRecord(0x03));
    for (const field of ["max_lateral_g", "avg_g_force", "longitudinal_g",
                         "lateral_g", "vertical_g", "yaw_rate_dps",
                         "mount_yaw_offset_deg", "mount_roll_offset_deg",
                         "mount_pitch_offset_deg", "mount_status_bits",
                         "peak_jerk"]) {
      assert.equal(record[field], null, `field ${field} should be null on v3`);
    }
  });

  test("v1/v2 null the v3-only fields", () => {
    const record = parseBinaryRecord(buildRecord(0x02));
    for (const field of ["peak_jerk_x", "peak_jerk_y", "peak_jerk_z", "accel_path"]) {
      assert.equal(record[field], null);
    }
  });

  test("ignores the v3 reserved byte", () => {
    const buf = buildRecord(0x03);
    buf[55] = 0xff;   // a future flags byte this decoder must not choke on
    assert.doesNotThrow(() => parseBinaryRecord(buf));
  });

  test("rejects an unsupported version", () => {
    const buf = new Uint8Array(RECORD_BYTES_V2);
    buf[0] = 0x09;
    assert.throws(() => parseBinaryRecord(buf), /Unsupported record version 9/);
  });

  test("rejects a buffer of the wrong size for its version", () => {
    const buf = buildRecord(0x02).slice(0, RECORD_BYTES_V2 - 1);
    assert.throws(() => parseBinaryRecord(buf), /wrong size/);
  });
});

describe("enumerateContainerInterpretations", () => {
  test("offers both tagged and untagged framings without picking a record size", () => {
    const candidates = enumerateContainerInterpretations(1000);
    assert.deepEqual(candidates, [
      { payloadLen: 968, hasHmac: true },
      { payloadLen: 1000, hasHmac: false },
    ]);
  });

  test("omits the tagged framing when the payload is too short to hold a tag", () => {
    assert.deepEqual(enumerateContainerInterpretations(16), [
      { payloadLen: 16, hasHmac: false },
    ]);
  });
});

describe("validateRecordStream", () => {
  function stream(version, count) {
    const rb = recordBytesForVersion(version);
    const out = new Uint8Array(rb * count);
    for (let i = 0; i < count; i++) out.set(buildRecord(version, { seq: i + 1 }), i * rb);
    return out;
  }

  test("accepts a homogeneous run and reports the size it chose", () => {
    assert.deepEqual(validateRecordStream(stream(0x03, 4)),
                     { recordBytes: 56, version: 3, nRecords: 4 });
  });

  test("resolves the 952-byte v2/v3 collision from the version byte", () => {
    // lcm(68,56) = 952: 14 v2 records and 17 v3 records are the same length,
    // so divisibility alone cannot decide. The version byte can.
    const v2 = stream(0x02, 14);
    const v3 = stream(0x03, 17);
    assert.equal(v2.length, 952);
    assert.equal(v3.length, 952);
    assert.equal(validateRecordStream(v2).version, 2);
    assert.equal(validateRecordStream(v3).version, 3);
  });

  test("rejects a payload that does not divide by its declared record size", () => {
    const buf = stream(0x03, 3).slice(0, 56 * 3 - 4);
    assert.throws(() => validateRecordStream(buf), /not a multiple of the v3 record size/);
  });

  test("catches a misframed container at a later record boundary", () => {
    const buf = stream(0x03, 4);
    buf[56 * 2] = 0x02;   // record 2 claims to be v2
    assert.throws(() => validateRecordStream(buf), /Record 2 carries version 2/);
  });

  test("rejects an implausible timestamp", () => {
    const buf = stream(0x03, 2);
    new DataView(buf.buffer).setBigInt64(56 + 5, BigInt(10), true);
    assert.throws(() => validateRecordStream(buf), /timestamp .* outside plausible range/);
  });

  test("rejects out-of-range coordinates", () => {
    const buf = stream(0x03, 1);
    new DataView(buf.buffer).setInt32(13, Math.round(99 * 1e7), true);
    assert.throws(() => validateRecordStream(buf), /coordinates .* out of range/);
  });
});

describe("hexToBytes", () => {
  test("round-trips a hex key", () => {
    assert.deepEqual(hexToBytes("00ff10"), new Uint8Array([0x00, 0xff, 0x10]));
  });

  test("rejects odd-length hex", () => {
    assert.throws(() => hexToBytes("abc"), /Invalid AES key hex/);
  });
});

describe("decryptLogObject", () => {
  const keyHex = "00112233445566778899aabbccddeeff".slice(0, 32);

  async function encryptFile(records, { withHmac = true, corruptHmac = false } = {}) {
    const keyBytes = hexToBytes(keyHex);
    const iv = crypto.getRandomValues(new Uint8Array(16));
    const totalLen = records.reduce((n, r) => n + r.length, 0);
    const plaintext = new Uint8Array(totalLen);
    let off = 0;
    for (const r of records) { plaintext.set(r, off); off += r.length; }

    const cryptoKey = await crypto.subtle.importKey("raw", keyBytes, { name: "AES-CTR" }, false, ["encrypt"]);
    const ciphertext = new Uint8Array(
      await crypto.subtle.encrypt({ name: "AES-CTR", counter: iv, length: 128 }, cryptoKey, plaintext),
    );

    const parts = [iv, ciphertext];
    if (withHmac) {
      const hmacKey = await crypto.subtle.importKey("raw", keyBytes, { name: "HMAC", hash: "SHA-256" }, false, ["sign"]);
      const ivAndCiphertext = new Uint8Array(iv.length + ciphertext.length);
      ivAndCiphertext.set(iv);
      ivAndCiphertext.set(ciphertext, iv.length);
      const tag = new Uint8Array(await crypto.subtle.sign("HMAC", hmacKey, ivAndCiphertext));
      if (corruptHmac) tag[0] ^= 0xff;
      parts.push(tag);
    }

    const total = parts.reduce((n, p) => n + p.length, 0);
    const out = new Uint8Array(total);
    let offset = 0;
    for (const p of parts) {
      out.set(p, offset);
      offset += p.length;
    }
    return out.buffer;
  }

  test("round-trips v2 records through encrypt + HMAC and back", async () => {
    const records = [buildRecord(0x02, { seq: 1, peak_jerk: 2.5 }), buildRecord(0x02, { seq: 2, peak_jerk: -1.2 })];
    const decoded = await decryptLogObject(await encryptFile(records), keyHex);
    assert.equal(decoded.length, 2);
    assert.equal(decoded[0].seq, 1);
    assert.equal(decoded[0].peak_jerk, 2.5);
    assert.equal(decoded[1].peak_jerk, -1.2);
  });

  test("round-trips v3 records", async () => {
    const records = [buildRecord(0x03, { seq: 1 }), buildRecord(0x03, { seq: 2, accel_path: 1.5 })];
    const decoded = await decryptLogObject(await encryptFile(records), keyHex);
    assert.equal(decoded.length, 2);
    assert.equal(decoded[0].record_version, 3);
    assert.equal(decoded[0].peak_jerk_y, -2.5);
    assert.equal(decoded[1].accel_path, 1.5);
  });

  test("round-trips v1 records", async () => {
    const decoded = await decryptLogObject(await encryptFile([buildRecord(0x01, { seq: 5 })]), keyHex);
    assert.equal(decoded.length, 1);
    assert.equal(decoded[0].record_version, 1);
    assert.equal(decoded[0].seq, 5);
  });

  test("picks the right size for a 952-byte payload that fits both v2 and v3", async () => {
    // The framing the old divisibility-first guess would have got wrong.
    const v3Records = Array.from({ length: 17 }, (_, i) => buildRecord(0x03, { seq: i + 1 }));
    const decoded = await decryptLogObject(await encryptFile(v3Records, { withHmac: false }), keyHex);
    assert.equal(decoded.length, 17);
    assert.equal(decoded[0].record_version, 3);
    assert.equal(decoded[16].seq, 17);
  });

  test("accepts files with no trailing HMAC (power-loss truncation)", async () => {
    const fileBuf = await encryptFile([buildRecord(0x03, { seq: 1 })], { withHmac: false });
    assert.equal((await decryptLogObject(fileBuf, keyHex)).length, 1);
  });

  test("requires an HMAC when the caller identifies a sealed file", async () => {
    const fileBuf = await encryptFile([buildRecord(0x03, { seq: 1 })], { withHmac: false });
    await assert.rejects(() => decryptLogObject(fileBuf, keyHex, { requireHmac: true }),
                         /HMAC required for sealed file/);
  });

  test("rejects a corrupted HMAC", async () => {
    const fileBuf = await encryptFile([buildRecord(0x03, { seq: 1 })], { corruptHmac: true });
    await assert.rejects(() => decryptLogObject(fileBuf, keyHex),
                         /No valid container interpretation/);
  });

  test("rejects a file too short to contain the IV", async () => {
    await assert.rejects(() => decryptLogObject(new Uint8Array(8).buffer, keyHex),
                         /File too short to contain IV/);
  });

  test("reports what it tried when nothing validates", async () => {
    const fileBuf = await encryptFile([buildRecord(0x03, { seq: 1 })], { withHmac: false });
    const bytes = new Uint8Array(fileBuf);
    bytes[16] ^= 0xff;   // corrupt the first ciphertext byte => bad version byte
    await assert.rejects(() => decryptLogObject(bytes.buffer, keyHex),
                         /No valid container interpretation.*Tried:/s);
  });
});
