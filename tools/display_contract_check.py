#!/usr/bin/env python3
"""Host-side self-consistency check for the CPU-composite display contract.

A model, not a drift detector: the constants below mirror
kext/msmfb/fbcore.h, shim/include/fbmem.h and kext/msmfb/uc.c
(debug/ios6), and the golden expectations are written out independently
so an edit to one side without the other fails here.  It reads no C
code, no cache and no hardware state.  Pure arithmetic; nothing is
written.

Only the two supported panels are accepted -- any other size is
arithmetic the driver has not qualified, not a supported geometry:

  display_contract_check.py              # 720x1280, Redmi 2 (default)
  display_contract_check.py 540 960      # surnia

Exit status 0 and a table on success; the first broken invariant is
named on stderr with exit status 1.
"""
import sys

# Logical canvas reported to QuartzCore (fbcore.h FB_TALL_W/H): an
# iPhone 5 frame.  Display coordinates and full-frame scanout are
# logical; a partial layer or a larger backing surface is not by
# itself a geometry leak (check GetDisplaySize and display bounds).
DISP_W, DISP_H = 640, 1136
# Flip buffers (fbmem.h): each slot holds one logical frame, never a
# panel-sized one.
FB_MAX_W, FB_MAX_H = 640, 1136
FLIP_SLOT = 0x00300000
FLIP_COUNT = 2
# SwapEnd record (fbcore.h FB_SWAP_RECORD_SIZE, uc.c selector 5).
# iOS 6 is 216 bytes; the iOS 7 record is 312 and must not be used.
SWAP_SIZE = 216
LAYERS = 3
# MDP5 SCALE_PHASE_STEP fixed point (fbcore.h FB_PHASE_SHIFT).
PHASE_SHIFT = 21
PHASE_FIELD_BITS = 26

# Golden profiles: panel -> (phase_x, phase_y, panel_frame_bytes).
# Redmi upscales (steps under unity, panel frame over one slot, no
# crop fallback); surnia downscales (steps over unity, panel frame
# fits a slot, crop exists but tall is still the contract).
PROFILES = {
    (720, 1280): (0x1C71C7, 0x1C6666, 3686400),
    (540, 960): (0x25ED09, 0x25DDDD, 2073600),
}
GOLDEN_STRIDE = 2560
GOLDEN_FRAME = 2908160
# The full named layout fb_parse_swap() reads: (name, offset, size).
GOLDEN_FIELDS = (
    [("swap_id", 0x00, 4)]
    + [("surface[%d]" % i, 0x04 + 4 * i, 4) for i in range(3)]
    + [("src[%d]" % i, 0x10 + 16 * i, 16) for i in range(3)]
    + [("dst[%d]" % i, 0x88 + 16 * i, 16) for i in range(3)]
    + [("set_mask", 0xB8, 4)]
    + [("transform[%d]" % i, 0xC8 + 4 * i, 4) for i in range(3)]
    + [("bg_rgba", 0xD4, 4)]
)


def phase_step(src, dst):
    """fb_phase_step(): floor(src/dst) in 1.0 = 1<<21, 0 if no fit."""
    if not src or not dst:
        return 0
    step = (src << PHASE_SHIFT) // dst
    return step if step < (1 << PHASE_FIELD_BITS) else 0


def check(panel_w, panel_h):
    def need(cond, msg):
        if not cond:
            raise SystemExit("FAIL: " + msg)

    need((panel_w, panel_h) in PROFILES,
         "panel %dx%d is not a supported profile %s"
         % (panel_w, panel_h, sorted(PROFILES)))
    golden_sx, golden_sy, golden_panel_frame = PROFILES[(panel_w, panel_h)]

    # Canvas, stride, frame and slot must agree with the golden values;
    # the panel frame must NOT be what the flip buffers hold.
    need((DISP_W, DISP_H) == (FB_MAX_W, FB_MAX_H) == (640, 1136),
         "canvas is not the 640x1136 flip-buffer maximum")
    stride = DISP_W * 4
    frame = stride * DISP_H
    need(stride == GOLDEN_STRIDE and frame == GOLDEN_FRAME,
         "stride/frame %d/%d, golden %d/%d" % (stride, frame, GOLDEN_STRIDE, GOLDEN_FRAME))
    need(FLIP_SLOT == 0x300000 and FLIP_COUNT == 2, "flip slot/count changed")
    need(frame <= FLIP_SLOT, "logical frame %d over flip slot %d" % (frame, FLIP_SLOT))
    panel_frame = panel_w * panel_h * 4
    need(panel_frame == golden_panel_frame, "panel frame %d, golden %d"
         % (panel_frame, golden_panel_frame))
    if panel_w > DISP_W:  # Redmi: larger than the canvas, tall-only
        need(panel_frame > FLIP_SLOT >= frame,
             "Redmi panel frame must exceed one slot (no crop fallback)")
        need(panel_w > FB_MAX_W and panel_h > FB_MAX_H,
             "crop eligibility is per-dimension: both must exceed the flip maximum")

    # Scaler: exact golden steps, floor (not rounded) fixed point,
    # direction matching the profile, known 1/639 anisotropy.
    need((PHASE_SHIFT, PHASE_FIELD_BITS) == (21, 26), "phase constants changed")
    sx, sy = phase_step(DISP_W, panel_w), phase_step(DISP_H, panel_h)
    need((sx, sy) == (golden_sx, golden_sy),
         "phase steps %#x/%#x, golden %#x/%#x" % (sx, sy, golden_sx, golden_sy))
    for src, dst, step in ((DISP_W, panel_w, sx), (DISP_H, panel_h, sy)):
        need(0 < step < (1 << PHASE_FIELD_BITS), "phase step outside 26-bit field")
        need(step * dst <= (src << PHASE_SHIFT) < (step + 1) * dst,
             "phase step for %d->%d is not the floor of src/dst" % (src, dst))
    unity = 1 << PHASE_SHIFT
    if panel_w > DISP_W:
        need(sx < unity and sy < unity, "Redmi steps must be under unity (upscale)")
    else:
        need(sx > unity and sy > unity, "surnia steps must be over unity (downscale)")
    scale_x, scale_y = panel_w / DISP_W, panel_h / DISP_H
    need(abs(abs(scale_y / scale_x - 1) - 1.0 / 639) < 1e-12,
         "anisotropy is not the known 1/639 (0.156%)")

    # Swap record: exact named layout, three layers, bg ending at 216.
    need(SWAP_SIZE == 216 and LAYERS == 3, "swap size/layers changed")
    need(len(GOLDEN_FIELDS) == 15, "field count changed")
    spans = sorted((off, off + size, name) for name, off, size in GOLDEN_FIELDS)
    for off, end, name in spans:
        need(0 <= off and end <= SWAP_SIZE, "%s outside %d-byte record" % (name, SWAP_SIZE))
    for (o1, e1, n1), (o2, e2, n2) in zip(spans, spans[1:]):
        need(e1 <= o2, "%s overlaps %s" % (n1, n2))
    need(GOLDEN_FIELDS[-1] == ("bg_rgba", 0xD4, 4) and spans[-1][1] == SWAP_SIZE,
         "bg_rgba must end the record at 216")

    print("panel            %d x %d" % (panel_w, panel_h))
    print("logical canvas   %d x %d (display coordinates; GetDisplaySize)" % (DISP_W, DISP_H))
    print("stride / frame   %d bytes / %d bytes (flip slot %d, x%d)"
          % (stride, frame, FLIP_SLOT, FLIP_COUNT))
    print("panel frame      %d bytes (never stored; VIG0 scales the canvas)" % panel_frame)
    print("scale            x %.6f  y %.6f  anisotropy %.3f%%"
          % (scale_x, scale_y, abs(scale_y / scale_x - 1) * 100))
    print("phase steps      x %#x  y %#x  (1.0 = %#x, %d-bit field)"
          % (sx, sy, unity, PHASE_FIELD_BITS))
    print("swap record      %d bytes, %d read fields, no overlap, bg ends at %d"
          % (SWAP_SIZE, len(GOLDEN_FIELDS), spans[-1][1]))
    print("OK: canvas, flip buffers, scaler and SwapEnd record are self-consistent")


if __name__ == "__main__":
    args = sys.argv[1:]
    if len(args) not in (0, 2):
        raise SystemExit(__doc__)
    check(*(int(a) for a in args) if args else (720, 1280))
