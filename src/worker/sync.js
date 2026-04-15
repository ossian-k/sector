/**
 * D1 -> MotherDuck sync scheduled handler.
 *
 * Runs every 5 minutes via Cloudflare Cron Trigger.
 * Reads new rows from D1 since the last synced id and inserts them into
 * MotherDuck via the Postgres wire protocol using node-postgres (pg).
 *
 * Sync is idempotent. MERGE / ON CONFLICT clauses ensure re-running never
 * duplicates data in MotherDuck.
 */

import { createMotherDuckClient } from "./motherduck.js";

// D1 fetch batch sizes sized to stay within query limits.
const DEVICES_BATCH_SIZE = 500;
const GPS_LOGS_BATCH_SIZE = 5000;
const TRIP_METRICS_BATCH_SIZE = 500;

// Multi-row insert sub-chunk sizes keep total params well within pg limits.
const DEVICES_INSERT_CHUNK = 500; // 5 cols x 500 rows = 2500 params
const GPS_LOGS_INSERT_CHUNK = 150; // 30 cols x 150 rows = 4500 params
const TRIP_METRICS_INSERT_CHUNK = 500; // 20 cols x 500 rows = 10000 params

// Stop starting new batches if elapsed wall-clock time exceeds this.
const CPU_LIMIT_MS = 25_000;

// Column lists must exactly match both the D1 schema and MotherDuck schema.
const DEVICES_COLUMNS = [
  "id", "device_id", "mac", "first_seen", "last_seen",
];

const DEVICES_COLUMN_TYPES = [
  "INTEGER", "VARCHAR", "VARCHAR", "TIMESTAMP", "TIMESTAMP",
];

const GPS_LOGS_COLUMNS = [
  "id", "device_id", "seq", "timestamp", "latitude", "longitude", "altitude",
  "speed", "heading", "satellites", "hdop", "max_g_force", "max_lateral_g",
  "rms_vibration", "avg_g_force", "gps_valid", "avg_x", "avg_y", "avg_z",
  "gyro_x", "gyro_y", "gyro_z", "longitudinal_g", "lateral_g", "vertical_g",
  "yaw_rate_dps", "mount_yaw_offset_deg", "mount_roll_offset_deg",
  "mount_pitch_offset_deg", "mount_status_bits",
];

const GPS_LOGS_COLUMN_TYPES = [
  "INTEGER", "VARCHAR", "BIGINT", "TIMESTAMP", "DOUBLE", "DOUBLE", "FLOAT",
  "FLOAT", "FLOAT", "INTEGER", "FLOAT", "FLOAT", "FLOAT",
  "FLOAT", "FLOAT", "BOOLEAN", "FLOAT", "FLOAT", "FLOAT",
  "FLOAT", "FLOAT", "FLOAT", "FLOAT", "FLOAT", "FLOAT",
  "FLOAT", "FLOAT", "FLOAT", "FLOAT", "INTEGER",
];

const TRIP_METRICS_COLUMNS = [
  "id", "device_id", "date", "total_distance", "top_speed", "zero_to_60",
  "zero_to_100", "quarter_mile", "quarter_trap", "peak_accel_g",
  "peak_braking_g", "peak_lateral_g", "peak_jerk", "peak_throttle_aggression",
  "seconds_under_30", "seconds_30_to_60", "seconds_60_to_100",
  "seconds_over_100", "moving_seconds", "stationary_seconds",
];

const TRIP_METRICS_COLUMN_TYPES = [
  "INTEGER", "VARCHAR", "DATE", "FLOAT", "FLOAT", "FLOAT",
  "FLOAT", "FLOAT", "FLOAT", "FLOAT",
  "FLOAT", "FLOAT", "FLOAT", "FLOAT",
  "INTEGER", "INTEGER", "INTEGER",
  "INTEGER", "INTEGER", "INTEGER",
];

export async function scheduledSync(env) {
  const start = Date.now();
  const client = createMotherDuckClient(env);

  try {
    await client.connect();
    await syncDevices(env.DB, client, start);
    await syncGpsLogs(env.DB, client, start);
    await syncTripMetrics(env.DB, client, start);
  } catch (err) {
    console.error("Sync error:", err.message);
  } finally {
    await client.end();
  }
}

async function syncDevices(db, client, start) {
  const updateSet = DEVICES_COLUMNS
    .filter((c) => c !== "id" && c !== "device_id" && c !== "mac")
    .map((c) => `${c} = source.${c}`)
    .join(", ");

  if (Date.now() - start >= CPU_LIMIT_MS) {
    console.warn("devices sync skipped - CPU limit approaching");
    return;
  }

  const { results } = await db
    .prepare(`SELECT * FROM devices ORDER BY id ASC`)
    .all();

  if (!results || results.length === 0) return;

  for (let i = 0; i < results.length; i += DEVICES_INSERT_CHUNK) {
    const chunk = results.slice(i, i + DEVICES_INSERT_CHUNK);
    const sql = buildMerge(
      "devices",
      DEVICES_COLUMNS,
      DEVICES_COLUMN_TYPES,
      chunk,
      [
        "target.id = source.id",
        "(target.device_id = source.device_id AND target.mac IS NOT DISTINCT FROM source.mac)",
      ],
      updateSet
    );
    await client.query(sql);
  }
}

async function syncGpsLogs(db, client, start) {
  const stateRow = await db
    .prepare(`SELECT last_synced_id FROM sync_state WHERE table_name = 'gps_logs'`)
    .first();
  let lastId = stateRow?.last_synced_id ?? 0;

  while (true) {
    if (Date.now() - start >= CPU_LIMIT_MS) {
      console.warn(
        `gps_logs sync paused at id ${lastId} - CPU limit approaching, next run resumes here`
      );
      break;
    }

    const { results } = await db
      .prepare(`SELECT * FROM gps_logs WHERE id > ? ORDER BY id ASC LIMIT ${GPS_LOGS_BATCH_SIZE}`)
      .bind(lastId)
      .all();

    if (!results || results.length === 0) break;

    for (let i = 0; i < results.length; i += GPS_LOGS_INSERT_CHUNK) {
      const chunk = results.slice(i, i + GPS_LOGS_INSERT_CHUNK);
      const sql = buildInsert(
        "gps_logs",
        GPS_LOGS_COLUMNS,
        GPS_LOGS_COLUMN_TYPES,
        chunk,
        "ON CONFLICT DO NOTHING"
      );
      await client.query(sql);
    }

    const newLastId = results[results.length - 1].id;
    await db
      .prepare(`UPDATE sync_state SET last_synced_id = ? WHERE table_name = 'gps_logs'`)
      .bind(newLastId)
      .run();
    lastId = newLastId;

    if (results.length < GPS_LOGS_BATCH_SIZE) break;
  }
}

async function syncTripMetrics(db, client, start) {
  const stateRow = await db
    .prepare(`SELECT last_synced_id FROM sync_state WHERE table_name = 'trip_metrics'`)
    .first();
  let lastId = stateRow?.last_synced_id ?? 0;

  const updateSet = TRIP_METRICS_COLUMNS
    .filter((c) => c !== "id" && c !== "device_id" && c !== "date")
    .map((c) => `${c} = source.${c}`)
    .join(", ");

  while (true) {
    if (Date.now() - start >= CPU_LIMIT_MS) {
      console.warn(
        `trip_metrics sync paused at id ${lastId} - CPU limit approaching, next run resumes here`
      );
      break;
    }

    const { results } = await db
      .prepare(
        `SELECT * FROM trip_metrics WHERE id > ? ORDER BY id ASC LIMIT ${TRIP_METRICS_BATCH_SIZE}`
      )
      .bind(lastId)
      .all();

    if (!results || results.length === 0) break;

    const sql = buildMerge(
      "trip_metrics",
      TRIP_METRICS_COLUMNS,
      TRIP_METRICS_COLUMN_TYPES,
      results,
      [
        "target.id = source.id",
        "(target.device_id = source.device_id AND target.date = source.date)",
      ],
      updateSet
    );
    await client.query(sql);

    const newLastId = results[results.length - 1].id;
    await db
      .prepare(`UPDATE sync_state SET last_synced_id = ? WHERE table_name = 'trip_metrics'`)
      .bind(newLastId)
      .run();
    lastId = newLastId;

    if (results.length < TRIP_METRICS_BATCH_SIZE) break;
  }
}

function buildInsert(tableName, columns, columnTypes, rows, onConflict) {
  const valueClauses = rows.map((row) => {
    const values = columns.map((col, index) =>
      renderSqlLiteral(row[col] ?? null, columnTypes[index])
    );
    return `(${values.join(", ")})`;
  });

  return (
    `INSERT INTO ${tableName} (${columns.join(", ")}) ` +
    `VALUES ${valueClauses.join(", ")} ` +
    onConflict
  );
}

function buildMerge(tableName, columns, columnTypes, rows, matchClauses, updateSet) {
  const valueClauses = rows.map((row) => {
    const values = columns.map((col, index) =>
      renderSqlLiteral(row[col] ?? null, columnTypes[index])
    );
    return `(${values.join(", ")})`;
  });

  const matchCondition = matchClauses.join(" OR ");

  return (
    `MERGE INTO ${tableName} AS target ` +
    `USING (VALUES ${valueClauses.join(", ")}) AS source (${columns.join(", ")}) ` +
    `ON ${matchCondition} ` +
    `WHEN MATCHED THEN UPDATE SET ${updateSet} ` +
    `WHEN NOT MATCHED THEN INSERT (${columns.join(", ")}) ` +
    `VALUES (${columns.map((col) => `source.${col}`).join(", ")})`
  );
}

function renderSqlLiteral(value, columnType) {
  if (value === null || value === undefined) {
    return `CAST(NULL AS ${columnType})`;
  }

  if (columnType === "BOOLEAN") {
    return value ? "TRUE" : "FALSE";
  }

  if (typeof value === "number") {
    if (!Number.isFinite(value)) {
      return `CAST(NULL AS ${columnType})`;
    }
    return String(value);
  }

  const escaped = String(value).replace(/'/g, "''");
  return `CAST('${escaped}' AS ${columnType})`;
}
