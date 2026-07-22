# Sector
## Technical Specification
### Version 4.0 | April 16, 2026

This document describes the code currently in `src/embedded` and `src/worker`.

---

## 1. Overview

Sector is an ESP32-C3 vehicle data logger. The device:

- reads GPS at 10 Hz over a dedicated UART
- samples a BMI160 IMU at 50 Hz over I2C
- writes encrypted hourly `.logenc` files to SD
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
3. Load provisioning from NVS (`device_id`, `device_id_alt`, WiFi credentials, AES key).
4. Select the active driver: switch HIGH → `device_id` (driver 1); switch LOW → `device_id_alt` (driver 2). Falls back to driver 1 if no alt ID is stored.
5. Derive a per-boot session id and device MAC string.
6. Load and validate the AES key used for log encryption and sync auth.
7. Start the power monitor and status LED.
8. Start SD and create per-device directories.
9. Start the IMU.
10. Attempt boot-time WiFi sync of closed log files.
11. Initialise optional background sync state.
12. Start GPS and configure the receiver for 10 Hz UBX output.
13. Wait up to 5 minutes for an initial fix.
14. Initialise metrics and begin the main logging loop.

### 3.2 Runtime loop

The main loop runs every `100 ms` in [`src/embedded/runtime.cpp`](../src/embedded/runtime.cpp).

Per tick it:

- polls the display switch with debounce; on a stable transition, switches the active driver (closes current log, reconfigures storage paths, opens new log, restarts background sync with the new ID)
- aborts immediately on power loss
- advances background sync if enabled
- reads GPS bytes and consumes fresh UBX solutions
- rotates log files on hour/day boundaries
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

- `/<device-id>/log/YYYY-MM-DD-HH-bNNNNNNNN.logenc`
- `/<device-id>/upload_manifest.jsonl`

Legacy fallback reads from `/logs`, but new writes use the per-device path shape above.

### 4.2 Log file format

Current device-side format from [`src/embedded/storage.cpp`](../src/embedded/storage.cpp):

- 16-byte random IV
- encrypted packed binary records
- optional trailing 32-byte HMAC-SHA256

Encryption is AES-CTR with the per-device AES key from NVS. The HMAC covers `IV + ciphertext`. Files missing the final HMAC are still tolerated by the Worker so partially written files can be salvaged after power loss.

### 4.3 Packed record schema

Version `0x02` records are `68` bytes. After Worker decrypt/parse, each row becomes:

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
- `mount_*` and `mount_status_bits` are firmware-produced calibration/debug fields.
- `peak_jerk` exists only in record version `0x02`.

### 4.4 Log rotation

- Files rotate on hour changes when a fresh GPS timestamp crosses into a new hour.
- A day rollover resets daily metrics state.
- The active current-hour file is excluded from background sync and should not be treated as uploadable until closed.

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

Background sync code still exists, but `ENABLE_BACKGROUND_SYNC` defaults to `0` in the firmware.

### 5.2 Worker endpoints

Current Worker routes from [`src/worker/index.js`](../src/worker/index.js):

| Method | Path | Purpose |
|---|---|---|
| `POST` | `/sync/challenge` | issue one-time auth challenge |
| `POST` | `/sync/session` | authenticate device and mint presigned upload assignments |
| `POST` | `/sync/commit` | verify uploaded objects and queue ingest |
| `POST` | `/query` | read-only SQL against MotherDuck |
| `OPTIONS` | `/query` | CORS preflight |

### 5.3 D1

Current D1 tables from [`src/worker/migrations/001_d1_schema.sql`](../src/worker/migrations/001_d1_schema.sql):

- `devices`
- `gps_logs`
- `sync_state`
- `motherduck_sync_state`
- `motherduck_dirty_scopes`
- `upload_objects`
- `device_keys`
- `sync_auth_challenges`

`gps_logs` uses `UNIQUE(device_id, seq, timestamp)` for idempotent ingest.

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
- the wave rebuilds:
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
- one or more WiFi credential pairs in NVS
- `aes_key` as a 32-character hex string

If `device_id` or WiFi credentials are missing, the firmware falls back to serial provisioning via [`src/embedded/wifi_config.cpp`](../src/embedded/wifi_config.cpp). During this flow the user is also prompted for an optional `device_id_alt`; pressing Enter skips it.

If the device is already provisioned but has no `device_id_alt`, a lighter serial prompt fires once at the next boot to collect only the alt ID.

---

## 7. Known current caveats

- The wiki should assume per-device `/device-id/log` storage, not `/logs` as the primary path.
- The active open log file is intentionally skipped by background sync.
- SD absence and IMU absence are warning paths; the firmware can continue in degraded mode.
- If GPS never becomes valid, logging can still continue with IMU-only records and fallback timestamps.
- The Worker accepts files without a trailing HMAC to salvage power-loss-truncated uploads.

---

## 8. Revision history

| Version | Date | Notes |
|---|---|---|
| 4.1 | June 8, 2026 | Added dual-driver support: `device_id_alt` NVS key, boot-time and live driver selection via GPIO 10, alt-ID serial provisioning. |
| 4.0 | April 16, 2026 | Rewritten to match the current embedded firmware, storage format, pin map, and Cloudflare/MotherDuck pipeline. |
