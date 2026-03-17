#pragma once
#include <stdint.h>

// Host-platform stub for the Arduino SPI library.
// Provides just enough surface area for storage.cpp to compile on a PC.

#define FSPI 0

class SPIClass {
public:
    SPIClass(uint8_t /*bus*/ = 0) {}
    void begin(int /*clk*/, int /*miso*/, int /*mosi*/, int /*cs*/) {}
};
