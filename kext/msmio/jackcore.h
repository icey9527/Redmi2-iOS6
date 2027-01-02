/* PM8916 MBHC jack/button decoding: no kernel calls (tests/host/test_jackcore.c).
 *
 * WT88047: jack detection is in the PM8916 analog codec's MBHC block,
 * not on a TLMM GPIO. The codec peripheral is at SPMI 0xf000; its
 * interrupt real-time status is the standard PMIC INT_RT_STS at 0xf010
 * (charger 0x1010 / USB 0x1310 in hw.c are the same layout), with bits
 * per the qcom,pm8916-wcd-analog-codec binding's interrupt-names order:
 *   bit3 mbhc_ins_rem_det1, bit4 mbhc_but_rel_det,
 *   bit5 mbhc_but_press_det, bit6 mbhc_ins_rem_det, bit7 mbhc_switch_int
 * CDC_A_MBHC_DET_CTL_1 (0xf147) bit5 is the detection *type* the block
 * is armed for (1 = watching for insertion), not a live plug state:
 * mainline flips it on each switch interrupt. Polling INT_RT_STS is
 * this port's first step (no SPMI IRQ routing yet); whether bit7 reads
 * as a level while a plug is in is a device-verification point, so the
 * raw register is logged on every change.
 *
 * Buttons: CDC_A_MBHC_RESULT_1 (0xf158) low bits decode as mainline
 * msm8916-wcd-analog.c does: 0x0/0x1/0x3/0x7/0xf = BTN_0..BTN_4.
 * WT88047 thresholds (DTS): 75/100/120/180/500 mV, both tables.
 */
#ifndef JACKCORE_H
#define JACKCORE_H

#include <stdint.h>

#define MBHC_INT_RT_STS   0xf010u
#define MBHC_INT_SET_TYPE 0xf011u
#define MBHC_INT_POL_HI   0xf012u
#define MBHC_INT_POL_LO   0xf013u
#define MBHC_INT_LATCH_CLR 0xf014u
#define MBHC_INT_EN_SET   0xf015u
#define MBHC_INT_LATCH_STS 0xf018u
#define MBHC_DET_CTL_1    0xf147u
#define MBHC_DET_CTL_2    0xf150u
#define MBHC_FSM_CTL      0xf151u
#define MBHC_DBNC_TIMER   0xf152u
#define MBHC_BTN0_CTL     0xf153u       /* .. 0xf157, one per button */
#define MBHC_RESULT_1     0xf158u
#define MBHC_MICB_2_EN    0xf144u
#define MBHC_DIG_CLK_CTL  0xf04au       /* bit3 = MBHC clock enable */

#define MBHC_RT_INS_REM1  (1u << 3)
#define MBHC_RT_BTN_REL   (1u << 4)
#define MBHC_RT_BTN_PRESS (1u << 5)
#define MBHC_RT_INS_REM   (1u << 6)
#define MBHC_RT_SWITCH    (1u << 7)

/* Setup values, mainline pm8916_wcd_setup_mbhc() with WT88047's
 * hphl-jack-type-normally-open (plug-type bit4) and no GND NO bit. */
#define MBHC_DET_CTL_1_VAL 0xb5u        /* L_DET_EN|INSERTION|HPHL_NO|MIC_CLAMP_AUTO|MBHC_BIAS_EN(bit0) */
#define MBHC_DET_CTL_2_VAL 0xf1u        /* pull-up 3.0|comp 0.9VDD|HPHL NO|100K to GND */
#define MBHC_DBNC_VAL      0x98u        /* ins/rem 256 ms | button 16 ms */
#define MBHC_FSM_VAL       0xb0u        /* FSM_EN | button ISRC 100 uA */

/* Button threshold register value for a millivolt threshold:
 * coarse = mV/100 in bits 7:5, fine = (mV%100)/12 in bits 4:2. */
uint8_t mbhc_btn_vref(uint32_t mv);

/* RESULT_1 low bits -> button 0..4, or -1 for an unexpected pattern. */
int mbhc_button(uint8_t result1);

enum jack_event {
    JACK_EV_NONE = 0,
    JACK_EV_INSERT,             /* stable plug-in (debounced) */
    JACK_EV_REMOVE,             /* stable plug-out */
    JACK_EV_BTN_PRESS,          /* .button valid */
    JACK_EV_BTN_RELEASE,
};

struct jack_state {
    int in;                     /* debounced plug state */
    int candidate;              /* state being debounced, -1 none */
    unsigned stable;            /* consecutive samples of candidate */
    int btn_down;               /* a press without its release yet */
    int button;                 /* last decoded button, -1 none */
    int btn0_before_insert;     /* mainline 3-pole heuristic input */
    int headset;                /* after insert: 1 = 4-pole, 0 = 3-pole, -1 unknown */
};

/* Feed one INT_RT_STS sample (and RESULT_1, read when press bit set).
 * samples_needed consecutive equal switch levels confirm a change.
 * Returns the event, if any; at most one per sample, insert/remove
 * take priority over button edges in the same sample. */
enum jack_event jack_sample(struct jack_state *s, uint8_t rt_sts,
                            uint8_t result1, unsigned samples_needed);

#endif
