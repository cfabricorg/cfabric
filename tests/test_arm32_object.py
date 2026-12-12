#!/usr/bin/env python3
"""ARM32 ELF32 object output + external linking test.

tests/arm32/object_main.c is compiled with `cfabric --arch=arm32 -c` into an
ELF32 EM_ARM relocatable object, linked with ld.lld against a small startup
stub (object_start.s) using object_link.ld, and booted under qemu-system-arm.
The UART output must match the same source compiled natively.

Needs clang (to assemble the stub), ld.lld and qemu-system-arm; skips (77)
when any is missing.
"""
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CF = os.path.join(ROOT, "cfabric")
SRC = os.path.join(ROOT, "tests", "arm32", "object_main.c")
START = os.path.join(ROOT, "tests", "arm32", "object_start.s")
LDSCRIPT = os.path.join(ROOT, "tests", "arm32", "object_link.ld")

CLANG = shutil.which("clang")
LLD = shutil.which("ld.lld")
QEMU = shutil.which("qemu-system-arm")


def run(cmd, timeout=60):
    return subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=timeout)


def skip(msg):
    print(f"SKIP: {msg}")
    sys.exit(77)


def main():
    if not os.path.exists(CF):
        print("cfabric binary not found; run `make` first")
        sys.exit(1)
    if not CLANG:
        skip("clang not found (needed to assemble the startup stub)")
    if not LLD:
        skip("ld.lld not found")
    if not QEMU:
        skip("qemu-system-arm not found")

    print("\n=== ARM32 ELF32 Object Output + External Link ===")
    with tempfile.TemporaryDirectory() as td:
        obj = os.path.join(td, "object_main.o")
        start = os.path.join(td, "object_start.o")
        elf = os.path.join(td, "object_main.elf")
        host = os.path.join(td, "object_host")

        r = run([CF, "--arch=arm32", "-c", "-o", obj, SRC])
        assert r.returncode == 0, f"ARM32 object build failed: {r.stderr}"

        data = open(obj, "rb").read()
        assert data[0:4] == b"\x7fELF", "missing ELF header"
        assert data[4] == 1, "not ELFCLASS32"
        assert int.from_bytes(data[0x10:0x12], "little") == 1, "not ET_REL"
        assert int.from_bytes(data[0x12:0x14], "little") == 40, "not EM_ARM"
        assert int.from_bytes(data[0x24:0x28], "little") == 0x05000000, "not EABI5"
        print(f"  [PASS] emitted ELF32 EM_ARM relocatable object ({len(data)} bytes)")

        r = run([CLANG, "--target=armv7-none-eabi", "-mcpu=cortex-a15", "-c",
                 START, "-o", start])
        assert r.returncode == 0, f"stub assembly failed: {r.stderr}"

        r = run([LLD, "-m", "armelf", "-T", LDSCRIPT, start, obj, "-o", elf])
        assert r.returncode == 0, f"ld.lld failed: {r.stderr}"
        print("  [PASS] ld.lld linked the object with the startup stub")

        r = run([CLANG, "-DCF_HOST_TEST", "-o", host, SRC])
        assert r.returncode == 0, f"host reference build failed: {r.stderr}"
        want = run([host]).stdout

        q = run([QEMU, "-M", "virt", "-cpu", "cortex-a15", "-m", "128M",
                 "-nographic", "-semihosting", "-kernel", elf], timeout=30)
        assert q.stdout == want, (
            f"linked ARM32 output differs:\n  arm32={q.stdout!r}\n  host ={want!r}\n"
            f"  qemu stderr={q.stderr!r}")
        print(f"  [PASS] qemu-system-arm ran the linked image; output matches the host "
              f"({len(want.splitlines())} lines)")
    print("\n[ARM32 object] all checks passed.")


if __name__ == "__main__":
    main()
