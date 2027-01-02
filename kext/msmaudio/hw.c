/*
 * The speaker path on surnia, driven from the CPU without the DSP, as
 * mainline Linux does on MSM8916 (lpass-apq8016.c, lpass-cpu.c,
 * lpass-platform.c, msm8916-wcd-digital.c, msm8916-wcd-analog.c; the
 * speaker routing of postmarketOS's MSM8916 UCM):
 *
 *   ring (RAM) -> LPAIF read DMA 0 -> primary MI2S (16-bit stereo, 48 kHz)
 *   -> digital codec (LPASS, 0x771c000): RX3 = RX1 + RX2 -> PDM
 *   -> GPIO 63-68 -> PM8916 analog codec (SPMI USID 1, 0xf000/0xf100):
 *   speaker DAC -> class-D PA -> speaker.
 *
 * The stock DT (0231000.dtb) agrees: msm-codec-type "internal", no
 * external PA, codec MCLK 9.6 MHz, PDM lines GPIO 63-68 (function 1, 8 mA).
 * Its supplies (L5, S4) are the board's 1.8 V rails, already on.
 *
 * 48 kHz because its clocks come from the 19.2 MHz crystal alone (bit
 * clock 1.536 MHz = XO * 2/25); 44.1 kHz would need GPLL1.
 *
 * The analog codec is reached through the display kext's SPMI driver
 * (spmi_read/spmi_write, linked by address) so that both kexts share its
 * lock. Every step is logged; LPAIF is touched only once its clocks run.
 */
#include "kern.h"
#include "soc.h"
#include "msmaudio.h"
#include "standbycore.h"

int spmi_read(uint8_t sid, uint16_t addr, uint8_t *val);    /* kext/msmfb (shim/src/spmi.c) */
int spmi_write(uint8_t sid, uint16_t addr, uint8_t val);

/* ---- windows ---- */
#define GCC_UA_PHYS   (GCC_BASE + 0x1c000u)   /* ultaudio and codec clocks */
#define LPAIF_PHYS    0x07708000u
#define LPAIF_SIZE    0x10000u
#define LPASS_MUX_PHYS 0x07702000u
#define CDC_DIG_PHYS  0x0771c000u
#define PDM_GPIO0     63u                     /* .. 68 */
#define PDM_NGPIO     6u

static volatile uint32_t *gcc, *lpaif, *cdc, *tlmm, *mux;
static int ready;
static uint32_t spmi_errors;

/* The bring-up's result, repeated by hw_report() in the status lines: the
 * kernel log wraps before it is saved (run H1 lost every early line). */
static struct {
    uint32_t stage;         /* the last step reached (enum below) */
    uint32_t bad_reg;       /* the GCC register that failed, if any */
    uint32_t bad_val;
    uint32_t rev;           /* PM8916 codec REVISION1 << 8 | PERPH_SUBTYPE */
    uint32_t spk;           /* SPKR DRV << 16 | PWRSTG << 8 | DAC */
    int32_t pos0, pos1;     /* the test tone's DMA positions */
} rep;
enum { ST_NONE, ST_STARTED, ST_MAPPED, ST_CLOCKS, ST_DIGITAL, ST_ANALOG, ST_READY, ST_TONE };

static int gain_db = 0, gain_mute = 0;   /* the output level set (hw_gain) */

static uint32_t mux_was[2];
void hw_report(uint32_t ring_phys, uint32_t ring_len)
{
    IOLog("MSMAudio hw: routing was %08x %08x, ring %08x+%x, stage %u, GCC %x=%08x, codec %04x, SPMI errors %u, spk %06x, tone DMA %d -> %d, "
          "gain %d dB%s\n", mux_was[0], mux_was[1], ring_phys, ring_len, rep.stage, rep.bad_reg, rep.bad_val, rep.rev, spmi_errors, rep.spk,
          rep.pos0, rep.pos1, gain_db, gain_mute ? " muted" : "");
}

#define R32(base, off) ((base)[(off) / 4])

/* ---- GCC (gcc-msm8916.c) ---- */
#define CMD_UPDATE   (1u << 0)
#define CBCR_OFF     (1u << 31)

static volatile uint32_t *ua(uint32_t off) { return &gcc[(off - 0x1c000u) / 4]; }

static int poll_clear(volatile uint32_t *r, uint32_t bits)
{
    for (int i = 0; i < 1000; i++) {
        if (!(*r & bits))
            return 0;
        IODelay(10);
    }
    return -1;
}

static int branch_on(uint32_t cbcr)
{
    volatile uint32_t *r = ua(cbcr);
    *r |= 1u;
    int rc = poll_clear(r, CBCR_OFF);
    if (rc) {
        IOLog("MSMAudio hw: GCC branch %x stays off (%08x)\n", cbcr, *r);
        if (!rep.bad_reg) {
            rep.bad_reg = cbcr;
            rep.bad_val = *r;
        }
    }
    return rc;
}

/* An RCG with an 8-bit M/N/D: source, pre-divider field (2h - 1), m/n. */
static int rcg_set(uint32_t cmd, uint32_t src, uint32_t hid, uint32_t m, uint32_t n)
{
    volatile uint32_t *r = ua(cmd);
    if (n) {
        uint32_t d = n < 2 * (n - m) ? n : 2 * (n - m);
        if (d < m)
            d = m;
        r[2] = m & 0xffu;
        r[3] = ~(n - m) & 0xffu;
        r[4] = ~d & 0xffu;
    }
    r[1] = (src << 8) | hid | (n ? (2u << 12) : 0);   /* dual-edge mode with M/N */
    r[0] |= CMD_UPDATE;
    int rc = poll_clear(r, CMD_UPDATE);
    if (rc) {
        IOLog("MSMAudio hw: RCG %x did not update (%08x %08x)\n", cmd, r[0], r[1]);
        if (!rep.bad_reg) {
            rep.bad_reg = cmd;
            rep.bad_val = r[0];
        }
    }
    return rc;
}

static int clocks_on(void)
{
    int bad = 0;
    bad |= rcg_set(0x1c010, 1, 15, 0, 0);       /* ultaudio AHB fabric: GPLL0 / 8 = 100 MHz */
    bad |= branch_on(0x1c028);                  /* gcc_ultaudio_ahbfabric_ixfabric_clk */
    bad |= branch_on(0x1c000);                  /* gcc_ultaudio_pcnoc_mport_clk */
    bad |= branch_on(0x1c004);                  /* gcc_ultaudio_pcnoc_sway_clk */
    bad |= rcg_set(0x1c054, 0, 1, 2, 25);       /* primary MI2S bit clock: XO * 2/25 = 1.536 MHz */
    bad |= branch_on(0x1c068);                  /* gcc_ultaudio_lpaif_pri_i2s_clk */
    bad |= rcg_set(0x1c09c, 0, 3, 0, 0);        /* codec MCLK: XO / 2 = 9.6 MHz */
    bad |= branch_on(0x1c0b0);                  /* gcc_codec_digcodec_clk */
    return bad;
}

/* ---- PDM pins: function 1, 8 mA, pull down, as Android has them ---- */
static void pins_on(void)
{
    for (uint32_t i = 0; i < PDM_NGPIO; i++)
        tlmm[i * 0x1000u / 4] = 1u | (1u << 2) | (3u << 6);
}

/* ---- digital codec (msm8916-wcd-digital.c) ---- */
static void cdc_bits(uint32_t off, uint32_t mask, uint32_t val)
{
    R32(cdc, off) = (R32(cdc, off) & ~mask) | val;
}

static void digital_on(void)
{
    cdc_bits(0x024, 1u, 1u);            /* CLK_MCLK_CTL: MCLK enable */
    cdc_bits(0x028, 2u, 2u);            /* CLK_PDM_CTL: PDM clock from feedback */
    cdc_bits(0x0a4, 1u, 1u);            /* TOP_CTL: MCLK is 9.6 MHz */
    cdc_bits(0x00c, 0x27u, 0x20u | 3u); /* CLK_RX_I2S_CTL: 16-bit, 48 kHz */
    cdc_bits(0x00c, 0x10u, 0x10u);      /*   and its clock */
    cdc_bits(0x01c, 4u, 4u);            /* CLK_OTHR_CTL: connection clock */
    cdc_bits(0x028, 1u, 1u);            /* CLK_PDM_CTL: PDM enable */
    /* WT88047 headphone switch (GPIO 8=0). Speaker amp (GPIO 117=1) is turned on
     * AFTER analog_on() finishes to avoid the startup pop/drip sound. */
    volatile uint32_t *g117 = (volatile uint32_t *)ml_io_map(TLMM_GPIO_CFG(117u), 0x1000u);
    volatile uint32_t *g8 = (volatile uint32_t *)ml_io_map(TLMM_GPIO_CFG(8u), 0x1000u);
    if (g117) {
        g117[1] = 0u;       /* keep amp muted during init */
        g117[0] = (1u << 9);
    }
    if (g8) {
        g8[1] = 0u;         /* OUT = low: headphone switch OFF (route to speaker) */
        g8[0] = (1u << 9);  /* OE */
    }
    /* Read-only WT88047 PM8916 BMS-VM battery + charger + RTC probes */
    {
        uint8_t f0 = 0, f1 = 0, f2 = 0, f3 = 0, bp = 0, cp = 0, c10 = 0, c13 = 0;
        spmi_read(0u, 0x40c0u, &f0);
        spmi_read(0u, 0x40c1u, &f1);
        spmi_read(0u, 0x40c2u, &f2);
        spmi_read(0u, 0x40c3u, &f3);
        spmi_read(0u, 0x1208u, &bp);
        spmi_read(0u, 0x1008u, &cp);
        spmi_read(0u, 0x100au, &c10);
        spmi_read(0u, 0x1308u, &c13);
        uint32_t last = f2 | ((uint32_t)f3 << 8);
        uint32_t mv = (last * 300u) / 1000u;
        uint32_t pct = mv <= 3400u ? 0u : mv >= 4200u ? 100u : (mv - 3400u) * 100u / 800u;
        IOLog("msmbat: vbat=%umV (%u%%) raw=%u bp=%02x cp=%02x/%02x/%02x\n", mv, pct, last, bp, cp, c10, c13);
        uint8_t r0 = 0, r1 = 0, r2 = 0, r3 = 0;
        spmi_read(0u, 0x6048u, &r0);
        spmi_read(0u, 0x6049u, &r1);
        spmi_read(0u, 0x604au, &r2);
        spmi_read(0u, 0x604bu, &r3);
        IOLog("msmrtc: raw=%u\n", (uint32_t)r0 | ((uint32_t)r1 << 8) | ((uint32_t)r2 << 16) | ((uint32_t)r3 << 24));
    }
    IOLog("MSMAudio hw: wt88047 spk_amp(117)=%u hp_sw(8)=%u\n",
          g117 ? (unsigned)(g117[1] & 1u) : 99u, g8 ? (unsigned)(g8[1] & 1u) : 99u);
    /* Clean WT88047 digital path: RX2 ONLY -> HPH_R -> GPIO 117=1 external speaker amp. */
    R32(cdc, 0x18c) = 3u;               /* CONN_RX2_B1: RX2 = left/mono */
    cdc_bits(0x020, 2u, 2u);            /* CLK_RX_B1_CTL: RX2 interpolator */
    IOSleep(10);
    R32(cdc, 0x07c) = R32(cdc, 0x07c);  /* RX2 gain applied (0 dB) */
    cdc_bits(0x074, 1u, 0);             /* RX2_B6: unmute (matches step24) */
    IOLog("MSMAudio hw: dig rx2=%x clk=%x m2=%x g2=%x\n",
          R32(cdc, 0x18c), R32(cdc, 0x020), R32(cdc, 0x074), R32(cdc, 0x07c));
}

/* ---- analog codec on PM8916 (msm8916-wcd-analog.c), SPMI USID 1 ---- */
#define CDC_SID 1u

static void aw(uint16_t addr, uint8_t val)
{
    int rc = spmi_write(CDC_SID, addr, val);
    if (rc && spmi_errors++ < 4)
        IOLog("MSMAudio hw: SPMI write %x = %02x failed (%d)\n", addr, val, rc);
}

static uint8_t ar(uint16_t addr)
{
    uint8_t v = 0;
    int rc = spmi_read(CDC_SID, addr, &v);
    if (rc && spmi_errors++ < 4)
        IOLog("MSMAudio hw: SPMI read %x failed (%d)\n", addr, rc);
    return v;
}

static void abits(uint16_t addr, uint8_t mask, uint8_t val) { aw(addr, (ar(addr) & ~mask) | val); }

static const struct { uint16_t reg; uint8_t val; } analog_defaults[] = {   /* wcd_reg_defaults_2_0 */
    { 0xf191, 0xd1 }, { 0xf192, 0xff }, { 0xf0d0, 0xa5 }, { 0xf0da, 0x0f },
    { 0xf165, 0x4f }, { 0xf183, 0x28 }, { 0xf1b2, 0x69 }, { 0xf1b7, 0x01 },
    { 0xf1c3, 0xdf }, { 0xf1c4, 0x88 }, { 0xf1d0, 0xa5 }, { 0xf1da, 0x0f },
    { 0xf1c0, 0x82 }, { 0xf1b0, 0x03 }, { 0xf1b4, 0xe1 }, { 0xf146, 0x30 },
    /* stock Android's, over mainline's: bias, current limit, boost (0xf1c3 bit 7) */
    { 0xf1b1, 0x91 }, { 0xf1b3, 0x4d }, { 0xf1c1, 0x14 },
};

static int analog_on(void)
{
    uint8_t rev = ar(0xf000), sub = ar(0xf005);     /* CDC_D_REVISION1, PERPH_SUBTYPE */
    IOLog("MSMAudio hw: PM8916 codec rev %u subtype %u\n", rev, sub);
    rep.rev = (uint32_t)rev << 8 | sub;
    if (spmi_errors)
        return -1;
    aw(0xf0db, 0x01);                               /* CDC_D_PERPH_RESET_CTL4 */
    aw(0xf1db, 0x01);                               /* CDC_A_PERPH_RESET_CTL4 */
    for (unsigned i = 0; i < sizeof(analog_defaults) / sizeof(analog_defaults[0]); i++)
        aw(analog_defaults[i].reg, analog_defaults[i].val);
    abits(0xf046, 0x80, 0x80);                      /* CDC_RST_CTL: digital out of reset */

    /* the speaker path's supplies, as DAPM powers them */
    abits(0xf048, 0x04, 0x04);                      /* TOP_CLK_CTL: A_MCLK */
    abits(0xf048, 0x08, 0x08);                      /*   A_MCLK2 */
    /* Clean WT88047 analog path: HPH_R ONLY -> GPIO 117=1 external speaker amp.
     * Cloud-verified PM8916 fixes (2026-12-30):
     *   - 0xf19c (HPH_R_TEST) bit2 is CAJON 2.0 ONLY (do NOT write on PM8916!)
     *   - 0xf19d (PA_DAC_CTL) bit5 is undefined (clear bit5, keep only bit3 = 0x08) */
    abits(0xf04a, 0xc0, 0xc0);                      /* charge pump and PDM clocks */
    abits(0xf180, 0x01, 0x01);                      /* negative charge pump */
    IOSleep(2);
    abits(0xf193, 0x81, 0x81);                      /* RX_COM_BIAS_DAC: bias + ref FIRST */
    abits(0xf19d, 0x22, 0x02);                      /* clear undefined bit5, hold DAC in reset */
    abits(0xf04a, 0x27, 0x27);                      /* RXD2 + RXD3 + HPH digital clocks (total 0xe7) */
    abits(0xf049, 0x03, 0x03);                      /* ANA_CLK_CTL: EAR/HPHR + HPHL clocks */
    abits(0xf052, 0x01, 0x01);                      /* CDC_D_CDC_CONN_HPHR_DAC_CTL: RDAC2 = RX2 */
    abits(0xf19d, 0x28, 0x08);                      /* HPH_R DAC_EN only (bit5 cleared) */
    abits(0xf19d, 0x02, 0x00);                      /* release HPH_R DAC data reset */
    abits(0xf183, 0x20, 0x20);                      /* HPH charge pump/bias (default 0x28) */
    abits(0xf197, 0x10, 0x10);                      /* CDC_A_RX_HPH_CNP_EN: HPH_R PA enable only */
    IOSleep(7);
    rep.spk = (uint32_t)ar(0xf1b2) << 16 | (uint32_t)ar(0xf1b5) << 8 | ar(0xf1b0);
    IOLog("MSMAudio hw: hphr 49=%02x 4a=%02x 52=%02x 80=%02x 83=%02x 93=%02x 97=%02x 9c=%02x 9d=%02x err=%u\n",
          ar(0xf049), ar(0xf04a), ar(0xf052), ar(0xf180),
          ar(0xf183), ar(0xf193), ar(0xf197), ar(0xf19c), ar(0xf19d), spmi_errors);
    return spmi_errors ? -1 : 0;
}

/*
 * LPASS's own pin and clock routing ("mic-iomux", "spkr-iomux" in apq8016_sbc.c): bits
 * 17:16 of the second pick where the codec's frame sync (left/right clock) for primary
 * MI2S comes from. Both are stock Android's values while it plays (2026-12-23). Never
 * set before that day: the codec then may cut the bit stream into samples wrongly.
 */
void hw_routing(int android)            /* 0: as we found it (the LAT=4 tune compares) */
{
    /* Mainline apq8016_sbc.c: spkr-iomux PRI_WS_SLAVE_SEL_11 = BIT17|BIT16 -> 0x00030002!
     * Previous 0x00010002 only set BIT16 (incomplete WS selection -> unstable long audio). */
    R32(mux, 0) = android ? 0x00220002u : mux_was[0];
    R32(mux, 4) = android ? 0x00030002u : mux_was[1];
}

#ifdef LAT
/* What is set now, for a comparison with Android's (non-zero registers only). */
void hw_dump(const char *what)
{
    char b[160];
    snprintf(b, sizeof b, "REG %s i2s %08x rdma %08x pin %08x mux %08x %08x (was %08x %08x)\n", what, R32(lpaif, 0x1000),
             R32(lpaif, 0x8400), tlmm[0], R32(mux, 0), R32(mux, 4), mux_was[0], mux_was[1]);
    gpu_ramlog(b);
    for (uint32_t a = 0; a < 0x200; a += 4)
        if (R32(cdc, a)) {
            snprintf(b, sizeof b, "REG %s c%03x %02x\n", what, a, R32(cdc, a));
            gpu_ramlog(b);
        }
    for (uint32_t a = 0xf000; a < 0xf200; a++) {
        uint8_t v = ar((uint16_t)a);
        if (v) {
            snprintf(b, sizeof b, "REG %s %04x %02x\n", what, a, v);
            gpu_ramlog(b);
        }
    }
}
#endif

/* ---- LPAIF (lpass-cpu.c, lpass-platform.c; apq8016 variant) ---- */
#define I2SCTL_PRI   0x1000u
#define I2S_SPKEN    (1u << 14)
#define I2S_SD0      (1u << 10)          /* SPKMODE SD0; stereo, 16-bit, internal WS: 0 */
/* Mainline lpass-lpaif-reg.h: I2SCTL fields ONLY go up to bit15!
 * Reserved bits 19:16 (0xf0000) MUST NOT be set -> 0x4400 (SPKEN | SD0). */
#define I2S_ALL      (I2S_SD0)
#define IRQ_EN       0x6000u             /* STAT +4, CLEAR +0xc; channel 0: period 1, underrun 2, error 4 */
#define RDMA0        0x8400u             /* CTL, BASE +4, BUFF +8, CURR +0xc, PER +0x10 */
#define RDMA_CFG     ((1u << 12) | (1u << 11) | (1u << 4) | (7u << 1))   /* dynamic clock, INCR4 bursts, interface 1 (pri MI2S), FIFO wm 8 */
#define RDMA_ON      1u

void hw_play(uint32_t phys, uint32_t bytes, uint32_t period_bytes)
{
    if (!ready)
        return;
    R32(lpaif, RDMA0) = 0;
    R32(lpaif, RDMA0 + 0x4) = phys;
    R32(lpaif, RDMA0 + 0x8) = bytes / 4 - 1;
    R32(lpaif, RDMA0 + 0x10) = period_bytes / 4 - 1;
    R32(lpaif, RDMA0) = RDMA_CFG;
    R32(lpaif, IRQ_EN + 0xc) = 7u;
    R32(lpaif, IRQ_EN) = 6u;            /* only read by hw_dry(): the GIC has this line off */
    R32(lpaif, RDMA0) = RDMA_CFG | RDMA_ON;
    R32(lpaif, I2SCTL_PRI) = I2S_ALL | I2S_SPKEN;
}

void hw_stop(void)
{
    if (!ready)
        return;
    R32(lpaif, I2SCTL_PRI) = I2S_ALL;
    R32(lpaif, RDMA0) = RDMA_CFG;
}

/* Bytes into the ring the DMA has read, or -1 without hardware. */
int32_t hw_position(void)
{
    if (!ready)
        return -1;
    return (int32_t)(R32(lpaif, RDMA0 + 0xc) - R32(lpaif, RDMA0 + 0x4));
}

/* Did the DMA run dry (or fail to read) since the last call? */
int hw_dry(void)
{
    uint32_t v = ready ? R32(lpaif, IRQ_EN + 4) & 6u : 0;
    if (v)
        R32(lpaif, IRQ_EN + 0xc) = v;
    return (int)v;
}

int hw_ready(void) { return ready; }

/* Output level: RX3 + RX2 digital volume (signed, 1 dB a step, 0 = 0 dB) and mute. */
void hw_gain(int db, int mute)
{
    if (db > 0)
        db = 0;
    if (db < -84)
        db = -84;
    gain_db = db;
    gain_mute = mute;
    if (!ready)
        return;
    R32(cdc, 0x07c) = (uint32_t)(uint8_t)(int8_t)db;
    cdc_bits(0x074, 1u, mute ? 1u : 0);
    R32(cdc, 0x09c) = (uint32_t)(uint8_t)(int8_t)db;
    cdc_bits(0x094, 1u, mute ? 1u : 0);
}

/* ---- WT88047 battery (PM8916 BMS-VM @ 0x4000, read-only SPMI) ---- */
void wt88047_aw2013_set_state(int state);
static void wt88047_bat_thread(void *provider, int wait_result)
{
    (void)wait_result;
    void *ps = IOPMPowerSource_alloc(IOPMPowerSource_gMetaClass);
    if (!ps || !IOPMPowerSource_init(ps) || !IOService_attach(ps, provider)) {
        IOLog("msmbat: IOPMPowerSource attach failed\n");
        thread_terminate(current_thread());
        return;
    }
    IOPMPowerSource_setMaxCapacity(ps, 100);
    IOPMPowerSource_setBatteryInstalled(ps, 1);
    IOPMPowerSource_setExternalChargeCapable(ps, 1);
    int registered = 0;
    /* Standby: this thread already wakes periodically, so it also
     * watches the backlight (MPP4 bit 7, same signal wt88047.c's DVFS
     * uses) and collapses the GPU after sustained darkness. Default
     * on; gpu_standby=0 is the overnight A/B off switch. Wake is
     * immediate on the first lit poll (<= 15 s after the panel lights
     * in the worst case, typically the press that lit it is seen at
     * the next poll; rendering is CPU soft-draw until then). */
    int gpu_sb_arg = 0;
    int gpu_sb_parsed = PE_parse_boot_argn("gpu_standby", &gpu_sb_arg, sizeof(gpu_sb_arg));
    int gpu_sb_enabled = standby_boot_arg(1, gpu_sb_parsed, gpu_sb_arg);
    unsigned dark_ms = 0;
    int gpu_collapsed = 0;
    IOLog("msmbat: gpu_standby=%d\n", gpu_sb_enabled);
    for (unsigned n = 0;; n++) {
        uint8_t f0 = 0, f1 = 0, f2 = 0, f3 = 0, bp = 0, cp = 0, chg10 = 0, u09 = 0, u10 = 0, u10b = 0;
        spmi_read(0u, 0x40c0u, &f0);
        spmi_read(0u, 0x40c1u, &f1);
        spmi_read(0u, 0x40c2u, &f2);
        spmi_read(0u, 0x40c3u, &f3);
        spmi_read(0u, 0x1208u, &bp);
        spmi_read(0u, 0x1008u, &cp);
        spmi_read(0u, 0x1010u, &chg10);             /* chgr INT_RT_STS: bit5=fast_chg, bit7=chg_done */
        spmi_read(0u, 0x1309u, &u09);               /* USB_PTH_STS (diag only) */
        spmi_read(0u, 0x1310u, &u10);               /* USB INT_RT_STS: bit1=usbin_valid (authoritative!) */
        IOSleep(10);
        spmi_read(0u, 0x1310u, &u10b);              /* debounce: 2nd read */
        uint32_t last = f2 | ((uint32_t)f3 << 8);
        uint32_t mv = (last * 300u) / 1000u;
        if (mv < 2500u || mv > 4500u)
            mv = 3900u;
        /* Redmi 2 BM44 is a 4.35V Li-Po (4200mV is ~85%, NOT 100%!) */
        uint32_t pct = mv <= 3400u ? 1u : mv >= 4350u ? 100u : (mv - 3400u) * 100u / 950u;
        /* Mainline pm8916_lbc.c: ONLY 0x1310 bit1 (usbin_valid) determines plugged! */
        static int last_usb = -1, last_full = -1;
        int b1 = (u10 & 0x02u) != 0;
        int b2 = (u10b & 0x02u) != 0;
        int usb = (b1 == b2) ? b1 : (last_usb < 0 ? b1 : last_usb);
        int full = (pct >= 100u) || ((chg10 & 0x80u) != 0);
        int changed = (usb != last_usb) || (full != last_full);
        last_usb = usb;
        last_full = full;
        IOPMPowerSource_setVoltage(ps, mv);
        IOPMPowerSource_setCurrentCapacity(ps, pct);
        IOPMPowerSource_setExternalConnected(ps, usb);
        IOPMPowerSource_setIsCharging(ps, usb && !full);
        IOPMPowerSource_updateStatus(ps);
        /* 0 = unplugged (LED OFF), 1 = charging (RED), 2 = full on charger (GREEN) */
        wt88047_aw2013_set_state(usb ? (full ? 2 : 1) : 0);
        if (!registered) {
            IOService_registerService(ps, 0);
            registered = 1;
            IOLog("msmbat: ready %u%% %umV usb=%d full=%d bp=%02x cp=%02x c10=%02x u09=%02x u10=%02x\n",
                  pct, mv, usb, full, bp, cp, chg10, u09, u10);
        } else if (changed || n < 4u) {
            IOLog("msmbat: %u%% %umV usb=%d full=%d c10=%02x u09=%02x u10=%02x\n", pct, mv, usb, full, chg10, u09, u10);
        }
        uint8_t mpp4 = 0x80u;
        spmi_read(0u, 0xA346u, &mpp4);
        int display_on = (mpp4 & 0x80u) != 0;
        unsigned poll_ms = standby_bat_poll_ms(display_on);
        if (display_on) {
            dark_ms = 0;
            if (gpu_collapsed) {
                gpu_standby_set(1);
                gpu_collapsed = 0;
            }
        } else {
            dark_ms += poll_ms;
            if (!gpu_collapsed &&
                standby_gpu_should_off(gpu_sb_enabled, dark_ms, gpu_retired(gpu_last_submitted()))) {
                if (gpu_standby_set(0) == 0)
                    gpu_collapsed = 1;
                /* busy/refused: retry next poll, dark_ms keeps counting */
            }
        }
        IOSleep(poll_ms);
    }
}

void wt88047_bat_start(void *provider)
{
    void *th = 0;
    if (kernel_thread_start(wt88047_bat_thread, provider, &th) == 0)
        thread_deallocate(th);
}

/* ---- WT88047 PM8916 RTC ("IORTC" @ 0x6048, real epoch verified on hardware!) ---- */
int IOService_publishResource(const char *key, void *value) KSYM("_ZN9IOService15publishResourceEPKcP8OSObject");
int strcmp(const char *a, const char *b);
int IOService_init(void *self, void *dict) KSYM("_ZN15IORegistryEntry4initEP12OSDictionary");
enum { RTC_VT_CPF_CSTR = 121 };

struct wt_rtc {
    union { vfn *vptr; uint8_t base[SIZEOF_IOSERVICE]; };
};
static int32_t rtc_offset;
static int rtc_raw(uint32_t *out)
{
    uint32_t prev = 0;
    for (int t = 0; t < 4; t++) {
        uint32_t v = 0;
        for (uint32_t i = 0; i < 4; i++) {
            uint8_t b = 0;
            if (spmi_read(0u, (uint16_t)(0x6048u + i), &b))
                return -1;
            v |= (uint32_t)b << (8u * i);
        }
        if (t && (v - prev) <= 1u) {
            *out = v;
            return 0;
        }
        prev = v;
    }
    return -1;
}
static IOReturn wt_rtc_call(void *self, const char *name, uint32_t wait, void *p1, void *p2, void *p3, void *p4)
{
    (void)self; (void)wait; (void)p2; (void)p3; (void)p4;
    if (!p1)
        return kIOReturnUnsupported;
    int is_set = !strcmp(name, "setGMTTimeOfDay");
    if (!is_set && strcmp(name, "getGMTTimeOfDay"))
        return kIOReturnUnsupported;
    uint32_t n = 0;
    if (rtc_raw(&n))
        return kIOReturnError;
    if (is_set)
        rtc_offset = (int32_t)(*(uint32_t *)p1 - n);
    else {
        uint32_t t = n + (uint32_t)rtc_offset;
        if (t < 1700000000u)
            t += 1798848000u; /* 2027-01-02 UTC floor for lockdownd TLS cert validity */
        *(uint32_t *)p1 = t;
    }
    return kIOReturnSuccess;
}
static struct { vfn *vptr; uint32_t fields[5]; } wt_rtc_meta;
static vfn wt_rtc_meta_vt[VT_META_SLOTS];
static vfn wt_rtc_vt[VT_IOSERVICE_SLOTS];
static const void *wt_rtc_getMetaClass(const void *self) { (void)self; return &wt_rtc_meta; }
static void *wt_rtc_d1(void *v) { IOService_dtor(v); return v; }
static void wt_rtc_d0(void *v) { IOService_dtor(v); OSObject_delete(v, sizeof(struct wt_rtc)); }
static void *wt_rtc_alloc(const void *meta)
{
    (void)meta;
    struct wt_rtc *v = OSObject_new(sizeof(*v));
    if (!v) return 0;
    bzero(v, sizeof(*v));
    IOService_ctor(v, &wt_rtc_meta);
    v->vptr = wt_rtc_vt;
    OSMetaClass_instanceConstructed(&wt_rtc_meta);
    return v;
}
void wt_rtc_meta_init(void)
{
    vfn *base = VT_SLOTS(IOService_vtable);
    for (int i = 0; i < VT_IOSERVICE_SLOTS; i++)
        wt_rtc_vt[i] = base[i];
    wt_rtc_vt[VT_D1] = (vfn)wt_rtc_d1;
    wt_rtc_vt[VT_D0] = (vfn)wt_rtc_d0;
    wt_rtc_vt[VT_GETMETACLASS] = (vfn)wt_rtc_getMetaClass;
    wt_rtc_vt[RTC_VT_CPF_CSTR] = (vfn)wt_rtc_call;

    vfn *mvt = VT_SLOTS(OSMetaClass_vtable);
    for (int i = 0; i < VT_META_SLOTS; i++)
        wt_rtc_meta_vt[i] = mvt[i];
    wt_rtc_meta_vt[VT_META_ALLOC] = (vfn)wt_rtc_alloc;
    OSMetaClass_ctor(&wt_rtc_meta, "MSMRTC", IOService_gMetaClass, sizeof(struct wt_rtc));
    wt_rtc_meta.vptr = wt_rtc_meta_vt;
}

void wt_rtc_meta_fini(void)
{
    OSMetaClass_dtor(&wt_rtc_meta);
}

void wt88047_rtc_start(void *provider)
{
    void *r = wt_rtc_alloc(0);
    if (!r || !IOService_init(r, 0) || !IOService_attach(r, provider) || !IOService_start(r, provider)) {
        IOLog("msmrtc: start failed\n");
        return;
    }
    IOService_registerService(r, 0);
    IOService_publishResource("IORTC", r);
    uint32_t n = 0;
    rtc_raw(&n);
    IOLog("msmrtc: IORTC ready (epoch=%u)\n", n);
}

/* ---- WT88047 wlan local-mac-address (eliminates 3x10s boot wait) ---- */
int IORegistryEntry_setName(void *self, const char *name, const void *plane)
    KSYM("_ZN15IORegistryEntry7setNameEPKcPK15IORegistryPlane");
int IORegistryEntry_setPropertyData_(void *self, const char *key, const void *bytes, uint32_t len)
    KSYM("_ZN15IORegistryEntry11setPropertyEPKcPvj");

void wt88047_wlan_id(void *provider)
{
    static const uint8_t addr[6] = { 0x02, 0x53, 0x55, 0x52, 0x4e, 0x01 };
    int on = 1;
    PE_parse_boot_argn("msmwlan", &on, sizeof on);
    void **o = on ? (void **)OSObject_new(SIZEOF_IOSERVICE) : 0;
    if (!o)
        return;
    bzero(o, SIZEOF_IOSERVICE);
    IOService_ctor(o, IOService_gMetaClass);
    *o = (void *)VT_SLOTS(IOService_vtable);
    if (!IOService_init(o, 0))
        return;
    IORegistryEntry_setName(o, "wlan", 0);
    IORegistryEntry_setPropertyData_(o, "local-mac-address", addr, 6);
    if (IOService_attach(o, provider)) {
        IOService_registerService(o, 0);
        IOLog("msmwlan: local-mac-address published\n");
    }
}

/* ---- WT88047 AW2013 RGB LED (BLSP1 QUP6 @ 0x078BA000, I2C 0x45, GPIO 22/23) ---- */
/* Uses ml_io_map() directly so msmfb.kext's iomap.c window table stays untouched. */
#define QUP6_BASE     0x078BA000u
#define GCC_QUP6_RCGR (GCC_BASE + 0x07000u)
#define GCC_QUP6_CBCR (GCC_BASE + 0x07020u)
#define AW2013_ADDR   0x45u

static volatile uint32_t *q6_va;

static int q6_poll(volatile uint32_t *r, uint32_t mask, uint32_t want, uint32_t us)
{
    for (uint32_t t = 0; t <= us; t += 2) {
        if ((*r & mask) == want)
            return 0;
        IODelay(2);
    }
    return -1;
}

static int q6_state(uint32_t st)
{
    if (q6_poll(&q6_va[0x004u / 4], 4u, 4u, 2000))
        return -1;
    q6_va[0x004u / 4] = st;
    return q6_poll(&q6_va[0x004u / 4], 7u, 4u | st, 2000);
}

static int q6_write2(uint8_t addr, uint8_t reg, uint8_t val)
{
    if (q6_state(0))
        return -1;
    q6_va[0x000u / 4] = 0x020Fu;                  /* I2C master, 16-bit tags */
    q6_va[0x008u / 4] = 0xC000u;                  /* repack */
    q6_va[0x404u / 4] = 0x038000FCu;              /* clear I2C status */
    q6_va[0x01Cu / 4] = 0x7Cu;                    /* clear QUP errors */
    q6_va[0x400u / 4] = (3u << 8) | 93u;          /* 100 kHz from 19.2 MHz */
    if (q6_state(1))
        return -1;
    uint32_t t0 = 0x100u | (addr << 1);
    uint32_t t1 = 0x200u | reg;
    uint32_t t2 = 0x300u | val;
    q6_va[0x110u / 4] = t0 | (t1 << 16);
    q6_va[0x110u / 4] = t2;
    for (int i = 0; i < 2000; i++) {
        uint32_t op = q6_va[0x018u / 4];
        uint32_t st = q6_va[0x404u / 4];
        if (st & 0x038000FCu)
            return -1;
        if (!(op & 0x10u) && !(st & 0x100u))
            return 0;
        IODelay(10);
    }
    return -1;
}

static volatile int led_ready;
static int led_last_state = -1;

/* state: 0 = unplugged (OFF), 1 = charging (RED), 2 = full on charger
 * (GREEN), 3 = haltRestart entered (BLUE, latched: the battery thread
 * must not repaint over the shutdown marker; blue is otherwise unused,
 * so seeing it proves wt_halt_restart ran, unlike a backlight flash). */
static volatile int led_halt_latched;
void wt88047_aw2013_set_state(int state)
{
    if (!led_ready || !q6_va || state == led_last_state)
        return;
    if (led_halt_latched && state != 3)
        return;
    if (state == 3)
        led_halt_latched = 1;
    led_last_state = state;
    q6_write2(AW2013_ADDR, 0x30u, 0x00u);                 /* all channels off */
    if (state == 0)
        return;
    uint8_t ch = state == 1 ? 0u : state == 2 ? 1u : 2u; /* R, G, B */
    q6_write2(AW2013_ADDR, (uint8_t)(0x31u + ch), 0x02u); /* LCFG: imax 10mA */
    q6_write2(AW2013_ADDR, (uint8_t)(0x34u + ch), 0xC0u); /* PWM: clearly visible */
    q6_write2(AW2013_ADDR, 0x30u, (uint8_t)(1u << ch));   /* LCTR: enable ch */
}

/* Removed unused wt88047_halt_restart to save slot space for WIFI=1. */

void wt88047_aw2013_init(void)
{
    /* Bisect step28 data abort (pc 0x8000c110 DFAR 0xfffffffd): disable halt hook temporarily */
    /* pshold_va = (volatile uint32_t *)ml_io_map(0x004AB000u, 0x1000u); */

    extern int rpm_vote(uint32_t type, uint32_t id, const uint32_t (*kv)[2], unsigned n);
    /* Turn on PM8916 L16 (3.1V, 10 mA) via RPM — AW2013 VCC supply */
    const uint32_t kv[3][2] = { { 0x00007675u, 3100000u }, { 0x0000616du, 10u }, { 0x6e657773u, 1u } };
    int lrc = rpm_vote(0x616f646cu, 16u, kv, 3);
    IOLog("msmled: L16 3.1V on rc=%d\n", lrc);
    IOSleep(5);

    volatile uint32_t *gcc_vote = (volatile uint32_t *)ml_io_map(GCC_APCS_CLOCK_BRANCH_ENA_VOTE & ~0xFFFu, 0x1000u);
    volatile uint32_t *gcc_blsp = (volatile uint32_t *)ml_io_map(GCC_BLSP1_AHB_CBCR & ~0xFFFu, 0x1000u);
    volatile uint32_t *gcc_q6   = (volatile uint32_t *)ml_io_map(GCC_QUP6_RCGR, 0x1000u);
    volatile uint32_t *tlmm22   = (volatile uint32_t *)ml_io_map(TLMM_GPIO_CFG(22u), 0x2000u);
    q6_va = (volatile uint32_t *)ml_io_map(QUP6_BASE, 0x1000u);
    if (!gcc_vote || !gcc_blsp || !gcc_q6 || !tlmm22 || !q6_va) {
        IOLog("msmled: ml_io_map failed\n");
        return;
    }
    gcc_vote[(GCC_APCS_CLOCK_BRANCH_ENA_VOTE & 0xFFFu) / 4] |= GCC_VOTE_BLSP1_AHB;
    if (q6_poll(&gcc_blsp[(GCC_BLSP1_AHB_CBCR & 0xFFFu) / 4], GCC_CBCR_CLK_OFF, 0, 10000)) {
        IOLog("msmled: BLSP1 AHB clock off\n");
        return;
    }
    gcc_q6[1] = 0;
    gcc_q6[0] |= GCC_RCG_UPDATE;
    q6_poll(&gcc_q6[0], GCC_RCG_UPDATE, 0, 10000);
    gcc_q6[(GCC_QUP6_CBCR - GCC_QUP6_RCGR) / 4] |= 1u;
    if (q6_poll(&gcc_q6[(GCC_QUP6_CBCR - GCC_QUP6_RCGR) / 4], GCC_CBCR_CLK_OFF, 0, 10000)) {
        IOLog("msmled: QUP6 clock off\n");
        return;
    }
    q6_va[0x00Cu / 4] = 1u;                       /* SW reset */
    IODelay(10);
    /* Try GPIO 22/23 func 2 (blsp_i2c6), then func 3 if no ACK */
    int ok = 0;
    for (uint32_t fn = 2u; fn <= 3u && !ok; fn++) {
        tlmm22[0] = fn << 2;
        tlmm22[0x1000u / 4] = fn << 2;
        IODelay(50);
        if (q6_write2(AW2013_ADDR, 0x01u, 0x01u) == 0) { /* GCR = enable */
            ok = (int)fn;
            led_ready = 1;
            IOLog("msmled: AW2013 @45 func=%u ready (bat_thread drives state)\n", fn);
        }
    }
    if (!ok)
        IOLog("msmled: AW2013 @45 no ACK (L16 off or pins)\n");
}

/* Test tone disabled after step24 verified speaker output on real WT88047! */
/* #define MSMAUDIO_TEST_TONE 1 */

#ifdef MSMAUDIO_TEST_TONE
/* 750 Hz (64 samples a cycle, so a ring of 8192 frames loops seamlessly), -12 dBFS. */
static const int16_t sine64[64] = {
    0, 803, 1598, 2378, 3135, 3862, 4551, 5197, 5793, 6333, 6811, 7225, 7568, 7839, 8035, 8153,
    8192, 8153, 8035, 7839, 7568, 7225, 6811, 6333, 5793, 5197, 4551, 3862, 3135, 2378, 1598, 803,
    0, -803, -1598, -2378, -3135, -3862, -4551, -5197, -5793, -6333, -6811, -7225, -7568, -7839, -8035, -8153,
    -8192, -8153, -8035, -7839, -7568, -7225, -6811, -6333, -5793, -5197, -4551, -3862, -3135, -2378, -1598, -803,
};
#endif

/* Bring the path up; then, if ring is given, a half-second tone through it. */
int hw_init(int16_t *ring, uint32_t phys, uint32_t frames)
{
    rep.stage = ST_STARTED;
    gcc = (volatile uint32_t *)ml_io_map(GCC_UA_PHYS, 0x1000);
    lpaif = (volatile uint32_t *)ml_io_map(LPAIF_PHYS, LPAIF_SIZE);
    cdc = (volatile uint32_t *)ml_io_map(CDC_DIG_PHYS, 0x1000);
    mux = (volatile uint32_t *)ml_io_map(LPASS_MUX_PHYS, 0x1000);
    tlmm = (volatile uint32_t *)ml_io_map(TLMM_GPIO_CFG(PDM_GPIO0), PDM_NGPIO * 0x1000u);
    if (!gcc || !lpaif || !cdc || !tlmm || !mux) {
        IOLog("MSMAudio hw: no mappings\n");
        return -1;
    }
    rep.stage = ST_MAPPED;
    if (clocks_on()) {
        IOLog("MSMAudio hw: clocks failed, LPASS left alone\n");
        return -1;
    }
    rep.stage = ST_CLOCKS;
    mux_was[0] = R32(mux, 0);
    mux_was[1] = R32(mux, 4);
    hw_routing(1);
    pins_on();
    digital_on();
    rep.stage = ST_DIGITAL;
    IOLog("MSMAudio hw: clocks on; digital codec RX_I2S %02x PDM %02x RX3 conn %02x\n", R32(cdc, 0x00c),
          R32(cdc, 0x028), R32(cdc, 0x198));
    R32(lpaif, RDMA0) = 0;
    R32(lpaif, I2SCTL_PRI) = I2S_SD0;
    if (analog_on()) {
        IOLog("MSMAudio hw: analog codec failed\n");
        return -1;
    }
    /* Enable WT88047 external speaker amp AFTER analog codec is settled (no boot pop/beep). */
    volatile uint32_t *g117 = (volatile uint32_t *)ml_io_map(TLMM_GPIO_CFG(117u), 0x1000u);
    if (g117) {
        g117[1] = 2u;
        g117[0] = (1u << 9);
    }
    rep.stage = ST_READY;
    ready = 1;
    /* The 0.5 s test tone (runs H1d-H1p) is off: iOS's own sounds reach the
     * speaker now. Build with -DMSMAUDIO_TEST_TONE to bring it back. */
#ifndef MSMAUDIO_TEST_TONE
    (void)ring;
    (void)phys;
    (void)frames;
    return 0;
#else
    if (!ring || !phys)
        return 0;

    for (uint32_t i = 0; i < frames; i++)
        ring[2 * i] = ring[2 * i + 1] = sine64[i & 63];
    flush_dcache((uint32_t)ring, frames * 4, 0);
    hw_play(phys, frames * 4, frames);
    IOSleep(10);
    int32_t p0 = hw_position();
    IOSleep(500);
    int32_t p1 = hw_position();
    hw_stop();
    rep.pos0 = p0;
    rep.pos1 = p1;
    rep.stage = ST_TONE;
    for (uint32_t i = 0; i < frames * 2; i++)
        ring[i] = 0;
    flush_dcache((uint32_t)ring, frames * 4, 0);
    IOLog("MSMAudio hw: test tone played; DMA position %d then %d (ring %u bytes at %08x), I2S %08x\n", p0, p1,
          frames * 4, phys, R32(lpaif, I2SCTL_PRI));
    return 0;
#endif
}
