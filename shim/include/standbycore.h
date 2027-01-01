/*
 * Screen-off standby policy, as pure logic (host-tested in
 * tests/host/test_standbycore.c; used by kext/msmfb/fb.c, ts.c,
 * kext/msmaudio/hw.c and kext/msmio/wt88047.c).
 *
 * Context: there is no true suspend on this port yet, and there must
 * not be one by accident -- surnia_hidd holds NoIdleSleepAssertion
 * because there is no wake path (2026-12-22: real sleep, buttons
 * dead). Everything here only makes the awake-but-dark machine
 * cheaper: slower polling, no vsync timer, GPU power collapse after
 * sustained darkness, the 400 MHz DVFS point at its rated voltage.
 * Removing the assertion is a separate, later step that needs a
 * proven power-key/RTC wake path first.
 */
#ifndef STANDBYCORE_H
#define STANDBYCORE_H

#include <stdint.h>

/* Touch/button thread period. Awake keeps the proven 8 ms (125 Hz
 * touch); dark only has to notice a power/home/volume press, and
 * 40 ms keeps wake latency under ~80 ms while cutting wakeups 5x. */
static inline unsigned standby_ts_poll_ms(int display_on)
{
    return display_on ? 8u : 40u;
}

/* Battery/LED thread period. Percent and charge state do not need
 * 2 s freshness; dark, 15 s still bounds LED/percent staleness. */
static inline unsigned standby_bat_poll_ms(int display_on)
{
    return display_on ? 5000u : 15000u;
}

/* Should the vsync timer be armed? Never while the display is known
 * to be asleep: a 60 Hz timer keeps QuartzCore rendering frames
 * nobody sees, all night. Unknown power state arms (boot behaviour
 * unchanged); fb_power_change re-arms on wake. */
static inline int standby_vsync_should_arm(int power_known, uint32_t power_state,
                                           int any_client)
{
    if (!any_client)
        return 0;
    if (power_known && power_state == 0)
        return 0;
    return 1;
}

/* GPU power collapse: only after sustained darkness (a brief lock
 * should not pay a CP re-init on wake) and only when every submitted
 * fence has retired. `enabled` is the gpu_standby boot-arg. */
#define STANDBY_GPU_OFF_AFTER_MS 60000u
static inline int standby_gpu_should_off(int enabled, unsigned dark_ms, int gpu_idle)
{
    return enabled && gpu_idle && dark_ms >= STANDBY_GPU_OFF_AFTER_MS;
}

/* Boot-arg override semantics for default-on standby features
 * (dvfs_svs, gpu_standby): absent keeps the default, an explicit
 * value wins, so `dvfs_svs=0` / `gpu_standby=0` is the A/B off switch
 * for overnight drain comparisons. */
static inline int standby_boot_arg(int default_on, int parsed, int value)
{
    return parsed ? (value != 0) : default_on;
}

#endif /* STANDBYCORE_H */
