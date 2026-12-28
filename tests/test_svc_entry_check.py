#!/usr/bin/env python3
"""Synthetic tests for tools/svc_entry_check.py (no Apple files)."""
import os
import struct
import subprocess
import sys
import tempfile

TOOL = os.path.join(os.path.dirname(__file__), "..", "tools", "svc_entry_check.py")


def run(*args):
    r = subprocess.run([sys.executable, TOOL, *args], capture_output=True, text=True)
    return r.returncode, r.stdout + r.stderr


def fake_macho(entry_word16):
    # One LC_SEGMENT covering VA 0x80000000, fileoff 0x1000, 0x100000 bytes.
    hdr = struct.pack("<IIIIIII", 0xFEEDFACE, 12, 9, 2, 1, 56, 0)
    seg = struct.pack("<II16sIIIIIIII", 0x1, 56, b"__TEXT", 0x80000000,
                      0x100000, 0x1000, 0x100000, 7, 5, 1, 0)
    blob = bytearray(0x1000 + 0x100000)
    blob[:len(hdr)] = hdr
    blob[len(hdr):len(hdr) + len(seg)] = seg
    struct.pack_into("<I", blob, 0x1000 + 0x860C8 + 16, entry_word16)
    return bytes(blob)


def main():
    with tempfile.TemporaryDirectory() as d:
        kp = os.path.join(d, "t.kpatch")
        with open(kp, "w") as f:
            f.write("0x800860c4 ea0000a8 eafff635  b below\n")
            f.write("0x80086238 e585b000 e320f000  nop above\n")
        rc, out = run("--kpatch", kp)
        assert rc == 0, out
        assert "nearest patch below" in out and "0x800860c4" in out, out

        with open(kp, "a") as f:
            f.write("0x800860d8 e1a00000 ef000000  svc planted\n")
        rc, out = run("--kpatch", kp)
        assert rc == 1 and "SVC" in out, out

        stock = os.path.join(d, "stock")
        patched = os.path.join(d, "patched")
        with open(stock, "wb") as f:
            f.write(fake_macho(0xE1A00000))
        with open(patched, "wb") as f:
            f.write(fake_macho(0xEF123456))
        rc, out = run("--stock", stock, "--patched", patched)
        assert rc == 1 and "DIFFERS" in out and "SVC" in out, out
        rc, out = run("--stock", stock)
        assert rc == 0, out

        # Redmi 2 numbers from the 2026-12-29 run.
        rc, out = run("--phys-base", "0x84400000", "--entry-phys", "0x844860c8",
                      "--args", "0x8c500000", "--hi-end", "0xc0000000",
                      "--rd-phys", "0x8c510000", "--rd-size", "0x1f400000")
        assert rc == 0, out
        assert "identity section 0x84400000" in out, out
        assert "boot_args VA 0x88100000" in out, out

        # Suspected Redmi variant: root starting at boot_args must fail.
        rc, out = run("--phys-base", "0x84400000", "--args", "0x8c500000",
                      "--hi-end", "0xbff00000",
                      "--rd-phys", "0x8c500000", "--rd-size", "0x1f400000")
        assert rc == 1 and "overlap" in out, out

        # Alias trap: entry section aliasing the kernel image must fail.
        rc, out = run("--phys-base", "0x80000000", "--args", "0x81000000",
                      "--mem-size", "0x2000000")
        assert rc == 1, out
    print("ok")


if __name__ == "__main__":
    main()
