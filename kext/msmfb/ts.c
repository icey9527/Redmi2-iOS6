/*
 * MSMTouch (Redmi 2 WT88047): FocalTech FT6436 at I2C 0x38 on BLSP1 QUP5
 * (i2c@78b9000), powered by PM8916 L17 (2.85 V) and L6 (1.8 V) via RPM,
 * SDA GPIO 18 / SCL GPIO 19 (func 2), reset GPIO 12, IRQ GPIO 13 (active low).
 */
#include "hw.h"
#include "iomap.h"
#include "kern.h"
#include "msmfb.h"
#include "qup.h"
#include "soc.h"
#include "standbycore.h"
#include "tsprobe.h"
#include "tsuser.h"

#define LOG(fmt, ...) IOLog("msmts: " fmt "\n", ##__VA_ARGS__)

struct ts_state {
    void *lock;
    struct qup bus;            /* BLSP1 QUP5 */
    struct ts_identity id;
    uint16_t max_x, max_y;
    unsigned slots;
    uint8_t buf[TS_FT_REPORT_LEN];
    /* latest report and buttons (under lock) */
    uint32_t seq;
    unsigned n;
    struct ts_contact c[TS_MAX_CONTACTS];
    uint8_t buttons;           /* MTS_BTN_* */
    uint8_t vkeys;             /* capacitive strip: MTS_BTN_MENU/HOME/BACK */
    uint8_t vkey_logged;       /* log pacing for bottom strip */
    uint8_t ready;             /* bring-up done: max_x/max_y valid */
    uint8_t rlen_cap;          /* active report read length (63 or 33) */
    /* log pacing */
    uint32_t logged;
    /* queued reports for tsuc.c (under lock) */
    struct mts_report q[16];
    uint32_t qhead, qtail;
};

static void fill_report(struct ts_state *s, struct mts_report *r);

static void push_report(struct ts_state *s)
{
    s->seq++;
    fill_report(s, &s->q[s->qhead++ % 16u]);
    if (s->qhead - s->qtail > 16u)
        s->qtail = s->qhead - 16u;
    IOLockWakeup(s->lock, &s->qhead, 0);
}

struct mts {
    vfn *vptr;
    uint8_t base[SIZEOF_IOSERVICE - sizeof(vfn *)];
    struct ts_state s;
};

/* Use a combined repeated-START transaction when both w and r are given
 * (matches spasmodiczz/ios-redmi2-msm8916 and Linux edt-ft5x06.c). */
static int ts_i2c_cb(void *ctx, uint8_t addr, const uint8_t *w, unsigned wlen,
                     uint8_t *r, unsigned rlen)
{
    return qup_xfer(ctx, addr, w, wlen, r, rlen);
}

#define GPIO_PULL_UP  3u
#define GPIO_DRV_16MA (7u << 6)
#define GPIO_OE       (1u << 9)

static void ts_pins(const struct ts_board *b)
{
    /* stock pmx_i2c_5: func 2, 2 mA, no pull */
    msm_writel((uint32_t)b->i2c_func << 2, TLMM_GPIO_CFG(b->sda_gpio));
    msm_writel((uint32_t)b->i2c_func << 2, TLMM_GPIO_CFG(b->scl_gpio));
    /* stock pmx_ts_int_active / pmx_ts_reset_active: 16 mA, pull-up */
    msm_writel(GPIO_DRV_16MA | GPIO_PULL_UP, TLMM_GPIO_CFG(b->irq_gpio));
    msm_writel(0, TLMM_GPIO_IN_OUT(b->reset_gpio));
    msm_writel(GPIO_OE | GPIO_DRV_16MA | GPIO_PULL_UP, TLMM_GPIO_CFG(b->reset_gpio));
}

static int attn_low(const struct ts_board *b)
{
    return !(msm_readl(TLMM_GPIO_IN_OUT(b->irq_gpio)) & 1u);
}

static int ts_bringup(struct mts *t)
{
    struct ts_state *s = &t->s;
    const struct ts_board *b = &ts_board_redmi2;

    ts_pins(b);
    s->bus = (struct qup){ "QUP5", b->qup_base, b->cmd_rcgr, b->cbcr, 0, 0 };

    if (b->vdd_ldo && rpm_ldo_on(b->vdd_ldo, b->vdd_uv, 10)) {
        LOG("L%u (VDD) on failed", b->vdd_ldo);
        return -1;
    }
    if (b->iovcc_ldo && rpm_ldo_on(b->iovcc_ldo, b->iovcc_uv, 10)) {
        LOG("L%u (IOVCC) on failed", b->iovcc_ldo);
        return -1;
    }
    LOG("rails on: L%u=%u uV, L%u=%u uV", b->vdd_ldo, b->vdd_uv, b->iovcc_ldo, b->iovcc_uv);
    IOSleep(15);
    IOSleep(b->reset_ms);
    msm_writel(2u, TLMM_GPIO_IN_OUT(b->reset_gpio));   /* out of reset */
    IOSleep(b->boot_ms + 50u);

    if (qup_open(&s->bus))
        return -1;
    LOG("QUP5 open (100kHz), irq %s, rst=%u", attn_low(b) ? "low" : "high",
        (unsigned)(msm_readl(TLMM_GPIO_IN_OUT(b->reset_gpio)) & 1u));

    int rc = -1;
    for (int tries = 0; tries < 4; tries++) {
        rc = ts_probe(ts_i2c_cb, &s->bus, b, &s->id);
        if (rc != -3)
            break;
        IOSleep(100);
    }
    if (rc) {
        /* Dump exact multi-byte reads on 0x38 to diagnose why ts_probe rejected it
         * (e.g. FT5336 chip=0x14 vendor=0x51 with transient TD_STATUS in hdr[2]). */
        uint8_t r0 = TS_FT_REG_REPORT, ra3 = TS_FT_REG_CHIP_ID;
        uint8_t ra6 = TS_FT_REG_FW_ID, ra8 = TS_FT_REG_VENDOR;
        uint8_t hdr[3] = {0}, chip = 0, fw[2] = {0}, vend = 0;
        s->bus.errors = 0;
        int eh = qup_xfer(&s->bus, TS_FT_ADDR, &r0, 1, hdr, 3);
        int ec = qup_xfer(&s->bus, TS_FT_ADDR, &ra3, 1, &chip, 1);
        int ef = qup_xfer(&s->bus, TS_FT_ADDR, &ra6, 1, fw, 2);
        int ev = qup_xfer(&s->bus, TS_FT_ADDR, &ra8, 1, &vend, 1);
        LOG("probe=%d: hdr(%d)=%02x %02x %02x a3(%d)=%02x a6(%d)=%02x %02x a8(%d)=%02x",
            rc, eh, hdr[0], hdr[1], hdr[2], ec, chip, ef, fw[0], fw[1], ev, vend);
        if (!ec && chip && chip != 0xffu) {
            bzero(&s->id, sizeof(s->id));
            s->id.vendor = TS_VENDOR_FOCALTECH;
            s->id.i2c_addr = TS_FT_ADDR;
            s->id.ft_chip_id = chip;
            s->id.ft_fw_id[0] = fw[0];
            s->id.ft_fw_id[1] = fw[1];
            s->id.ft_vendor_id = vend;
            s->id.ft_fw = chip == TS_FT_CHIP_FT6X36 ? TS_FT_GENERIC
                                                    : ts_ft_classify_model(vend);
            s->id.slots = (s->id.ft_fw == TS_FT_M09 || s->id.ft_fw == TS_FT_M12 ||
                           s->id.ft_fw == TS_FT_M06) ? TS_FT_M06_POINTS : TS_FT_MAX_POINTS;
            s->id.max_x = (uint16_t)(b->panel_w - 1);
            s->id.max_y = (uint16_t)(b->panel_h - 1);
            LOG("using FocalTech fallback @38 chip=%02x fw=%02x vend=%02x fam=%d",
                chip, fw[0], vend, s->id.ft_fw);
            rc = 0;
        } else {
            return -1;
        }
    }
    if (s->id.vendor != TS_VENDOR_FOCALTECH) {
        LOG("unexpected vendor %d at %02x", s->id.vendor, s->id.i2c_addr);
        return -1;
    }
    s->max_x = s->id.max_x;
    s->max_y = s->id.max_y;
    s->slots = s->id.slots;
    /* Read in pure QUP FIFO mode (<= 30 B per xfer since in_fifo=64,
     * avoiding IO_IN_BLOCK for 33/63 B reads). */
    s->rlen_cap = 30u;
    uint8_t cmd0 = TS_FT_REG_REPORT;
    uint8_t hdr0[3] = {0}, p0[6] = {0};
    s->bus.errors = 0;
    int e0 = qup_xfer(&s->bus, s->id.i2c_addr, &cmd0, 1, hdr0, 3);
    uint8_t cmd3 = 0x03u;
    int e3 = qup_xfer(&s->bus, s->id.i2c_addr, &cmd3, 1, p0, 6);
    LOG("fifo hdr(%d)=%02x %02x %02x p0(%d)=%02x %02x %02x %02x %02x %02x",
        e0, hdr0[0], hdr0[1], hdr0[2], e3, p0[0], p0[1], p0[2], p0[3], p0[4], p0[5]);
    LOG("FocalTech @%02x fw=%d chip=%02x vend=%02x %ux%u slots=%u",
        s->id.i2c_addr, s->id.ft_fw, s->id.ft_chip_id, s->id.ft_vendor_id,
        s->max_x + 1u, s->max_y + 1u, s->slots);

    IORegistryEntry_setPropertyNum(t, "touch-max-x", s->max_x, 32);
    IORegistryEntry_setPropertyNum(t, "touch-max-y", s->max_y, 32);
    IORegistryEntry_setPropertyNum(t, "touch-slots", s->slots, 32);
    IORegistryEntry_setPropertyNum(t, "touch-vendor", s->id.vendor, 32);
    return 0;
}

static void ts_log(struct ts_state *s, unsigned before)
{
    if (s->n != before)
        s->logged++;
}

/* ---- WT88047 backlight (PM8916 MPP4 @ 0xA300 + LPG/PWM ch0 @ 0xBC00) ---- */
static volatile int bl_disp_on = 1;
static int bl_inited;
static uint8_t bl_mpp_orig, bl_lo_orig, bl_hi_orig, bl_pwm_en_orig, bl_sync_orig;
static uint8_t bl_cur = 255u;

static void bl_init_once(void)
{
    if (bl_inited)
        return;
    bl_inited = 1;
    uint8_t r40 = 0, r41 = 0, r42 = 0, r43 = 0;
    int em = spmi_read(PM8916_SID_0, 0xA346u, &bl_mpp_orig);
    spmi_read(PM8916_SID_1, 0xBC40u, &r40);
    spmi_read(PM8916_SID_1, 0xBC41u, &r41);
    spmi_read(PM8916_SID_1, 0xBC42u, &r42);
    spmi_read(PM8916_SID_1, 0xBC43u, &r43);
    spmi_read(PM8916_SID_1, 0xBC44u, &bl_lo_orig);
    spmi_read(PM8916_SID_1, 0xBC45u, &bl_hi_orig);
    int ep = spmi_read(PM8916_SID_1, 0xBC46u, &bl_pwm_en_orig);
    spmi_read(PM8916_SID_1, 0xBC47u, &bl_sync_orig);
    uint32_t raw = bl_lo_orig | ((uint32_t)(bl_hi_orig & 1u) << 8);
    if (!ep && raw)
        bl_cur = (uint8_t)(raw * 255u / 511u);
    IOLog("msmbl: lpg %02x %02x %02x %02x | %02x %02x %02x(%d) %02x | mpp4=%02x(%d) raw=%u\n",
          r40, r41, r42, r43, bl_lo_orig, bl_hi_orig, bl_pwm_en_orig, ep, bl_sync_orig,
          bl_mpp_orig, em, raw);
}

static uint8_t bl_logged;

static void bl_apply(uint8_t v)
{
    bl_init_once();
    int rc = 0;
    if (!v) {
        rc = spmi_write(PM8916_SID_1, 0xBC46u, 0x00u);
    } else {
        /* Restore LK duty, sync, enable LPG ch0, sync again, and ensure MPP4 stays enabled. */
        uint8_t lo = (bl_lo_orig || bl_hi_orig) ? bl_lo_orig : 30u;
        uint8_t hi = (bl_lo_orig || bl_hi_orig) ? bl_hi_orig : 0u;
        uint8_t en = bl_pwm_en_orig ? bl_pwm_en_orig : 0x80u;
        uint8_t mp_want = bl_mpp_orig ? bl_mpp_orig : 0x80u;
        rc |= spmi_write(PM8916_SID_1, 0xBC44u, lo);
        rc |= spmi_write(PM8916_SID_1, 0xBC45u, hi);
        rc |= spmi_write(PM8916_SID_1, 0xBC47u, 0x01u);
        rc |= spmi_write(PM8916_SID_1, 0xBC46u, en);
        rc |= spmi_write(PM8916_SID_1, 0xBC47u, 0x01u);
        uint8_t mp_cur = 0;
        if (!spmi_read(PM8916_SID_0, 0xA346u, &mp_cur) && mp_cur != mp_want)
            rc |= spmi_write(PM8916_SID_0, 0xA346u, mp_want);
    }
    if (rc) {
        IOLog("msmbl: apply v=%u failed (%d)\n", v, rc);
        return;
    }
    if (bl_logged < 40u) {
        uint8_t r44 = 0xffu, r45 = 0xffu, r46 = 0xffu, r47 = 0xffu, mp = 0xffu;
        spmi_read(PM8916_SID_1, 0xBC44u, &r44);
        spmi_read(PM8916_SID_1, 0xBC45u, &r45);
        spmi_read(PM8916_SID_1, 0xBC46u, &r46);
        spmi_read(PM8916_SID_1, 0xBC47u, &r47);
        spmi_read(PM8916_SID_0, 0xA346u, &mp);
        IOLog("msmbl: v=%u lpg=%02x %02x %02x %02x mp=%02x disp=%d\n",
              v, r44, r45, r46, r47, mp, bl_disp_on);
        bl_logged++;
    }
}

void bl_power(int on)
{
    bl_disp_on = on ? 1 : 0;
    if (bl_disp_on) {
        dsi_panel_power(1);
        bl_apply(bl_cur ? bl_cur : 255u);
    } else {
        bl_apply(0u);
        dsi_panel_power(0);
    }
    IOLog("msmbl: power %d\n", bl_disp_on);
}

int bl_brightness(uint32_t v)
{
    if (v > BL_MAX)
        v = BL_MAX;
    if (v) {
        bl_cur = (uint8_t)v;
        bl_disp_on = 1;
        dsi_panel_power(1);
        bl_apply((uint8_t)v);
    } else {
        /* Brightness 0 is a screen-off path of its own (IOHIDDisplay
         * scaling), separate from RequestPowerChange/bl_power: it
         * must put the panel to sleep too, or DSI/MDP keep scanning
         * a dark panel all night. Backlight first, then sleep-in,
         * same order as bl_power(0); dsi_panel_power is idempotent. */
        bl_disp_on = 0;
        bl_apply(0u);
        dsi_panel_power(0);
    }
    return 0;
}

uint32_t bl_level(void)
{
    bl_init_once();
    return bl_disp_on ? bl_cur : 0u;
}

static void ts_report(struct ts_state *s)
{
    uint8_t cmd0 = TS_FT_REG_REPORT;
    unsigned full = TS_FT_REPORT_LEN;
    bzero(s->buf, full);
    /* Always read header (3 B) in FIFO mode first; skip bulk read when idle. */
    if (qup_xfer(&s->bus, s->id.i2c_addr, &cmd0, 1, s->buf, 3u))
        return;
    unsigned td = s->buf[2] & 0x0fu;
    if (td > s->slots)
        return;
    if (td) {
        uint8_t cmd3 = 0x03u;
        if (qup_xfer(&s->bus, s->id.i2c_addr, &cmd3, 1, s->buf + 3, 30u))
            return;
        if (td > 5u) {
            uint8_t cmd21 = 0x21u;
            if (qup_xfer(&s->bus, s->id.i2c_addr, &cmd21, 1, s->buf + 33, 30u))
                return;
        }
    }
    /* Scan bottom capacitive strip (WT88047 gen-vkeys: y=1280..1400, Menu/Home/Back)
     * BEFORE ts_ft_contacts() filters out y > 1279. */
    uint8_t vkeys = 0;
    for (unsigned i = 0; i < td && i < 10u; i++) {
        const uint8_t *p = s->buf + 3 + i * 6;
        unsigned ev = p[0] >> 6;
        if (ev == 1u || ev == 3u)
            continue;
        unsigned x = ((p[0] & 0x0fu) << 8) | p[1];
        unsigned y = ((p[2] & 0x0fu) << 8) | p[3];
        if (y >= 1290u && y <= 1450u) {
            if (!s->vkeys && s->vkey_logged < 16u) {
                LOG("vkey %u,%u", x, y);
                s->vkey_logged++;
            }
            /* WT88047 strip zones (panel x 0..719): Menu | Home | Back.
             * Home keeps its proven wide 240..520 window; the side keys
             * take what is left. First strip contact wins per report is
             * not enforced: simultaneous zones OR together, hidd acts on
             * each rising edge once. */
            if (x < 240u)
                vkeys |= MTS_BTN_MENU;
            else if (x <= 520u)
                vkeys |= MTS_BTN_HOME;
            else
                vkeys |= MTS_BTN_BACK;
        }
    }
    s->vkeys = vkeys;

    /* When display is off, drop screen touches (keep capacitive Home & Power active). */
    int n = 0;
    struct ts_contact c[TS_MAX_CONTACTS];
    if (bl_disp_on) {
        n = ts_ft_contacts(s->id.ft_fw, s->buf, full, s->id.max_x, s->id.max_y, c, TS_MAX_CONTACTS);
        if (n < 0)
            return;
        /* FT6436/FT5336 weight p[4] may be 0 or < 60; prevent HID_GRIP_Z=60 from dropping edge touches. */
        for (int i = 0; i < n; i++)
            if (c[i].z < 64u)
                c[i].z = 100u;
    }

    lck_mtx_lock(s->lock);
    unsigned before = s->n;
    /* Do not wake surnia_hidd when idle (no contacts before or now). */
    if (!n && !before) {
        lck_mtx_unlock(s->lock);
        return;
    }
    for (int i = 0; i < n; i++)
        s->c[i] = c[i];
    s->n = (unsigned)n;
    push_report(s);
    ts_log(s, before);
    lck_mtx_unlock(s->lock);
}

/* ---- buttons ---- */

static uint8_t read_buttons(const struct ts_state *s)
{
    uint8_t pon = 0, b = 0;
    if (!spmi_read(PM8916_SID_0, PON_RT_STS, &pon)) {
        if (pon & PON_KPDPWR_N_SET)
            b |= MTS_BTN_POWER;
        if (pon & PON_RESIN_N_SET)
            b |= MTS_BTN_VOLDN;
    }
    /* Physical Volume Up button (WT88047 GPIO 107, active low). */
    if (!(msm_readl(TLMM_GPIO_IN_OUT(WT88047_GPIO_VOL_UP)) & 1u))
        b |= MTS_BTN_VOLUP;
    /* Bottom capacitive Menu/Home/Back strip (requires new surnia_hidd). */
    if (s)
        b |= s->vkeys & (MTS_BTN_MENU | MTS_BTN_HOME | MTS_BTN_BACK);
    return b;
}

static uint8_t btn_logged;

static void poll_buttons(struct ts_state *s)
{
    uint8_t b = read_buttons(s);
    if (b == s->buttons)
        return;
    uint8_t pressed = (uint8_t)(b & ~s->buttons);
    if ((pressed & (MTS_BTN_POWER | MTS_BTN_MENU | MTS_BTN_HOME | MTS_BTN_BACK | MTS_BTN_VOLUP)) && btn_logged < 20u) {
        IOLog("msmbl: btn %02x -> %02x disp=%d\n", s->buttons, b, bl_disp_on);
        btn_logged++;
    }
    /* Direct hardware wake on Power (or Home) press when backlight is off,
     * so wake works even if iOS/powerd stops issuing RequestPowerChange(1). */
    if (!bl_disp_on && (pressed & (MTS_BTN_POWER | MTS_BTN_HOME | MTS_BTN_VOLUP))) {
        IOLog("msmbl: wake-btn %02x\n", pressed);
        bl_power(1);
    }
    lck_mtx_lock(s->lock);
    s->buttons = b;
    push_report(s);
    lck_mtx_unlock(s->lock);
}

static void ts_thread(void *arg, int wait_result)
{
    struct mts *t = arg;
    struct ts_state *s = &t->s;
    const struct ts_board *b = &ts_board_redmi2;
    msm_writel(GPIO_PULL_UP, TLMM_GPIO_CFG(WT88047_GPIO_VOL_UP));
    int touch = !ts_bringup(t);
    uint8_t b0 = read_buttons(s);
    LOG("%s (btn=%02x)", touch ? "touchscreen ready (FT5336/FT6436)" : "touchscreen not available; buttons only", b0);
    if (touch) {
        lck_mtx_lock(s->lock);
        s->buttons = b0;
        s->ready = 1;
        lck_mtx_unlock(s->lock);
    }
    for (unsigned tick = 0;; tick++) {
        /* Dark: 40 ms period instead of 8 ms (standbycore.h). Buttons
         * are polled every dark tick (wake latency < ~80 ms) and the
         * touch report still runs on attention (capacitive Home) or
         * every other tick, so wake-by-Home keeps working; awake
         * timing is unchanged. */
        int on = bl_disp_on;
        if (touch && (attn_low(b) || s->n || s->vkeys || !(tick & (on ? 7u : 1u))))
            ts_report(s);
        IOSleep(standby_ts_poll_ms(on));
        if (!on || !(tick & 1u))
            poll_buttons(s);
    }
}

void ts_copy_report(void *svc, struct mts_report *r)
{
    struct ts_state *s = &((struct mts *)svc)->s;
    lck_mtx_lock(s->lock);
    while (s->qtail == s->qhead)
        if (IOLockSleep(s->lock, &s->qhead, 1) != 0) {
            fill_report(s, r);
            lck_mtx_unlock(s->lock);
            return;
        }
    *r = s->q[s->qtail++ % 16u];
    r->pending = (uint8_t)(s->qhead - s->qtail);
    lck_mtx_unlock(s->lock);
}

static void fill_report(struct ts_state *s, struct mts_report *r)
{
    bzero(r, sizeof(*r));
    r->version = MTS_REPORT_VERSION;
    r->seq = s->seq;
    r->ready = s->ready;
    if (s->ready) {
        r->max_x = s->max_x;
        r->max_y = s->max_y;
    }
    r->buttons = s->buttons;
    r->n = (uint8_t)(s->n < MTS_MAX_CONTACTS ? s->n : MTS_MAX_CONTACTS);
    for (unsigned i = 0; i < r->n; i++) {
        r->c[i].slot = s->c[i].slot;
        r->c[i].type = s->c[i].type;
        r->c[i].z = s->c[i].z;
        r->c[i].w = s->c[i].w;
        r->c[i].x = s->c[i].x;
        r->c[i].y = s->c[i].y;
    }
}

/* ---- IOService ---- */

static int mts_start(struct mts *t, void *provider)
{
    if (!IOService_start(t, provider))
        return 0;
    t->s.lock = IOLockAlloc();
    void *thread = 0;
    if (!t->s.lock || kernel_thread_start(ts_thread, t, &thread) != 0) {
        LOG("cannot start");
        IOService_stop(t, provider);
        return 0;
    }
    thread_deallocate(thread);
    IOService_registerService(t, 0);
    return 1;
}

static IOReturn mts_newUserClient(struct mts *t, task_t task, void *security, uint32_t type, void **handler)
{
    void *u = tsuc_alloc();
    if (!u)
        return kIOReturnNoMemory;
    if (!VCALL(u, VT_INITWITHTASK3, int (*)(void *, task_t, void *, uint32_t))(u, task, security, type) ||
        !IOService_attach(u, t)) {
        os_release(u);
        return kIOReturnError;
    }
    if (!VCALL(u, VT_START, int (*)(void *, void *))(u, t)) {
        IOService_detach(u, t);
        os_release(u);
        return kIOReturnError;
    }
    *handler = u;
    return kIOReturnSuccess;
}

static struct { vfn *vptr; uint32_t fields[5]; } mts_meta;
static vfn mts_meta_vt[VT_META_SLOTS];
static vfn *mts_vt;

static const void *mts_getMetaClass(const void *self) { return &mts_meta; }

static struct mts *mts_d1(struct mts *t)
{
    IOService_dtor(t);
    return t;
}

static void mts_d0(struct mts *t)
{
    IOService_dtor(t);
    OSObject_delete(t, sizeof(*t));
}

static void mts_free(struct mts *t)
{
    if (t->s.lock)
        IOLockFree(t->s.lock);
    IOService_free(t);
}

static void *mts_alloc(const void *meta)
{
    struct mts *t = OSObject_new(sizeof(*t));
    if (!t)
        return 0;
    bzero(t, sizeof(*t));
    IOService_ctor(t, &mts_meta);
    t->vptr = mts_vt;
    OSMetaClass_instanceConstructed(&mts_meta);
    return t;
}

void ts_meta_init(void)
{
    vfn *base = VT_SLOTS(IOService_vtable);
    mts_vt = kmod_vt_alloc(VT_IOSERVICE_SLOTS);
    for (int i = 0; i < VT_IOSERVICE_SLOTS; i++)
        mts_vt[i] = base[i];
    mts_vt[VT_D1] = (vfn)mts_d1;
    mts_vt[VT_D0] = (vfn)mts_d0;
    mts_vt[VT_GETMETACLASS] = (vfn)mts_getMetaClass;
    mts_vt[VT_FREE] = (vfn)mts_free;
    mts_vt[VT_START] = (vfn)mts_start;
    mts_vt[VT_NEWUSERCLIENT4] = (vfn)mts_newUserClient;

    vfn *mvt = VT_SLOTS(OSMetaClass_vtable);
    for (int i = 0; i < VT_META_SLOTS; i++)
        mts_meta_vt[i] = mvt[i];
    mts_meta_vt[VT_META_ALLOC] = (vfn)mts_alloc;
    OSMetaClass_ctor(&mts_meta, "MSMTouch", IOService_gMetaClass, sizeof(struct mts));
    mts_meta.vptr = mts_meta_vt;
}

void ts_meta_fini(void)
{
    OSMetaClass_dtor(&mts_meta);
}
