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
    uint32_t non_ubx_bytes;
    uint32_t non_ubx_dollar_signs;
    uint8_t non_ubx_prefix_len;
    char non_ubx_prefix[25];
};

// Initialise GPS on UART0 at 9600 baud
// Returns false if no data received within a brief check
bool initGPS();

// Configure baud rate, UBX message set, and navigation rate for 10Hz operation.
// Returns true when the receiver ACKs the pre-baud-switch configuration steps.
bool configureGPS10Hz();

// Read available UBX data from GPS and populate record with the latest solution.
void readGPS(GPSRecord &record);

// Returns GPS UART/debug counters since the previous call and clears them.
GPSDebugStats takeGPSDebugStats();

// Wait for GPS fix with minimum satellites. Returns true if fix acquired.
// onSatUpdate: called when satellite count changes (display updates).
// shouldAbort: optional — called each 100ms iteration; if it returns true,
//              waitForFix exits immediately (returning false). The callback
//              may itself never return (e.g. it calls executeShutdown()).
bool waitForFix(unsigned long timeoutMs,
                void (*onSatUpdate)(int satCount),
                bool (*shouldAbort)() = nullptr);
