#include "accel.h"
#include "config.h"
#include <DFRobot_BMI160.h>
#include <Wire.h>

static DFRobot_BMI160 bmi160;

// Accumulation buffer for per-second summaries
static AccelSample sampleBuffer[ACCEL_SAMPLES_PER_SEC + 20];  // Generous buffer
static int sampleCount = 0;
static AccelSample latestSample = {0, 0, 0};

// BMI160 accelerometer scale factor — derived from ACCEL_FULL_SCALE_G in config.h
// Raw value is 16-bit signed, full-scale = 32768 LSB
static const float ACCEL_SCALE = (float)ACCEL_FULL_SCALE_G / 32768.0f;

bool initAccel() {
    if (bmi160.I2cInit(BMI160_I2C_ADDR) != BMI160_OK) {
        return false;
    }
    // The library hardcodes BMI160_ACCEL_RANGE_2G in setSensConf — override it
    // to match ACCEL_FULL_SCALE_G from config.h.
#if   ACCEL_FULL_SCALE_G == 2
    const uint8_t kRangeReg = BMI160_ACCEL_RANGE_2G;
#elif ACCEL_FULL_SCALE_G == 4
    const uint8_t kRangeReg = BMI160_ACCEL_RANGE_4G;
#elif ACCEL_FULL_SCALE_G == 8
    const uint8_t kRangeReg = BMI160_ACCEL_RANGE_8G;
#elif ACCEL_FULL_SCALE_G == 16
    const uint8_t kRangeReg = BMI160_ACCEL_RANGE_16G;
#else
#error "ACCEL_FULL_SCALE_G must be 2, 4, 8, or 16"
#endif
    Wire.beginTransmission(BMI160_I2C_ADDR);
    Wire.write(BMI160_ACCEL_RANGE_ADDR);
    Wire.write(kRangeReg);
    return Wire.endTransmission() == 0;
}

void readAccelFIFO() {
    int16_t accelData[6];  // gx, gy, gz, ax, ay, az
    // Read multiple samples from the BMI160
    // The DFRobot library reads one sample at a time via getAccelGyroData
    for (int i = 0; i < ACCEL_SAMPLES_PER_READ; i++) {
        int result = bmi160.getAccelGyroData(accelData);
        if (result == 0) {
            AccelSample sample;
            // accelData[0..2] = gyro x, y, z  (indices 3..5 = accel)
            float raw[3] = {
                accelData[3] * ACCEL_SCALE,
                accelData[4] * ACCEL_SCALE,
                accelData[5] * ACCEL_SCALE
            };
            sample.x  = raw[ACCEL_FORWARD_AXIS]  * ACCEL_FORWARD_SIGN;
            sample.y  = raw[ACCEL_LATERAL_AXIS]  * ACCEL_LATERAL_SIGN;
            sample.z  = raw[ACCEL_VERTICAL_AXIS] * ACCEL_VERTICAL_SIGN;
            sample.ts = (uint32_t)millis();

            latestSample = sample;

            if (sampleCount < (int)(sizeof(sampleBuffer) / sizeof(sampleBuffer[0]))) {
                sampleBuffer[sampleCount++] = sample;
            }
        }
    }
}

AccelSummary computeAccelSummary() {
    AccelSummary summary = {};

    if (sampleCount == 0) {
        return summary;
    }

    float maxG = 0;
    float maxLatG = 0;
    float sumG = 0;
    float sumDevSq = 0;
    float sumX = 0, sumY = 0, sumZ = 0;
    float maxJerk = 0;
    bool hasPrevG = false;
    float prevTotalG = 0;

    for (int i = 0; i < sampleCount; i++) {
        float gx = sampleBuffer[i].x;
        float gy = sampleBuffer[i].y;
        float gz = sampleBuffer[i].z;

        float totalG = sqrtf(gx * gx + gy * gy + gz * gz);
        float lateralG = fabsf(gy);

        if (totalG > maxG) maxG = totalG;
        if (lateralG > maxLatG) maxLatG = lateralG;

        sumG += totalG;

        // RMS vibration: deviation from 1G (resting state)
        float dev = totalG - 1.0f;
        sumDevSq += dev * dev;

        sumX += gx;
        sumY += gy;
        sumZ += gz;

        if (hasPrevG) {
            uint32_t dtMs = sampleBuffer[i].ts - sampleBuffer[i - 1].ts;
            if (dtMs > 0) {
                float jerk = fabsf(totalG - prevTotalG) / (dtMs / 1000.0f);
                if (jerk > maxJerk) maxJerk = jerk;
            }
        }
        prevTotalG = totalG;
        hasPrevG = true;
    }

    summary.max_g_force = maxG;
    summary.max_lateral_g = maxLatG;
    summary.avg_g_force = sumG / sampleCount;
    summary.rms_vibration = sqrtf(sumDevSq / sampleCount);
    summary.avg_x = sumX / sampleCount;
    summary.avg_y = sumY / sampleCount;
    summary.avg_z = sumZ / sampleCount;
    summary.peak_jerk = maxJerk;
    summary.valid = true;

    return summary;
}

void resetAccelBuffer() {
    sampleCount = 0;
}

AccelSample getLatestSample() {
    return latestSample;
}
