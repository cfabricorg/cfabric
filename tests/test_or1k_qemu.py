#!/usr/bin/env python3
"""OpenRISC 1000 (big-endian ILP32) backend tests.

Differential execution of tests/or1k/probe.c: CFabric compiles it to a
bare-metal OpenRISC ELF (console output over the QEMU bamboo NS16550A UART) and
the host compiler builds the same source natively. The two outputs must match
byte for byte.

Only qemu-system-or1k is required (no PowerPC cross-compiler). The image spins
after main(), so QEMU is stopped by the timeout and its UART output is
collected. Booted with:

    qemu-system-or1k -M or1k-sim -nographic -kernel out.elf
"""
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CF = os.path.join(ROOT, "cfabric")
PROBE = os.path.join(ROOT, "tests", "or1k", "probe.c")
ATOMICS = os.path.join(ROOT, "tests", "or1k", "atomics.c")
QEMU = shutil.which("qemu-system-or1k")

QEMU_ARGS = ["-M", "or1k-sim", "-nographic"]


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

        r = run([CF, "--bare-metal", "--arch=or1k", "--stats"] + cf_extra + ["-o", elf, source])
        assert r.returncode == 0, f"[{tag}] OpenRISC probe build failed: {r.stderr}"
        data = open(elf, "rb").read()
        assert data[0:4] == b"\x7fELF", f"[{tag}] missing ELF header"
        assert data[4] == 1, f"[{tag}] not ELFCLASS32"
        assert data[5] == 2, f"[{tag}] not big-endian"
        e_machine = int.from_bytes(data[0x12:0x14], "big")
        assert e_machine == 92, f"[{tag}] not EM_OPENRISC (got {e_machine})"
        e_entry = int.from_bytes(data[0x18:0x1c], "big")
        assert e_entry == 0x00100000, f"[{tag}] unexpected entry point 0x{e_entry:x}"
        print(f"  [PASS] [{tag}] emitted OpenRISC ELF32 (EM_OPENRISC) at 0x{e_entry:x} ({len(data)} bytes)")

        r = run([cc, "-O1", "-std=c99"] + host_defines + ["-o", ref, source])
        assert r.returncode == 0, f"[{tag}] host reference build failed: {r.stderr}"
        ref_out = run([ref]).stdout

        bm_out = run_qemu(elf)
        if bm_out != ref_out:
            import difflib
            diff = "".join(difflib.unified_diff(
                ref_out.splitlines(True), bm_out.splitlines(True),
                fromfile="host", tofile="or1k-" + tag))
            raise AssertionError(f"[{tag}] OpenRISC output differs from the host reference:\n{diff}")
        print(f"  [PASS] [{tag}] qemu-system-or1k output matches the host reference "
              f"({len(ref_out.splitlines())} lines)")


def test_differential():
    print("\n=== OpenRISC Bare-Metal Differential Probe ===")
    cc = host_cc()
    if not cc:
        print("  [SKIP] no host C compiler for the reference build")
        return
    if not QEMU:
        print("  [SKIP] qemu-system-or1k not installed")
        return
    _run_probe(cc, "or1k", [], [])
    print("\n=== OpenRISC Atomic Builtins Differential Probe ===")
    _run_probe(cc, "or1k_atomics", [], [], ATOMICS)


def main():
    if not os.path.exists(CF):
        print("cfabric binary not found; run `make` first")
        sys.exit(1)
    test_differential()
    print("\n[OpenRISC] all checks passed.")


if __name__ == "__main__":
    main()
