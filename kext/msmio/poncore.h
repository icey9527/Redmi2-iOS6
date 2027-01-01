/*
 * PM8916 PON PS_HOLD arming, as pure logic (host-tested in
 * tests/host/test_poncore.c, used by wt88047.c's haltRestart hook).
 *
 * Register facts (Linux pm8941-pwrkey.c, U-Boot pm8916_pon, both agree):
 * PON base 0x800 on SPMI SID 0; PS_HOLD_RST_CTL = +0x5a holds the reset
 * type in its low 4 bits (1 = warm reset, 4 = shutdown, 7 = hard reset);
 * the enable bit (bit 7) lives in PS_HOLD_RST_CTL2 (+0x5b), except on
 * PON revision 0 where it lives in PS_HOLD_RST_CTL itself. The sequence
 * is: clear enable, wait >= 100 us (the enable update needs sleep
 * cycles), write the type, set enable. All writes are masked RMW: bits
 * outside the type/enable fields belong to other PON functions and must
 * survive.
 *
 * Dropping MSM PS_HOLD (0x004ab000 = 0) afterwards is what makes the
 * PMIC act on the armed type; that part is MMIO and stays in wt88047.c.
 */
#ifndef PONCORE_H
#define PONCORE_H

#include <stdint.h>

#define PON_CTL_ADDR   0x85au /* PON_BASE 0x800 + 0x5a */
#define PON_CTL2_ADDR  0x85bu
#define PON_ENABLE_BIT 0x80u
#define PON_TYPE_MASK  0x0fu

#define PON_TYPE_WARM     1u
#define PON_TYPE_SHUTDOWN 4u
#define PON_TYPE_HARD     7u

/* PEHaltRestart types (IOPlatformExpert): only these reach haltRestart. */
#define PE_HALT_CPU          0u /* kPEHaltCPU: power off */
#define PE_RESTART_CPU       1u /* kPERestartCPU: reboot */
#define PE_PANIC_RESTART_CPU 4u /* kPEPanicRestartCPU: reboot after panic */

/* Which PON action a haltRestart type means. Unknown types power off:
 * a haltRestart we do not recognise must never turn into a reboot loop,
 * and the caller logs the raw type so the case is visible. */
static inline uint8_t pon_type_for_pe(unsigned int pe_type)
{
    if (pe_type == PE_RESTART_CPU || pe_type == PE_PANIC_RESTART_CPU)
        return PON_TYPE_HARD;
    return PON_TYPE_SHUTDOWN;
}

static inline const char *pon_type_name(uint8_t pon_type)
{
    return pon_type == PON_TYPE_SHUTDOWN ? "shutdown"
         : pon_type == PON_TYPE_HARD     ? "hard-reset"
         : pon_type == PON_TYPE_WARM     ? "warm-reset"
                                          : "unknown";
}

struct pon_step {
    uint16_t addr;
    uint8_t value;
    uint16_t delay_us_after;
};

/*
 * The arming sequence for `pon_type`, given the current CTL/CTL2 values
 * (read by the caller). Returns the step count (always 3). The caller
 * executes the steps over SPMI, honouring delay_us_after, then reads
 * both registers back and checks pon_armed_ok().
 */
static inline unsigned pon_arm_plan(uint8_t rev, uint8_t ctl, uint8_t ctl2,
                                    uint8_t pon_type, struct pon_step steps[3])
{
    pon_type &= PON_TYPE_MASK;
    if (rev == 0) {
        /* Enable is CTL bit 7: clear it, wait, then type + enable in
         * one write. CTL2 is not part of the sequence on rev 0. */
        steps[0] = (struct pon_step){ PON_CTL_ADDR,
                                      (uint8_t)(ctl & ~PON_ENABLE_BIT), 500 };
        steps[1] = (struct pon_step){ PON_CTL_ADDR,
                                      (uint8_t)((ctl & ~(PON_ENABLE_BIT | PON_TYPE_MASK)) | pon_type),
                                      500 };
        steps[2] = (struct pon_step){ PON_CTL_ADDR,
                                      (uint8_t)((ctl & ~(PON_ENABLE_BIT | PON_TYPE_MASK)) |
                                                PON_ENABLE_BIT | pon_type),
                                      0 };
    } else {
        steps[0] = (struct pon_step){ PON_CTL2_ADDR,
                                      (uint8_t)(ctl2 & ~PON_ENABLE_BIT), 500 };
        steps[1] = (struct pon_step){ PON_CTL_ADDR,
                                      (uint8_t)((ctl & ~PON_TYPE_MASK) | pon_type), 0 };
        steps[2] = (struct pon_step){ PON_CTL2_ADDR,
                                      (uint8_t)((ctl2 & ~PON_ENABLE_BIT) | PON_ENABLE_BIT), 0 };
    }
    return 3;
}

/* Readback check: armed type present and enable set, wherever the
 * enable bit lives for this revision. */
static inline int pon_armed_ok(uint8_t rev, uint8_t ctl, uint8_t ctl2, uint8_t pon_type)
{
    if ((ctl & PON_TYPE_MASK) != (pon_type & PON_TYPE_MASK))
        return 0;
    return rev == 0 ? (ctl & PON_ENABLE_BIT) != 0
                    : (ctl2 & PON_ENABLE_BIT) != 0;
}

#endif /* PONCORE_H */
