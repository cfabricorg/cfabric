#!/usr/bin/env python3
"""RV32 ELF32 object output + external linking test.

tests/rv32/object_main.c is compiled with `cfabric --arch=rv32 -c` into an
ELF32 EM_RISCV relocatable object, linked with riscv64-elf-ld against a small
startup stub (object_start.s) using object_link.ld, and booted under
qemu-system-riscv32. The UART output must match the expected text.

Needs riscv64-elf-as, riscv64-elf-ld and qemu-system-riscv32; skips (77)
when any is missing.
"""
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CF = os.path.join(ROOT, "cfabric")
SRC = os.path.join(ROOT, "tests", "rv32", "object_main.c")
START = os.path.join(ROOT, "tests", "rv32", "object_start.s")
LDSCRIPT = os.path.join(ROOT, "tests", "rv32", "object_link.ld")

AS = shutil.which("riscv64-elf-as")
LD = shutil.which("riscv64-elf-ld")
QEMU = shutil.which("qemu-system-riscv32")


def run(cmd, timeout=60):
    return subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=timeout)


def skip(msg):
    print(f"SKIP: {msg}")
    sys.exit(77)


def main():
    if not os.path.exists(CF):
        print("cfabric binary not found; run `make` first")
        sys.exit(1)
    if not AS:
        skip("riscv64-elf-as not found (needed to assemble the startup stub)")
    if not LD:
        skip("riscv64-elf-ld not found")
    if not QEMU:
        skip("qemu-system-riscv32 not found")

    print("\n=== RV32 ELF32 Object Output + External Link ===")
    with tempfile.TemporaryDirectory() as td:
        obj = os.path.join(td, "object_main.o")
        start = os.path.join(td, "object_start.o")
        elf = os.path.join(td, "object_main.elf")

        r = run([CF, "--arch=rv32", "-c", "-o", obj, SRC])
        assert r.returncode == 0, f"RV32 object build failed: {r.stderr}"

        data = open(obj, "rb").read()
        assert data[0:4] == b"\x7fELF", "missing ELF header"
        assert data[4] == 1, "not ELFCLASS32"
        assert int.from_bytes(data[0x10:0x12], "little") == 1, "not ET_REL"
        assert int.from_bytes(data[0x12:0x14], "little") == 243, "not EM_RISCV"
        assert int.from_bytes(data[0x24:0x28], "little") == 0x4, "not double-float ABI"
        print(f"  [PASS] emitted ELF32 EM_RISCV relocatable object ({len(data)} bytes)")

        r = run([AS, "-march=rv32imafdc", "-mabi=ilp32d", "-o", start, START])
        assert r.returncode == 0, f"stub assembly failed: {r.stderr}"

        r = run([LD, "-m", "elf32lriscv", "-T", LDSCRIPT, start, obj, "-o", elf])
        assert r.returncode == 0, f"riscv64-elf-ld failed: {r.stderr}"
        print("  [PASS] riscv64-elf-ld linked the object with the startup stub")

        want = "rv32 object link ok\n5\n"
        q = run([QEMU, "-M", "virt", "-bios", "none", "-m", "128M",
                 "-nographic", "-kernel", elf], timeout=30)
        assert q.stdout == want, (
            f"linked RV32 output differs:\n  rv32={q.stdout!r}\n  want={want!r}\n"
            f"  qemu stderr={q.stderr!r}")
        print(f"  [PASS] qemu-system-riscv32 ran the linked image; output matches "
              f"({len(want.splitlines())} lines)")
    print("\n[RV32 object] all checks passed.")


if __name__ == "__main__":
    main()
