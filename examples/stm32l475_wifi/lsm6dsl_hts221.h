#ifndef LSM6DSL_HTS221_H
#define LSM6DSL_HTS221_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Initialize onboard LSM6DSL (6-axis IMU @ 0x6A, 416 Hz, +/-2g, +/-250 dps).
 * Returns WHO_AM_I byte (0x6A on success, 0x00 on error). */
uint8_t lsm6dsl_init(void);

/* Read one synchronized accel+gyro sample:
 *   out6[0..2] = ax, ay, az in g
 *   out6[3..5] = gx, gy, gz in dps */
bool lsm6dsl_read_sample(float out6[6]);

/* Dynamically reconfigure LSM6DSL accelerometer/gyro ODR and accel full-scale
 * over I2C2. Allowed ODR: {104, 208, 416, 833} Hz. Allowed FS: {2, 4, 8, 16} g.
 * Verifies CTRL1_XL via hardware readback and updates accel scale factor. */
bool lsm6dsl_configure(uint16_t odr_hz, uint8_t fs_g);

/* Read back actual LSM6DSL CTRL1_XL register over I2C2 and decode ODR/FS. */
bool lsm6dsl_get_cfg(uint16_t *odr_hz, uint8_t *fs_g, uint8_t *ctrl1_xl_raw);

/* Initialize onboard HTS221 (temp + humidity @ 0x5F, 1 Hz, BDU).
 * Returns WHO_AM_I byte (0xBC on success, 0x00 on error). */
uint8_t hts221_init(void);

/* Read calibrated temperature (deg C) and relative humidity (%RH). */
bool hts221_read(float *temp_c, float *rh_pct);

#ifdef __cplusplus
}
#endif

#endif /* LSM6DSL_HTS221_H */
