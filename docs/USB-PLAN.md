# USB device mode (ChipIdea) — enumeration chain-in

Status 2027-01-01 (branch `feat/usb-enum-20270101`): the driver is
**linked into msmio and starts on cable insert**, but it is **not
device-verified yet** — no claim the phone enumerates until the log
sequence below is seen on hardware and a host lists the device.
`lockdownd` itself is alive; what was missing is transport, and this
batch is the transport's first half (controller + EP0 + bulk rings).
The skeleton it builds on came from `feat/power-usb-modem-20270101`
(fc83ebb: descriptors/EP0 pure logic + host tests).

## What landed

- `kext/msmio/usbcore.h/.c` — pure logic, host-tested
  (`tests/host/test_usbcore.c`, 64 checks, in `make test`):
  descriptors (one configuration, value 3; interface 0 PTP dumb
  endpoints 0x02/0x81/0x83, interface 1 usbmux FF/FE/02 bulk
  0x04/0x85 — interface 1 is load-bearing, Windows' Apple driver binds
  `MI_01`), EP0 standard requests (everything unknown STALLs, never
  hangs), ChipIdea register map, dQH/dTD/ENDPTCTRL construction
  (dQH setup buffer at offset 40), charge-vs-data decision, and the
  usbmux frame header parse/build (big-endian mux_header
  {protocol,length[,magic,tx_seq,rx_seq]}, protocol 0 = version,
  6 = TCP-like with dport 62078 = lockdownd).
  VID/PID are macros (`USB_ID_VENDOR`/`USB_ID_PRODUCT`) defaulting to
  the values host drivers match, for local interop testing only — do
  not distribute firmware carrying another vendor's identifiers.
- `kext/msmio/usb.c` — the hardware half, a polling thread started
  from `vib_start` (both the surnia and WT88047 builds):
  - Cable sensing every 250 ms: VBUS = PM8916 `0x1310` bit1 only
    (debounced, same rule as the battery thread; `0x1309` is diag
    only), ID = TLMM GPIO110 (configured GPIO/input/pull-up).
    VBUS + ID high → gadget; VBUS + ID low → OTG/host request, gadget
    stays off, charge only; no VBUS → off. Charging is the PMIC's and
    is never touched. Boot-args: `msmusb=0` off, `msmusb=2` force
    gadget (bench debug), `msmusbfs=1` force full speed (EP0 debug
    only — bulk descriptors say 512, a full-speed host rejects them).
  - Bring-up per mainline Linux (phy-qcom-8x16-usb.c,
    phy-ulpi-viewport.c, chipidea udc.c, gcc-msm8916.c): RPM votes
    L7 1.8 V and L13 3.075 V (mic.c already votes L13 at 3.075 V for
    mic bias, inside the PHY's 3.05–3.3 V window; not raised to
    3.3 V), GCC clocks AHB `0x41008` / system `0x41004` / PHY sleep
    `0x4102c` / PHY cfg `0x41030` (AHB+system fatal, the other two
    log-only; system RCG update retried if its branch stays off),
    GCC USB_HS_BCR `0x41000` pulse, core reset, USBMODE device+SLOM,
    ULPI vendor sequence `44 6b 24 13` at `0x80`, HSPHY POR pulse at
    `+0x240`, AHBBURST/AHBMODE/GENCONFIG(/2), ULPI `0x88`/`0x96`
    session-valid bits + USBCMD bit25, OTG_CTRL peripheral bits,
    FUNC_CTRL HS/TERMSELECT/SUSPENDM, dQH list (2K-aligned DMA) into
    ENDPTLISTADDR, EP0 enabled, USBCMD.RS.
    Skipped on purpose: the GCC USB2A_PHY_BCR pulse mainline does —
    its offset is not verified for msm8916 in this tree; the POR
    pulse is the documented PHY reset. If ULPI reads come back dead,
    that BCR is the first suspect.
  - EP0: setup tripwire read, descriptors/status from usbcore,
    SET_ADDRESS applied after the status stage, SET_CONFIGURATION 3
    enables bulk (mux OUT primed 8 KiB, PTP OUT sink primed, PTP IN
    and mux IN primed on demand), bus reset clears address/config
    and logs PORTSC speed, stall on unknown requests. First 64 setup
    packets are logged verbatim.
  - Bulk: single dTD per endpoint, re-primed on completion (so the
    ChipIdea append-dTD errata does not apply; throughput is capped
    by the 1 ms poll until GIC SPI 134 delivery exists). Mux OUT
    bytes go to an 8 KiB ring, mux IN is fed from one
    (`usb_mux_read/write/connected` in msmio.h); the first mux frame
    is logged parsed. PTP is a sink only.
  - Serial string: device-tree `serial-number`, else
    `unique-chip-id` hex. Stable per phone; matching lockdownd's
    UniqueDeviceID exactly is a bridge-stage item (host usbmuxd keys
    pairing records by the USB serial).

## Reading the first device run (IOLog, prefix `msmusb:`)

In order, each line gates the next:

1. `USB device-mode thread up`, `gpio110 cfg … in 1`, `usb serial set`,
   `dma … at phys …` — thread, ID pin, serial, DMA allocation.
2. On plug: `cable host/charger, gadget (u09 … u10 … id 1)` — VBUS
   bit and ID agree. `charge only` with a computer cable means ID
   reads low (pin config/pull); no line at all means VBUS bit1 never
   set (check `u10` in the battery thread's `msmbat:` lines).
3. `gcc before: …`, `rpm l7 0 l13 0`, `gcc clocks on: …` — clock
   CBCRs must lose bit31 (CLK_OFF). `clock … stays off` on AHB/system
   stops here; the system RCG cmd/cfg line says what LK left.
4. `cap … hcs … dcc …` — controller registers alive (all-zero or
   all-ones here = clocks/PHY power still wrong).
5. `phy ulpi vid … pid … func … otg …` — ULPI viewport answering;
   vid/pid zero or a `PHY init failed` timeout = PHY power/reset
   (L7/L13 votes, POR, or the skipped USB2A_PHY_BCR).
6. `gadget up, waiting for host reset`, then `bus reset #1 …
   speed 2 (high)` — D+ pullup seen by the host. No reset line with
   the cable in a computer = pullup/PHY analogue side, not software
   above this layer. Speed 0 = full speed fallback (signal/PHY).
7. `setup 80/6 v 0100 … -> data 18`, `setup 00/5 …` (SET_ADDRESS),
   config/string reads, `setup 00/9 v 0003 -> status`,
   `configured, bulk endpoints live` — enumeration proper. A stall
   loop or repeated resets here = EP0 stage handling; the logged
   request says which.
8. Host side: Linux `lsusb` lists the device, config 3 selectable;
   Windows shows the composite + `MI_01` without warnings.
9. `first mux frame … proto 0 … major 2` — host usbmuxd's version
   packet arrived over bulk. That is the transport proven; anything
   after it is the bridge (below), not enumeration.
10. On unplug: `gadget down (unplugged): resets … setups …` with
    counters. Replug must repeat from step 2.

## Still to do, in order

1. **Device-verify enumeration** (above), then soak: 10× plug/unplug,
   lock/unlock while plugged, charger vs computer vs OTG cable
   (charge-only path), screen-off while plugged (PHY clocks must not
   be gated by power saving).
2. **usbmux bridge**: a user client over the mux rings plus a small
   daemon — answer the version packet (protocol 0, major 2), then
   protocol 6 SYNs become `connect(127.0.0.1, dport)` (62078
   lockdownd first, then StartService ports), bidirectional forward
   with seq/ack/window, FIN/RST teardown, v2 tx/rx_seq bookkeeping.
   `usbmux_hdr_parse/build` in usbcore is its shared half. Until the
   bridge drains the ring, host mux bytes are counted and dropped
   after 8 KiB — expected, not a transport bug.
3. **Verify mux**: `idevice_id -l`, `ideviceinfo` reads ProductType;
   pairing (PairRecord in `/var/root/Library/Lockdown/`, iOS 6 has no
   trust prompt), AFC/installd through lockdownd as-is; then the
   Windows/爱思 path (composite + MI_01 + Apple Mobile Device
   Service).
4. **Throughput/interrupts**: GIC SPI 134 delivery or a faster poll
   while bulk is active, multi-dTD priming (with the ATDTW append
   flow and its re-prime errata) before AFC installs are timed.

The stock `/arm-io/usb-complex` nodes stay disabled: that is the A5's
DWC2, register-incompatible with ChipIdea; re-enabling it is not a path.
