#!/usr/bin/env python3
"""Assemble a kernel hook at a fixed address and print its kpatch lines.

    hookasm.py HOOK.s BASE [KERNEL.macho]

Assembles HOOK.s (ARM, GNU syntax) with arm-none-eabi-as, links it at BASE
with arm-none-eabi-ld, and prints one "<vmaddr> 00000000 <word>" line per
word (the hooks go into zero padding) followed by the hook's symbols, so the
call sites can be patched to them. With KERNEL, the expected words are read
from it instead of assumed to be zero, and any non-zero one is reported.
"""
import argparse
import os
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))


def run(*args):
    r = subprocess.run(args, capture_output=True, text=True)
    if r.returncode:
        raise SystemExit(f"hookasm: {' '.join(args)}:\n{r.stderr}")
    return r.stdout


def kernel_words(path, base, n):
    """Words at [base, base + 4n) of a Mach-O kernel."""
    from kpatch import segments, va_to_off  # tools/kpatch.py
    data = open(path, "rb").read()
    segs = segments(data)
    return [struct.unpack_from("<I", data, va_to_off(segs, base + 4 * i))[0] for i in range(n)]


def check_sections(elf, base):
    """The hook is its .text alone, at BASE: anything else allocated and
    non-empty (a .rodata word a literal points at, say) would be linked in
    but silently left out of the printed words."""
    lines = run("arm-none-eabi-objdump", "-h", elf).splitlines()
    for i, line in enumerate(lines):
        f = line.split()
        if len(f) < 6 or not f[0].isdigit():
            continue
        name, size, vma = f[1], int(f[2], 16), int(f[3], 16)
        flags = lines[i + 1] if i + 1 < len(lines) else ""
        if not size or "ALLOC" not in flags:
            continue
        if name != ".text":
            raise SystemExit(f"hookasm: {name} holds {size} allocated bytes; "
                             "only .text is emitted, so the hook must be self-contained")
        if vma != base:
            raise SystemExit(f"hookasm: .text linked at {vma:#x}, not {base:#x}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("source")
    ap.add_argument("base", type=lambda s: int(s, 16))
    ap.add_argument("kernel", nargs="?")
    a = ap.parse_args()
    if a.base % 4 or not 0 <= a.base < 0x100000000:
        raise SystemExit(f"hookasm: base {a.base:#x} is not a word-aligned 32-bit address")
    with tempfile.TemporaryDirectory() as td:
        obj, elf, binf = (os.path.join(td, n) for n in ("h.o", "h.elf", "h.bin"))
        run("arm-none-eabi-as", "-march=armv7-a", "-o", obj, a.source)
        run("arm-none-eabi-ld", "-Ttext", f"{a.base:#x}", "-o", elf, obj)
        check_sections(elf, a.base)
        run("arm-none-eabi-objcopy", "-O", "binary", "-j", ".text", elf, binf)
        code = open(binf, "rb").read()
        syms = run("arm-none-eabi-nm", "-n", elf)
    if not code or len(code) % 4 or a.base + len(code) > 0x100000000:
        raise SystemExit(f"hookasm: .text is {len(code)} bytes at {a.base:#x}; "
                         "want a non-empty whole number of words inside 32 bits")
    words = struct.unpack(f"<{len(code) // 4}I", code)
    expect = kernel_words(a.kernel, a.base, len(words)) if a.kernel else [0] * len(words)
    for i, (w, e) in enumerate(zip(words, expect)):
        if e:
            print(f"# hookasm: {a.base + 4 * i:#x} holds {e:08x}, not padding", file=sys.stderr)
        print(f"{a.base + 4 * i:#010x} {e:08x} {w:08x}")
    for line in syms.splitlines():
        f = line.split()
        if len(f) != 3:
            continue
        addr, kind, name = f
        if kind in "tT" and not name.startswith("$") and a.base <= int(addr, 16) < a.base + len(code):
            print(f"# {name} = 0x{addr}")
    print(f"# {len(words) * 4} bytes, {a.base:#x}-{a.base + len(words) * 4:#x}")


if __name__ == "__main__":
    main()
