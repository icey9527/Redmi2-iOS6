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

## WCNSS memory migration — checklist only (not done, 2027-01-01)

WT88047 WCNSS firmware is linked at `0x8b600000..0x8bc01000`
(`kext/msmaudio/wcnsscore.h`), inside the modem's reserved span
(`0x86800000+0x5500000`). If the modem image really reaches it — the shim
now logs `modem: probe span ... overlap=` every boot — one of them must
move. Moving WCN to `0x8be00000` is **not** in this batch; prerequisites
and the full change list, in order:

1. Parse the local `wcnss.mdt` PT_LOAD flags: relocation is only allowed
   when segments carry SEG_RELOC (flags bit 27); `wcn_plan` refuses a
   moved base otherwise, and TZ PAS mem_setup would too. No reloc bit =
   migration impossible; shrink `MSS_MEM_SIZE` instead if the modem span
   (probe log) allows.
2. Check the firmware span `p.size`: `0x8be00000+6MiB=0x8c400000` is
   pstore and `+7MiB` is the kernel, so `WCN_MEM_SIZE` must become
   6 MiB; a span over 6 MiB does not fit at the new base.
3. If both pass: `wcnsscore.h` base/size, `WCN_NV` out of the old region
   (below pstore, after confirming pstore's real occupancy; `WCN_NET`
   follows), host-test fixtures in `tests/host/test_wcnsscore.c`, and
   confirm the shim memmap/DT reservation covers the new region so the
   kernel never allocates it as RAM. `shim/src/wcnss.c` goes through the
   macros; `shim/src/modem.c` needs only its comment updated.
4. Verify: host tests, then Wi-Fi only on device (mem_setup returns 0,
   WCNSS_CTRL version sane), then modem + Wi-Fi together. Any non-zero
   mem_setup = roll the base back.
