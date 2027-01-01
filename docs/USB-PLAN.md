# USB device mode (ChipIdea) — plan and skeleton

Status 2027-01-01: **no USB device driver runs yet.** The phone charges
(PM8916 VBUS detect) but does not enumerate; a computer sees nothing, so
no software can be pushed over USB today. `lockdownd` itself is alive —
the missing layers are transport only. This batch lands the descriptor /
EP0 skeleton and pins it with host tests; it does not claim enumeration.

## What landed

- `kext/msmio/usbcore.h/.c` — pure logic, no hardware:
  - ChipIdea register map for `usb@78d9000` (operational base +0x140),
    ENDPTCTRL fields, dQH (64 B) / dTD (32 B) layouts.
  - Descriptors: one configuration, value 3, interface 0 = PTP
    (dumb endpoints 0x02/0x81/0x83), interface 1 = usbmux
    (class FF/FE/02, bulk 0x04 OUT / 0x85 IN, 512 B). Interface 1 is
    load-bearing: Windows' Apple driver binds `MI_01` of the composite.
    VID/PID are macros (`USB_ID_VENDOR`/`USB_ID_PRODUCT`) defaulting to
    the values host drivers match, for local interop testing only —
    do not distribute firmware carrying another vendor's identifiers.
  - EP0 standard requests: GET_DESCRIPTOR (device/config/string,
    serial = UDID so it matches lockdownd's UniqueDeviceID),
    SET_ADDRESS (deferred to the status stage), SET/GET_CONFIGURATION
    (only 0 and 3), SET/GET_INTERFACE (alt 0 only), GET_STATUS,
    CLEAR/SET_FEATURE endpoint halt. Everything else STALLs — unknown
    class/vendor requests must never hang enumeration.
- `tests/host/test_usbcore.c` — 33 checks over the above (`make test`).

Not linked into a kext yet: the msmio slot and the PHY/clock sequence
need device verification first, and dead code in a tight slot helps
nobody.

## Still to do, in order (each step gates the next)

1. **Clocks/PHY**: GCC_USB_HS AHB/system + PHY sleep clocks, PM8916
   L7 (1.8 V) / L13 (3.3 V) / S1 votes, ULPI PHY init sequence, wait
   for PLL lock before touching controller registers (wrong order reads
   back zeros or drops mid-enumeration). VBUS gate: PM8916 0x1310 bit1
   plus GPIO110 ID high = peripheral; never run gadget with ID low.
2. **Controller**: stop, USBMODE device + SLOM, build the dQH list
   (2K-aligned) into ENDPTLISTADDR, ENDPTCTRL for EP0/2/4 OUT and
   EP1/3/5 IN, USBCMD.RS to pull up D+. Interrupt (GIC SPI 134):
   reset (URI: clear address, re-prime EP0), setup
   (ENDPTSETUPSTAT + tripwire read), complete (ENDPTCOMPLETE),
   suspend/resume. dTD append needs the ATDTW tripwire flow and the
   known ChipIdea re-prime errata check, or bulk streams stall randomly.
3. **Verify enumeration**: Linux `lsusb` shows the device, config 3
   selectable, descriptors byte-identical to usbcore's. Then Windows:
   composite + MI_01 without warnings.
4. **usbmux bridge** (userland daemon): bulk 0x04/0x85 frames
   (v1/v2 headers, TCP-like sport/dport/seq/ack), SYN to 62078 or a
   StartService port becomes a real `connect(127.0.0.1, port)`,
   bidirectional forwarding with window/seq handling, FIN/RST teardown.
   At least 8–16 dTDs in flight or AFC installs time out.
5. **Verify mux**: `idevice_id -l`, `ideviceinfo` reads ProductType;
   then pairing (PairRecord in `/var/root/Library/Lockdown/`, iOS 6 has
   no trust prompt) and AFC/installd through lockdownd as-is.
6. **Soak**: 10× plug/unplug, lock/unlock while plugged, charging
   plug/unplug; no lost enumeration, no zombie mux connections. While
   plugged, do not gate USB PHY clocks in screen-off power saving.

The stock `/arm-io/usb-complex` nodes stay disabled: that is the A5's
DWC2, register-incompatible with ChipIdea; re-enabling it is not a path.
