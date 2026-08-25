#include "accel.h"
#include "config.h"
#include <DFRobot_BMI160.h>
#include <Wire.h>
#include <math.h>

// Record v3: this file computes summaries only. The orientation-calibration
// state machine — quaternion integration, persisted quaternion/gyro biases,
// GPS-heading blending, the gravity nudge, stationary/yaw/dynamic-freeze
// windows, and the corrected G outputs — has been deleted wholesale.
//
// Why, in one line: the persisted quaternion's yaw was blended toward absolute
// GPS course, which is a world-frame heading rather than a fixed
// sensor-to-vehicle mounting offset, and it was never applied to the reported
// longitudinal/lateral G anyway. The server estimates the mount transform from
// many independent stops and turns instead. See
// IMU_ORIENTATION_CORRECTION_PLAN.md.
//
// The old NVS namespace "imu_cal" is deliberately NOT erased here. Stale keys
// are harmless, and automatic deletion during a fleet rollout creates an
// unnecessary recovery risk.

static DFRobot_BMI160 bmi160;

// Accumulation buffer for per-window summaries.
static AccelSample sampleBuffer[ACCEL_SAMPLES_PER_SEC + 20];
static int sampleCount = 0;

// Final sample of the previous window, carried forward so the step across the
// window boundary is counted in accel_path and considered for peak jerk. At
// 50 Hz with 100 ms windows there are 5 samples and therefore 5 steps per
// window; without this carry only 4 would be counted and one step in five
// would be silently dropped.
static AccelSample prevWindowSample = {};
static bool hasPrevWindowSample = false;

static constexpr float DEFAULT_SAMPLE_DT_S = 1.0f / ACCEL_SAMPLE_RATE_HZ;
static constexpr uint8_t REG_GYRO_RANGE_ADDR = 0x43;
static constexpr uint8_t REG_GYRO_RANGE_2000_DPS = 0x00;

// A boundary step is only joined if the gap is plausible. After a logging
// pause, a dropped window, or a session restart the carried sample is stale and
// differencing against it would fabricate an enormous jerk and inflate
// accel_path. Three nominal steps is generous for jitter while still rejecting
// a real discontinuity.
static constexpr uint32_t MAX_BOUNDARY_GAP_MS =
    (uint32_t)(3.0f * DEFAULT_SAMPLE_DT_S * 1000.0f);

// BMI160 scale factors.
static const float ACCEL_SCALE = (float)ACCEL_FULL_SCALE_G / 32768.0f;
static const float GYRO_SCALE_DPS = GYRO_FULL_SCALE_DPS / 32768.0f;

// Direct I2C burst read of BMI160 gyro+accel registers (0x0C-0x17).
static bool readBMI160Direct(int16_t *data) {
    Wire.beginTransmission(BMI160_I2C_ADDR);
    Wire.write(0x0C);
    if (Wire.endTransmission(false) != 0) {
        return false;
    }

    const uint8_t kExpectedBytes = 12;
    if (Wire.requestFrom((uint8_t)BMI160_I2C_ADDR, kExpectedBytes) != kExpectedBytes) {
        return false;
    }

    uint8_t *raw = reinterpret_cast<uint8_t *>(data);
    for (uint8_t i = 0; i < kExpectedBytes; ++i) {
        raw[i] = (uint8_t)Wire.read();
    }
    return true;
}

bool initAccel() {
    resetAccelState();

    if (bmi160.I2cInit(BMI160_I2C_ADDR) != BMI160_OK) {
        return false;
    }

    Wire.setClock(I2C_BUS_HZ);

#if   ACCEL_FULL_SCALE_G == 2
    const uint8_t kAccelRangeReg = BMI160_ACCEL_RANGE_2G;
#elif ACCEL_FULL_SCALE_G == 4
    const uint8_t kAccelRangeReg = BMI160_ACCEL_RANGE_4G;
#elif ACCEL_FULL_SCALE_G == 8
    const uint8_t kAccelRangeReg = BMI160_ACCEL_RANGE_8G;
#elif ACCEL_FULL_SCALE_G == 16
    const uint8_t kAccelRangeReg = BMI160_ACCEL_RANGE_16G;
#else
#error "ACCEL_FULL_SCALE_G must be 2, 4, 8, or 16"
#endif

    Wire.beginTransmission(BMI160_I2C_ADDR);
    Wire.write(BMI160_ACCEL_RANGE_ADDR);
    Wire.write(kAccelRangeReg);
    if (Wire.endTransmission() != 0) {
        return false;
    }

    Wire.beginTransmission(BMI160_I2C_ADDR);
    Wire.write(REG_GYRO_RANGE_ADDR);
    Wire.write(REG_GYRO_RANGE_2000_DPS);
    if (Wire.endTransmission() != 0) {
        return false;
    }

    return true;
}

void readAccelFIFO() {
    int16_t accelData[6];  // gx, gy, gz, ax, ay, az
#if IMU_TIMING_DEBUG
    const uint32_t totalStartUs = micros();
#endif

    for (int i = 0; i < ACCEL_SAMPLES_PER_READ; i++) {
#if IMU_TIMING_DEBUG
        const uint32_t sampleStartUs = micros();
#endif
        bool result = readBMI160Direct(accelData);
#if IMU_TIMING_DEBUG
        Serial.printf("[IMU] sample %d: %lu us\n", i, (unsigned long)(micros() - sampleStartUs));
#endif
        if (result) {
            AccelSample sample = {};
            float rawGyro[3] = {
                accelData[0] * GYRO_SCALE_DPS,
                accelData[1] * GYRO_SCALE_DPS,
                accelData[2] * GYRO_SCALE_DPS
            };
            float rawAccel[3] = {
                accelData[3] * ACCEL_SCALE,
                accelData[4] * ACCEL_SCALE,
                accelData[5] * ACCEL_SCALE
            };

            sample.x  = rawAccel[ACCEL_FORWARD_AXIS]  * ACCEL_FORWARD_SIGN;
            sample.y  = rawAccel[ACCEL_LATERAL_AXIS]  * ACCEL_LATERAL_SIGN;
            sample.z  = rawAccel[ACCEL_VERTICAL_AXIS] * ACCEL_VERTICAL_SIGN;
            sample.gx = rawGyro[GYRO_FORWARD_AXIS]    * GYRO_FORWARD_SIGN;
            sample.gy = rawGyro[GYRO_LATERAL_AXIS]    * GYRO_LATERAL_SIGN;
            sample.gz = rawGyro[GYRO_VERTICAL_AXIS]   * GYRO_VERTICAL_SIGN;
            sample.ts = (uint32_t)millis();

            if (sampleCount < (int)(sizeof(sampleBuffer) / sizeof(sampleBuffer[0]))) {
                sampleBuffer[sampleCount++] = sample;
            }
        }
    }

#if IMU_TIMING_DEBUG
    Serial.printf("[IMU] total readAccelFIFO: %lu us\n", (unsigned long)(micros() - totalStartUs));
#endif
}

AccelSummary computeAccelSummary() {
    AccelSummary summary = {};
    if (sampleCount == 0) {
        return summary;
    }

    float maxG = 0.0f;
    float sumDevSq = 0.0f;
    float sumX = 0.0f, sumY = 0.0f, sumZ = 0.0f;
    float sumGx = 0.0f, sumGy = 0.0f, sumGz = 0.0f;

    float accelPath = 0.0f;
    float maxJerkMag = 0.0f;
    float peakJerkX = 0.0f, peakJerkY = 0.0f, peakJerkZ = 0.0f;

    // Seed the difference chain with the previous window's final sample so the
    // boundary step is counted. If there is no carry, or the gap is
    // implausible, the first sample of this window simply starts a new chain.
    bool hasPrev = false;
    AccelSample prev = {};
    if (hasPrevWindowSample &&
        (uint32_t)(sampleBuffer[0].ts - prevWindowSample.ts) <= MAX_BOUNDARY_GAP_MS) {
        prev = prevWindowSample;
        hasPrev = true;
    }

    for (int i = 0; i < sampleCount; i++) {
        const AccelSample &s = sampleBuffer[i];
        const float totalG = sqrtf(s.x * s.x + s.y * s.y + s.z * s.z);

        if (totalG > maxG) maxG = totalG;
        const float dev = totalG - 1.0f;
        sumDevSq += dev * dev;

        sumX += s.x;   sumY += s.y;   sumZ += s.z;
        sumGx += s.gx; sumGy += s.gy; sumGz += s.gz;

        if (hasPrev) {
            // Difference the VECTOR, never the magnitude. Gravity is common to
            // both samples and so differences out (exactly for a non-rotating
            // sensor; under body roll or brake dive a small term survives,
            // bounded by the attitude change across the step).
            const float dx = s.x - prev.x;
            const float dy = s.y - prev.y;
            const float dz = s.z - prev.z;

            const float dist = sqrtf(dx * dx + dy * dy + dz * dz);
            accelPath += dist;

            // Jerk divides by dt, so a jittered timestamp is amplified rather
            // than averaged: at millis() resolution a 1 ms delta turns a 0.5 G
            // step into 500 G/s. This is not hypothetical — v2's peak_jerk
            // field pinned its int16 on essentially every logged day
            // (max 32.77 or 3276.5 depending on decoder era, against a median
            // of 4-5 G/s), which is what that failure looks like in the data.
            //
            // Treat an implausible interval as nominal rather than trusting
            // it. Samples arrive in FIFO batches, so the ONLY reliable
            // statement about the interval is that it should be ~1/ODR.
            // accel_path is deliberately unaffected: it never divides by dt,
            // which is one more reason it is the sturdier of the two fields.
            const uint32_t nominalDtMs = (uint32_t)(DEFAULT_SAMPLE_DT_S * 1000.0f);
            uint32_t dtMs = s.ts - prev.ts;
            if (dtMs < nominalDtMs / 2 || dtMs > nominalDtMs * 3) dtMs = nominalDtMs;
            const float invDt = 1000.0f / (float)dtMs;

            // Maximise on the jerk magnitude and keep that step's full arrow.
            // (With a constant dt this is the same step that maximises ||da||;
            // maximising the rate keeps the choice consistent when the sample
            // interval jitters, and matches the G/s unit that is stored.)
            const float jerkMag = dist * invDt;
            if (jerkMag > maxJerkMag) {
                maxJerkMag = jerkMag;
                peakJerkX = dx * invDt;
                peakJerkY = dy * invDt;
                peakJerkZ = dz * invDt;
            }
        }

        prev = s;
        hasPrev = true;
    }

    // Carry this window's final sample into the next.
    prevWindowSample = sampleBuffer[sampleCount - 1];
    hasPrevWindowSample = true;

    summary.max_g_force   = maxG;
    summary.rms_vibration = sqrtf(sumDevSq / sampleCount);
    summary.avg_x = sumX / sampleCount;
    summary.avg_y = sumY / sampleCount;
    summary.avg_z = sumZ / sampleCount;
    summary.gyro_x = sumGx / sampleCount;
    summary.gyro_y = sumGy / sampleCount;
    summary.gyro_z = sumGz / sampleCount;
    summary.peak_jerk_x = peakJerkX;
    summary.peak_jerk_y = peakJerkY;
    summary.peak_jerk_z = peakJerkZ;
    summary.accel_path = accelPath;
    summary.valid = true;
    return summary;
}

void resetAccelBuffer() {
    sampleCount = 0;
}

void resetAccelState() {
    prevWindowSample = {};
    hasPrevWindowSample = false;
}
