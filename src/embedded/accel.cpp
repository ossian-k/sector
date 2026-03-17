#include "accel.h"
#include "config.h"
#include <DFRobot_BMI160.h>
#include <Wire.h>

static DFRobot_BMI160 bmi160;

// Accumulation buffer for per-second summaries
static AccelSample sampleBuffer[ACCEL_SAMPLES_PER_SEC + 20];  // Generous buffer
static int sampleCount = 0;
static AccelSample latestSample = {0, 0, 0};

// BMI160 accelerometer scale factor for +/-4G range
// Raw value is 16-bit signed. At +/-4G: 1G = 8192 LSB
static const float ACCEL_SCALE = 4.0f / 32768.0f;

bool initAccel() {
    // Initialise BMI160 at address 0x68
    if (bmi160.softReset() != BMI160_OK) {
        return false;
    }

    if (bmi160.I2cInit(BMI160_I2C_ADDR) != BMI160_OK) {
        return false;
    }

    return true;
}

void readAccelFIFO() {
    int16_t accelData[6];  // ax, ay, az, gx, gy, gz
    // Read multiple samples from the BMI160
    // The DFRobot library reads one sample at a time via getAccelGyroData
    for (int i = 0; i < ACCEL_SAMPLES_PER_READ; i++) {
        int result = bmi160.getAccelGyroData(accelData);
        if (result == 0) {
            AccelSample sample;
            // accelData[0..2] = accel x, y, z  (indices 3..5 = gyro)
            sample.x = accelData[0] * ACCEL_SCALE;
            sample.y = accelData[1] * ACCEL_SCALE;
            sample.z = accelData[2] * ACCEL_SCALE;

            latestSample = sample;

            if (sampleCount < (int)(sizeof(sampleBuffer) / sizeof(sampleBuffer[0]))) {
                sampleBuffer[sampleCount++] = sample;
            }
        }
    }
}

AccelSummary computeAccelSummary() {
    AccelSummary summary = {0, 0, 0, 0, 0, 0, 0, false};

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
            float jerk = fabsf(totalG - prevTotalG) / (1.0f / ACCEL_SAMPLE_RATE_HZ);
            if (jerk > maxJerk) maxJerk = jerk;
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
