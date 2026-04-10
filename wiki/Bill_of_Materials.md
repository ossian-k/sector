# GPS Data Logger — Bill of Materials
## 5 Units | March 2026

---

## MAIN MODULES (per unit)

| Component | Qty | Notes |
|-----------|-----|-------|
| ESP32-C3 Super Mini | 1 | Standard board used by current firmware/pin map |
| RushFPV GNSS Pro (u-blox M10050) | 1 | 115200 baud default, integrated antenna |
| GY-BMI160 breakout board | 1 | 8-pin, I2C |
| SSD1315 0.96" OLED 128x64 | 1 | 4-pin I2C variant (VCC, GND, SCL, SDA) |
| Micro SD card breakout | 1 | 6-pin SPI variant (VCC, GND, CS, MOSI, MISO, CLK) |
| Micro SD card | 1 | Lexar 32GB (from 5-pack) |

**For 5 units: 5 of each module above**

---

## PASSIVE COMPONENTS (per unit)

| Component | Qty | Value | Package | Notes |
|-----------|-----|-------|---------|-------|
| Supercapacitor | 1 | 0.68F 5.5V | V-type coin cell | ~19mm dia, 5mm pitch |
| Electrolytic capacitor | 1 | 100µF 16V | Radial through-hole | For transient handling |
| Ceramic capacitor | 1 | 100nF | Through-hole or 0805 | Filter cap across R2 |
| Resistor R1 | 1 | 10kΩ | Through-hole or 0805 | Voltage divider top |
| Resistor R2 | 1 | 10kΩ | Through-hole or 0805 | Voltage divider bottom |

**For 5 units: 5 of each passive above**
**Tip: Buy 10 of each passive — they're pennies and spares are useful**

---

## FEMALE HEADER SOCKETS (per unit)

These are what you solder to the carrier board.
The modules plug into them with their male header pins.

| Header | Qty | For | Notes |
|--------|-----|-----|-------|
| 1x8 female header socket | 2 | ESP32-C3 Super Mini | 2 rows of 8 = the MCU socket |
| 1x4 female header socket | 2 | GPS module + OLED | 4 pins each |
| 1x6 female header socket | 1 | SD card breakout | 6 pins |
| 1x8 female header socket | 1 | BMI160 breakout | 8 pins |

**For 5 units:**
- 1x8 female headers: 15 total (10 for MCU + 5 for BMI160)
- 1x4 female headers: 10 total (5 for GPS + 5 for OLED)
- 1x6 female headers: 5 total (5 for SD card)

**Tip: Buy a strip of 40-pin female header and cut to length
with side cutters. Much cheaper than buying individual sizes.
A pack of 10x 40-pin female header strips covers everything
and gives you plenty of spares. About £2-3 for 10 strips.**

---

## MALE HEADER PINS (if not included with modules)

Some breakout modules come with male header pins already
soldered. Others ship with loose pins you need to solder
yourself. Check what your specific modules include.

If you need them:
- 40-pin male header strips (same as female — cut to length)
- 2-3 strips covers all modules for 5 units

---

## MOUNTING HARDWARE

| Item | Qty per unit | Notes |
|------|-------------|-------|
| M2 nylon standoff kit | — | Assorted lengths (6/8/10/12mm) |
| M3 nylon standoff kit | — | For board-to-enclosure mounting |

**Buy 1 assorted M2 kit + 1 assorted M3 kit.
A single kit (typically 100-300 pieces) covers all 5 units.
About £3-5 each on Amazon.**

---

## PCB

| Item | Qty | Notes |
|------|-----|-------|
| Carrier board PCB | 5 | Order from JLCPCB via EasyEDA |
| | | 5 boards minimum order ~$2 + shipping |
| | | 2-layer, 1.6mm FR4, 60x50mm approx |

---

## CABLES & MISC

| Item | Qty | Notes |
|------|-----|-------|
| USB-C cable | 5 | For car power — one per unit |
| Car USB adapter | 5 | 5V USB car charger (or use existing) |
| 2.4GHz WiFi antenna + U.FL pigtail | Optional | Not required for the standard Super Mini build |

---

## TOOLS NEEDED (one-time)

| Tool | Notes |
|------|-------|
| Soldering iron | 25-40W with fine tip |
| Solder wire | 0.8mm 60/40 or lead-free |
| Side cutters | For cutting header strips |
| Wire strippers | If using through-hole passives |
| Multimeter | For checking connections |
| Breadboard + jumper wires | For firmware testing before PCB |
| Calipers | For measuring standoff heights |

---

## ESTIMATED COST PER UNIT

| Category | Approx Cost |
|----------|-------------|
| ESP32-C3 Super Mini | £2-3 |
| RushFPV GNSS Pro (u-blox M10050) | £15-25 |
| GY-BMI160 | £2-3 |
| SSD1315 OLED | £2-3 |
| SD card breakout module | £1-2 |
| Lexar 32GB micro SD (from 5-pack) | £10 |
| Supercapacitor 0.68F | £1-2 |
| Passives (caps, resistors) | £1 |
| Female headers | £1 |
| Standoffs | £1 |
| PCB (5 boards shared cost) | £1-2 |
| USB-C cable | £1-2 |
| **Total per unit** | **£38-56** |

The GPS module is by far the biggest cost. Everything else
is relatively cheap. The one-time tool cost is separate.

---

## WHERE TO BUY

| Source | Best for |
|--------|----------|
| AliExpress | ESP32-C3, BMI160, OLED, SD breakout, GPS module, supercap, headers, passives |
| Amazon UK | Micro SD cards (Lexar 5-pack), standoff kits, USB cables, tools |
| JLCPCB | PCB fabrication (order via EasyEDA) |
| Local electronics shop | Emergency spares, soldering supplies |

**AliExpress shipping is typically 2-3 weeks to UK.
Order modules first, work on firmware while waiting.**

---

## ORDER CHECKLIST (for 5 units)

[ ] 5x ESP32-C3 Super Mini
[ ] 5x RushFPV GNSS Pro (u-blox M10050)
[ ] 5x GY-BMI160 breakout board
[ ] 5x SSD1315 0.96" OLED (4-pin I2C)
[ ] 5x Micro SD card breakout (6-pin SPI)
[ ] 1x Lexar 32GB micro SD 5-pack
[ ] 5x 0.68F 5.5V supercapacitor (V-type)
[ ] 10x 100µF 16V electrolytic capacitor
[ ] 10x 100nF ceramic capacitor
[ ] 10x 10kΩ resistor
[ ] 10x 10kΩ resistor (×2 — used for both R1 and R2; one value covers both)
[ ] 10x 40-pin female header strips
[ ] 3x 40-pin male header strips (if modules don't include)
[ ] 1x M2 nylon standoff assortment kit
[ ] 1x M3 nylon standoff assortment kit
[ ] 5x USB-C cables
[ ] 5x PCBs (from JLCPCB)
[ ] 1x Breadboard + jumper wires (for prototyping)
