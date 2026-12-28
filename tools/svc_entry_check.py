#!/usr/bin/env python3
"""Entry/svc + split-layout self-consistency checker (debug/ios6-svc).

Context: Redmi 2 (wt88047, MSM8916) split-layout boot jumps to the kernel
entry (VA 0x800860c8, phys 0x844860c8) and takes an SVC exception at
entry+16 with r0=boot_args (0x8c500000), r4/r5 still holding the shim's
leftovers (entry_phys/args_phys). Surnia runs the same kernel to launchd.
This tool checks, offline and without any Apple file leaving the machine:

1. patch list: no patch word lands in [entry, entry+window), no duplicate
   or misaligned patch VAs, and lists the nearest patches either side.
2. optional stock vs patched kernelcache files (local paths only): word
   diff over [entry, entry+window) via Mach-O segment translation, and
   whether the word at entry+16 decodes as SVC in either file.
3. split layout arithmetic: physBase/entry/args/top/memSize/pram, alias
   section, boot_args/top virtual addresses, window end, overlaps of
   kernel/DT/root/args/tables/pram, alignment, memSize caps.

Exit 0 = no hard failure, 1 = hard failure, 2 = usage/parse error.
Warnings do not fail. All addresses are hex (0x...) or decimal.
"""
import argparse
import struct
import sys

SECTION = 0x100000
PAGE = 0x4000          # shim layout granule (XNU_PAGE)
TABLES = 0xA000        # L1+L2s the kernel clears at topOfKernelData
PRAM = 0x100000
MIN_FREE = 0x4000000
ENTRY_VA = 0x800860C8
VIRT_BASE = 0x80000000
SPAN = 0xDA8000        # image span from virtBase (docs/MILESTONE-2.md)


def num(s):
    return int(s, 0)


def is_svc(word):
    """ARM-state SVC: cond 1111 in bits 27..24 (0x0F000000 mask)."""
    return (word & 0x0F000000) == 0x0F000000


def parse_kpatch(path):
    patches = []
    with open(path, encoding="utf-8", errors="replace") as f:
        for lineno, line in enumerate(f, 1):
            line = line.split("#", 1)[0].strip()
            if not line:
                continue
            parts = line.split(None, 3)
            if len(parts) < 3:
                continue
            try:
                va, old, new = (int(parts[i], 16) for i in range(3))
            except ValueError:
                continue
            patches.append((va, old, new, lineno))
    return patches


def check_patches(patches, entry, window, out):
    fail = False
    seen = {}
    for va, old, new, lineno in patches:
        if va % 4:
            out.append(f"FAIL patch VA {va:#010x} (line {lineno}) not word-aligned")
            fail = True
        if va in seen:
            out.append(f"FAIL duplicate patch VA {va:#010x} lines {seen[va]},{lineno}")
            fail = True
        seen[va] = lineno
        if entry <= va < entry + window:
            out.append(f"FAIL patch inside entry window: {va:#010x} "
                       f"{old:08x}->{new:08x} line {lineno}"
                       + (" (new word is SVC!)" if is_svc(new) else ""))
            fail = True
    below = [p for p in patches if p[0] < entry]
    above = [p for p in patches if p[0] >= entry + window]
    if below:
        va, old, new, lineno = max(below)
        out.append(f"nearest patch below entry: {va:#010x} ({entry-va:#x} before) "
                   f"{old:08x}->{new:08x} line {lineno}")
    if above:
        va, old, new, lineno = min(above)
        out.append(f"nearest patch above entry window: {va:#010x} "
                   f"({va-entry:#x} after entry) {old:08x}->{new:08x} line {lineno}")
    svc_new = [p for p in patches if is_svc(p[2])]
    out.append(f"patch count {len(patches)}; new words decoding as SVC: {len(svc_new)}"
               + "".join(f" {p[0]:#010x}" for p in svc_new[:8]))
    return fail


def macho_segments(blob):
    """32-bit Mach-O: return [(vmaddr, vmsize, fileoff, filesize)]."""
    if len(blob) < 28 or struct.unpack_from("<I", blob, 0)[0] != 0xFEEDFACE:
        raise ValueError("not a 32-bit little-endian Mach-O")
    ncmds = struct.unpack_from("<I", blob, 16)[0]
    off = 28
    segs = []
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", blob, off)
        if cmd == 0x1 and cmdsize >= 56:  # LC_SEGMENT
            vmaddr, vmsize, fileoff, filesize = struct.unpack_from("<IIII", blob, off + 24)
            segs.append((vmaddr, vmsize, fileoff, filesize))
        off += cmdsize
    return segs


def word_at(blob, segs, va):
    """All file-backed translations of va (overlap shows up as >1)."""
    words = []
    for vmaddr, _vmsize, fileoff, filesize in segs:
        if vmaddr <= va < vmaddr + filesize:
            o = fileoff + (va - vmaddr)
            if o + 4 <= len(blob):
                words.append(struct.unpack_from("<I", blob, o)[0])
    return words


def check_files(stock_path, patched_path, entry, window, out):
    fail = False
    blobs = {}
    for label, path in (("stock", stock_path), ("patched", patched_path)):
        if not path:
            continue
        with open(path, "rb") as f:
            blobs[label] = f.read()
    segs = {k: macho_segments(v) for k, v in blobs.items()}
    for va in range(entry, entry + window, 4):
        row = []
        for label in ("stock", "patched"):
            if label not in blobs:
                continue
            words = word_at(blobs[label], segs[label], va)
            if len(words) != 1:
                out.append(f"WARN {label} {va:#010x}: {len(words)} file-backed "
                           f"translations (segment overlap/gap)")
                row.append(None)
            else:
                row.append(words[0])
        marks = ""
        if len(row) == 2 and row[0] is not None and row[1] is not None and row[0] != row[1]:
            marks += " DIFFERS"
            fail = True
        if any(w is not None and is_svc(w) for w in row):
            marks += " SVC"
            fail = True
        out.append(f"  {va:#010x} " + " ".join(
            "--------" if w is None else f"{w:08x}" for w in row) + marks)
    return fail


def overlap(a0, a1, b0, b1):
    return a0 < b1 and b0 < a1


def check_layout(a, out):
    fail = False

    def bad(msg):
        nonlocal fail
        out.append("FAIL " + msg)
        fail = True

    def warn(msg):
        out.append("WARN " + msg)

    phys, args = a.phys_base, a.args
    top = a.top if a.top is not None else args + PAGE
    entry_phys = phys + (ENTRY_VA - VIRT_BASE)
    if a.entry_phys is not None and a.entry_phys != entry_phys:
        bad(f"entry_phys {a.entry_phys:#010x} != physBase+entry-virtBase {entry_phys:#010x}")
    if phys % SECTION:
        bad(f"physBase {phys:#010x} not 1 MiB aligned (section mapping)")
    if args % PAGE:
        bad(f"boot_args {args:#010x} not 16 KiB aligned")
    if top % PAGE:
        bad(f"topOfKernelData {top:#010x} not 16 KiB aligned (L1 alignment)")
    if top != args + PAGE:
        warn(f"top {top:#010x} != args+16KiB {args+PAGE:#010x} (split plan puts it there)")

    mem = a.mem_size
    if mem is None and a.hi_end is not None:
        mem = (a.hi_end & ~(SECTION - 1)) - phys - PRAM
        out.append(f"memSize derived from hi_end: {mem:#x} ({mem >> 20} MiB)")
    if mem is not None:
        if mem % SECTION:
            warn(f"memSize {mem:#x} not 1 MiB multiple; window loop maps whole sections")
        if mem > 0x40000000:
            bad(f"memSize {mem:#x} > 1 GiB (arm_vm_init cap)")
        if VIRT_BASE + mem > 0x100000000:
            bad(f"virtBase+memSize wraps 32 bits ({VIRT_BASE+mem:#x})")
        if phys + mem > 0x100000000:
            bad(f"physBase+memSize wraps 32 bits ({phys+mem:#x})")
        out.append(f"window VA [{VIRT_BASE:#010x},{VIRT_BASE+mem:#010x}) -> "
                   f"phys [{phys:#010x},{phys+mem:#010x}); pram "
                   f"[{phys+mem:#010x},{phys+mem+PRAM:#010x})")
        if not (phys <= args < phys + mem):
            bad("boot_args outside [physBase, physBase+memSize): kernel cannot map it")
        if not (phys <= top and top + TABLES <= phys + mem):
            bad("top+40KiB tables outside kernel RAM")
        if top + TABLES + MIN_FREE > phys + mem:
            warn("less than 64 MiB free above the tables (XNU_MIN_FREE)")

    # Alias (identity) section arithmetic, mirroring xnu_plan_split.
    sec = entry_phys & ~(SECTION - 1)
    out.append(f"entry phys {entry_phys:#010x}, identity section {sec:#010x}, "
               f"boot_args VA {args-phys+VIRT_BASE:#010x}, top VA {top-phys+VIRT_BASE:#010x}")
    if mem is not None and VIRT_BASE <= sec < VIRT_BASE + mem:
        alias = sec - VIRT_BASE + phys
        out.append(f"identity section inside window; linear alias phys {alias:#010x} "
                   f"(identlate/idfix must handle it)")
        if sec - VIRT_BASE < SPAN:
            bad("identity section aliases the kernel image itself (XNU_EALIAS case)")
        if alias < top + TABLES and args < alias + SECTION:
            bad("boot_args/tables behind the aliased section (XNU_EALIAS case)")
        if a.rd_phys is not None and a.rd_size:
            if overlap(alias, alias + SECTION, a.rd_phys, a.rd_phys + a.rd_size):
                out.append("note: alias section overlaps the RAM root; after idfix "
                           "VA==identity-section reads root bytes there (by design)")
    elif mem is not None:
        out.append("identity section outside window (no identlate needed)")

    # Named region overlaps.
    regions = [("kernel", phys, phys + SPAN), ("boot_args", args, args + PAGE),
               ("tables", top, top + TABLES)]
    if a.dt_phys is not None and a.dt_size:
        regions.append(("devicetree", a.dt_phys, a.dt_phys + a.dt_size))
    if a.rd_phys is not None and a.rd_size:
        regions.append(("ramroot", a.rd_phys, a.rd_phys + a.rd_size))
    if mem is not None:
        regions.append(("pram", phys + mem, phys + mem + PRAM))
    for i in range(len(regions)):
        for j in range(i + 1, len(regions)):
            (n0, s0, e0), (n1, s1, e1) = regions[i], regions[j]
            if overlap(s0, e0, s1, e1):
                bad(f"regions overlap: {n0} [{s0:#010x},{e0:#010x}) vs "
                    f"{n1} [{s1:#010x},{e1:#010x})")
    if a.rd_phys is not None and a.rd_size and a.rd_phys > top:
        warn("ramroot sits above topOfKernelData: the kernel allocator hands out "
             "pages from top+40KiB, so root must be reserved/hole-skipped in the "
             "kernel or it will be allocated over (upstream split keeps root "
             "below top, in the low range)")
    if a.lo_end is not None and a.rd_phys is not None and a.rd_size:
        rd_end = a.rd_phys + ((a.rd_size + PAGE - 1) & ~(PAGE - 1))
        if rd_end > a.lo_end:
            bad(f"ramroot end {rd_end:#010x} past lo_end {a.lo_end:#010x}")
    if a.hi_base is not None and args != (a.hi_base + PAGE - 1) & ~(PAGE - 1):
        warn(f"args {args:#010x} != align_up(hi_base,16KiB) "
             f"{(a.hi_base + PAGE - 1) & ~(PAGE - 1):#010x}")
    return fail


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--kpatch", help="patch list text file")
    ap.add_argument("--stock", help="stock kernelcache (local only, never uploaded)")
    ap.add_argument("--patched", help="patched kernelcache (local only)")
    ap.add_argument("--entry", type=num, default=ENTRY_VA)
    ap.add_argument("--window", type=num, default=0x40)
    ap.add_argument("--phys-base", type=num)
    ap.add_argument("--entry-phys", type=num)
    ap.add_argument("--args", type=num, help="boot_args physical address")
    ap.add_argument("--top", type=num)
    ap.add_argument("--mem-size", type=num)
    ap.add_argument("--hi-base", type=num)
    ap.add_argument("--hi-end", type=num)
    ap.add_argument("--lo-end", type=num)
    ap.add_argument("--dt-phys", type=num)
    ap.add_argument("--dt-size", type=num)
    ap.add_argument("--rd-phys", type=num)
    ap.add_argument("--rd-size", type=num)
    a = ap.parse_args(argv)

    out, fail = [], False
    if a.kpatch:
        out.append("== patch list ==")
        fail |= check_patches(parse_kpatch(a.kpatch), a.entry, a.window, out)
    if a.stock or a.patched:
        out.append("== entry words (stock patched) ==")
        try:
            fail |= check_files(a.stock, a.patched, a.entry, a.window, out)
        except (OSError, ValueError) as e:
            print(f"error: {e}", file=sys.stderr)
            return 2
    if a.phys_base is not None and a.args is not None:
        out.append("== split layout ==")
        fail |= check_layout(a, out)
    if not out:
        ap.print_usage(sys.stderr)
        return 2
    print("\n".join(out))
    print("RESULT:", "FAIL" if fail else "OK (warnings above, if any, still matter)")
    return 1 if fail else 0


if __name__ == "__main__":
    sys.exit(main())
