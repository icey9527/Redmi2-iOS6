/*
 * Minimal WT88047 (Redmi 2) kext in AppleVXE380's unused 0x6f000 slot (0x80c42000):
 *   1. Real power-off / reboot via _PE_halt_restart (0x8033d638) -> PM8916 PON + PS_HOLD.
 *   2. Non-destructive WT88047 camera CCI probe (rear OV8865 @ 0x10, front OV2680 @ 0x36,
 *      VCM @ 0x0c/0x18; tests both 35/34 and 34/35 reset/standby pin orders).
 *   3. Logs PM8916 L2/L6/L10/L17 regulator enable state.
 */
#include "kern.h"
#include "soc.h"
#include "msmio.h"
#include "poncore.h"

struct kmod_info {
    struct kmod_info *next;
    int32_t info_version;
    uint32_t id;
    char name[64];
    char version[64];
    int32_t reference_count;
    void *reference_list;
    uint32_t address, size, hdr_size;
    int (*start)(struct kmod_info *, void *);
    int (*stop)(struct kmod_info *, void *);
};
_Static_assert(sizeof(struct kmod_info) == 168, "kmod_info");

static int kmod_start(struct kmod_info *ki, void *data) { (void)ki; (void)data; return 0; }
static int kmod_stop(struct kmod_info *ki, void *data) { (void)ki; (void)data; return 0; }

__attribute__((used)) struct kmod_info kmod_info = {
    .info_version = 1,
    .name = MSMIO_BUNDLE_ID,
    .version = "1.0.0-wt88047",
    .start = kmod_start,
    .stop = kmod_stop,
};

/* ---- 1. Real Shutdown / Restart via gPlatformExpert vtable +0x374 (IOPlatformExpert::haltRestart) ---- */
/* Verified from _PEHaltRestart (0x802631fc): loads *(0x8031d204), calls vt[0x374/4](self, type).
 *
 * The chain that reaches here (docs/SHUTDOWN-PLAN.md): slide-to-power-off
 * -> SpringBoard -> launchd tears down userland (sync/unmount happen
 * there and in XNU, before this callback; nothing here may sleep on a
 * filesystem lock) -> reboot(RB_HALT) -> PEHaltRestart(kPEHaltCPU)
 * -> IOPMrootDomain driver notification -> haltRestart. So by the time
 * this runs, the only job left is the hardware: arm the PM8916 PON type
 * (shutdown vs hard reset, poncore.h) and drop PS_HOLD. Never return:
 * returning lets the caller halt the CPUs with the panel lit, which is
 * the "fake shutdown" this replaces. */
static void *const *const g_pe_slot = (void *const *)0x8031d204u;
typedef int (*pe_halt_fn_t)(void *self, unsigned int type);
static pe_halt_fn_t prev_halt;
static volatile uint32_t *pshold_va;
static uint8_t pon_rev;
static volatile int halt_entered;
/* In the audio kext (kext/msmaudio/hw.c), resolved by address like the
 * other IO_AUDIO_SYMS. State 3 = blue, latched, otherwise unused. */
void wt88047_aw2013_set_state(int state);

/* Arm the PON type and read it back. Returns pon_armed_ok() on the
 * readback; ctl_out and ctl2_out get the readback either way. */
static int pon_arm(uint8_t pon_type, uint8_t *ctl_out, uint8_t *ctl2_out)
{
    uint8_t ctl = 0, ctl2 = 0;
    spmi_read(PM8916_SID_0, PON_CTL_ADDR, &ctl);
    spmi_read(PM8916_SID_0, PON_CTL2_ADDR, &ctl2);
    struct pon_step steps[3];
    unsigned n = pon_arm_plan(pon_rev, ctl, ctl2, pon_type, steps);
    for (unsigned i = 0; i < n; i++) {
        spmi_write(PM8916_SID_0, steps[i].addr, steps[i].value);
        if (steps[i].delay_us_after)
            IODelay(steps[i].delay_us_after);
    }
    spmi_read(PM8916_SID_0, PON_CTL_ADDR, &ctl);
    spmi_read(PM8916_SID_0, PON_CTL2_ADDR, &ctl2);
    *ctl_out = ctl;
    *ctl2_out = ctl2;
    return pon_armed_ok(pon_rev, ctl, ctl2, pon_type);
}

static int wt_halt_restart(void *self, unsigned int type)
{
    uint8_t pon_type = pon_type_for_pe(type);
    /* ENTER first, before any SPMI write that could stall in the
     * shutdown context: the log line plus the blue AW2013 latch are
     * the two markers that distinguish "never reached haltRestart"
     * (userland/launchd stall -- the slide-to-power-off symptom so
     * far) from "reached it but PS_HOLD did not cut power". A
     * backlight flash alone proves neither; SpringBoard animates
     * that too, and the battery thread must not repaint over blue. */
    IOLog("msmwt: ENTER halt type=%u pon=%s (%u) reentry=%d\n", type,
          pon_type_name(pon_type), pon_type, halt_entered);
    wt88047_aw2013_set_state(3);
    halt_entered = 1;
    (void)self;
    /* Drop LCD backlight immediately as visual proof haltRestart was entered. */
    spmi_write(PM8916_SID_0, 0xA346u, 0u);
    /* Re-arm in the callback, not only at boot: nothing between boot
     * and now (battery thread, watchdog setup, a restart attempt) may
     * leave a different type armed. Verify by readback, retry once,
     * then drop PS_HOLD regardless -- a wrong-type power cut still
     * beats returning to a lit, halted machine. */
    uint8_t ctl = 0, ctl2 = 0;
    int armed = pon_arm(pon_type, &ctl, &ctl2);
    if (!armed)
        armed = pon_arm(pon_type, &ctl, &ctl2);
    IOLog("msmwt: PON armed=%d rev=%u ctl=%02x/%02x pshold=%08x\n", armed, pon_rev,
          ctl, ctl2, (uint32_t)(uintptr_t)pshold_va);
    if (!pshold_va) {
        /* The hook is only installed after the mapping succeeds (see
         * install_halt_hook), so this is belt-and-braces. AppleARMPE's
         * haltRestart cannot cut power on MSM8916; call it anyway,
         * then stay here, marked, rather than resuming a system that
         * believes it powered off. */
        IOLog("msmwt: no PS_HOLD mapping; cannot cut power\n");
        if (prev_halt)
            prev_halt(self, type);
        for (;;)
            IODelay(1000000);
    }
    IODelay(500);
    /* Drop PS_HOLD and never return. If the PMIC has not cut power
     * after a few seconds the writes are being ignored (wrong VA,
     * PON not actually armed): say so in the log at widening
     * intervals instead of freezing silently -- that log line, with
     * the blue LED still lit, is the on-device signature. */
    for (unsigned ms = 0;; ms++) {
        *pshold_va = 0u;
        __asm__ volatile("dsb sy" ::: "memory");
        if (ms == 2000 || ms == 5000 || ms == 15000)
            IOLog("msmwt: still alive %ums after PS_HOLD drop (pon=%s ctl=%02x/%02x)\n",
                  ms, pon_type_name(pon_type), ctl, ctl2);
        IODelay(1000);
    }
    __builtin_unreachable();
}

static int wait_mask(volatile uint32_t *r, uint32_t mask, uint32_t want)
{
    for (int i = 0; i < 2000; i++) {
        uint32_t v = *r;
        __asm__ volatile("dsb sy" ::: "memory");
        if ((v & mask) == want)
            return 0;
        IODelay(10);
    }
    return -1;
}
#ifndef WT88047
/* ---- 2. WT88047 Camera CCI Probe ---- */
#define LOG(fmt, ...) IOLog("msmcam: " fmt "\n", ##__VA_ARGS__)

static volatile uint32_t *cci, *gcc, *pins; /* GPIO 26..35 */
#define FIRST_PIN 26u
#define NPINS     10u
#define C(off)    (cci + (off) / 4u)
#define G(off)    (gcc + ((off) - 0x4e000u) / 4u)
#define PIN(n, off) (pins + (((n) - FIRST_PIN) * 0x1000u + (off)) / 4u)

static uint32_t rd(volatile uint32_t *p) { uint32_t v = *p; __asm__ volatile("dsb sy" ::: "memory"); return v; }
static void wr(volatile uint32_t *p, uint32_t v)
{
    __asm__ volatile("dsb sy" ::: "memory");
    *p = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

static void gpio_out(unsigned n, int v, unsigned ms)
{
    wr(PIN(n, 4), v ? 2u : 0u);
    wr(PIN(n, 0), 1u << 9);
    if (ms)
        IOSleep(ms);
}

static int clk_branch(uint32_t off, int on)
{
    wr(G(off), on ? rd(G(off)) | 1u : rd(G(off)) & ~1u);
    return on ? wait_mask(G(off), 1u << 31, 0) : 0;
}

static int clk_rcg(uint32_t cmd, uint32_t src, uint32_t hid, uint32_t m, uint32_t n)
{
    if (n) {
        wr(G(cmd + 8), m);
        wr(G(cmd + 12), ~(n - m) & 0xffu);
        wr(G(cmd + 16), ~n & 0xffu);
    }
    wr(G(cmd + 4), (src << 8) | hid | (n ? 2u << 12 : 0));
    wr(G(cmd), rd(G(cmd)) | 1u);
    return wait_mask(G(cmd), 1u, 0);
}

#define CCI_RESET     0x004u
#define CCI_START     0x008u
#define CCI_CLEAR_ALL 0xc00u
#define CCI_MASK      0xc04u
#define CCI_CLEAR     0xc08u
#define CCI_STATUS    0xc0cu
#define ST_READ       (1u << 0)
#define ST_REPORT0    (1u << 4)
#define ST_RESET      (1u << 24)
#define ST_ERROR      0x18000ee6u
#define EXEC(q)       (0x300u + 0x100u * (q))
#define LEVEL(q)      (0x304u + 0x100u * (q))
#define LOAD(q)       (0x310u + 0x100u * (q))
enum { CMD_PARAM = 1, CMD_REPORT = 8, CMD_WRITE = 9, CMD_READ = 10 };

static void cci_clear(uint32_t v)
{
    wr(C(CCI_CLEAR), v);
    wr(C(CCI_CLEAR_ALL), 1);
    wr(C(CCI_CLEAR_ALL), 0);
}

static int cci_reset(void)
{
    wr(C(CCI_MASK), 0x7fff7ff7u);
    cci_clear(0x7fff7ff7u);
    wr(C(CCI_RESET), 0x0f73f3f7u);
    wr(C(CCI_RESET), 1u);
    if (wait_mask(C(CCI_STATUS), ST_RESET, ST_RESET))
        return -1;
    /* 100 kHz safe probe speed */
    wr(C(0x100), (0x4eu << 16) | 0x72u);
    wr(C(0x104), (0x1cu << 16) | 0x1cu);
    wr(C(0x108), (0x0au << 16) | 0x4du);
    wr(C(0x10c), 0x76u);
    wr(C(0x110), (6u << 4) | 1u);
    wr(C(CCI_MASK), 0x7fff7ff7u);
    cci_clear(0x7fff7ff7u);
    return 0;
}

static int cci_run(unsigned q, uint32_t done)
{
    wr(C(EXEC(q)), rd(C(LEVEL(q))));
    wr(C(CCI_START), 1u << q);
    for (int i = 0; i < 4000; i++) {
        uint32_t s = rd(C(CCI_STATUS));
        if (s & (ST_ERROR | done)) {
            cci_clear(s);
            return (s & ST_ERROR) ? -1 : 0;
        }
        IODelay(10);
    }
    return -1;
}

static int cci_read16(uint8_t addr7, uint16_t reg, uint16_t *v)
{
    wr(C(LOAD(0)), CMD_PARAM | ((uint32_t)addr7 << 4));
    wr(C(LOAD(0)), CMD_WRITE | (2u << 4) | ((uint32_t)(reg >> 8) << 8) | ((uint32_t)(reg & 0xff) << 16));
    wr(C(LOAD(0)), CMD_REPORT | (1u << 8));
    if (cci_run(0, ST_REPORT0))
        return -1;
    wr(C(LOAD(1)), CMD_PARAM | ((uint32_t)addr7 << 4));
    wr(C(LOAD(1)), CMD_READ | (2u << 4));
    if (cci_run(1, ST_READ) || rd(C(0x11c)) != 1)
        return -2;
    uint32_t w = rd(C(0x118));
    *v = (uint16_t)(((w >> 8) & 0xffu) << 8 | ((w >> 16) & 0xffu));
    return 0;
}

__attribute__((unused)) static int cci_read8(uint8_t addr7, uint8_t reg, uint16_t *v)
{
    wr(C(LOAD(0)), CMD_PARAM | ((uint32_t)addr7 << 4));
    wr(C(LOAD(0)), CMD_WRITE | (1u << 4) | ((uint32_t)reg << 8));
    wr(C(LOAD(0)), CMD_REPORT | (1u << 8));
    if (cci_run(0, ST_REPORT0))
        return -1;
    wr(C(LOAD(1)), CMD_PARAM | ((uint32_t)addr7 << 4));
    wr(C(LOAD(1)), CMD_READ | (2u << 4));
    if (cci_run(1, ST_READ) || rd(C(0x11c)) != 1)
        return -2;
    uint32_t w = rd(C(0x118));
    *v = (uint16_t)(((w >> 8) & 0xffu) << 8 | ((w >> 16) & 0xffu));
    return 0;
}

#endif

#ifndef WT88047
static int ldo_on(unsigned n)
{
    uint8_t v = 0;
    return spmi_read(PM8916_SID_1, (uint16_t)(0x4008u + 0x100u * (n - 1u)), &v) ? -1 : (v >> 7);
}
#endif

static int s2_step(volatile uint32_t *saw, uint8_t want)
{
    uint8_t cur = 0;
    if (want < 0x38u || want > 0x40u)
        return -1;
    if (spmi_read(PM8916_SID_1, 0x1741u, &cur) != 0)
        return -1;
    while (cur != want) {
        uint8_t next = (cur < want) ? (uint8_t)(cur + 1u) : (uint8_t)(cur - 1u);
        saw[0x1c / 4] = (saw[0x1c / 4] & ~0x700ffu) | next;
        __asm__ volatile("dsb sy" ::: "memory");
        IODelay(200);
        uint8_t now = 0;
        if (spmi_read(PM8916_SID_1, 0x1741u, &now) != 0 || now != next)
            return -1;
        cur = now;
    }
    return 0;
}

/* Map PS_HOLD, pre-arm PON for shutdown (so any PS_HOLD drop, panic
 * included, powers off rather than reboot-looping until a restart
 * re-arms it), and hook haltRestart. Returns 1 once hooked. Called
 * once after boot and retried from the DVFS loop until it succeeds:
 * the old one-shot version silently left the machine with no real
 * power-off at all if the mapping or gPlatformExpert was not ready
 * 4 s in. `loud` logs failures; retries stay quiet. */
static int install_halt_hook(int loud)
{
    if (!pshold_va)
        pshold_va = (volatile uint32_t *)ml_io_map(MSM_PSHOLD, 0x1000u);
    if (!pshold_va) {
        if (loud)
            IOLog("msmwt: PS_HOLD map failed; halt hook not installed (retrying)\n");
        return 0;
    }
    void *pe = *g_pe_slot;
    pe_halt_fn_t *vt = pe ? *(pe_halt_fn_t **)pe : 0;
    if (!vt) {
        if (loud)
            IOLog("msmwt: gPlatformExpert/vtable null (pe=%08x); halt hook deferred\n",
                  (uint32_t)(uintptr_t)pe);
        return 0;
    }
    if (spmi_read(PM8916_SID_0, 0x801u, &pon_rev) != 0) {
        pon_rev = 3u; /* WT88047 PM8916 rev 3 fallback */
        IOLog("msmwt: pon_rev read failed, defaulting to 3\n");
    }
    uint8_t ctl = 0, ctl2 = 0;
    int armed = pon_arm(PON_TYPE_SHUTDOWN, &ctl, &ctl2);
    prev_halt = vt[0x374u / 4u];
    vt[0x374u / 4u] = wt_halt_restart;
    __asm__ volatile("dsb sy" ::: "memory");
    /* Read back what actually landed: prev/vt have been seen in low
     * (kernelcache-offset) form, so want vs now must be compared
     * explicitly -- a mismatch means the call site does not use the
     * value as written and "no ENTER" cannot be told apart from
     * "jumped elsewhere". */
    uint32_t want = (uint32_t)(uintptr_t)wt_halt_restart;
    uint32_t now = (uint32_t)(uintptr_t)vt[0x374u / 4u];
    IOLog("msmwt: PE halt hooked pe=%08x vt=%08x prev=%08x want=%08x now=%08x ok=%d pon_rev=%u armed=%d ctl=%02x/%02x\n",
          (uint32_t)(uintptr_t)pe, (uint32_t)(uintptr_t)vt, (uint32_t)(uintptr_t)prev_halt,
          want, now, now == want, pon_rev, armed, ctl, ctl2);
    if (now != want)
        IOLog("msmwt: PE halt vtable readback MISMATCH (offset-form entry?)\n");
    return 1;
}

static void wt_thread(void *arg, int wr_res)
{
    (void)arg;
    (void)wr_res;
    IOSleep(4000);
    int halt_hooked = install_halt_hook(1);
    /* Safe screen-aware DVFS: 998.4 MHz (a53pll) when awake, 400 MHz (GPLL0/2) when asleep.
     * SAW2 S2 stepping (0x40=1.15V <-> 0x38=1.05V, the 400 MHz OPP's
     * rated voltage) is default-on for standby drain; dvfs_svs=0 is
     * the overnight A/B off switch. Raise-before-boost and
     * drop-after-slowdown ordering below is unchanged, and a failed
     * raise holds 400 MHz instead of boosting undervolted. */
    volatile uint32_t *apcs = (volatile uint32_t *)ml_io_map(0x0b011000u, 0x1000u);
    volatile uint32_t *pll = (volatile uint32_t *)ml_io_map(0x0b016000u, 0x1000u);
    volatile uint32_t *saw = (volatile uint32_t *)ml_io_map(0x0b012000u, 0x1000u);
    uint8_t s2 = 0;
    spmi_read(PM8916_SID_1, 0x1741u, &s2);
    uint32_t saw_ver = saw ? saw[0xfd0 / 4] : 0;
    if (saw)
        IOLog("msmdvfs: saw ver=%08x cfg=%08x ctl=%08x vctl=%08x s2=%02x\n",
              saw_ver, saw[0x08 / 4], saw[0x14 / 4], saw[0x1c / 4], s2);
    int dvfs_ok = 0;
    if (apcs && pll) {
        uint32_t m0 = apcs[0x54 / 4], l0 = pll[1] & 0x3ffu;
        dvfs_ok = (((m0 >> 8) & 7u) == 5u && l0 == 52u);
        IOLog("msmdvfs: active s2=%02x mux=%08x L=%u ok=%d (400<->998MHz)\n", s2, m0, l0, dvfs_ok);
    }
    int svs_arg = 0;
    int svs_parsed = PE_parse_boot_argn("dvfs_svs", &svs_arg, sizeof(svs_arg));
    int svs_want = svs_parsed ? (svs_arg != 0) : 1;   /* standbycore.h semantics */
    int svs_ok = (svs_want && saw && saw_ver == 0x30000000u && s2 == 0x40u);

#ifndef WT88047
    /* Probe WT88047 cameras (read-only chip-id check, then power pins back down). */
    cci = (volatile uint32_t *)ml_io_map(0x01b0c000u, 0x1000u);
    gcc = (volatile uint32_t *)ml_io_map(GCC_BASE + 0x4e000u, 0xd000u);
    pins = (volatile uint32_t *)ml_io_map(TLMM_GPIO_CFG(FIRST_PIN), NPINS * 0x1000u);
    volatile uint32_t *g120 = (volatile uint32_t *)ml_io_map(TLMM_GPIO_CFG(120u), 0x1000u);
    if (!cci || !gcc || !pins) {
        LOG("wt88047: map failed");
        thread_terminate(current_thread());
        return;
    }
    LOG("wt88047 rails: L2=%d L6=%d L10=%d L17=%d", ldo_on(2), ldo_on(6), ldo_on(10), ldo_on(17));
    /* Ensure camera analog/digital/IO rails are enabled via RPM */
    int r2 = rpm_ldo(2, 1200000u, 10u, 1);
    int r10 = rpm_ldo(10, 2800000u, 10u, 1);
    (void)r2;
    (void)r10;
    IOSleep(5);

    if (clk_rcg(0x5a000, 1, 19, 0, 0) || clk_rcg(0x51000, 0, 0, 0, 0) ||
        clk_branch(0x5a014, 1) || clk_branch(0x56004, 1) ||
        clk_branch(0x5101c, 1) || clk_branch(0x51018, 1)) {
        LOG("wt88047: CCI clocks failed");
        thread_terminate(current_thread());
        return;
    }
    wr(PIN(29, 0), 1u << 2); /* CCI SDA func 1 */
    wr(PIN(30, 0), 1u << 2); /* CCI SCL func 1 */
    wr(PIN(26, 0), 1u << 2); /* MCLK0 func 1 */
    wr(PIN(27, 0), 1u << 2); /* MCLK1 func 1 */

    /* MCLK0 & MCLK1: try 24.0 MHz (GPLL0 800M * 3/100), fallback to XO 19.2 MHz */
    if (clk_rcg(0x52000, 1, 1, 3, 100))
        clk_rcg(0x52000, 0, 0, 0, 0);
    clk_branch(0x52018, 1);
    int m1rc = clk_rcg(0x53000, 1, 1, 3, 100);
    if (m1rc)
        clk_rcg(0x53000, 0, 0, 0, 0);
    clk_branch(0x53018, 1);
    LOG("mclk1=%d(24MHz) cbcr=%08x", m1rc, rd(G(0x53018)));
    if (g120) { g120[1] = 2u; g120[0] = 1u << 9; } /* AF_PWDM high */

    /* Verify rear OV8865 @ 0x10 (rst=35, pwdn=34) + VCM BU64243GWZ @ 0x0c wake word. */
    uint16_t id = 0, mode_reg = 0;
    int rc = -1;
    gpio_out(34u, 1, 5);
    gpio_out(35u, 0, 5);
    gpio_out(35u, 1, 10);
    if (!cci_reset()) {
        rc = cci_read16(0x10u, 0x300bu, &id);
        cci_read16(0x10u, 0x0100u, &mode_reg);
        LOG("rear OV8865 rc=%d id=%04x mode=%04x", rc, id, mode_reg);
    }
    /* Probe VCM @ 0x0c with ROHM BU64243GWZ wake/read test */
    uint16_t vid1 = 0;
    int vrc = -1;
    if (!cci_reset()) {
        vrc = cci_read16(0x0cu, 0x0000u, &vid1);
        LOG("rear VCM(BU64243GWZ) 0x0c rc=%d val=%04x", vrc, vid1);
    }

    /* Bring up CAMSS receiver pipeline (VFE GDSC + SMMU + CSI0 + ISPIF) and verify HW versions
     * (exact clock sequence from kext/msmio/camcap.c so ISPIF/VFE reads never hang). */
    uint32_t phy_ver = 0, csid_ver = 0, vfe_ver = 0;
    int pipe_ok = 0;
    volatile uint32_t *cap_regs = (volatile uint32_t *)ml_io_map(0x01b00000u, 0x11000u);
    volatile uint32_t *cap_smmu = (volatile uint32_t *)ml_io_map(0x01845000u, 0x1000u);
    static const uint32_t cap_br[] = {
        0x50004u,
        0x4e040u, 0x4e03cu, 0x4e048u, 0x4e050u, 0x4e058u, 0x4e01cu,
        0x4f040u, 0x4f03cu, 0x4f048u, 0x4f050u, 0x4f058u, 0x4f01cu,
        0x58044u, 0x58048u, 0x58038u, 0x58050u,
    };
    if (cap_regs && cap_smmu) {
        wr(G(0x58034u), rd(G(0x58034u)) & ~1u);         /* VFE GDSC on */
        if (!wait_mask(G(0x58034u), 1u << 31, 1u << 31)) {
            wr(cap_smmu + 3, rd(cap_smmu + 3) | (1u << 9) | (1u << 12));
            if (!clk_rcg(0x4e020u, 1, 7, 0, 0) && !clk_rcg(0x4f020u, 1, 7, 0, 0) &&
                !clk_rcg(0x4f000u, 1, 7, 0, 0) && !clk_rcg(0x4e000u, 1, 7, 0, 0) &&
                !clk_rcg(0x58000u, 1, 5, 0, 0)) {
                int br_bad = 0;
                for (unsigned i = 0; i < sizeof cap_br / sizeof cap_br[0]; i++)
                    br_bad |= clk_branch(cap_br[i], 1);
                if (!br_bad) {
                    /* Soft-reset CSIPHY0 & read CSIPHY0 / CSID0 / VFE versions */
                    wr(cap_regs + (0xac00u + 0x140u) / 4u, 1u);
                    IOSleep(5);
                    wr(cap_regs + (0xac00u + 0x140u) / 4u, 0u);
                    phy_ver = rd(cap_regs + (0xac00u + 0x188u) / 4u);
                    csid_ver = rd(cap_regs + 0x8000u / 4u);
                    vfe_ver = rd(cap_regs + 0x10000u / 4u);
                    pipe_ok = 1;
                }
                for (unsigned i = sizeof cap_br / sizeof cap_br[0]; i--;)
                    clk_branch(cap_br[i], 0);
            }
            wr(cap_smmu + 3, rd(cap_smmu + 3) & ~(1u << 9));
        }
        wr(G(0x58034u), rd(G(0x58034u)) | 1u);          /* VFE GDSC off */
    }
    gpio_out(34u, 0, 0);
    gpio_out(35u, 0, 2);
    char front_rep[128];
    snprintf(front_rep, sizeof front_rep,
             "msmcam: OV8865(%04x) vcm=%d pipe=%d phy=%08x csid=%08x vfe=%08x",
             id, vrc, pipe_ok, phy_ver, csid_ver, vfe_ver);
    IOLog("%s\n", front_rep);
    if (g120) { g120[1] = 0u; g120[0] = 1u << 9; }

    /* Turn camera clocks and probe-only L2/L10 rails back off to save standby power. */
    clk_branch(0x52018, 0);
    clk_branch(0x53018, 0);
    clk_branch(0x51018, 0);
    clk_branch(0x5101c, 0);
    clk_branch(0x56004, 0);
    clk_branch(0x5a014, 0);
    rpm_ldo(2, 1200000u, 10u, 0);
    rpm_ldo(10, 2800000u, 10u, 0);
#endif

    /* Keep thread alive for debounced screen-aware 400<->998 MHz DVFS + summary repeat. */
    int low_freq = 0, off_streak = 0;
    for (unsigned n = 0;; n++) {
        IOSleep(low_freq ? 2000 : 500);
        if (!halt_hooked)
            halt_hooked = install_halt_hook(0);
#ifndef WT88047
        if (n == 20)
            IOLog("%s\n", front_rep);
#else
        (void)n;
#endif
        if (dvfs_ok) {
            uint8_t mpp4 = 0x80u;
            if (spmi_read(PM8916_SID_0, 0xA346u, &mpp4) == 0) {
                int bl_off = (mpp4 & 0x80u) == 0u;
                off_streak = bl_off ? (off_streak + 1) : 0;
                int want_low = (off_streak >= 2); /* require 1s sustained screen-off before 400 MHz */
                if (want_low != low_freq) {
                    if (want_low) {
                        /* Down: lower frequency FIRST, then step S2 down to 1.05V (0x38). */
                        apcs[0x54 / 4] = (apcs[0x54 / 4] & ~0x71fu) | (4u << 8) | 3u;
                        apcs[0x50 / 4] |= 1u;
                        wait_mask(&apcs[0x50 / 4], 1u, 0);
                        if (svs_ok && s2_step(saw, 0x38u) != 0)
                            svs_ok = 0;
                        low_freq = 1;
                    } else {
                        /* Up: raise S2 to 1.15V (0x40) FIRST; only boost clock if confirmed. */
                        if (svs_ok && s2_step(saw, 0x40u) != 0) {
                            svs_ok = 0;
                            dvfs_ok = 0;
                            IOLog("msmdvfs: S2 raise failed, holding 400 MHz\n");
                            continue;
                        }
                        apcs[0x54 / 4] = (apcs[0x54 / 4] & ~0x71fu) | (5u << 8) | 1u;
                        apcs[0x50 / 4] |= 1u;
                        wait_mask(&apcs[0x50 / 4], 1u, 0);
                        low_freq = 0;
                    }
                    IOLog("msmdvfs: %s MHz (bl=%02x svs=%d)\n", low_freq ? "400" : "998", mpp4, svs_ok);
                }
            }
        }
    }
}

#ifdef WT88047
/* WT88047 has no STM32 sensor hub; never probe GPIO 115/120 via hub.c. */
void hub_start(void) {}
void hub_set_interval(int kind, uint32_t us) { (void)kind; (void)us; }
#endif

static void kext_init(void)
{
#ifdef WT88047
    sens_meta_init();
#endif
    vib_meta_init();
    usb_meta_init();
#ifdef WT88047
    cam_meta_init();
    mic_start();
#endif
    void *th = 0;
    if (kernel_thread_start(wt_thread, 0, &th) == 0)
        thread_deallocate(th);
}

static void kext_fini(void)
{
#ifdef WT88047
    cam_meta_fini();
#endif
    usb_meta_fini();
    vib_meta_fini();
#ifdef WT88047
    sens_meta_fini();
#endif
}

__attribute__((used, section(".mod_init_func"))) static void (*const init_fn)(void) = kext_init;
__attribute__((used, section(".mod_term_func"))) static void (*const term_fn)(void) = kext_fini;
