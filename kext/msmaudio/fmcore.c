#include "fmcore.h"

uint32_t fm_snap_khz(uint32_t khz)
{
    if (khz < FM_BAND_MIN_KHZ)
        khz = FM_BAND_MIN_KHZ;
    if (khz > FM_BAND_MAX_KHZ)
        khz = FM_BAND_MAX_KHZ;
    uint32_t off = khz - FM_BAND_MIN_KHZ;
    off = (off + FM_STEP_KHZ / 2u) / FM_STEP_KHZ * FM_STEP_KHZ;
    khz = FM_BAND_MIN_KHZ + off;
    return khz > FM_BAND_MAX_KHZ ? FM_BAND_MAX_KHZ : khz;
}

int fm_valid_khz(uint32_t khz)
{
    return khz >= FM_BAND_MIN_KHZ && khz <= FM_BAND_MAX_KHZ &&
           (khz - FM_BAND_MIN_KHZ) % FM_STEP_KHZ == 0;
}

uint32_t fm_step_khz(uint32_t khz, int dir)
{
    khz = fm_snap_khz(khz);
    if (dir > 0)
        return khz >= FM_BAND_MAX_KHZ ? FM_BAND_MIN_KHZ : khz + FM_STEP_KHZ;
    if (dir < 0)
        return khz <= FM_BAND_MIN_KHZ ? FM_BAND_MAX_KHZ : khz - FM_STEP_KHZ;
    return khz;
}

void fm_init(struct fm_state *s)
{
    s->on = 0;
    s->freq_khz = 0;
    s->stereo = -1;
    s->rssi = -1;
}

int fm_tune(struct fm_state *s, uint32_t khz)
{
    if (khz < FM_BAND_MIN_KHZ || khz > FM_BAND_MAX_KHZ)
        return -1;
    s->freq_khz = fm_snap_khz(khz);
    s->on = 1;
    s->stereo = -1;
    s->rssi = -1;
    return 0;
}

void fm_off(struct fm_state *s)
{
    s->on = 0;
    s->stereo = -1;
    s->rssi = -1;
}
