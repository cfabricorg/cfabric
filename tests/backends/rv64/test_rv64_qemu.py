#!/usr/bin/env python3
"""RISC-V 64-bit (RV64IMAFD / LP64D) backend tests.

Two layers:

  1. Smoke-compile the RV64-compatible programs in tests/programs/ with
     `--arch=rv64`. Those use printf/malloc, so they cannot run bare-metal.

  2. Differential execution. tests/backends/rv64/rv64_bodies.h holds 24 deterministic
     checksum kernels. They are compiled twice: by CFabric into a bare-metal RV64
     ELF (output over the QEMU virt NS16550A UART) and by clang -O2 for the host
     (output over printf). The two outputs must match byte for byte.

Bare-metal is the only option here: no RISC-V cross-compiler and no
qemu-riscv64 user-mode emulator are required, only qemu-system-riscv64.
"""
import glob
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
sys.path.insert(0, os.path.join(ROOT, "tests", "differential"))
from run_tests import HOSTED_ONLY_PROGRAMS, PROG_DIR

CF = os.path.join(ROOT, "cfabric")
RV64_DIR = os.path.join(ROOT, "tests", "backends", "rv64")
QEMU = shutil.which("qemu-system-riscv64")


def run(cmd, timeout=60):
    return subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=timeout)


def host_cc():
    for name in ("clang", "cc", "gcc"):
        path = shutil.which(name)
        if path:
            return path
    return None


def test_smoke_compile():
    print("\n=== RV64 Backend Smoke Compile (tests/programs) ===")
    programs = sorted(path for path in glob.glob(os.path.join(PROG_DIR, "*.c"))
                      if os.path.basename(path) not in HOSTED_ONLY_PROGRAMS)
    assert programs, "No test programs found!"
    for extra, tag in (([], ""), (["--density"], " [density]")):
        for path in programs:
            name = os.path.basename(path)
            r = run([CF, "--arch=rv64", "--stats"] + extra + [path])
            assert r.returncode == 0, f"RV64{tag} smoke compile failed for {name}: {r.stderr.strip()}"
            assert "code=" in r.stderr, f"RV64{tag} produced no code for {name}"
        print(f"  [PASS] {len(programs)} programs{tag or ' (default)'}")
    print(f"[RV64] {len(programs)}/{len(programs)} compiled in both modes.")


def _differential_run(cc, tag, cf_extra, qemu_extra):
    """Build the shared kernel source with CFabric + a host reference, boot, diff."""
    with tempfile.TemporaryDirectory() as td:
        bm_src = os.path.join(RV64_DIR, "rv64_bm_main.c")
        host_src = os.path.join(RV64_DIR, "rv64_host_main.c")
        elf = os.path.join(td, "rv64_diff_%s.elf" % tag)
        ref = os.path.join(td, "rv64_diff_host_%s" % tag)

        r = run([CF, "--bare-metal", "--arch=rv64"] + cf_extra + ["--stats", "-o", elf, bm_src])
        assert r.returncode == 0, f"[{tag}] RV64 kernel build failed: {r.stderr}"
        data = open(elf, "rb").read()
        assert data[0:4] == b"\x7fELF", f"[{tag}] missing ELF header"
        assert int.from_bytes(data[0x12:0x14], "little") == 243, f"[{tag}] not EM_RISCV"
        assert int.from_bytes(data[0x18:0x20], "little") == 0x80000000, f"[{tag}] bad entry point"
        print(f"  [PASS] [{tag}] emitted RV64 differential kernel ({len(data)} bytes)")

        r = run([cc, "-O2", "-std=c99", "-o", ref, host_src, "-lm"])
        assert r.returncode == 0, f"[{tag}] host reference build failed: {r.stderr}"
        ref_out = run([ref]).stdout

        q = run([QEMU, "-M", "virt", "-bios", "none", "-m", "128M", "-nographic"]
                + qemu_extra + ["-kernel", elf], timeout=30)
        bm_out = q.stdout

        ref_lines = [l for l in ref_out.splitlines() if l.startswith("t") or l == "DONE"]
        bm_lines = [l for l in bm_out.splitlines() if l.startswith("t") or l == "DONE"]
        assert bm_lines and bm_lines[-1] == "DONE", (
            f"[{tag}] RV64 kernel did not finish:\nstdout={bm_out!r}\nstderr={q.stderr!r}"
        )
        assert len(bm_lines) == len(ref_lines), (
            f"[{tag}] line count mismatch: rv64={len(bm_lines)} host={len(ref_lines)}"
        )
        failures = 0
        for want, got in zip(ref_lines, bm_lines):
            if want == got:
                print(f"  [PASS] [{tag}] {want}")
            else:
                print(f"  [FAIL] [{tag}] rv64={got!r} host={want!r}")
                failures += 1
        assert failures == 0, f"[{tag}] {failures} RV64 differential mismatch(es)"
        return len(ref_lines) - 1


def test_differential():
    print("\n=== RV64 Bare-Metal Differential Suite (24 kernels) ===")
    cc = host_cc()
    if not cc:
        print("  [SKIP] no host C compiler (clang/cc/gcc) for the reference build")
        return
    if not QEMU:
        print("  [SKIP] qemu-system-riscv64 not installed")
        return

    n = _differential_run(cc, "rv64gc", [], [])
    print(f"[RV64] {n}/{n} checksums match clang -O2.")

    # RVC must not change behaviour; the ELF advertises EF_RISCV_RVC.
    print("\n=== RV64 + RVC (--density) Differential Suite ===")
    n = _differential_run(cc, "rv64gc_density", ["--density"], ["-cpu", "rv64,c=true"])
    print(f"[RV64+RVC] {n}/{n} checksums match clang -O2.")

    # Same 24 kernels built for RV64GC + Zbb (cpop/ctz instead of the SWAR
    # sequences). The ISA profile must not change a single result.
    print("\n=== RV64 + Zbb Differential Suite ===")
    n = _differential_run(cc, "rv64gc_zbb", ["--zbb"], ["-cpu", "rv64,zbb=true"])
    print(f"[RV64+Zbb] {n}/{n} checksums match clang -O2.")


def main():
    if not os.path.exists(CF):
        print("cfabric binary not found; run `make` first")
        sys.exit(1)
    test_smoke_compile()
    test_differential()
    print("\nAll RV64 tests passed!")
    sys.exit(0)


if __name__ == "__main__":
    main()
