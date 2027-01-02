/*
 * The cameras: clocks, power, control bus and focus motor here, the way of a
 * picture into memory in camcap.c, the service for programs in camsvc.c. Once,
 * some time after the start, each sensor is asked for its chip ID
 * (docs/CAMERA-PLAN.md).
 *
 * Wiring: stock device tree dt13. Power order: Motorola's mt9v113.c. CCI:
 * Linux's i2c-qcom-cci.c; queue 0 for writes, queue 1 for reads.
 */
#include "kern.h"
#include "soc.h"
#include "msmio.h"

#define LOG(fmt, ...) IOLog("msmcam: " fmt "\n", ##__VA_ARGS__)

static volatile uint32_t *cci, *gcc, *pins;     /* pins: GPIO 26 to 35 */
#define FIRST_PIN 26u
#define NPINS     10u
#define P_MCLK0 26u
#define P_MCLK1 27u
#define P_FRONT_RESET 28u
#define P_SDA 29u
#define P_SCL 30u
#define P_FRONT_STANDBY 33u
#define P_VANA 34u                              /* both cameras */
#define P_REAR_RESET 35u
#ifdef WT88047
static volatile uint32_t *af_pwdm;              /* GPIO 120: VCM AF_PWDM */
#define P_REAR_PWDN 34u
#define REAR_ID_REG 0x300bu
#define FRONT_ID_REG 0x300au
#else
#define REAR_ID_REG 0u
#define FRONT_ID_REG 0u
#endif

static uint32_t rd(volatile uint32_t *p) { uint32_t v = *p; __asm__ volatile("dsb sy" ::: "memory"); return v; }
static void wr(volatile uint32_t *p, uint32_t v)
{
    __asm__ volatile("dsb sy" ::: "memory");
    *p = v;
    __asm__ volatile("dsb sy" ::: "memory");
}
#define C(off) (cci + (off) / 4u)
#define G(off) (gcc + ((off) - 0x4e000u) / 4u)
#define PIN(n, off) (pins + (((n) - FIRST_PIN) * 0x1000u + (off)) / 4u)

static void out(unsigned n, int v, unsigned ms)
{
    wr(PIN(n, 4), v ? 2u : 0);
    wr(PIN(n, 0), 1u << 9);
    if (ms)
        IOSleep(ms);
}

static int wait(volatile uint32_t *r, uint32_t mask, uint32_t want)
{
    for (int i = 0; i < 2000; i++) {
        if ((rd(r) & mask) == want)
            return 0;
        IODelay(10);
    }
    return -1;
}

static int branch(uint32_t off, int on)
{
    wr(G(off), on ? rd(G(off)) | 1u : rd(G(off)) & ~1u);
    if (on && wait(G(off), 1u << 31, 0)) {
        LOG("clock %05x stays off (%08x)", off, rd(G(off)));
        return -1;
    }
    return 0;
}

static int rcg(uint32_t cmd, uint32_t src, uint32_t hid, uint32_t m, uint32_t n)
{
    if (n) {
        wr(G(cmd + 8), m);
        wr(G(cmd + 12), ~(n - m) & 0xffu);
        wr(G(cmd + 16), ~n & 0xffu);
    }
    wr(G(cmd + 4), src << 8 | hid | (n ? 2u << 12 : 0));
    wr(G(cmd), rd(G(cmd)) | 1u);
    if (wait(G(cmd), 1u, 0)) {
        LOG("clock source %05x did not update (%08x)", cmd, rd(G(cmd)));
        return -1;
    }
    return 0;
}

static int clocks_on(void)
{
    return rcg(0x5a000, 1, 19, 0, 0) ||         /* camera AHB: GPLL0 / 10 = 80 MHz */
           rcg(0x51000, 0, 0, 0, 0) ||          /* CCI: XO, 19.2 MHz */
           branch(0x5a014, 1) || branch(0x56004, 1) || branch(0x5101c, 1) || branch(0x51018, 1);
}

static void clocks_off(void)
{
    branch(0x51018, 0);
    branch(0x5101c, 0);
    branch(0x56004, 0);
    branch(0x5a014, 0);
}

/* ---- CCI ---- */
#define CCI_RESET   0x004u
#define CCI_START   0x008u
#define CCI_CLEAR_ALL 0xc00u
#define CCI_MASK    0xc04u
#define CCI_CLEAR   0xc08u
#define CCI_STATUS  0xc0cu
#define ST_READ     (1u << 0)
#define ST_REPORT0  (1u << 4)
#define ST_RESET    (1u << 24)
#define ST_ERROR    0x18000ee6u
#define EXEC(q)     (0x300u + 0x100u * (q))
#define LEVEL(q)    (0x304u + 0x100u * (q))
#define LOAD(q)     (0x310u + 0x100u * (q))
enum { CMD_PARAM = 1, CMD_REPORT = 8, CMD_WRITE = 9, CMD_READ = 10 };

static void cci_clear(uint32_t v)
{
    wr(C(CCI_CLEAR), v);
    wr(C(CCI_CLEAR_ALL), 1);
    wr(C(CCI_CLEAR_ALL), 0);
}

static int cci_reset(int fast)
{
    wr(C(CCI_MASK), 0x7fff7ff7u);               /* status bits; the line itself is off in the GIC */
    cci_clear(0x7fff7ff7u);
    wr(C(CCI_RESET), 0x0f73f3f7u);
    wr(C(CCI_RESET), 1u);
    if (wait(C(CCI_STATUS), ST_RESET, ST_RESET))
        return -1;
    /* stock timings: 100 kHz for the rear sensor, 400 kHz for the front one */
    wr(C(0x100), fast ? 0x14u << 16 | 0x1cu : 0x4eu << 16 | 0x72u);
    wr(C(0x104), fast ? 0x15u << 16 | 0x15u : 0x1cu << 16 | 0x1cu);
    wr(C(0x108), fast ? 0x0du << 16 | 0x12u : 0x0au << 16 | 0x4du);
    wr(C(0x10c), fast ? 0x20u : 0x76u);
    wr(C(0x110), 6u << 4 | (fast ? 3u : 1u));
    wr(C(CCI_MASK), 0x7fff7ff7u);
    cci_clear(0x7fff7ff7u);
    return 0;
}

static uint32_t last_status;

static int cci_run(unsigned q, uint32_t done)
{
    wr(C(EXEC(q)), rd(C(LEVEL(q))));
    wr(C(CCI_START), 1u << q);
    for (int i = 0; i < 5000; i++) {
        uint32_t s = last_status = rd(C(CCI_STATUS));
        if (s & (ST_ERROR | done)) {
            cci_clear(s);
            return s & ST_ERROR ? -1 : 0;
        }
        IODelay(10);
    }
    return -1;
}

/* A 16-bit register with a 16-bit address, as both sensors have them. */
static int sensor_read(uint8_t addr7, uint16_t reg, uint16_t *v)
{
    wr(C(LOAD(0)), CMD_PARAM | (uint32_t)addr7 << 4);
    wr(C(LOAD(0)), CMD_WRITE | 2u << 4 | (uint32_t)(reg >> 8) << 8 | (uint32_t)(reg & 0xff) << 16);
    wr(C(LOAD(0)), CMD_REPORT | 1u << 8);
    if (cci_run(0, ST_REPORT0))
        return -1;
    wr(C(LOAD(1)), CMD_PARAM | (uint32_t)addr7 << 4);
    wr(C(LOAD(1)), CMD_READ | 2u << 4);
    if (cci_run(1, ST_READ) || rd(C(0x11c)) != 1)
        return -2;
    uint32_t w = rd(C(0x118));                  /* the first byte is the address */
    *v = (uint16_t)((w >> 8 & 0xffu) << 8 | (w >> 16 & 0xffu));
    return 0;
}

#ifdef WT88047
/* The same, for a sensor whose registers have eight-bit addresses (GC2355):
 * two bytes from `reg`, so 0xf0 gives the chip ID 0x2355 if it increments. */
static int sensor_read8(uint8_t addr7, uint8_t reg, uint16_t *v)
{
    wr(C(LOAD(0)), CMD_PARAM | (uint32_t)addr7 << 4);
    wr(C(LOAD(0)), CMD_WRITE | 1u << 4 | (uint32_t)reg << 8);
    wr(C(LOAD(0)), CMD_REPORT | 1u << 8);
    if (cci_run(0, ST_REPORT0))
        return -1;
    wr(C(LOAD(1)), CMD_PARAM | (uint32_t)addr7 << 4);
    wr(C(LOAD(1)), CMD_READ | 2u << 4);
    if (cci_run(1, ST_READ) || rd(C(0x11c)) != 1)
        return -2;
    uint32_t w = rd(C(0x118));
    *v = (uint16_t)((w >> 8 & 0xffu) << 8 | (w >> 16 & 0xffu));
    return 0;
}
#endif

/* ---- the sensors ---- */

static void all_off(void)
{
#ifdef WT88047
    out(P_REAR_PWDN, 0, 0);
    out(P_REAR_RESET, 0, 0);
    out(P_FRONT_STANDBY, 0, 0);
    out(P_FRONT_RESET, 0, 2);
    if (af_pwdm) {
        wr(af_pwdm + 1, 0u);
        wr(af_pwdm, 1u << 9);
    }
    branch(0x52018, 0);
    branch(0x53018, 0);
#else
    out(P_FRONT_RESET, 0, 0);
    out(P_REAR_RESET, 0, 1);
    branch(0x52018, 0);
    branch(0x53018, 0);
    out(P_FRONT_STANDBY, 0, 0);
    out(P_VANA, 0, 20);
#endif
}

/* The focus motor: ROHM's BU64245GWZ, the one this phone's Android loads (libactuator_
 * rohm_bu64245gwz.so; the values are its). 16-bit words: bit 15 awake, bit 14 output on, bits
 * 13 to 11 the register, bits 9 to 0 the value; register 0 is the position. A word without
 * bit 15 is acknowledged and puts it to sleep: until 2026-12-27 it got the DW9714's words,
 * "answered", and the lens never moved. */
static int motor_word(uint32_t w);
static int motor_to(uint32_t pos);
static int motor_on(void);
static void motor_off(void);
static void cam_start(void);

#include "camcap.c"
#include "camsvc.c"

static int motor_word(uint32_t w)
{
    wr(C(LOAD(0)), CMD_PARAM | (uint32_t)cs.motor << 4);
    wr(C(LOAD(0)), CMD_WRITE | 2u << 4 | (w >> 8 & 0xffu) << 8 | (w & 0xffu) << 16);
    wr(C(LOAD(0)), CMD_REPORT | 1u << 8);
    return cci_run(0, ST_REPORT0);
}

static int motor_to(uint32_t pos)
{
    cs.lens = pos & 0x3ffu;
    return motor_word(0xc400u | cs.lens);
}

static int motor_on(void)
{
    static const uint16_t w[] = { 0x8c3b, 0x9401, 0x9c5e, 0xa4e1, 0xc45e };
    if (!cs.motor)
        return -1;
    for (uint32_t i = 0; i < sizeof w / sizeof w[0]; i++)
        if (motor_word(w[i]))
            return -1;
    cs.lens = 0x5e;
    return 0;
}

/* Its supply (L17) stays on: asleep it draws nothing. Gently, or the lens clicks. */
static void motor_off(void)
{
    if (!cs.motor)
        return;
    while (cs.lens > 60) {
        if (motor_to(cs.lens - 60))
            break;
        IOSleep(8);
    }
    motor_word(0);
}

/* Both sensors are asked for their IDs, once; clients wait for that. */
static void ask(int cam, const char *name, uint16_t want)
{
    sensor_power(cam, 1);
    if (!cci_reset(cam == CAM_FRONT))
        sensor_read(cam == CAM_FRONT ? FRONT_ADDR : REAR_ADDR, cam == CAM_FRONT ? FRONT_ID_REG : REAR_ID_REG, &cs.id[cam]);
    LOG("%s: chip ID %04x, %s", name, cs.id[cam], cs.id[cam] == want ? "as expected" : "NOT the expected one");
    if (cam == CAM_REAR && cs.id[cam] == want) {
        cs.motor = 0x0c;
        if (motor_word(0)) {
            cs.motor = 0;
            cci_reset(0);
        }
        LOG("focus motor: %02x", cs.motor);
    }
    sensor_power(cam, 0);
}

#ifdef WT88047
/* The front sensor has never answered on this phone. Batches differ: OV2680 at
 * 0x36, OV2680 at 0x10 (the rear sensor's address: it is off by now, so an
 * answer there is the front one's), GC2355 at 0x3c with eight-bit registers,
 * OV7695 at 0x42. Power order is the Android blob's, with MCLK last, which
 * the earlier probe (MCLK first) did not follow; if nothing answers, the
 * GC2355 order (clock first, reset, supplies, standby) is tried as well.
 * Only the ID is asked: no stream is made of it yet (h2isp is rear-only). */
static int front_scan(const char *round)
{
    static const struct { uint8_t addr; uint16_t reg, want; int wide; } t[] = {
        { 0x36, 0x300a, 0x2680, 1 },            /* ov2680_skuhf */
        { 0x10, 0x300a, 0x2680, 1 },            /* ov2680_5987fhq; rear is silent */
        { 0x3c, 0x00f0, 0x2355, 0 },            /* gc2355_8916 */
        { 0x42, 0x300a, 0x7695, 1 },            /* ov7695, from the stock tree */
    };
    for (uint32_t i = 0; i < sizeof t / sizeof t[0]; i++) {
        uint16_t id = 0;
        int rc = cci_reset(0) ? -3
               : t[i].wide ? sensor_read(t[i].addr, t[i].reg, &id)
                           : sensor_read8(t[i].addr, (uint8_t)t[i].reg, &id);
        LOG("front %s: %02x reg %04x rc=%d id=%04x status=%08x%s", round, t[i].addr, t[i].reg,
            rc, id, last_status, !rc && id == t[i].want ? " AS EXPECTED" : !rc ? " answered, unexpected" : "");
        if (!rc && id == t[i].want) {
            cs.id[CAM_FRONT] = id;
            return 1;
        }
    }
    return 0;
}

static void front_probe(void)
{
    /* blob order: vdig, vana (vio is the shared 1.8 V domain), standby
     * low then high, reset low then high, MCLK1 last, then wait. L2 is
     * voted at 1.2 V here: the EEPROM node in the stock tree says 2.1 V
     * for the same rail, and a front sensor left at that would not answer. */
    rpm_ldo(6, 1800000u, 100u, 1);
    rpm_ldo(2, 1200000u, 10u, 1);
    IOSleep(5);
    rpm_ldo(17, 2850000u, 10u, 1);
    IOSleep(5);
    clocks_on();
    wr(PIN(P_MCLK1, 0), 1u << 2);               /* MCLK1: function 1, 2 mA, no pull */
    out(P_FRONT_STANDBY, 0, 5);
    out(P_FRONT_STANDBY, 1, 10);
    out(P_FRONT_RESET, 0, 5);
    out(P_FRONT_RESET, 1, 10);
    if (rcg(0x53000, 1, 1, 3, 100))             /* MCLK1: GPLL0 800M * 3 / 100 = 24.0 MHz */
        rcg(0x53000, 0, 0, 0, 0);
    branch(0x53018, 1);
    IOSleep(10);
    if (!front_scan("blob")) {
        /* GC2355's order, clock already running: standby and reset low,
         * supplies again, reset high, then standby high. */
        out(P_FRONT_STANDBY, 0, 0);
        out(P_FRONT_RESET, 0, 5);
        rpm_ldo(2, 1200000u, 10u, 1);
        rpm_ldo(17, 2850000u, 10u, 1);
        IOSleep(5);
        out(P_FRONT_RESET, 1, 1);
        out(P_FRONT_STANDBY, 1, 10);
        front_scan("gc2355");
    }
    LOG("front: chip ID %04x", cs.id[CAM_FRONT]);
    out(P_FRONT_STANDBY, 0, 0);
    out(P_FRONT_RESET, 0, 2);
    branch(0x53018, 0);
    clocks_off();
    rpm_ldo(2, 1200000u, 0, 0);                 /* L6/L17 are shared: never off */
}
#endif

/* Is supply Ln on? From the PMIC itself: 1 on, 0 off, -1 not known. */
static int ldo_is_on(unsigned n)
{
    uint8_t v = 0;
    return spmi_read(PM8916_SID_1, (uint16_t)(0x4008u + 0x100u * (n - 1u)), &v) ? -1 : v >> 7;
}

static void cam_thread(void *arg, int wait_result)
{
    IOSleep(3000);              /* after the start's rush; nothing waits for this but a camera program */
    cci = (volatile uint32_t *)ml_io_map(0x01b0c000u, 0x1000u);
    gcc = (volatile uint32_t *)ml_io_map(GCC_BASE + 0x4e000u, 0xd000u);
    pins = (volatile uint32_t *)ml_io_map(TLMM_GPIO_CFG(FIRST_PIN), NPINS * 0x1000u);
    cap_regs = (volatile uint32_t *)ml_io_map(0x01b00000u, 0x11000u);
    cap_smmu = (volatile uint32_t *)ml_io_map(0x01845000u, 0x1000u);
#ifdef WT88047
    af_pwdm = (volatile uint32_t *)ml_io_map(TLMM_GPIO_CFG(120u), 0x1000u);
#endif
    if (cci && gcc && pins && cap_regs && cap_smmu) {
        wr(PIN(P_SDA, 0), 1u << 2);             /* CCI: function 1, 2 mA, no pull */
        wr(PIN(P_SCL, 0), 1u << 2);
        wr(PIN(P_MCLK0, 0), 1u << 2);
#ifdef WT88047
        ask(CAM_REAR, "rear ov8865", 0x8865);
        front_probe();          /* rear is off again: its 0x10 cannot mask a front OV2680 */
        LOG("supplies: L2=%d L6=%d L10=%d L17=%d", ldo_is_on(2), ldo_is_on(6), ldo_is_on(10), ldo_is_on(17));
#else
        wr(PIN(P_MCLK1, 0), 1u << 2);
        ask(CAM_FRONT, "front mt9v113", 0x2280);
        ask(CAM_REAR, "rear s5k5e2", 0x5e20);
        LOG("supplies: L17 (also the screen's) %s, L10 %s", ldo_is_on(17) == 1 ? "on" : "NOT ON", ldo_is_on(10) == 1 ? "on" : "off");
#endif
        cs.ready = 1;
    }
}

static void cam_start(void)
{
    void *th;
    if (kernel_thread_start(cam_thread, 0, &th) == 0)
        thread_deallocate(th);
}
