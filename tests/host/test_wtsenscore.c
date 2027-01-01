/* kext/msmio/wtsenscore.c: WT88047 sensor conversions, hand-checked vectors. */
#include <stdio.h>
#include <string.h>

#include "wtsenscore.h"

static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

int main(void)
{
    CHECK(wt_mpu_kind(0x68) == WT_MPU_6050);
    CHECK(wt_mpu_kind(0x70) == WT_MPU_6500);
    CHECK(wt_mpu_kind(0x19) == WT_MPU_6880);
    CHECK(wt_mpu_kind(0x00) == WT_MPU_NONE);
    CHECK(wt_mpu_kind(0xFF) == WT_MPU_NONE);
    CHECK(!strcmp(wt_mpu_name(WT_MPU_6050), "MPU6050"));

    CHECK(wt_ak09911_ok(0x48, 0x05));
    CHECK(!wt_ak09911_ok(0x48, 0x04));
    CHECK(!wt_ak09911_ok(0x00, 0x00));
    CHECK(wt_ltr559_ok(0x92, 0x05));
    CHECK(wt_ltr559_ok(0x90, 0x05));        /* another revision of part 9 */
    CHECK(!wt_ltr559_ok(0x92, 0x00));
    CHECK(!wt_ltr559_ok(0x00, 0x00));

    const uint8_t be[2] = { 0x40, 0x00 }, ben[2] = { 0xC0, 0x00 };
    CHECK(wt_be16(be) == 16384);
    CHECK(wt_be16(ben) == -16384);
    const uint8_t le[2] = { 0x00, 0x04 };
    CHECK(wt_le16(le) == 0x0400);

    /* Flat on its back: z = +1 g. Mount matrix negates y only. */
    int32_t g[3];
    const int16_t flat[3] = { 0, 0, 16384 };
    wt_mpu_accel_g(flat, g);
    CHECK(g[0] == 0 && g[1] == 0 && g[2] == 65536);
    const int16_t tilted[3] = { 8192, 8192, -16384 };
    wt_mpu_accel_g(tilted, g);
    CHECK(g[0] == 32768 && g[1] == -32768 && g[2] == -65536);
    const int16_t extreme[3] = { -32768, -32768, 32767 };
    wt_mpu_accel_g(extreme, g);
    CHECK(g[0] == -131072 && g[1] == 131072 && g[2] == 131068);

    int32_t mdps[3];
    const int16_t spin[3] = { 131, -262, 0 };   /* 1 dps, -2 dps before mount */
    wt_mpu_gyro_mdps(spin, mdps);
    CHECK(mdps[0] == 1000 && mdps[1] == 2000 && mdps[2] == 0);
    const int16_t still[3] = { 0, 0, 0 };
    wt_mpu_gyro_mdps(still, mdps);
    CHECK(mdps[0] == 0 && mdps[1] == 0 && mdps[2] == 0);

    /* Lux: ratio branches, gain division, infrared-only and dark. */
    CHECK(wt_ltr559_lux(0, 0, 4) == 0);
    CHECK(wt_ltr559_lux(1000, 0, 1) == 1770);           /* 1.77 * 1000, coeff. x100 */
    CHECK(wt_ltr559_lux(1000, 0, 4) == 442);
    CHECK(wt_ltr559_lux(1000, 1000, 1) == 2330);        /* ratio .5: (428-195)*10 */
    CHECK(wt_ltr559_lux(300, 700, 1) == 261);           /* ratio .7: 177+84 */
    CHECK(wt_ltr559_lux(100, 900, 1) == 0);             /* ratio .9: all infrared */
    CHECK(wt_ltr559_lux(1000, 0, 0) == 0);

    /* Proximity hysteresis: hi 350, lo 233. */
    CHECK(wt_prox_near(350, 0, 350, 233) == 1);
    CHECK(wt_prox_near(300, 1, 350, 233) == 1);         /* in the band: stays */
    CHECK(wt_prox_near(300, 0, 350, 233) == 0);
    CHECK(wt_prox_near(233, 1, 350, 233) == 0);
    CHECK(wt_prox_near(0, 1, 350, 233) == 0);
    CHECK(wt_prox_near(2047, 0, 350, 233) == 1);

    printf("test_wtsenscore: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
