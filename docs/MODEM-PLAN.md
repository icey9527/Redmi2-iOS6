# Modem: mobile network, calls, GPS

The modem is a processor of its own inside the MSM8916 (a Hexagon) with 85 MB of
memory at 0x86800000, apart from everything iOS uses. GPS runs on it too.

**State (2026-12-23): step 1 is written and has never run on the phone.** The start
code ran in an emulator with the real firmware (`tests/emu_modem.py`), and the
messages against a stand-in (`tests/host/test_ipccore.c`).

## Step 1: start it and ask questions

- `tools/modemfw.py NON-HLOS.bin fw/modem` takes the firmware out of the stock
  package. `make bootimg ... MODEM=fw/modem` appends it to the boot image (63 MB).
  Without `MODEM` nothing below happens.
- **Shim** (`shim/src/modem.c`): TrustZone takes the modem out of reset, its boot
  ROM runs `mba.mbn`, which checks the signature of `modem.mdt` and the segments.
  On screen: `modem: running (0) after N ms`. If a step fails, the modem goes back
  into reset and iOS starts as usual.
- **Kernel** (`kext/msmio/modem.c`, `ipccore.c`): opens the channel `IPCRTR` and
  answers the modem's requests for its settings (rmtfs, QMI service 14).
- **Settings:** the partitions modemst1, modemst2, fsc and fsg hold the IMEI and the
  radio's calibration. The port **never touches the originals**: it works on
  copies on the card. `tools/android/modemst.py` makes them, with the phone in
  Android with root; `sd_update.sh` puts them on the card. They are private: not
  in the repository, not in logs. Without them the modem should start, but
  probably without a network.
- Log (`msmmdm:`): the list of services, SIM state, registration, signal, number of
  satellites (5 minutes of searching, then GPS off). Never the phone's or SIM's
  numbers, the operator, the cell or the position.

## Step 2: iOS sees the network

CommCenter talks QMI to the 4S's modem (Qualcomm MDM6610), the protocol this modem
speaks as well. In the 4S the messages go over USB (AppleBasebandPDP), wrapped
in QMUX. Ours needs a kernel driver that offers CommCenter the same interface and
passes messages on to the IPC router. Not yet looked into: what the interface looks
like, which messages CommCenter sends that this modem does not know, and its checks
of the modem's firmware and the activation.

## Step 3: calls and data

- Calls: the voice is carried between the modem and the sound hardware by the
  audio side of the same processor (APR over SMD: CVD/CVP/CVS). Needs the earpiece too.
- Data: a network interface over BAM-DMUX.

## Step 4: GPS in iOS

locationd's GPS code expects the 4S's modem as well; positions from QMI service 16
(LOC) have to reach it, or a location provider of our own.

## 2027-01-01: layout guard, read-only shadow, stage markers (not run on device)

`feat/modem-20270101`, based on `debug/ios6` 6d221e9. Host tests only;
nothing below has run on the phone. The PAS cmd 10 reset already goes
through the Legacy buffered SCM (`pil_legacy_call`, the form WCNSS/SMP
proved on this TZ); this batch makes the first modem run separable
from the WCNSS memory question and from the settings copies.

- **Layout guard** (`kext/msmio/modemcore.c`, shared shim/kext/host):
  the modem's reserved span `0x86800000+0x5500000` contains the WT88047
  WCNSS region `0x8b600000+7MiB`, and `wcnss_stage()` runs *before*
  `modem_start()`. The shim now logs the image's real span every boot
  (`modem: probe span ... layout=%x`) and checks every segment: one
  reaching the WCN region (incl. `WCN_NV`/`WCN_NET`), leaving the MSS
  span, or a staging/shm overlap refuses the start with `-10
  layout-guard` instead of copying over the staged Wi-Fi firmware.
  A span ending past `0x8b600000` through a hole is fine — the check
  is per segment, not per span.
- **WCN migration: not done, on purpose.** Moving WCN to `0x8be00000`
  still needs its prerequisites first (wcnss.mdt SEG_RELOC bit 27 on
  every PT_LOAD, firmware span ≤ 6 MiB so it clears pstore/kernel,
  `WCN_NV` relocation, memmap reservation, host fixtures) — the full
  checklist is in `feat/power-usb-modem-20270101`'s MODEM-PLAN. If the
  probe log shows `layout` bit 0 set, that checklist is the next job;
  if it shows 0, modem and Wi-Fi can coexist as-is.
- **rmtfs read-only shadow** (kext): writes to the settings copies now
  land in a 64-sector RAM cache, read back within the boot, gone at
  reboot; the copies on the card (and always the original partitions)
  are not written. Counters ride the existing settings log line
  (`shadow W writes H hits E evictions`). Evictions climbing means the
  cache is too small — believe that before believing registration.
  Flip `FS_SHADOW` to 0 in `kext/msmio/modem.c` only after registration
  works and the copies are snapshotted. `tools/android/modemst.py` now
  also verifies whole-sector sizes and prints a SHA-256 prefix per copy
  (contents and full hashes stay private), and its on-phone temp file
  is 0600, not 0644.
- **Stage markers**: shim failures name their gate
  (`modem: not started (-4 tz-reset)`, `-6 pbl-status`, `-10
  layout-guard`, …) and the reset-back call is logged; the kext logs
  `msmmdm: stage shim-did-not-start`, `stage channel-open`, and
  `stage services mask=.. missing=..` (1 DMS, 2 NAS, 4 UIM, 8 rmtfs,
  16 LOC) once the service list settles.

### First device run: read the log in this order

1. `modem: probe span ... layout=0` — else stop; bit 0 = WCN overlap
   (migration checklist), bit 1 = segment escapes MSS, bit 2/3 =
   staging/shm layout broke. No `probe` line at all = the boot image
   carried no modem firmware (`MODEM=fw/modem` missing) or the .mdt
   was rejected earlier (`modem: bad .mdt`).
2. `modem: TZ reset leg 0(0:..) 0(0:..)` — both calls 0. Non-zero here
   is SCM/TZ refusal, before clocks and MBA; do not debug MBA yet.
3. `modem: boot ROM 1`, `mba 1 or 2`, `header check 3`,
   `firmware check 4`, `modem: running (0 running)`. Stuck at
   `pbl-status` with TZ reset clean points at clocks/vote/supply
   (GCC cfg/bimc, vote bit 7, RPM proxy votes), not SCM format.
4. `msmmdm: stage channel-open` then `stage services mask=1f
   missing=00`. Channel missing after `running` = SMD/IPCRTR side
   (edge/host, SMEM), not PIL. A missing bit names the service.
5. Settings line: sectors read > 0, shadow writes counted, evictions
   0. Then SIM/registration/signal lines as before. First run without
   the copies at all is still a valid smoke test (modem up, probably
   no network) and separates PIL from EFS.
6. Wi-Fi still scans after a modem run — the regression the layout
   guard exists to prevent. If Wi-Fi died, the guard log is the first
   thing to re-read.

Still open after step 1, unchanged: CommCenter QMUX interface (step 2),
APR voice + BAM-DMUX data (step 3), GPS to locationd (step 4,
`feat/gps-20270101`).
