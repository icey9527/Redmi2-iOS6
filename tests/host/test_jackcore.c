#include <stdio.h>
#include "jackcore.h"
static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)
int main(void)
{
    /* WT88047 thresholds 75/100/120/180/500 mV, mainline coarse/fine split */
    CHECK(mbhc_btn_vref(75) == (0 << 5 | 6 << 2));
    CHECK(mbhc_btn_vref(100) == (1 << 5 | 0 << 2));
    CHECK(mbhc_btn_vref(120) == (1 << 5 | 1 << 2));
    CHECK(mbhc_btn_vref(180) == (1 << 5 | 6 << 2));
    CHECK(mbhc_btn_vref(500) == (5 << 5 | 0 << 2));
    CHECK(mbhc_button(0x00) == 0 && mbhc_button(0x01) == 1 && mbhc_button(0x03) == 2);
    CHECK(mbhc_button(0x07) == 3 && mbhc_button(0x0f) == 4 && mbhc_button(0x02) == -1);
    CHECK(mbhc_button(0xe0) == 0);      /* high bits are not the result */

    struct jack_state s = { 0, -1, 0, 0, -1, 0, -1 };
    /* bounce: two samples in, one out, never confirms */
    CHECK(jack_sample(&s, MBHC_RT_SWITCH, 0, 3) == JACK_EV_NONE);
    CHECK(jack_sample(&s, MBHC_RT_SWITCH, 0, 3) == JACK_EV_NONE);
    CHECK(jack_sample(&s, 0, 0, 3) == JACK_EV_NONE && !s.in);
    /* stable insert, no prior BTN_0: headset */
    CHECK(jack_sample(&s, MBHC_RT_SWITCH, 0, 3) == JACK_EV_NONE);
    CHECK(jack_sample(&s, MBHC_RT_SWITCH, 0, 3) == JACK_EV_NONE);
    CHECK(jack_sample(&s, MBHC_RT_SWITCH, 0, 3) == JACK_EV_INSERT);
    CHECK(s.in && s.headset == 1);
    /* button press/release edges, held press does not repeat */
    CHECK(jack_sample(&s, MBHC_RT_SWITCH | MBHC_RT_BTN_PRESS, 0x03, 3) == JACK_EV_BTN_PRESS);
    CHECK(s.button == 2);
    CHECK(jack_sample(&s, MBHC_RT_SWITCH | MBHC_RT_BTN_PRESS, 0x03, 3) == JACK_EV_NONE);
    CHECK(jack_sample(&s, MBHC_RT_SWITCH | MBHC_RT_BTN_REL, 0, 3) == JACK_EV_BTN_RELEASE);
    CHECK(jack_sample(&s, MBHC_RT_SWITCH | MBHC_RT_BTN_REL, 0, 3) == JACK_EV_NONE);
    /* removal */
    CHECK(jack_sample(&s, 0, 0, 3) == JACK_EV_NONE);
    CHECK(jack_sample(&s, 0, 0, 3) == JACK_EV_NONE);
    CHECK(jack_sample(&s, 0, 0, 3) == JACK_EV_REMOVE && !s.in && s.headset == -1);
    /* BTN_0 press before insertion: 3-pole headphone */
    CHECK(jack_sample(&s, MBHC_RT_BTN_PRESS, 0x00, 2) == JACK_EV_BTN_PRESS);
    CHECK(jack_sample(&s, MBHC_RT_SWITCH, 0, 2) == JACK_EV_NONE);
    CHECK(jack_sample(&s, MBHC_RT_SWITCH, 0, 2) == JACK_EV_INSERT && s.headset == 0);
    printf("jackcore: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
