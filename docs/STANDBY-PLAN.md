# WT88047 screen-off standby drain

State: code complete on `feat/standby-power-20270101`, **not yet verified
on the phone**. Nothing here is merged to `debug/ios6`.

## Ground rule

There is still no true suspend, by design: `surnia_hidd` holds
`NoIdleSleepAssertion` because there is no wake path (2026-12-22: real
sleep = buttons dead). **Do not remove that assertion** until a
power-key/RTC wake path plus resume (panel, touch, clocks, WCNSS) is
proven. Everything below only makes the awake-but-dark machine cheaper.
Expected result is tens of mA, not the stock Android few mA; a full
2200 mAh battery dying overnight (~275 mA average) should become
multi-day standby, not a week.

## What was already done on debug/ios6 (not re-done here)

- DSI panel off: `RequestPowerChange 0 -> bl_power(0) ->` display-off
  (0x28) + sleep-in (0x10), wake reverses it; 5 stable cycles on device.
- DVFS 998 -> 400 MHz after 1 s of darkness; camera probe rails
  (L2/L10) and capture rails are switched back off after use
  (`wt88047.c`, `camsvc.c sensor_power(0)`; L6/L17 are shared and
  deliberately never switched).

## What this branch adds

Policy is pure logic in `shim/include/standbycore.h`, host-tested by
`tests/host/test_standbycore.c`.

1. **Vsync gate** (`kext/msmfb/fb.c`): while the display is known
   asleep the 60 Hz vsync timer does not re-arm, so QuartzCore stops
   rendering unseen frames; `fb_power_change` re-arms on wake.
2. **Brightness-0 panel sleep** (`kext/msmfb/ts.c`): writing brightness
   0 is a screen-off path separate from `RequestPowerChange`; it now
   also sends DSI sleep-in (previously backlight only, panel kept
   scanning). Idempotent with `bl_power`.
3. **Touch/button polling 8 ms -> 40 ms while dark** (`ts.c`): buttons
   every dark tick (wake latency < ~80 ms), touch report on attention
   (capacitive Home) or every other tick. Awake timing unchanged.
4. **Battery/LED polling 2 s -> 5 s awake / 15 s dark**
   (`kext/msmaudio/hw.c`).
5. **GPU power collapse** (`kext/msmaudio/gpu.c`, `gpusvc.c`): after
   60 s of sustained darkness and with every fence retired, the CP is
   halted, branches gated and OXILI_GDSC collapsed; wake re-runs
   power/clock/CP init. Submits while collapsed are refused and
   counted, never touching the dead GDSC. Default on;
   `gpu_standby=0` boot-arg disables. MX/CX corner votes are left in
   place (shared rails). Wake is noticed by the battery thread, so
   worst case the GPU returns up to 15 s after the panel lights
   (CPU soft-draw covers the gap; SurniaGL is not entering yet
   anyway). **First device test: lock 2 min, unlock, look for
   `msmgpu: standby collapse ... pwr_on=0` then
   `msmgpu: standby wake ok`, and confirm rendering still works.**
   `standby wake FAILED` leaves the GPU down by design (no hang).
6. **DVFS low-voltage point default on** (`kext/msmio/wt88047.c`):
   400 MHz now steps S2 1.15 V -> 1.05 V (the OPP's rated voltage)
   without needing `dvfs_svs=1`; `dvfs_svs=0` disables. Ordering
   (raise before boost, drop after slowdown) and the
   hold-400-on-failed-raise fallback are unchanged.

Not touched, deliberately: WCNSS power save (separate work; measure
with Wi-Fi/BT off as a control), surniamon (debug tool; stop it for
clean overnight numbers or accept its cost), CPU power collapse /
RPM sleep votes (needs the wake path first).

## How to measure (overnight A/B, one variable at a time)

Battery is 2200 mAh, so `%/hour x 22 = average mA`. Record start/end
percent **and** mV (the percent is a linear voltage map, 3400-4350 mV;
mV slope is the honest signal), plus the exact dark duration.

1. Baseline first if possible: current build, full charge, screen off,
   unplugged, Wi-Fi/BT state noted, 8 h. Note `msmbat:` lines and
   `/private/var/surnia-mon.txt` / `surnia-kmsg.txt` tails.
2. This branch, same conditions. Expect the kmsg to show
   `RequestPowerChange ... -> 0`, `msmdvfs: 400 MHz ... svs=1`,
   `msmgpu: standby collapse ... pwr_on=0`, and no vsync-driven
   rendering in the mon CPU deltas.
3. Attribute the savings with the off switches, one night each:
   `gpu_standby=0`, then `dvfs_svs=0`. A 1 h dark test at a known
   start mV is a usable quick version (expect ~1-3 %/h if this works;
   the old behaviour was ~12 %/h).
4. Controls worth one run each: airplane mode / Wi-Fi+BT off (WCNSS
   share), surniamon stopped (debug overhead share).
5. Wake checks every morning: power/Home wake latency, touch alive,
   `standby wake ok`, no `submit while in standby collapse` spam,
   percent/LED state correct within 15 s.

Success criterion: <= ~2 %/h dark (<= ~45 mA average) with all wake
checks passing. Anything above that, the mon/kmsg tails say which
source is left (WCNSS and daemon wakeups are the expected remainder).

## Unverified / honest limits

- Nothing here has run on the phone yet; host tests cover only the
  policy decisions. GPU collapse/wake and SVS-at-1.05 V are the two
  items that can regress wake behaviour, hence both have boot-arg
  off switches and explicit log lines.
- `wt88047.c` is not in the cloud Makefile's `IO_C`; the local
  packaging must pick up the `dvfs_svs` default change (no new files
  or symbols on that side).
