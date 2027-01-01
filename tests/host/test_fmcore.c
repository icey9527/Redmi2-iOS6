#include <stdio.h>
#include "fmcore.h"
static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)
int main(void)
{
    CHECK(fm_snap_khz(0) == FM_BAND_MIN_KHZ);
    CHECK(fm_snap_khz(200000) == FM_BAND_MAX_KHZ);
    CHECK(fm_snap_khz(94100) == 94100);
    CHECK(fm_snap_khz(94124) == 94100 && fm_snap_khz(94125) == 94150);
    CHECK(fm_valid_khz(76000) && fm_valid_khz(108000) && fm_valid_khz(87500));
    CHECK(!fm_valid_khz(75950) && !fm_valid_khz(108050) && !fm_valid_khz(94125));
    CHECK(fm_step_khz(94100, 1) == 94150 && fm_step_khz(94100, -1) == 94050);
    CHECK(fm_step_khz(FM_BAND_MAX_KHZ, 1) == FM_BAND_MIN_KHZ);
    CHECK(fm_step_khz(FM_BAND_MIN_KHZ, -1) == FM_BAND_MAX_KHZ);
    CHECK(fm_step_khz(94100, 0) == 94100);
    struct fm_state s;
    fm_init(&s);
    CHECK(!s.on && s.freq_khz == 0 && s.stereo == -1);
    CHECK(fm_tune(&s, 70000) == -1 && !s.on);
    CHECK(fm_tune(&s, 94110) == 0 && s.on && s.freq_khz == 94100);
    fm_off(&s);
    CHECK(!s.on && s.freq_khz == 94100);
    printf("fmcore: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
