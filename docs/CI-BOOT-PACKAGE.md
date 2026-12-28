# CI and the boot package: build in the open, assemble locally, boot from RAM

This is the build-and-boot flow for the iOS 6.1.3 (10B329, n94) port on
MSM8916 — surnia first, and the Redmi 2 (`wt88047` / `wt86047`,
720×1280) on the same route. The M1 shim runs on the `wt88047`; the
kernel-only package below is its next step. It exists so that no step
ever needs a firmware binary to leave the machine that owns it, and
no test ever needs a partition
written to find out whether it works.

The rule the whole flow follows: **CI builds what the repository
contains; the final image is assembled locally from your own inputs;
the phone runs it from RAM with `fastboot boot`. Nothing is flashed.**

## What CI does (`.github/workflows/ios6.yml` + `ios6-macos.yml`)

Triggers: every push to `debug/ios6`, plus manual `workflow_dispatch`.
Both workflows' tokens are `permissions: contents: read` and checkout
does not persist credentials, so CI cannot push, tag, release or
comment. Artifacts go only to GitHub's own artifact store
(`actions/upload-artifact`, 7-day retention) — no third-party upload,
no file host, no release asset.

Two workflows, because the two halves have opposite queue behaviour:

| Workflow / job | Runner | Builds | Artifact |
|---|---|---|---|
| `ios6` / `shim` | `ubuntu-24.04` | `make` + `make check` (shim, clang lint, `tests/check_shim.py`), `make mon payload` (config-only payload), all three kexts' objects (Wi-Fi/Bluetooth included, `WCN=1 WIFI=1`), `make test PORTABLE=1 HOSTCC=clang` (the portable host suite + `tests/test_tools.py`) | `surnia-shim-<sha>`: `shim.bin`, `shim.elf`, `shim.map`, `payload.bin`, `surniamon`, `SHA256SUMS` |
| `ios6-macos` / `host-tests` | `macos-15` (arm64), Xcode 16 | `make test` (the full host suite), `make keybag hidd` (armv7 iOS 6 Mach-Os against the `.tbd` stubs) | `surnia-userland-<sha>`: `surnia_keybag`, `surnia_hidd`, `SHA256SUMS` |

Why split: the macOS runner pools queue for ten minutes and more —
`macos-15-intel` and `macos-15` alike. When both jobs shared one
workflow with `cancel-in-progress: true`, every push cancelled the
still-queued macOS job: in the first five runs
(52263807224 … 52267274114) `host-tests` never started once, so no
run could ever go green. Now the Ubuntu workflow may cancel its own
previous run (it restarts in seconds and carries the portable host
tests, so most signal is fast), while the macOS workflow has
`cancel-in-progress: false`: a queued run is replaced by a newer
queued run, but the latest one always eventually runs. Expect the
macOS half to lag under frequent pushes; that is the queue, not a
failure. A cancelled or still-queued `ios6-macos` run says nothing
about the code — only a completed one does.

Why the Mac must be arm64: `test_convert` and `test_h2isp` compile
`user/h2isp/convert.c`, which is NEON code, and `test_h2isp` links
CoreFoundation/CoreMedia/CoreVideo. On `macos-15-intel` the full
suite cannot build at all (no `arm_neon.h`), whatever the queue
does — the intel image that the xnu CI in
`icey9527/ios-redmi2-msm8916` uses (`debug/ios6`, run 52243901916:
macos-15-intel + Xcode 16) is not an option here. Xcode 16 is the
major that workflow proves. The shim job deliberately does not use
Homebrew: that workflow's history is full of brew stalls, and
Ubuntu's packaged `gcc-arm-none-eabi` + `clang` is all it needs.
`HOSTCC=clang` for the portable suite because it is written against
clang (gcc `-Werror` stops on the deliberate NULL `%s` in
`test_host.c`).

What CI pointedly does **not** build, and why:

- **The patched kernelcache / `make kext`.** Linking the kexts
  resolves imports from the decrypted kernel (`tools/kimports.py`).
  The IPSW, its keys and everything under `fw/` are gitignored and
  stay local. Both jobs refuse to run if `fw/` or a tracked
  `*.img` / `*.ipsw` / `*.dmg` / `*.hfs` / `kernelcache*` ever
  appears in the checkout, so a stray commit fails loudly instead of
  being redistributed as an artifact.
- **`out/audio/gpu.o`.** It embeds the Adreno a300 microcode that
  `make gpufw` downloads into `fw/`. Every other kext object is
  compiled, so breakage is still caught.
- **The boot image (`make bootimg`).** It is built around the phone's
  own stock `boot.img` (its QCDT/appended DTBs, load addresses and
  command line are kept; only kernel and ramdisk slots are replaced).
  That file is per-device firmware and never enters CI.
- **The root filesystem.** `tools/build_rootfs.sh` is macOS-only
  (hdiutil/ditto) and starts from the IPSW.
- **`jb/` and `gpu/` userland.** `gpu/toolchain/ios6-cc` needs a zig
  unpacked in `out/zig/` for its Darwin headers; that is a local
  toolchain, not repository content.

Both workflows green on a commit therefore means: the shim, monitor,
kext sources, the full host suite and the iOS 6 helpers all build
and pass. It does **not** mean a bootable image exists — that is
assembled next, locally.

## Before anything touches the phone: back up userdata

`fastboot boot` itself writes nothing to flash, but it needs an
**unlocked bootloader** — a locked one refuses it
(docs/MILESTONE-1.md). The danger is everything around it, so treat
the backup as step zero, not as a precaution for later:

- **Unlocking a bootloader wipes userdata** on these devices. If the
  phone is not already unlocked, assume everything on it is gone the
  moment you unlock, and back up first.
- A root filesystem experiment that ever targets `userdata` (instead
  of the microSD card or RAM) destroys the Android data on it. The
  surnia route roots from the card (`tools/sdroot.sh`) or from RAM
  (`ROOTFS=` appended to the boot image) precisely to avoid this;
  keep it that way unless you have a verified backup and mean it.
- One mistyped `fastboot flash` target can overwrite `boot`,
  `recovery` or worse. The backup is what makes that recoverable.
- Writing the card image with `dd` overwrites the whole disk it is
  pointed at. The disk number is checked twice, every time (below).

Minimum backup, copied **off the phone** and hash-checked:

1. Your files: photos, documents, app data you care about.
2. The phone's own stock `boot.img` (and `recovery.img` if you have
   it), from its exact firmware build — this is both the
   `STOCK=` input for packaging and the rollback image. Record its
   SHA-256 and the firmware version it came from.
3. If a custom recovery is already installed, a recovery backup of
   `boot` + `userdata` (or at least `boot` + `system`), stored off
   device.

Do not proceed on a phone whose only copy of anything is on the
phone.

## Assembling the package locally

Two different host requirements, do not conflate them:

- **The kernelcache alone** (`make xnu-inputs` + `make kext`, ending
  at `fw/n94/kernelcache.display`) is plain POSIX work and runs on
  macOS, on Linux, and therefore in WSL2. It needs GNU make, a POSIX
  shell, Python 3 (standard library only), `unzip`, `openssl` (IMG3
  AES), `curl` (`make gpufw`, below) and `arm-none-eabi-gcc`/`-nm`/
  `-objcopy`; clang only for `make check`'s lint. Ubuntu:
  `apt install gcc-arm-none-eabi clang libclang-rt-dev unzip curl
  openssl xz-utils` (the first three are what CI proves). Native
  Windows is not a route: the Makefile recipes are `sh`, not
  cmd/PowerShell, and nothing here is tested under MSYS2/Cygwin --
  use WSL2, which is the Linux route.
- **The whole boot package** is macOS-only, and WSL2 does not change
  that: `tools/build_rootfs.sh`, `tools/sdroot.sh` and
  `tools/rootfs_add_mon.sh` need `hdiutil`/`ditto`/`plutil`, and
  `make keybag hidd` needs Xcode's `xcrun clang`/`ld` (the
  `surnia-userland-<sha>` CI artifact carries those two binaries if
  the Mac is only for the root filesystem). `xz` (RAM root) and
  `fastboot` are needed at packaging/boot time, not for the
  kernelcache.

Inputs you supply, none of which are committed or uploaded: the
iPhone4,1 iOS 6.1.3 (10B329, n94) restore IPSW
(`iPhone4,1_6.1.3_10B329_Restore.ipsw`), its ipsw.me v4 keys JSON
(BrightonMaps 10B329, iPhone4,1), and the phone's own stock
`boot.img`. No other IPSW works: `make xnu-inputs` unzips exactly
`kernelcache.release.n94`,
`Firmware/all_flash/all_flash.n94ap.production/DeviceTree.n94ap.img3`,
`048-2516-005.dmg` (restore ramdisk) and `applelogo@2x.s5l8940x.img3`
from it, and `tools/img3.py` looks each key up by that filename and
refuses a KBAG mismatch, so a wrong-build keys file stops instead
of decrypting garbage (the kernelcache's Adler-32 is checked too).
The root filesystem additionally needs the same JSON's
`RootFileSystem` entry for `048-2613-005.dmg`. Everything derived
lands in `fw/` or `out/`, both gitignored. Do not distribute the
assembled image: it contains Apple kernel/rootfs material and the
phone's device trees.

```sh
# macOS: make test && make check       # same gates as CI, locally
# Linux/WSL2: the full suite needs NEON + CoreMedia (arm64 Mac);
# the portable half is the local gate there:
make test PORTABLE=1 HOSTCC=clang && make check
make xnu-inputs IPSW=path/to/iPhone4,1_6.1.3_10B329_Restore.ipsw \
                KEYS=path/to/keys-iPhone4,1-10B329.json
                                        # fw/n94/: kernelcache.macho,
                                        # DeviceTree.n94ap.bin, ramdisk.hfs,
                                        # bootlogo, kernelcache.patched/
                                        # .uncached, kernel.syms
                                        # (tools/ksyms.py; surniamon names
                                        # kernel frames from it, via rootfs)
make gpufw                              # fw/gpu/a300_{pm4,pfp}.fw from
                                        # linux-firmware (curl, network);
                                        # the audio kext embeds them, so a
                                        # clean tree fails `make kext`
                                        # without this -- not Apple material
make kext                               # fw/n94/kernelcache.display
                                        # (patched kernel + msmfb/msmaudio/msmio;
                                        # intermediates out/kernelcache.msmfb
                                        # and out/kernelcache.audio)
make mon keybag hidd                    # userland helpers for the rootfs
                                        # (keybag/hidd: macOS/Xcode only);
                                        # build_rootfs.sh step 8 installs
                                        # them (and kernel.syms), so they
                                        # must exist before it runs
```

`fw/n94/kernelcache.display` is the file to pass as `KERNEL=` to
`make bootimg` below, on surnia and on the Redmi 2 alike (the
display kext reads the panel geometry LK left running, 540x960 or
720x1280); `kernelcache.patched` is the same kernel without the
three MSM8916 kexts, and `.uncached` is the debug variant. Note
what `.display` does not yet contain for the Redmi 2: its
FocalTech/Atmel touch driver is host-tested only and not linked
(docs/REDMI2-TOUCH.md), so a Redmi 2 boot on this kernelcache has
display, not touchscreen (volume-up GPIO also unconfirmed).

### Kernel-only first: no root filesystem, waiting is the pass

Before either root route, the handover itself is tested with a payload
that carries the kernel and **no root filesystem** — the step after M1
on a new board (the Redmi 2 `wt88047`, where the shim already runs).
This is the default config exactly as it stands, so neither `CONFIG=`,
`RAMDISK=` nor `ROOTFS=` is passed. `kernelcache.patched`, not
`.display`, on purpose: without the MSM8916 kexts there is no storage
driver to probe the eMMC or the card (the SD kext's default `msmsd`
mask is 3, both slots), so nothing can turn up as a root device and
the wait below is unambiguous:

```sh
make bootimg STOCK=path/to/stock-boot.img \
             KERNEL=fw/n94/kernelcache.patched \
             DEVTREE=fw/n94/DeviceTree.n94ap.bin
python3 -I tools/surnia_bootimg.py info out/surnia-shim-boot.img
fastboot boot out/surnia-shim-boot.img        # RAM only; never flash
```

What `info` must show, and what each line proves:

- `kernel … surnia shim` and the stock image's device trees (QCDT or
  appended DTBs from **this phone's** `STOCK=`; a surnia stock image
  does not carry the Redmi 2's trees).
- Payload entries `config`, `build-info`, `kernel` (LZSS) and
  `devicetree` — `tools/mkpayload.py` writes exactly those from
  `config=$(CONFIG)`, `kernel=out/kernel.lzss` and
  `devicetree=$(DEVTREE)`. **No `ramdisk` entry and no
  `root container appended` line**: nothing in the image can serve as
  a root filesystem, which is the point of the test.
- The config inside is `payload/config`: `xnu=1`, `xnu_wait=5`,
  `bootargs=-v` (no `rd=`, no `msmsd=`), `video_display=0`,
  `watchdog=0`.

Expected run: the shim screen and its 5 s countdown (any key cancels
and stays in the shim), two buzzes at the jump, then XNU's verbose
text console — `video_display=0` is what makes it visible; at the
shim's graphics default (`1`) the kernel drew nothing until a panic
(runs 36–41) and this test would look like a frozen shim. The log
ends at **`Still waiting for root device`** (after `Waiting on …`),
repeated as IOFindBSDRoot retries: with no `RAMDisk` in the memory
map, no `rd=md0` and no storage driver, there is no root device to
find. **That wait is the pass condition** for the handover — kernel
entry, device tree, boot_args and console all worked — not a hang to
debug, and no launchd/SpringBoard follows it. Neither `deadline=` nor
`watchdog=` ends it (both are shim-side / deliberately off); hold
Power alone ~9 s for the PMIC warm reset, then `fastboot boot` the
same image again to read the post-mortem kernel log, or
`fastboot reboot` back to stock Android.

### Then a root filesystem: RAM or card

Root filesystem, one of the two RAM/card routes. The two routes use
**different payload configs** — the default `payload/config` has no
`rd=` boot-arg and roots from neither, so passing `ROOTFS=` (or a
card) with the default config leaves the kernel waiting for a root
device, exactly as in the kernel-only test but now by mistake.
`tools/surnia_bootimg.py pack` refuses that mismatch, and its mirror
(`rd=md0` asked for with no root image packed), at pack time:

- **RAM root:** `tools/build_rootfs.sh path/to.ipsw path/to/keys.json fw/rootfs` makes
  `fw/rootfs/root.hfs` (its fstab roots from `/dev/md0`). Pass it as
  `ROOTFS=` with `CONFIG=payload/config-root` (`rd=md0`); it is
  LZMA-packed and appended past what LK reads, found by the shim in
  the 256 MiB download buffer. `make bootimg` re-installs
  surniamon/keybag/hidd into the image first if they changed
  (the `rootfs-mon.stamp` rule), which needs `fw/n94/kernel.syms`
  from `make xnu-inputs` above.
- **Card root:** `tools/sdroot.sh fw/rootfs/root.hfs out/sdroot.img`
  — not `mksdroot.py` on `root.hfs` directly: sdroot.sh copies the
  volume and changes the copy's fstab from `/dev/md0` to
  `/dev/disk0s1` first, then makes the MBR image. Write it to the
  microSD card (this overwrites the whole card; identify it by size
  and name in `diskutil list`, unmount it, and check the number
  again before `dd`):

  ```sh
  diskutil list                       # find the card, e.g. /dev/disk5
  diskutil unmountDisk /dev/diskN
  sudo dd if=out/sdroot.img of=/dev/rdiskN bs=4m
  sudo python3 -I tools/sd_grow.py    # optional: grow the partition
                                      # to fill the card, keeping contents
  ```

  Then build the boot image **without** `ROOTFS=`, with
  `CONFIG=payload/config-sd` (`msmsd=2`, no `rd=`: the eMMC is not
  touched and IOFindBSDRoot waits for the card's Apple_HFS
  partition). Afterwards the card is kept current with
  `tools/sd_update.sh` / `tools/card_update.sh` instead of being
  rewritten. The card, not `userdata`, holds iOS state.

Pack and verify the image before it goes near the phone — RAM root
shown; for a card root drop `ROOTFS=` and use
`CONFIG=payload/config-sd`:

```sh
make bootimg STOCK=path/to/stock-boot.img \
             KERNEL=fw/n94/kernelcache.display \
             DEVTREE=fw/n94/DeviceTree.n94ap.bin \
             ROOTFS=fw/rootfs/root.hfs \
             CONFIG=payload/config-root
python3 -I tools/surnia_bootimg.py info out/surnia-shim-boot.img
shasum -a 256 out/surnia-shim-boot.img        # record it with the test notes
```

`pack` itself refuses a stock image with no QCDT table and no
appended DTBs, and an image too big for fastboot's 256 MiB download
buffer. `info` must show the surnia shim as kernel, a payload in the
ramdisk (or kernel) slot, and the stock image's device trees. If it
reports no device tree, LK will refuse the image — stop and fix the
`STOCK=` input rather than trying it on hardware. Keep the image,
its hash, the git commit and the `CONFIG=` used together; a boot
result without those four is not reproducible.

## Booting: RAM first, always

```sh
fastboot devices                              # exactly the phone you mean
fastboot getvar product                       # the model you mean
fastboot getvar unlocked                      # yes: a locked LK refuses boot
fastboot boot out/surnia-shim-boot.img        # RAM only; nothing is written
```

- `fastboot boot`, never `fastboot flash boot`, for every test
  image. The stock Android in flash stays untouched, so a hang, a
  panic or a black screen is recovered by rebooting, not by
  reflashing. Charge the phone first: a flat battery mid-test looks
  exactly like a hang.
- Watch the shim's countdown (`xnu_wait` in the config you packed;
  `config-sd` sets it to 0, so hold a key as the loader starts to
  stop it there): cancelling leaves you in the shim, which also
  shows the previous boot's persistent log. That log, the screen
  console and the vibrator codes are the diagnostics — there is no
  UART.
- If the kernel hangs, hold Power alone ~9 s for the PMIC warm reset
  the shim programs; RAM is kept and the next shim boot shows what
  the kernel left behind. Leave `watchdog=0` (see `payload/config`:
  on surnia a watchdog bite stops the CPU instead of resetting).
- Only consider writing anything to flash after the same image has
  booted from RAM repeatedly and you have the stock image and a
  userdata backup in hand. That step is deliberately not part of
  this flow.

## Rollback

Because nothing was flashed, rollback is: get back to fastboot and
start Android from there. Note the shim arms a fastboot restart
cookie in IMEM as soon as it starts, so a reboot out of a test image
usually lands in **fastboot, not Android** — that is expected, not a
brick. From fastboot, `fastboot reboot` (or Start in the bootloader
menu) boots the untouched stock `boot` partition. Verify that once,
deliberately, after the first successful RAM boot.

If something was written despite the above, or Android no longer
starts:

1. Get to fastboot (Power + Volume Down on these MSM8916 phones;
   confirm the key combination for your exact model first).
2. Try `fastboot reboot` first: if Android starts, nothing was
   damaged and there is nothing to restore.
3. Only if that fails, restore the partition you changed, from your
   own backup, e.g. `fastboot flash boot stock-boot.img`, and
   reboot. Never flash a `boot.img` from a different model or
   firmware build, and never flash `userdata` to "fix" a boot
   problem — that erases the data the backup was meant to protect;
   restoring userdata is a recovery-restore operation, not a
   fastboot one.
4. If fastboot itself is unreachable, stop: that is EDL/test-point
   territory, outside this flow, and guessing there can turn a
   recoverable phone into a brick.

## Checklist

- [ ] Userdata and stock `boot.img` backed up off-device, hashes recorded
- [ ] Bootloader already unlocked (or backup taken knowing unlock wipes)
- [ ] CI: `ios6` green on the commit being tested; `ios6-macos`
      completed green too, or its lag is understood (queue, not code)
- [ ] Route and config match: kernel-only = `KERNEL=` + `DEVTREE=`,
      default `payload/config`, no `RAMDISK=`/`ROOTFS=` (ends at
      "Still waiting for root device", by design); RAM root =
      `ROOTFS=` + `payload/config-root`; card root =
      `tools/sdroot.sh` image + `payload/config-sd`, no `ROOTFS=`
- [ ] Card route only: card identified in `diskutil list` by size/name,
      disk number checked twice before `dd`
- [ ] Image assembled locally; `surnia_bootimg.py info` sane; hash,
      commit and `CONFIG=` recorded together
- [ ] Phone charged; `fastboot devices` shows exactly the phone meant,
      `getvar product` / `getvar unlocked` as expected
- [ ] `fastboot boot` only — no `flash` in the test loop
- [ ] Rollback verified: reboot lands in fastboot (shim cookie),
      `fastboot reboot` returns to stock Android
- [ ] Assembled image and `fw/` inputs kept local, never uploaded
