#!/usr/bin/env python3
"""MIPS32 (big-endian, O32) backend tests.

Differential execution of tests/mips32/probe.c: CFabric compiles it to a
bare-metal MIPS32 ELF (console output over the QEMU malta FPGA 16550 UART) and
the host compiler builds the same source natively. The two outputs must match
byte for byte.

Only qemu-system-mips is required (no MIPS cross-compiler). The image spins
after main(), so QEMU is stopped by the timeout and its UART output is
collected. Booted with:

    qemu-system-mips -M malta -display none -serial null -serial null \\
                     -serial stdio -kernel out.elf

The malta FPGA UART is the third serial port, hence the two null placeholders.
"""
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CF = os.path.join(ROOT, "cfabric")
PROBE = os.path.join(ROOT, "tests", "mips32", "probe.c")
ATOMICS = os.path.join(ROOT, "tests", "mips32", "atomics.c")
QEMU = shutil.which("qemu-system-mips")

QEMU_ARGS = ["-M", "malta", "-display", "none",
             "-serial", "null", "-serial", "null", "-serial", "stdio"]


def run(cmd, timeout=60):
    return subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=timeout)


def host_cc():
    for name in ("clang", "cc", "gcc"):
        path = shutil.which(name)
        if path:
            return path
    return None


def run_qemu(elf):
    """Boot the image; it never exits, so collect the output on timeout."""
    try:
        q = run([QEMU] + QEMU_ARGS + ["-kernel", elf], timeout=6)
        return q.stdout
    except subprocess.TimeoutExpired as exc:
        got = exc.stdout or ""
        if isinstance(got, bytes):
            got = got.decode("latin-1")
        return got


def _run_probe(cc, tag, cf_extra, host_defines, source=PROBE):
    with tempfile.TemporaryDirectory() as td:
        elf = os.path.join(td, "probe_%s.elf" % tag)
        ref = os.path.join(td, "probe_host_%s" % tag)

        r = run([CF, "--bare-metal", "--arch=mips32", "--stats"] + cf_extra + ["-o", elf, source])
        assert r.returncode == 0, f"[{tag}] MIPS32 probe build failed: {r.stderr}"
        data = open(elf, "rb").read()
        assert data[0:4] == b"\x7fELF", f"[{tag}] missing ELF header"
        assert data[4] == 1, f"[{tag}] not ELFCLASS32"
        assert data[5] == 2, f"[{tag}] not big-endian"
        e_machine = int.from_bytes(data[0x12:0x14], "big")
        assert e_machine == 8, f"[{tag}] not EM_MIPS (got {e_machine})"
        e_entry = int.from_bytes(data[0x18:0x1c], "big")
        assert e_entry == 0x80100000, f"[{tag}] unexpected entry point 0x{e_entry:x}"
        print(f"  [PASS] [{tag}] emitted MIPS32 ELF32 (EM_MIPS) at 0x{e_entry:x} ({len(data)} bytes)")

        r = run([cc, "-O1", "-std=c99"] + host_defines + ["-o", ref, source])
        assert r.returncode == 0, f"[{tag}] host reference build failed: {r.stderr}"
        ref_out = run([ref]).stdout

        bm_out = run_qemu(elf)
        if bm_out != ref_out:
            import difflib
            diff = "".join(difflib.unified_diff(
                ref_out.splitlines(True), bm_out.splitlines(True),
                fromfile="host", tofile="mips32-" + tag))
            raise AssertionError(f"[{tag}] MIPS32 output differs from the host reference:\n{diff}")
        print(f"  [PASS] [{tag}] qemu-system-mips output matches the host reference "
              f"({len(ref_out.splitlines())} lines)")


def test_differential():
    print("\n=== MIPS32 Bare-Metal Differential Probe ===")
    cc = host_cc()
    if not cc:
        print("  [SKIP] no host C compiler for the reference build")
        return
    if not QEMU:
        print("  [SKIP] qemu-system-mips not installed")
        return
    _run_probe(cc, "mips32", [], [])
    print("\n=== MIPS32 Atomic Builtins Differential Probe ===")
    _run_probe(cc, "mips32_atomics", [], [], ATOMICS)


def main():
    if not os.path.exists(CF):
        print("cfabric binary not found; run `make` first")
        sys.exit(1)
    test_differential()
    print("\n[MIPS32] all checks passed.")


if __name__ == "__main__":
    main()
