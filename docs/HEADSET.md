# WT88047 headset jack (PM8916 MBHC + GPIO8/GPIO117)

Hardware: detection is in the PM8916 analog codec's MBHC block — no
TLMM GPIO. Output wiring (mainline `msm8916-wingtech-wt88047.dts`):
speaker amp on HPH_R behind GPIO117, headphone jack behind the GPIO8
analog switch ("routes audio to headphone jack or nowhere"). Both
share HPH_L/HPH_R, so exactly one of GPIO8/GPIO117 may be on.
Codec DTS parameters: `micbias1-ext-cap`, `micbias-lvl=2800`,
`mbhc-vthreshold-low/high=<75 100 120 180 500>`,
`hphl-jack-type-normally-open`.

Before this branch, `jack_start()` was compiled but never called on
WT88047 (`vib.c` called it only in the surnia branch, and it waited on
the sensor hub's `jack_hub`, which nothing sets here): plugging in
headphones did nothing, and GPIO8 stayed 0 from `hw.c` init.

Code (branch `feat/headset-20270101`):
- `kext/msmio/jackcore.{c,h}` — MBHC register map, setup values from
  mainline `pm8916_wcd_setup_mbhc()` with WT88047's NO-type HPH_L,
  button decode (RESULT_1 0x0/0x1/0x3/0x7/0xf = BTN_0..4), debounced
  insert/remove state machine, 3/4-pole heuristic. Host-tested
  (`tests/host/test_jackcore.c`, in `make test`).
- `kext/msmio/jack.c` WT88047 half — MBHC setup, 100 ms poll of
  INT_RT_STS (0xf010), route switching (mute → GPIO117 off → RX1=left/
  RX2=right → HPH_L DAC/PA on → GPIO8 on; reverse restores RX2 mono +
  GPIO117), `audio_jack()` so iOS moves its route/volume to
  Headphones. Surnia's sensor-hub path is unchanged.
- Boot-arg `msmjack=1` forces the headphone route, `=2` forces
  speaker, bypassing detection — separates routing bugs from
  detection bugs on the bench.

Not done yet, deliberately: headset-mic capture switching (mic.c owns
the ADC path; needs the 4-pole result wired in after detection is
verified), line-control buttons into iOS (decoded and logged; no HID
injection path from this kext yet), SPMI interrupt instead of polling.

Log markers: `msmjack: MBHC setup: ...`, `msmjack: MBHC rt_sts ...`,
`msmjack: headset inserted/removed`, `msmjack: wt88047 route: ...`,
`msmjack: headset button N pressed/released`.

## Device verification (in order)
1. `msmjack=1` with headphones plugged in before boot: stereo in the
   headphones, speaker silent, iOS shows Headphones route. Then
   `msmjack=2`: speaker back. This validates routing alone.
2. Normal boot, plug in while music plays: log shows rt_sts switch bit
   change, `headset inserted`, route flips, speaker stops. Unplug:
   reverse. If rt_sts never changes, detection setup (DET_CTL_1/2,
   MBHC clock bit) is the suspect — the setup readback line is first.
   If rt_sts bit7 pulses instead of holding a level, polling must
   switch to edge counting on ins_rem bits (jackcore already logs raw).
3. 3-pole vs 4-pole: log line must match the plug used.
4. Line-control buttons: each press/release logs a button number;
   centre button should be 0. Wrong numbers = threshold table order.
5. Volume buttons while on headphones move headphone level only
   (audio.c ID_PHONES path), and unplugging restores speaker level.
