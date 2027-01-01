/* WCN3620 FM receiver skeleton: no kernel calls (tests/host/test_fmcore.c).
 *
 * The hardware exists on WT88047: the WCN3620 is a WLAN+BT+FM part
 * (76-108 MHz, 50 kHz spacing, RDS/RBDS; Qualcomm LM80-P0436-25),
 * mainline's wt88047 DTS enables it as &wcnss_iris
 * compatible="qcom,wcn3620", and the phone's spec lists stereo FM.
 * Android drives it as "Iris" FM: HCI-like vendor commands over the
 * SMD channel APPS_FM on the WCNSS edge (radio-iris-transport.c:
 * smd_named_open_on_edge("APPS_FM", SMD_APPS_WCNSS, ...)), with the
 * headset lead as antenna and audio routed inside the codec.
 *
 * What is NOT known yet, and therefore not coded as fact: the exact
 * Iris command set this firmware answers, and the FM audio path into
 * the PM8916 codec on this board. This file is only the frequency /
 * state bookkeeping a driver will need; wcnss.c's msmfm=1 probe
 * checks whether the APPS_FM channel exists and opens, which is the
 * gate for everything else. iOS has no FM radio UI, so a finished
 * driver also needs its own control surface.
 */
#ifndef FMCORE_H
#define FMCORE_H

#include <stdint.h>

#define FM_BAND_MIN_KHZ 76000u          /* WCN3620 worldwide band */
#define FM_BAND_MAX_KHZ 108000u
#define FM_STEP_KHZ     50u             /* channel spacing */
#define FM_CHINA_MIN_KHZ 87500u         /* usual CN broadcast band */

struct fm_state {
    int on;
    uint32_t freq_khz;                  /* 0 until first tune */
    int stereo;                         /* -1 unknown, 0 mono, 1 stereo */
    int rssi;                           /* dBuV-ish, -1 unknown */
};

/* Clamp to the band and snap to the 50 kHz grid (nearest, ties up). */
uint32_t fm_snap_khz(uint32_t khz);
/* 1 if khz is in band and on the grid. */
int fm_valid_khz(uint32_t khz);
/* Next/previous grid frequency, wrapping at the band edges. dir >0 up. */
uint32_t fm_step_khz(uint32_t khz, int dir);

void fm_init(struct fm_state *s);
int fm_tune(struct fm_state *s, uint32_t khz);  /* 0 ok, -1 out of band */
void fm_off(struct fm_state *s);

#endif
