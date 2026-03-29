#pragma once

// Host-platform stub for the Arduino Wire (I2C) library.
// accel.cpp includes Wire.h for the BMI160 library's use; with DFRobot_BMI160
// stubbed out, Wire methods are never actually called.

class TwoWire {
public:
    inline static uint8_t nextEndTransmissionResult = 0;
    inline static uint8_t lastBeginTransmissionAddr = 0;

    void begin() {}
    void begin(int /*sda*/, int /*scl*/) {}
    void setClock(uint32_t /*clock*/) {}
    void beginTransmission(uint8_t addr) { lastBeginTransmissionAddr = addr; }
    void write(uint8_t /*val*/) {}
    uint8_t endTransmission(bool /*stop*/ = true) { return nextEndTransmissionResult; }
    uint8_t requestFrom(uint8_t /*addr*/, uint8_t len) { return len; }
    int read() { return 0; }

    static void setEndTransmissionResult(uint8_t result) { nextEndTransmissionResult = result; }
    static void resetTestState() {
        nextEndTransmissionResult = 0;
        lastBeginTransmissionAddr = 0;
    }
};

extern TwoWire Wire;
