# SD Card Debugging Findings

## Summary

The logger currently has a reproducible SD-card write failure on the `test1` hardware.

Reads and mount operations succeed, but file creation/write operations fail on-device. This failure was reproduced through multiple software layers, which makes an application-level bug unlikely. The strongest remaining suspects are the SD interface hardware path, the breakout/socket/module, or an unusual low-level mount/write-state issue.

## Confirmed Working

- SD card mount succeeds.
- Directory existence checks succeed.
- Directory creation for `/<device-id>/log` succeeds.
- The logger can detect and enumerate the SD-backed directory structure.
- GPS runs cleanly when SD activity is fully removed or disabled after failure.

## Confirmed Failing

- Creating a new log file under `/sd/test1/log/...` fails.
- Creating a tiny probe file also fails.
- The failure is not specific to the encrypted log filename.
- The failure is not specific to nested paths.

These all failed with:

```text
errno=22 (Invalid argument)
```

## Key Runtime Symptoms

Before hardening:

- Failed SD operations caused:
  - `gpsFresh` collapse
  - `nonUbx` / `cksumErr` increases
  - junk `sig` / `sigHex`
  - `loopMs` spikes into multi-second territory

After hardening:

- SD open failures are rate-limited.
- After repeated failures, SD logging is disabled for the session.
- GPS recovers and remains clean once SD access stops.

This mitigation works, but it is only containment, not a logging fix.

## Software Paths Tested

The same create/write failure was reproduced through all of these paths:

1. Arduino `SD.open(..., FILE_WRITE/FILE_APPEND)`
2. Mounted VFS `fopen(..., "wb")`
3. Mounted VFS `open(..., O_CREAT | O_TRUNC | O_WRONLY)`
4. Explicit ESP-IDF `SDSPI + FATFS` mount under a separate mount point (`/sd_idf`)

This makes a logger bug or Arduino-wrapper bug unlikely.

## Path Variants Tested

All of these failed:

- `/sd/boot_probe.tmp`
- `/sd/test1/boot_probe.tmp`
- `/sd/test1/log/boot_probe.tmp`

Equivalent explicit ESP-IDF mount-point paths also failed:

- `/sd_idf/boot_probe.tmp`
- `/sd_idf/test1/boot_probe.tmp`
- `/sd_idf/test1/log/boot_probe.tmp`

This rules out:

- log filename/path construction issues
- nested-directory-only bugs
- `countUnsyncedFiles()` as the cause of the write failure itself

## Speed Tests

Tested SD probing at:

- `4 MHz`
- `400 kHz`

Result:

- Mount succeeded at both speeds.
- File creation still failed with `EINVAL` at both speeds.

So this is not just a high-speed SPI margin issue exposed at `4 MHz`.

## Card / Filesystem Findings

- The same card is writable on a PC.
- A fresh format did not fix on-device file creation.
- Mount still succeeds on the device after fresh format.

This makes simple FAT corruption less likely.

## What Was Ruled Out

Likely ruled out:

- application-layer logger logic
- GPS parser logic
- directory-path depth issue
- Arduino `SD` wrapper specifically
- `fopen()` vs `open()` API differences
- simple “bad filename” behavior
- simple “format the card again” fix

Not ruled out:

- SD breakout/module hardware issue
- socket/contact problem
- partial wiring issue, especially write-side path (`MOSI/CMD`, `CS`)
- unusual low-level mount/write-state issue in the hardware interface

## Hardware Interpretation

Because mount and directory operations work but every create/write path fails, the most plausible hardware-side explanations are:

- a breakout board or socket issue
- a partial interface problem that still allows card init/metadata reads
- write-side signal/wiring problems, especially around:
  - `CS`
  - `MOSI/CMD`
  - socket pin numbering / continuity

A totally wrong SD pinout is less likely, but a partially bad write-side path is still plausible.

## Breakout Board Assessment

The investigation increasingly points away from firmware and toward the SD hardware path. A microSD breakout board remains a strong suspect, especially if it is a generic module of unknown design quality.

Practical recommendation from the investigation:

- test a known-good, documented breakout board
- prefer simple 3.3V-native designs from reputable vendors
- avoid generic 5V/level-shifted Arduino-style SD modules

## Firmware Changes Made During Investigation

These were implemented to protect GPS operation while debugging:

- runtime `countUnsyncedFiles()` removed from the active logging loop
- runtime SD free-space query removed from the active logging loop
- SD open failures throttled with retry backoff
- repeated SD failures disable SD logging for the rest of the boot session
- boot-time writeability probe added

These changes are useful even if the underlying hardware issue remains, because they stop SD failures from poisoning GPS runtime.

## Current Diagnostic Mode

At the end of the investigation, firmware was temporarily switched into a dedicated SD write-only test mode:

- no normal logger flow
- no GPS/runtime loop activity used for the test result
- explicit low-level SD write probes only

This mode is for diagnosis and is not the intended production behavior.

## Recommended Next Steps

1. Validate the SD hardware path.
   - check breakout board quality
   - verify socket/module design
   - continuity-check `CS`, `CLK`, `MOSI/CMD`, `MISO/DAT0`

2. Test a known-good breakout board.
   - ideally a documented 3.3V-native board from a reputable vendor

3. Keep the runtime SD hardening.
   - even after hardware is fixed, the active GPS loop should avoid directory scans and non-essential SD filesystem work

4. Once alternate hardware is available, rerun the explicit write-only probe first.
   - if that passes, return to normal logging tests

## Validation Plan When the Replacement Breakout Arrives

When a known-good replacement breakout board arrives, the recommended validation sequence is:

1. Start with the dedicated SD write-only probe firmware.
   - Do not jump straight into full logger mode.
   - First confirm that the replacement hardware can create/write probe files successfully.

2. Look for a clean pass.
   - Desired result:
     - `SD write probe result: PASS`
   - If this does not pass, stop and treat it as a continuing hardware/interface problem.

3. If the write-only probe passes, restore normal firmware.
   - Re-enable the normal boot/runtime path.
   - Keep the SD hardening changes in place.

4. Run a short real logging test.
   - Confirm:
     - the log file is created
     - log writes succeed
     - GPS remains clean during SD activity
     - `openFail` stays at `0`
     - `nonUbx` / `cksumErr` do not spike because of logging

5. If the replacement breakout passes both probe mode and real logging, treat it as the reference design for the remaining units.

## Bottom Line

The logger software has been tested through several layers and no longer appears to be the main problem. The evidence now points primarily to the SD hardware/interface path, especially the breakout/socket/module side, rather than to the application logic.

---

## Version 2: Resolved Findings After Wiring Fix And SD Path Cleanup

This section supersedes the conclusions above. The earlier sections are kept as a historical record of the investigation before the wiring fault was found and before the SD access path was simplified.

## Updated Summary

The original SD-card failure on `test1` turned out to be a combination of:

1. a wiring error in the SD interface during bench testing
2. a misleading firmware diagnostic path in the main repo that mixed multiple SD access layers

Once the wiring was corrected, a standalone Arduino SD smoke test succeeded with the same ESP32-C3, SD card, and breakout. After the repo was simplified to use a single Arduino `SD` path for runtime decisions, normal SD initialization also succeeded in the main firmware.

## Updated Root Cause

### Hardware cause

The physical SD wiring was wrong during the earlier investigation.

This explains the earlier symptoms such as:

- `sdmmc_card_init failed (0x107)`
- `ESP_ERR_TIMEOUT`
- early `cmd=0x00` failures in the standalone SD tests before the wiring fix

After correcting the wiring, the standalone SD test passed end-to-end.

### Firmware cause

After the wiring was fixed, the repo still appeared to fail because the diagnostic code was not using a single consistent SD stack.

The repo had:

- the normal Arduino `SD` path for real storage operations
- an extra ESP-IDF SDSPI/VFS probe path for diagnostics
- a boot writeability probe that could report failure even when the real SD path was otherwise usable

This created false-negative SD results in the repo even though the underlying hardware path was working.

## What Finally Proved The Hardware Was Good

A completely separate standalone PlatformIO Arduino project was created with only:

- `platformio.ini`
- `src/main.cpp`

That standalone test used:

- `SPI.begin(...)`
- `SD.begin(...)`
- `SD.open(...)`
- write
- readback
- delete

With corrected wiring, it produced a full pass:

```text
Standalone Arduino SD smoke test
PASS: SD.begin
PASS: write
PASS: readback
PASS: delete
SD smoke test result: PASS
```

That proved:

- the SD card was good
- the Adafruit breakout was good
- the ESP32-C3 board was good
- the chosen SPI pins could work
- the physical SD path was no longer the limiting issue

## What Was Misleading In The Repo

The repo originally mixed SD access styles:

1. Arduino `SD.begin` / `SD.open`
2. explicit ESP-IDF SDSPI mount under `/sd_idf`
3. POSIX/VFS open paths used for diagnostics

That mixed approach produced confusing results:

- `SD.begin()` could succeed
- directory creation could succeed
- but a diagnostic probe would still fail and report SD as unusable

The probe was therefore not a reliable gate for runtime SD availability.

## Final Firmware Direction

The repo was simplified to use one SD stack for runtime decisions:

- Arduino `SD` only

The following changes were made:

- removed the ESP-IDF SDSPI probe from active boot/test flow
- removed the extra IDF-only SD probe function from the storage module
- stopped using the boot probe as an authoritative gate for disabling SD
- kept SD init and directory creation as the real boot checks
- confirmed normal SD init works in the main firmware at `4 MHz`

## Final Confirmed Working State

In the main repo firmware, after the cleanup:

- `SD init succeeded at 4000000 Hz`
- `SD card OK`
- `/logs directory OK`

This confirms the SD initialization path is now healthy in the main app.

## Updated What Was Ruled Out

Ruled out by the end of the investigation:

- SD card media failure
- breakout board failure
- ESP32-C3 board failure
- generic SPI pin incompatibility
- a pure hardware inability to write to SD
- the original suspicion that `4 MHz` itself was inherently broken

Also ruled out as the primary cause:

- log filename/path construction issues
- nested-directory-only bugs
- encryption filename specifics

## Lessons Learned

- Fix hardware certainty first. The wrong wiring invalidated a large part of the earlier software interpretation.
- Use a completely standalone minimal test when repo/framework complexity is in doubt.
- Do not mix multiple SD stacks for diagnostics unless there is a very strong reason.
- Do not let a weak or framework-sensitive boot probe permanently disable SD logging if the real runtime path is different.

## Updated Bottom Line

The SD issue was not one single bug.

The original blocker was a wiring mistake.
The remaining confusion after wiring was fixed came from the repo’s mixed SD diagnostic paths.

With corrected wiring and a single Arduino SD path, the main firmware now initializes the SD card successfully and proceeds through normal boot.

---

## Version 3: Final Root Cause - FatFs Long Filename Support

This section supersedes the earlier hardware/module conclusions. The final failure was software configuration, not the microSD module.

## Final Summary

The logger could mount the SD card and create directories, but failed to create real log files because the mixed Arduino + ESP-IDF build had FatFs long filename support disabled:

```text
CONFIG_FATFS_LFN_NONE=1
```

That configuration allows short 8.3 filenames such as `literal.txt` or `smoke.txt`, but rejects long filenames such as:

- `boot_probe.tmp`
- `open_probe.tmp`
- `2026-01-01-00-b00000001.logenc`

This explained why simple standalone SD tests could pass while the real logger failed at `fopen(/sd/test1/log/...logenc)`.

## Final Fix

FatFs long filename support was enabled for the ESP-IDF build:

```text
# CONFIG_FATFS_LFN_NONE is not set
CONFIG_FATFS_LFN_STACK=y
CONFIG_FATFS_MAX_LFN=128
```

After rebuilding with this config, long filename probes passed:

```text
probe path result: path='/sd/boot_probe.tmp' ok=1
probe path result: path='/sd/test1/boot_probe.tmp' ok=1
probe path result: path='/sd/test1/log/boot_probe.tmp' ok=1
SD write probe result: PASS
```

## Production Firmware Validation

With normal `test1` firmware on the PCB:

```text
SD init succeeded at 4000000 Hz
SD card OK
/logs directory OK
Logging to: /test1/log/2026-01-01-00-b00000002-c001.logenc
writes=10/10 openFail=0 writeFail=0
```

This confirms:

- long `.logenc` paths now create successfully
- runtime logging works
- `openFail` stays at `0`
- `writeFail` stays at `0`
- GPS and IMU continue running while SD logging is active

## Old SD Module Retest

The original/old SD card module was reinstalled on the PCB after the LFN fix.

It also passed:

```text
SD init succeeded at 4000000 Hz
SD card OK
/logs directory OK
Logging to: /test1/log/2026-01-01-00-b00000005.logenc
writes=10/10 openFail=0 writeFail=0
```

This strongly indicates the old SD module was not the root cause. The earlier module suspicion was caused by the software configuration issue plus misleading short-filename diagnostics.

## Boot Counter Collision Fix

During repeated reflashing, NVS boot counters reset while old log files remained on the SD card. This caused the logger to choose a previously used encrypted filename and then refuse to append, correctly protecting against CTR/HMAC reuse:

```text
openLogFile: non-empty file ... refusing to append
```

A collision-safe log path helper was added. It keeps the normal boot-session filename when free, and adds a compact suffix when needed:

```text
/test1/log/2026-01-01-00-b00000002-c001.logenc
```

This preserves the no-append safety rule while allowing reused SD cards and reflashed NVS partitions to boot cleanly.

## What Actually Happened

The investigation had three distinct phases:

1. Early wiring and diagnostic issues made hardware look suspicious.
2. Standalone SD tests passed because they used short 8.3 filenames.
3. The real logger failed because production `.logenc` filenames require FatFs LFN support.

The decisive boundary test was:

- `SD.open("/literal.txt", FILE_WRITE)` passed
- `SD.open("/string_probe.tmp", FILE_WRITE)` failed
- build config showed `CONFIG_FATFS_LFN_NONE=1`
- enabling LFN made both probe and real logging pass

## Remaining Separate Issue

WiFi sync showed socket upload failures during the same test runs:

```text
Sync socket write failed
```

That is separate from local SD logging. Local SD writes continued successfully at `10/10` after the sync failure.

## Final Bottom Line

The SD logging failure was caused by FatFs long filename support being disabled in the ESP-IDF build.

The old SD card module works. The PCB SD path works. The card works. Runtime logging now works with long encrypted log filenames.
