import { test } from "node:test";
import assert from "node:assert/strict";
import { handleUploadQueue } from "../upload.js";

async function sealedOneRecordFile(keyHex) {
  const key = Uint8Array.from(keyHex.match(/../g), (pair) => parseInt(pair, 16));
  const iv = new Uint8Array(16);
  const record = new Uint8Array(68);
  const view = new DataView(record.buffer);
  view.setUint8(0, 0x02);
  view.setUint32(1, 42, true);
  view.setBigInt64(5, 1_700_000_000_000n, true);

  const aes = await crypto.subtle.importKey("raw", key, { name: "AES-CTR" }, false, ["encrypt"]);
  const ciphertext = new Uint8Array(await crypto.subtle.encrypt(
    { name: "AES-CTR", counter: iv, length: 128 }, aes, record,
  ));
  const authenticated = new Uint8Array(iv.length + ciphertext.length);
  authenticated.set(iv);
  authenticated.set(ciphertext, iv.length);
  const hmac = await crypto.subtle.importKey("raw", key, { name: "HMAC", hash: "SHA-256" }, false, ["sign"]);
  const tag = new Uint8Array(await crypto.subtle.sign("HMAC", hmac, authenticated));
  const file = new Uint8Array(authenticated.length + tag.length);
  file.set(authenticated);
  file.set(tag, authenticated.length);
  return file.buffer;
}

test("gateway queue ingest decrypts and attributes with the authorized source car", async () => {
  const carKey = "00112233445566778899aabbccddeeff";
  const encrypted = await sealedOneRecordFile(carKey);
  const keyLookups = [];
  const insertedDevices = [];
  const insertedGps = [];

  function bound(sql, args) {
    return {
      async first() {
        if (sql.includes("SELECT aes_key_hex")) {
          keyLookups.push(args[0]);
          return args[0] === "car-1" ? { aes_key_hex: carKey } : null;
        }
        if (sql.includes("COUNT(*) AS committed_count")) {
          return { committed_count: 0, ingested_count: 0 };
        }
        return null;
      },
      async run() {
        if (sql.includes("INSERT OR IGNORE INTO devices") || sql.includes("INSERT INTO devices")) {
          insertedDevices.push(args[0]);
        }
        if (sql.includes("INSERT OR IGNORE INTO gps_logs")) insertedGps.push(args[0]);
        return { meta: { changes: 1 } };
      },
    };
  }

  const db = {
    prepare(sql) {
      return { bind: (...args) => bound(sql, args) };
    },
    async batch(statements) {
      const results = [];
      for (const statement of statements) {
        results.push(await statement.run());
      }
      return results;
    },
  };
  let acked = false;
  let retried = false;
  const batch = {
    messages: [{
      body: {
        deviceId: "gateway-1",
        sessionId: "session-1",
        objectKey: "relay/file.logenc",
        path: "/gateway/log/car-1/file.logenc",
        fileType: "log",
        mac: "AA",
        sourceDeviceId: "car-1",
        contentKeyDeviceId: "car-1",
        fileId: "00112233445566778899aabbccddeeff",
      },
      ack() { acked = true; },
      retry() { retried = true; },
    }],
  };
  const env = {
    DB: db,
    RAW_UPLOADS: {
      async get() { return { arrayBuffer: async () => encrypted }; },
    },
    UPLOAD_INGEST_QUEUE: { async send() {} },
  };

  await handleUploadQueue(batch, env);
  assert.equal(acked, true);
  assert.equal(retried, false);
  assert.deepEqual(keyLookups, ["car-1"]);
  assert.deepEqual(insertedDevices, ["car-1"]);
  assert.deepEqual(insertedGps, ["car-1"]);
});
