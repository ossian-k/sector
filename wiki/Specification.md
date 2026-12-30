# Sector
## Technical Specification
### Version 4.2 | December 30, 2026

This document describes the code currently in `src/embedded` and `src/worker`.

---

## 1. Overview

Sector is an ESP32-C3 vehicle data logger. The device:

- reads GPS at 10 Hz over a dedicated UART
- samples a BMI160 IMU at 50 Hz over I2C
- writes encrypted `.logenc` files to SD, closing one at least every 15 minutes
- uploads closed log files to Cloudflare R2 using a `challenge -> session -> signed PUT -> commit` flow
- ingests uploaded files into Cloudflare D1
- triggers debounced queue-driven D1 -> MotherDuck sync waves for analytics tables

The current firmware does not write on-device `.metrics` files. Trip metrics are derived server-side from ingested `gps_logs`.

---

## 2. Hardware

### 2.1 Main parts

| Component | Current part / role |
|---|---|
| MCU | ESP32-C3 Super Mini |
| GPS | RushFPV GNSS Pro (u-blox M10050 family) |
| IMU | BMI160 |
| Display | 128x64 I2C OLED at `0x3C` |
| Storage | MicroSD over SPI |
| Status LED | 1-pixel WS2812-class RGB LED on GPIO 8 |
| Display switch | GPIO 10 input, active with `INPUT_PULLUP` |

### 2.2 Pin map

This is the live pin map from [`src/embedded/config.h`](../src/embedded/config.h).

| Signal | GPIO | Notes |
|---|---:|---|
| GPS RX | 20 | MCU RX, connect to GPS TX |
| GPS TX | 21 | MCU TX, connect to GPS RX |
| SD CS | 0 | SPI chip select |
| SD CLK | 3 | SPI clock |
| SD MOSI | 1 | SPI MOSI |
| SD MISO | 4 | SPI MISO |
| Power monitor | 5 | ADC input from 10k/10k divider |
| I2C SDA | 6 | BMI160 + OLED shared bus |
| I2C SCL | 7 | BMI160 + OLED shared bus |
| Status LED | 8 | RGB LED data |
| Display switch | 10 | Pulled up; HIGH = driver 1 + display on, LOW = driver 2 + display off |

### 2.3 Power handling

- The firmware samples the 5V rail on GPIO 5.
- `POWER_LOSS_VOLTAGE` is `4.20V`.
- On power loss, the device closes the current log file, shows a shutdown screen, then enters deep sleep.
- The logger relies on external hold-up hardware to survive that shutdown path.

---

## 3. Firmware architecture

### 3.1 Boot flow

Current boot order from [`src/embedded/boot.cpp`](../src/embedded/boot.cpp):

1. Start Serial and read the display switch.
2. Start I2C and probe the OLED.
3. Load provisioning from NVS (`device_id`, `device_id_alt`, `sync_base_url`, WiFi credentials, AES key).
4. Select the active driver: switch HIGH → `device_id` (driver 1); switch LOW → `device_id_alt` (driver 2). Falls back to driver 1 if no alt ID is stored.
5. Derive a per-boot session id and device MAC string.
6. Load and validate the AES key used for log encryption and sync auth.
7. Start the power monitor and status LED.
8. Start SD, create per-device directories and recover any log left open by an unclean shutdown.
9. Start the IMU.
10. Attempt boot-time WiFi sync of closed log files.
11. Bring up ESP-NOW (`initEspNowSync`), which claims the shared static arena
    the upload path in step 10 was using. These two steps are strictly
    sequential and share one block of RAM — see [`HEAP_BUDGET_PLAN.md`](../archive/HEAP_BUDGET_PLAN.md) §2b.
12. Start GPS and configure the receiver for 10 Hz UBX output.
13. Wait up to 5 minutes for an initial fix.
14. Initialise metrics and begin the main logging loop.

### 3.2 Runtime loop

The main loop runs every `100 ms` in [`src/embedded/runtime.cpp`](../src/embedded/runtime.cpp).

Per tick it:

- polls the display switch with debounce; on a stable transition, switches the active driver (closes current log, reconfigures storage paths, opens new log)
- aborts immediately on power loss
- reads GPS bytes and consumes fresh UBX solutions
- rotates log files (see [4.4](#44-log-rotation))
- reads IMU samples and computes one summary window
- updates in-memory trip metrics
- writes one packed encrypted record when GPS is fresh or IMU data is available
- updates the display queue once per second

### 3.3 GPS

- GPS uses hardware UART1, not UART0.
- Production profile is `115200` baud, `10 Hz`, UBX `NAV-PVT` plus `NAV-DOP`.
- `gps_valid` requires a fix and at least `MIN_SATELLITES = 3`.
- The firmware includes a 1 Hz GPS watchdog and recovery path for parser resets and full re-init.
- If boot-time fix acquisition times out, logging continues and GPS can be acquired later.

### 3.4 IMU

- BMI160 runs on the shared I2C bus at `400 kHz`.
- Target sample rate is `50 Hz`.
- The code still uses the legacy `readAccelFIFO()` name, but the wiki should treat this as the current IMU sampling interface, not an older design promise.
- Each loop generates an `AccelSummary` containing raw averages, corrected G values, yaw rate, mount offsets, mount status bits, and peak jerk.

### 3.5 Display

The OLED is rendered incrementally to avoid long blocking I2C bursts.

Current display states implemented in [`src/embedded/display.cpp`](../src/embedded/display.cpp):

- boot splash
- boot sync screen
- waiting-for-fix screen
- main screen
- no-fix screen
- error screen
- shutdown screen

GPIO 10 controls both the OLED and the active driver at runtime. HIGH = driver 1 selected and display on; LOW = driver 2 selected and display off. The driver switch takes effect immediately on a debounced transition while the device is logging.

### 3.6 Status LED

The firmware drives a single RGB LED on GPIO 8 using `Adafruit_NeoPixel`.

Current modes from [`src/embedded/power.cpp`](../src/embedded/power.cpp):

- logging: green
- waiting for GPS: amber blink
- sync: blue pulse
- shutdown: white
- flash-count error patterns are still used for fatal boot failures

---

## 4. Storage format

### 4.1 Paths

The firmware stores logs under per-device directories:

- `/<device-id>/log/YYYY-MM-DD-HH-bNNNNNNNN-v3.logenc`, where `bNNNNNNNN` is the boot counter

Legacy fallback reads from `/logs`, but new writes use the per-device path shape above.

### 4.2 Log file format

Current device-side format from [`src/embedded/storage.cpp`](../src/embedded/storage.cpp):

- 16-byte random IV
- encrypted packed binary records
- optional trailing 32-byte HMAC-SHA256

Encryption is AES-128-CTR with the per-device AES key from NVS. The HMAC covers `IV + ciphertext`. Files missing the final HMAC are still tolerated by the Worker so partially written files can be salvaged after power loss.

### 4.3 Packed record schema

Three versions exist. The Worker decoder selects the layout from the record's
own version byte, never from payload divisibility — different versions can
produce identical file lengths (`lcm(68,56) = 952`, so a 952-byte payload is
both 14 v2 records and 17 v3 records).

| Version | Bytes | Notes |
|---|---:|---|
| `0x01` | 66 | original layout |
| `0x02` | 68 | adds the `peak_jerk` scalar at offset 66 |
| `0x03` | 56 | **current.** Drops all on-device orientation state; adds a peak-jerk vector and `accel_path` |

**Version `0x03`** (current firmware). After Worker decrypt/parse:

```text
seq,timestamp,latitude,longitude,altitude,speed,heading,satellites,hdop,
gps_valid,max_g_force,rms_vibration,
avg_x,avg_y,avg_z,gyro_x,gyro_y,gyro_z,
peak_jerk_x,peak_jerk_y,peak_jerk_z,accel_path
```

**Versions `0x01`/`0x02`** (historical, still ingested):

```text
seq,timestamp,latitude,longitude,altitude,speed,heading,satellites,hdop,
max_g_force,max_lateral_g,rms_vibration,avg_g_force,gps_valid,
avg_x,avg_y,avg_z,gyro_x,gyro_y,gyro_z,
longitudinal_g,lateral_g,vertical_g,yaw_rate_dps,
mount_yaw_offset_deg,mount_roll_offset_deg,mount_pitch_offset_deg,
mount_status_bits,peak_jerk
```

Notes:

- `timestamp` is epoch-derived UTC with millisecond precision.
- `hdop` uses `-1` when unavailable.
- All measurement columns are nullable. A v3 row writes SQL `NULL` into every
  v1/v2-only column and vice versa — never `0`, which would be
  indistinguishable from a real reading.
- **v3 removed** `max_lateral_g`, `avg_g_force`, the corrected
  longitudinal/lateral/vertical triple, `yaw_rate_dps`, the three `mount_*`
  angles, and `mount_status_bits`. Firmware no longer estimates a mount
  transform: the persisted quaternion's yaw was blended toward absolute GPS
  course (a world-frame heading, not a fixed mounting offset) and was never
  applied to the reported G values anyway. The server derives the
  sensor-to-vehicle rotation from many independent stops and turns, where it
  can reject underpowered estimates and attach confidence. See
  [`IMU_ORIENTATION_CORRECTION_PLAN.md`](../IMU_ORIENTATION_CORRECTION_PLAN.md).
- **v3 axes are the remapped sensor frame**: `config.h`'s compile-time
  permutation and signs are applied, nothing else. A level device at rest reads
  approximately `[0, 0, +1] G`.
- `peak_jerk_x/y/z` is the full three-axis reading at the sample where the jerk
  magnitude peaked, in G/s. It is stored as a vector, not a magnitude, because
  rotation is linear: an arrow survives the server's later mount rotation
  exactly, whereas a scalar has already discarded the direction no rotation can
  recover. These must **never** be backfilled from v2's `peak_jerk`, which is a
  magnitude-of-derivative carrying uncorrectable tilt contamination.
- `accel_path` is the summed `‖Δa‖` across the window's 50 Hz steps, in G.
  Rotations preserve distances, so it is correct with no mount knowledge at all.
- Byte 55 is reserved, written as zero, and must be ignored by decoders.
- 56 bytes rather than the 49 the field removals alone would give:
  `lcm(56,16) = 112`, so every second record starts on an AES block boundary.
  At 49 the seek-by-record-index CTR arithmetic desynchronises silently.

### 4.4 Log rotation

- A file closes when a fresh GPS timestamp crosses into a new hour, when it reaches 512 KiB of records, or after 15 minutes, whichever comes first.
- A day rollover resets daily metrics state.
- The active file must not be treated as uploadable until it has been closed.

---

## 5. Sync and cloud pipeline

### 5.1 Device sync

The current boot-time upload path is:

```text
ESP32 -> POST /sync/challenge
      -> signed POST /sync/session
      -> direct presigned PUT to R2
      -> POST /sync/commit
      -> queue ingest
```

Important details from [`src/embedded/sync.cpp`](../src/embedded/sync.cpp):

- only `log` files are uploaded
- metrics uploads are ignored
- signed requests use HMAC-SHA256 derived from the provisioned AES key
- the root CA PEM is embedded in the firmware; sync does not use `setInsecure()`
- boot sync scans closed files and uploads them in batches

Background sync (the opportunistic stationary-only closed-file upload state machine) was **removed
2026-08-12**. It had been compiled out on every shipping image since ESP-NOW relay replaced it, and
it was the only path that could run an upload during logging — which is what blocked the upload and
ESP-NOW buffers from sharing memory. See [`HEAP_BUDGET_PLAN.md`](../archive/HEAP_BUDGET_PLAN.md).

### 5.2 Worker endpoints

Current Worker routes from [`src/worker/index.js`](../src/worker/index.js):

| Method | Path | Purpose | Body | Auth |
|---|---|---|---|---|
| `POST` | `/sync/challenge` | issue one-time auth challenge | `{device_id}` | none |
| `POST` | `/sync/session` | authenticate device and mint presigned upload assignments | manifest of closed `.logenc` files | HMAC derived from the device AES key |
| `PUT` | presigned R2 URL | upload one file, direct to R2 | raw file bytes | query-string signature |
| `POST` | `/sync/commit` | verify uploaded objects and queue ingest | uploaded files + `commit_token` | commit token tied to the session |
| `POST` | `/query` | read-only SQL against MotherDuck | SQL string (`text/plain`) | `X-Query-Password` |
| `OPTIONS` | `/query` | CORS preflight | none | none |

Presigned upload URLs expire 15 minutes after they're issued. `/sync/commit`
checks that each uploaded object exists and has the expected size before it
queues ingest.

R2 object keys nest the device path under the file's content-identity hash
(`<device_id>/closed-v3/<file_id>/...`), so a car-direct upload and a gateway
upload of the same bytes land at different keys rather than overwriting each
other.

An hourly cron trigger (`scheduled()` in `index.js`) additionally runs
`runReconciliation` ([`src/worker/reconcile.js`](../src/worker/reconcile.js)),
which re-checks `upload_objects` rows that never reached a terminal ingest
status and records its health in the `reconciler_state` table below.

### 5.3 D1

Current D1 tables from [`src/worker/d1/schema.sql`](../src/worker/d1/schema.sql):

- `devices`
- `gps_logs`
- `sync_state`
- `motherduck_sync_state`
- `motherduck_dirty_scopes`
- `upload_objects`
- `upload_identity_conflicts`
- `device_keys`
- `gateway_sources`
- `sync_auth_challenges`
- `reconciler_state`

`gps_logs` uses `UNIQUE(device_id, seq, timestamp)` for idempotent ingest.
Closed-file v3 delivery indexes `(identity_device_id, file_id)` for integrity
checks while retaining separate physical upload rows and R2 objects for the car
and gateway routes. Matching size/CRC is safe to ingest twice; mismatching bytes
are retained in `upload_identity_conflicts`. Gateway attribution and content-key
selection must name the same car and require an explicit `gateway_sources` row.

### 5.4 Queue ingest

Queue consumers:

- fetch the uploaded object from R2
- load the device AES key from `device_keys`
- decrypt and validate the log object
- parse binary records
- insert rows into `gps_logs`
- mark the session ready for a MotherDuck sync wave once all committed objects are ingested

### 5.5 MotherDuck sync

Current behavior from [`src/worker/sync.js`](../src/worker/sync.js):

- session completion inserts dirty scopes
- a debounced queue wakeup is scheduled after 60 seconds
- a single running wave claims pending scopes
- the wave syncs `devices` and `gps_logs` from D1 to MotherDuck
- the wave rebuilds, in this order:
  - `orientation_calibration`
  - `gps_logs_corrected`
  - `trip_metrics`
  - `corners_detected`
  - `corners_matched`
  - `gps_tracks_display`

This is queue-driven, not cron-driven.

---

## 6. Provisioning

Firmware provisioning currently requires:

- `device_id` — driver 1 identifier
- `device_id_alt` — driver 2 identifier (optional)
- `sync_base_url` — the Worker's base URL; without it the car logs but doesn't upload
- one or more WiFi credential pairs (`wifi_ssid_<n>`, `wifi_pass_<n>`)
- `aes_key` as a 32-character hex string

All of these are flashed as an NVS partition built by [`provisioning/generate_nvs.py`](../provisioning/generate_nvs.py); there is no serial prompt. See [Flashing a car](../README.md#flashing-a-car).

At boot the firmware scans once and joins the strongest visible network it has credentials for.

---

## 7. Known current caveats

- The wiki should assume per-device `/device-id/log` storage, not `/logs` as the primary path.
- SD absence and IMU absence are warning paths; the firmware can continue in degraded mode.
- If GPS never becomes valid, logging can still continue with IMU-only records and fallback timestamps.
- The Worker accepts files without a trailing HMAC to salvage power-loss-truncated uploads.

---

## 8. Revision history

| Version | Date | Notes |
|---|---|---|
| 4.2 | December 30, 2026 | Corrected log rotation, file naming and provisioning. Added endpoint bodies and auth, moved from the README. |
| 4.1 | June 8, 2026 | Added dual-driver support: `device_id_alt` NVS key, boot-time and live driver selection via GPIO 10, alt-ID serial provisioning. |
| 4.0 | April 16, 2026 | Rewritten to match the current embedded firmware, storage format, pin map, and Cloudflare/MotherDuck pipeline. |
