# GPS Data Logger — Carrier Board Connection List
## For EasyEDA Schematic Entry
### v2.1 | March 2026
### ESP32-C3 Super Mini + BMI160 + SSD1315 OLED + RushFPV GNSS Pro (M10050)

---

## COMPONENTS TO PLACE

### MCU Socket
- J1: 2x8 Female Header (for ESP32-C3 Super Mini)
  Pin pitch: 2.54mm, row spacing: ~15.2mm (verify with your board)

### Module Connectors
- J2: 1x4 Female Header — GPS module (RushFPV GNSS Pro / M10050): VCC, GND, TX, RX
- J3: 1x6 Female Header — SD card breakout: VCC, GND, CS, MOSI, MISO, CLK
- J4: 1x8 Female Header — BMI160 (GY-BMI160): VCC, GND, SCL, SDA, (4x NC)
- J5: 1x4 Female Header — SSD1315 OLED: VCC, GND, SCL, SDA

### Passive Components
- C1: 0.68F 5.5V Supercapacitor (V-type coin cell, ~19mm dia, 5mm pitch)
- C2: 100µF 16V Electrolytic Capacitor (radial)
- C3: 100nF Ceramic Capacitor
- R1: 10kΩ Resistor (0805 SMD or through-hole)
- R2: 10kΩ Resistor (0805 SMD or through-hole)

### Mounting Hardware
- 4x M3 through-holes for carrier board corner mounting
- M2 through-holes for each breakout module standoff (see below)

---

## NET LIST — Every connection, pin by pin

### Power Rail: 3V3
Source: ESP32-C3 pin "3V3"
Connect to:
  - J2 pin 1 (GPS VCC)
  - J3 pin 1 (SD VCC)
  - J4 pin 1 (BMI160 VCC)
  - J5 pin 1 (OLED VCC)

### Power Rail: GND
Source: ESP32-C3 pin "GND"
Connect to:
  - J2 pin 2 (GPS GND)
  - J3 pin 2 (SD GND)
  - J4 pin 2 (BMI160 GND)
  - J5 pin 2 (OLED GND)
  - C1 negative terminal
  - C2 negative terminal
  - R2 bottom terminal
  - C3 bottom terminal

### Power Rail: 5V
Source: ESP32-C3 pin "5V"
Connect to:
  - C1 positive terminal
  - C2 positive terminal
  - R1 top terminal

### GPS UART (left side of board)
  - J2 pin 3 (GPS TX) → ESP32-C3 GPIO 20 — UART0 RX
  - J2 pin 4 (GPS RX) → ESP32-C3 GPIO 21 — UART0 TX

### SD Card SPI (right side of board — traces route under MCU)
  - J3 pin 3 (SD CS)   → ESP32-C3 GPIO 7
  - J3 pin 4 (SD MOSI) → ESP32-C3 GPIO 6
  - J3 pin 5 (SD MISO) → ESP32-C3 GPIO 5
  - J3 pin 6 (SD CLK)  → ESP32-C3 GPIO 4

### BMI160 I2C (left side of board, 8-pin breakout)
  - J4 pin 1 (VCC) → 3V3 rail
  - J4 pin 2 (GND) → GND rail
  - J4 pin 3 (SCL) → ESP32-C3 GPIO 1 (shared I2C bus)
  - J4 pin 4 (SDA) → ESP32-C3 GPIO 0 (shared I2C bus)
  - J4 pin 5 (XDA) → No connect
  - J4 pin 6 (XCL) → No connect
  - J4 pin 7 (ADO) → No connect (floats to 0x68 default)
  - J4 pin 8 (INT) → No connect (main-loop polling, not interrupt)

### SSD1315 OLED I2C (left side of board)
  - J5 pin 1 (VCC) → 3V3 rail
  - J5 pin 2 (GND) → GND rail
  - J5 pin 3 (SCL) → ESP32-C3 GPIO 1 (shared with BMI160)
  - J5 pin 4 (SDA) → ESP32-C3 GPIO 0 (shared with BMI160)

### Voltage Divider (Power Monitor)
  - R1 top terminal     → 5V rail
  - R1 bottom terminal  → Junction node "VDIV"
  - R2 top terminal     → Junction node "VDIV"
  - R2 bottom terminal  → GND
  - C3 top terminal     → Junction node "VDIV" (across R2)
  - C3 bottom terminal  → GND
  - Junction node "VDIV"→ ESP32-C3 GPIO 3

---

## ESP32-C3 SUPER MINI PIN MAPPING

Note: The C3 Super Mini has 16 pins total (2 rows of 8).
Match by GPIO number — verify against YOUR board's silkscreen.
GPIO 8 = WS2812-class RGB status LED data pin.
GPIO 9 = BOOT button — do not use.
GPIO 2 = strapping pin — avoid for general use.
USB serial uses native USB (GPIO 18/19 internal) — not broken out.

### Left Header (typical, top to bottom)
| Pin | Label   | GPIO | Connects To                |
|-----|---------|------|----------------------------|
| 1   | 5V      | —    | Supercap+, C2+, R1         |
| 2   | GND     | —    | All GND connections        |
| 3   | 3V3     | —    | GPS/SD/BMI/OLED VCC        |
| 4   | GPIO 0  | 0    | I2C SDA (BMI160 + OLED)    |
| 5   | GPIO 1  | 1    | I2C SCL (BMI160 + OLED)    |
| 6   | GPIO 2  | 2    | (unused — strapping pin)   |
| 7   | GPIO 3  | 3    | Voltage divider VDIV (ADC) |
| 8   | GPIO 4  | 4    | SD CLK                     |

### Right Header (typical, top to bottom)
| Pin | Label   | GPIO | Connects To                |
|-----|---------|------|----------------------------|
| 1   | GPIO 10 | 10   | Display switch input       |
| 2   | GPIO 9  | 9    | (BOOT button — do not use) |
| 3   | GPIO 8  | 8    | RGB status LED data        |
| 4   | GPIO 7  | 7    | SD CS                      |
| 5   | GPIO 6  | 6    | SD MOSI                    |
| 6   | GPIO 5  | 5    | SD MISO                    |
| 7   | GPIO 21 | 21   | GPS TX (UART0 TX)          |
| 8   | GPIO 20 | 20   | GPS RX (UART0 RX)          |

### I2C Bus Addresses
| Device  | Address | Shares bus with |
|---------|---------|-----------------|
| BMI160  | 0x68    | OLED            |
| SSD1315 | 0x3C    | BMI160          |

---

## PHYSICAL LAYOUT — Board Arrangement

Left side:     GPS (top), BMI160 (middle), OLED (bottom)
Centre:        ESP32-C3 Super Mini (socketed)
Right side:    SD card module
Bottom:        Supercap, electrolytic, voltage divider passives
Corners:       M3 mounting holes

Note: The C3 Super Mini is much smaller than the original
DevKit (~22.5mm x 18mm vs ~48mm x 28mm). The carrier
board can be significantly smaller — 60mm x 50mm may
be sufficient.

---

## MODULE MOUNTING — Standoff Guidance

### The problem
Each breakout module plugs into a single row of female header
pins along one edge. The far end is cantilevered. In a car
with vibration, this stresses solder joints over time.

### The solution: nylon standoffs
Add M2 through-holes on the carrier board aligned with mounting
holes on each breakout module.

### Standoff height
Female header socket height: ~8.5mm
Use 8mm M2 nylon standoffs (nearest standard size).

### How to measure mounting hole positions

CRITICAL: Do this with YOUR actual modules in hand.

For each breakout module:
  1. Plug into a female header so it sits at correct height.
  2. Measure from CENTRE of pin 1 to CENTRE of each mounting
     hole. Record X and Y distances.
  3. In EasyEDA, place the female header first, then place M2
     through-holes at measured offsets from pin 1.
  4. Print PCB layout at 1:1 on paper. Place actual module on
     printout to verify alignment before ordering.

### BMI160 (GY-BMI160, 8-pin)
  - Board: approx 21mm x 16mm
  - Pin row along left edge
  - Two mounting holes on right edge
  - Use BOTH standoffs

### RushFPV GNSS Pro / M10050 GPS
  - Varies by manufacturer
  - If mounting holes exist, add matching standoffs
  - If no holes, use 3M VHB foam tape under antenna end

### SD card breakout (6-pin SPI)
  - Many have no mounting holes
  - SD card slot adds rigidity to far end
  - Foam tape pad under slot end is usually sufficient

### SSD1315 OLED (4-pin)
  - Most 0.96" OLED boards have 2 mounting holes
  - Add matching M2 standoffs
  - OLED should face upward for dashboard visibility

### PCB standoff hole spec
  - Hole diameter: 2.2mm (for M2 screws)
  - Pad diameter: 4.0mm
  - Non-plated is fine
  - Keep 2mm from copper traces

---

## CARRIER BOARD MOUNTING

### Corner mounting holes
  - 4x M3 through-holes at PCB corners
  - Hole diameter: 3.2mm, pad diameter: 6.0mm
  - Inset from board edges: 4mm minimum

### Board size
  - 60mm x 50mm (compact) or 70mm x 55mm (comfortable)
  - 2-layer, 1.6mm FR4
  - Green solder mask, white silkscreen

---

## EASYEDA TIPS

1. Search for "ESP32-C3 Super Mini" in the library. If no
   exact match, use two 1x8 female headers spaced to match
   your board's row spacing (~15.2mm — measure yours).

2. For module connectors: 1x4 (GPS, OLED), 1x6 (SD), 1x8
   (BMI160). Label pins in schematic with function names.

3. Mark BMI160 no-connect pins (XDA, XCL, ADO, INT) with
   the X symbol in EasyEDA to suppress DRC warnings.

4. Supercapacitor: use generic radial capacitor footprint,
   ~19mm diameter, 5mm lead pitch. Ensure 10mm+ clearance
   radius from other components.

5. Keep C1 and C2 as close to the 5V and GND pins as
   possible to minimise trace resistance.

6. Route voltage divider (R1, R2, C3) close to GPIO 3 to
   minimise noise on the ADC sense trace.

7. SPI traces from SD card (right side) to GPIOs 4/5/6/7
   (left side) route on bottom copper layer under the MCU.

8. I2C traces to BMI160 and OLED can share a single pair
   of traces from GPIO 0/1 with a T-junction.

9. Add silkscreen labels: "GPS", "SD", "BMI160", "OLED",
   "PWR MON". Add "USB" arrow near the C3 USB-C port.

10. Print PCB at 1:1 scale on paper BEFORE ordering. Place
    all modules on printout to verify fit.

11. Add ground pour on bottom layer for EMI performance.

12. The OLED display should be positioned where it's visible
    when the unit is mounted on the dashboard — typically
    the top or front edge of the carrier board.
