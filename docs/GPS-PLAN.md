# GPS: from the modem's LOC service to locationd

**State (2027-01-01, `feat/gps-20270101`): the fix-handling core is
written and host-tested; GPS has not run on the phone and no app can
see a position yet.** GPS runs on the modem processor, so everything
real depends on the modem coming up first (`feat/modem-20270101`:
layout guard, rmtfs shadow, stage markers; based on `debug/ios6`
6d221e9, as is this branch — the two touch `kext/msmio/modem.c` in
different places and will need a small merge).

## What exists now

- `kext/msmio/gpscore.c` — integer-only, no kernel/hardware
  dependency, `tests/host/test_gpscore.c`:
  - **NMEA parser** (GGA/RMC/GSA/GSV, any talker, checksum required):
    coordinates to microdegrees, speed/heading, HDOP, satellite
    counts, UTC from RMC date+time. Merges sentences into one fix.
  - **QMI LOC position decoder**: session-status + latitude TLVs are
    the pair `kext/msmio/modem.c` already keyed on; longitude,
    horizontal uncertainty, speed, altitude, heading and UTC
    timestamp follow the standard QMI LOC layout. **Unverified on
    this modem** — a field is only taken when its TLV length matches
    exactly, unknown TLVs are ignored, non-success status = no fix.
  - **Dead-reckoning + fusion placeholder**: extrapolate by
    heading/speed for at most 120 s, accuracy only grows, result
    marked estimated; accelerometer still/moving gate
    (`sens_accel`, g in 16.16) holds a fix instead of drifting it.
    This is not a Kalman filter and has no gyro/compass heading
    source — the interface is the point, the filter comes later.
  - `gps_fix_usable()` freshness/accuracy gate for consumers.
- `kext/msmio/modem.c` already asked LOC for events and started a
  5-minute search when service 16 appeared; it now decodes position
  indications through gpscore and logs `GPS: position found (fix N,
  hacc <=10m/<=50m/>50m/unknown)` plus the satellite count. **Never
  coordinates** — the existing log privacy rule stands.

## Dependencies, in order

1. **Modem up** (`feat/modem-20270101`): shim `modem: running`,
   kext `msmmdm: stage channel-open`, service mask bit 16 (LOC)
   present. Without this there is no GPS at all; NMEA has no other
   source on this phone unless the modem exposes an NMEA port over
   SMD/QMI, which is unknown — the parser is ready if it does, and
   doubles as the test fixture format either way.
2. **LOC actually answering**: event registration + start accepted,
   satellite indications rising outdoors, then a position indication
   the decoder accepts. Antenna/RF path and any XTRA/assistance
   data needs are unknown until this runs; a cold fix may take
   minutes and may need the settings copies (EFS) present.
3. **locationd/CoreLocation**: the open problem. iOS 6 locationd
   expects the 4S's baseband; it currently crash-loops in this port
   (docs/AUDIO-PLAN.md). Options, none investigated on device yet:
   - find locationd's provider interface (the daemon loads location
     providers; what a third-party one must implement on 6.1.3, and
     whether the stock GPS provider can be pointed at our fixes);
   - feed fixes through whatever CommCenter/baseband path step 2 of
     docs/MODEM-PLAN.md builds, if locationd takes GPS from there;
   - a userland daemon of our own publishing fixes where a shimmed
     CoreLocation can read them (last resort; app-visible behaviour
     and entitlements unknown).
   First step is reading locationd's crash logs and provider list on
   the running system, not writing code.
4. **Sensor fusion for real**: compass/gyro availability is
   batch-varying on WT88047 (docs/SENSORS.md); heading from GPS
   course only works while moving. Dead reckoning stays a
   placeholder until a heading source is confirmed on device.

## Verification checklist (device, in order)

1. Modem branch merged/booted: `modem: running (0 running)`,
   `msmmdm: stage services mask=..` with bit 16 set (LOC present).
   No LOC bit = GPS stops here; debug the modem, not GPS.
2. `GPS: searching for 5 minutes`, then `GPS: N satellites` with N
   rising outdoors. Satellites stuck at 0 with LOC answering points
   at antenna/EFS/assistance, not at the decoder.
3. `GPS: position found (fix 1, hacc ...)` — decoder accepted a real
   indication. Fixes arriving but never accepted = TLV layout differs
   from the standard one; dump TLV types/lengths only (no values) and
   fix gpscore against that.
4. `GPS: off (it worked)` after 5 minutes, Wi-Fi/cellular unaffected.
5. Only then: locationd investigation (crash log, providers), and a
   Maps/Compass check once a provider path exists. Until step 5, no
   app sees GPS — do not claim otherwise.
