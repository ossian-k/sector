# Sector - Sports Car Data Logging
### Technical Specification & Implementation Guide
*ESP32-C3 + Cloud Architecture for Sports Car Road Trip Logging*

**Version 3.8 | April 2026**

---

## 1. Project Overview

This document defines the current architecture for a GPS data logger designed to track driving on a road trip. The system logs location, speed, altitude, accelerometer data, and derived performance metrics to a local SD card, then bulk-uploads closed hourly files to a cloud backend via phone hotspot tethering.

The system is designed for use in sports cars within a friend group and includes competitive leaderboard functionality allowing drivers to compare performance metrics across trips. The upload path is optimised for fast durable landing in Cloudflare R2; decrypt and parse work happens server-side after upload rather than on the ESP32.

A 0.96″ OLED display shows live telemetry (speed, satellites, G-force, trip distance) so the driver can confirm the logger is working without checking a phone.

---

## 2. Hardware Architecture

### 2.1 Component List

| Component             | Part                                      | Connection             | Approx. Cost |
|-----------------------|-------------------------------------------|------------------------|--------------|
| Microcontroller       | ESP32-C3 Super Mini                       | —                      | £2–3         |
| GPS Module            | RushFPV GNSS Pro (u-blox M10050)          | UART                   | £15–25       |
| SD Card Module        | Micro SD breakout (SPI) + 8GB card        | SPI                    | £2–4         |
| IMU                   | BMI160 (GY-BMI160 breakout)               | I2C                    | £2–3         |
| OLED Display          | 0.96″ SSD1315 128×64 I2C                  | I2C (shared bus)       | £2–3         |
| Supercapacitor        | 0.68F 5.5V                                | 5V/GND pins            | £1–2         |
| Capacitor (transient) | 100µF 16V Electrolytic                    | Parallel with supercap | <£1          |
| Capacitor (filter)    | 100nF ceramic                             | Across R2              | <£1          |
| Resistor R1           | 10kΩ                                      | Voltage divider top    | <£1          |
| Resistor R2           | 10kΩ                                      | Voltage divider bottom | <£1          |
| Power Source          | Car USB adapter (5V)                      | USB-C                  | £2–5         |

> **IMPORTANT:** The ESP32-C3 Super Mini uses the native USB Serial/JTAG interface — no CH340 or CP2102 chip. The current firmware keeps GPS on a dedicated hardware UART and uses GPIO 8 as a WS2812-class single-pixel RGB status LED data pin.

### 2.2 Pin Assignments

| Signal        | ESP32-C3 Pin | Notes                            |
|---------------|--------------|----------------------------------|
| GPS RX        | GPIO 20      | UART0 RX — connect to M10050 TX |
| GPS TX        | GPIO 21      | UART0 TX — connect to M10050 RX |
| SD CS         | GPIO 7       | SPI Chip Select                  |
| SD CLK        | GPIO 4       | SPI CLK                          |
| SD MOSI       | GPIO 6       | SPI MOSI                         |
| SD MISO       | GPIO 5       | SPI MISO                         |
| BMI160 SDA    | GPIO 0       | I2C SDA (shared with OLED)       |
| BMI160 SCL    | GPIO 1       | I2C SCL (shared with OLED)       |
| OLED SDA      | GPIO 0       | I2C SDA — addr 0x3C (shared bus) |
| OLED SCL      | GPIO 1       | I2C SCL (shared bus)             |
| Power Monitor | GPIO 3       | ADC input                        |
| Status LED    | GPIO 8       | WS2812-class RGB status LED data |

> **I2C bus sharing:** The BMI160 (address 0x68) and SSD1315 OLED (address 0x3C) share GPIO 0/1. No conflict — different addresses on the same bus.
>
> **Spare GPIOs:** GPIO 2 is currently unused. GPIO 10 is now used as the display enable switch input in firmware, so it is not spare.

### 2.3 Power Circuit

Power is supplied via the ESP32-C3 Super Mini's USB-C port from a car USB adapter. A dual-layer power loss protection approach is used. Layer 1 is a 0.68F supercapacitor on the 5V rail providing seconds of hold-up energy. Layer 2 is explicit shutdown handling: the firmware detects falling input voltage, closes the current log file, saves metrics, briefly shows a shutdown screen, then enters deep sleep.

**Supercapacitor hold-up circuit:**

```
Car USB adapter → ESP32-C3 USB-C port → 5V/GND pins
                                              |
                          0.68F 5.5V supercap + 100µF electrolytic (parallel)
                                              |
                          R1 (10kΩ) ── GPIO 3 ── R2 (10kΩ) ── GND
                                              |
                                          100nF (to GND)
```

The supercapacitor and 100µF electrolytic are soldered between the board's 5V and GND pins. The supercap provides bulk energy storage; the electrolytic handles fast current transients (SD card write spikes) that the supercap's higher ESR cannot supply instantly.

> **Backfeed note:** When USB power is removed, the supercap will briefly backfeed current through the USB cable into the dead car adapter. This is harmless — car USB adapters are designed to handle ampere-level currents and a few seconds of ~120mA backfeed will not damage them.

**Power budget:**

| Component        | Current Draw | Condition                       |
|------------------|--------------|---------------------------------|
| ESP32-C3         | ~50mA        | Active, WiFi off                |
| RushFPV GNSS Pro | ~25mA        | Actively tracking               |
| BMI160           | ~1mA         | Active 50Hz sampling            |
| SSD1315 OLED     | ~15mA        | Display active, typical content |
| SD Card          | ~100mA       | During write spike              |
| SD Card          | ~1mA         | Idle between writes             |
| Total worst case | ~191mA       | Write in progress at power loss |
| Total typical    | ~92mA        | Between writes                  |

**Voltage divider calculations:**

```
POWER_R1_KOHM = POWER_R2_KOHM = 10kΩ
POWER_DIVIDER_RATIO = R2 / (R1 + R2) = 0.5

GPIO voltage at 5.00V rail = 5.00 × 0.5 = 2.50V — below 3.3V GPIO max ✓
GPIO voltage at 4.20V rail = 4.20 × 0.5 = 2.10V — software trigger point
GPIO voltage at 3.50V rail = 3.50 × 0.5 = 1.75V — approx. LDO dropout

ADC raw at 2.10V (12-bit, POWER_ADC_VREF = 3.1V, POWER_ADC_MAX = 4095):
  2.10 / 3.1 × 4095 = ~2774

isPowerLost() returns true when analogRead(GPIO 3) < POWER_LOSS_THRESHOLD
POWER_LOSS_THRESHOLD is derived at compile time from POWER_LOSS_VOLTAGE,
POWER_DIVIDER_RATIO, POWER_ADC_VREF, and POWER_ADC_MAX (all in config.h).
readVoltage() uses the same constants to convert raw ADC to rail voltage.
```

**100nF filter capacitor across R2:**

```
R_parallel = (10k × 10k) / (10k + 10k) = 5.0kΩ
RC time constant = 5.0kΩ × 100nF = 0.5ms
```

Filters USB switching noise while responding to real power loss within one ADC poll interval (100ms).

**Hold-up time from supercapacitor:**

```
t = C × ΔV / I

From USB removal to trigger (5.0V → 4.2V):
  Worst case: 0.68 × (5.0 - 4.2) / 0.191 = ~2.85 seconds  (time before firmware acts)

From trigger (4.2V) to regulator dropout (~3.5V):
  Worst case: 0.68 × (4.2 - 3.5) / 0.191 = ~2.49 seconds
  Typical:    0.68 × (4.2 - 3.5) / 0.092 = ~5.17 seconds
```

**Shutdown sequence timing:**

```
1. ADC poll detects power loss (within 100ms)     0–100ms
2. displayShutdown() — I2C frame buffer send      ~20ms
3. ledOff() + esp_deep_sleep_start()              ~1ms

Total:                                            ~121ms worst case
Available hold-up from trigger:                   ~2490ms worst case
Margin:                                           ~2369ms
```

> **Note:** With 10Hz logging, `isPowerLost()` is called every 100ms. The active `.logenc` file is normally kept open and flushed at least once per second during runtime, so the shutdown path explicitly closes it before deep sleep.

### 2.4 GPS Module Notes

The RushFPV GNSS Pro based on the u-blox M10050 provides multi-constellation support with a high-speed UBX control path suitable for 10 Hz logging. The integrated antenna is sufficient for dashboard or windscreen mounting.

The M10050 outputs 3.3V logic directly compatible with ESP32-C3 GPIO. No level shifting required. The current production firmware configures the receiver at `115200` baud using the M10 `UBX-CFG-VALSET` interface, sets `CFG-RATE-MEAS` to `100 ms` for `10 Hz`, disables the legacy NMEA sentence stream on UART1, and enables `UBX-NAV-PVT` in production. `hdop` remains part of the record format, with `-1` used when no matching DOP sample is available for that record.

On boot, firmware waits up to 5 minutes for a valid fix with minimum 3 satellites. After timeout, logging begins with `gps_valid=0` in each record until a fix is subsequently acquired. During normal operation, each fresh `UBX-NAV-PVT` solution produces a new GPS sample, while IMU-backed rows continue to be logged if the accelerometer is available but GPS is stale or absent.

### 2.5 IMU Notes

The BMI160 replaces the MPU6050 from earlier revisions. Key advantages: lower power consumption, a smaller footprint, and a better long-term upgrade path than the earlier MPU6050-based design.

Configured to ±4G full scale range at 50Hz with gyro capture enabled at ±2000 dps. The current firmware does not use true BMI160 FIFO mode; instead it performs repeated direct burst reads each 100ms loop iteration to collect approximately five samples per tick. Each loop computes a per-window summary including raw averaged accel/gyro values, corrected longitudinal/lateral/vertical G, yaw rate, fused heading, roll, pitch, orientation confidence, and peak jerk. Stationary windows learn accel/gyro bias, while steady higher-speed GPS windows align yaw.

### 2.6 OLED Display Notes

The SSD1315 0.96″ 128×64 OLED display provides at-a-glance status. It shares the I2C bus with the BMI160 (address 0x3C vs 0x68). The display is updated once per second (every 10th loop iteration at 10Hz). Six display states are defined below.

**State 1 — Main screen (normal logging)**

Default screen during active logging. All four rows are always visible.

```
┌────────────────────────────┐
│ 12 SAT [3D]                │  Row 1: satellite count (large) + fix badge
│ ● REC  01:42:15            │  Row 2: recording dot + elapsed time
│ SYNC  2 done  3 left       │  Row 3: synced + pending file counts
│ 5.1V SD6.2G  54mph  38mi   │  Row 4: input voltage, SD free space, speed, distance
└────────────────────────────┘
```

- **Row 1:** Satellite count in the largest font. Fix badge shows `3D`, `2D`, or `--` (no fix).
- **Row 2:** Recording dot blinks on each SD write (appears solid at 10Hz). Elapsed time since logging started.
- **Row 3:** Sync status. During normal operation this shows uploaded vs pending closed files. During boot sync it reflects file-based progress rather than record batches.
- **Row 4:** Live 5V rail voltage (from ADC via voltage divider), SD free space, speed, and trip distance.

**State 2 — Boot sync screen**

Shown during boot step 8 when WiFi sync is in progress.

```
┌────────────────────────────┐
│ WiFi: connected            │  Connection result
│ SYNCING                    │
│ 2026-03-17.log             │  Current file
│ 2 / 5 files                │  Progress counter
└────────────────────────────┘
```

- WiFi line shows "connected" or "no hotspot found".
- File name and progress advance as each file upload completes.
- Shows "SYNC COMPLETE" briefly when all files are uploaded, then transitions to GPS fix screen.

**State 3 — Waiting for GPS fix**

Shown during boot step 10 while waiting for satellite acquisition.

```
┌────────────────────────────┐
│ WAITING FOR FIX            │
│ 3 SAT...  need 3           │  Live count ticking up
└────────────────────────────┘
```

- Satellite count updates live as satellites are found.
- Transitions to main screen when fix is acquired (min 3 satellites).
- After 5-minute timeout, transitions to State 4.

**State 4 — No fix (logging with gps_valid=0)**

Shown after GPS fix timeout. Logging continues for accelerometer data.

```
┌────────────────────────────┐
│ 0 SAT  NO FIX  ● REC       │  Still recording accel data
└────────────────────────────┘
```

- REC dot still blinks to confirm accelerometer data is being captured.
- Transitions to main screen if GPS fix is acquired later.

**State 5 — Error screen**

Shown when a critical error is detected during boot or runtime.

```
┌────────────────────────────┐
│ [ERROR]                    │  Inverted badge
│ SD CARD FAILED             │  Plain-text error message
└────────────────────────────┘
```

- Replaces LED flash patterns with readable text: `SD CARD FAILED`, `IMU ERROR`, `GPS ERROR`, `MKDIR FAILED`.
- Error message persists on screen until device is power-cycled.
- LED patterns still flash in parallel as fallback if the OLED itself has failed.

**State 6 — Shutdown screen**

Shown immediately when power loss is detected, before `saveMetrics()` and deep sleep.

```
┌────────────────────────────┐
│ [SHUTDOWN]                 │  Inverted badge
│ Power loss detected        │
│ Saving data...             │
│ V_in: 4.02V                │  Rail voltage at point of trigger
└────────────────────────────┘
```

- Displayed as soon as `isPowerLost()` returns true, before any file I/O.
- Shows the rail voltage read at the moment of trigger — useful for diagnosing marginal power supplies.
- The supercapacitor provides >2 seconds of hold-up after trigger, so the screen is visible for several seconds before deep sleep.
- Power loss is also checked during the blocking `waitForFix()` loop (State 3) via a `shouldAbort` callback polled every 100ms, so the shutdown screen is shown correctly even before a GPS fix is acquired.

---

## 3. Firmware Architecture

### 3.1 Project Structure

```
project/
├── platformio.ini          — Build config and library dependencies
└── src/
    ├── main.cpp            — Setup, main loop, boot sequence
    ├── config.h            — All constants and pin definitions
    ├── gps.cpp / .h        — UBX GPS configuration and NAV-PVT parsing
    ├── storage.cpp / .h    — SD card, file management
    ├── sync.cpp / .h       — WiFi connection, chunked batch upload
    ├── power.cpp / .h      — ADC power monitor, supercapacitor shutdown, LED signals
    ├── accel.cpp / .h      — BMI160 direct burst reads, per-second summaries
    ├── metrics.cpp / .h    — Derived metrics, performance events
    └── display.cpp / .h    — SSD1315 OLED rendering
```

### 3.2 Key config.h Values

| Constant             | Value   | Purpose                          |
|----------------------|---------|----------------------------------|
| `GPS_BAUD`           | 115200  | M10050 control-path baud rate    |
| `GPS_NAV_RATE_HZ`    | 10      | M10050 navigation update rate    |
| `GPS_RX_PIN`         | 20      | UART0 RX                         |
| `GPS_TX_PIN`         | 21      | UART0 TX                         |
| `SD_CS_PIN`          | 7       | SD card chip select              |
| `SD_CLK_PIN`         | 4       | SPI CLK                          |
| `SD_MOSI_PIN`        | 6       | SPI MOSI                         |
| `SD_MISO_PIN`        | 5       | SPI MISO                         |
| `I2C_SDA_PIN`        | 0       | Shared I2C SDA (BMI160 + OLED)   |
| `I2C_SCL_PIN`        | 1       | Shared I2C SCL (BMI160 + OLED)   |
| `ACCEL_SAMPLE_RATE_HZ` | 50    | BMI160 internal ODR              |
| `POWER_MONITOR_PIN`  | 3       | Voltage divider ADC input        |
| `POWER_R1_KOHM`      | 10.0    | Voltage divider top resistor (kΩ) |
| `POWER_R2_KOHM`      | 10.0    | Voltage divider bottom resistor (kΩ) |
| `POWER_DIVIDER_RATIO`| 0.5     | Derived: R2 / (R1 + R2)         |
| `POWER_ADC_VREF`     | 3.1     | ADC reference voltage at 11dB (V) |
| `POWER_ADC_MAX`      | 4095    | 12-bit ADC full scale            |
| `STATUS_LED_PIN`     | 8       | WS2812-class RGB status LED data |
| `GPS_FIX_TIMEOUT_MS` | 300000  | 5 minute GPS fix timeout         |
| `SYNC_UPLOAD_BUFFER_SIZE` | 8192 | Static upload buffer size (bytes) |
| `MIN_SATELLITES`     | 3       | Minimum satellites for valid fix |
| `ACCEL_FULL_SCALE_G` | 4       | BMI160 ±4G range                 |
| `BMI160_I2C_ADDR`    | 0x68    | BMI160 I2C address               |
| `OLED_I2C_ADDR`      | 0x3C    | SSD1315 I2C address              |
| `OLED_WIDTH`         | 128     | Display width pixels             |
| `OLED_HEIGHT`        | 64      | Display height pixels            |
| `ENABLE_BACKGROUND_SYNC` | 0 | Opportunistic stationary-only background sync is compiled out in production |
| `BACKGROUND_SYNC_INTERVAL_S` | 60 | Idle scan interval used only if background sync is re-enabled |
| `BACKGROUND_SYNC_CONNECT_TIMEOUT_MS` | 12000 | Background sync WiFi timeout if that feature is re-enabled |
| `BACKGROUND_SYNC_BATCH_SIZE` | 500 | Legacy batch-size constant retained for older code paths/tests |
| `NVS_KEY_SYNC_DATE`  | `"sync_date"` | NVS key storing the date of the current sync progress |
| `NVS_KEY_SYNC_OFFSET` | `"sync_offset"` | NVS key storing byte offset into today's log file |

### 3.3 Device Provisioning

On first boot (or when no `device_id` is found in NVS), the firmware enters a serial provisioning mode via the USB-C serial console at 115200 baud. The user is prompted to enter:

- `device_id` — a short unique identifier (e.g. `car1-gt86`)
- WiFi SSID — phone hotspot network name
- WiFi password

These values are stored in ESP32-C3 NVS using the Preferences library and persist across reboots and reflashes.

### 3.3.1 NVS Pre-Provisioning

Devices can be pre-provisioned before deployment using PlatformIO environments, avoiding the need for first-boot serial interaction entirely.

**Car environments**

One environment and one NVS CSV file is created per car. The names are personal and gitignored — the table below shows the pattern using generic examples:

| Car     | PlatformIO env  | NVS CSV                       |
|---------|-----------------|-------------------------------|
| car1    | `env:car1`      | `provisioning/nvs_car1.csv`   |
| car2    | `env:car2`      | `provisioning/nvs_car2.csv`   |
| car3    | `env:car3`      | `provisioning/nvs_car3.csv`   |
| ...     | ...             | ...                           |

**Workflow**

1. Fill in `wifi_ssid_<n>`, `wifi_pass_<n>`, and `aes_key` (32 hex chars) in the relevant `provisioning/nvs_<car>.csv` file (replacing `CHANGE_ME`).
2. Install the NVS generation tool into PlatformIO's Python environment (one-time):
   ```
   ~\.platformio\penv\Scripts\pip install esp-idf-nvs-partition-gen
   ```
3. Generate NVS binaries using PlatformIO's Python (not system Python):
   ```
   ~\.platformio\penv\Scripts\python provisioning/generate_nvs.py
   ```
4. Flash firmware and NVS for a specific car: `pio run -e <car> --target upload`

The firmware binary is **identical for all cars**. The `flash_nvs.py` extra_script automatically flashes the correct `provisioning/nvs_<car>.bin` to address `0x9000` (NVS partition, size `0x6000`) after the firmware upload completes.

**Fallback**

First-boot serial provisioning (section 3.3) remains active as a fallback. If NVS is empty — either because the NVS partition was not pre-flashed or was erased — the device falls back to the serial prompt on USB-C at 115200 baud.

> **Security note:** `provisioning/nvs_*.csv` and `provisioning/*.bin` are listed in `.gitignore` to prevent WiFi credentials from being committed to version control.

**PlatformIO environment files**

Per-car environments live in `platformio.local.ini`, which is gitignored to keep device names out of version control. The committed `platformio.local.ini.example` serves as a template — copy it to `platformio.local.ini` and replace the placeholder names with real car names before use.

### 3.4 Boot Sequence

| Step | Action                                                                                                                                          | On Failure                            |
|------|-------------------------------------------------------------------------------------------------------------------------------------------------|---------------------------------------|
| 1    | Check NVS for device_id, SSID, password. Enter serial provisioning if missing.                                                                  | Block until configured                |
| 2    | Initialise power monitor and RGB status LED driver                                                                                              | Halt — 6 flash pattern                |
| 3    | Initialise SD card — `SD.begin()`                                                                                                               | Warn and continue with logging disabled |
| 4    | Create `/<device-id>/log` and `/<device-id>/metrics` directories if missing                                                                     | Halt — 2 flash pattern                |
| 5    | Initialise BMI160 over I2C and configure ±4G range                                                                                              | Warn and continue without accelerometer |
| 6    | Initialise SSD1315 OLED, show boot splash                                                                                                       | Log warning, continue without display |
| 7    | Attempt WiFi connection to configured hotspot (10s timeout)                                                                                     | Skip sync, continue                   |
| 8    | If connected: batch sync all unsynced closed `.logenc` files, then call `WiFi.disconnect()`                                                   | Log failure, continue                 |
| 9    | Initialise the M10050 on the dedicated GPS UART at 115200 baud                                                                                 | Warn and continue if IMU is available |
| 10   | Configure the current production GPS profile (`115200 10Hz UBX-NAV-PVT + UBX-NAV-DOP`)                                                         | Warn and continue with receiver defaults |
| 11   | Wait up to 5 minutes for valid fix (min 3 satellites)                                                                                          | Continue — log with `gps_valid=0`     |
| 12   | If fix acquired: sync ESP32-C3 RTC from GPS UTC time                                                                                           | —                                     |
| 13   | Begin 10Hz main logging loop                                                                                                                   | —                                     |

> **Note:** The firmware currently samples the BMI160 with repeated direct reads during the main loop rather than true FIFO mode.

### 3.5 Main Loop (10Hz)

```
loopCounter = 0

loop():
  if (isPowerLost()) → executeShutdown()

  readGPS()         → GPSRecord
  if (isNewHourOrDay()) → rotateLogPath()

  readBMI160DirectBurst() → accumulate ~5 samples this tick
  computeAccelSummary()
  resetAccelBuffer()

  if (gps.fresh_update):
    updateMetrics(gps, accelSummary)

  openLogFile(logPath)
  writeRecord(logPath, gps, accelSummary)
  flush open file at least once per second

  loopCounter++

  if (loopCounter >= 10):         — once per second
    updateDisplay(gps, accel, metrics, readVoltage())  — refresh OLED (incl. live voltage)
    loopCounter = 0

  delay(100)
```

> **Note:** GPS records are written on fresh GPS updates, or on IMU-backed ticks when GPS is stale but the accelerometer is still available. The BMI160 is sampled each iteration with repeated direct reads, the OLED updates once per second, and the supercapacitor still provides ample shutdown margin after the 4.2V trigger point.

### 3.6 Power Loss Handling

Two complementary layers:

- **Layer 1 — Explicit shutdown close and periodic flush:** The active `.logenc` file is kept open during runtime for lower overhead, but the firmware flushes it at least once per second and explicitly closes it in the shutdown path before deep sleep.

- **Layer 2 — Supercapacitor hold-up with ADC polling:** The 0.68F supercapacitor on the 5V rail provides ~2–4 seconds of hold-up energy after USB power is removed. `isPowerLost()` is called once per main loop iteration (100ms). It reads `analogRead(GPIO 3)` and returns `true` when the raw value falls below `POWER_LOSS_THRESHOLD` (~2774), corresponding to the 5V rail dropping below 4.2V. When detected, the shutdown path closes the open log file, shows the shutdown screen, briefly holds the display, and then enters deep sleep. `readVoltage()` converts the raw ADC reading to the actual rail voltage (`V_rail = raw / 4095 × 3.1V / 0.5`) and is also called once per second to show the live voltage on the main screen (State 1, Row 4).

ADC polling gives a precise, software-defined trigger voltage (4.1V), unlike a digital interrupt whose trigger point is unpredictable within the VIL–VIH window.

---

## 4. Data Architecture

### 4.1 Log File Format

```
Hourly log: /<device-id>/log/YYYY-MM-DD-HH-bNNNNNNNN.logenc
Metrics:    /<device-id>/metrics/YYYY-MM-DD.metrics
Manifest:   /<device-id>/upload_manifest.jsonl
```

Each `.logenc` file uses AES-128-CTR with a file-level IV and optional trailing HMAC-SHA256:

``` 
[16-byte IV][N × 66-byte ciphertext records][optional 32-byte HMAC]
```

Files without the trailing HMAC may still be accepted and decoded after a power-loss truncation. After decryption, each 66-byte record contains the following fields:

``` 
seq, timestamp, latitude, longitude, altitude_m, speed_mph, heading_deg,
satellites, hdop, gps_valid, max_g_force, max_lateral_g, rms_vibration,
avg_g_force, avg_x, avg_y, avg_z, gyro_x, gyro_y, gyro_z, longitudinal_g,
lateral_g, vertical_g, yaw_rate_dps, mount_yaw_offset_deg,
mount_roll_offset_deg, mount_pitch_offset_deg, mount_status_bits
```

`hdop` is the horizontal dilution of precision reported by the GPS module. A value of `-1` indicates the GPS did not provide a valid HDOP reading for that record.

`seq` is a per-device monotonically increasing record sequence number assigned on the ESP32 at write time. Cloud ingest uses `(device_id, seq, timestamp)` as the canonical uniqueness key so retries and replayed uploads remain idempotent after decrypt/parse.

> **Note:** All speed values throughout the system are stored and transmitted in mph. The M10050 outputs speed in knots; the firmware converts to mph (multiply by 1.15078) immediately on read.

Records with `gps_valid=0` are excluded from route, distance, and speed calculations but retained for G-force and vibration analysis.

The upload manifest stores one line per discovered file with its path, type, size, mtime, session and object metadata, and state transitions (`pending`, `put_ok`, `committed`).

The current firmware configures storage paths from the provisioned `device_id`, so a device such as `car1` writes files under `/car1/log`, `/car1/metrics`, and `/car1/upload_manifest.jsonl`. During sync, the cloud object key preserves that normalized path shape without the leading slash, for example `car1/log/2026-03-31-14-b00000042.logenc`.

### 4.2 Performance Metrics

Performance metrics (0–60, quarter mile, peak G, speed bands, etc.) are no longer written to SD card as `.metrics` files. The firmware still accumulates them in RAM during a session for the OLED live display, but they are not persisted on-device.

All trip metrics are derived server-side by the `trip_metrics()` MotherDuck macro, which computes them from the ingested `gps_logs` rows. See Section 7 for the full metric set.

### 4.3 Storage Budget

| Data Type                         | Per Record       | Per Hour | Per 10 Days |
|-----------------------------------|------------------|----------|-------------|
| GPS + Accel record (gps_valid=1)  | ~155 bytes       | ~5.6 MB  | ~1.3 GB     |
| GPS + Accel record (gps_valid=0)  | ~80 bytes        | —        | —           |
| Daily metrics file                | ~200 bytes total | —        | ~2 KB       |
| SD card capacity (8GB)            | —                | —        | 8,000 MB    |
| Headroom at 10 days continuous    | —                | —        | >83%        |

> **Storage note:** 155 bytes × 36,000 records/hour (10Hz) = 5,580,000 bytes ≈ 5.6 MB/hour. 10 days continuous = ~1.3 GB, well within 8GB capacity.

### 4.4 Axis Orientation Convention

The BMI160 axes are logged after firmware-side axis remapping into the vehicle frame. Physical mounting convention is: USB-C cable faces the rear of the vehicle, with the forward direction marked by an arrow on the enclosure. With the current default remap, `avg_x` is treated as longitudinal (forward positive) and `avg_y` as lateral.

The firmware now computes `longitudinal_g`, `lateral_g`, `vertical_g`, `yaw_rate_dps`, `fused_heading_deg`, `roll_deg`, `pitch_deg`, and `orientation_confidence` before the file is written. Raw averaged axes are still preserved so alternate decomposition strategies can be re-run offline later if needed.

`peak_braking_g` remains a derived trip metric based on negative `longitudinal_g`; `braking_g` is not a stored canonical column in `gps_logs`.

---

## 5. Sync Architecture

The only supported ingest path is file-based upload:

- `POST /sync/challenge`
- Signed `POST /sync/session`
- Direct presigned `PUT` to Cloudflare R2
- `POST /sync/commit`
- Queue-consumer decrypt/parse into D1
- Scheduled D1 → MotherDuck sync

Legacy row-batch `POST /sync` ingest has been removed.

### 5.1 Boot Sync Flow

```
Boot -> Attempt hotspot (10s timeout)
     -> Walk /<device-id>/log for closed .logenc files
     -> Fall back to legacy /logs entries if present
     -> Reconcile /<device-id>/upload_manifest.jsonl with current local files
     -> POST /sync/challenge
     -> Signed POST /sync/session with one or more file descriptors
     -> For each file the server says is missing:
         PUT raw file bytes directly to presigned R2 URL
     -> POST /sync/commit with session_id + commit_token for uploaded files
      -> Queue async ingest for committed objects
      -> WiFi.disconnect()    <- connection released; radio stays active
      -> Continue boot
```

- Files are uploaded whole, not as row batches
- The ESP32 streams bytes from SD card to an HTTPS `PUT` request using `WiFiClientSecure`
- The current firmware uses a static upload buffer, batched `/sync/session` and `/sync/commit` requests, and one-time Worker-issued challenges only for the session request
- The cloud object key now mirrors the normalized local file path instead of flattening everything to `device/type/fileName`
- The dominant bottleneck measured so far is the ESP32-C3 TLS upload path, not Worker or D1 control-plane latency
- `ENABLE_BACKGROUND_SYNC` remains disabled in production

### 5.3 Sync Safety Rules

- Closed files remain on the SD card after upload; sync state is tracked in the manifest rather than by renaming the source file
- No files are ever deleted from the SD card — storage capacity is not a concern at 8GB
- D1 ingest deduplicates rows by `UNIQUE(device_id, seq, timestamp)` after queue-side decrypt/parse

### 5.4 Background Sync

This section describes a retained but currently disabled design. `ENABLE_BACKGROUND_SYNC` is `0` in production builds because live HTTP upload on ESP32-C3 still blocks the 10Hz loop too aggressively.

**State machine:**

```
IDLE ──(countdown expires)──► SCANNING
                                  │ hotspot found
                               CONNECTING
                                  │ WL_CONNECTED
                            READING_BATCH   ◄──────────────────────┐
                                  │ batch read from SD              │
                              UPLOADING                             │
                                  │ HTTP POST                       │
                             CONFIRMING                             │
                                  │ HTTP 200                        │
                        ADVANCING_OFFSET ──(more records)──────────┘
                                  │ caught up
                               IDLE (reset countdown)
```

Any state falls back to IDLE on WiFi loss or HTTP failure.

**Scan interval:** When idle, the state machine waits `BACKGROUND_SYNC_INTERVAL_S` (60s) before scanning for the hotspot. If the hotspot is not found, it returns to idle immediately.

**File tracking:** Background sync only tracks today's `.log` file via a byte offset. It does not walk historical files — those are handled by boot sync on next power-on.

**Sync progress persistence:** The current sync date and byte offset are saved to NVS (`sync_date`, `sync_offset`) after each confirmed batch. On reboot the state machine resumes from the last confirmed offset. The offset resets to zero on day rollover.

**Duplicate safety:** If this path is re-enabled, duplicate prevention still comes from server-side idempotent ingest, with the canonical D1 uniqueness constraint on `(device_id, seq, timestamp)`.

---

## 6. Cloud Architecture

> **Current implementation note:** The hot path is `ESP32 -> /sync/challenge -> signed /sync/session -> direct presigned PUT to R2 -> /sync/commit (with commit_token) -> Queue consumer`.
>
> Current cloud responsibilities:
>
> - Cloudflare Worker issues one-time sync challenges, direct R2 presigned upload URLs, and verifies commits
> - Cloudflare R2 stores raw uploaded objects
> - D1 stores `gps_logs`, `upload_objects`, `device_keys`, `sync_auth_challenges`, and MotherDuck sync orchestration state
> - The queue consumer decrypts `.logenc` objects server-side, writes parsed records into D1 `gps_logs`, and triggers event-driven MotherDuck sync waves
> - MotherDuck sync is event-driven: after each session commit, a 60-second debounced wakeup message is queued; the wave syncs `devices` and `gps_logs` from D1 and then materializes `trip_metrics`, `corners_detected`, and `corners_matched` MotherDuck tables
> - A 5-minute cron serves as a fallback safety net to pick up any pending dirty scopes that were not processed by the queue-driven wave
>
> This means the hotspot-critical path is file upload, not row-by-row D1 ingestion. Queue-consumer CPU limits during decrypt/parse of large objects are a known backend constraint separate from upload throughput.

### 6.1 Stack

| Layer         | Service             | Tier                    | Cost |
|---------------|---------------------|-------------------------|------|
| Ingest API    | Cloudflare Workers  | Free (100k req/day)     | £0   |
| Database      | Cloudflare D1       | Workers Paid ($5/mo)    | ~£4  |
| Analytics     | MotherDuck          | Post-trip analytics     | Free |
| Sync Worker   | Cloudflare Workers (queue-driven + 5 min cron fallback) | Included in $5/mo | £0 extra |
| Query API     | Cloudflare Worker /query endpoint | Workers Paid ($5/mo, included) | £0 extra |
| Dashboard     | Custom web app (Cloudflare Pages) | Free tier              | £0   |
| Route Replay  | Kepler.gl           | Free, browser-based     | £0   |

### 6.2 Data Flow

**Current production data flow:**

```
ESP32-C3 -> Cloudflare Worker (/sync/challenge)
ESP32-C3 -> Cloudflare Worker (/sync/session)
ESP32-C3 -> Direct presigned PUT to Cloudflare R2
ESP32-C3 -> Cloudflare Worker (/sync/commit)
  -> Queue consumer: decrypt / parse from R2 -> D1 gps_logs
  -> Queue consumer: mark session dirty -> schedule 60s debounced wakeup
  -> Queue wakeup: D1 gps_logs/devices -> MotherDuck (sync wave)
  -> MotherDuck: materialize trip_metrics, corners_detected, corners_matched
  (5-min cron also fires scheduledSync as a fallback for any missed dirty scopes)
MotherDuck -> Cloudflare Worker (/query) -> Custom web app (Cloudflare Pages)
```

**Legacy row-batch data flow (historical only):**

```
ESP32-C3 → Cloudflare Worker (/sync, /metrics) → D1
D1 → Scheduled Worker (every 5 min) → MotherDuck
MotherDuck → Cloudflare Worker (/query) → Custom web app (Cloudflare Pages)
```

### 6.3 D1 Usage & Costs

| Metric              | Workers Paid included | This project (10 days) | Headroom |
|---------------------|-----------------------|------------------------|----------|
| Rows written/month  | 50 million            | ~32 million            | ✓        |
| Storage             | 5 GB                  | ~2.2 GB                | ✓        |
| Max DB size         | 10 GB                 | ~2.2 GB                | ✓        |
| Worker requests/day | 100,000               | ~2,160                 | ✓        |

> **Workers Paid plan ($5/month) is required** — the free tier 100k rows/day write limit is exceeded within the first minute of driving at 10Hz × 5 cars. All usage fits within paid plan included allowances with no overages.

> Post-trip analytics are performed locally using DuckDB. Export the full dataset with: `wrangler d1 export sector-db --output=trip.sql`

> The sync Worker runs within the same Workers Paid plan — no additional cost. The `sync_state` table adds negligible D1 storage (1 row for `gps_logs`).

### 6.4 D1 Schema

> D1 is SQLite — no `BIGSERIAL`, `TIMESTAMPTZ`, `DOUBLE PRECISION`, or `BOOLEAN`. Foreign key references are documentation only; SQLite does not enforce them by default. No views are defined in the operational database. Analytical queries are run post-trip using DuckDB.

**devices**

```sql
CREATE TABLE IF NOT EXISTS devices (
  id         INTEGER PRIMARY KEY,
  device_id  TEXT NOT NULL,
  mac        TEXT,
  first_seen TEXT DEFAULT (strftime('%Y-%m-%dT%H:%M:%SZ', 'now')),
  last_seen  TEXT DEFAULT (strftime('%Y-%m-%dT%H:%M:%SZ', 'now')),
  UNIQUE (device_id, mac)
);
```

**gps_logs**

```sql
CREATE TABLE IF NOT EXISTS gps_logs (
  id                    INTEGER PRIMARY KEY,
  device_id             TEXT,               -- references devices(device_id)
  seq                   INTEGER NOT NULL,   -- per-device monotonic record sequence
  timestamp             TEXT,               -- ISO8601
  latitude              REAL,
  longitude             REAL,
  altitude              REAL,               -- metres
  speed                 REAL,               -- mph
  heading               REAL,               -- degrees
  satellites            INTEGER,
  hdop                  REAL,               -- horizontal dilution of precision (-1 if unavailable)
  max_g_force           REAL,
  max_lateral_g         REAL,
  rms_vibration         REAL,
  avg_g_force           REAL,
  gps_valid             INTEGER,            -- 0 or 1
  avg_x                 REAL,               -- average raw longitudinal axis G (device frame)
  avg_y                 REAL,               -- average raw lateral axis G (device frame)
  avg_z                 REAL,               -- average raw vertical axis G (device frame)
  gyro_x                REAL,               -- average raw remapped gyro X (deg/s)
  gyro_y                REAL,               -- average raw remapped gyro Y (deg/s)
  gyro_z                REAL,               -- average raw remapped gyro Z (deg/s)
  longitudinal_g        REAL,               -- orientation-corrected longitudinal acceleration (G)
  lateral_g             REAL,               -- orientation-corrected lateral acceleration (G)
  vertical_g            REAL,               -- orientation-corrected vertical acceleration (G)
  yaw_rate_dps          REAL,               -- corrected yaw rate (deg/s)
  mount_yaw_offset_deg  REAL,               -- learned mount yaw correction (deg × 0.1)
  mount_roll_offset_deg REAL,               -- learned mount roll correction (deg × 0.01)
  mount_pitch_offset_deg REAL,              -- learned mount pitch correction (deg × 0.01)
  mount_status_bits     INTEGER,            -- bitmask of mount calibration state
  UNIQUE (device_id, seq, timestamp)
);

CREATE INDEX IF NOT EXISTS idx_gps_device_time ON gps_logs (device_id, timestamp);
CREATE INDEX IF NOT EXISTS idx_gps_device_seq  ON gps_logs (device_id, seq);
CREATE INDEX IF NOT EXISTS idx_gps_valid ON gps_logs (device_id, gps_valid, timestamp);
```

**upload_objects**

```sql
CREATE TABLE IF NOT EXISTS upload_objects (
  id                 INTEGER PRIMARY KEY,
  device_id          TEXT NOT NULL,
  mac                TEXT,
  path               TEXT NOT NULL,
  file_type          TEXT NOT NULL,
  size_bytes         INTEGER NOT NULL,
  mtime_epoch        INTEGER NOT NULL DEFAULT 0,
  session_id         TEXT NOT NULL,
  object_key         TEXT NOT NULL,
  upload_token       TEXT NOT NULL,
  upload_expires_at  TEXT,
  upload_state       TEXT NOT NULL DEFAULT 'pending',
  ingest_status      TEXT NOT NULL DEFAULT 'pending',
  ingested_row_count INTEGER NOT NULL DEFAULT 0,
  uploaded_at        TEXT,
  committed_at       TEXT,
  error_text         TEXT,
  UNIQUE (device_id, path, size_bytes, mtime_epoch)
);
```

**device_keys**

```sql
CREATE TABLE IF NOT EXISTS device_keys (
  device_id   TEXT PRIMARY KEY,
  aes_key_hex TEXT NOT NULL,
  created_at  TEXT DEFAULT (strftime('%Y-%m-%dT%H:%M:%SZ', 'now'))
);
```

**sync_auth_challenges**

```sql
CREATE TABLE IF NOT EXISTS sync_auth_challenges (
  device_id   TEXT NOT NULL,
  challenge   TEXT NOT NULL,
  issued_at   TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%SZ', 'now')),
  expires_at  TEXT NOT NULL,
  used_at     TEXT,
  PRIMARY KEY (device_id, challenge)
);

CREATE INDEX IF NOT EXISTS idx_sync_auth_challenges_expiry
  ON sync_auth_challenges (expires_at, used_at);
```

**sync_state** — incremental cursor for D1 → MotherDuck sync

```sql
CREATE TABLE IF NOT EXISTS sync_state (
  table_name     TEXT PRIMARY KEY,
  last_synced_id INTEGER NOT NULL DEFAULT 0
);
-- Single row: ('gps_logs', <last synced id>)
```

**motherduck_sync_state** — singleton wave lifecycle lock

```sql
CREATE TABLE IF NOT EXISTS motherduck_sync_state (
  id            INTEGER PRIMARY KEY CHECK (id = 1),
  status        TEXT NOT NULL DEFAULT 'idle',  -- idle | pending | running | failed
  scheduled_at  TEXT,
  started_at    TEXT,
  completed_at  TEXT,
  last_error    TEXT
);
```

**motherduck_dirty_scopes** — pending work queue for sync waves

```sql
CREATE TABLE IF NOT EXISTS motherduck_dirty_scopes (
  id                 INTEGER PRIMARY KEY,
  scope_type         TEXT NOT NULL,            -- e.g. 'trip_metrics_full', 'corners_full'
  source_session_id  TEXT NOT NULL DEFAULT '',
  created_at         TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%SZ', 'now')),
  status             TEXT NOT NULL DEFAULT 'pending',  -- pending | claimed | processed
  claimed_at         TEXT,
  processed_at       TEXT
);

CREATE INDEX IF NOT EXISTS idx_motherduck_dirty_scopes_status
  ON motherduck_dirty_scopes (status, scope_type, created_at);
```

> **MotherDuck materialized tables:** `trip_metrics`, `corners_detected`, and `corners_matched` live in MotherDuck only, not D1. They are computed by table macros (`trip_metrics()`, `corners_detected()`, `corners_matched()` defined in `corner_detections.sql`) and materialized with `CREATE OR REPLACE TABLE ... AS SELECT * FROM macro()` at the end of each sync wave.

### 6.5 Query Endpoint

The Worker exposes a `POST /query` endpoint that proxies arbitrary read-only SQL to MotherDuck and returns results as a JSON array of row objects.

**Authentication:** Every request must include the header `X-Query-Password` matching the `QUERY_PASSWORD` Worker secret. Requests without a valid password return 401.

**Read-only enforcement:** A word-boundary regex rejects SQL containing write keywords (`INSERT`, `UPDATE`, `DELETE`, `DROP`, `CREATE`, `ALTER`, `TRUNCATE`, `REPLACE`, `ATTACH`, `DETACH`, `COPY`, `VACUUM`, `PRAGMA`) before the query is sent. The connection string is generated from `MOTHERDUCK_DATABASE` and `MOTHERDUCK_TOKEN`. Earlier versions also executed `SET motherduck_readonly = true` after connecting, but MotherDuck no longer allows that session setting on this path, so the Worker now relies on the SQL keyword guard only.

**CORS:** All responses include `Access-Control-Allow-Origin: *` to permit requests from the Cloudflare Pages web app.

**Limits:** SQL body capped at 4000 characters. Query timeout 25 seconds.

**Secrets required:**
- `QUERY_PASSWORD` — shared password known to all trip participants
- `MOTHERDUCK_DATABASE` — MotherDuck database name
- `MOTHERDUCK_TOKEN` — MotherDuck access token

---

## 7. Performance Metrics & Leaderboard

### 7.1 On-Device Metrics

| Metric                      | Method                                                                             | Accuracy       |
|-----------------------------|------------------------------------------------------------------------------------|----------------|
| 0–60 mph                    | Speed threshold crossing from standstill, timestamp delta                          | ±0.05s at 10Hz |
| 0–100 mph                   | Same approach, 100mph threshold                                                    | ±0.05s         |
| Quarter mile time           | Haversine distance from launch reaching 402.3m                                     | ±0.05s         |
| Quarter mile trap speed     | GPS speed (mph) at 402.3m                                                          | ±1 mph         |
| Top speed                   | Running max of gps_valid=1 records                                                 | ±1 mph         |
| Peak braking G              | Max G-force during deceleration events                                             | ±0.01G         |
| Peak acceleration G         | Max longitudinal G during acceleration                                             | ±0.01G         |
| Peak lateral G              | Max lateral G across all records                                                   | ±0.01G         |
| Trip distance               | Cumulative Haversine (miles) — gps_valid=1 only                                    | ±0.1%          |
| Speed band time             | Seconds accumulated per mph range                                                  | ±1s            |
| Peak jerk                   | Max `\|ΔG\| × ACCEL_SAMPLE_RATE_HZ` across consecutive IMU sample pairs at 50Hz    | ±1 G/s         |
| Peak throttle aggression    | Max `(currentSpeed − prevSpeed) / 0.1` in mph/s during active acceleration runs    | ±2 mph/s       |

### 7.2 Server-Side Metrics

- **Smoothness score (0–100):** normalised RMS vibration across all drivers for a given date
- **Aggression score:** frequency and magnitude of high-G events per mile driven
- **G-G diagram:** scatter of lateral vs longitudinal G for motorsport-style grip analysis
- **Corner speed analysis:** GPS speed through detected cornering events via `corners_detected` / `corners_matched` MotherDuck tables

> **Note:** `trip_metrics`, `corners_detected`, and `corners_matched` are materialized MotherDuck tables, rebuilt from `gps_logs` after each sync wave. The leaderboard query runs against these in MotherDuck via the `/query` endpoint.

> **Jerk vs throttle aggression:** `peak_jerk` (G/s from the IMU) is the recommended cross-car leaderboard metric for driver style — it is independent of vehicle mass, power, and tyre grip, capturing only how abruptly the driver loads the chassis. `peak_throttle_aggression` (mph/s from GPS) is an absolute intensity stat that reflects the combined effect of driver input *and* car performance; it is most meaningful when compared within the same car.

### 7.3 Leaderboard Query

```sql
SELECT
  tm.device_id, tm.date,
  tm.zero_to_60, tm.top_speed, tm.peak_lateral_g, tm.quarter_mile,
  ROUND(100 - (AVG(gl.rms_vibration) * 100), 1) AS smoothness_score
FROM trip_metrics tm
JOIN gps_logs gl ON gl.device_id = tm.device_id
  AND gl.timestamp::date = tm.date AND gl.gps_valid = true
GROUP BY tm.device_id, tm.date, tm.zero_to_60,
         tm.top_speed, tm.peak_lateral_g, tm.quarter_mile
ORDER BY tm.zero_to_60 ASC NULLS LAST;
```

> **Note:** This query runs in MotherDuck against the materialized `trip_metrics` table and the synced `gps_logs` table. It can be executed via the `/query` endpoint or directly in the MotherDuck console.

---

## 8. Known Issues & Mitigations

| Issue                                | Mitigation                                                                                                  |
|--------------------------------------|-------------------------------------------------------------------------------------------------------------|
| GPS cold start (30s–3min)            | Wait up to 5 min for fix. Slow LED flash during wait. Log `gps_valid=0` after timeout.                      |
| No RTC before GPS fix                | RTC synced from GPS UTC on first valid fix. Pre-fix records may have incorrect date.                        |
| SD card missing on boot              | Explicit `SD.begin()` check. Firmware now warns and continues with logging disabled rather than halting.    |
| Per-device storage dirs missing      | `/<device-id>/log` and `/<device-id>/metrics` are created during storage init. Halt if directory creation fails. |
| Duplicate records on sync retry      | D1 ingest is idempotent via `UNIQUE(device_id, seq, timestamp)` after queue-side decrypt/parse. |
| Stale GPS parser state at 10Hz loop  | Firmware logs only on fresh GPS updates; repeated UTC timestamps no longer generate duplicate/stale rows.   |
| Cloudflare Worker ingest pressure    | Raw files land in R2 first. Decrypt and parse happen asynchronously in the queue consumer, but large objects can still exceed Worker CPU limits and may require chunked ingest. |
| ESP32-C3 RAM during upload           | File bytes are streamed from SD to the signed PUT URL. No full request body is built in RAM.                |
| Current-hour upload edge case        | Only closed hourly files should be treated as eligible for upload. Partial active-hour uploads are deferred.|
| 0–60 accuracy ±0.05s at 10Hz         | Sufficient precision for competitive comparison between friends.                                            |
| Aborted acceleration run             | Speed drop >10mph during measurement resets run timer.                                                      |
| gps_valid=0 in calculations          | All Haversine and speed calculations filter to `gps_valid=1` only.                                          |
| Single-core I2C contention           | BMI160 uses direct burst reads in the main loop, OLED updates are rate-limited, and both share the same I2C bus. |
| Supercap backfeed on power loss      | Harmless — ~92mA for a few seconds into dead car USB adapter.                                               |
| Supercap charge time on first boot   | Charges to full in ~1s via USB 500mA. Brief vulnerability on very first power-on.                           |
| GPIO 3 ADC input                     | No internal pullup needed — external voltage divider provides bias.                                         |
| Voltage divider noise                | 100nF ceramic capacitor across R2 filters USB switching noise above 0.32ms.                                 |
| Metrics accuracy after power loss | No `.metrics` file is written on-device. All trip metrics are derived server-side from the ingested `gps_logs` rows via MotherDuck — no data is lost if the device shuts down abruptly, only partial records from the current second. |
| Device provisioning not set          | Firmware blocks at serial prompt until `device_id`, SSID, and password are entered.                         |
| OLED failure on boot                 | Non-critical. Firmware continues without display. Data logging unaffected.                                  |
| BMI160 FIFO overflow                 | Not applicable to the current implementation; the firmware is not using true FIFO mode in production.       |

---

## 9. LED Status Codes

> **Note:** GPIO 8 now drives a WS2812-class RGB status LED in the current firmware. Colors indicate mode, and some states pulse or blink rather than using the older single-channel active-low patterns.

| Pattern                        | Meaning                                             |
|--------------------------------|-----------------------------------------------------|
| Amber pulse                    | Waiting for GPS fix                                 |
| Green activity pulse           | Logging active                                      |
| Blue pulse                     | Boot sync / background sync activity                |
| White steady                   | Shutdown in progress                                |
| 1 flash + 1s pause, repeat     | ERROR — SD card not detected                        |
| 2 flashes + 1s pause, repeat   | ERROR — Failed to create /logs directory            |
| 3 flashes + 1s pause, repeat   | ERROR — GPS module not responding                   |
| 4 flashes + 1s pause, repeat   | INFO — GPS fix timed out, logging with gps_valid=0  |
| 5 flashes + 1s pause, repeat   | ERROR — BMI160 not detected                         |
| 6 flashes + 1s pause, repeat   | ERROR — Power monitor initialisation failed         |
| 7 flashes + 1s pause, repeat   | ERROR — AES key missing from NVS                    |
| LED off after shutdown         | Deep sleep entered                                  |

---

## Appendix A: Required Libraries

| Library        | PlatformIO ID               | Purpose                          |
|----------------|-----------------------------|----------------------------------|
| DFRobot BMI160 | `dfrobot/DFRobot_BMI160`    | BMI160 accelerometer/gyro driver |
| U8g2           | `olikraus/U8g2`             | SSD1315 OLED display driver      |
| SD             | Built-in ESP32 Arduino core | Micro SD card via SPI            |
| WiFi           | Built-in ESP32 Arduino core | Hotspot connection               |
| HTTPClient     | Built-in ESP32 Arduino core | JSON control-plane POSTs to Cloudflare Worker |
| WiFiClientSecure | Built-in ESP32 Arduino core | CA-validated HTTPS for sync control-plane POSTs and direct R2 uploads |
| Wire           | Built-in ESP32 Arduino core | I2C bus for BMI160 + OLED        |
| Preferences    | Built-in ESP32 Arduino core | NVS storage for device config    |
| time.h         | Built-in ESP32 Arduino core | RTC and UTC timestamp management |

## Appendix B: Recommended Visualisation Tools

| Tool                  | Use Case                                                                          | URL                    |
|-----------------------|-----------------------------------------------------------------------------------|------------------------|
| Kepler.gl             | Route replay with colour coding by speed or G-force                               | kepler.gl              |
| Cloudflare Dashboard  | R2 / D1 / Queue inspection, row counts, query console                             | dash.cloudflare.com    |
| DuckDB                | Local analytical queries on exported data — leaderboard, G-G diagrams, corner analysis | duckdb.org        |
| Observable Plot       | Custom G-G diagram scatter plot                                                   | observablehq.com       |

## Appendix C: Revision History

| Version | Date       | Changes                                                                                                                                                                                                                                                                                                                                                                                              |
|---------|------------|------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| 1.3     | March 2026 | Initial complete specification (ESP32-WROOM-32, MPU6050)                                                                                                                                                                                                                                                                                                                                             |
| 1.4     | March 2026 | Standardised units to mph/miles. Supercapacitor power design. Removed shutdown button. Device provisioning. File deletion removed.                                                                                                                                                                                                                                                                   |
| 2.0     | March 2026 | Major hardware revision: ESP32-C3 Super Mini, BMI160, SSD1315 OLED. FIFO polling replaces timer ISR. Pin remapping for C3.                                                                                                                                                                                                                                                                           |
| 2.1     | March 2026 | GPS logging rate increased from 1Hz to 10Hz. NEO-M8N configured for 10Hz nav rate via UBX command. Main loop runs at 100ms. OLED updates once per second (every 10th iteration). BMI160 FIFO read every 100ms (~5 samples). Per-second accel summaries accumulated across 10 iterations. Storage budget updated (4.6 MB/hr). Performance metric accuracy improved to ±0.05s. Shutdown response improved to 100ms worst case. |
| 2.2     | March 2026 | Added avg_x, avg_y, avg_z raw IMU axis columns to CSV log format and AccelSummary struct. Early server-side coordinate-frame decomposition work was added for longitudinal/lateral/braking G. Storage budget updated (5.6 MB/hr, ~1.3 GB/10 days). Axis orientation convention documented. |
| 2.3     | March 2026 | Added NVS pre-provisioning via PlatformIO. One environment per car (o, an, m, r, am). Serial provisioning retained as fallback. |
| 2.4     | March 2026 | Moved per-car PlatformIO environments to gitignored platformio.local.ini to keep device names out of version control. |
| 2.5     | March 2026 | Added background sync state machine (§5.4). Device syncs today's log file continuously during the main loop via a non-blocking `syncTick()` call. Sync progress (byte offset) persisted to NVS; resumes after reboot. WiFi radio kept active after boot sync instead of calling `WiFi.mode(WIFI_OFF)`. Boot sequence updated to 14 steps (new step 9: initialise background sync). Main loop pseudocode updated. Display Row 3 updated to show live sync status. Added `BACKGROUND_SYNC_*` constants and NVS sync-progress keys to §3.2. Provisioning examples use generic car names (car1, car2, …) rather than personal identifiers. |
| 2.6     | March 2026 | NVS binary generation updated to use `esp-idf-nvs-partition-gen` PyPI package instead of searching for a bundled `nvs_partition_gen.py`. Script must be run with PlatformIO's bundled Python (`~\.platformio\penv\Scripts\python`). One-time pip install into PlatformIO's environment required before first use. |
| 2.7     | March 2026 | Cloud backend changed from Supabase PostgreSQL to Cloudflare D1 (SQLite). Workers Paid plan required at 10Hz × 5 cars. Worker is ingest-only — no query endpoints. Post-trip analytics via DuckDB on local export. `peak_jerk` and `peak_throttle_aggression` promoted to live columns in `trip_metrics`. `/metrics` endpoint updated to 17-field CSV. Leaderboard view removed from operational schema. |
| 2.8     | March 2026 | Added D1 → MotherDuck sync via scheduled Cloudflare Worker running every 5 minutes using Postgres wire protocol. Loop-until-caught-up logic handles boot sync catch-up scenario where a full day of data arrives at once. 25-second CPU guard ensures clean exit within Worker limits. `sync_state` table tracks per-table sync offset for resumable, idempotent sync across invocations. MotherDuck schema migration added. `wrangler.toml` updated with cron trigger and `nodejs_compat` flag. |
| 2.9     | March 2026 | Added HDOP (horizontal dilution of precision) logging. `hdop` field added to `GPSRecord`, CSV log format (field 8, after `satellites`), D1/MotherDuck `gps_logs` table, and the `/sync` Worker endpoint (15→16 fields). Value is `-1` when the GPS module does not report a valid HDOP. D1 migration `002_add_hdop.sql` added. |
| 3.0     | March 2026 | Added `/query` endpoint to Cloudflare Worker. Accepts arbitrary read-only SQL against MotherDuck via POST with `X-Query-Password` authentication. Read-only guard rejects write keywords. CORS enabled for Cloudflare Pages origin. Grafana removed from stack — MotherDuck is now the sole analytical layer. Custom web app (Cloudflare Pages) replaces Grafana as the dashboard and visualisation layer. `QUERY_PASSWORD` added as Worker secret. Read-only enforcement uses `SET motherduck_readonly = true` at session level via the shared `MOTHERDUCK_CONNECTION_STRING` — no separate read-only token required (not available on MotherDuck free tier). |
| 3.1     | March 2026 | GPS configuration hardened with UBX ACK checks and explicit NMEA message-rate configuration. Main loop now writes records only when a fresh GPS update is observed. Added per-device `seq` to every GPS log row, and cloud ingest moved away from timestamp-only dedupe. CSV log format updated from 16 to 17 fields. |
| 3.2     | March 2026 | Firmware GPS path migrated from TinyGPSPlus/NMEA parsing to native u-blox UBX binary parsing. `UBX-NAV-PVT` now provides time, position, speed, heading, fix status, and satellites; `UBX-NAV-DOP` provides `hdop` in diagnostic/alternate profiles. Earlier compatibility work used a 9600 control path on the previous module family. |
| 3.3     | March 2026 | Sync architecture changed from row-batch `/sync` uploads to file-based `session -> signed PUT -> commit`. Logs now rotate hourly as encrypted `.logenc` files, raw uploads land in Cloudflare R2, upload state is tracked in D1 `upload_objects`, AES keys are stored in D1 `device_keys`, and a queue consumer performs server-side decrypt and parse before the existing D1 -> MotherDuck scheduled sync. MotherDuck connection config changed from a single connection string secret to `MOTHERDUCK_DATABASE` plus `MOTHERDUCK_TOKEN`. |
| 3.4     | March 2026 | Upload path updated from Worker-proxied `PUT /upload/...` to direct presigned R2 uploads. Firmware now batches `/sync/session` and `/sync/commit` requests, emits run-level sync timing summaries, and uses a static upload buffer. Field measurements showed ESP32-C3 upload throughput remains roughly `160-190 KiB/s` despite these changes, indicating the dominant bottleneck is the device TLS upload path rather than Worker or D1 control-plane overhead. |
| 3.5     | March 2026 | Sync control-plane authentication changed from optional shared API key headers to per-device challenge-response HMAC auth derived from each device's provisioned AES key. New Worker endpoint `POST /sync/challenge` added. D1 `sync_auth_challenges` table tracks one-time challenges with expiry and single-use semantics. `/sync/session` now returns a short-lived `commit_token` so `/sync/commit` no longer needs a second challenge round trip. Firmware sync TLS hardening replaced `setInsecure()` with CA-validated HTTPS using an embedded root CA PEM. The direct presigned R2 `PUT` upload path is unchanged. |
| 3.6     | March 2026 | Wiki corrected to match the current code: GPIO 8 is documented as an RGB status LED data pin, GPIO 10 as the display switch input, SD logging as open-with-periodic-flush plus explicit shutdown close, IMU sampling as direct burst reads rather than FIFO mode, and production sync as boot-time closed-file upload with background sync disabled by default. |
| 3.7     | April 2026 | Legacy row-batch `POST /sync` ingest removed. `.logenc` documentation updated to describe the AES-CTR + optional HMAC packed-record format, canonical row identity changed to `UNIQUE(device_id, seq, timestamp)`, orientation-aware IMU fields are documented as firmware-produced values, and HDOP `-1` is documented as the preserved missing-value sentinel. |
| 3.8     | April 2026 | Sync model changed from blanket 5-minute scheduled cron to event-driven debounced waves: after each session commit a 60-second debounced wakeup is queued; the wave syncs D1 → MotherDuck and materializes `trip_metrics`, `corners_detected`, `corners_matched` via MotherDuck table macros. `trip_metrics` removed from D1 entirely — it is now a MotherDuck-only materialized table. `analytics_sql.js` deleted; SQL moved into MotherDuck macro definitions in `corner_detections.sql`. D1 schema gains `sync_state` (single gps_logs cursor row), `motherduck_sync_state` (wave lifecycle singleton), and `motherduck_dirty_scopes` (pending work queue). `saveMetrics()` removed from firmware — `.metrics` files are no longer written or uploaded; all trip metrics are now server-derived. Record format corrected: `mount_yaw_offset_deg`, `mount_roll_offset_deg`, `mount_pitch_offset_deg`, `mount_status_bits` replace the stale `fused_heading_deg / roll_deg / pitch_deg / orientation_confidence` fields in schema docs. `devices` table schema corrected to match actual D1 migration. |
