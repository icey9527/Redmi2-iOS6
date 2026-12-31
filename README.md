# Redmi2-iOS6 (forked from g3yt/iOS-Surnia)

> **技术路线**：基于 iPhone 4s **iOS 6.1.3** 官方 kernelcache 二进制打补丁 + 自研 `shim` + 注入 kext（`msmfb` / `msmaudio` / `msmio-wt`），根文件系统位于 microSD 卡。

Target: **Redmi 2 (`wt88047`, Snapdragon 410 / MSM8916)**（本仓库 fork 自针对 Moto E 2nd gen `surnia` 的 [g3yt/iOS-Surnia](https://github.com/g3yt/iOS-Surnia)，保留原 `surnia` 目标及历史文档）。

The approach combines two reference ports:

- **OnePlus 2** ([Maziek123/ios-xnu-combo](https://github.com/Maziek123/ios-xnu-combo)):
  the Qualcomm boot path, LK → shim.
- **Galaxy S3** ([square3ang/m0xnu](https://github.com/square3ang/m0xnu)):
  the 32-bit kernel strategy, Apple's stock ARMv7 kernelcache plus a hardware
  shim.

The reasoning, the verified hardware facts and the milestone plan are in
[docs/ANALYSIS.md](docs/ANALYSIS.md).

## Status

| Milestone | State |
|---|---|
| M1 boot shim: LK handoff, device tree, memory map, MDP5 splash discovery, screen console, persistent RAM log, keys, vibrator, fault reports | **Works on hardware** (2026-12-13): screen console, colours, vibrator, persistent log across reboot, reboot to fastboot. Results: [docs/MILESTONE-1.md](docs/MILESTONE-1.md#results-on-hardware-2026-12-13-xt1529-8-gb-p3-bl-8020) |
| M2 XNU loader (iOS 6.1.3 kernelcache, Apple device tree, boot_args) | **Written and host-tested; not yet run on the phone.** Loads the patched kernel, fills the Apple device tree and boot_args, switches the panel to 32 bpp, and jumps. A post-mortem on the next boot shows what the kernel printed. [docs/MILESTONE-2.md](docs/MILESTONE-2.md) |
| M3–M6 platform patches, storage + launchd, display/input → SpringBoard, Adreno 306 GL | planned |

There is no UART. Logs come out through three channels: the screen, a
persistent RAM log that the next boot shows, and the PMIC vibrator for status
codes. Later milestones add a raw log region on the microSD card and USB.

## Quick start

```
make test                              # host tests: FDT, memory map, framebuffer, console,
                                       # plog, payload, MDP selection, boot image tools
make check                             # ARM binary checks (header, no FP/NEON, format lint)
make bootimg STOCK=stock-boot.img      # needs your phone's own boot.img
fastboot boot out/surnia-shim-boot.img # never `fastboot flash`
```

Needs: `arm-none-eabi-gcc` (Homebrew), clang, Python 3, `fastboot`.

## Layout

| Path | What |
|---|---|
| `shim/src/start.S` | Entry: zImage-compatible header, HYP→SVC, cache/MMU off, self-relocation, vectors |
| `shim/src/main.c` | Boot sequence, key loop, previous-log viewer, fault reporter |
| `shim/src/fdt.c` | Bounds-checked device tree reader (downstream `/memory` carve-outs and mainline `/reserved-memory`) |
| `shim/src/memmap.c` | RAM/busy ranges; largest contiguous free block (XNU's future `physBase/memSize`) |
| `shim/src/mdp.c`, `mdp_pick.c` | MDP5 register snapshot (gated on the MDSS clocks); choose the scanout LK left running |
| `shim/src/fb.c`, `console.c`, `font8x8.c` | Pixel formats decoded from the MDP unpack pattern; calibration band; text console |
| `shim/src/plog.c`, `log.c` | Two-slot persistent RAM log; log fan-out |
| `shim/src/spmi.c`, `pmic.c` | SPMI arbiter v2 (writes whitelisted to PON reset type and vibrator), keys, watchdog, reboot |
| `shim/src/payload.c` | Payload container in the ramdisk slot; shim config |
| `tools/surnia_bootimg.py` | `info` / `pack`: boot image built around the stock image's QCDT or appended DTBs |
| `tools/mkpayload.py` | Payload container builder |
| `tools/img3.py` | IMG3 info/decrypt (keys checked against the file's KBAG), LZSS with Adler-32 check |
| `tools/kpatch.py`, `patches/` | Checked kernel patch lists (each original word verified before writing) |
| `tools/adt.py` | Apple device tree dump |
| `shim/src/macho.c`, `adt.c`, `xnu_prep.c`, `xnu.c` | M2: Mach-O loader, Apple device tree editor, placement/boot_args/post-mortem, handover |
| `tools/host/xnuplan.c` | Runs the M2 planning code on the real kernel, Apple DT and LK DTB |
| `tools/host/dtinfo.c` | Runs the shim's own DT and memory-map code on real stock DTBs |
| `tests/` | Host tests (C, under ASan/UBSan), tool tests, binary checks, fixtures |

## 致谢（Acknowledgements）

- [g3yt/iOS-Surnia](https://github.com/g3yt/iOS-Surnia) — fork 来源：`shim`、`kernelcache` 打补丁策略、驱动框架及文档基础。
- [Maziek123/ios-xnu-combo](https://github.com/Maziek123/ios-xnu-combo) — Qualcomm LK → shim 启动路径、Adreno GPU bring-up 与 `msm_drm` 风格内核 ABI 参考。
- [square3ang/m0xnu](https://github.com/square3ang/m0xnu) — 32 位官方 kernelcache 打补丁策略、Mesa GLES driver bundle 架构及 `IOAudio2Device`/`IOHIDEvent` 设计参考（仅参考设计，GPLv3）。
- [spasmodiczz/ios-redmi2-msm8916](https://github.com/spasmodiczz/ios-redmi2-msm8916) — Redmi 2 (`wt88047`, MSM8916) 的 iOS 16 移植项目；参考了板级参数（如 FT5336 触摸）与启动/CI 思路。
- [Chinzx1217/HTC-HD2-iOS6](https://github.com/Chinzx1217/HTC-HD2-iOS6) — HTC HD2 上的 iOS 6.1.6 移植；对照参考了 Wi-Fi 绕行、相机伪造与待机/后台精简思路。
- [Garysss123/xnu-hd2](https://github.com/Garysss123/xnu-hd2) — HTC HD2 (QSD8250) 的源码编译 ARMv7 Qualcomm XNU 项目；作为源码编译路线与官方 kernelcache 补丁路线的对比参考（见 [docs/ANALYSIS.md](docs/ANALYSIS.md)）。
- [oosexgang/hakios-xnu-kernel](https://github.com/oosexgang/hakios-xnu-kernel) — `msm_drm` 风格 GPU 内核接口设计对比参考（见 [docs/ANALYSIS.md](docs/ANALYSIS.md)、[docs/GPU-PLAN.md](docs/GPU-PLAN.md)）。
- [Mesa / freedreno](https://gitlab.freedesktop.org/mesa/mesa) — `SurniaGL` 用户态 GL 实现（基于 Mesa 25.0.7 `freedreno` a3xx/ir3 及 `gpu/mesa/` 补丁）。
- [postmarketOS](https://postmarketos.org/) — MSM8916 音频 UCM 扬声器路由（见 [docs/AUDIO-PLAN.md](docs/AUDIO-PLAN.md)）及 `wt88047` 硬件状态参考。

## Sources and licences

Register addresses and sequences were taken from mainline Linux device trees
and drivers, and from Qualcomm's downstream LK, as hardware documentation.
No code was copied from them. The 8×8 font follows the public-domain
font8x8_basic glyphs. No Apple, Motorola or Qualcomm binaries are in this
repository; the iOS IPSW and your phone's boot image stay on your machine.
