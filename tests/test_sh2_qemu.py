#!/usr/bin/env python3
"""Hitachi SH-2 backend tests.

Differential execution of tests/sh2/probe.c: CFabric compiles it to a plain
SH-2 ELF (putchar routed to the Linux write syscall) and the host compiler
builds the same source natively.  The two outputs must match byte for byte.

Only qemu-sh4eb (QEMU user mode for big-endian SuperH) is required - no SH
cross-compiler is used.  The Saturn boot ROM image is checked separately by
tests/test_saturn.py.
"""
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CF = os.path.join(ROOT, "cfabric")
PROBE = os.path.join(ROOT, "tests", "sh2", "probe.c")
QEMU = shutil.which("qemu-sh4eb")


def run(cmd, timeout=120):
    return subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=timeout)


def host_cc():
    for name in ("clang", "cc", "gcc"):
        path = shutil.which(name)
        if path:
            return path
    return None


def _run_probe(cc, tag, cf_extra):
    with tempfile.TemporaryDirectory() as td:
        elf = os.path.join(td, "probe_%s.elf" % tag)
        ref = os.path.join(td, "probe_host_%s" % tag)

        r = run([CF, "--arch=sh2", "-DCF_NO_FP"] + cf_extra + ["-o", elf, PROBE])
        assert r.returncode == 0, f"[{tag}] SH-2 probe build failed: {r.stderr}"
        data = open(elf, "rb").read()
        assert data[0:4] == b"\x7fELF", f"[{tag}] missing ELF header"
        assert data[4] == 1, f"[{tag}] not ELFCLASS32"
        assert data[5] == 2, f"[{tag}] not big-endian"
        e_machine = int.from_bytes(data[0x12:0x14], "big")
        assert e_machine == 42, f"[{tag}] not EM_SH (got {e_machine})"
        e_entry = int.from_bytes(data[0x18:0x1c], "big")
        assert e_entry == 0x10000, f"[{tag}] unexpected entry point 0x{e_entry:x}"
        print(f"  [PASS] [{tag}] emitted big-endian SH ELF32 (EM_SH) at 0x{e_entry:x} "
              f"({len(data)} bytes)")

        r = run([cc, "-O1", "-std=c99", "-DCF_NO_FP", "-o", ref, PROBE])
        assert r.returncode == 0, f"[{tag}] host reference build failed: {r.stderr}"
        ref_out = run([ref]).stdout

        os.chmod(elf, 0o755)
        try:
            q = run([QEMU, elf], timeout=120)
        except subprocess.TimeoutExpired as exc:
            got = (exc.stdout or b"")
            if isinstance(got, bytes):
                got = got.decode("latin-1")
            raise AssertionError(f"[{tag}] qemu-sh4eb timed out; partial output:\n{got}")
        bm_out = q.stdout

        if bm_out != ref_out:
            import difflib
            diff = "".join(difflib.unified_diff(
                ref_out.splitlines(True), bm_out.splitlines(True),
                fromfile="host", tofile="sh2-" + tag))
            raise AssertionError(f"[{tag}] SH-2 output differs from the host reference:\n{diff}")
        print(f"  [PASS] [{tag}] qemu-sh4eb output matches the host reference "
              f"({len(ref_out.splitlines())} lines)")


def test_differential():
    print("\n=== SH-2 Differential Probe ===")
    cc = host_cc()
    if not cc:
        print("  [SKIP] no host C compiler for the reference build")
        return
    if not QEMU:
        print("  [SKIP] qemu-sh4eb not installed")
        return
    _run_probe(cc, "sh2", [])


def main():
    if not os.path.exists(CF):
        print("cfabric binary not found; run `make` first")
        sys.exit(1)
    test_differential()
    print("\n[SH-2] all checks passed.")


if __name__ == "__main__":
    main()
