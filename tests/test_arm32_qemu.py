#!/usr/bin/env python3
"""ARM32 (AArch32 / ARMv7-A) backend tests.

Differential execution of tests/arm32/probe.c: CFabric compiles it to a
bare-metal ARM32 ELF (console output over the QEMU virt PL011 UART) and the
host compiler builds the same source natively. The two outputs must match.

Two modes are checked:
  - A32 (ARM state, default)
  - T32 (Thumb state, --density) with CF_NO_FP, since floating point is not
    wired into the Thumb emitter yet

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


def _run_probe(cc, tag, cf_extra, host_defines):
    with tempfile.TemporaryDirectory() as td:
        elf = os.path.join(td, "probe_%s.elf" % tag)
        ref = os.path.join(td, "probe_host_%s" % tag)

        r = run([CF, "--bare-metal", "--arch=arm32", "--stats"] + cf_extra + ["-o", elf, PROBE])
        assert r.returncode == 0, f"[{tag}] ARM32 probe build failed: {r.stderr}"
        data = open(elf, "rb").read()
        assert data[0:4] == b"\x7fELF", f"[{tag}] missing ELF header"
        assert data[4] == 1, f"[{tag}] not ELFCLASS32"
        e_machine = int.from_bytes(data[0x12:0x14], "little")
        assert e_machine == 40, f"[{tag}] not EM_ARM (got {e_machine})"
        e_entry = int.from_bytes(data[0x18:0x1c], "little")
        assert (e_entry & ~1) == 0x40010000, f"[{tag}] unexpected entry point 0x{e_entry:x}"
        print(f"  [PASS] [{tag}] emitted ARM32 ELF32 (EM_ARM) at 0x{e_entry:x} ({len(data)} bytes)")

        r = run([cc, "-O1", "-std=c99"] + host_defines + ["-o", ref, PROBE])
        assert r.returncode == 0, f"[{tag}] host reference build failed: {r.stderr}"
        ref_out = run([ref]).stdout

        try:
            q = run([QEMU] + QEMU_ARGS + ["-kernel", elf], timeout=30)
        except subprocess.TimeoutExpired as exc:
            got = (exc.stdout or b"")
            if isinstance(got, bytes):
                got = got.decode("latin-1")
            raise AssertionError(f"[{tag}] qemu-system-arm timed out; partial output:\n{got}")
        bm_out = q.stdout

        if bm_out != ref_out:
            import difflib
            diff = "".join(difflib.unified_diff(
                ref_out.splitlines(True), bm_out.splitlines(True),
                fromfile="host", tofile="arm32-" + tag))
            raise AssertionError(f"[{tag}] ARM32 output differs from the host reference:\n{diff}")
        print(f"  [PASS] [{tag}] qemu-system-arm output matches the host reference "
              f"({len(ref_out.splitlines())} lines)")


def test_differential():
    print("\n=== ARM32 Bare-Metal Differential Probe (A32) ===")
    cc = host_cc()
    if not cc:
        print("  [SKIP] no host C compiler for the reference build")
        return
    if not QEMU:
        print("  [SKIP] qemu-system-arm not installed")
        return
    _run_probe(cc, "a32", [], [])

    print("\n=== ARM32 Bare-Metal Differential Probe (T32 / --density) ===")
    _run_probe(cc, "t32", ["--density", "-DCF_NO_FP"], ["-DCF_NO_FP"])


def main():
    if not os.path.exists(CF):
        print("cfabric binary not found; run `make` first")
        sys.exit(1)
    test_differential()
    print("\n[ARM32] all checks passed.")


if __name__ == "__main__":
    main()
