#include "flashcore.h"

void flash_levels(enum flash_mode mode, int *en, int *flash)
{
    *en = mode != FLASH_OFF;
    *flash = mode == FLASH_PULSE;
}

void flash_set_torch(struct flash_state *s, int on)
{
    if (s->mode == FLASH_PULSE)
        s->torch_under = on != 0;
    else
        s->mode = on ? FLASH_TORCH : FLASH_OFF;
}

uint32_t flash_pulse(struct flash_state *s, uint32_t now_ms, uint32_t ms)
{
    if (ms < FLASH_MIN_MS)
        ms = FLASH_MIN_MS;
    if (ms > FLASH_MAX_MS)
        ms = FLASH_MAX_MS;
    if (s->mode != FLASH_PULSE)
        s->torch_under = s->mode == FLASH_TORCH;
    s->mode = FLASH_PULSE;
    s->deadline_ms = now_ms + ms;
    return ms;
}

void flash_off(struct flash_state *s)
{
    s->mode = FLASH_OFF;
    s->torch_under = 0;
    s->deadline_ms = 0;
}

int flash_tick(struct flash_state *s, uint32_t now_ms)
{
    if (s->mode != FLASH_PULSE)
        return 0;
    if ((int32_t)(now_ms - s->deadline_ms) < 0)
        return 0;
    s->mode = s->torch_under ? FLASH_TORCH : FLASH_OFF;
    s->torch_under = 0;
    return 1;
}
