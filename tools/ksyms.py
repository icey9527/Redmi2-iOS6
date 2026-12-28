#!/usr/bin/env python3
"""Write surniamon's kernel symbol file from the decrypted kernelcache.

    ksyms.py KERNELCACHE.MACHO OUT

OUT gets one "ADDR T _name" line per text symbol, sorted by address --
the format mon/sym.c (ks_init) parses, the same shape `nm -n` prints.
Only symbols in a __text section are written (the frames surniamon
names are code addresses); a local symbol gets a lower-case t. Thumb
symbols keep their even stored value: ks_symbolize masks bit 0 off the
frame address before looking it up.

This is what makes fw/n94/kernel.syms: `make xnu-inputs` runs it, and
tools/rootfs_add_mon.sh copies the result into the root filesystem.
Before this tool existed the file had no producer in the repository,
so the documented local flow stopped at build_rootfs.sh step 8 (or at
the ROOTFS= stamp in the Makefile) on any machine that did not already
have a hand-made copy.
"""
import struct
import sys

LC_SEGMENT = 0x1
LC_SYMTAB = 0x2
N_STAB = 0xE0
N_TYPE = 0x0E
N_SECT = 0x0E
N_EXT = 0x01


def text_symbols(data):
    """[(addr, is_external, name)] for the __text symbols of a 32-bit Mach-O."""
    if len(data) < 28:
        raise SystemExit("too short for a Mach-O header")
    magic, _, _, _, ncmds, _, _ = struct.unpack_from("<7I", data, 0)
    if magic != 0xFEEDFACE:
        raise SystemExit("not a 32-bit Mach-O (magic %#x)" % magic)
    sections = []          # (sectname, segname) in n_sect order (1-based)
    text_ranges = []       # __TEXT segment ranges, if there are no sections
    symtab = None
    off = 28
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", data, off)
        if size < 8 or off + size > len(data):
            raise SystemExit("load command at %#x runs past the file" % off)
        if cmd == LC_SEGMENT:
            segname = data[off + 8:off + 24].split(b"\0")[0].decode()
            vmaddr, vmsize = struct.unpack_from("<II", data, off + 24)
            nsects = struct.unpack_from("<I", data, off + 48)[0]
            if segname == "__TEXT":
                text_ranges.append((vmaddr, vmaddr + vmsize))
            for i in range(nsects):
                s = off + 56 + 68 * i
                sectname = data[s:s + 16].split(b"\0")[0].decode()
                sseg = data[s + 16:s + 32].split(b"\0")[0].decode()
                sections.append((sectname, sseg))
        elif cmd == LC_SYMTAB:
            symtab = struct.unpack_from("<IIII", data, off + 8)
        off += size
    if not symtab:
        raise SystemExit("no LC_SYMTAB")
    symoff, nsyms, stroff, strsize = symtab
    if symoff + 12 * nsyms > len(data) or stroff + strsize > len(data):
        raise SystemExit("symbol table runs past the file")
    out = []
    for i in range(nsyms):
        strx, ntype, nsect, _, value = struct.unpack_from("<IBBHI", data, symoff + 12 * i)
        if ntype & N_STAB or (ntype & N_TYPE) != N_SECT or not strx or strx >= strsize:
            continue
        if sections:
            if not 1 <= nsect <= len(sections) or sections[nsect - 1][0] != "__text":
                continue
        elif not any(lo <= value < hi for lo, hi in text_ranges):
            continue
        end = data.index(b"\0", stroff + strx)
        name = data[stroff + strx:end].decode()
        if name:
            out.append((value, bool(ntype & N_EXT), name))
    out.sort()
    return out


def main(argv):
    if len(argv) != 3:
        raise SystemExit(__doc__)
    syms = text_symbols(open(argv[1], "rb").read())
    if not syms:
        raise SystemExit("%s: no __text symbols found" % argv[1])
    with open(argv[2], "w") as f:
        for addr, external, name in syms:
            f.write("%08x %s %s\n" % (addr, "T" if external else "t", name))
    print("%s: %d text symbols" % (argv[2], len(syms)))


if __name__ == "__main__":
    main(sys.argv)
