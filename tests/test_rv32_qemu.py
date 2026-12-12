#!/usr/bin/env python3
"""RISC-V 32-bit (RV32IMAFD / ILP32D) backend tests.

Differential execution of tests/rv32/probe.c: CFabric compiles it to a
bare-metal RV32 ELF (console output over the QEMU virt NS16550A UART) and the
host compiler builds the same source natively. The two outputs must match
byte for byte.

Only qemu-system-riscv32 is required (no RISC-V cross-compiler, no
qemu-riscv32 user mode). The ELF is booted with:

    qemu-system-riscv32 -M virt -bios none -m 128M -nographic -kernel out.elf
"""
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CF = os.path.join(ROOT, "cfabric")
PROBE = os.path.join(ROOT, "tests", "rv32", "probe.c")
QEMU = shutil.which("qemu-system-riscv32")

QEMU_ARGS = ["-M", "virt", "-bios", "none", "-m", "128M", "-nographic"]


def run(cmd, timeout=60):
    return subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=timeout)


def host_cc():
    for name in ("clang", "cc", "gcc"):
        path = shutil.which(name)
        if path:
            return path
    return None


def _run_probe(cc, tag, cf_extra, host_defines):
    with tempfile.TemporaryDirectory() as td:
        elf = os.path.join(td, "probe_%s.elf" % tag)
        ref = os.path.join(td, "probe_host_%s" % tag)

        r = run([CF, "--bare-metal", "--arch=rv32", "--stats"] + cf_extra + ["-o", elf, PROBE])
        assert r.returncode == 0, f"[{tag}] RV32 probe build failed: {r.stderr}"
        data = open(elf, "rb").read()
        assert data[0:4] == b"\x7fELF", f"[{tag}] missing ELF header"
        assert data[4] == 1, f"[{tag}] not ELFCLASS32"
        e_machine = int.from_bytes(data[0x12:0x14], "little")
        assert e_machine == 243, f"[{tag}] not EM_RISCV (got {e_machine})"
        e_entry = int.from_bytes(data[0x18:0x1c], "little")
        assert e_entry == 0x80000000, f"[{tag}] unexpected entry point 0x{e_entry:x}"
        print(f"  [PASS] [{tag}] emitted RV32 ELF32 (EM_RISCV) at 0x{e_entry:x} ({len(data)} bytes)")

        r = run([cc, "-O1", "-std=c99"] + host_defines + ["-o", ref, PROBE])
        assert r.returncode == 0, f"[{tag}] host reference build failed: {r.stderr}"
        ref_out = run([ref]).stdout

        try:
            q = run([QEMU] + QEMU_ARGS + ["-kernel", elf], timeout=30)
        except subprocess.TimeoutExpired as exc:
            got = (exc.stdout or b"")
            if isinstance(got, bytes):
                got = got.decode("latin-1")
            raise AssertionError(f"[{tag}] qemu-system-riscv32 timed out; partial output:\n{got}")
        bm_out = q.stdout

        if bm_out != ref_out:
            import difflib
            diff = "".join(difflib.unified_diff(
                ref_out.splitlines(True), bm_out.splitlines(True),
                fromfile="host", tofile="rv32-" + tag))
            raise AssertionError(f"[{tag}] RV32 output differs from the host reference:\n{diff}")
        print(f"  [PASS] [{tag}] qemu-system-riscv32 output matches the host reference "
              f"({len(ref_out.splitlines())} lines)")


def test_differential():
    print("\n=== RV32 Bare-Metal Differential Probe ===")
    cc = host_cc()
    if not cc:
        print("  [SKIP] no host C compiler for the reference build")
        return
    if not QEMU:
        print("  [SKIP] qemu-system-riscv32 not installed")
        return
    _run_probe(cc, "rv32imafd", [], [])
    print("\n=== RV32 + RVC (--density) Differential Probe ===")
    _run_probe(cc, "rv32imafd_density", ["--density"], [])


def main():
    if not os.path.exists(CF):
        print("cfabric binary not found; run `make` first")
        sys.exit(1)
    test_differential()
    print("\n[RV32] all checks passed.")


if __name__ == "__main__":
    main()
