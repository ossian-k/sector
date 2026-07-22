# Sector

Sector logs GPS and motion data from a group of cars, encrypts it on the device, and syncs it to the cloud, where it gets turned into corner-by-corner comparisons and leaderboards and shown on a map-based web app.

It started as a way for a few of us to settle who's actually quicker on a road trip. I built it end to end: the carrier PCB, the ESP32 firmware, the Cloudflare backend and the front-end.

## What it does

- Logs GPS at 10 Hz (u-blox M10050) alongside a 50 Hz IMU (BMI160), with per-second summaries.
- Works out the usual numbers per day: 0–60, 0–100, quarter-mile, top speed, distance and speed-band timing.
- Encrypts every hourly log file with AES-128-GCM and uploads it on the next boot.
- Compares the same corner across different cars even though everyone drives the route slightly differently, by matching on position and timing in DuckDB rather than on fixed corner numbers.

## How it fits together

```mermaid
flowchart LR
  A["ESP32-C3 logger<br/>GPS 10 Hz · IMU 50 Hz<br/>AES-128-GCM"] -->|"1 challenge / signed session"| B["Cloudflare Worker"]
  A -->|"2 presigned PUT"| C[("R2<br/>raw uploads")]
  A -->|"3 commit"| B
  B --> D["Queue<br/>upload-ingest"]
  D --> E["Consumer<br/>decrypt · parse"]
  E --> F[("D1<br/>operational store")]
  F -->|"debounced sync"| G[("MotherDuck<br/>DuckDB")]
  G --> H["Web app<br/>Cloudflare Pages · MapLibre GL"]
```

The short version: on boot a device asks the Worker for a one-time challenge, signs a session with an HMAC derived from its AES key, and uploads its closed log files straight to R2 using presigned URLs. Committing the session drops a job on a queue. The consumer looks up that device's key in D1, decrypts and parses the files, and writes them into D1. A debounced sync then pushes D1 into MotherDuck and rebuilds the tables the web app reads from.

The keys never leave the device or the server, and decryption happens server-side in the consumer rather than anywhere a browser can reach.

## Stack

| Layer | What I used |
|---|---|
| Hardware | Custom carrier PCB (EasyEDA Pro, JLCPCB 2-layer), ESP32-C3 Super Mini |
| Sensors | u-blox M10050 GPS (RushFPV GNSS Pro), Bosch BMI160 IMU |
| Firmware | C++ / Arduino, PlatformIO, AES-128-GCM, NVS provisioning |
| Ingest | Cloudflare Workers, R2, Queues, D1 |
| Analytics | MotherDuck (cloud DuckDB), DuckDB macros |
| Web app | Cloudflare Pages, MapLibre GL JS, OpenFreeMap tiles, vanilla JS (no build step) |

## Hardware

| Component | Part |
|---|---|
| MCU | ESP32-C3 Super Mini |
| GPS | RushFPV GNSS Pro (u-blox M10050) |
| IMU | Bosch BMI160 |
| Display | 128×64 I²C OLED (SSD1306/SSD1315 class) |
| Storage | MicroSD via SPI |

### Pin assignments

| Signal | GPIO |
|---|---|
| GPS RX | 20 |
| GPS TX | 21 |
| I²C SDA | 0 |
| I²C SCL | 1 |
| SD CS | 7 |
| SD CLK | 4 |
| SD MOSI | 6 |
| SD MISO | 5 |
| Power monitor | 3 |
| Status LED (onboard RGB) | 8 |

## Firmware

The device logs to SD in encrypted hourly files, keeps a running set of daily metrics, and syncs on boot over a phone hotspot. A few things worth knowing:

- Encrypted hourly logs are named `YYYY-MM-DD-HH.logenc`; daily metrics are `YYYY-MM-DD.metrics`.
- Sync is boot-time only, using `session → signed PUT → commit`.
- The OLED shows status, and there's a power-loss-safe shutdown path so a yanked ignition doesn't corrupt the current file.
- Provisioning is done over Serial on first boot, or up front via NVS.

### Build and flash

Built with [PlatformIO](https://platformio.org/). The binary is the same for every car — only the NVS partition changes.

```bash
pio run --target upload                # default
pio run -e <car-env> --target upload   # a specific car
```

### Provisioning

1. Copy the local environment file (and never commit it):

   ```bash
   cp platformio.local.ini.example platformio.local.ini
   ```

2. Fill in the sync URL, WiFi credentials and AES key in `provisioning/nvs_<car>.csv`, replacing every `CHANGE_ME`:

   ```csv
   key,type,encoding,value
   sector,namespace,,
   device_id,data,string,my-car
   sync_base_url,data,string,https://sector.<your-subdomain>.workers.dev
   wifi_ssid_0,data,string,MyPhoneHotspot
   wifi_pass_0,data,string,CHANGE_ME
   wifi_ssid_1,data,string,HomeWifi
   wifi_pass_1,data,string,CHANGE_ME
   aes_key,data,string,CHANGE_ME
   ```

   At boot the firmware scans once and only tries stored SSIDs that are currently visible, in the order listed.

3. Generate the NVS binaries and flash:

   ```bash
   ~/.platformio/penv/Scripts/pip install esp-idf-nvs-partition-gen
   ~/.platformio/penv/Scripts/python provisioning/generate_nvs.py
   pio run -e <car-env> --target upload
   ```

### Sync URL

The Worker base URL isn't compiled into the firmware — it lives in NVS as `sync_base_url`, next to `device_id` and the WiFi credentials, so it can change per device without reflashing. Set it either way:

- **Interactively** — on a boot where NVS has no `sync_base_url`, the device prompts for it over serial. If the device is otherwise provisioned (device ID and WiFi already set), that prompt waits ~30s and then continues with sync disabled, so a car with no console attached still boots and logs rather than hanging.
- **Bulk** — add the `sync_base_url` row to each car's `provisioning/nvs_<car>.csv` before running `generate_nvs.py` (see [`provisioning/nvs_example.csv`](provisioning/nvs_example.csv)).

### Boot sequence

1. Load device credentials from NVS (first boot, or missing `sync_base_url`, prompts over serial here — see above).
2. Initialise the power monitor, SD card, per-device directories, IMU and OLED.
3. Connect to WiFi.
4. Find closed `.logenc` and `.metrics` files (with a legacy `/logs` fallback).
5. Run the `session → PUT → commit` upload flow.
6. Disconnect WiFi.
7. Initialise GPS and wait for a fix.
8. Start logging at 10 Hz.

## Backend

### Deploy

From [`src/worker`](src/worker):

```bash
# One-off resource creation
wrangler r2 bucket create sector-raw-uploads
wrangler queues create sector-upload-ingest
wrangler d1 migrations apply sector-prod-db

# Secrets
wrangler secret put R2_ACCOUNT_ID
wrangler secret put R2_ACCESS_KEY_ID
wrangler secret put R2_SECRET_ACCESS_KEY
wrangler secret put MOTHERDUCK_DATABASE
wrangler secret put MOTHERDUCK_TOKEN
wrangler secret put QUERY_PASSWORD

# Read-only token for /query — see "Read-only analytics access" below
wrangler secret put MOTHERDUCK_QUERY_TOKEN

wrangler deploy
```

#### Read-only analytics access

`/query` executes caller-supplied SQL, so it never uses the read/write token
that the ingest path uses. Instead:

1. Create a MotherDuck **service account**. It gets its own database (`my_db`)
   and cannot see the production database at all.
2. **Share** the production database with that service account, with automatic
   updates enabled, and attach it once as `sector_share`:
   ```sql
   ATTACH 'md:_share/<db>/<share-uuid>';
   ```
   The attachment persists, so the Worker never re-attaches.
3. Store the service account's token as `MOTHERDUCK_QUERY_TOKEN`.

MotherDuck attaches shares in read-only mode, so writes are refused by the
engine rather than by inspecting the SQL text:

```
Cannot execute statement of type "DELETE" on database "sector_share"
which is attached in read-only mode!
```

Two consequences worth knowing:

- The share auto-updates roughly once a minute, and each request issues
  `REFRESH DATABASE` because a new session does not otherwise observe the
  newest snapshot.
- Queries can still read external URLs via `read_csv('https://…')`. MotherDuck
  offers no way to disable that per account. The request originates from
  MotherDuck's compute, and any caller able to reach `/query` already holds
  `QUERY_PASSWORD`, so this is accepted rather than mitigated.

Then add one AES key row per device to D1 `device_keys` — without it the consumer can't decrypt that device's uploads.

### Web app (Cloudflare Pages)

The dashboard in [`src/web`](src/web) is deployed to Cloudflare Pages
separately from the Worker. It calls `/query` on its own origin rather than a
hardcoded Worker URL, so the real Worker domain never ships to the browser.
The proxy is a Pages Function, [`src/web/functions/query.js`](src/web/functions/query.js),
which forwards the request to the Worker over a **Service binding** — the call
stays inside Cloudflare's network, and no Worker URL appears anywhere. (A
`_redirects` rewrite can't be used: Pages only proxies `GET` through `_redirects`
and answers `405` to the app's `POST /query`.)

The `SYNC_WORKER` binding is declared in [`src/web/wrangler.toml`](src/web/wrangler.toml)
(`[[services]]` → the `sector` Worker), so both `wrangler pages deploy` and
`wrangler pages dev` pick it up — no dashboard step needed.

For local dev, run the Worker alongside the Pages site (the binding resolves to
the locally running Worker):

```bash
# terminal 1 — the Worker
cd src/worker && wrangler dev
# terminal 2 — the Pages site (reads the binding from src/web/wrangler.toml)
cd src/web && wrangler pages dev
```

### Bindings

From [`src/worker/wrangler.toml`](src/worker/wrangler.toml): D1 as `DB`, R2 as `RAW_UPLOADS`, queue producer as `UPLOAD_INGEST_QUEUE`, consumer `sector-upload-ingest`.

### Endpoints

| Method | Path | Body | Auth |
|---|---|---|---|
| POST | `/sync/challenge` | `{device_id}` | none; returns a one-time challenge |
| POST | `/sync/session` | manifest of closed `.logenc` / `.metrics` files | HMAC derived from the device AES key |
| PUT | presigned R2 URL | raw file bytes | query-string signature |
| POST | `/sync/commit` | uploaded files + `commit_token` | commit token tied to the session |
| POST | `/metrics` | single metrics CSV line | legacy; no longer used by firmware |
| POST | `/query` | SQL string (`text/plain`) | `X-Query-Password` |

Presigned upload URLs expire 15 minutes after they're issued, and `/sync/commit` checks each uploaded object exists and is the expected size before it queues ingest.

## Data format

Each decrypted log record is a 17-field CSV row:

```text
seq,timestamp,latitude,longitude,altitude_m,speed_mph,heading_deg,
satellites,hdop,max_g_force,max_lateral_g,rms_vibration,avg_g_force,
gps_valid,avg_x,avg_y,avg_z
```

Storage layout (device `car1` as an example):

```text
car1/log/2026-03-31-14-b00000042.logenc
car1/metrics/2026-03-31.metrics
car1/upload_manifest.jsonl
```

The R2 object key mirrors that path without the leading slash.

One caveat: only *closed* hourly files are synced (on boot or catch-up). The current-hour `.logenc` isn't safe to upload until it's been closed by rollover or a reboot.

## Still to do

- **Sync while logging.** The C3 is single-core, so it can't do a TLS upload without dropping samples from the 10 Hz loop. The fix is a dual-core ESP32-S3: keep logging on one core and handle uploads on the other.
- **A natural-language query layer** over the MotherDuck data. Idea stage.

## Dependencies

- `DFRobot/DFRobot_BMI160`
- `olikraus/U8g2`

## Licence

MIT
