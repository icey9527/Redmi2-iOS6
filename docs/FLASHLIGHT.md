# WT88047 flashlight / camera flash (OCP8110)

Hardware: OCP8110 charge-pump LED driver, pure GPIO, no I2C/registers.
GPIO31 = EN, GPIO32 = FLASH (mainline `msm8916-wingtech-wt88047.dts`,
`compatible = "ocs,ocp8110"`, drive-strength 2, bias-disable).
Off = 0/0, torch = 1/0, flash = 1/1 pulse. Torch/flash currents are set
by board resistors (RSENSE/RSET); software has exactly one torch level.
GPIO31/32 sit inside cam.c's mapped pin window (26–35) but no camera
code drives them.

Code (branch `feat/flashlight-20270101`):
- `kext/msmio/flashcore.{c,h}` — state machine, pulse hard-capped at
  250 ms (mainline `flash-max-timeout-us` for this chip), host-tested
  (`tests/host/test_flashcore.c`, in `make test`).
- `kext/msmio/flash.c` — WT88047-only driver (stub elsewhere), started
  from `vib_start`'s WT88047 branch; kernel watchdog thread expires
  pulses even if userland dies; `CAM_STOP` forces the LED off.
- `CAM_FLASH` selector on the camera service (`camuser.h`/`camsvc.c`):
  in = mode (0 off, 1 torch, 2 pulse), pulse ms; no camera need run.
- `user/h2isp/h2isp.c` — Celestial property sets whose name contains
  Torch/Flash are forwarded to `CAM_FLASH` and logged with the exact
  key, so the first device run pins down Celestial's real property
  name (it is not in cf.h; do not guess a constant).

Log markers: `msmflash: OCP8110 ready...`, `msmflash: mode N ...`,
`msmflash: pulse expired...`.

## Device verification (in order)
1. Boot-arg `msmflash=1`: torch lights ~3 s after the kext starts,
   stays 10 s, goes out. Watch for heat / battery-voltage sag in the
   `msmbat:` lines. If nothing lights, check the `msmflash:` log line
   for en/flash readback before touching code.
2. Boot-arg `msmflash=2`: one ~200 ms bright pulse, then dark; log
   shows `pulse expired`. No reboot (charge-pump inrush on a weak
   battery is the failure to watch for).
3. Camera app: toggle flash/torch; the h2isp log prints the exact
   Celestial key (`camera 0: <key> = ...`). Confirm the LED follows,
   then replace the substring match with that exact key.
4. Kill/close the camera mid-torch: LED must go out (`CAM_STOP`).
5. Still capture with flash on: pulse timing vs exposure is not yet
   synchronised — that is the next step once 1–3 pass, not a bug here.
