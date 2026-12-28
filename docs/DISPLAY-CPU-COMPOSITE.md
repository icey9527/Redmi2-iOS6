# CPU-composite display contract (Redmi 2 wt88047, iOS 6.1.3)

Route: no GPU in the loop. QuartzCore composites on the CPU into an
IOSurface, `kext/msmfb` copies/blends the swap layers into a flip
buffer, and the MDP5 VIG0 pipe scales that one logical frame onto the
panel. Scaling happens exactly once, at the last hop. Display
coordinates and full-frame scanout are logical; a partial layer or a
larger backing surface is not by itself a geometry leak (check
`GetDisplaySize` and the actual display bounds). `fastboot boot`
only, never flash, for every check below; never upload or commit
Apple files or excerpts, record only derived results.

This note is the contract the pieces must agree on, what is already
true on `debug/ios6`, and what still has to be verified against the
6.1.3 (10B329) dyld cache and on the device. The arithmetic half is
checked on the host by `tools/display_contract_check.py` (a model
with golden expectations; it reads no C code, cache or hardware).

## Geometry: one logical canvas, one scaler

| | size | who sees it |
|---|---|---|
| logical canvas | 640 x 1136 (iPhone 5) | QuartzCore display bounds, `GetDisplaySize` (selector 8), full-frame swap rects |
| flip buffers | 640 x 1136, stride 2560, 2,908,160 bytes/frame, 3 MiB slots x2 in cont_splash | `kext/msmfb` only |
| panel | 720 x 1280 | LK's OUT_SIZE and the MDP5 VIG0 pipe only |

- Scale is x1.125 across, x1.12676 down; the anisotropy is exactly
  1/639 (0.156%), the known 640:1136 vs 9:16 difference, not a crop.
  `crop_x` is 0 and `shown_w` is the full 640 (`fb_geom_init`, tall
  mode) -- verify those in the driver/log, not from pixel counts.
- VIG0 phase steps (`fb_phase_step` = floor(src/dst), 1.0 = 1<<21,
  26-bit field): x `0x1c71c7`, y `0x1c6666`, both under unity because
  this panel is larger than the canvas (upscale). On surnia's
  540x960 they are `0x25ed09`/`0x25dddd`, over unity (downscale);
  the same code path serves both, and the checker pins both profiles.
- A 720x1280 frame is 3,686,400 bytes, 540,672 over one flip slot.
  That is by design: the flip buffers hold the canvas, never a
  panel frame. If `GetDisplaySize` or the display bounds ever report
  panel geometry, SpringBoard will look for assets at panel bounds
  and may assert on the fractional scale; the fix is never to widen
  the canvas. (A missing wallpaper alone does not prove that leak.)
- Tall is the only geometry this panel gets: crop (1:1) is refused
  because both panel dimensions exceed the flip-buffer maximum, and
  `msmfb_tall=2` (VIG0 unscaled) falls back to tall=1 here. If VIG0
  cannot be armed (SMP blocks, stage, OUT_SIZE != panel), the driver
  leaves the console on screen rather than scanning a 640-wide frame
  out as 720 wide. `msmfb: no VIG0 scaling` in the log explains
  missing scaling; it does not by itself say anything about system
  liveness, and a full console may be inherited LK scanout.
- Touch coordinates belong to the 640x1136 canvas, normalised from
  the digitiser's reported range (not assumed panel pixels); the
  scaler must not be applied twice.

## Framebuffer contract (iOS 6, not iOS 7)

Already implemented on `debug/ios6`; listed so a future edit does not
silently import iOS 7 sizes. Selector names beyond the ones exercised
on device are source-read, not host-verified:

- User client selectors (`kext/msmfb/uc.c`, from 6.1.3's
  IOMobileFramebuffer.framework): 1 SwapSurface, 2 WaitSurface,
  3 GetLayerDefaultSurface (unsupported, QuartzCore continues --
  expected, not a failure), 4 SwapBegin, **5 SwapEnd with a 216-byte
  struct**, 6 SwapWait, 7 GetID, 8 GetDisplaySize, 9 vsync
  notifications, 12 RequestPowerChange, 18 IsMainDisplay. Refused
  selectors are logged once, so that log cannot rule out repeated
  calls; use counts or a short trace when it matters.
- **SwapEnd record is 216 bytes (0xD8) in iOS 6; 312 in iOS 7.**
  Layout read by `fb_parse_swap` (`fbcore.h`), half-open spans: swap
  id [00,04), surface ids [04,10), source rects [10,40), destination
  rects [88,b8), set mask [b8,bc), transforms [c8,d4), background
  RGBA [d4,d8). Three layers; the lowest set layer with a surface is
  copied, layers above are blended (premultiplied source-over), a
  swap with no surface shows the background colour. Source and
  destination sizes must match: the CPU path does no per-layer
  scaling, VIG0 scales the whole frame.
- IOSurface root class is **`IOCoreSurfaceRoot`** (the iOS 6 name;
  `fb.c` waits for exactly that). Surfaces swapped by backboardd are
  `BGRA` (bytes B,G,R,A; MDP unpack `0x03020001`) or `ARGB`
  (`0x01000203`); other formats are refused and logged, not guessed.
  `bytes_per_elem` is not trusted (backboardd's BGRA surfaces carry
  1); row pitch and surface length are bounds-checked before a copy.
- Vsync: timer-driven at the 60 Hz frame period while a client has
  notifications on, async message id 53 / type 150 with count, time
  and period in mach absolute time. Swap completion is synchronous
  inside SwapEnd, so SwapWait/SwapSignal have nothing pending.
- Registry properties QuartzCore may look for (`IOMFBScalingLimits`,
  `DisplayPipeStrideRequirements`, `DisplayPipePlaneBaseAlignment`,
  `IOMFBMaxSrcPixels`) are not published by this driver and are
  unproven either way on 6.1.3. Do not publish speculative values
  during the baseline; if backboardd misbehaves with the contract
  above otherwise satisfied, that is a separate one-at-a-time
  experiment, logged.

## Forcing CPU compositing: CA_ENABLE_OGL / CI_NO_ACCEL

On the HTC HD2 iOS 6.1.6 port, `CA_ENABLE_OGL=0` in backboardd's
environment is reported to select QuartzCore's software renderer and
`CI_NO_ACCEL=1` is also set there. Neither effect is verified on
10B329, and this branch does **not** set them by default: the
no-switch rootfs is the control, each switch is independently opt-in
once verified below, and the resulting rootfs must be labelled.
Reusing a switch-carrying rootfs for GPU-engine tests could suppress
a working GL/CI path and make those tests misleading; keep a clean
artifact for them and verify both keys absent after a rebuild.

Scope, if/when enabled: backboardd only (the render server);
SpringBoard keeps only `CFLOG_FORCE_STDERR`. Neither variable
controls independent client processes, and `CI_NO_ACCEL` matters here
only if backboardd itself runs that CoreImage path -- exercise a
known backboardd CI operation or mark CI untested. A variable with
no consumer has no rendering effect, but these private names,
consumers and value semantics are unverified on 10B329: a consumer
could treat a nonempty `"0"` as true. So "unknown variables are
ignored, setting them is safe" is not a claim this route makes.

Current CPU rendering on this port comes from the missing PowerVR
driver making `EAGLServer::renderer()` fail (`fb.c` header). If a GL
engine later makes that succeed, only a verified `CA_ENABLE_OGL=0`
keeps this route CPU-only. Conversely, observing the software
renderer proves nothing about the switch while that fallback exists.

When a switch is verified and opted in, add only its key to
backboardd's `EnvironmentVariables` in `tools/build_rootfs.sh`
(preserving `CFLOG_FORCE_STDERR=1`; do not replace the whole
dictionary blindly), lint and inspect both final plists, and fail
the build on error. For the control, remove the keys rather than
setting opposite values.

### Verifying the switches in the 10B329 cache (host, read-only)

Separate results for CA and CI; neither establishes the other. Run
where the extracted rootfs/cache already is. `tools/dsc.py` reads the
old-format cache without writing anything:

```sh
CACHE=/path/to/dyld_shared_cache_armv7   # from the 10B329 rootfs
python3 tools/dsc.py "$CACHE" images QuartzCore
python3 tools/dsc.py "$CACHE" images CoreImage
python3 tools/dsc.py "$CACHE" strings QuartzCore CA_ENABLE_OGL
python3 tools/dsc.py "$CACHE" strings CoreImage CI_NO_ACCEL
python3 tools/dsc.py "$CACHE" undef QuartzCore getenv
python3 tools/dsc.py "$CACHE" undef CoreImage getenv
```

1. **Identify the input.** Confirm 6.1.3/10B329, architecture and
   provenance; record a local digest and byte count (244,881,694
   bytes is a sanity check, not identity). Resolve each image
   uniquely from the listing (`QuartzCore.framework/QuartzCore` and
   `CoreImage.framework/CoreImage` are plausible suffixes, not
   confirmed matches). Distinguish command failure / no image from
   no matching string.
2. **Candidate only.** An exact, complete C string plus a `_getenv`
   import in the same image is a lead, not proof: the two need not
   be related, and a helper could read the environment without a
   direct import. A missing hit means "not found in the searched
   scope", not "inert"; check helpers/other images or leave it
   unresolved.
3. **Static evidence required.** Locally follow each name's
   reference through the actual lookup, default, parse and branch on
   the backboardd path. Show that `"0"` disables OGL and selects
   software rather than enabling by presence, and independently that
   `"1"` suppresses CI acceleration (a presence test can be correct
   for CI if presence is what disables it). The `dsc.py` operations
   above cannot show this alone. Omit unresolved or contrary
   settings; do not block the unmodified baseline on them.
4. **Runtime evidence.** Confirm the effective environment and the
   decision taken on each exercised path. Two boots both showing the
   software renderer prove neither switch while the PowerVR fallback
   exists; require evidence of the flag-dependent decision (bypass
   versus attempted GL initialisation and fallback) or a known
   accelerated control. Without that, report "fallback observed,
   forcing unproven".

If the strings are absent, this route still works while no GL driver
answers, but the switches stay unset and keeping CPU compositing
once a GL engine exists becomes a different problem (do not patch
the cache for this without a separate decision).

## Daytime device validation (fastboot boot only)

Stop at the first unexpected failure, retain local logs, revert to
the clean control. In order:

1. Host: `python3 tools/display_contract_check.py` and
   `... 540 960` print OK; a non-profile size fails. Complete the
   cache triage above. Record revision, boot arguments and image
   IDs; inspect the built plists; prepare the no-switch recovery
   image; start logging before boot.
2. Boot **unset first** (the control). Verify panel/OUT_SIZE
   720x1280, tall mode, source 640x1136, stride 2560, both flip
   slots, VIG0 stage/SMP and phase steps, no refusal. Check edge
   markers fill the panel (a 640-wide picture with a black right
   band means VIG0 did not switch).
3. `IOCoreSurfaceRoot` present; backboardd/SpringBoard stable;
   renderer selection recorded; selector 8 returns 640x1136;
   selector 5 succeeds at 216 bytes with valid pitches, formats and
   rects; swap IDs advance, both flips are used, selector 9
   notifications run near 60 Hz under motion. Separate the expected
   unsupported selector 3 from failures.
4. Borders, test colours (BGRA order), alpha overlays, wallpaper,
   scrolling, sustained frame pacing; no shear (stride). Corner and
   centre taps and drags land in logical coordinates. Lock/sleep and
   wake (selector 12): full scanout, swaps, vsync and touch resume
   without a restart.
5. Only where justified by the cache evidence: repeat on otherwise
   identical fresh boots with only CA, only CI, then both. Record
   each outcome and the renderer evidence separately, then restore
   the clean image before any GPU work.
