#pragma once

// Host-platform stub for the Arduino Wire (I2C) library.
// accel.cpp includes Wire.h for the BMI160 library's use; with DFRobot_BMI160
// stubbed out, Wire methods are never actually called.

class TwoWire {
public:
    void begin(int /*sda*/, int /*scl*/) {}
    void beginTransmission(uint8_t /*addr*/) {}
    void write(uint8_t /*val*/) {}
    uint8_t endTransmission() { return 0; }
};

extern TwoWire Wire;
