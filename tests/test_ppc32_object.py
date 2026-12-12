#!/usr/bin/env python3
"""PPC32 ELF32 object output + external linking test.

tests/ppc32/object_main.c is compiled with `cfabric --arch=ppc32 -c` into a
big-endian ELF32 EM_PPC relocatable object, linked with ld.lld against a small
startup stub (object_start.s) using object_link.ld, and booted under
qemu-system-ppc. The UART output must match the expected text.

Needs an LLVM clang that can target powerpc (the Apple clang cannot), ld.lld
and qemu-system-ppc; skips (77) when any is missing.
"""
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CF = os.path.join(ROOT, "cfabric")
SRC = os.path.join(ROOT, "tests", "ppc32", "object_main.c")
START = os.path.join(ROOT, "tests", "ppc32", "object_start.s")
LDSCRIPT = os.path.join(ROOT, "tests", "ppc32", "object_link.ld")

LLD = shutil.which("ld.lld")
QEMU = shutil.which("qemu-system-ppc")


def run(cmd, timeout=60):
    return subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=timeout)


def skip(msg):
    print(f"SKIP: {msg}")
    sys.exit(77)


def find_ppc_clang():
    candidates = [shutil.which("clang"), shutil.which("clang-23"),
                  "/opt/homebrew/opt/llvm/bin/clang"]
    for cc in candidates:
        if not cc or not os.path.exists(cc):
            continue
        r = run([cc, "--print-targets"])
        if "powerpc" in r.stdout or "ppc32" in r.stdout:
            return cc
    return None


def main():
    if not os.path.exists(CF):
        print("cfabric binary not found; run `make` first")
        sys.exit(1)
    CLANG = find_ppc_clang()
    if not CLANG:
        skip("no clang with PowerPC target support (needed to assemble the startup stub)")
    if not LLD:
        skip("ld.lld not found")
    if not QEMU:
        skip("qemu-system-ppc not found")

    print("\n=== PPC32 ELF32 Object Output + External Link ===")
    with tempfile.TemporaryDirectory() as td:
        obj = os.path.join(td, "object_main.o")
        start = os.path.join(td, "object_start.o")
        elf = os.path.join(td, "object_main.elf")

        r = run([CF, "--arch=ppc32", "-c", "-o", obj, SRC])
        assert r.returncode == 0, f"PPC32 object build failed: {r.stderr}"

        data = open(obj, "rb").read()
        assert data[0:4] == b"\x7fELF", "missing ELF header"
        assert data[4] == 1, "not ELFCLASS32"
        assert data[5] == 2, "not big-endian"
        assert int.from_bytes(data[0x10:0x12], "big") == 1, "not ET_REL"
        assert int.from_bytes(data[0x12:0x14], "big") == 20, "not EM_PPC"
        print(f"  [PASS] emitted big-endian ELF32 EM_PPC relocatable object ({len(data)} bytes)")

        r = run([CLANG, "--target=powerpc-none-eabi", "-m32", "-c", START, "-o", start])
        assert r.returncode == 0, f"stub assembly failed: {r.stderr}"

        r = run([LLD, "-m", "elf32ppc", "-T", LDSCRIPT, start, obj, "-o", elf])
        assert r.returncode == 0, f"ld.lld failed: {r.stderr}"
        print("  [PASS] ld.lld linked the object with the startup stub")

        want = "ppc32 object link ok\n5\n"
        try:
            q = run([QEMU, "-M", "bamboo", "-nographic", "-kernel", elf], timeout=6)
            got = q.stdout
        except subprocess.TimeoutExpired as exc:
            got = exc.stdout or ""
            if isinstance(got, bytes):
                got = got.decode("latin-1")
        assert got == want, (
            f"linked PPC32 output differs:\n  ppc32={got!r}\n  want={want!r}")
        print(f"  [PASS] qemu-system-ppc ran the linked image; output matches "
              f"({len(want.splitlines())} lines)")
    print("\n[PPC32 object] all checks passed.")


if __name__ == "__main__":
    main()
