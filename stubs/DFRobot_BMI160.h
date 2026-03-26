#pragma once
#include <stdint.h>

// Host-platform stub for the DFRobot BMI160 library.
// Provides just enough surface area for accel.cpp to compile on a PC.
// getAccelGyroData returns non-zero (failure) so readAccelFIFO adds no samples,
// allowing tests to populate sampleBuffer directly.

#define BMI160_OK       0
#define BMI160_I2C_ADDR 0x68

#define BMI160_ACCEL_RANGE_ADDR  0x41
#define BMI160_ACCEL_RANGE_2G    0x03
#define BMI160_ACCEL_RANGE_4G    0x05
#define BMI160_ACCEL_RANGE_8G    0x08
#define BMI160_ACCEL_RANGE_16G   0x0C

class DFRobot_BMI160 {
public:
    int softReset()                    { return BMI160_OK; }
    int I2cInit(uint8_t /*addr*/)      { return BMI160_OK; }
    int getAccelGyroData(int16_t* /*data*/) { return 1; } // 1 = no data available
};
