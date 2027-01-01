#include "jackcore.h"

uint8_t mbhc_btn_vref(uint32_t mv)
{
    return (uint8_t)(((mv / 100u) << 5) | (((mv % 100u) / 12u) << 2));
}

int mbhc_button(uint8_t result1)
{
    switch (result1 & 0x1fu) {
    case 0x0: return 0;
    case 0x1: return 1;
    case 0x3: return 2;
    case 0x7: return 3;
    case 0xf: return 4;
    default: return -1;
    }
}

enum jack_event jack_sample(struct jack_state *s, uint8_t rt_sts,
                            uint8_t result1, unsigned samples_needed)
{
    int level = (rt_sts & MBHC_RT_SWITCH) != 0;
    if (!samples_needed)
        samples_needed = 1;
    if (level == s->in) {
        s->candidate = -1;
        s->stable = 0;
    } else {
        if (s->candidate != level) {
            s->candidate = level;
            s->stable = 1;
        } else if (++s->stable >= samples_needed) {
            s->in = level;
            s->candidate = -1;
            s->stable = 0;
            s->btn_down = 0;
            if (level) {
                /* Mainline: a BTN_0 press seen just before insertion
                 * means a 3-pole headphone shorting the mic line;
                 * otherwise assume a 4-pole headset. */
                s->headset = s->btn0_before_insert ? 0 : 1;
                s->btn0_before_insert = 0;
                return JACK_EV_INSERT;
            }
            s->headset = -1;
            s->btn0_before_insert = 0;
            return JACK_EV_REMOVE;
        }
    }
    if ((rt_sts & MBHC_RT_BTN_PRESS) && !s->btn_down) {
        int b = mbhc_button(result1);
        if (b >= 0) {
            s->button = b;
            s->btn_down = 1;
            if (!s->in && b == 0)
                s->btn0_before_insert = 1;
            return JACK_EV_BTN_PRESS;
        }
    }
    if ((rt_sts & MBHC_RT_BTN_REL) && s->btn_down) {
        s->btn_down = 0;
        return JACK_EV_BTN_RELEASE;
    }
    return JACK_EV_NONE;
}
