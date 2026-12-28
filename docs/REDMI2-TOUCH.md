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
| Report | F01 IRQ status + F11/F12 finger data (`tscore.c`) | FT reg `0x00`, 63 bytes / 10 slots (or M06 cmd `0xf9`, 5 slots); Atmel T5 messages (T9/T100) |
| Range | read from F12 control 8 / F11 control | FT: panel coordinates, button strip y 1280..1399 dropped; Atmel: T9 range / T100 xrange+yrange, maxima swapped when the orient/cfg xy-switch bit is set |

Sources: surnia `kext/msmfb/ts.c`, `shim/include/soc.h`;
`icey9527/ios-redmi2-msm8916` `xnu/patches/0151`-`0165` and
`0311-wt86047-touch-real-pins.patch` (the earlier 64/65/10/11 pins
and L10/L5 rails in 0151 were wrong; 0311 corrects them to the DTB
values above); mainline `msm8916-wingtech-wt88047.dts`
(`touchscreen@38`, IRQ 13, reset 12, `pm8916_l17`/`pm8916_l6`,
720x1280, `edt,edt-ft5506` = 10 points); downstream
`msm8916-wt88047.dts` + `ft5x06_ts.c` (`focaltech,5x06`,
name `ft6436`, family-id `0x36`, `num-max-touches` 10,
display/panel coords 720x1280, gen-vkeys panel-maxy 1400 with
button-map, hard-reset 20 ms / soft-reset 200 ms, reg `0xa3`
chip id / `0xa6` firmware / `0xa8` vendor id); Linux
`edt-ft5x06.c`, `atmel_mxt_ts.c`, `gcc-msm8916.c` (QUP5 I2C
`cmd_rcgr 0x06000`, branch `0x06020`), `pinctrl-msm8916.c`
(GPIO 18/19 `blsp_i2c5` = function 2).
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
    at +0 = M12), else reg `0xa3` chip id + `0xa6` firmware +
    `0xa8` vendor id. Chip id `0x36` is the FT6436 (FT6X36):
    generic report, 10 slots, and `0xa8` is a vendor id that
    must not go through the EDT model table (vendor `0x11`
    would read as M09, `0x59` as Evervision with swapped axes).
    Only other chip ids use that table. Plus a reg `0x00`
    header sanity check (count within the family's slots).
  - `0x4a`/`0x4b` Atmel: information block at reg `0x0000`
    (family/variant/version/build, matrix, object table),
    accepted only on CRC24 match with exactly one T5 and one
    T9-or-T100 object (report ids within one byte, T44/T5
    adjacency as in `atmel_mxt_ts.c`); report-id ranges,
    coordinate range, xy-switch and T100 TCHAUX aux offsets
    extracted.
  - Exactly one vendor must answer: `-1` none, `-2` both
    (including Atmel at both addresses), `-3` a candidate ACKed
    but a transfer or its configuration failed (retry; never
    dispatch on a guess, and an Atmel with a zero/unreadable
    range is identified but not ready). A blank FT identity
    (chip id 0) is not identification. No whitelisting of
    vendor/family bytes — raw ids are recorded in
    `struct ts_identity` for the log.
- `ts_ft_contacts()` / `ts_mxt_message()` — report parsing into
  the same `struct ts_contact` list `tscore.c` produces, so
  `tsuser.h` and `hid/` need no change. FT: all slots scanned
  (10 generic / 5 M06; UP trails the active count, count 0 means
  no fingers, at most TD_STATUS distinct active ids are believed
  so stale CONTACTs cannot phantom, all-zero and duplicate-id
  slots are skipped — unused-slot marking still to verify on
  hardware), contacts outside the panel dropped
  (capacitive-button strip; the strip record consumes its id).
  Atmel: T5 messages applied to a caller-kept slot set, drained
  while IRQ/CHG is low and emitted after every message (a press
  and release in one drain are a tap); a read shorter than the
  declared T5 payload is malformed and changes nothing; T9
  DETECT alone decides down (DETECT|RELEASE on a live slot is a
  merged re-press, returned as a restart), T100
  hover/large-touch are not touches, passive stylus keeps its
  type, unknown types are ignored, aux amplitude/area fill z/w.
  Note `hidcore`'s grip filter (z <= 60 at a side edge) is tuned
  to surnia's Synaptics z scale and must be re-checked against
  FT weight / Atmel amplitude at integration time.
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
   (vendor, addr, FT name/chip/vendor/fw or Atmel family/variant/
   version/build/objects/xy-switch/TCHAUX, slots, max_x/max_y)
   and publish it as registry properties next to the existing
   `touch-*` ones. Read `ts_ft_report_len(id.ft_fw)` bytes (63
   for the FT6436 generic report, 33 for M09/M12, 26-byte M06
   frame from cmd `0xf9`), not a fixed 33-byte five-slot report.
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
- [ ] FocalTech unit: reg `0xbb` 22 bytes, `0xa3` chip id
      (expect `0x36`), `0xa6` firmware, `0xa8` vendor byte; one
      reg `0x00` 63-byte report untouched and one per finger,
      including >5 fingers if the panel allows (count byte,
      unused-slot event/id marking in slots 5-9, coordinate
      range vs 720x1280, axis orientation, button-strip y
      values below the panel).
- [ ] Atmel unit: info block bytes 0-6 (family/variant/version/
      build/matrix/object count), full object table, T9 range +
      orient byte or T100 xrange/yrange + CFG1 + TCHAUX bytes,
      and a few T5 messages per finger (report ids,
      DETECT/RELEASE bits, T100 type/aux bytes). Whether a
      config download is needed (range zero, or no reports) —
      maXTouch parts can require one; do not write config/flash
      registers until the model is known.
- [ ] Rails as read back (L17/L6 enable + voltage), and whether
      the bootloader/LK already left them on.
- [ ] Volume-up GPIO and its polarity on this board.

Blockers: no Redmi 2 in hand for this subtask; Atmel model,
address and config requirement unconfirmed; FT6436 vendor byte,
>5-finger behaviour and unused-slot marking unconfirmed;
board-select mechanism and kext slot budget are
integration-time decisions.
