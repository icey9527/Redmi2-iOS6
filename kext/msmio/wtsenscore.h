/*
 * WT88047 (Redmi 2) discrete sensors: the arithmetic, no hardware access,
 * so tests/host/test_wtsenscore.c runs it on the host. The bus work is
 * wtsens.c; the iOS-facing services are sens.c.
 *
 * Parts (batch-varying, probed at runtime, never assumed):
 *   IMU    MPU6050 family at 0x68 on BLSP1 QUP2 (blsp_i2c2), IRQ GPIO 115,
 *          L17 2.85 V + L6 1.8 V. Mainline DTS compatible invensense,mpu6880,
 *          mount-matrix 1,0,0 / 0,-1,0 / 0,0,1.
 *   ALS/PS LTR559 at 0x23 (downstream batches; not in the mainline DTS).
 *   Compass AK09911 at 0x0c or YAS537 at 0x2e, one or the other per batch.
 */
#ifndef WTSENSCORE_H
#define WTSENSCORE_H

#include <stdint.h>

#define WT_MPU_ADDR     0x68u
#define WT_LTR_ADDR     0x23u
#define WT_AK_ADDR      0x0cu
#define WT_YAS_ADDR     0x2eu

/* WHO_AM_I (0x75) values seen across the family; 0 = not one of ours. */
enum { WT_MPU_NONE = 0, WT_MPU_6050, WT_MPU_6500, WT_MPU_6880, WT_MPU_9250 };
int wt_mpu_kind(uint8_t whoami);
const char *wt_mpu_name(int kind);

/* AK09911 WIA1/WIA2 (0x00/0x01); LTR559 PART_ID/MANUFAC_ID (0x86/0x87). */
int wt_ak09911_ok(uint8_t wia1, uint8_t wia2);
int wt_ltr559_ok(uint8_t part_id, uint8_t manufac_id);

int16_t wt_be16(const uint8_t *p);          /* MPU registers are big-endian */
uint16_t wt_le16(const uint8_t *p);         /* LTR559 data is little-endian */

/* Accel raw counts at +/-2 g (16384 LSB/g) to g in 16.16, with the DTS
 * mount matrix applied (x kept, y negated, z kept). Exact: 65536/16384 = 4. */
void wt_mpu_accel_g(const int16_t raw[3], int32_t g[3]);

/* Gyro raw counts at +/-250 dps (131 LSB per dps) to milli-dps, same mount
 * matrix. There is no gyro service in sens.c yet (iOS 6 CoreMotion gyro is
 * a separate service), so wtsens.c only logs/notes this for now. */
void wt_mpu_gyro_mdps(const int16_t raw[3], int32_t mdps[3]);

/* LTR559 lux from the two ALS channels, Lite-On's ratio formula, at the
 * given gain and 100 ms integration (ALS_INT = 1). Integer arithmetic. */
uint32_t wt_ltr559_lux(uint16_t ch0, uint16_t ch1, uint32_t gain);

/* Proximity hysteresis on the 11-bit PS count: near at >= hi, far at <= lo,
 * unchanged in between. Thresholds need on-device calibration (glass
 * reflection varies); wtsens.c takes them from the psnear= boot-arg. */
int wt_prox_near(uint16_t count, int was_near, uint16_t hi, uint16_t lo);

#endif
