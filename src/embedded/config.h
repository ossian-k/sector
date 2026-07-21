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
#define GPS_NAV_RATE_HZ     10      // Production navigation update rate selected from compatibility sweep
#ifndef GPS_DIAGNOSTIC_SWEEP_MODE
#define GPS_DIAGNOSTIC_SWEEP_MODE 0 // 1 = run capability sweep instead of normal GPS fix/logging flow
#endif
#ifndef GPS_DIAGNOSTIC_WINDOW_MS
#define GPS_DIAGNOSTIC_WINDOW_MS 60000 // Observation window per sweep profile
#endif
#define GPS_FIX_TIMEOUT_MS  300000  // 5 minute GPS fix timeout
#define MIN_SATELLITES      3       // Minimum satellites for valid fix
#define KNOTS_TO_MPH        1.15078 // Conversion factor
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
#define ORIENTATION_MIN_GPS_SPEED_MPH 15.0f

// ── OLED Configuration ──────────────────────────────────────────────
#define OLED_I2C_ADDR       0x3C
#define OLED_WIDTH          128
#define OLED_HEIGHT         64

// ── Sync Configuration ──────────────────────────────────────────────
#define WIFI_MAX_NETWORKS      10    // Maximum stored WiFi credential pairs
#define WIFI_CONNECT_TIMEOUT_MS 10000 // 10s WiFi connection timeout
#define SYNC_HTTP_TIMEOUT_MS   30000
#define SYNC_MAX_RETRIES       3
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

// ── Background Sync Configuration ───────────────────────────────────
#ifndef ENABLE_BACKGROUND_SYNC
#define ENABLE_BACKGROUND_SYNC              0     // Opportunistic stationary-only closed-file sync
#endif
#define BACKGROUND_SYNC_INTERVAL_S          60    // Seconds between idle eligibility scans
#define BACKGROUND_SYNC_CONNECT_TIMEOUT_MS  12000 // WiFi connection timeout
#define BACKGROUND_SYNC_BATCH_SIZE          500   // Legacy batch size (boot sync only)
#define STATIONARY_SPEED_THRESHOLD_MPH      1.0f
#define STATIONARY_ENTER_SECONDS            120
#define STATIONARY_EXIT_SECONDS             2
#define SYNC_TICK_BUDGET_MS                 8
#define SYNC_CONNECT_BACKOFF_S              300
#define SYNC_RETRY_BACKOFF_S                120
#define SYNC_MAX_CHUNK_BYTES                8192
#define SYNC_DEFAULT_CHUNK_BYTES            4096

// ── Timing ──────────────────────────────────────────────────────────
#define LOOP_INTERVAL_MS    100     // 10Hz main loop
#define DISPLAY_UPDATE_INTERVAL 10  // Update display every 10th iteration (1Hz)
#define LOG_FLUSH_INTERVAL_MS 1000  // Flush open log file to SD at least once per second
#define LOGGING_LED_ON_MS   30      // Pulse width after each successful log write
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

// ── Storage ─────────────────────────────────────────────────────────
#define LOG_DIR             "/logs"
#define LOG_EXTENSION       ".logenc"
#define UPLOAD_MANIFEST_PATH "/logs/upload_manifest.jsonl"

// ── Sync endpoint ────────────────────────────────────────────────────
// Base URL (e.g. https://sector.<your-subdomain>.workers.dev) is entered
// during device provisioning and stored in NVS — see NVS_KEY_SYNC_BASE_URL.
#define SYNC_AUTH_VERSION   "v1"
#define SYNC_AUTH_CONTEXT   "sector-sync-auth-v1"
#define SYNC_AUTH_CHALLENGE_TTL_S 300
// How long to wait for a serial-entered sync URL when an already-provisioned
// device is missing only sync_base_url (e.g. firmware reflashed over old NVS).
// If no console is attached the boot continues with sync disabled rather than
// blocking forever.
#define SYNC_URL_PROMPT_TIMEOUT_MS 30000UL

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

