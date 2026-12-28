# CI and the boot package: build in the open, assemble locally, boot from RAM

This is the build-and-boot flow for the iOS 6.1.3 (10B329, n94) port on
MSM8916 — surnia first, and the Redmi 2 (`wt86047`, 720×1280) on the
same route. It exists so that no step ever needs a firmware binary to
leave the machine that owns it, and no test ever needs a partition
written to find out whether it works.

The rule the whole flow follows: **CI builds what the repository
contains; the final image is assembled locally from your own inputs;
the phone runs it from RAM with `fastboot boot`. Nothing is flashed.**

## What CI does (`.github/workflows/ios6.yml`)

Triggers: every push to `debug/ios6`, plus manual `workflow_dispatch`.
The workflow token is `permissions: contents: read` and checkout does
not persist credentials, so CI cannot push, tag, release or comment.
Artifacts go only to GitHub's own artifact store
(`actions/upload-artifact`, 7-day retention) — no third-party upload,
no file host, no release asset.

| Job | Runner | Builds | Artifact |
|---|---|---|---|
| `shim` | `ubuntu-24.04` | `make` + `make check` (shim, clang lint, `tests/check_shim.py`), `make mon payload` (config-only payload), all three kexts' objects, `tests/test_tools.py` | `surnia-shim-<sha>`: `shim.bin`, `shim.elf`, `shim.map`, `payload.bin`, `surniamon`, `SHA256SUMS` |
| `host-tests` | `macos-15`, Xcode 16 | `make test` (full host suite; `test_h2isp` needs CoreMedia), `make keybag hidd` (armv7 iOS 6 Mach-Os against the `.tbd` stubs) | `surnia-userland-<sha>`: `surnia_keybag`, `surnia_hidd`, `SHA256SUMS` |

The Xcode 16 pin is the major already proven by the xnu CI in
`icey9527/ios-redmi2-msm8916` (`debug/ios6`, run 52243901916:
macos-15-intel + Xcode 16, artifacts `xnu-boot-kernel` /
`xnu-kernel` / `xnu-buildtree`). The host-tests job does not need
that job's intel image — it runs host tests and cross-links armv7 —
and `macos-15-intel` queued for over ten minutes without starting,
so it uses the default `macos-15`. The shim job deliberately does not
use Homebrew: that workflow's history is full of brew stalls, and
Ubuntu's packaged `gcc-arm-none-eabi` + `clang` is all the shim needs.

What CI pointedly does **not** build, and why:

- **The patched kernelcache / `make kext`.** Linking the kexts
  resolves imports from the decrypted kernel (`tools/kimports.py`).
  The IPSW, its keys and everything under `fw/` are gitignored and
  stay local. The `shim` job refuses to run if `fw/` or a tracked
  `*.img` / `*.ipsw` / `*.dmg` / `kernelcache*` ever appears in the
  checkout, so a stray commit fails loudly instead of being
  redistributed as an artifact.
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

A green CI run therefore means: the shim, monitor, kext sources,
host tests and iOS 6 helpers all build and pass. It does **not** mean
a bootable image exists — that is assembled next, locally.

## Before anything touches the phone: back up userdata

`fastboot boot` itself writes nothing to flash. The danger is
everything around it, so treat the backup as step zero, not as a
precaution for later:

- **Unlocking a bootloader wipes userdata** on these devices. If the
  phone is not already unlocked, assume everything on it is gone the
  moment you unlock, and back up first.
- A root filesystem experiment that ever targets `userdata` (instead
  of the microSD card or RAM) destroys the Android data on it. The
  surnia route roots from the card (`tools/mksdroot.py`) or from RAM
  (`ROOTFS=` appended to the boot image) precisely to avoid this;
  keep it that way unless you have a verified backup and mean it.
- One mistyped `fastboot flash` target can overwrite `boot`,
  `recovery` or worse. The backup is what makes that recoverable.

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

Inputs you supply, none of which are committed or uploaded: the
iOS 6.1.3 IPSW and its keys JSON, and the phone's stock `boot.img`.
Everything derived from them lands in `fw/` or `out/`, both
gitignored. Do not distribute the assembled image: it contains Apple
kernel/rootfs material and the phone's device trees.

```sh
make test && make check                 # same gates as CI, locally
make xnu-inputs IPSW=path/to.ipsw KEYS=path/to/keys.json
                                        # fw/n94/: kernelcache.macho,
                                        # DeviceTree.n94ap.bin, ramdisk,
                                        # kernelcache.patched/.uncached
make kext                               # fw/n94/kernelcache.display
                                        # (patched kernel + msmfb/msmaudio/msmio)
make mon keybag hidd                    # userland helpers for the rootfs
```

Root filesystem, one of the two RAM/card routes:

- **RAM root:** `tools/build_rootfs.sh IPSW KEYS fw/rootfs` makes
  `fw/rootfs/root.hfs`; pass it as `ROOTFS=` below and it is appended
  past what LK reads, found by the shim in the 256 MiB download
  buffer.
- **Card root:** `python3 -I tools/mksdroot.py fw/rootfs/root.hfs -o
  out/sdroot.img`, written to a microSD card (check the disk number
  twice; it overwrites the whole card), then kept current with
  `tools/sd_update.sh` / `tools/card_update.sh`. The card, not
  `userdata`, holds iOS state.

Pack and verify the image before it goes near the phone:

```sh
make bootimg STOCK=path/to/stock-boot.img \
             KERNEL=fw/n94/kernelcache.display \
             DEVTREE=fw/n94/DeviceTree.n94ap.bin \
             ROOTFS=fw/rootfs/root.hfs        # or omit for a card root
python3 -I tools/surnia_bootimg.py info out/surnia-shim-boot.img
shasum -a 256 out/surnia-shim-boot.img        # record it with the test notes
```

`info` must show the surnia shim as kernel, a payload in the ramdisk
(or kernel) slot, and the stock image's device trees. If it reports
no device tree, LK will refuse the image — stop and fix the `STOCK=`
input rather than trying it on hardware. Keep the image, its hash,
the git commit and the `payload/config` used together; a boot result
without those four is not reproducible.

## Booting: RAM first, always

```sh
fastboot devices                              # exactly the phone you mean
fastboot boot out/surnia-shim-boot.img        # RAM only; nothing is written
```

- `fastboot boot`, never `fastboot flash boot`, for every test
  image. The stock Android in flash stays untouched, so a hang, a
  panic or a black screen is recovered by rebooting, not by
  reflashing.
- Watch the shim's countdown (`xnu_wait` in `payload/config`): any
  key cancels the jump into XNU and leaves you in the shim, which
  also shows the previous boot's persistent log. That log, the
  screen console and the vibrator codes are the diagnostics — there
  is no UART.
- If the kernel hangs, hold Power alone ~9 s for the PMIC warm reset
  the shim programs; RAM is kept and the next shim boot shows what
  the kernel left behind. Leave `watchdog=0` (see `payload/config`:
  on surnia a watchdog bite stops the CPU instead of resetting).
- Only consider writing anything to flash after the same image has
  booted from RAM repeatedly and you have the stock image and a
  userdata backup in hand. That step is deliberately not part of
  this flow.

## Rollback

Because nothing was flashed, rollback is normally just: reboot, and
Android starts from the untouched `boot` partition. Verify that
once, deliberately, after the first successful RAM boot.

If something was written despite the above, or Android no longer
starts:

1. Get to fastboot (Power + Volume Down on these MSM8916 phones;
   confirm the key combination for your exact model first).
2. RAM-boot a known-good image first if you have one
   (`fastboot boot stock-boot.img`) to prove the hardware and the
   stock kernel still work before writing anything.
3. Only then restore the partition you changed, from your own
   backup, e.g. `fastboot flash boot stock-boot.img`, and reboot.
   Never flash a `boot.img` from a different model or firmware
   build, and never flash `userdata` to "fix" a boot problem — that
   erases the data the backup was meant to protect; restoring
   userdata is a recovery-restore operation, not a fastboot one.
4. If fastboot itself is unreachable, stop: that is EDL/test-point
   territory, outside this flow, and guessing there can turn a
   recoverable phone into a brick.

## Checklist

- [ ] Userdata and stock `boot.img` backed up off-device, hashes recorded
- [ ] CI green on the commit being tested (`debug/ios6`)
- [ ] Image assembled locally; `surnia_bootimg.py info` sane; hash recorded
- [ ] `fastboot boot` only — no `flash` in the test loop
- [ ] Reboot returns to stock Android (rollback verified)
- [ ] Assembled image and `fw/` inputs kept local, never uploaded
