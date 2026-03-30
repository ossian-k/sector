/**
 * D1 → MotherDuck sync — scheduled handler
 *
 * Runs every 5 minutes via Cloudflare Cron Trigger (see wrangler.toml).
 * Reads new rows from D1 since the last synced id and inserts them into
 * MotherDuck via the Postgres wire protocol using node-postgres (pg).
 *
 * Sync is idempotent — ON CONFLICT clauses ensure re-running never
 * duplicates data in MotherDuck.
 *
 * Loop-until-caught-up: if more than one batch is pending (e.g. after a
 * device reconnects following a full day offline and dumps ~216,000 rows),
 * the loop keeps fetching and inserting until D1 returns fewer rows than
 * the batch size, indicating the tail has been reached. The 25-second
 * elapsed time guard stops the loop cleanly before the Worker CPU limit;
 * the next scheduled run resumes from the saved last_synced_id.
 */

import { createMotherDuckClient } from "./motherduck.js";

// D1 fetch batch sizes — sized to stay within D1 query limits.
const GPS_LOGS_BATCH_SIZE = 5000;
const TRIP_METRICS_BATCH_SIZE = 500;

// Multi-row INSERT sub-chunk sizes — keep total params well within
// pg's 65535 parameter limit. 21 columns × 200 rows = 4200 params.
const GPS_LOGS_INSERT_CHUNK = 200;
const TRIP_METRICS_INSERT_CHUNK = 500; // 20 cols × 500 rows = 10000 params

// Stop starting new batches if elapsed wall-clock time exceeds this.
// Leaves 5 seconds of headroom before the 30-second Worker CPU limit.
// The next 5-minute cron run resumes from the saved last_synced_id.
const CPU_LIMIT_MS = 25_000;

// Column lists must exactly match both the D1 schema and MotherDuck schema.
const GPS_LOGS_COLUMNS = [
  "id", "device_id", "record_hash", "seq", "timestamp", "latitude", "longitude", "altitude",
  "speed", "heading", "satellites", "hdop", "max_g_force", "max_lateral_g",
  "rms_vibration", "avg_g_force", "gps_valid", "avg_x", "avg_y", "avg_z",
  "longitudinal_g", "lateral_g", "braking_g",
];

const GPS_LOGS_COLUMN_TYPES = [
  "INTEGER", "VARCHAR", "VARCHAR", "BIGINT", "TIMESTAMP", "DOUBLE", "DOUBLE", "FLOAT",
  "FLOAT", "FLOAT", "INTEGER", "FLOAT", "FLOAT", "FLOAT",
  "FLOAT", "FLOAT", "BOOLEAN", "FLOAT", "FLOAT", "FLOAT",
  "FLOAT", "FLOAT", "FLOAT",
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

// ---------------------------------------------------------------------------
// scheduledSync — entry point called by the scheduled() handler in index.js
// ---------------------------------------------------------------------------
export async function scheduledSync(env) {
  const start = Date.now();
  const client = createMotherDuckClient(env);

  try {
    await client.connect();
    await syncGpsLogs(env.DB, client, start);
    await syncTripMetrics(env.DB, client, start);
  } catch (err) {
    // Log the message only — never log env vars or the connection string.
    console.error("Sync error:", err.message);
  } finally {
    // Always close the connection, even on error.
    await client.end();
  }
}

// ---------------------------------------------------------------------------
// syncGpsLogs
// ---------------------------------------------------------------------------
async function syncGpsLogs(db, client, start) {
  const stateRow = await db
    .prepare(`SELECT last_synced_id FROM sync_state WHERE table_name = 'gps_logs'`)
    .first();
  let lastId = stateRow?.last_synced_id ?? 0;

  while (true) {
    // Check before starting a new batch — never begin work we can't finish.
    if (Date.now() - start >= CPU_LIMIT_MS) {
      console.warn(
        `gps_logs sync paused at id ${lastId} — CPU limit approaching, next run resumes here`
      );
      break;
    }

    const { results } = await db
      .prepare(
        `SELECT * FROM gps_logs WHERE id > ? ORDER BY id ASC LIMIT ${GPS_LOGS_BATCH_SIZE}`
      )
      .bind(lastId)
      .all();

    if (!results || results.length === 0) break;

    // Insert in sub-chunks to stay within pg's parameter limit.
    for (let i = 0; i < results.length; i += GPS_LOGS_INSERT_CHUNK) {
      const chunk = results.slice(i, i + GPS_LOGS_INSERT_CHUNK);
      const sql = buildInsert(
        "gps_logs",
        GPS_LOGS_COLUMNS,
        GPS_LOGS_COLUMN_TYPES,
        chunk,
        // Be tolerant of any replayed D1 rows. A targeted conflict clause on
        // (device_id, record_hash) does not catch duplicate primary-key ids if
        // sync_state is replayed or MotherDuck already contains the same row.
        "ON CONFLICT DO NOTHING"
      );
      await client.query(sql);
    }

    const newLastId = results[results.length - 1].id;
    await db
      .prepare(
        `UPDATE sync_state SET last_synced_id = ? WHERE table_name = 'gps_logs'`
      )
      .bind(newLastId)
      .run();
    lastId = newLastId;

    // Fewer rows than the batch limit means we've reached the tail.
    if (results.length < GPS_LOGS_BATCH_SIZE) break;
  }
}

// ---------------------------------------------------------------------------
// syncTripMetrics
// ---------------------------------------------------------------------------
async function syncTripMetrics(db, client, start) {
  const stateRow = await db
    .prepare(`SELECT last_synced_id FROM sync_state WHERE table_name = 'trip_metrics'`)
    .first();
  let lastId = stateRow?.last_synced_id ?? 0;

  // Pre-build the DO UPDATE SET clause — never rewrite the primary key or
  // the natural key columns when a match is found.
  const updateSet = TRIP_METRICS_COLUMNS
    .filter((c) => c !== "id" && c !== "device_id" && c !== "date")
    .map((c) => `${c} = source.${c}`)
    .join(", ");

  while (true) {
    if (Date.now() - start >= CPU_LIMIT_MS) {
      console.warn(
        `trip_metrics sync paused at id ${lastId} — CPU limit approaching, next run resumes here`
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

    // 500 rows × 20 cols = 10,000 params — fits in a single query.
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
      .prepare(
        `UPDATE sync_state SET last_synced_id = ? WHERE table_name = 'trip_metrics'`
      )
      .bind(newLastId)
      .run();
    lastId = newLastId;

    if (results.length < TRIP_METRICS_BATCH_SIZE) break;
  }
}

// ---------------------------------------------------------------------------
// buildInsert
//
// Builds a multi-row parameterised INSERT VALUES query.
//   tableName  — target table
//   columns    — ordered array of column names
//   rows       — array of D1 result row objects
//   onConflict — full ON CONFLICT ... clause string
// ---------------------------------------------------------------------------
function buildInsert(tableName, columns, columnTypes, rows, onConflict) {
  const valueClauses = rows.map((row) => {
    const values = columns.map((col, index) =>
      renderSqlLiteral(row[col] ?? null, columnTypes[index])
    );
    return `(${values.join(", ")})`;
  });
  const sql =
    `INSERT INTO ${tableName} (${columns.join(", ")}) ` +
    `VALUES ${valueClauses.join(", ")} ` +
    onConflict;
  return sql;
}

function buildMerge(tableName, columns, columnTypes, rows, matchClauses, updateSet) {
  const valueClauses = rows.map((row) => {
    const values = columns.map((col, index) =>
      renderSqlLiteral(row[col] ?? null, columnTypes[index])
    );
    return `(${values.join(", ")})`;
  });

  const matchCondition = matchClauses.join(" OR ");

  const sql =
    `MERGE INTO ${tableName} AS target ` +
    `USING (VALUES ${valueClauses.join(", ")}) AS source (${columns.join(", ")}) ` +
    `ON ${matchCondition} ` +
    `WHEN MATCHED THEN UPDATE SET ${updateSet} ` +
    `WHEN NOT MATCHED THEN INSERT (${columns.join(", ")}) ` +
    `VALUES (${columns.map((col) => `source.${col}`).join(", ")})`;

  return sql;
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
