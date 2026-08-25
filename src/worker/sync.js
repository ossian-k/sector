import { createMotherDuckClient } from "./motherduck.js";

const GPS_LOGS_BATCH_SIZE = 5000;
const GPS_LOGS_INSERT_CHUNK = 2500;
const DEVICES_INSERT_CHUNK = 500;
const CPU_LIMIT_MS = 200_000;
const DEBOUNCE_DELAY_SECONDS = 60;
const FOLLOW_UP_DELAY_SECONDS = 1;
const SYNC_WAKEUP_KIND = "sync-wakeup";

const DEVICES_COLUMNS = ["id", "device_id", "mac", "first_seen", "last_seen"];
const DEVICES_COLUMN_TYPES = ["INTEGER", "VARCHAR", "VARCHAR", "TIMESTAMP", "TIMESTAMP"];

const GPS_LOGS_COLUMNS = [
  "id", "device_id", "seq", "timestamp", "latitude", "longitude", "altitude",
  "speed", "heading", "satellites", "hdop", "max_g_force", "max_lateral_g",
  "rms_vibration", "avg_g_force", "gps_valid", "avg_x", "avg_y", "avg_z",
  "gyro_x", "gyro_y", "gyro_z", "longitudinal_g", "lateral_g", "vertical_g",
  "yaw_rate_dps", "mount_yaw_offset_deg", "mount_roll_offset_deg",
  "mount_pitch_offset_deg", "mount_status_bits", "peak_jerk",
  // Record v3 additions. Null for every v1/v2 row; peak_jerk_* must never be
  // backfilled from the v2 peak_jerk scalar (magnitude-of-derivative, tilt
  // contaminated — see IMU_ORIENTATION_CORRECTION_PLAN.md).
  "record_version", "peak_jerk_x", "peak_jerk_y", "peak_jerk_z", "accel_path",
];

const GPS_LOGS_COLUMN_TYPES = [
  "INTEGER", "VARCHAR", "BIGINT", "TIMESTAMP", "DOUBLE", "DOUBLE", "FLOAT",
  "FLOAT", "FLOAT", "INTEGER", "FLOAT", "FLOAT", "FLOAT",
  "FLOAT", "FLOAT", "BOOLEAN", "FLOAT", "FLOAT", "FLOAT",
  "FLOAT", "FLOAT", "FLOAT", "FLOAT", "FLOAT", "FLOAT",
  "FLOAT", "FLOAT", "FLOAT", "FLOAT", "INTEGER", "FLOAT",
  "INTEGER", "FLOAT", "FLOAT", "FLOAT", "FLOAT",
];

function buildGpsLogsUpsert() {
  const updateSet = GPS_LOGS_COLUMNS
    .filter((col) => col !== "id")
    .map((col) => `${col} = EXCLUDED.${col}`)
    .join(", ");
  return `ON CONFLICT (device_id, seq, timestamp) DO UPDATE SET ${updateSet}`;
}

export async function markSessionReadyForSync(db, queue, sessionId) {
  await db.batch([
    db.prepare(
      `INSERT INTO motherduck_dirty_scopes (scope_type, source_session_id)
       VALUES ('trip_metrics_full', ?), ('corners_full', ?)`
    ).bind(sessionId, sessionId),
  ]);

  await scheduleWakeup(db, queue, DEBOUNCE_DELAY_SECONDS);
}

export async function handleSyncWakeup(env) {
  const claimed = await claimWave(env.DB);
  if (!claimed) {
    return;
  }

  const pendingScopes = await claimDirtyScopes(env.DB);
  const moreGpsLogs = await hasUnsyncedGpsLogs(env.DB);

  if (pendingScopes.length === 0 && !moreGpsLogs) {
    await finishWave(env.DB, null);
    return;
  }

  const client = createMotherDuckClient(env);
  try {
    const start = Date.now();
    console.log("MotherDuck: connecting");
    await client.connect();
    console.log("MotherDuck: syncing devices");
    await syncDevices(env.DB, client, start);
    console.log("MotherDuck: syncing gps_logs");
    const gpsLogsPaused = await syncGpsLogs(env.DB, client, start);
    if (pendingScopes.length > 0) {
      if (gpsLogsPaused) {
        await releaseDirtyScopes(env.DB, pendingScopes);
      } else {
        // Order is load-bearing. These are TABLES that the next macro down
        // reads AS A TABLE, not as a macro, so a stale one is not merely stale
        // — omitting gps_logs_corrected here meant newly synced sessions never
        // reached the leaderboard at all until someone re-ran
        // motherduck_macros.sql by hand. Measured 2026-08-16: ~829k source rows
        // absent from gps_logs_corrected, including two whole track days.
        //
        // orientation_calibration comes first: it is one row per device-day, but
        // gps_logs_corrected joins it to rotate every row, so a new session's
        // stops and turns must be folded into the estimate before the transform
        // is applied. Skipping it would correct today's data with yesterday's
        // mount angle.
        console.log("MotherDuck: rebuilding orientation_calibration");
        await client.query(`CREATE OR REPLACE TABLE orientation_calibration AS SELECT * FROM orientation_calibration()`);
        console.log("MotherDuck: rebuilding gps_logs_corrected");
        await client.query(`CREATE OR REPLACE TABLE gps_logs_corrected AS SELECT * FROM gps_logs_corrected()`);
        console.log("MotherDuck: rebuilding trip_metrics");
        await client.query(`CREATE OR REPLACE TABLE trip_metrics AS SELECT * FROM trip_metrics()`);
        console.log("MotherDuck: rebuilding corners_detected");
        await client.query(`CREATE OR REPLACE TABLE corners_detected AS SELECT * FROM corners_detected()`);
        console.log("MotherDuck: rebuilding corners_matched");
        await client.query(`CREATE OR REPLACE TABLE corners_matched AS SELECT * FROM corners_matched()`);
        console.log("MotherDuck: rebuilding gps_tracks_display");
        await client.query(`CREATE OR REPLACE TABLE gps_tracks_display AS SELECT * FROM gps_tracks_display()`);
        await markDirtyScopesProcessed(env.DB, pendingScopes);
      }
    }
    const hasRemaining = await hasPendingDirtyScopes(env.DB);
    await finishWave(env.DB, null);
    if (hasRemaining || gpsLogsPaused) {
      await scheduleFollowUpWakeup(env.DB, env.UPLOAD_INGEST_QUEUE);
    }
  } catch (err) {
    console.error("MotherDuck sync wave failed:", err.message);
    try { await releaseDirtyScopes(env.DB, pendingScopes); } catch (e) { console.error("releaseDirtyScopes failed:", e.message); }
    try { await failWave(env.DB, err); } catch (e) { console.error("failWave failed:", e.message); }
  } finally {
    await client.end();
  }
}

export function isSyncWakeupMessage(payload) {
  return payload?.kind === SYNC_WAKEUP_KIND;
}

async function getWaveState(db) {
  return db.prepare(
    `SELECT status, scheduled_at, started_at, completed_at, last_error
       FROM motherduck_sync_state
      WHERE id = 1`
  ).first();
}

async function scheduleWakeup(db, queue, delaySeconds) {
  const now = new Date().toISOString();
  const result = await db.prepare(
    `UPDATE motherduck_sync_state
        SET status = 'pending',
            scheduled_at = ?,
            last_error = NULL
      WHERE id = 1
        AND status IN ('idle', 'failed')`
  ).bind(now).run();

  if ((result.meta?.changes ?? 0) === 0) {
    return false;
  }

  await queue.send(
    { kind: SYNC_WAKEUP_KIND },
    { delaySeconds }
  );
  return true;
}

async function scheduleFollowUpWakeup(db, queue) {
  const now = new Date().toISOString();
  await db.prepare(
    `UPDATE motherduck_sync_state
        SET status = 'pending',
            scheduled_at = ?,
            last_error = NULL
      WHERE id = 1
        AND status = 'idle'`
  ).bind(now).run();

  await queue.send(
    { kind: SYNC_WAKEUP_KIND },
    { delaySeconds: FOLLOW_UP_DELAY_SECONDS }
  );
}

async function claimWave(db) {
  const now = new Date().toISOString();
  const result = await db.prepare(
    `UPDATE motherduck_sync_state
        SET status = 'running',
            started_at = ?,
            completed_at = NULL,
            last_error = NULL
      WHERE id = 1
        AND status = 'pending'`
  ).bind(now).run();

  return (result.meta?.changes ?? 0) > 0;
}

async function finishWave(db, errorMessage) {
  const now = new Date().toISOString();
  await db.prepare(
    `UPDATE motherduck_sync_state
        SET status = 'idle',
            completed_at = ?,
            scheduled_at = NULL,
            last_error = ?
      WHERE id = 1`
  ).bind(now, errorMessage).run();
}

async function failWave(db, err) {
  await db.prepare(
    `UPDATE motherduck_sync_state
        SET status = 'failed',
            completed_at = ?,
            scheduled_at = NULL,
            last_error = ?
      WHERE id = 1`
  ).bind(new Date().toISOString(), String(err.message || err)).run();
}

async function claimDirtyScopes(db) {
  const now = new Date().toISOString();
  const { results } = await db.prepare(
    `SELECT id, scope_type
       FROM motherduck_dirty_scopes
      WHERE status = 'pending'
      ORDER BY id ASC`
  ).all();

  if (!results || results.length === 0) {
    return [];
  }

  for (const row of results) {
    await db.prepare(
      `UPDATE motherduck_dirty_scopes
          SET status = 'claimed',
              claimed_at = ?
        WHERE id = ?
          AND status = 'pending'`
    ).bind(now, row.id).run();
  }

  const { results: claimed } = await db.prepare(
    `SELECT id, scope_type
       FROM motherduck_dirty_scopes
      WHERE status = 'claimed'`
  ).all();

  return claimed ?? [];
}

async function markDirtyScopesProcessed(db, scopes) {
  if (!scopes.length) {
    return;
  }

  const now = new Date().toISOString();
  await db.batch(
    scopes.map((scope) =>
      db.prepare(
        `UPDATE motherduck_dirty_scopes
            SET status = 'processed',
                processed_at = ?
          WHERE id = ?`
      ).bind(now, scope.id)
    )
  );
}

async function releaseDirtyScopes(db, scopes) {
  if (!scopes.length) {
    return;
  }

  await db.batch(
    scopes.map((scope) =>
      db.prepare(
        `UPDATE motherduck_dirty_scopes
            SET status = 'pending',
                claimed_at = NULL
          WHERE id = ?`
      ).bind(scope.id)
    )
  );
}

async function hasPendingDirtyScopes(db) {
  const row = await db.prepare(
    `SELECT COUNT(*) AS pending_count
       FROM motherduck_dirty_scopes
      WHERE status = 'pending'`
  ).first();
  return Number(row?.pending_count ?? 0) > 0;
}

async function hasUnsyncedGpsLogs(db) {
  const stateRow = await db.prepare(
    `SELECT last_synced_id FROM sync_state WHERE table_name = 'gps_logs'`
  ).first();
  const lastId = stateRow?.last_synced_id ?? 0;
  const row = await db.prepare(
    `SELECT id FROM gps_logs WHERE id > ? LIMIT 1`
  ).bind(lastId).first();
  return row != null;
}

async function syncDevices(db, client, start) {
  const updateSet = DEVICES_COLUMNS
    .filter((column) => column !== "id" && column !== "device_id" && column !== "mac")
    .map((column) => `${column} = source.${column}`)
    .join(", ");

  if (Date.now() - start >= CPU_LIMIT_MS) {
    console.warn("devices sync skipped - CPU limit approaching");
    return;
  }

  const { results } = await db.prepare(`SELECT * FROM devices ORDER BY id ASC`).all();
  if (!results || results.length === 0) {
    return;
  }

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
  const stateRow = await db.prepare(
    `SELECT last_synced_id FROM sync_state WHERE table_name = 'gps_logs'`
  ).first();
  let lastId = stateRow?.last_synced_id ?? 0;

  while (true) {
    if (Date.now() - start >= CPU_LIMIT_MS) {
      console.warn(`gps_logs sync paused at id ${lastId} - CPU limit approaching`);
      return true;
    }

    const { results } = await db.prepare(
      `SELECT * FROM gps_logs WHERE id > ? ORDER BY id ASC LIMIT ${GPS_LOGS_BATCH_SIZE}`
    ).bind(lastId).all();

    if (!results || results.length === 0) {
      break;
    }

    for (let i = 0; i < results.length; i += GPS_LOGS_INSERT_CHUNK) {
      const chunk = results.slice(i, i + GPS_LOGS_INSERT_CHUNK);
      const sql = buildInsert(
        "gps_logs",
        GPS_LOGS_COLUMNS,
        GPS_LOGS_COLUMN_TYPES,
        chunk,
        buildGpsLogsUpsert()
      );
      await client.query(sql);
    }

    const newLastId = results[results.length - 1].id;
    await db.prepare(
      `UPDATE sync_state SET last_synced_id = ? WHERE table_name = 'gps_logs'`
    ).bind(newLastId).run();
    lastId = newLastId;

    if (results.length < GPS_LOGS_BATCH_SIZE) {
      break;
    }
  }
}

function buildInsert(tableName, columns, columnTypes, rows, onConflict) {
  const valueClauses = rows.map((row) => {
    const values = columns.map((column, index) =>
      renderSqlLiteral(row[column] ?? null, columnTypes[index])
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
    const values = columns.map((column, index) =>
      renderSqlLiteral(row[column] ?? null, columnTypes[index])
    );
    return `(${values.join(", ")})`;
  });

  return (
    `MERGE INTO ${tableName} AS target ` +
    `USING (VALUES ${valueClauses.join(", ")}) AS source (${columns.join(", ")}) ` +
    `ON ${matchClauses.join(" OR ")} ` +
    `WHEN MATCHED THEN UPDATE SET ${updateSet} ` +
    `WHEN NOT MATCHED THEN INSERT (${columns.join(", ")}) ` +
    `VALUES (${columns.map((column) => `source.${column}`).join(", ")})`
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
