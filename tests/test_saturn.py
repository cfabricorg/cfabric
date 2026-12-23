#!/usr/bin/env python3
"""Sega Saturn (SH-2) target tests.

Builds the Mandelbrot example into a Saturn boot ROM cartridge image and
checks the boot structure the Saturn boot ROM relies on: the system ID, the
IP size and start address, and the AIP (startup stub + SH-2 code).  Pixel
output needs a Saturn emulator, so it is not checked here; the SH-2 code
itself is covered by tests/test_sh2_qemu.py under QEMU.
"""
import os
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CF = os.path.join(ROOT, "cfabric")
EXAMPLE = os.path.join(ROOT, "examples", "mandelbrot_saturn.c")

IP_BASE = 0x06010000
AIP_BASE = 0x06011000
STUB_LEN = 32


def run(cmd, timeout=120):
    return subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=timeout)


def check_image(path):
    data = open(path, "rb").read()

    # System ID (the boot ROM only checks for "SEGA").
    assert data[0:16] == b"SEGA SEGASATURN ", "missing Saturn hardware ID"
    title = data[0x60:0xE0].decode("latin-1")
    assert "CFABRIC" in title, f"unexpected title {title!r}"
    print(f"  [PASS] system ID: {title.strip()}")

    ip_size = struct.unpack_from(">I", data, 0xE0)[0]
    start = struct.unpack_from(">I", data, 0xE4)[0]
    assert 0x1000 <= ip_size <= 0x8000, f"IP size 0x{ip_size:x} outside 0x1000..0x8000"
    assert IP_BASE <= start < IP_BASE + ip_size, \
        f"start address 0x{start:x} outside IP range 0x{IP_BASE:x}+0x{ip_size:x}"
    print(f"  [PASS] IP size 0x{ip_size:x}, start address 0x{start:x}")

    # AIP: the startup stub loads the stack, calls main and spins.
    aip = data[0x1000:0x1000 + STUB_LEN]
    assert aip[0:2] == b"\xDF\x04", "stub does not start with mov.l @(4,PC),r15"
    assert struct.unpack(">I", aip[20:24])[0] == 0x060F0000, "unexpected stack top"
    main_addr = struct.unpack(">I", aip[28:32])[0]
    assert AIP_BASE + STUB_LEN <= main_addr < IP_BASE + ip_size, \
        f"main address 0x{main_addr:x} outside the IP"
    assert (main_addr & 1) == 0, "main address is not instruction-aligned"
    print(f"  [PASS] startup stub (stack 0x060F0000, entry 0x{main_addr:x})")

    # Compiled code follows the stub; every core starts by saving R14 and PR.
    code = data[0x1000 + STUB_LEN:]
    assert code[0:2] == b"\x2F\xE6", "missing mov.l r14,@-r15 prologue"
    assert code[2:4] == b"\x4F\x22", "missing sts.l pr,@-r15 prologue"
    print("  [PASS] SH-2 code at the AIP entry")

    # The boot ROM reads the cartridge as a 16-bit ROM, padded to a power of two.
    assert len(data) >= 0x20000 and (len(data) & (len(data) - 1)) == 0, \
        f"ROM size 0x{len(data):x} is not a power-of-two >= 128 KiB"
    print(f"  [PASS] {len(data) // 1024} KiB cartridge ROM")

    return data


def test_saturn_image():
    print("\n=== Sega Saturn boot ROM ===")
    with tempfile.TemporaryDirectory() as td:
        out = os.path.join(td, "mandel.ss")
        r = run([CF, "--arch=saturn", "-o", out, EXAMPLE])
        assert r.returncode == 0, f"Saturn example build failed: {r.stderr}"
        check_image(out)

    # A .ss output path selects the Saturn image even for --arch=sh2.
    with tempfile.TemporaryDirectory() as td:
        out = os.path.join(td, "tiny.ss")
        src = os.path.join(td, "tiny.c")
        open(src, "w").write("int main(void) { return 7; }\n")
        r = run([CF, "--arch=sh2", "-o", out, src])
        assert r.returncode == 0, f"SH-2 build failed: {r.stderr}"
        data = open(out, "rb").read()
        assert data[0:16] == b"SEGA SEGASATURN ", ".ss output is not a Saturn boot ROM"
        print("  [PASS] .ss output selects the Saturn boot ROM")


def main():
    if not os.path.exists(CF):
        print("cfabric binary not found; run `make` first")
        sys.exit(1)
    test_saturn_image()
    print("\n[SATURN] all checks passed.")


if __name__ == "__main__":
    main()
