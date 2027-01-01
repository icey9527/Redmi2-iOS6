# WT88047 true shutdown / restart

State: code complete on `feat/true-shutdown-20270101`, **not yet verified
on the phone**. Nothing here is merged to `debug/ios6`.

## The chain (and where it can stall)

```
slide to power off
  -> SpringBoard powerDown
  -> launchd tears down userland (SIGTERM, then SIGKILL after ExitTimeOut)
  -> launchd calls reboot(RB_HALT)          [sync/unmount: here and in XNU]
  -> PEHaltRestart(kPEHaltCPU = 0)          [arms a 30 s timeout]
  -> IOPMrootDomain driver notification     [systemWillShutdown, leaf to root]
  -> gPlatformExpert vtable +0x374          [haltRestart]
  -> wt_halt_restart (kext/msmio/wt88047.c)
       ENTER log + blue AW2013 latch
       backlight off (MPP4)
       re-arm PM8916 PON type + readback verify (poncore.h)
       PS_HOLD (0x004ab000) = 0, forever
  -> PM8916 cuts power (shutdown) or hard-resets (restart/panic)
```

Restart is the same chain with `kPERestartCPU = 1` (panic restart is 4);
both arm PON hard-reset (7) instead of shutdown (4). Unknown PE types
arm shutdown and are logged raw, so a surprise type can never become a
reboot loop.

Sync/unmount deliberately do **not** happen in `wt_halt_restart`: by the
time `haltRestart` runs, userland is gone and filesystems are already
unmounted (that is what the notification phase waits for). Doing file
I/O or taking filesystem locks in the callback could only hang the one
path that must never return. If the SD rootfs comes up dirty after a
slide-to-power-off, the bug is upstream (launchd not finishing), not in
the callback.

## What changed vs debug/ios6

- PON arming is one pure-logic plan (`kext/msmio/poncore.h`, host-tested
  by `tests/host/test_poncore.c`): masked RMW, clear-enable → wait →
  type → enable, revision-0 enable-bit location handled for **both**
  shutdown and restart. (The old restart path wrote CTL2
  unconditionally; WT88047's PM8916 is rev 3, so that was latent, not
  the device bug.) The callback re-arms and **readback-verifies**,
  retries once, then drops PS_HOLD regardless.
- Double ENTER marker: `msmwt: ENTER halt type=...` log plus a latched
  blue AW2013 LED (state 3, otherwise unused; the battery thread cannot
  repaint over it). `wt88047_aw2013_set_state` is now in
  `IO_AUDIO_SYMS` so the msmio link actually resolves it.
- Hook installation retries from the DVFS loop until it succeeds, and
  logs vtable `want` vs `now` readback (`ok=1` expected). The old
  one-shot install silently left no power-off path if the PS_HOLD
  mapping or `gPlatformExpert` was not ready 4 s after boot.
- If PS_HOLD is dropped and the PMIC ignores it, the callback logs
  `still alive 2000/5000/15000ms after PS_HOLD drop` instead of
  freezing silently. It never returns to the caller.

## On-device test (in order; each result is decisive)

1. Boot log: expect
   `msmwt: PE halt hooked ... ok=1 pon_rev=3 armed=1 ctl=04/80`.
   `ok=0` = vtable entry form problem; no line at all = hook never
   installed (look for the retry/deferred lines).
2. Slide to power off, USB **unplugged**:
   - Blue LED + power cut = done. (With USB plugged in, the PMIC may
     immediately re-power into bootloader/off-mode charging via
     CBLPWR; that is hardware behaviour, not a failed shutdown. There
     is no PON register for iPhone-style black-screen charging; that
     would be bootloader work.)
   - Blue LED, screen dark, still powered after 15 s = PS_HOLD/PON
     problem; check the `still alive` and `PON armed=` lines.
   - No blue, back to a usable desktop = never reached `haltRestart`;
     the stall is in SpringBoard/launchd userland teardown (a job
     ignoring SIGTERM, e.g. one waiting on absent hardware). Do not
     add more kernel hooks for this case; find the job in the
     surniamon process list after sliding.
   - Frozen ~30 s then panic `Halt/Restart Timed Out` = a driver did
     not ack the shutdown notification; look for
     `PowerOff handler ... took ... ms` without
     `PowerOff all drivers took ... ms`.
3. Discriminator, if a root shell is available: call `reboot(RB_HALT)`
   directly. Power cut = kernel chain (notification + hook + PON +
   PS_HOLD) is fully working and any slide failure is userland.
4. Restart path: reboot from userland and confirm it comes back
   (PON hard-reset), and that a panic still restarts rather than
   powering off (boot pre-arms shutdown, panic restart re-arms hard).

## Unverified / honest limits

- Not run on the phone; host tests cover only the PON register plan.
- `wt88047.c` is not in the cloud Makefile's `IO_C` (it would duplicate
  `kmod.c`'s `kmod_info`/init symbols); the local packaging that swaps
  it in must pick up `poncore.h` (header-only, no new link unit) and
  the new `IO_AUDIO_SYMS` entry.
- Whether slide-to-power-off reaches `reboot(RB_HALT)` at all is still
  the open question from the 2026-12-31 research; this branch makes
  the answer visible (blue or not) rather than assuming it.
