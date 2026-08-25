#pragma once

// ── Pin Assignments ──────────────────────────────────────────────────
#define GPS_TX_PIN          20      // Dedicated UART RX — connect to GPS TX
#define GPS_RX_PIN          21      // Dedicated UART TX — connect to GPS RX
#define GPS_UART_NUM        1       // Keep GPS off UART0 to avoid collisions with debug Serial

#define SD_CS_PIN           0       // SPI Chip Select
#define SD_CLK_PIN          3       // SPI CLK
#define SD_MOSI_PIN         1       // SPI MOSI
#define SD_MISO_PIN         4       // SPI MISO
#define POWER_MONITOR_PIN   5       // Voltage divider ADC input on ESP32-C3 GPIO5 (ADC2)
#define I2C_SDA_PIN         6       // Shared I2C SDA (BMI160 + OLED)
#define I2C_SCL_PIN         7       // Shared I2C SCL (BMI160 + OLED)
#define STATUS_LED_PIN      8       // Optional RGB LED data pin
#define DISPLAY_SWITCH_PIN  10      // OLED enable/disable switch input
#define SD_INIT_DELAY_MS    250     // Power-up settle time before first CMD0
#define SD_RETRY_DELAY_MS   150     // Delay between re-init attempts

#define I2C_BUS_HZ          400000  // Shared I2C bus speed for IMU + OLED

#define STATUS_LED_COUNT    1
#define STATUS_LED_BRIGHTNESS 48    // 0-255; modest brightness for status use

// ── Power Monitor ADC ────────────────────────────────────────────────
// R1 = 10kΩ, R2 = 10kΩ → divider ratio 0.5 → V_gpio = V_rail × 0.5
// 11dB attenuation → 0–3.1V input range → 12-bit (0–4095)
#define POWER_R1_KOHM           10.0f       // Voltage divider top resistor (kΩ)
#define POWER_R2_KOHM           10.0f       // Voltage divider bottom resistor (kΩ)
#define POWER_DIVIDER_RATIO     (POWER_R2_KOHM / (POWER_R1_KOHM + POWER_R2_KOHM))
#define POWER_ADC_VREF          3.1f        // ADC reference voltage at 11dB attenuation (V)
#define POWER_ADC_MAX           4095        // 12-bit ADC full scale
#define POWER_ADC_ATTENUATION   ADC_11db    // 0–3.1V input range
#define POWER_LOSS_VOLTAGE      4.20f       // 5V rail voltage that triggers shutdown (V)
#define POWER_LOSS_THRESHOLD    ((int)((POWER_LOSS_VOLTAGE * POWER_DIVIDER_RATIO / POWER_ADC_VREF) * POWER_ADC_MAX))

// ── GPS Configuration ────────────────────────────────────────────────
#ifndef GPS_ISOLATION_MODE
#define GPS_ISOLATION_MODE  0       // 1 = bench test mode for subsystem isolation
#endif
#ifndef GPS_TEST_ENABLE_SD
#define GPS_TEST_ENABLE_SD  1       // Used only when GPS_ISOLATION_MODE is enabled
#endif
#ifndef GPS_TEST_ENABLE_DISPLAY
#define GPS_TEST_ENABLE_DISPLAY 1   // Used only when GPS_ISOLATION_MODE is enabled
#endif
#ifndef GPS_TEST_ENABLE_IMU
#define GPS_TEST_ENABLE_IMU 1       // Used only when GPS_ISOLATION_MODE is enabled
#endif
#define GPS_BAUD            115200  // Rush Pro control-path baud for initial contact
#define GPS_BAUD_HIGH       115200  // Runtime baud for production on Rush Pro
#ifndef GPS_DIAGNOSTIC_SWEEP_MODE
#define GPS_DIAGNOSTIC_SWEEP_MODE 0 // 1 = run capability sweep instead of normal GPS fix/logging flow
#endif
#ifndef GPS_DIAGNOSTIC_WINDOW_MS
#define GPS_DIAGNOSTIC_WINDOW_MS 60000 // Observation window per sweep profile
#endif
#define GPS_FIX_TIMEOUT_MS  300000  // 5 minute GPS fix timeout
#define MIN_SATELLITES      3       // Minimum satellites for valid fix
#define GPS_MAX_BYTES_PER_LOOP 1024 // Max UART bytes parsed per 100ms loop iteration
#define GPS_MAX_PARSE_MS_PER_LOOP 10 // Max milliseconds spent parsing GPS bytes per loop iteration
#define GPS_BAD_SECONDS_PARSER_RESET 5   // Consecutive bad GPS seconds before parser reset
#define GPS_BAD_SECONDS_FULL_REINIT 10   // Consecutive bad GPS seconds before full GPS reinit
#define GPS_RECOVERY_COOLDOWN_S 15       // Minimum seconds between GPS recovery actions

// ── IMU Configuration ────────────────────────────────────────────────
#define BMI160_I2C_ADDR     0x68
#define ACCEL_SAMPLE_RATE_HZ 50     // BMI160 internal ODR
#define ACCEL_FULL_SCALE_G  4       // +/-4G range
#define IMU_TIMING_DEBUG    0       // 1 = print per-call IMU read timing to Serial
constexpr bool LOG_RATE_DEBUG = true; // 1Hz loop-rate diagnostic print on Serial

// IMU axis remapping — permutation + sign flip
// ACCEL_*_AXIS: which raw device axis (0=X, 1=Y, 2=Z) maps to each vehicle axis
// ACCEL_*_SIGN: 1 or -1 to correct for reversed mounting
// Default values assume device X=forward, Y=lateral(right), Z=up — adjust after physical test.
#define ACCEL_FORWARD_AXIS   0
#define ACCEL_FORWARD_SIGN   1
#define ACCEL_LATERAL_AXIS   1
#define ACCEL_LATERAL_SIGN  -1
#define ACCEL_VERTICAL_AXIS  2
#define ACCEL_VERTICAL_SIGN  1
#define GYRO_FORWARD_AXIS    ACCEL_FORWARD_AXIS
#define GYRO_FORWARD_SIGN    ACCEL_FORWARD_SIGN
#define GYRO_LATERAL_AXIS    ACCEL_LATERAL_AXIS
#define GYRO_LATERAL_SIGN    ACCEL_LATERAL_SIGN
#define GYRO_VERTICAL_AXIS   ACCEL_VERTICAL_AXIS
#define GYRO_VERTICAL_SIGN   ACCEL_VERTICAL_SIGN
#define ACCEL_SAMPLES_PER_READ 5    // ~5 samples per 100ms FIFO read
#define ACCEL_SAMPLES_PER_SEC 50    // ~50 samples per second (10 reads)
#define GYRO_FULL_SCALE_DPS  2000.0f

// ── OLED Configuration ──────────────────────────────────────────────
#define OLED_I2C_ADDR       0x3C

// ── Sync Configuration ──────────────────────────────────────────────
#define WIFI_MAX_NETWORKS      10    // Maximum stored WiFi credential pairs
#define WIFI_CONNECT_TIMEOUT_MS 10000 // 10s WiFi connection timeout
#define SYNC_HTTP_TIMEOUT_MS   30000
#define SYNC_UPLOAD_BUFFER_SIZE 8192

// Pipelined (producer/consumer) upload: a background task pre-reads SD chunks
// while the main path writes the previous chunk to TLS, hiding SD-read latency
// behind network stalls. Set to 1 to enable (or pass -DSYNC_PIPELINED_UPLOAD=1).
#ifndef SYNC_PIPELINED_UPLOAD
#define SYNC_PIPELINED_UPLOAD 1
#endif
// Number of 8KB buffers in the upload pipeline ring (RAM = N * SYNC_UPLOAD_BUFFER_SIZE).
#ifndef SYNC_PIPELINE_BUFFERS
#define SYNC_PIPELINE_BUFFERS 4
#endif
// Producer (SD reader) task stack, bytes. FatFs reads need a few KB of headroom.
#ifndef SYNC_PIPELINE_TASK_STACK
#define SYNC_PIPELINE_TASK_STACK 4096
#endif

// Retired 2026-08-12: the opportunistic stationary-only "background sync"
// state machine (ENABLE_BACKGROUND_SYNC and its BACKGROUND_SYNC_*/STATIONARY_*
// knobs) is gone — ESP-NOW relay replaced it, it was compiled out on every
// shipping image, and it was the only thing that could have run an upload
// *during* logging. Removing it is what makes the shared upload/ESP-NOW
// buffer arena safe by construction rather than by convention. History is in
// git; do not reintroduce a during-logging upload path without re-reading
// HEAP_BUDGET_PLAN.md's arena section first. A per-tick SD budget scheme was
// drafted alongside this retirement but never wired in — the relay's actual
// per-tick bound is CLOSED_FILE_CAR_TICK_BUDGET_MS (below), and its per-tick
// frame cap is SD-clock-tiered via espnow_sync.cpp's framesForSelectedClock.

// ── Timing ──────────────────────────────────────────────────────────
#define LOOP_INTERVAL_MS    100     // 10Hz main loop
#define DISPLAY_UPDATE_INTERVAL 10  // Update display every 10th iteration (1Hz)
#define LOG_FLUSH_INTERVAL_MS 1000  // Flush open log file to SD at least once per second
#define SHUTDOWN_DISPLAY_HOLD_MS 200 // Keep shutdown screen up briefly after SD writes complete

// Temporary diagnostic load-shedding switches for GPS stability testing.
#ifndef GPS_TEST_DISABLE_SD_WRITES
#define GPS_TEST_DISABLE_SD_WRITES 0
#endif
#ifndef GPS_TEST_DISABLE_SD_UNSYNCED_QUERY
#define GPS_TEST_DISABLE_SD_UNSYNCED_QUERY 0
#endif
#ifndef GPS_TEST_DISABLE_SD_FREE_SPACE_QUERY
#define GPS_TEST_DISABLE_SD_FREE_SPACE_QUERY 1
#endif
#ifndef GPS_TEST_SKIP_FIX_WAIT
#define GPS_TEST_SKIP_FIX_WAIT 0
#endif
#ifndef GPS_TEST_DISABLE_DISPLAY_SERVICE
#define GPS_TEST_DISABLE_DISPLAY_SERVICE 0
#endif
#ifndef GPS_TEST_DISABLE_IMU_RUNTIME
#define GPS_TEST_DISABLE_IMU_RUNTIME 0
#endif
#ifndef SD_WRITE_ONLY_TEST_MODE
#define SD_WRITE_ONLY_TEST_MODE 0
#endif

// Bench-only fault-injection pauses (BENCH_TEST_CHECKLIST.md "Fault injection").
// 0 = compiled out entirely, zero cost on shipping builds. When set (e.g.
// -DBENCH_FAULT_PAUSE_MS=4000), each named checkpoint below prints
// "FAULT-INJECT: <name>" then waits up to this long before the operation it
// guards, giving a human (or a scripted DTR/RTS reset) a wide, repeatable
// window to interrupt power/reset exactly at that point. Never define this
// in a shipping build — it stalls the exact durability-sensitive operations
// it's testing.
//
// The wait polls isPowerLost() in short slices and returns the instant it
// sees a real power drop, rather than one long blocking delay(). A single
// multi-second delay() was tried first and caused two problems, both
// confirmed live on bench (2026-08-14): it starves handlePowerLoss()'s own
// voltage poll for the whole pause, so a power cut during the window got
// none of the graceful journal->HMAC->catalogue shutdown the hold-up
// supercap exists to enable — every cut looked like a worst-case blind cut
// even when the hardware could have supported better; and it starves the
// GPS UART's small hardware FIFO for seconds at a time even when nobody
// interrupts, corrupting the byte stream badly enough to need
// "GPS watchdog: parser reset". Slicing the wait and bailing out as soon as
// power loss is detected keeps both paths live and shrinks the starvation
// window to whatever it takes a human to react, not the full pause budget.
#ifndef BENCH_FAULT_PAUSE_MS
#define BENCH_FAULT_PAUSE_MS 0
#endif
#if BENCH_FAULT_PAUSE_MS
#include "power.h"
#define BENCH_FAULT_CHECKPOINT(name) do { \
    Serial.println("FAULT-INJECT: " name); \
    const unsigned long benchFaultDeadlineMs = millis() + (unsigned long)(BENCH_FAULT_PAUSE_MS); \
    while ((long)(millis() - benchFaultDeadlineMs) < 0) { \
        if (isPowerLost()) break; \
        delay(10); \
    } \
} while (0)
#else
#define BENCH_FAULT_CHECKPOINT(name) do {} while (0)
#endif

// ── Storage ─────────────────────────────────────────────────────────
#define LOG_DIR             "/logs"
#define LOG_EXTENSION       ".logenc"

// On-disk packed binary record size (storage.cpp).
//
// Record v3 is 56 bytes, down from v2's 68. See
// IMU_ORIENTATION_CORRECTION_PLAN.md for the field table.
//
// 56 is chosen over the 49 bytes the field removals alone would give, and the
// extra 7 bytes are not just the smoothness fields. lcm(56,16) = 112, so every
// SECOND record starts on an AES block boundary — where v2 managed every
// fourth and 49 would manage only every sixteenth. That matters concretely:
// any code that seeks by aligned record index and then derives a CTR counter
// from the byte offset needs `alignedIndex * RECORD_BYTES` to be an exact
// multiple of 16. At 56 with a 4-record alignment that holds (4 x 56 = 224 =
// 14 x 16); at 49 it does not, the counter silently desynchronises from the
// file offset, and every subsequent record decrypts to garbage with no error
// and no HMAC failure.
//
// Operationally the size increase is free: at 560 B/s a 512 KiB file fills in
// ~15.6 min and CLOSED_FILE_ROTATE_MAX_AGE_MS already forces rotation at 15,
// so files rotate on age under both designs and the cadence is unchanged.
// (The version byte itself is storage.cpp's RECORD_VERSION.)
#define RECORD_BYTES        56
// Overridable so bench sessions can shrink this for fast rotation-cycle
// iteration (e.g. -DCLOSED_FILE_ROTATE_PAYLOAD_BYTES="(52UL*1024UL)") without
// hand-editing and having to remember to revert this literal. The real
// 512 KiB is what performance-acceptance testing (BENCH_TEST_CHECKLIST.md)
// must run against.
#ifndef CLOSED_FILE_ROTATE_PAYLOAD_BYTES
#define CLOSED_FILE_ROTATE_PAYLOAD_BYTES (512UL * 1024UL)
#endif
#define CLOSED_FILE_ROTATE_MAX_AGE_MS    (15UL * 60UL * 1000UL)

// Number of concurrently open log-writer slots (storage.cpp LogWriterState).
// Slot 0 is the car's own log. The gateway's v3 relay receiver doesn't use
// LogWriterState at all (see storage.cpp's comment on the struct), so
// [env:gateway] leaves this at the default — just enough to compile.
#ifndef LOG_WRITER_SLOTS
#define LOG_WRITER_SLOTS    1
#endif

// Underlying VFS/FatFs open-file budget passed to SD.begin()'s max_files
// (storage.cpp initSD): must cover every LOG_WRITER_SLOTS writer plus the
// closed-file catalogue, its WAL, a CRC verification handle and an upload
// read handle, with margin. The Arduino SD library default (5) suits a car.
// [env:gateway] overrides this to 16 for five concurrent raw .part handles
// plus catalogue/WAL/CRC/upload operations (archive/CLOSED_FILE_SYNC_PLAN.md),
// which was confirmed live on 2026-08-14: a real backlog exhausted 8 and took
// the Wi-Fi catalogue's own SD.open() calls down with it.
#ifndef SD_MAX_OPEN_FILES
#define SD_MAX_OPEN_FILES   5
#endif

// Top of the SD SPI clock ladder (storage.cpp's kSdRetryHz). The ladder falls
// back to 4/1/0.4 MHz if the card fails to mount at this speed, so raising it
// is safe to try: a card that can't sustain the higher clock still mounts, and
// the "SD init succeeded at N Hz" line says which rung won.
#ifndef SD_MAX_CLOCK_HZ
#define SD_MAX_CLOCK_HZ     20000000
#endif

// How many times a single power cycle may restart into the SD qualification
// ladder to recover a wedged card (storage.h's sdRecovery* API). The plan
// mandates restarting rather than hot-remounting, so this is the only bound
// standing between a permanently dead card and a boot loop: past it the
// device settles for logging-disabled and keeps running everything else.
// The allowance is restored only by a complete seal-and-register cycle, so a
// card that works and then fails later still gets a fresh set of attempts.
#ifndef SD_RECOVERY_REBOOT_LIMIT
#define SD_RECOVERY_REBOOT_LIMIT 3
#endif

// ── Sync endpoint ────────────────────────────────────────────────────
// Base URL (e.g. https://sector.<your-subdomain>.workers.dev) is entered
// during device provisioning and stored in NVS — see NVS_KEY_SYNC_BASE_URL.
#define SYNC_AUTH_VERSION   "v1"
#define SYNC_AUTH_CONTEXT   "sector-sync-auth-v1"

// ── NVS Namespace ───────────────────────────────────────────────────
#define NVS_NAMESPACE       "sector"
#define NVS_KEY_DEVICE_ID   "device_id"
#define NVS_KEY_DEVICE_ID_ALT "device_id_alt"
#define NVS_KEY_SYNC_BASE_URL "sync_base_url"
#define NVS_KEY_WIFI_SSID   "wifi_ssid"
#define NVS_KEY_WIFI_PASS   "wifi_pass"
#define NVS_KEY_BOOT_COUNT  "boot_count"
#define NVS_KEY_SYNC_DATE   "sync_date"
#define NVS_KEY_SYNC_OFFSET "sync_offset"
#define NVS_KEY_CLOSED_FILE_CLEAN "cf_clean"
#define NVS_KEY_CLOSED_FILE_SWEEP_BOOT "cf_sweep_boot"
#define NVS_KEY_CLOSED_FILE_SWEEP_A "cf_sweep_a"
#define NVS_KEY_CLOSED_FILE_SWEEP_B "cf_sweep_b"

// ── ESP-NOW link ─────────────────────────────────────────────────────
// v2's live per-record wire format (ESPNOW_PROTO_VERSION, ESPNOW_FRAME_TYPE_*,
// header/ack byte layout) was removed with record v3 — the closed-file relay
// below has its own CLOSED_FILE_FRAME_* framing and none of the v2
// wire-format constants have a remaining code reference. Do not reintroduce
// them "for symmetry".
#define ESPNOW_MAX_FRAME_BYTES      CLOSED_FILE_DATA_MAX_BYTES
// Gateway-side inbound frame ring. Raised 8 -> 32 (2026-08-11): RxFrame is
// ~224B, so 32 slots is ~7KB — a car's backlog burst routinely overflowed an
// 8-slot ring against the gateway's ~10-30ms drain interval, and an overflow
// here *manufactures* the sequence gaps the rest of this system then has to
// recover from. Watch rxOverflow= in the gateway stats line.
#if GATEWAY_MODE
#define ESPNOW_RX_RING_SIZE         96
#else
#define ESPNOW_RX_RING_SIZE         32
#endif
#define ESPNOW_KEY_LEN              16    // AES-128 CCMP key (PMK/LMK), 32-char hex in NVS
#define ESPNOW_MAX_PEERS            5     // fleet size, gateway-side

// Closed-file relay protocol v3.  These frames deliberately have their own
// version byte: v2 was a live record stream and cannot safely be interpreted
// as a closed-file transfer.  Every multibyte integer is little-endian.
#define CLOSED_FILE_PROTO_VERSION          3
#define CLOSED_FILE_FRAME_BEGIN            0x10
#define CLOSED_FILE_FRAME_BEGIN_ACK        0x11
#define CLOSED_FILE_FRAME_DATA             0x12
#define CLOSED_FILE_FRAME_PROGRESS_ACK     0x13
#define CLOSED_FILE_FRAME_COMPLETE         0x14
#define CLOSED_FILE_FRAME_STORED_ACK       0x15
#define CLOSED_FILE_FRAME_RESTART          0x16
#define CLOSED_FILE_ID_BYTES               16
#define CLOSED_FILE_DATA_BYTES             240
#define CLOSED_FILE_BEGIN_BYTES            58
#define CLOSED_FILE_BEGIN_ACK_BYTES        26
#define CLOSED_FILE_DATA_MAX_BYTES         250
#define CLOSED_FILE_PROGRESS_ACK_BYTES     10
#define CLOSED_FILE_COMPLETE_BYTES         28
#define CLOSED_FILE_STORED_ACK_BYTES       21
#define CLOSED_FILE_RESTART_BYTES          25
// Credits are an advertised per-session outstanding-frame window, not an
// additive grant. Cars begin conservatively, then the gateway fairly expands
// the five windows while keeping their sum below its receive-ring reserve.
#define CLOSED_FILE_INITIAL_CREDITS         4
#define CLOSED_FILE_SESSION_CREDITS         9
#define CLOSED_FILE_GLOBAL_CREDITS         48
#define CLOSED_FILE_SENDER_WINDOW_MAX      24
#define CLOSED_FILE_READ_AHEAD_BYTES       4096
#define CLOSED_FILE_CAR_TICK_BUDGET_MS     8
// Default per-call time budget for runClosedFileIntegritySweep's resumable
// verification pass (closed_file_integrity.cpp) — how long a single boot's
// sweep step may run before checkpointing and deferring the rest to the
// next boot.
#define CLOSED_FILE_INTEGRITY_SWEEP_BUDGET_MS 5000

// NVS keys (all ≤ 15 chars). Absence of the car keys means "not provisioned":
// the car behaves exactly as today, radio off while logging.
#define NVS_KEY_ESPNOW_CHANNEL  "espnow_channel"  // fleet channel (1/6/11), stored as UInt
#define NVS_KEY_ESPNOW_PMK      "espnow_pmk"      // 32-char hex, all nodes
#define NVS_KEY_ESPNOW_GW_MAC   "espnow_gw_mac"   // "AA:BB:CC:DD:EE:FF", cars only
#define NVS_KEY_ESPNOW_LMK      "espnow_lmk"      // 32-char hex, this car's pairwise LMK
// Gateway-only, per car slot (index 0..ESPNOW_MAX_PEERS-1 -> _1.._5):
// espnow_peer_N = "MAC=device_id"; espnow_lmk_N = 32-char hex, matching that
// car's own espnow_lmk. NVS_KEY_ESPNOW_LMK doubles as the "espnow_lmk"
// prefix here since "<prefix>_N" happens to be exactly that.
#define NVS_KEY_ESPNOW_PEER_PREFIX "espnow_peer"

// Ceiling on frames handed to the radio in one espnowSync::tick() (the
// closed-file relay's send loop, framesForSelectedClock) at the fastest SD
// clock tier. Kept comfortably under ESPNOW_RX_RING_SIZE so several cars can
// burst in the same window without overflowing the gateway's inbound ring.
#define ESPNOW_MAX_FRAMES_PER_TICK_TOTAL 12

// Cadence of the periodic "espnow_stats:" serial line (car tick + gateway
// loop) — bring-up/monitoring only, no behavior impact. The car line prints
// only while ESP-NOW is enabled, so un-provisioned/legacy cars stay silent.
#define ESPNOW_STATS_PRINT_INTERVAL_MS      3000

// ── ESP-NOW Gateway ───────────────────────────────────────────────────
// Set by [env:gateway] in platformio.ini. File selection between the car's
// main.cpp/boot.cpp/runtime.cpp and the gateway's gateway_main.cpp happens
// at the PlatformIO level (env:gateway's build_src_filter); this flag is a
// marker for tooling/diagnostics that want to know which image they're in.
#ifndef GATEWAY_MODE
#define GATEWAY_MODE 0
#endif

#define GATEWAY_PROBE_INTERVAL_S      60     // gateway upload/probe mode-switching cadence
// Generous headroom over the upload window — a stuck TLS upload shouldn't
// take the always-on gateway down with it.
#define GATEWAY_TASK_WDT_S            300

// ── Encryption ───────────────────────────────────────────────────────
#define NVS_KEY_AES_KEY       "aes_key"   // 32-char hex string in NVS
#define ENCRYPTION_KEY_LEN    16          // AES-128 = 16 bytes

// ── LED Status Codes ─────────────────────────────────────────────────
// Slow flash                     →  Logging active
// Slow flash (500ms)             →  Waiting for GPS fix
// 1 flash  + 1s pause, repeat  →  ERROR: SD card failed
// 2 flashes + 1s pause, repeat  →  ERROR: mkdir failed
// 3 flashes + 1s pause, repeat  →  ERROR: GPS UART failed
// 4 flashes + 1s pause, repeat  →  ERROR: GPS fix timeout
// 5 flashes + 1s pause, repeat  →  ERROR: IMU failed
// 6 flashes + 1s pause, repeat  →  ERROR: power monitor failed
// 7 flashes + 1s pause, repeat  →  ERROR: AES key missing or invalid
// LED off                        →  Deep sleep (clean shutdown)

// ── Performance Metrics ─────────────────────────────────────────────
#define QUARTER_MILE_METRES 402.336 // 1/4 mile in metres
#define SPEED_DROP_RESET_MPH 10.0   // Speed drop that resets acceleration run
#define STATIONARY_SPEED_MPH 1.0    // Below this = stationary
