/* WT88047 discrete sensors: pure conversions (see wtsenscore.h). */
#include "wtsenscore.h"

int wt_mpu_kind(uint8_t whoami)
{
    switch (whoami) {
    case 0x68: return WT_MPU_6050;
    case 0x70: return WT_MPU_6500;
    case 0x19:
    case 0x78: return WT_MPU_6880;   /* WT88047 real silicon WHO_AM_I = 0x78 */
    case 0x71: return WT_MPU_9250;
    default:   return WT_MPU_NONE;
    }
}

const char *wt_mpu_name(int kind)
{
    switch (kind) {
    case WT_MPU_6050: return "MPU6050";
    case WT_MPU_6500: return "MPU6500";
    case WT_MPU_6880: return "MPU6880";
    case WT_MPU_9250: return "MPU9250";
    default:          return "none";
    }
}

int wt_ak09911_ok(uint8_t wia1, uint8_t wia2)
{
    return wia1 == 0x48u && wia2 == 0x05u;
}

int wt_ltr559_ok(uint8_t part_id, uint8_t manufac_id)
{
    /* PART_ID 0x92 (part 9, revision 2), MANUFAC_ID 0x05. Accept any
     * revision of part 9; the maker byte is the stricter check. */
    return (part_id & 0xF0u) == 0x90u && manufac_id == 0x05u;
}

int16_t wt_be16(const uint8_t *p)
{
    return (int16_t)((uint16_t)p[0] << 8 | p[1]);
}

uint16_t wt_le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (uint16_t)p[1] << 8);
}

void wt_mpu_accel_g(const int16_t raw[3], int32_t g[3])
{
    g[0] = (int32_t)raw[0] * 4;
    g[1] = -(int32_t)raw[1] * 4;
    g[2] = (int32_t)raw[2] * 4;
}

void wt_mpu_gyro_mdps(const int16_t raw[3], int32_t mdps[3])
{
    mdps[0] = (int32_t)raw[0] * 1000 / 131;
    mdps[1] = -(int32_t)raw[1] * 1000 / 131;
    mdps[2] = (int32_t)raw[2] * 1000 / 131;
}

uint32_t wt_ltr559_lux(uint16_t ch0, uint16_t ch1, uint32_t gain)
{
    uint32_t sum = (uint32_t)ch0 + ch1;
    if (!sum || !gain)
        return 0;
    /* ratio = ch1/sum, compared without floating point; Lite-On's
     * coefficients scaled by 100 (17743 -> 177) so everything stays in
     * 32 bits and no 64-bit divide is pulled into the kext slot. The
     * second branch can go slightly negative near its top edge. */
    int32_t lux100;
    if ((uint32_t)ch1 * 100u < sum * 45u)
        lux100 = 177 * (int32_t)ch0 + 111 * (int32_t)ch1;
    else if ((uint32_t)ch1 * 100u < sum * 64u)
        lux100 = 428 * (int32_t)ch0 - 195 * (int32_t)ch1;
    else if ((uint32_t)ch1 * 100u < sum * 85u)
        lux100 = 59 * (int32_t)ch0 + 12 * (int32_t)ch1;
    else
        return 0;                   /* nearly all infrared: no visible lux */
    if (lux100 <= 0)
        return 0;
    return (uint32_t)lux100 / (100u * gain);
}

int wt_prox_near(uint16_t count, int was_near, uint16_t hi, uint16_t lo)
{
    if (count >= hi)
        return 1;
    if (count <= lo)
        return 0;
    return was_near != 0;
}
