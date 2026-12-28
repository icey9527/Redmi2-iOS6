# Redmi 2 touchscreen: kext link-in plan and HID verification ladder

Status: plan only, on branch `debug/ios6-touch` (from `debug/ios6`).
Nothing here is linked into the kext image yet, nothing has run on a
Redmi 2, and surnia behaviour must not change. Companion to
`docs/REDMI2-TOUCH.md` (probe/parser framework, `kext/msmfb/tsprobe.{h,c}`,
host tests only) — this file covers how that framework gets linked in,
how contacts reach backboardd, and how each layer is proven on hardware
before the next is trusted. fastboot boot only; do not flash.

Hardware recap (wt88047): FocalTech FT6436 at I2C `0x38` or Atmel
maXTouch at `0x4a`/`0x4b`, per unit, on BLSP1 QUP5 `0x78b9000`,
SDA/SCL GPIO 18/19 function 2, reset GPIO 12, IRQ GPIO 13, both active
low (IRQ falling edge), PM8916 L17 2.85 V VDD + L6 1.8 V IOVCC,
panel 720x1280, logical iOS canvas 640x1136 upscaled at scanout.

## The HID decision: keep the userspace daemon, no kernel HID service

Surnia already injects touch the iOS 6 way, and Redmi 2 should reuse it
unchanged in shape:

```
FT6436 / Atmel --I2C--> MSMTouch kext (ts.c thread, poll IRQ GPIO)
  -> struct mts_report queue (16 deep, tsuser.h, selector MTS_SEL_READ)
  -> hid/surnia_hidd.c: hidcore diff -> one hand digitizer event with
     appended finger events (IOHIDEventCreateDigitizerEvent /
     ...FingerEvent, index = slot+1, identity = slot+2,
     RANGE/TOUCH/POSITION/IDENTITY masks, x/y 0..1)
  -> IOHIDEventSystemClientDispatchEvent -> backboardd -> SpringBoard
```

Why not a kernel `IOHIDEventService` with a private event queue (the
shape some iOS 7 ports use, 28-byte header + 88-byte digitizer events)?
That wire format is iOS 7's; iOS 6.1.3's plug-in UUID, user-client
selectors and event serialisation would have to be measured from the
6.1.3 cache before a single byte could be trusted, and getting it wrong
fails silently inside backboardd. The daemon path needs no wire format
at all: it calls the same public constructors backboardd itself reads
(digitizer fields 5-10, 0x14), and it is already proven on 6.1.3 on
surnia, including the listener thread that shows which events
backboardd declined. Buttons stay separate consumer-page keyboard
events from the same daemon (power `0x30`, vol-up as Home `0x40`,
vol-down `0xea`); the driver reports down/up only — double-tap and
multitasking gestures are SpringBoard's call, never synthesised.

So "touch link-in" is exactly three joins, no new HID code:

1. kext: board-parameterised bring-up + `ts_probe()` + vendor dispatch
   into the existing `mts_report` queue;
2. geometry: registry properties so `hid_map()` normalises 720x1280
   sensor coordinates onto the 640x1136 canvas (below);
3. calibration: grip-filter / pressure / radius scales re-measured for
   FT weight and Atmel amplitude instead of Synaptics z.

## Geometry contract (the silent-failure risk)

`hid_map()`: `fx = (crop_x + x * panel_w / max_x) / disp_w` clamped to
0..1, `fy = y / max_y`. `disp_w`/`panel_w`/`crop_x` come from AppleCLCD
registry properties `display-width` / `panel-width` / `crop-x`
(surnia: 640/540/48 — a 540-wide panel showing columns 48..587 of a
640-wide frame).

For Redmi 2 the whole panel shows the whole canvas, so the only
correct triple is **display-width = panel-width, crop-x = 0** (e.g.
640/640/0), giving `fx = x / max_x`. If `panel-width` is published as
the physical 720 while `display-width` stays 640, `fx` reaches 1.125
at the right edge and clamps: roughly the rightmost 11% of the panel
becomes a dead strip where every touch reports x = 1.0, and hit-testing
near the right edge is wrong everywhere else by up to 12.5%. This must
be checked in the hidd log line (`frame %u wide, panel shows columns
%u-%u`) on the first boot with a display, before blaming the touch
driver for edge misses. `fy` needs no contract: sensor `max_y` is
1279 (FT) and the button strip y 1280..1399 is already dropped in the
parser, so the canvas bottom is the panel bottom.

## Staged link-in (each step independently revertible)

Board select is still an open decision; until it is made, gate every
step below on an explicit boot-arg (default: surnia, byte-identical
behaviour). Do not auto-detect the board from touch ACKs — a surnia
with a dead controller and a Redmi 2 would be indistinguishable.

1. **Adapter + probe-only boot.** Add the `ts_i2c_fn` adapter over
   `qup_xfer()`. Note the shapes differ: `tsprobe.h` wants
   write-register-then-read in one call; `qup_xfer()` with `r != NULL`
   ignores `w` entirely (pure read), so the adapter is two transfers —
   write-only, then read-only, STOP between, exactly as `rmi_read()`
   does today. Parameterise `ts_bringup()` by `struct ts_board`
   (pins, QUP base/clocks, LDO votes, reset 20 ms low / 300 ms boot
   wait for Redmi 2 vs surnia's 10/200 ms), read back GPIO 18/19 mux
   and IRQ/reset config after writing them (a mux the bootloader left
   differently fails silently otherwise), then `ts_probe()` and log
   the full identity. Publish registry properties next to the existing
   `touch-*` ones: `touch-vendor`, `touch-addr`, `touch-max-x/y`,
   `touch-slots`, plus raw FT chip/vendor/fw or Atmel
   family/variant/version/build. No report loop yet: this step proves
   power, pins, clocks, reset and identity (T0/T1) with zero risk to
   the report path, and it can run before launchd exists — the log is
   the deliverable.
2. **FT report loop.** On IRQ GPIO 13 low (and while any contact is
   down, so the final UP is read), read `ts_ft_report_len(ft_fw)`
   bytes from reg `0x00` (63 for FT6436 — not a fixed 33), parse with
   `ts_ft_contacts()`, push `mts_report` with `max_x=719, max_y=1279`.
   Counters (below) on from the first build.
3. **Atmel report loop.** Drain T5 messages while CHG/IRQ stays low,
   `ts_mxt_message()` per message, push a report after *every* message
   that changes the set (a press+release inside one drain is a tap;
   pushing only the final set eats it). Watch the 16-deep queue: a
   long drain can overflow it, so count queue drops separately from
   parse rejects. No config/flash writes until the exact maXTouch
   model is read off hardware.
4. **Link into the image.** Only now add `tsprobe.c` to `KEXT_C` and
   `KEXT_SMALL` (`-Os`) in the Makefile and check the prelinked slot:
   0xe000 bytes total is tight, and this is the step that can break
   surnia by size alone. Record slot usage before/after in the commit
   message; if it does not fit, shrink (drop the EDT model table path
   if the FT6436 identity is confirmed, share the CRC24 table) rather
   than evicting another driver. Surnia boot + touch regression is the
   acceptance test for this step, not Redmi 2.
5. **Buttons + suspend/resume.** Confirm Redmi 2 vol-up GPIO/polarity
   from its DT (surnia's 107 is not evidence), keep power/vol-down on
   PMIC. FT power-mode reg `0xa5` / Atmel T7 with display power,
   mirroring the existing F01 TODO; wake must re-probe or at least
   re-read identity before trusting reports again.

I2C failure discipline at every step: a NACK on the last written byte
must not read as success (check `qup_errors()` status, not just FIFO
drain), and a stuck bus (SDA held low after a reset mid-transfer)
needs the 9-SCL-clock recovery before re-probing — log which one
happened, they look identical from "probe returned -1".

## Counters to add with step 1 (log, rate-limited)

`probe_result` (0/-1/-2/-3 + identity), `irq_lows`, `reports_read`,
`parse_rejects`, `queue_pushes`, `queue_drops`, and in hidd the
existing `dispatched` / listener-declined counts. The point is layer
attribution from one log: IRQ lows without reports = I2C/bring-up;
reports without pushes = parser; pushes without dispatched = daemon/
geometry; dispatched with listener declines = backboardd refusing;
dispatched, no declines, no highlight = coordinates/geometry.

## T0-T8 verification ladder (adapted from the HD2 iOS 6 port)

Each layer must pass before the next is interpreted. Record verbatim
on first hardware run; "it worked" without the numbers is not a pass.

| # | Layer | Observable | Pass |
|---|---|---|---|
| T0 | Controller identity | probe log: ACK address (`0x38`/`0x4a`/`0x4b`), FT reg `0xbb`/`0xa3` (expect `0x36`)/`0xa6`/`0xa8`, or Atmel info block + CRC24 | exactly one vendor, `ts_probe` = 0; -2 (both) or -3 (ACKed, failed) stops the ladder |
| T1 | Enable accepted | rails read back (L17 2.85 V, L6 1.8 V), GPIO 18/19 mux readback = func 2, reset pulse timing, first reg `0x00` header sane (count <= slots) | no NACK-as-success; idle report count 0 |
| T2 | IRQ line | GPIO 13 level idle vs touched | idle high, pulls low on touch, releases after report read (FT) / drain (Atmel) |
| T3 | Raw report | hex dump: untouched, 1 finger, 2 fingers, >5 fingers, button strip | 63-byte FT frame, count byte matches fingers, unused-slot marking recorded, strip y >= 1280 seen and dropped |
| T4 | Decode | parsed contacts in log vs finger position (corners + centre) | x 0..719, y 0..1279, orientation correct (no axis swap), slot stable while held, UP on lift |
| T5 | Kernel queue -> daemon | `queue_pushes` and hidd down/up log lines with x,y of 1000 | every tap = one down + one up, coordinates match T4 through `hid_map`, geometry log shows display-width = panel-width, crop 0 |
| T6 | backboardd consumes | hidd dispatched count rises, listener declines stay 0 for touch, dispatch not slow | events taken, not bounced to listener |
| T7 | SpringBoard hit-test | icon highlight under finger, all four corners + edges | highlight tracks finger, no dead right strip, no grip-filter eating edge taps (check z at edges vs `HID_GRIP_Z`) |
| T8 | Tap launches | tap app, scroll list, pinch if available | launch on tap (not on lift-drag), scroll follows finger without the index-0 stall, multitouch slots independent |

Pre-launchd, T0-T4 are fully testable from the kernel log alone; T5
needs hidd running; T6-T8 need backboardd/SpringBoard. Do not debug
T7 geometry before T5's log line proves the registry triple.

## Calibration unknowns (measure, do not guess)

- Grip filter: `z < 60` at a side edge is Synaptics-tuned. Record FT
  weight / Atmel amplitude for real edge taps vs palm grip; retune or
  disable per vendor. A wrong threshold eats legitimate edge touches
  (T7 failure that looks like geometry).
- Pressure `z/255` and radius `(w+1)/50`: record FT weight/area and
  Atmel aux amplitude/area ranges; clamp to sane 0..1 / radius before
  backboardd sees outliers.
- FT unused-slot event/id marking in slots 5-9, >5-finger behaviour,
  vendor byte `0xa8` on the actual unit.
- Atmel: exact model, address, whether a config download is required
  (zero range / no reports), TCHAUX presence.
- Vol-up GPIO and polarity; whether LK leaves L17/L6 on.

## Risks, ranked

1. **Kext slot overflow (0xe000)** breaking surnia at link time —
   mitigated by linking last (step 4) and measuring before/after.
2. **Geometry triple wrong** (panel-width 720) — silent 11% dead
   strip; mitigated by the T5 log check.
3. **Board-select guess** — mitigated by boot-arg gate, default surnia.
4. **Atmel needing config download** — probe succeeds, no reports;
   T2/T3 distinguish it; no config writes until model known.
5. **Grip filter / z-scale mismatch** — T7 edge taps eaten; measure
   first, per-vendor threshold.
6. **Queue overflow on Atmel drain / fast taps** — 16-deep queue,
   count drops; if real, coalesce moves but never drop down/up pairs.
7. **I2C false success / stuck bus** — status-checked errors, 9-clock
   recovery, distinct log lines.
