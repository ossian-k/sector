# Sector — Cloudflare Worker (D1 Backend)

Raw ingest only. The Worker accepts GPS log records and daily trip metrics from ESP32 devices and stores them in a Cloudflare D1 (SQLite) database. There are no query endpoints — post-trip analytics are performed locally using DuckDB on an exported database dump.

---

## Setup

### 1. Create the D1 database

```sh
wrangler d1 create sector-db
```

Copy the `database_id` printed by the command.

### 2. Paste the database_id into wrangler.toml

Open `wrangler.toml` and replace `REPLACE_WITH_DATABASE_ID` with the value from step 1.

### 3. Apply the schema migration

**Local development:**
```sh
wrangler d1 migrations apply sector-db --local
```

**Production:**
```sh
wrangler d1 migrations apply sector-db
```

### 4. (Optional) Enable API key authentication

```sh
wrangler secret put API_KEY
```

When `API_KEY` is set, all POST requests must include an `X-API-Key` header with the correct value. If `API_KEY` is not set the Worker accepts all requests (development mode).

### 5. Deploy

```sh
wrangler deploy
```

### 6. Update firmware config

After deploying, copy the Worker URL and update `SYNC_ENDPOINT` and `METRICS_ENDPOINT` in the firmware `config.h`.

---

## Endpoint Reference

### POST /sync

Ingest a batch of GPS log records.

| | |
|---|---|
| **Method** | `POST` |
| **Path** | `/sync` |
| **Query params** | `device_id` (required) |
| **Body** | Newline-delimited CSV, one record per line, 15 fields per line |
| **Response** | `{"inserted": N, "skipped": M}` |

**CSV field order (15 fields):**
```
timestamp, latitude, longitude, altitude_m, speed_mph, heading_deg,
satellites, max_g_force, max_lateral_g, rms_vibration, avg_g_force,
gps_valid, avg_x, avg_y, avg_z
```

- Lines with the wrong field count or unparseable numbers are skipped and counted in `skipped`. The batch is not rejected for one bad line.
- Duplicate `(device_id, timestamp)` pairs are silently ignored — safe to retry.
- Batches larger than 500 records are chunked automatically.

---

### POST /metrics

Ingest daily trip metrics.

| | |
|---|---|
| **Method** | `POST` |
| **Path** | `/metrics` |
| **Query params** | `device_id` (required), `date` as `YYYY-MM-DD` (required) |
| **Body** | Single CSV line, exactly 17 fields |
| **Response** | `{"ok": true}` |

**CSV field order (17 fields):**
```
total_distance_miles, top_speed_mph, zero_to_60_sec, zero_to_100_sec,
quarter_mile_sec, quarter_trap_mph, peak_accel_g, peak_braking_g,
peak_lateral_g, peak_jerk, peak_throttle_aggression,
seconds_under_30, seconds_30_to_60, seconds_60_to_100, seconds_over_100,
moving_seconds, stationary_seconds
```

- Upserts on `(device_id, date)` — safe to resend corrected end-of-day totals.

---

## Error Responses

| Status | Meaning |
|--------|---------|
| 400 | Missing required query param, empty body, or malformed CSV |
| 401 | Missing or incorrect `X-API-Key` header (only when `API_KEY` secret is set) |
| 404 | Unknown path |
| 405 | Wrong HTTP method on a valid path |
| 500 | D1 database error (detail in JSON body) |

---

## Post-Trip Analytics

All analytical queries (leaderboard, G-G diagrams, speed band summaries, corner analysis) are run locally using DuckDB against an exported copy of the database.

**Export the full dataset:**
```sh
wrangler d1 export sector-db --output=trip_data.sql
```

Then load into DuckDB:
```sh
duckdb trip.db < trip_data.sql
```
