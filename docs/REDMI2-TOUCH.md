# Redmi 2 touchscreen: FocalTech / Atmel multi-vendor framework

Status: probe + report-parsing framework landed as
`kext/msmfb/tsprobe.{h,c}` with host tests
(`tests/host/test_tsprobe.c`, `make test` runs them). It is **not**
linked into the kext image and does not change surnia behaviour:
`ts.c` still drives the Synaptics RMI4 part directly. Nothing here
has run on a Redmi 2. Do not flash on the strength of this file.

## Why surnia's driver does not carry over

| | surnia (Moto E2) | Redmi 2 (wt86047/wt88047) |
|---|---|---|
| Controller | Synaptics RMI4 ("DSX"), F11/F12 | FocalTech `focaltech,5x06` (FT6436 in the downstream DTB) **or** Atmel maXTouch, per unit |
| I2C | BLSP1 QUP2 `0x78b6000`, addr `0x20` | BLSP1 QUP5 `0x78b9000`, addr `0x38` (FT) or `0x4a`/`0x4b` (Atmel) |
| SDA/SCL | GPIO 6/7, function 3 | GPIO 18/19, function 2 |
| Reset / IRQ | GPIO 20 / 21, active low | GPIO 12 / 13, active low, IRQ falling edge |
| Rails | PM8916 L16 3.1 V | PM8916 L17 2.85 V (VDD) + L6 1.8 V (IOVCC) |
| Panel | 540x960 | 720x1280 |
| Report | F01 IRQ status + F11/F12 finger data (`tscore.c`) | FT reg `0x00` (or M06 cmd `0xf9`); Atmel T5 messages (T9/T100) |
| Range | read from F12 control 8 / F11 control | FT: panel coordinates; Atmel: T9 range / T100 xrange+yrange |

Sources: surnia `kext/msmfb/ts.c`, `shim/include/soc.h`;
`icey9527/ios-redmi2-msm8916` `xnu/patches/0151`-`0165` and
`0311-wt86047-touch-real-pins.patch` (the earlier 64/65/10/11 pins
and L10/L5 rails in 0151 were wrong; 0311 corrects them to the DTB
values above); mainline `msm8916-wingtech-wt88047.dts`
(`touchscreen@38`, IRQ 13, reset 12, `pm8916_l17`/`pm8916_l6`,
720x1280); Linux `edt-ft5x06.c`, `atmel_mxt_ts.c`,
`gcc-msm8916.c` (QUP5 I2C `cmd_rcgr 0x06000`, branch `0x06020`).
The Atmel supplier is documented for the Redmi 2 (parts-provider
lists) but no Atmel node/driver exists in either repo yet, and its
exact maXTouch model on this board is unconfirmed — hence probing
by chip id instead of assuming.

## Framework (`tsprobe.h`)

- `struct ts_board` — wiring per board (`ts_board_surnia`,
  `ts_board_redmi2`): QUP base/clocks, pins, rails, panel,
  reset/boot timing. Caller owns power (RPM LDO vote, as
  `ts_ldo_on()`/`rpm_ldo_on()`), pin mux, reset pulse and QUP
  clocks (`qup_open()`), exactly as `ts_bringup()` does today.
- `ts_probe(i2c, ctx, board, &identity)` — reads a chip id at
  each candidate address over a caller-supplied I2C function
  (`qup_xfer` in the kext):
  - `0x38` FocalTech: reg `0xbb` name (`EP0` at +1 = EDT M06,
    at +0 = M12), else reg `0xa6` firmware id + `0xa8`
    model/chip id (M09 model set, Evervision `0x59` axis swap,
    else generic), plus a reg `0x00` header sanity check.
  - `0x4a`/`0x4b` Atmel: information block at reg `0x0000`
    (family/variant/version/build, matrix, object table),
    accepted only on CRC24 match with T5 + T9-or-T100 objects;
    report-id ranges and coordinate range extracted.
  - Exactly one vendor must answer: `-1` none, `-2` both.
    No whitelisting of model/family bytes — raw ids are recorded
    in `struct ts_identity` for the log.
- `ts_ft_contacts()` / `ts_mxt_message()` — report parsing into
  the same `struct ts_contact` list `tscore.c` produces, so
  `tsuser.h` and `hid/` need no change. FT: all 5 slots scanned
  (UP trails the active count; unused slots must be marked
  reserved by firmware — verify on hardware). Atmel: T5 messages
  applied to a caller-kept slot set, drained while IRQ/CHG is low.
- Interrupt: unchanged model from `ts.c` — poll IRQ GPIO in the
  touch thread (4 ms / 2 ms after a report). FT is read on IRQ
  low and while a contact lasts (final UP); Atmel is drained
  until CHG releases. A real GIC interrupt remains the existing
  TODO in `ts.c`, for both boards.

## Integration steps (not done)

1. Board select at bring-up (how the port knows it is a Redmi 2
   is another subtask's call); `ts_bringup()` parameterised by
   `struct ts_board`: pins, QUP5 clocks, L17+L6 RPM votes,
   reset 20 ms low / 300 ms boot wait.
2. `ts_probe()` with a `qup_xfer` adapter; log the full identity
   (vendor, addr, FT name/model/fw or Atmel family/variant/
   version/build/objects, slots, max_x/max_y) and publish it as
   registry properties next to the existing `touch-*` ones.
3. Dispatch the report loop on `identity.vendor`; keep buttons
   (power/volume) as they are — note Redmi 2 volume-up GPIO
   differs from surnia's 107 and must be confirmed from its DT.
4. Link `tsprobe.c` into the kext (`KEXT_C` + `KEXT_SMALL` in
   the Makefile) only when 1-3 land, and check the prelinked
   slot size (`0xe000`) then; until then it is host-test only so
   surnia's image cannot grow or change behaviour.
5. Suspend/resume per vendor (FT power mode reg `0xa5`, Atmel
   T7) with display power, mirroring the existing F01 TODO.

## Read on a real Redmi 2 before trusting any of this

Record verbatim, per unit (model number / wt86047 vs wt88047):

- [ ] Which address ACKs on QUP5 after L17+L6 on, reset pulse:
      `0x38`, `0x4a`, `0x4b`, or none; IRQ GPIO 13 level before/
      after reset and on touch.
- [ ] FocalTech unit: reg `0xbb` 22 bytes, `0xa6` 2 bytes,
      `0xa8` model byte; one reg `0x00` 33-byte report untouched
      and one per finger (count byte, unused-slot event/id
      marking, coordinate range vs 720x1280, axis orientation,
      capacitive-button area below the panel if any).
- [ ] Atmel unit: info block bytes 0-6 (family/variant/version/
      build/matrix/object count), full object table, T9 range or
      T100 xrange/yrange, T100 TCHAUX byte if T100, and a few T5
      messages per finger (report ids, DETECT/RELEASE bits).
      Whether a config download is needed (range zero, or no
      reports) — maXTouch parts can require one; do not write
      config/flash registers until the model is known.
- [ ] Rails as read back (L17/L6 enable + voltage), and whether
      the bootloader/LK already left them on.
- [ ] Volume-up GPIO and its polarity on this board.

Blockers: no Redmi 2 in hand for this subtask; Atmel model and
config requirement unconfirmed; FT6436 `0xa8` model byte and
unused-slot marking unconfirmed; board-select mechanism and
kext slot budget are integration-time decisions.
