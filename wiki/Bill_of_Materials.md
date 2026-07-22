# Sector Bill of Materials
## Current hardware assumptions
### Version 2.0 | April 16, 2026

This BOM keeps the purchasing guidance from the old wiki, but the functional notes now match the live firmware pin map and dependencies.

---

## 1. Main modules

| Component | Qty | Notes |
|---|---:|---|
| ESP32-C3 Super Mini | 1 | Current firmware target |
| RushFPV GNSS Pro or compatible u-blox M10050 module | 1 | UART GPS, used at 115200 baud |
| BMI160 breakout | 1 | I2C IMU |
| 128x64 I2C OLED | 1 | Expected at address `0x3C` |
| MicroSD breakout | 1 | SPI storage |
| MicroSD card | 1 | Capacity per your retention target |
| WS2812-class 1-pixel RGB LED | optional | Used on GPIO 8 if fitted |
| SPST switch | optional | Display enable/disable on GPIO 10 |

---

## 2. Passives and support parts

| Component | Qty | Value / type | Notes |
|---|---:|---|---|
| Supercapacitor | 1 | hold-up capacitor | Supports graceful shutdown path |
| Electrolytic capacitor | 1 | bulk rail capacitor | 5V rail transient handling |
| Ceramic capacitor | 1 | divider filter cap | Across R2 |
| Resistor R1 | 1 | 10k | Divider top |
| Resistor R2 | 1 | 10k | Divider bottom |

The firmware assumes a 10k / 10k divider and a `4.20V` shutdown threshold.

---

## 3. Headers

| Header | Qty | For |
|---|---:|---|
| 1x8 female header | 2 | ESP32-C3 Super Mini socket |
| 1x4 female header | 1 | GPS |
| 1x6 female header | 1 | SD breakout |
| 1x8 female header | 1 | BMI160 |
| 1x4 female header | 1 | OLED |

---

## 4. Firmware-facing hardware notes

- SD is wired to GPIO `0/3/1/4` for `CS/CLK/MOSI/MISO`.
- I2C is wired to GPIO `6/7` for `SDA/SCL`.
- Power monitoring uses GPIO `5`.
- The status LED uses GPIO `8`.
- The display switch uses GPIO `10`.
- GPS uses GPIO `20/21`.

If a PCB or harness still follows the older wiki mapping, it does not match the current codebase.

---

## 5. Software dependencies reflected in hardware

The current PlatformIO dependencies in [`platformio.ini`](../platformio.ini) imply:

- `DFRobot_BMI160` for the IMU
- `U8g2` for the OLED
- `Adafruit NeoPixel` for the RGB status LED

That makes the RGB LED an active supported hardware feature, not just a future option.
