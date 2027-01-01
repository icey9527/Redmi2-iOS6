#include <stdio.h>
#include "flashcore.h"
static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)
int main(void)
{
    int en, fl;
    flash_levels(FLASH_OFF, &en, &fl);   CHECK(en == 0 && fl == 0);
    flash_levels(FLASH_TORCH, &en, &fl); CHECK(en == 1 && fl == 0);
    flash_levels(FLASH_PULSE, &en, &fl); CHECK(en == 1 && fl == 1);

    struct flash_state s = { FLASH_OFF, 0, 0 };
    flash_set_torch(&s, 1);
    CHECK(s.mode == FLASH_TORCH);
    /* a pulse over torch returns to torch, and is hard-capped */
    CHECK(flash_pulse(&s, 1000, 100000) == FLASH_MAX_MS);
    CHECK(s.mode == FLASH_PULSE && s.deadline_ms == 1000 + FLASH_MAX_MS);
    CHECK(flash_tick(&s, 1000 + FLASH_MAX_MS - 1) == 0 && s.mode == FLASH_PULSE);
    CHECK(flash_tick(&s, 1000 + FLASH_MAX_MS) == 1 && s.mode == FLASH_TORCH);
    /* torch switched off mid-pulse: pulse ends dark */
    flash_pulse(&s, 2000, 100);
    flash_set_torch(&s, 0);
    CHECK(s.mode == FLASH_PULSE);
    CHECK(flash_tick(&s, 2100) == 1 && s.mode == FLASH_OFF);
    /* minimum pulse, restart extends from the new start */
    CHECK(flash_pulse(&s, 3000, 0) == FLASH_MIN_MS);
    CHECK(flash_pulse(&s, 3005, 50) == 50 && s.deadline_ms == 3055);
    CHECK(flash_tick(&s, 3054) == 0);
    flash_off(&s);
    CHECK(s.mode == FLASH_OFF && flash_tick(&s, 99999) == 0);
    /* 32-bit clock wrap */
    flash_pulse(&s, 0xfffffff0u, 100);
    CHECK(flash_tick(&s, 0xfffffff0u + 99u) == 0);
    CHECK(flash_tick(&s, 0xfffffff0u + 100u) == 1 && s.mode == FLASH_OFF);
    printf("flashcore: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
