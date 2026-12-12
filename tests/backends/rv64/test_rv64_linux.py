#!/usr/bin/env python3
"""Run CFabric's own output under qemu-riscv64 (RISC-V Linux user mode).

This needs a riscv64 Linux build of `cfabric` and the QEMU user-mode
emulator, which only exists on Linux hosts (macOS has no qemu-user).  In CI
the compiler is cross-built with gcc-riscv64-linux-gnu and every test binary
runs through qemu-riscv64 with QEMU_LD_PREFIX pointing at the riscv64 sysroot.

Skips with exit code 77 when the tools are absent, like the other optional
oracle suites.

    QEMU_LD_PREFIX=/usr/riscv64-linux-gnu python3 tests/backends/rv64/test_rv64_linux.py
"""
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
sys.path.insert(0, os.path.join(ROOT, "tests", "differential"))
sys.path.insert(0, os.path.join(ROOT, "tests", "linker"))
import run_tests

CF = os.path.join(ROOT, "cfabric")

EM_RISCV = 243


def is_riscv64_elf(path):
    try:
        with open(path, "rb") as f:
            head = f.read(20)
    except OSError:
        return False
    if len(head) < 20 or head[:4] != b"\x7fELF" or head[4] != 2:  # ELF64
        return False
    machine = head[18] | (head[19] << 8)
    return machine == EM_RISCV


def run(args, env=None, timeout=300, cwd=None):
    return subprocess.run(args, capture_output=True, text=True,
                          timeout=timeout, env=env, cwd=cwd)


def main():
    print("\n=== CFabric under qemu-riscv64 (RISC-V Linux user mode) ===")
    qemu = shutil.which("qemu-riscv64") or shutil.which("qemu-riscv64-static")
    if not qemu:
        print("  skipped: qemu-riscv64 not found")
        return 77
    if not is_riscv64_elf(CF):
        print("  skipped: cfabric is not a riscv64 ELF (cross-build it first)")
        return 77

    env = dict(os.environ)
    if "QEMU_LD_PREFIX" not in env:
        for prefix in ("/usr/riscv64-linux-gnu", "/usr/riscv64-linux-gnu/"):
            if os.path.isdir(prefix):
                env["QEMU_LD_PREFIX"] = prefix
                break

    probe = run([qemu, CF, "--version"], env=env, timeout=300)
    if probe.returncode != 0:
        print("  skipped: cfabric does not run under qemu-riscv64: %s"
              % (probe.stderr or probe.stdout).strip()[:200])
        return 77

    fails = 0

    # 1. The differential program suite, executed by the RV64 CFabric under
    #    QEMU and compared with the native clang oracle (same C semantics).
    if not run_tests.test_arch("RV64 (qemu-user)", [qemu, CF], [], 4, target="rv64"):
        fails += 1

    # 2. Multi-TU linking, including large aggregates returned by value.  The
    #    in-process linker is architecture-neutral, so this exercises the RV64
    #    backend across a real ABI boundary.
    import test_link
    clang = shutil.which("clang") or shutil.which("cc")
    with tempfile.TemporaryDirectory() as td:
        sa = os.path.join(td, "sa.c")
        sb = os.path.join(td, "sb.c")
        open(sa, "w").write(test_link.STRUCT_A)
        open(sb, "w").write(test_link.STRUCT_B)
        sref = os.path.join(td, "sref")
        sc = run([clang, "-w", "-o", sref, sa, sb])
        if sc.returncode != 0:
            print("  [FAIL] clang could not build the struct-return reference")
            fails += 1
        else:
            want = run([sref]).stdout
            for order in ((sa, sb), (sb, sa)):
                r = run([qemu, CF, "--link"] + list(order), env=env)
                label = "A then B" if order[0] == sa else "B then A"
                if r.returncode != 0 or r.stdout != want:
                    print("  [FAIL] aggregate returns by value (%s): rc=%d out=%r want=%r err=%r"
                          % (label, r.returncode, r.stdout.strip(), want.strip(),
                             (r.stderr or "").strip()[:200]))
                    fails += 1
                    break
            else:
                print("  [PASS] aggregates of 16/64/100/248 bytes return correctly across TUs")

    if fails:
        print("rv64-linux: %d failure(s)" % fails)
        return 1
    print("RV64 Linux tests passed!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
