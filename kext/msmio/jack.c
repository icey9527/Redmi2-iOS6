/*
 * Headphones. On surnia (Styx, board-id 0x46/0x8300) the sensor hub
 * watches the jack: the FSA8500 switch other Motorolas have is disabled in
 * its device tree. On WT88047 the PM8916 MBHC block watches it instead
 * (jackcore.h); the WT88047 half is at the bottom of this file.
 *
 * While something is plugged in, the PM8916's headphone amplifiers play the
 * same stream (left on RX1, right on RX2) and the speaker's is off. iOS is
 * told (audio_jack), so it keeps a volume of its own for them; audio.c sets
 * that level on the speaker's path and it is copied here.
 */
#include "kern.h"
#include "soc.h"
#include "msmio.h"
#include "hubcore.h"
#include "jackcore.h"
#include "../msmaudio/msmaudio.h"

#define LOG(fmt, ...) IOLog("msmjack: " fmt "\n", ##__VA_ARGS__)

volatile uint32_t jack_hub;

static volatile uint32_t *cdc;
static uint32_t errors;

static void a(uint16_t addr, uint8_t mask, uint8_t v)
{
    uint8_t was = 0;
    if (spmi_read(PM8916_SID_1, addr, &was) || spmi_write(PM8916_SID_1, addr, (uint8_t)((was & ~mask) | v)))
        if (errors++ < 4)
            LOG("PMIC register %04x failed", addr);
}

#define C(off) cdc[(off) / 4u]
static void c(uint32_t off, uint32_t mask, uint32_t v) { C(off) = (C(off) & ~mask) | v; }

#ifndef WT88047
/* The speaker's level and mute (hw_gain, RX3) for RX1 and RX2. */
static void follow_volume(void)
{
    uint32_t v = C(0x09c) & 0xffu, m = C(0x094) & 1u;
    if ((C(0x05c) & 0xffu) != v || (C(0x07c) & 0xffu) != v) {
        C(0x05c) = v;
        C(0x07c) = v;
    }
    if ((C(0x054) & 1u) != m || (C(0x074) & 1u) != m) {
        c(0x054, 1u, m);
        c(0x074, 1u, m);
    }
}

/* Motorola's order (msm8x16-wcd.c): charge pump, DACs, amplifiers, unmute. */
static void headphones(int on)
{
    if (on) {
        a(0xf1b2, 0x80, 0);                     /* speaker amplifier off */
        a(0xf1b0, 0x80, 0);
        c(0x054, 1u, 1u);                       /* RX1, RX2 muted */
        c(0x074, 1u, 1u);
        C(0x180) = 3u;                          /* RX1 = left */
        C(0x18c) = 4u;                          /* RX2 = right */
        c(0x020, 3u, 3u);                       /* their interpolators */
        a(0xf04a, 0xc0, 0xc0);                  /* charge pump and PDM clocks */
        a(0xf180, 0x01, 0x01);                  /* negative charge pump */
        IOSleep(2);
        a(0xf19b, 0x02, 0x02);                  /* DACs held in reset */
        a(0xf19d, 0x02, 0x02);
        a(0xf04a, 0x03, 0x03);
        a(0xf049, 0x03, 0x03);
        a(0xf052, 0x01, 0x01);                  /* right DAC from RX2 */
        a(0xf19b, 0x08, 0x08);
        a(0xf19d, 0x08, 0x08);
        a(0xf19b, 0x02, 0);
        a(0xf19d, 0x02, 0);
        a(0xf183, 0x20, 0x20);
        a(0xf197, 0x30, 0x30);                  /* both amplifiers */
        IOSleep(7);
        a(0xf19a, 0x04, 0x04);
        a(0xf19c, 0x04, 0x04);
        follow_volume();
    } else {
        c(0x054, 1u, 1u);
        c(0x074, 1u, 1u);
        IOSleep(20);
        a(0xf19a, 0x04, 0);
        a(0xf19c, 0x04, 0);
        a(0xf197, 0x30, 0);
        IOSleep(5);
        a(0xf19b, 0x08, 0);
        a(0xf19d, 0x08, 0);
        a(0xf049, 0x03, 0);
        a(0xf04a, 0x43, 0);                     /* not 0x80: the speaker's clock too */
        a(0xf180, 0x01, 0);
        c(0x020, 3u, 0);
        a(0xf1b0, 0x80, 0x80);
        a(0xf1b2, 0x80, 0x80);
    }
}

static void jack_thread(void *arg, int wait_result)
{
    for (int i = 0; i < 600 && !hw_ready(); i++)
        IOSleep(100);
    cdc = (volatile uint32_t *)ml_io_map(0x0771c000u, 0x1000u);
    if (!hw_ready() || !cdc)
        return;
    for (int in = 0;;) {
        IOSleep(in ? 100 : 300);
        int want = (jack_hub & HUB_HS_DETECTED) != 0;
        if (want != in) {
            in = want;
            headphones(in);
            audio_jack(in);
            LOG("sound on the %s%s", in ? "headphones" : "speaker", errors ? " (PMIC errors)" : "");
        } else if (in) {
            follow_volume();
        }
    }
}


#else
/* ---- WT88047: MBHC detection + GPIO8/GPIO117 routing ----
 * No sensor hub here: detection polls the PM8916 MBHC interrupt status
 * (jackcore.h), and the output switch is board wiring, not codec pins
 * alone: speaker = HPH_R -> GPIO117 external amp, headphones = HPH_L/R
 * -> GPIO8 analog switch. The internal class-D speaker PA registers
 * (0xf1b0/0xf1b2) that surnia's path toggles are NOT touched. */
static volatile uint32_t *gpio_hp_sw;   /* GPIO8 */
static volatile uint32_t *gpio_spk_amp; /* GPIO117 */

static uint8_t ard(uint16_t addr)
{
    uint8_t v = 0;
    if (spmi_read(PM8916_SID_1, addr, &v) && errors++ < 4)
        LOG("PMIC register %04x read failed", addr);
    return v;
}

/* RX1 follows RX2 (hw_gain drives RX2 + RX3; RX1 is headphones-only). */
static void follow_volume_wt(void)
{
    uint32_t v = C(0x07c) & 0xffu, m = C(0x074) & 1u;
    if ((C(0x05c) & 0xffu) != v)
        C(0x05c) = v;
    if ((C(0x054) & 1u) != m)
        c(0x054, 1u, m);
}

static void route_wt(int headphones_on)
{
    uint32_t mute = C(0x074) & 1u;
    c(0x054, 1u, 1u);                   /* RX1, RX2 muted while switching */
    c(0x074, 1u, 1u);
    IOSleep(10);
    if (headphones_on) {
        gpio_spk_amp[1] = 0;            /* speaker amp off first: no crosstalk */
        C(0x180) = 3u;                  /* RX1 = left */
        C(0x18c) = 4u;                  /* RX2 = right (speaker path had mono 3) */
        c(0x020, 3u, 3u);               /* RX1 + RX2 interpolators */
        a(0xf19b, 0x22, 0x02);          /* HPH_L DAC held in reset */
        a(0xf19b, 0x28, 0x08);          /* HPH_L DAC enable */
        a(0xf19b, 0x22, 0);
        a(0xf197, 0x30, 0x30);          /* HPH_L + HPH_R amplifiers */
        IOSleep(7);
        gpio_hp_sw[1] = 2u;             /* analog switch to the jack */
    } else {
        gpio_hp_sw[1] = 0;
        a(0xf197, 0x20, 0);             /* HPH_L amplifier off (HPH_R stays) */
        a(0xf19b, 0x08, 0);             /* HPH_L DAC off */
        C(0x18c) = 3u;                  /* RX2 = mono for the speaker amp */
        c(0x020, 1u, 0);                /* RX1 interpolator off */
        IOSleep(5);
        gpio_spk_amp[1] = 2u;
    }
    follow_volume_wt();
    c(0x074, 1u, mute);                 /* restore the mute iOS asked for */
    c(0x054, 1u, mute);
    LOG("wt88047 route: %s (hp_sw8=%u spk_amp117=%u rx1conn=%u rx2conn=%u)",
        headphones_on ? "headphones" : "speaker",
        (unsigned)((gpio_hp_sw[1] >> 1) & 1u), (unsigned)((gpio_spk_amp[1] >> 1) & 1u),
        (unsigned)C(0x180), (unsigned)C(0x18c));
}

static void mbhc_setup(void)
{
    static const uint16_t mv[5] = { 75, 100, 120, 180, 500 };   /* WT88047 DTS */
    rpm_ldo(13, 3075000u, 25u, 1);      /* vdd-micbias for MBHC */
    a(MBHC_DIG_CLK_CTL, 0x08, 0x08);    /* MBHC clock FIRST before DET/FSM writes */
    a(MBHC_MICB_2_EN, 0x20, 0);         /* clear MICB_2 pull-down (BIT(5)!) */
    uint32_t det1 = MBHC_DET_CTL_1_VAL;
    PE_parse_boot_argn("mbhc_det1", &det1, sizeof det1);
    a(MBHC_DET_CTL_1, 0xff, (uint8_t)det1);
    a(MBHC_DET_CTL_2, 0xff, MBHC_DET_CTL_2_VAL);
    a(MBHC_DBNC_TIMER, 0xff, MBHC_DBNC_VAL);
    for (unsigned i = 0; i < 5; i++)
        a((uint16_t)(MBHC_BTN0_CTL + i), 0xfc, mbhc_btn_vref(mv[i]));
    /* Enable dual-edge detection and unmask MBHC interrupts (bits 7:3).
     * 0xf014 (LATCH_CLR) is W1C and 0xf015 (EN_SET) is W1S: write directly. */
    a(MBHC_INT_SET_TYPE, 0xf8, 0xf8);
    a(MBHC_INT_POL_HI, 0xf8, 0xf8);
    a(MBHC_INT_POL_LO, 0xf8, 0xf8);
    spmi_write(PM8916_SID_1, MBHC_INT_LATCH_CLR, 0xf8);
    spmi_write(PM8916_SID_1, MBHC_INT_EN_SET, 0xf8);
    a(MBHC_FSM_CTL, 0xff, MBHC_FSM_VAL); /* FSM_EN LAST */
    LOG("MBHC setup: clk=%02x micb2=%02x det1=%02x det2=%02x fsm=%02x rt=%02x lat=%02x r1=%02x",
        ard(MBHC_DIG_CLK_CTL), ard(MBHC_MICB_2_EN), ard(MBHC_DET_CTL_1),
        ard(MBHC_DET_CTL_2), ard(MBHC_FSM_CTL), ard(MBHC_INT_RT_STS),
        ard(MBHC_INT_LATCH_STS), ard(MBHC_RESULT_1));
}

static void jack_thread(void *arg, int wait_result)
{
    (void)arg;
    (void)wait_result;
    for (int i = 0; i < 600 && !hw_ready(); i++)
        IOSleep(100);
    cdc = (volatile uint32_t *)ml_io_map(0x0771c000u, 0x1000u);
    gpio_hp_sw = (volatile uint32_t *)ml_io_map(TLMM_GPIO_CFG(8u), 0x1000u);
    gpio_spk_amp = (volatile uint32_t *)ml_io_map(TLMM_GPIO_CFG(117u), 0x1000u);
    if (!hw_ready() || !cdc || !gpio_hp_sw || !gpio_spk_amp) {
        LOG("wt88047: no audio/maps, jack detection off");
        return;
    }
    gpio_hp_sw[0] = (1u << 9);
    gpio_spk_amp[0] = (1u << 9);
    mbhc_setup();
    int force = 0;
    PE_parse_boot_argn("msmjack", &force, sizeof force);
    if (force == 1 || force == 2) {     /* route test without detection, still log MBHC */
        LOG("boot-arg msmjack=%d: forcing %s route", force,
            force == 1 ? "headphones" : "speaker");
        route_wt(force == 1);
        audio_jack(force == 1);
        uint8_t prev = 0xff;
        for (;;) {
            IOSleep(250);
            uint8_t rt = ard(MBHC_INT_RT_STS);
            uint8_t lat = ard(MBHC_INT_LATCH_STS);
            if (rt != prev || (lat & 0xf8u)) {
                LOG("msmjack=%d MBHC rt=%02x lat=%02x det1=%02x r1=%02x",
                    force, rt, lat, ard(MBHC_DET_CTL_1), ard(MBHC_RESULT_1));
                prev = rt;
                if (lat & 0xf8u)
                    spmi_write(PM8916_SID_1, MBHC_INT_LATCH_CLR, (uint8_t)(lat & 0xf8u));
            }
        }
    }
    struct jack_state s = { 0, -1, 0, 0, -1, 0, -1 };
    uint8_t last_rt = 0xff;
    int rt_level_seen = 0;
    int cooldown = 0;
    for (;;) {
        IOSleep(100);
        if (cooldown > 0)
            cooldown--;
        uint8_t rt = ard(MBHC_INT_RT_STS);
        uint8_t lat = ard(MBHC_INT_LATCH_STS);
        if (rt & MBHC_RT_SWITCH)
            rt_level_seen = 1;
        if (rt != last_rt || (lat & 0xf8u)) {
            LOG("MBHC rt %02x -> %02x (sw=%u ir=%u ir1=%u pr=%u rl=%u lat=%02x det1=%02x r1=%02x lvl=%d cd=%d)",
                last_rt, rt, !!(rt & MBHC_RT_SWITCH), !!(rt & MBHC_RT_INS_REM),
                !!(rt & MBHC_RT_INS_REM1), !!(rt & MBHC_RT_BTN_PRESS),
                !!(rt & MBHC_RT_BTN_REL), lat, ard(MBHC_DET_CTL_1), ard(MBHC_RESULT_1),
                rt_level_seen, cooldown);
            last_rt = rt;
            if (lat & 0xf8u)
                spmi_write(PM8916_SID_1, MBHC_INT_LATCH_CLR, (uint8_t)(lat & 0xf8u));
        }
        uint8_t result = (rt & MBHC_RT_BTN_PRESS) ? ard(MBHC_RESULT_1) : 0;
        /* WT88047's MBHC_INT_RT_STS bit7 is pulse-only (stays 0 while plugged in);
         * don't let rt==0 emit a spurious JACK_EV_REMOVE unless level mode was seen. */
        uint8_t rt_in = rt_level_seen ? rt : (uint8_t)((rt & ~MBHC_RT_SWITCH) | (s.in ? MBHC_RT_SWITCH : 0));
        enum jack_event ev = jack_sample(&s, rt_in, result, 3);
        if (!rt_level_seen && cooldown == 0 && (lat & MBHC_RT_SWITCH)) {
            s.in = !s.in;
            s.candidate = -1;
            s.stable = 0;
            s.btn_down = 0;
            s.headset = s.in ? 1 : -1;
            ev = s.in ? JACK_EV_INSERT : JACK_EV_REMOVE;
            cooldown = 6; /* 600 ms debounce across DET_CTL_1 edge flip */
        }
        switch (ev) {
        case JACK_EV_INSERT:
            a(MBHC_DET_CTL_1, 0x20, 0); /* flip to removal detection */
            LOG("headset inserted (%s, det1=%02x)",
                s.headset ? "4-pole headset" : "3-pole headphone", ard(MBHC_DET_CTL_1));
            route_wt(1);
            audio_jack(1);
            break;
        case JACK_EV_REMOVE:
            a(MBHC_DET_CTL_1, 0x20, 0x20); /* flip to insertion detection */
            LOG("headset removed (det1=%02x)", ard(MBHC_DET_CTL_1));
            route_wt(0);
            audio_jack(0);
            break;
        case JACK_EV_BTN_PRESS:
            /* No HID injection path from this kext yet: log the decoded
             * button (0 = centre/play-pause on most headsets) so the
             * mapping can be wired once verified on device. */
            LOG("headset button %d pressed (result1=%02x)", s.button, result);
            break;
        case JACK_EV_BTN_RELEASE:
            LOG("headset button %d released", s.button);
            break;
        default:
            if (s.in)
                follow_volume_wt();
            break;
        }
    }
}
#endif

void jack_start(void)
{
    void *th;
    if (kernel_thread_start(jack_thread, 0, &th) == 0)
        thread_deallocate(th);
}
