# Sector - GPS Data Logger

A vehicle data logger built on the ESP32-C3 Super Mini. It records GPS position and speed at 10 Hz alongside IMU data from a BMI160 accelerometer, stores encrypted hourly files on SD card, and bulk-uploads those files to Cloudflare over a phone hotspot on boot.

## Features

- 10 Hz GPS logging via RushFPV GNSS Pro (u-blox M10050)
- 50 Hz IMU sampling via BMI160 with per-second summaries
- Daily performance metrics: 0-60, 0-100, quarter-mile, top speed, distance, speed-band timing
- AES-128-GCM encrypted hourly log files named `YYYY-MM-DD-HH.logenc`
- Daily metrics files named `YYYY-MM-DD.metrics`
- Boot-time bulk sync using `session -> signed PUT -> commit`
- Per-device SD layout: `/<device-id>/log`, `/<device-id>/metrics`, `/<device-id>/upload_manifest.jsonl`
- OLED status display
- Power-loss-safe shutdown path
- First-boot provisioning via Serial, or pre-provisioning via NVS

## Hardware

| Component | Part |
|---|---|
| MCU | ESP32-C3 Super Mini |
| GPS | RushFPV GNSS Pro (u-blox M10050) |
| IMU | Bosch BMI160 |
| Display | 128x64 I2C OLED (SSD1306/SSD1315 class) |
| Storage | MicroSD via SPI |

## Pin Assignments

| Signal | GPIO |
|---|---|
| GPS RX | 20 |
| GPS TX | 21 |
| I2C SDA | 0 |
| I2C SCL | 1 |
| SD CS | 7 |
| SD CLK | 4 |
| SD MOSI | 6 |
| SD MISO | 5 |
| Power monitor | 3 |
| Status LED (onboard RGB) | 8 |

## Build & Flash

This project uses [PlatformIO](https://platformio.org/).

```bash
pio run --target upload
```

For a specific car environment:

```bash
pio run -e o --target upload
```

## Provisioning

### 1. Create your local environment file

```bash
cp platformio.local.ini.example platformio.local.ini
```

Edit `platformio.local.ini` to use the real car names. Never commit this file.

### 2. Fill in WiFi credentials and AES key

Edit the relevant `provisioning/nvs_<car>.csv` file and replace `CHANGE_ME` with the actual values:

```csv
key,type,encoding,value
sector,namespace,,
device_id,data,string,my-car
wifi_ssid_0,data,string,MyPhoneHotspot
wifi_pass_0,data,string,mysecretpassword
wifi_ssid_1,data,string,HomeWifi
wifi_pass_1,data,string,myhomewifipassword
aes_key,data,string,0123456789abcdef0123456789abcdef
```

The firmware scans once at boot and only attempts stored SSIDs that are currently visible, in the order listed in the CSV.

### 3. Install the NVS generation tool

```bat
~\.platformio\penv\Scripts\pip install esp-idf-nvs-partition-gen
```

### 4. Generate NVS binaries

```bat
~\.platformio\penv\Scripts\python provisioning/generate_nvs.py
```

### 5. Flash firmware + NVS

```bash
pio run -e o --target upload
```

The firmware binary is identical for all cars. Only the NVS partition differs.

## Firmware Sync Configuration

Set the deployed Worker URLs in [`src/embedded/config.h`](src/embedded/config.h):

```c
#define SYNC_SESSION_ENDPOINT "https://your-worker.workers.dev/sync/session"
#define SYNC_COMMIT_ENDPOINT  "https://your-worker.workers.dev/sync/commit"
```

## Cloud Architecture

The current hot path is:

```text
ESP32 -> /sync/challenge -> signed /sync/session -> direct presigned PUT to R2 -> /sync/commit (with commit_token) -> Queue consumer
```

The queue consumer decrypts uploaded `.logenc` objects server-side using the per-device AES key stored in D1 `device_keys`, parses them, and writes the operational copy into D1. Session commit then triggers a debounced queue-driven sync wave that pushes D1 into MotherDuck and rebuilds the analytical materialized tables for query workloads.

## Deploy

From [`src/worker`](src/worker):

```bash
# Create cloud resources once
wrangler r2 bucket create sector-raw-uploads
wrangler queues create sector-upload-ingest

# Apply D1 migrations
wrangler d1 migrations apply sector-prod-db

# Set Worker secrets
wrangler secret put R2_ACCOUNT_ID
wrangler secret put R2_ACCESS_KEY_ID
wrangler secret put R2_SECRET_ACCESS_KEY
wrangler secret put MOTHERDUCK_DATABASE
wrangler secret put MOTHERDUCK_TOKEN
wrangler secret put QUERY_PASSWORD

# Deploy Worker
wrangler deploy
```

Then insert one AES key row per device into D1 `device_keys`. The async consumer cannot decrypt uploaded log objects without it.

## Worker Bindings

Current bindings from [`src/worker/wrangler.toml`](src/worker/wrangler.toml):

- D1 binding: `DB`
- R2 binding: `RAW_UPLOADS`
- Queue producer binding: `UPLOAD_INGEST_QUEUE`
- Queue consumer: `sector-upload-ingest`

## Endpoints

| Method | Path | Body | Auth |
|---|---|---|---|
| POST | `/sync/challenge` | JSON `{device_id}` | none; returns one-time challenge |
| POST | `/sync/session` | JSON manifest of closed `.logenc` and `.metrics` files | HMAC headers derived from the device AES key |
| PUT | presigned R2 URL | Raw file bytes | query-string signature |
| POST | `/sync/commit` | JSON list of uploaded files plus `commit_token` from `/sync/session` | commit token tied to the authenticated session |
| POST | `/metrics` | Single metrics CSV line | legacy endpoint; no longer used by firmware |
| POST | `/query` | SQL string (`text/plain`) | `X-Query-Password` |

Signed upload URLs returned by `/sync/session` currently expire 15 minutes after issuance. The Worker also returns a short-lived `commit_token` bound to that authenticated session; `/sync/commit` uses that token and still verifies each uploaded object exists and matches the expected size before queueing ingest. The Worker no longer exposes a proxied `/upload/...` compatibility endpoint.

## Storage Format

- Hourly encrypted log files: `/<device-id>/log/YYYY-MM-DD-HH.logenc`
- Daily metrics files: `/<device-id>/metrics/YYYY-MM-DD.metrics`
- Upload manifest: `/<device-id>/upload_manifest.jsonl`

Example for device `car1`:

- `/car1/log/2026-03-31-14-b00000042.logenc`
- `/car1/metrics/2026-03-31.metrics`
- `/car1/upload_manifest.jsonl`

The R2 object key now matches that normalized local path shape without the leading slash, for example `car1/log/2026-03-31-14-b00000042.logenc`.

Each decrypted log record is a 17-field CSV row:

```text
seq,timestamp,latitude,longitude,altitude_m,speed_mph,heading_deg,
satellites,hdop,max_g_force,max_lateral_g,rms_vibration,avg_g_force,
gps_valid,avg_x,avg_y,avg_z
```

## Boot Sequence

1. Load device credentials from NVS.
2. Initialise power monitor, SD card, per-device storage directories, IMU, and OLED.
3. Connect to WiFi.
4. Scan for closed `.logenc` and `.metrics` files in the per-device directories, with legacy `/logs` fallback.
5. Run `session -> PUT -> commit` upload flow.
6. Disconnect WiFi.
7. Initialise GPS and wait for fix.
8. Begin normal 10 Hz logging.

## Current Caveat

The supported sync path is boot/catch-up sync of closed hourly files. The active current-hour `.logenc` file should not be relied on as uploadable until it has been closed by rollover or reboot.

## Dependencies

- `DFRobot/DFRobot_BMI160`
- `olikraus/U8g2`
