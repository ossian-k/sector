# GPS Module Compatibility Investigation

Date: 2026-03-29

## Summary

> **Historical note:** This page records a module-specific compatibility investigation from March 2026. It is useful as fallback/debug context, but it is not the canonical source of truth for the current production GPS configuration. The live production settings come from `src/embedded/config.h`.

An installed GPS module advertised as a u-blox `NEO-M8N` did not behave like a normal M8N during boot-time UBX configuration.

Observed symptoms:

- `UBX-MON-VER` never produced a usable response at `9600`, `38400`, or `115200`.
- Runtime behavior at `115200` was intermittent: some short runs worked, but repeated and longer tests failed to configure reliably.
- Before recovery, the parser sometimes saw long runs of `0x00` bytes on the GPS UART.
- The module consistently refused `CFG-MSG disable NMEA-TXT`, and occasional `$GNTXT...` status messages were observed.
- Watchdog full reinit could sometimes recover the module into a usable state.

Conclusion:

- This module should be treated as non-standard, counterfeit, or otherwise incompatible with the intended `115200 10Hz UBX` operating mode.
- A later TS100-specific sweep and passive NMEA capture showed that this module family should still be treated as a `9600` control-path receiver despite conflicting vendor claims about `38400`.
- At the time of this investigation, the recommended compatibility mode for this module family was `9600 10Hz UBX-NAV-PVT`.
- `9600 5Hz UBX-NAV-PVT + UBX-NAV-DOP` remained the lower-stress fallback if runtime instability reappeared.

## Investigation Notes

### 1. Initial protocol audit

The firmware GPS path was traced in `src/embedded/gps.cpp`.

Findings:

- `UBX-NAV-PVT` parsing matches the expected 92-byte payload layout.
- `UBX-NAV-DOP` parsing matches the expected 18-byte payload layout.
- `CFG-RATE` and `CFG-MSG` packet construction was correct.
- A runtime port configuration issue was identified and corrected during investigation:
  the firmware had been leaving UART output as `UBX+NMEA` rather than `UBX-only`, which allowed non-UBX traffic such as `GNTXT` to appear on the line.

### 2. UART corruption instrumentation

Additional diagnostics were added to the GPS path:

- printable non-UBX prefix capture
- raw non-UBX hex prefix capture
- `sync2` mismatch count
- explicit `zero_bytes` count
- current configured GPS UART baud in the 1Hz debug line

This made it possible to distinguish:

- real NMEA/TXT chatter
- general garbage
- repeated null-byte streams

### 3. Observed bad-state behavior

The most important early observation was that the module often produced:

- no `NAV-PVT`
- no `NAV-DOP`
- very large `nonUbx` counts
- `sigHex='00 00 00 00 00 00 00 00'`

This was not a normal baud-mismatch signature. It looked more like the module or UART path was stuck producing null bytes.

### 4. `MON-VER` probing

`UBX-MON-VER` probing was added temporarily and then removed after testing.

Results:

- poll timed out at `9600`
- poll timed out before config
- poll timed out after config at `115200`
- poll timed out during watchdog reinit attempts

Interpretation:

- the module does not provide a usable `MON-VER` response in-system
- this is abnormal for a healthy genuine M8N, but by itself does not mathematically prove counterfeiting

Because the probe was not helping stabilize operation, it was removed.

### 5. Isolation tests

Isolation steps were performed:

- IMU disabled
- WiFi/sync disabled
- SD effectively removed from the GPS-side investigation
- additional bulk capacitance added across GPS power input

These steps reduced confounding factors but did not restore reliable `MON-VER` or reliable `115200` operation.

### 6. Capability sweep

A dedicated GPS capability sweep mode was added to the firmware to test specific configuration profiles over controlled observation windows.

The sweep logged, per profile:

- whether required configuration steps succeeded
- configured runtime baud
- fresh GPS update count
- valid-fix sample count
- max satellites seen
- `NAV-PVT` and `NAV-DOP` message counts
- non-UBX, zero-byte, checksum, and overlength counters

### 7. Final sweep results

The decisive final sweeps used 60-second windows on the relevant profiles.

Results:

- `9600_5Hz_PVT_DOP`
  - `configured=1`
  - repeated stable result
  - example final run: `fresh=299`, `pvt=299`, `dop=299`
  - fix acquired
  - mostly clean stream
  - occasional single `$GNTXT...ANTSTATUS...` burst observed
- `9600_10Hz_PVT`
  - `configured=1`
  - repeated clean result in controlled sweep runs
  - example final run: `fresh=575`, `pvt=575`
  - fix acquired
  - this remains the preferred higher-rate retry mode for the PCB
- `9600_10Hz_PVT_1Hz_DOP`
  - `configured=0`
  - hard failure
- `9600_10Hz_PVT_1Hz_DOP`
- `9600_10Hz_PVT_DOP`
  - previously failed
- `38400_5Hz_PVT_DOP`
  - failed repeatedly
- `38400_10Hz_PVT`
  - failed repeatedly
- `38400_10Hz_PVT_DOP`
  - failed repeatedly
- `38400_10Hz_PVT_1Hz_DOP`
  - failed repeatedly
- `115200_5Hz_PVT`
  - failed repeatedly
- `115200_10Hz_PVT`
  - short-run success observed earlier, but not repeatable over longer runs
- `115200_10Hz_PVT_DOP`
  - short-run success observed earlier, but not repeatable over longer runs

### 7b. TS100-specific follow-up

After the original investigation, an installed module believed to be a RadioLink `TS100 V2.0` was tested directly.

Vendor documentation was inconsistent:

- some TS100 V2.0 pages claimed default `NMEA` at `38.4K`
- a TS100 V2.0 manual also claimed `9.6K`
- the module itself had a `2019` QC sticker, which did not align cleanly with the marketed V2.0 timeline

Bench results on this module:

- passive NMEA monitoring showed clean default-looking NMEA traffic including:
  - `$GNRMC`
  - `$GNVTG`
  - `$GNGGA`
  - `$GNGSA`
  - `$GPGSV`
  - `$GLGSV`
  - `$GNGLL`
  - `$GNTXT,01,01,02,ANTSTATUS=...`
- `UBX-MON-VER` still produced no usable response at `9600`, `38400`, or `115200`
- capability sweeps showed:
  - `9600_1Hz_PVT` stable
  - `9600_5Hz_PVT_DOP` stable
  - `9600_10Hz_PVT` stable
  - `9600_10Hz_PVT_DOP` failed
  - all tested `38400_*` profiles failed
  - all tested `115200_*` profiles failed

Interpretation:

- the passive/default behavior may present as NMEA
- the reliable host control path is still `9600` UBX configuration
- this does not prove the exact silicon identity of the module
- for firmware purposes, the module should be treated as a `9600` receiver, not a `38400` or `115200` receiver

### 8. Full-system isolation matrix

To determine why controlled GPS-only sweeps passed while the normal firmware still corrupted the UART, a subsystem matrix was run on the same breadboard hardware.

Results:

- `GPS only`
  - clean
- `GPS + SD`
  - clean
- `GPS + display`
  - clean
- `GPS + IMU`
  - clean
- `GPS + SD + IMU`
  - clean
- `full system (display connected)`
  - UART corruption reproduced

Observed corruption signature in the failing full-system case:

- non-UBX byte bursts
- repeated `0x00` bytes
- UBX checksum failures
- occasional parser resets via the watchdog

The decisive confirmation was a physical test:

- same full-runtime firmware
- same GPS, SD, and IMU activity
- OLED module physically unplugged
- corruption disappeared completely

Interpretation:

- the GPS protocol and chosen `9600 10Hz PVT` mode were not the root cause
- the OLED module or its connected runtime path is the trigger on the current breadboard setup
- the most likely mechanism is hardware-level electrical interaction:
  - power rail disturbance
  - grounding/layout weakness
  - OLED-related I2C activity tipping a marginal breadboard setup into GPS UART corruption

### 8. Breadboard runtime follow-up

Later full-runtime testing on the breadboard changed the practical recommendation:

- `9600 10Hz PVT` continued to show intermittent corruption in normal operation, even after software-side cleanup
- adding a local `100 nF` ceramic capacitor very close to GPS `VCC/GND` materially improved behavior
- with that capacitor fitted, `9600 5Hz PVT+DOP` ran stably in normal mode with:
  - IMU enabled
  - display enabled
  - SD logging enabled
  - normal `10 Hz` record writes retained

This strongly suggests the module is unusually sensitive to supply or breadboard noise.

### 9. Super-safe fallback mode

An additional low-stress runtime test was performed with:

- GPS ingress reduced to `9600 1Hz UBX-NAV-PVT`
- normal `10 Hz` log writes retained
- the logger carrying forward the last parsed GPS fix on non-fresh ticks instead of zeroing GPS fields

Observed behavior:

- `nonUbx=0`
- `zero=0`
- `cksumErr=0`
- `overlen=0`
- loop timing improved materially, with the loop no longer obviously overloaded

This mode is therefore the current breadboard-safe fallback when higher GPS update rates prove unstable.

## Final Recommendation

Use on the investigated breadboard/module combination:

- UART baud: `9600`
- Navigation rate: `10 Hz`
- Messages enabled:
  - `UBX-NAV-PVT`
- Disable OLED runtime service on the current breadboard hardware
- Do not switch to `38400`
- Do not switch to `115200`

Reasoning:

- this was the highest-rate mode that remained clean and repeatable in the later TS100-targeted sweeps
- it keeps the intended `10 Hz` GPS ingress without depending on failing `38400` or `115200` paths
- it matches the actual controllable behavior observed on the installed module better than the conflicting vendor documentation
- full-system corruption disappeared when the OLED module was removed, so display runtime should remain disabled until the hardware issue is addressed

Fallback mode if runtime instability reappears:

- `9600 5Hz UBX-NAV-PVT + UBX-NAV-DOP`

For the canonical current production configuration, defer to `src/embedded/config.h` and the main [Specification](./Specification.md).

Reasoning:

- it remained clean in the compatibility sweeps
- it preserves `hdop` while reducing ingress load
- it is the best lower-stress fallback below `9600 10Hz PVT`

Rejected options:

- any `38400` runtime mode on this module
- any `115200` runtime mode on this module
- `9600 10Hz UBX-NAV-PVT + UBX-NAV-DOP`
- `9600 10Hz UBX-NAV-PVT + 1Hz UBX-NAV-DOP`

## Practical Guidance

For suspect modules of this class:

- prioritize repeatability over peak success
- prefer a compatibility mode rather than assuming genuine M8N behavior
- do not rely on `MON-VER` for identification if it is unresponsive in-system
- tolerate failure to disable `NMEA-TXT` if the actual runtime stream remains otherwise clean

## Follow-up

Recommended firmware changes after this investigation:

- disable diagnostic sweep mode
- set production mode to `9600 10Hz PVT`
- disable OLED runtime service by default on the breadboard build
- keep `9600 5Hz PVT+DOP` available as the fallback mode
- remove the `38400` and `115200` baud switches from the normal path when operating in compatibility mode
- remove temporary `MON-VER` probing from the normal boot path

The diagnostic sweep code has been retained in the firmware behind a build flag.

- Default production builds now leave sweep mode disabled.
- To rerun the preserved compatibility sweep, use PlatformIO environment `gps_capability_sweep`.
- Sweep window length is controlled by `GPS_DIAGNOSTIC_WINDOW_MS`.
