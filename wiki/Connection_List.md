# Sector Carrier Board Connection List
## Current firmware pin map
### Version 3.0 | April 16, 2026

This netlist matches [`src/embedded/config.h`](../src/embedded/config.h), not the older C3 wiring used in earlier wiki drafts.

---

## 1. Connectors and parts

- `J1`: ESP32-C3 Super Mini socket, 2x8
- `J2`: GPS header, 1x4
- `J3`: MicroSD breakout, 1x6
- `J4`: BMI160 header, 1x8
- `J5`: OLED header, 1x4
- `C1`: hold-up supercapacitor on 5V rail
- `C2`: bulk electrolytic on 5V rail
- `C3`: filter capacitor across divider bottom resistor
- `R1`: 10k, divider top
- `R2`: 10k, divider bottom
- optional WS2812-class single-pixel RGB LED on GPIO 8
- optional display enable switch to GPIO 10

---

## 2. Net list

### 2.1 3V3 rail

Connect ESP32 `3V3` to:

- `J2` GPS VCC
- `J4` BMI160 VCC
- `J5` OLED VCC
- SD breakout VCC only if your board is explicitly 3.3V-safe

### 2.2 5V rail

Connect ESP32 `5V` to:

- `C1` positive
- `C2` positive
- `R1` top
- SD breakout VCC if your breakout expects 5V input

### 2.3 Ground

Connect ESP32 `GND` to:

- `J2` GPS GND
- `J3` SD GND
- `J4` BMI160 GND
- `J5` OLED GND
- `C1` negative
- `C2` negative
- `R2` bottom
- `C3` bottom
- RGB LED ground if fitted
- display switch ground if using a simple pull-to-ground switch

### 2.4 GPS UART

- `J2 TX` -> ESP32 GPIO `20`
- `J2 RX` -> ESP32 GPIO `21`

### 2.5 SD SPI

- `J3 CS` -> ESP32 GPIO `0`
- `J3 CLK` -> ESP32 GPIO `3`
- `J3 MOSI` -> ESP32 GPIO `1`
- `J3 MISO` -> ESP32 GPIO `4`

### 2.6 I2C bus

- `J4 SDA` -> ESP32 GPIO `6`
- `J4 SCL` -> ESP32 GPIO `7`
- `J5 SDA` -> ESP32 GPIO `6`
- `J5 SCL` -> ESP32 GPIO `7`

Bus addresses expected by firmware:

| Device | Address |
|---|---|
| BMI160 | `0x68` |
| OLED | `0x3C` |

### 2.7 Power monitor divider

- `R1` top -> `5V`
- `R1` bottom -> divider node `VDIV`
- `R2` top -> divider node `VDIV`
- `R2` bottom -> `GND`
- `C3` top -> divider node `VDIV`
- `C3` bottom -> `GND`
- divider node `VDIV` -> ESP32 GPIO `5`

### 2.8 Status LED

If fitted:

- RGB LED data in -> ESP32 GPIO `8`
- RGB LED VCC -> appropriate supply for the LED package
- RGB LED GND -> ground

The firmware assumes a 1-pixel WS2812-style device.

### 2.9 Display switch

The firmware configures GPIO `10` as `INPUT_PULLUP`.

Recommended simple wiring:

- one side of switch -> GPIO `10`
- other side of switch -> GND

That gives a grounded input when the switch is closed and a pulled-up input when open. Confirm the desired physical on/off orientation against the live firmware before locking the enclosure design.

GPIO `10` also selects the active driver at runtime: HIGH (open) = driver 1 with the display on, LOW (closed) = driver 2 with the display off. See Specification §3.5.

---

## 3. ESP32-C3 pin summary

| Function | GPIO |
|---|---:|
| SD CS | 0 |
| SD MOSI | 1 |
| SD CLK | 3 |
| SD MISO | 4 |
| Power monitor | 5 |
| I2C SDA | 6 |
| I2C SCL | 7 |
| RGB LED | 8 |
| Display switch | 10 |
| GPS RX | 20 |
| GPS TX | 21 |

---

## 4. Notes

- Earlier wiki pages documented SD on `GPIO 4/5/6/7` and I2C on `GPIO 0/1`. That is no longer correct.
- `GPIO 8` is in active use for the status LED.
- `GPIO 10` is in active use for the display switch.
- Treat `config.h` as the source of truth if hardware and wiki ever diverge again.
