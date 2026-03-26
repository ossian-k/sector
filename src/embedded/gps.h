#pragma once

#include <Arduino.h>
#include <TinyGPSPlus.h>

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

// Initialise GPS on UART0 at 9600 baud
// Returns false if no data received within a brief check
bool initGPS();

// Configure baud rate, message set, and navigation rate for 10Hz operation.
// Returns true when all required UBX commands are ACKed by the receiver.
bool configureGPS10Hz();

// Read available NMEA data from GPS, update internal TinyGPSPlus state
// Populates record with latest data
void readGPS(GPSRecord &record);

// Wait for GPS fix with minimum satellites. Returns true if fix acquired.
// onSatUpdate: called when satellite count changes (display updates).
// shouldAbort: optional — called each 100ms iteration; if it returns true,
//              waitForFix exits immediately (returning false). The callback
//              may itself never return (e.g. it calls executeShutdown()).
bool waitForFix(unsigned long timeoutMs,
                void (*onSatUpdate)(int satCount),
                bool (*shouldAbort)() = nullptr);

// Get reference to TinyGPSPlus for direct access if needed
TinyGPSPlus& getGPS();
