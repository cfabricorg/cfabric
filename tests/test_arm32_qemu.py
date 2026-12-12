#!/usr/bin/env python3
"""ARM32 (AArch32 / ARMv7-A A32) backend tests.

Differential execution of tests/arm32/probe.c: CFabric compiles it to a
bare-metal ARM32 ELF (console output over the QEMU virt PL011 UART) and the
host compiler builds the same source natively. The two outputs must match.

Only qemu-system-arm is required (no ARM cross-compiler, no qemu-arm user
mode). The ELF is booted with:

    qemu-system-arm -M virt -cpu cortex-a15 -m 128M -nographic \
                    -semihosting -kernel out.elf
"""
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CF = os.path.join(ROOT, "cfabric")
PROBE = os.path.join(ROOT, "tests", "arm32", "probe.c")
QEMU = shutil.which("qemu-system-arm")

QEMU_ARGS = ["-M", "virt", "-cpu", "cortex-a15", "-m", "128M",
             "-nographic", "-semihosting"]


def run(cmd, timeout=60):
    return subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=timeout)


def host_cc():
    for name in ("clang", "cc", "gcc"):
        path = shutil.which(name)
        if path:
            return path
    return None


def test_differential():
    print("\n=== ARM32 Bare-Metal Differential Probe ===")
    cc = host_cc()
    if not cc:
        print("  [SKIP] no host C compiler for the reference build")
        return
    if not QEMU:
        print("  [SKIP] qemu-system-arm not installed")
        return

    with tempfile.TemporaryDirectory() as td:
        elf = os.path.join(td, "probe_arm32.elf")
        ref = os.path.join(td, "probe_host")

        r = run([CF, "--bare-metal", "--arch=arm32", "--stats", "-o", elf, PROBE])
        assert r.returncode == 0, f"ARM32 probe build failed: {r.stderr}"
        data = open(elf, "rb").read()
        assert data[0:4] == b"\x7fELF", "missing ELF header"
        assert data[4] == 1, "not ELFCLASS32"
        e_machine = int.from_bytes(data[0x12:0x14], "little")
        assert e_machine == 40, f"not EM_ARM (got {e_machine})"
        e_entry = int.from_bytes(data[0x18:0x1c], "little")
        assert e_entry == 0x40010000, f"unexpected entry point 0x{e_entry:x}"
        print(f"  [PASS] emitted ARM32 ELF32 (EM_ARM) at 0x{e_entry:x} ({len(data)} bytes)")

        r = run([cc, "-O1", "-std=c99", "-o", ref, PROBE])
        assert r.returncode == 0, f"host reference build failed: {r.stderr}"
        ref_out = run([ref]).stdout

        try:
            q = run([QEMU] + QEMU_ARGS + ["-kernel", elf], timeout=30)
        except subprocess.TimeoutExpired as exc:
            got = (exc.stdout or b"")
            if isinstance(got, bytes):
                got = got.decode("latin-1")
            raise AssertionError(f"qemu-system-arm timed out; partial output:\n{got}")
        bm_out = q.stdout

        if bm_out != ref_out:
            import difflib
            diff = "".join(difflib.unified_diff(
                ref_out.splitlines(True), bm_out.splitlines(True),
                fromfile="host", tofile="arm32"))
            raise AssertionError(f"ARM32 output differs from the host reference:\n{diff}")
        print(f"  [PASS] qemu-system-arm output matches the host reference "
              f"({len(ref_out.splitlines())} lines)")


def main():
    if not os.path.exists(CF):
        print("cfabric binary not found; run `make` first")
        sys.exit(1)
    test_differential()
    print("\n[ARM32] all checks passed.")


if __name__ == "__main__":
    main()
