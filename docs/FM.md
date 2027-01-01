# WT88047 FM radio: hardware exists, probe first

## Verdict: yes, there is FM hardware
- WCN3620 is a WLAN + Bluetooth + **FM** part: worldwide FM band
  76–108 MHz, 50 kHz spacing, RDS/RBDS, headset lead as antenna
  (Qualcomm WCN3620 design guidelines LM80-P0436-25 / device spec
  LM80-P0436-33).
- Mainline `msm8916-wingtech-wt88047.dts` enables the radio as
  `&wcnss_iris { compatible = "qcom,wcn3620"; }`.
- Redmi 2 (wt88047) specifications list "Stereo FM radio".
- Android drives this as Iris FM over the SMD channel **APPS_FM** on
  the WCNSS edge (`radio-iris-transport.c`:
  `smd_named_open_on_edge("APPS_FM", SMD_APPS_WCNSS, ...)`), the same
  edge/firmware this port already runs for Wi-Fi and Bluetooth
  (`APPS_RIVA_BT_CMD` etc. in `kext/msmaudio/wcnss.c`).

## What this branch does (feat/fm-20270101)
Probe + skeleton only, deliberately:
- `kext/msmaudio/fmcore.{c,h}` — band/grid/tune bookkeeping,
  host-tested (`tests/host/test_fmcore.c`, in `make test`).
- `wc_fm_probe()` in `kext/msmaudio/wcnss.c`, gated by boot-arg
  **`msmfm=1`** (default off; Wi-Fi/BT bring-up untouched): after
  Bluetooth starts, look up APPS_FM (5 s), open it, listen 2 s for
  unsolicited data, log everything to ramoops as `WCNSS: FM: ...`.
- No Iris commands are sent. The vendor command set this firmware
  answers and the FM audio path into the PM8916 codec are not
  verified; guessing HCI at the running radio risks Wi-Fi/BT.

## Device verification / next steps
1. Headphones plugged in (antenna), boot with `msmfm=1`, read the
   ramoops log: `FM: APPS_FM channel found` + `open` is the gate.
   `no APPS_FM channel` would mean this firmware build omits FM —
   then stop; the hardware conclusion above would not be usable.
2. Confirm Wi-Fi scan + Bluetooth still work in the same boot.
3. Only then: port the Iris command sequence from
   radio-iris.c (enable, tune, seek, RDS) behind the same boot-arg,
   one command at a time with response logging.
4. FM audio routing into the codec (internal FM path vs. analog) and
   a control surface (iOS 6 has no FM UI; a small app/daemon or
   boot-arg tuning first) are separate steps after 3.
