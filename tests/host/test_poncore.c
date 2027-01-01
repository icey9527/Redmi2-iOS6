/* Host tests for kext/msmio/poncore.h (PM8916 PON PS_HOLD arming). */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "poncore.h"

/* Run a plan against a fake register pair, like wt88047.c does over SPMI. */
static void run_plan(uint8_t rev, uint8_t *ctl, uint8_t *ctl2, uint8_t pon_type)
{
    struct pon_step steps[3];
    unsigned n = pon_arm_plan(rev, *ctl, *ctl2, pon_type, steps);
    assert(n == 3);
    for (unsigned i = 0; i < n; i++) {
        if (steps[i].addr == PON_CTL_ADDR)
            *ctl = steps[i].value;
        else if (steps[i].addr == PON_CTL2_ADDR)
            *ctl2 = steps[i].value;
        else
            assert(0 && "plan writes an unexpected register");
    }
}

int main(void)
{
    /* PE type mapping: halt powers off, restart/panic hard-reset,
     * anything unknown powers off rather than reboot-looping. */
    assert(pon_type_for_pe(PE_HALT_CPU) == PON_TYPE_SHUTDOWN);
    assert(pon_type_for_pe(PE_RESTART_CPU) == PON_TYPE_HARD);
    assert(pon_type_for_pe(PE_PANIC_RESTART_CPU) == PON_TYPE_HARD);
    assert(pon_type_for_pe(2) == PON_TYPE_SHUTDOWN);
    assert(pon_type_for_pe(99) == PON_TYPE_SHUTDOWN);
    assert(strcmp(pon_type_name(PON_TYPE_SHUTDOWN), "shutdown") == 0);
    assert(strcmp(pon_type_name(PON_TYPE_HARD), "hard-reset") == 0);

    /* WT88047's PM8916 is rev 3 (read on device: pon_rev=3 ctl=04/80).
     * Arming shutdown from a dirty state preserves unrelated bits. */
    uint8_t ctl = 0x37, ctl2 = 0x55;
    run_plan(3, &ctl, &ctl2, PON_TYPE_SHUTDOWN);
    assert(ctl == 0x34);  /* type 4, high nibble untouched */
    assert(ctl2 == 0xd5); /* enable set, other bits untouched */
    assert(pon_armed_ok(3, ctl, ctl2, PON_TYPE_SHUTDOWN));
    assert(!pon_armed_ok(3, ctl, ctl2, PON_TYPE_HARD));

    /* Re-arming for restart replaces only the type. */
    run_plan(3, &ctl, &ctl2, PON_TYPE_HARD);
    assert(ctl == 0x37 && ctl2 == 0xd5);
    assert(pon_armed_ok(3, ctl, ctl2, PON_TYPE_HARD));

    /* The first step must clear enable and wait before the type write:
     * the PMIC needs sleep cycles to latch the enable change. */
    struct pon_step steps[3];
    pon_arm_plan(3, 0x04, 0x80, PON_TYPE_SHUTDOWN, steps);
    assert(steps[0].addr == PON_CTL2_ADDR && steps[0].value == 0x00);
    assert(steps[0].delay_us_after >= 100);
    assert(steps[1].addr == PON_CTL_ADDR && steps[1].value == 0x04);
    assert(steps[2].addr == PON_CTL2_ADDR && steps[2].value == 0x80);

    /* Revision 0: enable lives in CTL bit 7, CTL2 is never written.
     * (The old wt88047 restart path wrote CTL2 unconditionally, which
     * would have left a rev-0 part unarmed; WT88047 is rev 3, so this
     * is correctness for other PM8916s, not a device fix.) */
    ctl = 0x37;
    ctl2 = 0x55;
    pon_arm_plan(0, ctl, ctl2, PON_TYPE_SHUTDOWN, steps);
    for (unsigned i = 0; i < 3; i++)
        assert(steps[i].addr == PON_CTL_ADDR);
    assert(steps[0].delay_us_after >= 100);
    run_plan(0, &ctl, &ctl2, PON_TYPE_SHUTDOWN);
    assert(ctl == 0xb4 && ctl2 == 0x55);
    assert(pon_armed_ok(0, ctl, ctl2, PON_TYPE_SHUTDOWN));
    assert(!pon_armed_ok(0, 0x34, 0x80, PON_TYPE_SHUTDOWN)); /* enable in wrong reg */

    /* A type with stray high bits is masked, never written raw. */
    ctl = 0x00;
    ctl2 = 0x00;
    run_plan(3, &ctl, &ctl2, 0xf4);
    assert(ctl == PON_TYPE_SHUTDOWN && pon_armed_ok(3, ctl, ctl2, PON_TYPE_SHUTDOWN));

    printf("test_poncore: ok\n");
    return 0;
}
