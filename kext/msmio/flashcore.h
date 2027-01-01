/* OCP8110 flash LED state machine: no kernel calls (tests/host/test_flashcore.c).
 *
 * WT88047 wiring (mainline msm8916-wingtech-wt88047.dts, "ocs,ocp8110"):
 * GPIO31 = EN, GPIO32 = FLASH, both active high, no I2C and no registers.
 *   off:   EN=0 FLASH=0
 *   torch: EN=1 FLASH=0   (current set by the board's RSENSE, one level)
 *   flash: EN=1 FLASH=1   (current set by RSET; pulse only, hard-capped)
 * The cap follows the flash-max-timeout-us=250000 used for this chip in
 * mainline device trees: a flash request can never latch the LED on, the
 * caller polls flash_tick() and the state falls back to off (or to torch
 * if torch was on underneath) once the deadline passes.
 */
#ifndef FLASHCORE_H
#define FLASHCORE_H

#include <stdint.h>

#define FLASH_MAX_MS 250u       /* hard ceiling for one flash pulse */
#define FLASH_MIN_MS 10u        /* shorter requests are raised to this */

enum flash_mode { FLASH_OFF = 0, FLASH_TORCH = 1, FLASH_PULSE = 2 };

struct flash_state {
    enum flash_mode mode;
    int torch_under;            /* torch was on when the pulse started */
    uint32_t deadline_ms;       /* pulse end, caller's monotonic ms clock */
};

/* GPIO levels for a mode: *en = GPIO31, *flash = GPIO32. */
void flash_levels(enum flash_mode mode, int *en, int *flash);

/* Torch on/off. During a pulse this only records what to return to. */
void flash_set_torch(struct flash_state *s, int on);

/* Start (or restart) a flash pulse of ms (clamped to FLASH_MIN/MAX_MS)
 * beginning at now_ms. Returns the pulse length actually used. */
uint32_t flash_pulse(struct flash_state *s, uint32_t now_ms, uint32_t ms);

/* Stop everything now (camera close, error path). */
void flash_off(struct flash_state *s);

/* Advance time: returns 1 if the mode changed (pulse expired). Wrap-safe
 * for a 32-bit ms clock as long as it is polled at least every ~24 days. */
int flash_tick(struct flash_state *s, uint32_t now_ms);

#endif
