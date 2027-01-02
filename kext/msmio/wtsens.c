/*
 * WT88047 (Redmi 2) discrete sensors on BLSP1 QUP2 (blsp_i2c2, GPIO 6/7):
 * an MPU6050-family IMU at 0x68, an LTR559 light/proximity sensor at 0x23
 * and a compass (AK09911 at 0x0c or YAS537 at 0x2e, batch-varying). This
 * board has no STM32 sensor hub, so hub.c can never feed sens.c here; this
 * thread probes the bus and, if it finds the discrete parts, polls them
 * into sens_accel()/sens_lux()/sens_prox(). If it finds neither the IMU
 * nor the LTR559 it hands over to hub_start() unchanged (surnia), after
 * restoring the QUP2 pins to function 3, the surnia touchscreen's setting.
 *
 * The QUP I2C master itself is kext/msmfb/qup.c, called by address like
 * the other msmfb symbols (IO_FB_SYMS in the Makefile); its register
 * windows are in iomap.c. Supplies L17 (2.85 V) and L6 (1.8 V) are shared
 * with the touchscreen and never switched off here.
 *
 * Gyro and compass are read and logged/noted only: sens.c exposes the
 * accelerometer, light and proximity services backboardd looks for, while
 * iOS 6 CoreMotion gyro/compass go through separate services that do not
 * exist in this port yet. The data path is ready for them; do not claim
 * apps can see a gyro or a heading until those services land.
 *
 * Boot-args: wtsens=0 disables this probe entirely (straight to the hub),
 * psnear=<count> sets the proximity near threshold (far = 2/3 of it).
 * Not yet verified on hardware: pin function (3 tried, then 2), which
 * compass this unit carries, and the proximity threshold.
 */
#include "kern.h"
#include "soc.h"
#include "qup.h"
#include "msmio.h"
#include "wtsenscore.h"

#define LOG(fmt, ...) IOLog("msmwtsens: " fmt "\n", ##__VA_ARGS__)

static struct qup bus = { "QUP2", BLSP1_QUP2_BASE, GCC_BLSP1_QUP2_I2C_CMD_RCGR,
                          GCC_BLSP1_QUP2_I2C_CBCR, 0, 0 };

static volatile uint32_t want_us[4];        /* by SENS_*, from sens.c */

void wtsens_set_interval(int kind, uint32_t us)
{
    if (kind >= SENS_ACCEL && kind <= SENS_PROX)
        want_us[kind] = us;
}

static int rd(uint8_t addr, uint8_t reg, uint8_t *v, unsigned n)
{
    return qup_xfer(&bus, addr, &reg, 1, v, n);
}

static int wr(uint8_t addr, uint8_t reg, uint8_t val)
{
    uint8_t w[2] = { reg, val };
    return qup_xfer(&bus, addr, w, 2, 0, 0);
}

static void pins(unsigned func)
{
    msm_writel(func << 2, TLMM_GPIO_CFG(WT88047_SENS_SDA_GPIO));
    msm_writel(func << 2, TLMM_GPIO_CFG(WT88047_SENS_SCL_GPIO));
}

/* ---- MPU6050 family ---- */
#define MPU_SMPLRT_DIV   0x19u
#define MPU_CONFIG       0x1Au
#define MPU_GYRO_CONFIG  0x1Bu
#define MPU_ACCEL_CONFIG 0x1Cu
#define MPU_INT_PIN_CFG  0x37u
#define MPU_ACCEL_XOUT   0x3Bu      /* accel, temp, gyro: 14 bytes */
#define MPU_USER_CTRL    0x6Au
#define MPU_PWR_MGMT_1   0x6Bu
#define MPU_WHO_AM_I     0x75u

static int mpu_init(void)
{
    int bad = 0;
    bad |= wr(WT_MPU_ADDR, MPU_PWR_MGMT_1, 0x01u);  /* wake, PLL on X gyro */
    IOSleep(100);
    bad |= wr(WT_MPU_ADDR, MPU_SMPLRT_DIV, 9u);     /* 100 Hz with DLPF on */
    bad |= wr(WT_MPU_ADDR, MPU_CONFIG, 0x03u);      /* DLPF ~44 Hz */
    bad |= wr(WT_MPU_ADDR, MPU_GYRO_CONFIG, 0x00u); /* +/-250 dps, 131 LSB/dps */
    bad |= wr(WT_MPU_ADDR, MPU_ACCEL_CONFIG, 0x00u);/* +/-2 g, 16384 LSB/g */
    bad |= wr(WT_MPU_ADDR, MPU_USER_CTRL, 0x00u);   /* aux I2C master off */
    bad |= wr(WT_MPU_ADDR, MPU_INT_PIN_CFG, 0x02u); /* BYPASS_EN: a compass
                                                       behind the IMU shows
                                                       on this bus */
    return bad ? -1 : 0;
}

/* ---- LTR559 ---- */
#define LTR_ALS_CONTR    0x80u
#define LTR_PS_CONTR     0x81u
#define LTR_PS_N_PULSES  0x83u
#define LTR_ALS_MEAS     0x85u
#define LTR_PART_ID      0x86u
#define LTR_MANUFAC_ID   0x87u
#define LTR_ALS_DATA     0x88u      /* CH1 lo/hi, CH0 lo/hi; read latches all */
#define LTR_PS_DATA      0x8Du      /* 11-bit count, lo then hi[2:0] */
#define LTR_ALS_GAIN     4u

static int ltr_init(void)
{
    int bad = 0;
    bad |= wr(WT_LTR_ADDR, LTR_ALS_MEAS, 0x03u);    /* 100 ms int., 500 ms repeat */
    bad |= wr(WT_LTR_ADDR, LTR_ALS_CONTR, 0x09u);   /* gain 4x, active */
    bad |= wr(WT_LTR_ADDR, LTR_PS_N_PULSES, 1u);
    bad |= wr(WT_LTR_ADDR, LTR_PS_CONTR, 0x03u);    /* proximity active */
    return bad ? -1 : 0;
}

/* ---- compass probes ---- */
enum { COMPASS_NONE = 0, COMPASS_AK09911, COMPASS_YAS537 };

static int compass_probe(void)
{
    uint8_t id[4] = { 0 };
    if (!rd(WT_AK_ADDR, 0x00u, id, 2)) {
        LOG("AK09911? @0c WIA %02x %02x", id[0], id[1]);
        if (wt_ak09911_ok(id[0], id[1]))
            return COMPASS_AK09911;
    }
    if (!rd(WT_YAS_ADDR, 0x80u, id, 4)) {
        /* Probe only: YAS537 needs its init/calibration sequence before
         * the counts mean anything, so just record that it answered. */
        LOG("YAS537? @2e id regs %02x %02x %02x %02x (probe only)",
            id[0], id[1], id[2], id[3]);
        return COMPASS_YAS537;
    }
    LOG("no compass answered @0c/@2e");
    return COMPASS_NONE;
}

/* One AK09911 single-shot measurement; raw counts, uncalibrated. */
static int ak_read(int16_t mag[3])
{
    uint8_t st = 0, d[8];
    if (wr(WT_AK_ADDR, 0x31u, 0x01u))               /* CNTL2: single shot */
        return -1;
    for (int i = 0; i < 20; i++) {
        IOSleep(5);
        if (!rd(WT_AK_ADDR, 0x10u, &st, 1) && (st & 1u))
            break;
        if (i == 19)
            return -1;
    }
    if (rd(WT_AK_ADDR, 0x11u, d, 8))                /* HXL..HZH, ST2 last */
        return -1;
    for (int i = 0; i < 3; i++)
        mag[i] = (int16_t)wt_le16(d + 2 * i);
    return (d[7] & 0x08u) ? -1 : 0;                 /* ST2 HOFL: overflow */
}

static uint32_t clamp_ms(uint32_t us, uint32_t least, uint32_t most)
{
    uint32_t ms = us / 1000u;
    return ms < least ? least : ms > most ? most : ms;
}

static void wtsens_thread(void *arg, int wait_result)
{
    (void)arg; (void)wait_result;
    IOSleep(3000);                          /* after display/touch/SD, as hub.c */

    uint32_t on = 1;
    PE_parse_boot_argn("wtsens", &on, sizeof on);
    if (!on) {
        LOG("disabled by wtsens=0, handing over to the hub");
        hub_start();
        return;
    }

    /* Shared with the touchscreen; vote on, never off. */
    rpm_ldo(17, 2850000u, 10u, 1);
    rpm_ldo(6, 1800000u, 100u, 1);

    if (qup_open(&bus)) {
        LOG("QUP2 clock/reset failed, handing over to the hub");
        hub_start();
        return;
    }

    /* Pin function: surnia's QUP2 setting is 3; WT88047 is unverified, so
     * try 3 then 2 (the AW2013 code does the same dance on QUP6). */
    int mpu_kind = WT_MPU_NONE, ltr = 0;
    uint8_t who = 0, part = 0, maker = 0;
    static const unsigned funcs[2] = { 3u, 2u };
    for (int i = 0; i < 2 && !mpu_kind && !ltr; i++) {
        pins(funcs[i]);
        IODelay(50);
        if (!rd(WT_MPU_ADDR, MPU_WHO_AM_I, &who, 1))
            mpu_kind = wt_mpu_kind(who);
        if (!rd(WT_LTR_ADDR, LTR_PART_ID, &part, 1) &&
            !rd(WT_LTR_ADDR, LTR_MANUFAC_ID, &maker, 1))
            ltr = wt_ltr559_ok(part, maker);
        LOG("func %u: MPU @68 WHO_AM_I %02x (%s), LTR559 @23 part %02x maker %02x (%s)",
            funcs[i], who, wt_mpu_name(mpu_kind), part, maker, ltr ? "yes" : "no");
    }
    if (!mpu_kind && !ltr) {
        pins(3u);                           /* surnia touchscreen's setting */
        LOG("no discrete sensors, handing over to the hub");
        hub_start();
        return;
    }
    if (!mpu_kind) {
        for (uint8_t addr = 0x08u; addr <= 0x77u; addr++) {
            uint8_t r0 = 0, r0f = 0, r75 = 0;
            int a0 = !rd(addr, 0x00u, &r0, 1);
            int a0f = !rd(addr, 0x0fu, &r0f, 1);
            int a75 = !rd(addr, 0x75u, &r75, 1);
            if (a0 || a0f || a75)
                LOG("scan @%02x: 00=%02x(%d) 0f=%02x(%d) 75=%02x(%d)",
                    addr, r0, a0, r0f, a0f, r75, a75);
        }
    }
    sens_note(SENS_ACCEL, "msm-whoami", who);
    if (mpu_kind && mpu_init())
        LOG("%s init writes failed", wt_mpu_name(mpu_kind));
    if (ltr && ltr_init())
        LOG("LTR559 init writes failed");
    int compass = compass_probe();
    sens_note(SENS_ACCEL, "msm-compass", (uint32_t)compass);

    uint32_t ps_hi = 350;
    PE_parse_boot_argn("psnear", &ps_hi, sizeof ps_hi);
    if (ps_hi < 10 || ps_hi > 2047)
        ps_hi = 350;
    uint16_t ps_lo = (uint16_t)(ps_hi * 2u / 3u);
    LOG("running: %s, LTR559 %s, compass %d, ps near>=%u far<=%u",
        wt_mpu_name(mpu_kind), ltr ? "yes" : "no", compass, ps_hi, ps_lo);

    uint32_t now = 0, next_accel = 0, next_als = 0, next_prox = 0;
    uint32_t next_mag = 0, next_log = 60000, next_retry = 0;
    uint32_t samples = 0, errors = 0, lux = 0, ps_count = 0;
    int32_t gyro_mdps[3] = { 0, 0, 0 };
    int near = 0, prox_was_on = 0;

    for (;;) {
        IOSleep(10);
        now += 10;

        if (mpu_kind && now >= next_accel) {
            uint32_t want = want_us[SENS_ACCEL];
            next_accel = now + (want ? clamp_ms(want, 10, 200) : 1000u);
            uint8_t d[14];
            if (rd(WT_MPU_ADDR, MPU_ACCEL_XOUT, d, sizeof d)) {
                errors++;
            } else {
                int16_t raw[3], graw[3];
                int32_t g[3];
                for (int i = 0; i < 3; i++) {
                    raw[i] = wt_be16(d + 2 * i);
                    graw[i] = wt_be16(d + 8 + 2 * i);
                }
                wt_mpu_accel_g(raw, g);
                wt_mpu_gyro_mdps(graw, gyro_mdps);
                if (samples++ < 4)
                    LOG("accel raw %d %d %d, gyro mdps %d %d %d",
                        raw[0], raw[1], raw[2],
                        gyro_mdps[0], gyro_mdps[1], gyro_mdps[2]);
                sens_accel(g);              /* sends only if iOS asked */
                uint32_t mag = 0;
                for (int i = 0; i < 3; i++) {
                    uint32_t a = gyro_mdps[i] < 0 ? (uint32_t)-gyro_mdps[i]
                                                  : (uint32_t)gyro_mdps[i];
                    if (a > mag)
                        mag = a;
                }
                sens_note(SENS_ACCEL, "msm-gyro-mdps", mag);
            }
        }

        if (ltr && now >= next_als) {
            next_als = now + 500;
            uint8_t d[4];
            if (rd(WT_LTR_ADDR, LTR_ALS_DATA, d, sizeof d)) {
                errors++;
            } else {
                lux = wt_ltr559_lux(wt_le16(d + 2), wt_le16(d), LTR_ALS_GAIN);
                sens_lux(lux);
            }
        }

        int prox_on = ltr && want_us[SENS_PROX] != 0;
        if (prox_on && now >= next_prox) {
            next_prox = now + 200;
            uint8_t d[2];
            if (rd(WT_LTR_ADDR, LTR_PS_DATA, d, sizeof d)) {
                errors++;
            } else {
                ps_count = (uint32_t)(d[0] | (d[1] & 0x07u) << 8);
                sens_note(SENS_PROX, "msm-ps-count", ps_count);
                int n = wt_prox_near((uint16_t)ps_count, near,
                                     (uint16_t)ps_hi, ps_lo);
                if (n != near) {
                    near = n;
                    LOG("proximity %s (count %u)", near ? "near" : "far", ps_count);
                    sens_prox(near);
                }
            }
        } else if (!prox_on && prox_was_on && near) {
            near = 0;
            sens_prox(0);
        }
        prox_was_on = prox_on;

        if (compass == COMPASS_AK09911 && now >= next_mag) {
            next_mag = now + 1000;
            int16_t mag[3];
            if (ak_read(mag)) {
                errors++;
            } else {
                static uint32_t logged;
                if (logged++ < 4)
                    LOG("AK09911 raw %d %d %d", mag[0], mag[1], mag[2]);
                sens_note(SENS_ACCEL, "msm-mag-x", (uint32_t)(uint16_t)mag[0]);
            }
        }

        /* A bus that stops answering gets its parts re-initialised, at
         * most every 5 s; never fall back to the hub from here, it would
         * poke GPIO 115/120 on a board where 115 is the IMU interrupt. */
        if (errors >= 50 && now >= next_retry) {
            next_retry = now + 5000;
            errors = 0;
            LOG("re-initialising after repeated I2C errors");
            if (mpu_kind)
                mpu_init();
            if (ltr)
                ltr_init();
        }

        if (now >= next_log) {
            next_log = now + 60000;
            sens_note(SENS_ACCEL, "msm-samples", samples);
            LOG("%u accel samples, lux %u, ps count %u near %d, gyro mdps %d %d %d, %u errors",
                samples, lux, ps_count, near,
                gyro_mdps[0], gyro_mdps[1], gyro_mdps[2], errors);
        }
    }
}

void wtsens_start(void)
{
    void *th;
    if (kernel_thread_start(wtsens_thread, 0, &th) == 0)
        thread_deallocate(th);
}
