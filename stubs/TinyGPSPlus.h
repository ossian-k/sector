#pragma once
// Full-featured mock of TinyGPSPlus for native unit tests.
// All state is controlled via _mock_* globals so tests can inject any GPS
// state without feeding real NMEA bytes.  Call stub_reset() in setUp().

#include <stdint.h>

// ── Mock control globals ──────────────────────────────────────────────
// Location
static bool   _mock_location_valid    = false;
static double _mock_location_lat      = 0.0;
static double _mock_location_lng      = 0.0;
static bool   _mock_location_updated  = false;

// Altitude
static bool  _mock_altitude_valid     = false;
static float _mock_altitude_metres    = 0.0f;
static bool  _mock_altitude_updated   = false;

// Speed
static bool  _mock_speed_valid        = false;
static float _mock_speed_knots        = 0.0f;
static bool  _mock_speed_updated      = false;

// Course
static bool  _mock_course_valid       = false;
static float _mock_course_deg         = 0.0f;
static bool  _mock_course_updated     = false;

// Satellites
static bool _mock_satellites_valid    = false;
static int  _mock_satellites_value    = 0;
static bool _mock_satellites_updated  = false;

// HDOP — value() returns int32_t scaled ×100, matching real TinyGPSDecimal::value()
// e.g. HDOP 1.2 → set _mock_hdop_value = 120
static bool    _mock_hdop_valid       = false;
static int32_t _mock_hdop_value       = 0;
static bool    _mock_hdop_updated     = false;

// Date
static bool    _mock_date_valid       = false;
static int     _mock_date_year        = 0;
static uint8_t _mock_date_month       = 0;
static uint8_t _mock_date_day         = 0;
static bool    _mock_date_updated     = false;

// Time
static bool    _mock_time_valid       = false;
static uint8_t _mock_time_hour        = 0;
static uint8_t _mock_time_minute      = 0;
static uint8_t _mock_time_second      = 0;
static uint8_t _mock_time_centisecond = 0;
static bool    _mock_time_updated     = false;

// Zeroes all mock state — call from setUp() in GPS tests.
inline void stub_reset() {
    _mock_location_valid    = false;
    _mock_location_lat      = 0.0;
    _mock_location_lng      = 0.0;
    _mock_location_updated  = false;
    _mock_altitude_valid    = false;
    _mock_altitude_metres   = 0.0f;
    _mock_altitude_updated  = false;
    _mock_speed_valid       = false;
    _mock_speed_knots       = 0.0f;
    _mock_speed_updated     = false;
    _mock_course_valid      = false;
    _mock_course_deg        = 0.0f;
    _mock_course_updated    = false;
    _mock_satellites_valid  = false;
    _mock_satellites_value  = 0;
    _mock_satellites_updated = false;
    _mock_hdop_valid        = false;
    _mock_hdop_value        = 0;
    _mock_hdop_updated      = false;
    _mock_date_valid        = false;
    _mock_date_year         = 0;
    _mock_date_month        = 0;
    _mock_date_day          = 0;
    _mock_date_updated      = false;
    _mock_time_valid        = false;
    _mock_time_hour         = 0;
    _mock_time_minute       = 0;
    _mock_time_second       = 0;
    _mock_time_centisecond  = 0;
    _mock_time_updated      = false;
}

class TinyGPSPlus {
public:
    // encode(): no-op in the mock — state is driven by globals, not NMEA bytes.
    bool encode(uint8_t /*c*/) { return false; }

    struct LocationType {
        bool   isValid() const { return _mock_location_valid; }
        bool   isUpdated() const { return _mock_location_updated; }
        double lat()     const { return _mock_location_lat;   }
        double lng()     const { return _mock_location_lng;   }
    } location;

    struct AltitudeType {
        bool  isValid() const { return _mock_altitude_valid;  }
        bool  isUpdated() const { return _mock_altitude_updated; }
        float meters()  const { return _mock_altitude_metres; }
    } altitude;

    struct SpeedType {
        bool  isValid() const { return _mock_speed_valid; }
        bool  isUpdated() const { return _mock_speed_updated; }
        float knots()   const { return _mock_speed_knots; }
    } speed;

    struct CourseType {
        bool  isValid() const { return _mock_course_valid; }
        bool  isUpdated() const { return _mock_course_updated; }
        float deg()     const { return _mock_course_deg;   }
    } course;

    struct SatellitesType {
        bool isValid() const { return _mock_satellites_valid; }
        bool isUpdated() const { return _mock_satellites_updated; }
        int  value()   const { return _mock_satellites_value; }
    } satellites;

    struct HdopType {
        bool    isValid() const { return _mock_hdop_valid; }
        bool    isUpdated() const { return _mock_hdop_updated; }
        int32_t value()   const { return _mock_hdop_value; }
    } hdop;

    struct DateType {
        bool    isValid() const { return _mock_date_valid; }
        bool    isUpdated() const { return _mock_date_updated; }
        int     year()    const { return _mock_date_year;  }
        uint8_t month()   const { return _mock_date_month; }
        uint8_t day()     const { return _mock_date_day;   }
    } date;

    struct TimeType {
        bool    isValid()      const { return _mock_time_valid;        }
        bool    isUpdated()    const { return _mock_time_updated;      }
        uint8_t hour()         const { return _mock_time_hour;         }
        uint8_t minute()       const { return _mock_time_minute;       }
        uint8_t second()       const { return _mock_time_second;       }
        uint8_t centisecond()  const { return _mock_time_centisecond;  }
    } time;
};
