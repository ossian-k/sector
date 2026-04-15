#include "accel.h"
#include "config.h"
#include <DFRobot_BMI160.h>
#include <Wire.h>
#include <math.h>

static DFRobot_BMI160 bmi160;

struct Quaternion {
    float w;
    float x;
    float y;
    float z;
};

// Accumulation buffer for per-window summaries.
static AccelSample sampleBuffer[ACCEL_SAMPLES_PER_SEC + 20];
static int sampleCount = 0;
static AccelSample latestSample = {};

static float accelBiasX = 0.0f;
static float accelBiasY = 0.0f;
static float gyroBiasX = 0.0f;
static float gyroBiasY = 0.0f;
static float gyroBiasZ = 0.0f;
static bool stationaryCalibrationValid = false;
static bool yawAlignmentValid = false;

static int stationarySummaryCount = 0;
static float stationarySumAvgAccelX = 0.0f;
static float stationarySumAvgAccelY = 0.0f;
static float stationarySumAvgGyroX = 0.0f;
static float stationarySumAvgGyroY = 0.0f;
static float stationarySumAvgGyroZ = 0.0f;

static Quaternion orientationQ = {1.0f, 0.0f, 0.0f, 0.0f};

static constexpr float CALIBRATION_MAX_RMS_VIBRATION_G = 0.05f;
static constexpr int CALIBRATION_WINDOW_SUMMARIES = 30;  // 3s at 10Hz summaries
static constexpr float CALIBRATION_ALPHA = 0.05f;
static constexpr float ACCEL_CORRECTION_ALPHA = 0.05f;
static constexpr float GPS_YAW_CORRECTION_ALPHA = 0.10f;
static constexpr float MAX_ACCEL_TRUST_DEVIATION_G = 0.15f;
static constexpr float YAW_ALIGNMENT_MAX_RATE_DPS = 5.0f;
static constexpr float YAW_ALIGNMENT_MAX_LATERAL_G = 0.08f;
static constexpr float DEG_TO_RAD_F = 0.01745329251994329577f;
static constexpr float RAD_TO_DEG_F = 57.295779513082320876f;
static constexpr float DEFAULT_SAMPLE_DT_S = 1.0f / ACCEL_SAMPLE_RATE_HZ;
static constexpr uint8_t REG_GYRO_RANGE_ADDR = 0x43;
static constexpr uint8_t REG_GYRO_RANGE_2000_DPS = 0x00;

// BMI160 scale factors.
static const float ACCEL_SCALE = (float)ACCEL_FULL_SCALE_G / 32768.0f;
static const float GYRO_SCALE_DPS = GYRO_FULL_SCALE_DPS / 32768.0f;

static float wrapAngleDeg(float angleDeg) {
    while (angleDeg < 0.0f) angleDeg += 360.0f;
    while (angleDeg >= 360.0f) angleDeg -= 360.0f;
    return angleDeg;
}

static float wrapDeltaDeg(float deltaDeg) {
    while (deltaDeg > 180.0f) deltaDeg -= 360.0f;
    while (deltaDeg < -180.0f) deltaDeg += 360.0f;
    return deltaDeg;
}

static float blendAngleDeg(float currentDeg, float targetDeg, float alpha) {
    return wrapAngleDeg(currentDeg + alpha * wrapDeltaDeg(targetDeg - currentDeg));
}

static void normalizeQuaternion(Quaternion &q) {
    const float mag = sqrtf(q.w * q.w + q.x * q.x + q.y * q.y + q.z * q.z);
    if (mag <= 0.0f) {
        q = {1.0f, 0.0f, 0.0f, 0.0f};
        return;
    }
    q.w /= mag;
    q.x /= mag;
    q.y /= mag;
    q.z /= mag;
}

static Quaternion quaternionFromEuler(float rollRad, float pitchRad, float yawRad) {
    const float cr = cosf(rollRad * 0.5f);
    const float sr = sinf(rollRad * 0.5f);
    const float cp = cosf(pitchRad * 0.5f);
    const float sp = sinf(pitchRad * 0.5f);
    const float cy = cosf(yawRad * 0.5f);
    const float sy = sinf(yawRad * 0.5f);

    Quaternion q = {
        cr * cp * cy + sr * sp * sy,
        sr * cp * cy - cr * sp * sy,
        cr * sp * cy + sr * cp * sy,
        cr * cp * sy - sr * sp * cy,
    };
    normalizeQuaternion(q);
    return q;
}

static void eulerFromQuaternion(const Quaternion &q, float &rollRad, float &pitchRad, float &yawRad) {
    const float sinr_cosp = 2.0f * (q.w * q.x + q.y * q.z);
    const float cosr_cosp = 1.0f - 2.0f * (q.x * q.x + q.y * q.y);
    rollRad = atan2f(sinr_cosp, cosr_cosp);

    const float sinp = 2.0f * (q.w * q.y - q.z * q.x);
    if (fabsf(sinp) >= 1.0f) {
        pitchRad = copysignf(1.57079632679f, sinp);
    } else {
        pitchRad = asinf(sinp);
    }

    const float siny_cosp = 2.0f * (q.w * q.z + q.x * q.y);
    const float cosy_cosp = 1.0f - 2.0f * (q.y * q.y + q.z * q.z);
    yawRad = atan2f(siny_cosp, cosy_cosp);
}

static void integrateQuaternion(Quaternion &q, float gxRad, float gyRad, float gzRad, float dtSec) {
    const Quaternion qDot = {
        0.5f * (-q.x * gxRad - q.y * gyRad - q.z * gzRad),
        0.5f * ( q.w * gxRad + q.y * gzRad - q.z * gyRad),
        0.5f * ( q.w * gyRad - q.x * gzRad + q.z * gxRad),
        0.5f * ( q.w * gzRad + q.x * gyRad - q.y * gxRad),
    };

    q.w += qDot.w * dtSec;
    q.x += qDot.x * dtSec;
    q.y += qDot.y * dtSec;
    q.z += qDot.z * dtSec;
    normalizeQuaternion(q);
}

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
    resetAccelCalibrationState();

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
    return Wire.endTransmission() == 0;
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

            latestSample = sample;

            if (sampleCount < (int)(sizeof(sampleBuffer) / sizeof(sampleBuffer[0]))) {
                sampleBuffer[sampleCount++] = sample;
            }
        }
    }

#if IMU_TIMING_DEBUG
    Serial.printf("[IMU] total readAccelFIFO: %lu us\n", (unsigned long)(micros() - totalStartUs));
#endif
}

AccelSummary computeAccelSummary(bool gpsValid, float speedMph, float gpsHeadingDeg) {
    AccelSummary summary = {};
    if (sampleCount == 0) {
        return summary;
    }

    float maxG = 0.0f;
    float sumG = 0.0f;
    float sumDevSq = 0.0f;
    float sumX = 0.0f, sumY = 0.0f, sumZ = 0.0f;
    float sumGx = 0.0f, sumGy = 0.0f, sumGz = 0.0f;
    float maxJerk = 0.0f;
    bool hasPrevG = false;
    float prevTotalG = 0.0f;

    for (int i = 0; i < sampleCount; i++) {
        const float ax = sampleBuffer[i].x;
        const float ay = sampleBuffer[i].y;
        const float az = sampleBuffer[i].z;
        const float totalG = sqrtf(ax * ax + ay * ay + az * az);

        if (totalG > maxG) maxG = totalG;
        sumG += totalG;
        const float dev = totalG - 1.0f;
        sumDevSq += dev * dev;
        sumX += ax;
        sumY += ay;
        sumZ += az;
        sumGx += sampleBuffer[i].gx;
        sumGy += sampleBuffer[i].gy;
        sumGz += sampleBuffer[i].gz;

        if (hasPrevG) {
            uint32_t dtMs = sampleBuffer[i].ts - sampleBuffer[i - 1].ts;
            if (dtMs == 0) dtMs = (uint32_t)(DEFAULT_SAMPLE_DT_S * 1000.0f);
            float jerk = fabsf(totalG - prevTotalG) / (dtMs / 1000.0f);
            if (jerk > maxJerk) maxJerk = jerk;
        }
        prevTotalG = totalG;
        hasPrevG = true;
    }

    summary.max_g_force = maxG;
    summary.avg_g_force = sumG / sampleCount;
    summary.rms_vibration = sqrtf(sumDevSq / sampleCount);
    summary.avg_x = sumX / sampleCount;
    summary.avg_y = sumY / sampleCount;
    summary.avg_z = sumZ / sampleCount;
    summary.gyro_x = sumGx / sampleCount;
    summary.gyro_y = sumGy / sampleCount;
    summary.gyro_z = sumGz / sampleCount;
    summary.peak_jerk = maxJerk;

    const bool stationaryEligible =
        gpsValid &&
        speedMph <= STATIONARY_SPEED_MPH &&
        summary.rms_vibration <= CALIBRATION_MAX_RMS_VIBRATION_G;

    if (stationaryEligible) {
        stationarySummaryCount++;
        stationarySumAvgAccelX += summary.avg_x;
        stationarySumAvgAccelY += summary.avg_y;
        stationarySumAvgGyroX += summary.gyro_x;
        stationarySumAvgGyroY += summary.gyro_y;
        stationarySumAvgGyroZ += summary.gyro_z;

        if (stationarySummaryCount >= CALIBRATION_WINDOW_SUMMARIES) {
            const float windowAccelX = stationarySumAvgAccelX / stationarySummaryCount;
            const float windowAccelY = stationarySumAvgAccelY / stationarySummaryCount;
            const float windowGyroX = stationarySumAvgGyroX / stationarySummaryCount;
            const float windowGyroY = stationarySumAvgGyroY / stationarySummaryCount;
            const float windowGyroZ = stationarySumAvgGyroZ / stationarySummaryCount;

            if (!stationaryCalibrationValid) {
                accelBiasX = windowAccelX;
                accelBiasY = windowAccelY;
                gyroBiasX = windowGyroX;
                gyroBiasY = windowGyroY;
                gyroBiasZ = windowGyroZ;
                stationaryCalibrationValid = true;
            } else {
                accelBiasX += CALIBRATION_ALPHA * (windowAccelX - accelBiasX);
                accelBiasY += CALIBRATION_ALPHA * (windowAccelY - accelBiasY);
                gyroBiasX += CALIBRATION_ALPHA * (windowGyroX - gyroBiasX);
                gyroBiasY += CALIBRATION_ALPHA * (windowGyroY - gyroBiasY);
                gyroBiasZ += CALIBRATION_ALPHA * (windowGyroZ - gyroBiasZ);
            }
        }
    } else {
        stationarySummaryCount = 0;
        stationarySumAvgAccelX = 0.0f;
        stationarySumAvgAccelY = 0.0f;
        stationarySumAvgGyroX = 0.0f;
        stationarySumAvgGyroY = 0.0f;
        stationarySumAvgGyroZ = 0.0f;
    }

    Quaternion q = orientationQ;
    float sumLongG = 0.0f;
    float sumLatG = 0.0f;
    float sumVertG = 0.0f;
    float sumYawRate = 0.0f;
    float maxLatG = 0.0f;
    float lastRollRad = 0.0f;
    float lastPitchRad = 0.0f;
    float lastYawRad = 0.0f;

    for (int i = 0; i < sampleCount; i++) {
        const float rawAx = sampleBuffer[i].x - accelBiasX;
        const float rawAy = sampleBuffer[i].y - accelBiasY;
        const float rawAz = sampleBuffer[i].z;
        const float correctedGx = sampleBuffer[i].gx - gyroBiasX;
        const float correctedGy = sampleBuffer[i].gy - gyroBiasY;
        const float correctedGz = sampleBuffer[i].gz - gyroBiasZ;

        float dtSec = DEFAULT_SAMPLE_DT_S;
        if (i > 0) {
            const uint32_t dtMs = sampleBuffer[i].ts - sampleBuffer[i - 1].ts;
            if (dtMs > 0) {
                dtSec = dtMs / 1000.0f;
            }
        }

        integrateQuaternion(q,
                            correctedGx * DEG_TO_RAD_F,
                            correctedGy * DEG_TO_RAD_F,
                            correctedGz * DEG_TO_RAD_F,
                            dtSec);

        eulerFromQuaternion(q, lastRollRad, lastPitchRad, lastYawRad);

        const float accelMag = sqrtf(rawAx * rawAx + rawAy * rawAy + rawAz * rawAz);
        if (fabsf(accelMag - 1.0f) <= MAX_ACCEL_TRUST_DEVIATION_G) {
            const float accelRollRad = atan2f(rawAy, rawAz);
            const float accelPitchRad = atan2f(-rawAx, sqrtf(rawAy * rawAy + rawAz * rawAz));
            lastRollRad += ACCEL_CORRECTION_ALPHA * (accelRollRad - lastRollRad);
            lastPitchRad += ACCEL_CORRECTION_ALPHA * (accelPitchRad - lastPitchRad);
            q = quaternionFromEuler(lastRollRad, lastPitchRad, lastYawRad);
        }

        const float gravityLong = -sinf(lastPitchRad);
        const float gravityLat = sinf(lastRollRad) * cosf(lastPitchRad);
        const float gravityVert = cosf(lastRollRad) * cosf(lastPitchRad);

        const float correctedLongG = rawAx - gravityLong;
        const float correctedLatG = rawAy - gravityLat;
        const float correctedVertG = rawAz - gravityVert;

        sumLongG += correctedLongG;
        sumLatG += correctedLatG;
        sumVertG += correctedVertG;
        sumYawRate += correctedGz;

        const float absLatG = fabsf(correctedLatG);
        if (absLatG > maxLatG) maxLatG = absLatG;
    }

    float fusedHeadingDeg = wrapAngleDeg(lastYawRad * RAD_TO_DEG_F);
    summary.longitudinal_g = sumLongG / sampleCount;
    summary.lateral_g = sumLatG / sampleCount;
    summary.vertical_g = sumVertG / sampleCount;
    summary.yaw_rate_dps = sumYawRate / sampleCount;
    summary.max_lateral_g = maxLatG;

    const bool canYawAlign =
        gpsValid &&
        speedMph >= ORIENTATION_MIN_GPS_SPEED_MPH &&
        fabsf(summary.yaw_rate_dps) <= YAW_ALIGNMENT_MAX_RATE_DPS &&
        fabsf(summary.lateral_g) <= YAW_ALIGNMENT_MAX_LATERAL_G;

    if (canYawAlign) {
        fusedHeadingDeg = blendAngleDeg(fusedHeadingDeg, gpsHeadingDeg, GPS_YAW_CORRECTION_ALPHA);
        yawAlignmentValid = true;
        q = quaternionFromEuler(lastRollRad, lastPitchRad, fusedHeadingDeg * DEG_TO_RAD_F);
    }

    orientationQ = q;
    summary.fused_heading_deg = fusedHeadingDeg;
    summary.roll_deg = lastRollRad * RAD_TO_DEG_F;
    summary.pitch_deg = lastPitchRad * RAD_TO_DEG_F;
    summary.orientation_confidence =
        (stationaryCalibrationValid ? 0.5f : 0.2f) +
        (yawAlignmentValid ? 0.5f : (gpsValid && speedMph >= ORIENTATION_MIN_GPS_SPEED_MPH ? 0.2f : 0.0f));
    if (summary.orientation_confidence > 1.0f) {
        summary.orientation_confidence = 1.0f;
    }
    summary.valid = true;
    return summary;
}

void resetAccelBuffer() {
    sampleCount = 0;
}

void resetAccelCalibrationState() {
    accelBiasX = 0.0f;
    accelBiasY = 0.0f;
    gyroBiasX = 0.0f;
    gyroBiasY = 0.0f;
    gyroBiasZ = 0.0f;
    stationaryCalibrationValid = false;
    yawAlignmentValid = false;
    stationarySummaryCount = 0;
    stationarySumAvgAccelX = 0.0f;
    stationarySumAvgAccelY = 0.0f;
    stationarySumAvgGyroX = 0.0f;
    stationarySumAvgGyroY = 0.0f;
    stationarySumAvgGyroZ = 0.0f;
    orientationQ = {1.0f, 0.0f, 0.0f, 0.0f};
    latestSample = {};
}

AccelSample getLatestSample() {
    return latestSample;
}
