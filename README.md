# Sector — GPS Data Logger

A vehicle data logger built on the ESP32-C3 Super Mini. Records GPS position and speed at 10 Hz alongside IMU data from a BMI160 accelerometer, stores everything to SD card, and syncs to a Cloudflare Worker endpoint over a phone hotspot on boot.

## Features

- **10 Hz GPS logging** via u-blox NEO-M8N (latitude, longitude, altitude, speed, heading, fix quality)
- **50 Hz IMU sampling** via BMI160 (peak G, braking G, lateral G)
- **Performance metrics** tracked per day: 0–60, 0–100, quarter-mile trap speed, top speed, distance, speed band histograms
- **SD card storage** — AES-128-GCM encrypted CSV logs named `YYYY-MM-DD.log`, daily metrics in `YYYY-MM-DD.metrics`
- **Auto-sync on boot** — connects to a configured WiFi hotspot, batch-uploads unsynced files to a Cloudflare Worker, then keeps the radio active for background sync during the main loop
- **Background sync** — non-blocking state machine continuously uploads today's log to the cloud whenever the hotspot is in range, without interrupting logging
- **128×64 OLED display** showing fix status, speed, distance, satellite count, and sync state
- **Power-loss safe** — interrupt-driven shutdown saves metrics before power is cut
- **First-boot provisioning** via Serial — set device ID, WiFi SSID, and password (stored in NVS)

## Hardware

| Component | Part |
|---|---|
| MCU | ESP32-C3 Super Mini |
| GPS | u-blox NEO-M8N |
| IMU | Bosch BMI160 |
| Display | 128×64 I2C OLED (SSD1306) |
| Storage | MicroSD via SPI |

### Pin Assignments

| Signal | GPIO |
|---|---|
| GPS RX (← NEO-M8N TX) | 20 |
| GPS TX (→ NEO-M8N RX) | 21 |
| I2C SDA (BMI160 + OLED) | 0 |
| I2C SCL (BMI160 + OLED) | 1 |
| SD CS | 7 |
| SD CLK | 4 |
| SD MOSI | 6 |
| SD MISO | 5 |
| Power monitor (ADC) | 3 |
| LED (active LOW) | 8 |

## Getting Started

### Build & Flash

This project uses [PlatformIO](https://platformio.org/).

```bash
pio run --target upload
```

For a specific car environment (see [Provisioning](#provisioning) below):

```bash
pio run -e o --target upload
```

### Provisioning

Devices can be pre-provisioned before deployment so they connect to the right WiFi hotspot without any first-boot serial setup.

#### 1. Create your local environment file

Per-car PlatformIO environments are kept out of version control. Copy the example file and it will be picked up automatically:

```bash
cp platformio.local.ini.example platformio.local.ini
```

Edit `platformio.local.ini` to use the real car names. **Never commit this file.**

#### 2. Fill in WiFi credentials and AES key

Edit the relevant `provisioning/nvs_<car>.csv` file for each car (filenames are personal and gitignored). Replace `CHANGE_ME` with the actual WiFi SSID, password, and a 32-character hex AES key:

```csv
key,type,encoding,value
sector,namespace,,
device_id,data,string,my-car
wifi_ssid,data,string,MyPhoneHotspot
wifi_pass,data,string,mysecretpassword
aes_key,data,string,0123456789abcdef0123456789abcdef
```

#### 3. Install the NVS generation tool

The script uses `esp-idf-nvs-partition-gen`, which must be installed into PlatformIO's bundled Python environment (not system Python):

```bat
~\.platformio\penv\Scripts\pip install esp-idf-nvs-partition-gen
```

#### 4. Generate NVS binaries

Run the script using PlatformIO's Python:

```bat
~\.platformio\penv\Scripts\python provisioning/generate_nvs.py
```

This discovers all `nvs_*.csv` files automatically and produces a matching `nvs_<car>.bin` for each one.

#### 5. Flash firmware + NVS for a specific car

```bash
pio run -e o --target upload
```

The firmware binary is **identical for all cars** — only the NVS partition (flashed to `0x9000`) differs. The NVS partition contains the `device_id`, WiFi SSID, and password for that car.

> **Note:** `provisioning/nvs_*.csv` and `provisioning/*.bin` are in `.gitignore` to avoid committing credentials.

### First-Boot Provisioning

On first boot (or if NVS is blank), the device prompts over USB Serial at 115200 baud:

```
Device ID (e.g. my-car): my-gt86
WiFi SSID (phone hotspot name): MyPhone
WiFi Password: ********
```

Credentials are saved to NVS and persist across reboots.

### Sync Endpoint

Update `config.h` with your Cloudflare Worker URLs before flashing:

```c
#define SYNC_ENDPOINT    "https://your-worker.workers.dev/sync"
#define METRICS_ENDPOINT "https://your-worker.workers.dev/metrics"
```

## Cloud Backend

The Worker stores raw data in Cloudflare D1 (SQLite). A scheduled Worker handler syncs D1 → MotherDuck every 5 minutes for Grafana dashboards and leaderboard queries.

### Deploy

```bash
cd src/worker

# 1. Apply D1 schema and sync state migrations
wrangler d1 migrations apply sector-prod-db

# 2. Run migrations/001_motherduck_schema.sql once in the MotherDuck web UI
#    app.motherduck.com → Query editor

# 3. Set secrets
wrangler secret put API_KEY                      # optional: protects ingest endpoints
wrangler secret put MOTHERDUCK_CONNECTION_STRING # Settings → Connections → Postgres endpoint
wrangler secret put QUERY_PASSWORD               # shared password for web app /query access

# 4. Deploy
wrangler deploy
```

Paste the deployed Worker URL into `config.h` as above.

### Endpoints

| Method | Path | Params | Body | Auth header |
|--------|------|--------|------|-------------|
| POST | `/sync` | `device_id` | Newline-delimited CSV, 17 fields per line | `X-API-Key` |
| POST | `/metrics` | `device_id`, `date` (YYYY-MM-DD) | Single CSV line, 17 fields | `X-API-Key` |
| POST | `/query` | — | SQL string (`text/plain`) | `X-Query-Password` |

Read-only mode is enforced at the MotherDuck session level via `SET motherduck_readonly = true` — no separate read-only token required.

### D1 → MotherDuck sync

The scheduled handler runs every 5 minutes, reading rows from D1 where `id > last_synced_id` and inserting them into MotherDuck. Sync state is stored in a D1 `sync_state` table so each run resumes where the last left off. The sync is idempotent — re-running it never duplicates data.

**Boot sync catch-up:** when a device reconnects after extended offline time it may dump a full day of data (~216,000 rows per car). The loop-until-caught-up logic keeps fetching and inserting in batches across consecutive 5-minute runs until D1 is drained. A 25-second elapsed time guard stops each run cleanly before the Worker CPU limit; no data is lost.

## Log Format

Each line in a `.log` file is a CSV record (17 fields):

```
seq, timestamp, latitude, longitude, altitude_m, speed_mph, heading_deg,
satellites, hdop, max_g_force, max_lateral_g, rms_vibration, avg_g_force,
gps_valid, avg_x, avg_y, avg_z
```

`hdop` is the horizontal dilution of precision (`-1` if the GPS module did not report a valid value). `gps_valid` is `1` when a fix with ≥ 4 satellites is held, `0` otherwise.

## Boot Sequence

1. Load device credentials from NVS (provision if missing)
2. Init power monitor
3. Init SD card and `/logs` directory
4. Init BMI160 over I2C
5. Init OLED display
6. Connect to WiFi → sync unsynced logs and metrics → release connection (radio stays active)
7. Init background sync state machine
8. Init GPS and wait for fix (5 min timeout)
9. Sync RTC from GPS UTC time
10. Configure GPS for 10 Hz
11. Begin logging loop at 10 Hz

## Dependencies

Managed by PlatformIO:

- `mikalhart/TinyGPSPlus` — NMEA parsing
- `DFRobot/DFRobot_BMI160` — IMU driver
- `olikraus/U8g2` — OLED display
