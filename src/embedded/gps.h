#pragma once

#include <Arduino.h>

struct GPSRecord {
    double latitude;
    double longitude;
    float altitude_m;       // metres
    float speed_mph;        // converted from knots
    float heading_deg;
    int satellites;
    float hdop;             // horizontal dilution of precision (-1 if unavailable)
    bool gps_valid;         // true if fix with >= MIN_SATELLITES
    uint8_t fix_type;       // 0=none, 2=2D, 3=3D
    unsigned long timestamp_ms;
    // UTC time components for RTC sync and file naming
    int year;
    uint8_t month, day, hour, minute, second;
    uint8_t centisecond;
    bool fresh_update;      // true when this read observed a newly parsed GPS update
};

struct GPSDebugStats {
    uint32_t bytes_read;
    uint32_t nav_pvt_messages;
    uint32_t nav_dop_messages;
    uint32_t ubx_checksum_failures;
    uint32_t ubx_overlength_resets;
    uint32_t sync2_mismatches;
    uint32_t non_ubx_bytes;
    uint32_t zero_bytes;
    uint32_t non_ubx_dollar_signs;
    uint8_t non_ubx_prefix_len;
    char non_ubx_prefix[25];
    uint8_t non_ubx_hex_len;
    uint8_t non_ubx_hex[8];
};

enum GPSRecoveryAction {
    GPS_RECOVERY_NONE = 0,
    GPS_RECOVERY_PARSER_RESET,
    GPS_RECOVERY_FULL_REINIT
};

struct GPSHealthSample {
    uint32_t fresh_updates;
    uint32_t nav_pvt_messages;
    uint32_t nav_dop_messages;
    uint32_t non_ubx_bytes;
    uint32_t ubx_checksum_failures;
    uint32_t ubx_overlength_resets;
};

struct GPSRecoveryState {
    uint8_t consecutive_bad_seconds;
    uint8_t cooldown_seconds;
    bool parser_reset_attempted;
};

struct GPSWatchdogResult {
    GPSDebugStats stats;
    GPSRecoveryAction action;
    bool gps_available;
};

// Initialise GPS on the dedicated GPS UART at the configured control baud.
// Returns false if no data received within a brief check
bool initGPS();

// Configure the selected production GPS profile.
// Current production profile: 115200 baud, 10Hz, UBX-NAV-PVT plus UBX-NAV-DOP.
bool configureGPS10Hz();

// Read available UBX data from GPS and populate record with the latest solution.
void readGPS(GPSRecord &record);

// Returns GPS UART/debug counters since the previous call and clears them.
GPSDebugStats takeGPSDebugStats();

// Returns the baud currently configured on the GPS UART.
unsigned long getGPSUartBaud();

// Runs a diagnostic sweep of selected GPS configuration profiles and prints
// one summary line per profile to USB Serial.
void runGPSCapabilitySweep(unsigned long windowMs);

// Update the GPS recovery watchdog state from a 1Hz health sample.
GPSRecoveryAction updateGPSRecoveryState(GPSRecoveryState &state,
                                         const GPSHealthSample &sample);

// Consume the latest GPS debug counters, advance the recovery watchdog,
// and perform any required recovery action. Returns the counters consumed
// for this 1Hz interval plus the updated GPS availability state.
GPSWatchdogResult runGPSWatchdog(GPSRecoveryState &state,
                                 uint32_t freshUpdates,
                                 bool gpsAvailable);

// Attempt GPS recovery. `fullReinit=false` flushes input and resets parser state.
// `fullReinit=true` re-runs GPS initialisation and the production GPS profile.
bool recoverGPS(bool fullReinit);

// Wait for GPS fix with minimum satellites. Returns true if fix acquired.
// onSatUpdate: called when satellite count changes (display updates).
// shouldAbort: optional — called each 100ms iteration; if it returns true,
//              waitForFix exits immediately (returning false). The callback
//              may itself never return (e.g. it calls executeShutdown()).
bool waitForFix(unsigned long timeoutMs,
                void (*onSatUpdate)(int satCount),
                bool (*shouldAbort)() = nullptr);
