// Native unit tests for src/embedded/gps.cpp
//
// Run with: pio test -e native

#include <Arduino.h>

unsigned long _mock_millis_val = 0;

void serviceStatusLed() {}

#include "config.h"
#include "gps.cpp"

#include <math.h>
#include <unity.h>

void setUp() {
    _mock_serial_rx_len = 0;
    _mock_serial_rx_pos = 0;
    _mock_serial_tx_len = 0;
    _mock_serial_last_baud = 0;
    _mock_serial_begin_count = 0;
    memset(_mock_serial_begin_history, 0, sizeof(_mock_serial_begin_history));
    _mock_serial_begin_hook = nullptr;
    _mock_millis_val = 0;
    resetGpsState();
}

void tearDown() {}

static void appendRxByte(uint8_t value) {
    _mock_serial_rx_buf[_mock_serial_rx_len++] = value;
}

static void appendUbxPacket(uint8_t msgClass, uint8_t msgId,
                            const uint8_t *payload, uint16_t payloadLen) {
    uint8_t packet[256] = {
        UBX_SYNC_1, UBX_SYNC_2, msgClass, msgId,
        (uint8_t)(payloadLen & 0xFF),
        (uint8_t)(payloadLen >> 8)
    };

    for (uint16_t i = 0; i < payloadLen; i++) {
        packet[6 + i] = payload[i];
    }
    appendUbxChecksum(packet, payloadLen);

    for (uint16_t i = 0; i < payloadLen + 8; i++) {
        appendRxByte(packet[i]);
    }
}

static void appendAck(uint8_t cls, uint8_t id, bool ack = true) {
    uint8_t payload[2] = { cls, id };
    appendUbxPacket(UBX_CLASS_ACK, ack ? UBX_ID_ACK_ACK : UBX_ID_ACK_NAK, payload, sizeof(payload));
}

static void queueConfigureAcks() {
    appendAck(0x06, 0x8A);  // disable NMEA-GGA
    appendAck(0x06, 0x8A);  // disable NMEA-GLL
    appendAck(0x06, 0x8A);  // disable NMEA-GSA
    appendAck(0x06, 0x8A);  // disable NMEA-GSV
    appendAck(0x06, 0x8A);  // disable NMEA-RMC
    appendAck(0x06, 0x8A);  // disable NMEA-VTG
    appendAck(0x06, 0x8A);  // disable NMEA info messages
    appendAck(0x06, 0x8A);  // enable NAV-PVT
    appendAck(0x06, 0x8A);  // CFG-RATE-MEAS
    appendAck(0x06, 0x8A);  // enable NAV-DOP
}

static void appendNavDop(uint32_t iTow, uint16_t hDopX100) {
    uint8_t payload[18] = {};
    payload[0] = (uint8_t)(iTow & 0xFF);
    payload[1] = (uint8_t)((iTow >> 8) & 0xFF);
    payload[2] = (uint8_t)((iTow >> 16) & 0xFF);
    payload[3] = (uint8_t)((iTow >> 24) & 0xFF);
    payload[12] = (uint8_t)(hDopX100 & 0xFF);
    payload[13] = (uint8_t)((hDopX100 >> 8) & 0xFF);
    appendUbxPacket(UBX_CLASS_NAV, UBX_ID_NAV_DOP, payload, sizeof(payload));
}

static void appendNavPvt(uint32_t iTow,
                         uint16_t year, uint8_t month, uint8_t day,
                         uint8_t hour, uint8_t minute, uint8_t second,
                         int32_t nano,
                         uint8_t fixType, uint8_t flags, uint8_t numSv,
                         int32_t lon1e7, int32_t lat1e7,
                         int32_t hMslMm,
                         int32_t gSpeedMmPerS,
                         int32_t headMot1e5,
                         uint16_t flags3 = 0,
                         uint8_t validFlags = (NAV_PVT_VALID_DATE | NAV_PVT_VALID_TIME)) {
    uint8_t payload[92] = {};
    payload[0] = (uint8_t)(iTow & 0xFF);
    payload[1] = (uint8_t)((iTow >> 8) & 0xFF);
    payload[2] = (uint8_t)((iTow >> 16) & 0xFF);
    payload[3] = (uint8_t)((iTow >> 24) & 0xFF);
    payload[4] = (uint8_t)(year & 0xFF);
    payload[5] = (uint8_t)(year >> 8);
    payload[6] = month;
    payload[7] = day;
    payload[8] = hour;
    payload[9] = minute;
    payload[10] = second;
    payload[11] = validFlags;
    payload[16] = (uint8_t)(nano & 0xFF);
    payload[17] = (uint8_t)((nano >> 8) & 0xFF);
    payload[18] = (uint8_t)((nano >> 16) & 0xFF);
    payload[19] = (uint8_t)((nano >> 24) & 0xFF);
    payload[20] = fixType;
    payload[21] = flags;
    payload[23] = numSv;
    payload[24] = (uint8_t)(lon1e7 & 0xFF);
    payload[25] = (uint8_t)((lon1e7 >> 8) & 0xFF);
    payload[26] = (uint8_t)((lon1e7 >> 16) & 0xFF);
    payload[27] = (uint8_t)((lon1e7 >> 24) & 0xFF);
    payload[28] = (uint8_t)(lat1e7 & 0xFF);
    payload[29] = (uint8_t)((lat1e7 >> 8) & 0xFF);
    payload[30] = (uint8_t)((lat1e7 >> 16) & 0xFF);
    payload[31] = (uint8_t)((lat1e7 >> 24) & 0xFF);
    payload[36] = (uint8_t)(hMslMm & 0xFF);
    payload[37] = (uint8_t)((hMslMm >> 8) & 0xFF);
    payload[38] = (uint8_t)((hMslMm >> 16) & 0xFF);
    payload[39] = (uint8_t)((hMslMm >> 24) & 0xFF);
    payload[60] = (uint8_t)(gSpeedMmPerS & 0xFF);
    payload[61] = (uint8_t)((gSpeedMmPerS >> 8) & 0xFF);
    payload[62] = (uint8_t)((gSpeedMmPerS >> 16) & 0xFF);
    payload[63] = (uint8_t)((gSpeedMmPerS >> 24) & 0xFF);
    payload[64] = (uint8_t)(headMot1e5 & 0xFF);
    payload[65] = (uint8_t)((headMot1e5 >> 8) & 0xFF);
    payload[66] = (uint8_t)((headMot1e5 >> 16) & 0xFF);
    payload[67] = (uint8_t)((headMot1e5 >> 24) & 0xFF);
    payload[78] = (uint8_t)(flags3 & 0xFF);
    payload[79] = (uint8_t)(flags3 >> 8);

    appendUbxPacket(UBX_CLASS_NAV, UBX_ID_NAV_PVT, payload, sizeof(payload));
}

static void queueReinitAcksOnBaud(unsigned long baud) {
    if (baud != GPS_BAUD && baud != GPS_BAUD_HIGH) {
        return;
    }

    if (_mock_serial_rx_pos < _mock_serial_rx_len) {
        return;
    }

    _mock_serial_rx_len = 0;
    _mock_serial_rx_pos = 0;
    queueConfigureAcks();
}

void test_speed_conversion_from_nav_pvt() {
    appendNavPvt(100, 2026, 3, 18, 14, 30, 45, 0, 3, NAV_PVT_FLAG_GNSSFIXOK, MIN_SATELLITES,
                 -1278000, 515074000, 10000, 30867, 9000000);

    GPSRecord r = {};
    readGPS(r);

    TEST_ASSERT_TRUE(r.gps_valid);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 69.05f, r.speed_mph);
}

void test_gps_valid_below_min_satellites() {
    appendNavPvt(100, 2026, 3, 18, 14, 30, 45, 0, 3, NAV_PVT_FLAG_GNSSFIXOK, MIN_SATELLITES - 1,
                 -1278000, 515074000, 10000, 0, 0);

    GPSRecord r = {};
    readGPS(r);
    TEST_ASSERT_FALSE(r.gps_valid);
}

void test_gps_valid_at_min_satellites() {
    appendNavPvt(100, 2026, 3, 18, 14, 30, 45, 0, 3, NAV_PVT_FLAG_GNSSFIXOK, MIN_SATELLITES,
                 -1278000, 515074000, 10000, 0, 0);

    GPSRecord r = {};
    readGPS(r);
    TEST_ASSERT_TRUE(r.gps_valid);
}

void test_gps_valid_false_when_llh_invalid() {
    appendNavPvt(100, 2026, 3, 18, 14, 30, 45, 0, 3, NAV_PVT_FLAG_GNSSFIXOK, 8,
                 -1278000, 515074000, 10000, 0, 0, NAV_PVT_FLAG3_INVALID_LLH);

    GPSRecord r = {};
    readGPS(r);
    TEST_ASSERT_FALSE(r.gps_valid);
}

void test_fix_type_3_when_valid() {
    appendNavPvt(100, 2026, 3, 18, 14, 30, 45, 0, 3, NAV_PVT_FLAG_GNSSFIXOK, MIN_SATELLITES,
                 -1278000, 515074000, 10000, 0, 0);

    GPSRecord r = {};
    readGPS(r);
    TEST_ASSERT_EQUAL(3, (int)r.fix_type);
}

void test_fix_type_0_when_no_fix() {
    appendNavPvt(100, 2026, 3, 18, 14, 30, 45, 0, 0, 0, 0,
                 -1278000, 515074000, 10000, 0, 0);

    GPSRecord r = {};
    readGPS(r);
    TEST_ASSERT_EQUAL(0, (int)r.fix_type);
}

void test_zero_fill_when_gps_invalid() {
    appendNavPvt(100, 2026, 3, 18, 14, 30, 45, 0, 0, 0, 0,
                 -1278000, 515074000, 10000, 1000, 4500000);

    GPSRecord r = {};
    r.latitude = 99.0;
    r.longitude = 99.0;
    readGPS(r);

    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 0.0f, (float)r.latitude);
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 0.0f, (float)r.longitude);
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 0.0f, r.speed_mph);
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 0.0f, r.heading_deg);
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 0.0f, r.altitude_m);
}

void test_time_population() {
    appendNavPvt(100, 2026, 3, 18, 14, 30, 45, 70000000, 3, NAV_PVT_FLAG_GNSSFIXOK, MIN_SATELLITES,
                 -1278000, 515074000, 10000, 0, 0);

    GPSRecord r = {};
    readGPS(r);

    TEST_ASSERT_EQUAL(2026, r.year);
    TEST_ASSERT_EQUAL(3, (int)r.month);
    TEST_ASSERT_EQUAL(18, (int)r.day);
    TEST_ASSERT_EQUAL(14, (int)r.hour);
    TEST_ASSERT_EQUAL(30, (int)r.minute);
    TEST_ASSERT_EQUAL(45, (int)r.second);
    TEST_ASSERT_EQUAL(7, (int)r.centisecond);
    TEST_ASSERT_TRUE(r.fresh_update);
}

void test_time_zero_fill_when_invalid() {
    appendNavPvt(100, 2026, 3, 18, 14, 30, 45, 0, 3, NAV_PVT_FLAG_GNSSFIXOK, MIN_SATELLITES,
                 -1278000, 515074000, 10000, 0, 0, 0, 0);

    GPSRecord r = {};
    r.year = 2099;
    r.month = 12;
    readGPS(r);

    TEST_ASSERT_EQUAL(0, r.year);
    TEST_ASSERT_EQUAL(0, (int)r.month);
    TEST_ASSERT_EQUAL(0, (int)r.day);
    TEST_ASSERT_EQUAL(0, (int)r.hour);
    TEST_ASSERT_EQUAL(0, (int)r.minute);
    TEST_ASSERT_EQUAL(0, (int)r.second);
    TEST_ASSERT_EQUAL(0, (int)r.centisecond);
}

void test_configure_gps_profile_ubx_bytes() {
    queueConfigureAcks();
    TEST_ASSERT_TRUE(configureGPS10Hz());

    uint8_t expected[192] = {};
    int pos = 0;

    auto appendExpectedValsetU1 = [&](uint32_t keyId, uint8_t value) {
        uint8_t cfgMsg[17] = {
            UBX_SYNC_1, UBX_SYNC_2, 0x06, 0x8A, 0x09, 0x00,
            0x00, 0x01, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00,
            value, 0x00, 0x00
        };
        writeLeU4(cfgMsg, 10, keyId);
        appendUbxChecksum(cfgMsg, 9);
        memcpy(expected + pos, cfgMsg, sizeof(cfgMsg));
        pos += (int)sizeof(cfgMsg);
    };

    auto appendExpectedValsetU2 = [&](uint32_t keyId, uint16_t value) {
        uint8_t cfgMsg[18] = {
            UBX_SYNC_1, UBX_SYNC_2, 0x06, 0x8A, 0x0A, 0x00,
            0x00, 0x01, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00
        };
        writeLeU4(cfgMsg, 10, keyId);
        writeLeU2(cfgMsg, 14, value);
        appendUbxChecksum(cfgMsg, 10);
        memcpy(expected + pos, cfgMsg, sizeof(cfgMsg));
        pos += (int)sizeof(cfgMsg);
    };

    appendExpectedValsetU1(UBX_CFG_KEY_MSGOUT_NMEA_GGA_UART1, 0);
    appendExpectedValsetU1(UBX_CFG_KEY_MSGOUT_NMEA_GLL_UART1, 0);
    appendExpectedValsetU1(UBX_CFG_KEY_MSGOUT_NMEA_GSA_UART1, 0);
    appendExpectedValsetU1(UBX_CFG_KEY_MSGOUT_NMEA_GSV_UART1, 0);
    appendExpectedValsetU1(UBX_CFG_KEY_MSGOUT_NMEA_RMC_UART1, 0);
    appendExpectedValsetU1(UBX_CFG_KEY_MSGOUT_NMEA_VTG_UART1, 0);
    appendExpectedValsetU1(UBX_CFG_KEY_INFMSG_NMEA_UART1, 0);
    appendExpectedValsetU1(UBX_CFG_KEY_MSGOUT_UBX_NAV_PVT_UART1, 1);
    appendExpectedValsetU2(UBX_CFG_KEY_RATE_MEAS, 100);
    appendExpectedValsetU1(UBX_CFG_KEY_MSGOUT_UBX_NAV_DOP_UART1, 1);

    TEST_ASSERT_EQUAL(pos, _mock_serial_tx_len);
    for (int i = 0; i < pos; i++) {
        TEST_ASSERT_EQUAL_HEX8(expected[i], _mock_serial_tx_buf[i]);
    }
}

void test_configure_gps_10hz_keeps_uart_at_default_baud() {
    queueConfigureAcks();
    TEST_ASSERT_TRUE(configureGPS10Hz());
    TEST_ASSERT_EQUAL(0, (int)_mock_serial_last_baud);
}

void test_configure_gps_10hz_enables_nav_dop_output() {
    queueConfigureAcks();
    TEST_ASSERT_TRUE(configureGPS10Hz());

    uint8_t expectedNavDopEnable[] = {
        UBX_SYNC_1, UBX_SYNC_2, 0x06, 0x8A, 0x09, 0x00,
        0x00, 0x01, 0x00, 0x00,
        0x39, 0x00, 0x91, 0x20,
        0x01,
        0x00, 0x00
    };
    appendUbxChecksum(expectedNavDopEnable, 9);

    const int tailOffset = _mock_serial_tx_len - (int)sizeof(expectedNavDopEnable);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, tailOffset);
    for (int i = 0; i < (int)sizeof(expectedNavDopEnable); ++i) {
        TEST_ASSERT_EQUAL_HEX8(expectedNavDopEnable[i], _mock_serial_tx_buf[tailOffset + i]);
    }
}

void test_configure_gps_10hz_returns_false_on_missing_ack() {
    TEST_ASSERT_FALSE(configureGPS10Hz());
}

void test_timestamp_ms_from_millis() {
    _mock_millis_val = 12345;
    appendNavPvt(100, 2026, 3, 18, 12, 0, 0, 0, 3, NAV_PVT_FLAG_GNSSFIXOK, MIN_SATELLITES,
                 -1278000, 515074000, 10000, 0, 0);

    GPSRecord r = {};
    readGPS(r);

    TEST_ASSERT_EQUAL(12345UL, r.timestamp_ms);
}

void test_hdop_populated_when_matching_nav_dop_seen() {
    appendNavDop(100, 120);
    appendNavPvt(100, 2026, 3, 18, 12, 0, 0, 0, 3, NAV_PVT_FLAG_GNSSFIXOK, MIN_SATELLITES,
                 -1278000, 515074000, 10000, 0, 0);

    GPSRecord r = {};
    readGPS(r);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1.2f, r.hdop);
}

void test_hdop_minus_one_when_nav_dop_missing() {
    appendNavPvt(100, 2026, 3, 18, 12, 0, 0, 0, 3, NAV_PVT_FLAG_GNSSFIXOK, MIN_SATELLITES,
                 -1278000, 515074000, 10000, 0, 0);

    GPSRecord r = {};
    readGPS(r);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, -1.0f, r.hdop);
}

void test_hdop_populated_when_nav_dop_arrives_after_previous_pvt() {
    appendNavPvt(100, 2026, 3, 18, 12, 0, 0, 0, 3, NAV_PVT_FLAG_GNSSFIXOK, MIN_SATELLITES,
                 -1278000, 515074000, 10000, 0, 0);
    appendNavDop(100, 120);
    appendNavPvt(200, 2026, 3, 18, 12, 0, 0, 0, 3, NAV_PVT_FLAG_GNSSFIXOK, MIN_SATELLITES,
                 -1278000, 515074000, 10000, 0, 0);

    GPSRecord r = {};
    readGPS(r);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1.2f, r.hdop);
}

void test_hdop_minus_one_when_nav_dop_is_stale() {
    appendNavDop(100, 120);
    appendNavPvt(300, 2026, 3, 18, 12, 0, 0, 0, 3, NAV_PVT_FLAG_GNSSFIXOK, MIN_SATELLITES,
                 -1278000, 515074000, 10000, 0, 0);

    GPSRecord r = {};
    readGPS(r);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, -1.0f, r.hdop);
}

void test_fresh_update_false_when_no_new_nav_message() {
    appendNavPvt(100, 2026, 3, 18, 14, 30, 45, 0, 3, NAV_PVT_FLAG_GNSSFIXOK, MIN_SATELLITES,
                 -1278000, 515074000, 10000, 0, 0);

    GPSRecord first = {};
    readGPS(first);
    TEST_ASSERT_TRUE(first.fresh_update);

    GPSRecord second = {};
    readGPS(second);
    TEST_ASSERT_FALSE(second.fresh_update);
}

void test_fresh_update_true_when_new_nav_message_shares_same_second() {
    appendNavPvt(100, 2026, 3, 26, 15, 31, 27, 0, 3, NAV_PVT_FLAG_GNSSFIXOK, MIN_SATELLITES,
                 -924000, 514845000, 22000, 100, 0);

    GPSRecord first = {};
    readGPS(first);
    TEST_ASSERT_TRUE(first.fresh_update);

    appendNavPvt(200, 2026, 3, 26, 15, 31, 27, 0, 3, NAV_PVT_FLAG_GNSSFIXOK, MIN_SATELLITES,
                 -924418, 514845152, 22100, 200, 0);

    GPSRecord second = {};
    readGPS(second);
    TEST_ASSERT_TRUE(second.fresh_update);
}

static bool _abort_called = false;
static int _abort_call_count = 0;

static bool abortImmediately() {
    _abort_called = true;
    _abort_call_count++;
    return true;
}

static bool abortNever() { return false; }

void test_wait_for_fix_exits_when_abort_returns_true() {
    _abort_called = false;
    _abort_call_count = 0;

    bool result = waitForFix(5000, nullptr, abortImmediately);

    TEST_ASSERT_FALSE(result);
    TEST_ASSERT_TRUE(_abort_called);
}

void test_wait_for_fix_succeeds_when_abort_returns_false() {
    appendNavPvt(100, 2026, 3, 18, 12, 0, 0, 0, 3, NAV_PVT_FLAG_GNSSFIXOK, MIN_SATELLITES,
                 -1278000, 515074000, 10000, 0, 0);

    bool result = waitForFix(5000, nullptr, abortNever);

    TEST_ASSERT_TRUE(result);
}

void test_recovery_state_stays_idle_for_healthy_sample() {
    GPSRecoveryState state = {};
    GPSHealthSample sample = { 10, 10, 10, 0, 0, 0 };

    GPSRecoveryAction action = updateGPSRecoveryState(state, sample);

    TEST_ASSERT_EQUAL(GPS_RECOVERY_NONE, action);
    TEST_ASSERT_EQUAL(0, state.consecutive_bad_seconds);
    TEST_ASSERT_FALSE(state.parser_reset_attempted);
}

void test_recovery_state_triggers_parser_reset_after_threshold() {
    GPSRecoveryState state = {};
    GPSHealthSample bad = { 0, 0, 0, 25, 1, 0 };
    GPSRecoveryAction action = GPS_RECOVERY_NONE;

    for (int i = 0; i < GPS_BAD_SECONDS_PARSER_RESET; i++) {
        action = updateGPSRecoveryState(state, bad);
    }

    TEST_ASSERT_EQUAL(GPS_RECOVERY_PARSER_RESET, action);
    TEST_ASSERT_TRUE(state.parser_reset_attempted);
    TEST_ASSERT_EQUAL(GPS_RECOVERY_COOLDOWN_S, state.cooldown_seconds);
}

void test_recovery_state_respects_cooldown() {
    GPSRecoveryState state = {};
    GPSHealthSample bad = { 0, 0, 0, 25, 0, 0 };

    GPSRecoveryAction action = GPS_RECOVERY_NONE;
    for (int i = 0; i < GPS_BAD_SECONDS_PARSER_RESET; i++) {
        action = updateGPSRecoveryState(state, bad);
    }
    TEST_ASSERT_EQUAL(GPS_RECOVERY_PARSER_RESET, action);

    action = updateGPSRecoveryState(state, bad);
    TEST_ASSERT_EQUAL(GPS_RECOVERY_NONE, action);
}

void test_recovery_state_escalates_to_full_reinit_after_persistent_bad_seconds() {
    GPSRecoveryState state = {};
    GPSHealthSample bad = { 0, 0, 0, 25, 1, 1 };
    GPSRecoveryAction action = GPS_RECOVERY_NONE;

    for (int i = 0; i < GPS_BAD_SECONDS_PARSER_RESET; i++) {
        action = updateGPSRecoveryState(state, bad);
    }
    TEST_ASSERT_EQUAL(GPS_RECOVERY_PARSER_RESET, action);

    for (int i = 0; i < GPS_RECOVERY_COOLDOWN_S; i++) {
        action = updateGPSRecoveryState(state, bad);
        TEST_ASSERT_EQUAL(GPS_RECOVERY_NONE, action);
    }

    action = updateGPSRecoveryState(state, bad);

    TEST_ASSERT_EQUAL(GPS_RECOVERY_FULL_REINIT, action);
    TEST_ASSERT_FALSE(state.parser_reset_attempted);
    TEST_ASSERT_EQUAL(GPS_RECOVERY_COOLDOWN_S, state.cooldown_seconds);
}

void test_recovery_state_resets_after_healthy_sample() {
    GPSRecoveryState state = {};
    GPSHealthSample bad = { 0, 0, 0, 25, 0, 0 };
    GPSHealthSample good = { 10, 10, 10, 0, 0, 0 };

    for (int i = 0; i < 3; i++) {
        TEST_ASSERT_EQUAL(GPS_RECOVERY_NONE, updateGPSRecoveryState(state, bad));
    }

    TEST_ASSERT_EQUAL(GPS_RECOVERY_NONE, updateGPSRecoveryState(state, good));
    TEST_ASSERT_EQUAL(0, state.consecutive_bad_seconds);
    TEST_ASSERT_FALSE(state.parser_reset_attempted);
}

void test_run_gps_watchdog_consumes_stats_without_recovery_for_healthy_sample() {
    GPSRecoveryState state = {};
    gpsDebugStats.bytes_read = 123;
    gpsDebugStats.nav_pvt_messages = 10;
    gpsDebugStats.nav_dop_messages = 10;

    GPSWatchdogResult result = runGPSWatchdog(state, 10, true);

    TEST_ASSERT_EQUAL(GPS_RECOVERY_NONE, result.action);
    TEST_ASSERT_TRUE(result.gps_available);
    TEST_ASSERT_EQUAL(123, (int)result.stats.bytes_read);
    TEST_ASSERT_EQUAL(0, (int)takeGPSDebugStats().bytes_read);
}

void test_recover_gps_full_reinit_uses_default_baud_profile() {
    _mock_serial_begin_hook = queueReinitAcksOnBaud;

    TEST_ASSERT_TRUE(recoverGPS(true));

    TEST_ASSERT_GREATER_THAN_INT(0, _mock_serial_begin_count);
    TEST_ASSERT_EQUAL(GPS_BAUD, (int)_mock_serial_begin_history[0]);
    TEST_ASSERT_EQUAL(GPS_BAUD, (int)_mock_serial_last_baud);
}

void test_recover_gps_full_reinit_fails_when_default_baud_unresponsive() {
    _mock_serial_begin_hook = [](unsigned long /*baud*/) {
        _mock_serial_rx_len = 0;
        _mock_serial_rx_pos = 0;
    };

    TEST_ASSERT_FALSE(recoverGPS(true));

    TEST_ASSERT_GREATER_THAN_INT(0, _mock_serial_begin_count);
    TEST_ASSERT_EQUAL(GPS_BAUD, (int)_mock_serial_begin_history[0]);
}

int main(int /*argc*/, char** /*argv*/) {
    UNITY_BEGIN();
    RUN_TEST(test_speed_conversion_from_nav_pvt);
    RUN_TEST(test_gps_valid_below_min_satellites);
    RUN_TEST(test_gps_valid_at_min_satellites);
    RUN_TEST(test_gps_valid_false_when_llh_invalid);
    RUN_TEST(test_fix_type_3_when_valid);
    RUN_TEST(test_fix_type_0_when_no_fix);
    RUN_TEST(test_zero_fill_when_gps_invalid);
    RUN_TEST(test_time_population);
    RUN_TEST(test_time_zero_fill_when_invalid);
    RUN_TEST(test_configure_gps_profile_ubx_bytes);
    RUN_TEST(test_configure_gps_10hz_keeps_uart_at_default_baud);
    RUN_TEST(test_configure_gps_10hz_enables_nav_dop_output);
    RUN_TEST(test_configure_gps_10hz_returns_false_on_missing_ack);
    RUN_TEST(test_timestamp_ms_from_millis);
    RUN_TEST(test_hdop_populated_when_matching_nav_dop_seen);
    RUN_TEST(test_hdop_minus_one_when_nav_dop_missing);
    RUN_TEST(test_hdop_populated_when_nav_dop_arrives_after_previous_pvt);
    RUN_TEST(test_hdop_minus_one_when_nav_dop_is_stale);
    RUN_TEST(test_fresh_update_false_when_no_new_nav_message);
    RUN_TEST(test_fresh_update_true_when_new_nav_message_shares_same_second);
    RUN_TEST(test_wait_for_fix_exits_when_abort_returns_true);
    RUN_TEST(test_wait_for_fix_succeeds_when_abort_returns_false);
    RUN_TEST(test_recovery_state_stays_idle_for_healthy_sample);
    RUN_TEST(test_recovery_state_triggers_parser_reset_after_threshold);
    RUN_TEST(test_recovery_state_respects_cooldown);
    RUN_TEST(test_recovery_state_escalates_to_full_reinit_after_persistent_bad_seconds);
    RUN_TEST(test_recovery_state_resets_after_healthy_sample);
    RUN_TEST(test_run_gps_watchdog_consumes_stats_without_recovery_for_healthy_sample);
    RUN_TEST(test_recover_gps_full_reinit_uses_default_baud_profile);
    RUN_TEST(test_recover_gps_full_reinit_fails_when_default_baud_unresponsive);
    return UNITY_END();
}
