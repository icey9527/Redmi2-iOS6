/* Host tests for shim/include/standbycore.h (screen-off standby policy). */
#include <assert.h>
#include <stdio.h>

#include "standbycore.h"

int main(void)
{
    /* Polling: awake rates unchanged, dark rates slower but bounded. */
    assert(standby_ts_poll_ms(1) == 8);
    assert(standby_ts_poll_ms(0) == 40);
    assert(standby_bat_poll_ms(1) == 5000);
    assert(standby_bat_poll_ms(0) == 15000);

    /* Vsync: armed for a client while awake or power state unknown,
     * never while known-asleep, never without a client. */
    assert(standby_vsync_should_arm(0, 0, 1));
    assert(standby_vsync_should_arm(1, 1, 1));
    assert(!standby_vsync_should_arm(1, 0, 1));
    assert(!standby_vsync_should_arm(1, 1, 0));
    assert(!standby_vsync_should_arm(0, 0, 0));

    /* GPU collapse needs enable + idle + sustained darkness. */
    assert(!standby_gpu_should_off(1, STANDBY_GPU_OFF_AFTER_MS - 1, 1));
    assert(standby_gpu_should_off(1, STANDBY_GPU_OFF_AFTER_MS, 1));
    assert(!standby_gpu_should_off(1, 3600000, 0)); /* busy GPU stays up */
    assert(!standby_gpu_should_off(0, 3600000, 1)); /* boot-arg off wins */

    /* Default-on features: absent arg keeps default, explicit wins. */
    assert(standby_boot_arg(1, 0, 0) == 1);
    assert(standby_boot_arg(1, 1, 0) == 0);
    assert(standby_boot_arg(1, 1, 1) == 1);
    assert(standby_boot_arg(0, 0, 1) == 0);
    assert(standby_boot_arg(0, 1, 1) == 1);

    printf("test_standbycore: ok\n");
    return 0;
}
