# Sector

Sector logs GPS and motion data from a group of cars, encrypts it on the device, and syncs it to the cloud. The web app draws the result on a map, with corner-by-corner comparisons and leaderboards.

It started as a way for a few of us to settle who's actually quicker on a road trip. I built it end to end: the carrier PCB, the ESP32 firmware, the Cloudflare backend and the front-end.

## What it does

- Logs GPS at 10 Hz (u-blox M10050) alongside a 50 Hz IMU (BMI160), with per-second summaries.
- Works out the usual numbers per day: 0–60, 0–100, quarter-mile, top speed, distance and speed-band timing.
- Encrypts every hourly log file with AES-128-GCM and uploads it on the next boot.
- Compares the same corner across different cars even though everyone drives the route slightly differently. DuckDB matches corners on position and timing, so nothing depends on fixed corner numbers.

## How it fits together

```mermaid
flowchart LR
  A["ESP32-C3 logger<br/>GPS 10 Hz, IMU 50 Hz<br/>AES-128-GCM"] -->|"1 challenge / signed session"| B["Cloudflare Worker"]
  A -->|"2 presigned PUT"| C[("R2<br/>raw uploads")]
  A -->|"3 commit"| B
  A -.->|"ESP-NOW relay<br/>(closed files, while driving)"| Z["Gateway node<br/>always-on WiFi"]
  Z -->|"session / PUT / commit,<br/>attributed to the car"| B
  B -->|"4 enqueue"| D["Queue<br/>upload-ingest"]
  D --> E["Consumer<br/>decrypt, parse"]
  C -->|"5 fetch object"| E
  E -->|"6 parsed rows"| F[("D1<br/>operational store")]
  F -.->|"device AES key"| E
  F -->|"debounced sync"| G[("MotherDuck<br/>DuckDB")]
  H["Web app<br/>Cloudflare Pages, MapLibre GL"] -->|"POST /query"| B
  B -->|"read-only share"| G
```

On boot a device asks the Worker for a one-time challenge, signs a session with an HMAC derived from its AES key, and uploads its closed log files straight to R2 using presigned URLs. Committing the session drops a job on a queue. The consumer looks up that device's key in D1, decrypts and parses the files, and writes them into D1. A debounced sync then pushes D1 into MotherDuck and rebuilds the tables the web app reads from.

Cars also relay their closed files continuously over ESP-NOW to a fifth, always-on gateway node, which uploads on their behalf over its own WiFi — useful when a car's own hotspot has poor coverage mid-drive. Gateway uploads go through the same challenge/session/commit flow, explicitly attributed to the source car rather than the gateway, and are authorized per car/gateway pair (deny-by-default).

The keys never leave the device or the server. Decryption happens server-side in the consumer, where no browser can reach it.

## Stack

| Layer | What I used |
|---|---|
| Hardware | Custom carrier PCB (EasyEDA Pro, JLCPCB 2-layer), ESP32-C3 Super Mini |
| Sensors | u-blox M10050 GPS (RushFPV GNSS Pro), Bosch BMI160 IMU |
| Firmware | C++ / Arduino, PlatformIO, AES-128-GCM, NVS provisioning, ESP-NOW relay |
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
| SD CS | 0 |
| SD CLK | 3 |
| SD MOSI | 1 |
| SD MISO | 4 |
| Power monitor | 5 |
| I²C SDA | 6 |
| I²C SCL | 7 |
| Status LED (onboard RGB) | 8 |
| Display switch | 10 |

## Firmware

The device logs to SD in encrypted hourly files and syncs them to the cloud on boot over a phone hotspot, plus continuously while driving via the ESP-NOW gateway relay.

- Encrypted hourly logs are named `YYYY-MM-DD-HH-v3.logenc`. Trip metrics are no longer written on-device — they're derived server-side from the ingested GPS/IMU rows.
- Closed files sync to the cloud two ways: over the car's own WiFi hotspot at boot (`session → signed PUT → commit`), and continuously while driving via a fleet-wide ESP-NOW relay to an always-on gateway node, which uploads on the car's behalf over its own WiFi.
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

- **Interactively.** On a boot where NVS has no `sync_base_url`, the device prompts for it over serial. If the device is otherwise provisioned (device ID and WiFi already set), that prompt waits ~30s and then continues with sync disabled, so a car with no console attached still boots and logs.
- **Bulk.** Add the `sync_base_url` row to each car's `provisioning/nvs_<car>.csv` before running `generate_nvs.py` (see [`provisioning/nvs_example.csv`](provisioning/nvs_example.csv)).

### Boot sequence

1. Load device credentials from NVS (first boot, or missing `sync_base_url`, prompts over serial here — see above).
2. Initialise the power monitor, SD card, per-device directories and OLED; recover any file left open by an unclean shutdown.
3. Initialise the IMU.
4. Connect to WiFi, find closed `.logenc` files (with a legacy `/logs` fallback), run the `session → PUT → commit` upload flow, then disconnect.
5. Bring up the ESP-NOW relay so files can keep syncing to the gateway while driving.
6. Initialise GPS and wait for a fix.
7. Start logging at 10 Hz.

## Backend

### Deploy

From [`src/worker`](src/worker):

```bash
# One-off resource creation
wrangler r2 bucket create sector-raw-uploads
wrangler queues create sector-upload-ingest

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

[`src/worker/d1/schema.sql`](src/worker/d1/schema.sql) is the single source of
truth for the D1 schema — there is no migrations tooling. On a schema change,
apply only the delta by hand through the Cloudflare dashboard D1 console for
`sector-prod-db` (verify each statement there before moving on), then update
`schema.sql` to describe the new end state. Do this before deploying a Worker
revision that depends on it. Running the whole file is only safe against a
genuinely fresh database (`wrangler d1 execute sector-prod-db --local --file
src/worker/d1/schema.sql` for a local dry run) — see the workflow notes at the
top of that file.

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

MotherDuck attaches shares in read-only mode, so the engine refuses writes. No
inspection of the SQL text is involved:

```
Cannot execute statement of type "DELETE" on database "sector_share"
which is attached in read-only mode!
```

Two consequences:

- The share auto-updates roughly once a minute, and each request issues
  `REFRESH DATABASE` because a new session does not otherwise observe the
  newest snapshot.
- Queries can still read external URLs via `read_csv('https://…')`. MotherDuck
  offers no way to disable that per account. The request originates from
  MotherDuck's compute, and any caller able to reach `/query` already holds
  `QUERY_PASSWORD`, so this is accepted, not mitigated.

Then add one AES key row per device to D1 `device_keys` — without it the consumer can't decrypt that device's uploads. Set `role='gateway'` explicitly for the gateway; cars use the default `role='car'`.

Gateway relay is deny-by-default. Authorize each gateway/car pair after both
keys have been provisioned:

```bash
wrangler d1 execute sector-prod-db --remote --command \
  "INSERT OR IGNORE INTO gateway_sources(gateway_device_id, source_device_id) VALUES ('gateway-1', 'car-1')"
```

Repeat that command for each car assigned to the gateway. A gateway upload must
send the same car ID in both `source_device_id` and `content_key_device_id`;
the Worker rejects missing, mismatched, or unassigned attribution. Gateway and
direct-car delivery intentionally produce separate R2 objects and PUTs; matching
`(source_device_id, file_id)` content is deduplicated when records enter D1.

### Web app (Cloudflare Pages)

The dashboard in [`src/web`](src/web) is deployed to Cloudflare Pages
separately from the Worker. It calls `/query` on its own origin, so the real
Worker domain never ships to the browser.
The proxy is a Pages Function, [`src/web/functions/query.js`](src/web/functions/query.js),
which forwards the request to the Worker over a **Service binding**, so the call
stays inside Cloudflare's network and no Worker URL appears anywhere. (A
`_redirects` rewrite can't be used: Pages only proxies `GET` through `_redirects`
and answers `405` to the app's `POST /query`.)

The `SYNC_WORKER` binding is declared in [`src/web/wrangler.toml`](src/web/wrangler.toml)
(`[[services]]` → the `sector` Worker), so both `wrangler pages deploy` and
`wrangler pages dev` pick it up. No dashboard step needed.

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
| POST | `/sync/session` | manifest of closed `.logenc` files | HMAC derived from the device AES key |
| PUT | presigned R2 URL | raw file bytes | query-string signature |
| POST | `/sync/commit` | uploaded files + `commit_token` | commit token tied to the session |
| POST | `/query` | SQL string (`text/plain`) | `X-Query-Password` |

Presigned upload URLs expire 15 minutes after they're issued, and `/sync/commit` checks each uploaded object exists and is the expected size before it queues ingest.

## Data format

Each decrypted log record is a fixed-width 56-byte packed binary row (record
v3), not CSV text:

```text
version, seq, timestamp,
latitude, longitude, altitude_m, speed_mph, heading_deg, satellites, hdop, gps_valid,
max_g_force, rms_vibration, avg_x, avg_y, avg_z, gyro_x, gyro_y, gyro_z,
peak_jerk_x, peak_jerk_y, peak_jerk_z, accel_path
```

Storage layout (device `car1` as an example):

```text
car1/log/2026-03-31-14-b00000042-v3.logenc
```

The R2 object key nests that path under the file's content-identity hash
(`<device_id>/closed-v3/<file_id>/...`), so a car-direct upload and a
gateway-relayed upload of the same bytes land at different keys rather than
overwriting each other.

Only *closed* hourly files are synced (on boot or catch-up). The current-hour `.logenc` isn't safe to upload until it's been closed by rollover or a reboot.

## Still to do

- **A natural-language query layer** over the MotherDuck data. Idea stage.

## Dependencies

- `DFRobot/DFRobot_BMI160`
- `olikraus/U8g2`

## Licence

MIT
