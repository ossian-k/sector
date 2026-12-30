# Sector

Sector logs GPS and motion data from a group of cars, encrypts it on the device, and syncs it to the cloud. The web app draws the result on a map, with corner-by-corner comparisons and leaderboards.

It started as a way for a few of us to settle who's actually quicker on a road trip. I built it end to end: the carrier PCB, the ESP32 firmware, the Cloudflare backend and the front-end.

## What it does

- Logs GPS at 10 Hz alongside a 50 Hz IMU.
- Works out the usual numbers per day: 0–60, 0–100, quarter-mile, top speed, distance and speed-band timing.
- Encrypts every log file on the device and uploads it on the next boot.
- Compares the same corner across different cars even though everyone drives the route slightly differently. DuckDB matches corners on position and timing, so nothing depends on fixed corner numbers.

## How it fits together

```mermaid
flowchart LR
  A["ESP32-C3 logger<br/>GPS 10 Hz, IMU 50 Hz<br/>AES-128-CTR + HMAC"] -->|"1 challenge / signed session"| B["Cloudflare Worker"]
  A -->|"2 presigned PUT"| C[("R2<br/>raw uploads")]
  A -->|"3 commit"| B
  B -->|"4 enqueue"| D["Queue<br/>upload-ingest"]
  D --> E["Consumer<br/>decrypt, parse"]
  C -->|"5 fetch object"| E
  E -->|"6 parsed rows"| F[("D1<br/>operational store")]
  F -.->|"device AES key"| E
  F -->|"debounced sync"| G[("MotherDuck<br/>DuckDB")]
  H["Web app<br/>Cloudflare Pages, MapLibre GL"] -->|"POST /query"| B
  B -->|"read-only share"| G
```

On boot, a car signs in to the Worker and uploads its closed log files straight to R2. A queue consumer decrypts and parses them into D1, and a debounced sync pushes D1 into MotherDuck and rebuilds the tables the web app reads. Decryption only ever happens server-side, so no browser sees a key.

Cars upload only at boot; the radio is off while logging.

| Layer | What I used |
|---|---|
| Hardware | Custom carrier PCB (EasyEDA Pro, JLCPCB 2-layer), ESP32-C3 Super Mini |
| Sensors | u-blox M10050 GPS (RushFPV GNSS Pro), Bosch BMI160 IMU |
| Firmware | C++ / Arduino, PlatformIO |
| Ingest | Cloudflare Workers, R2, Queues, D1 |
| Analytics | MotherDuck (cloud DuckDB), DuckDB macros |
| Web app | Cloudflare Pages, MapLibre GL JS, OpenFreeMap tiles, vanilla JS (no build step) |

## Getting started

You'll need [PlatformIO](https://platformio.org/) for the firmware, and [Node.js](https://nodejs.org/) 22.19 or newer for the cloud side. `npm install` brings in [Wrangler](https://developers.cloudflare.com/workers/wrangler/), Cloudflare's CLI. The tests need no hardware and no cloud account.

**Firmware**, from the repo root:

```bash
pio test -e native            # tests, on your own machine
pio run -e gps_runtime_full   # compile for the ESP32-C3
```

**Worker and web app**:

```bash
cd src/worker
npm install
npm test
npx wrangler dev                            # run the Worker locally

# in a second terminal
cd src/web
npx --prefix ../worker wrangler pages dev   # serve the web app against that local Worker
```

The page loads without credentials, but real data needs a MotherDuck token. That and standing up your own backend are covered in [Deployment](wiki/Deployment.md).

### Flashing a car

The firmware is the same for every car. The car's identity, WiFi networks, Worker URL and AES key live in a separate NVS partition.

1. Copy the two templates. Both copies are gitignored; never commit them.

   ```bash
   cp platformio.local.ini.example platformio.local.ini
   cp provisioning/nvs_example.csv provisioning/nvs_car1.csv
   ```

2. Fill in `provisioning/nvs_car1.csv`. The name after `nvs_` must match the `[env:car1]` name in `platformio.local.ini`, and `aes_key` must match that device's key in D1.

3. Generate the NVS image and flash it with the firmware:

   ```bash
   ~/.platformio/penv/Scripts/pip install esp-idf-nvs-partition-gen
   ~/.platformio/penv/Scripts/python provisioning/generate_nvs.py
   FLASH_NVS=1 pio run -e car1 --target upload
   ```

   On macOS and Linux, use `penv/bin` instead of `penv/Scripts`.

After that, update firmware with plain `pio run -e car1 --target upload`. Only set `FLASH_NVS=1` again when the provisioning data changes, because it also resets the boot counter that keeps log file names unique.

## Finding your way around

| Path | What's there |
|---|---|
| `src/embedded` | Firmware |
| `src/worker` | Worker, queue consumer, D1 schema and MotherDuck SQL |
| `src/web` | Web app |
| `test`, `stubs` | Firmware tests and the Arduino stand-ins they run against |
| `provisioning`, `tools` | NVS generation, flashing, log decryption |
| `wiki` | Reference docs |

- [Technical specification](wiki/Specification.md): pinout, boot sequence, log format, endpoints
- [Deployment](wiki/Deployment.md): Cloudflare and MotherDuck setup
- [Bill of materials](wiki/Bill_of_Materials.md) and [connection list](wiki/Connection_List.md)
- [AGENTS.md](AGENTS.md): conventions and safety rules, written for coding agents but useful to anyone

## Contributing

- Run the firmware and Worker tests that cover what you changed.
- There's no formatter or linter, so match the code around you.
- Never commit credentials, AES keys, real device names or absolute paths from your machine. Use placeholders like `example-car`.

## Still to do

- **Uploading while driving**, over ordinary WiFi to a router in one car. Planned, not built.
- **A natural-language query layer** over the MotherDuck data. Idea stage.

## Licence

[MIT](LICENSE)
