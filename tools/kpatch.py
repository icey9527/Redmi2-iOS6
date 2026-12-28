#!/usr/bin/env python3
"""Apply a checked patch list to a 32-bit Mach-O kernelcache.

    kpatch.py PATCHES.kpatch IN.macho -o OUT.macho

Each patch line is "<vmaddr> <expected> <new> [comment]" (hex words, little
endian). The vmaddr is translated through the Mach-O LC_SEGMENT file offsets.
Every expected word must match before anything is written: a patch list made
for another build fails loudly instead of corrupting the kernel.

A word is patched only when exactly one segment owns it: the shim's loader
copies every segment in order (shim/src/xnu.c), so a word covered by two
segments, or by one segment's file data and another's zero-fill, would be
overwritten after patching. Patch addresses must be word-aligned, and no
two patches may touch the same file byte, whatever addresses they came from.
"""
import argparse
import os
import struct
import sys
import tempfile

MH_MAGIC = 0xFEEDFACE
CPU_TYPE_ARM = 12
MH_EXECUTE = 2
LC_SEGMENT = 0x1


def segments(blob):
    """The LC_SEGMENTs of an ARM executable, validated as shim/src/macho.c does."""
    if len(blob) < 28:
        raise ValueError("not a 32-bit Mach-O (truncated header)")
    magic, cpu, _sub, ftype, ncmds, sizeofcmds, _fl = struct.unpack_from("<7I", blob, 0)
    if magic != MH_MAGIC:
        raise ValueError("not a 32-bit Mach-O")
    if cpu != CPU_TYPE_ARM or ftype != MH_EXECUTE:
        raise ValueError("not an ARM executable")
    if sizeofcmds > len(blob) - 28:
        raise ValueError("load commands run past the end of the file")
    off, end, segs = 28, 28 + sizeofcmds, []
    for _ in range(ncmds):
        if end - off < 8:
            raise ValueError("load commands end mid-command")
        cmd, size = struct.unpack_from("<II", blob, off)
        if size < 8 or size > end - off:
            raise ValueError(f"load command at {off:#x} has size {size}")
        if cmd == LC_SEGMENT:
            if size < 56:
                raise ValueError(f"LC_SEGMENT at {off:#x} has size {size}")
            name = blob[off + 8:off + 24].split(b"\0")[0].decode(errors="replace")
            vmaddr, vmsize, fileoff, filesize = struct.unpack_from("<4I", blob, off + 24)
            if filesize > vmsize:
                raise ValueError(f"segment {name}: filesize exceeds vmsize")
            if fileoff > len(blob) or filesize > len(blob) - fileoff:
                raise ValueError(f"segment {name}: file data runs past the end of the file")
            if vmaddr + vmsize > 0x100000000:
                raise ValueError(f"segment {name}: virtual range wraps")
            segs.append((name, vmaddr, vmsize, fileoff, filesize))
        off += size
    return segs


def va_to_off(segs, va):
    """File offset of the word at va, which one segment must own outright."""
    if va % 4:
        raise ValueError(f"{va:#x} is not word-aligned")
    owner = None
    off = None
    for name, vmaddr, vmsize, fileoff, filesize in segs:
        if va + 4 <= vmaddr or vmaddr + vmsize <= va:
            continue  # no overlap with the word
        if not (vmaddr <= va and va + 4 <= vmaddr + filesize):
            raise ValueError(f"{va:#x} is only partly file-backed (segment {name})")
        if owner is not None:
            raise ValueError(f"{va:#x} is covered by two segments ({owner} and {name})")
        owner = name
        off = fileoff + (va - vmaddr)
    if owner is None:
        raise ValueError(f"{va:#x} is not in any file-backed segment")
    return off


def load_patches(path):
    out = []
    with open(path) as f:
        for n, line in enumerate(f, 1):
            line = line.split("#", 1)[0].strip()
            if not line:
                continue
            parts = line.split(None, 3)
            if len(parts) < 3:
                raise ValueError(f"{path}:{n}: need <vmaddr> <expected> <new>")
            try:
                va, old, new = (int(p, 16) for p in parts[:3])
            except ValueError:
                raise ValueError(f"{path}:{n}: not hex words: {line!r}") from None
            out.append((va, old, new, parts[3] if len(parts) > 3 else "", n))
    return out


def apply(blob, patches):
    blob = bytearray(blob)
    segs = segments(blob)
    located = []
    seen_va = {}
    seen_byte = {}
    for va, old, new, why, n in patches:
        if va in seen_va:
            raise ValueError(f"line {n}: {va:#x} is patched twice ({why})")
        seen_va[va] = n
        if va % 4:
            raise ValueError(f"line {n}: {va:#x} is not word-aligned ({why})")
        off = va_to_off(segs, va)
        for b in range(off, off + 4):
            if b in seen_byte:
                raise ValueError(f"line {n}: {va:#x} overlaps the patch on line {seen_byte[b]} ({why})")
            seen_byte[b] = n
        cur = struct.unpack_from("<I", blob, off)[0]
        if cur != old:
            raise ValueError(f"line {n}: {va:#x} holds {cur:08x}, expected {old:08x} ({why})")
        located.append((off, new))
    for off, new in located:
        struct.pack_into("<I", blob, off, new)
    return bytes(blob)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("patches")
    ap.add_argument("kernel")
    ap.add_argument("-o", "--output", required=True)
    args = ap.parse_args(argv)
    with open(args.kernel, "rb") as f:
        blob = f.read()
    try:
        patches = load_patches(args.patches)
        out = apply(blob, patches)
    except ValueError as e:
        raise SystemExit(f"kpatch: {e}")
    # Write beside the target and rename, so a failed write cannot leave a
    # truncated file that make then takes for an up-to-date target.
    fd, tmp = tempfile.mkstemp(dir=os.path.dirname(os.path.abspath(args.output)),
                               prefix=".kpatch-", suffix=".tmp")
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(out)
        os.replace(tmp, args.output)
    except BaseException:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise
    print(f"kpatch: {len(patches)} patches applied -> {args.output}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
