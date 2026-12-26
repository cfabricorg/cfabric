#!/usr/bin/env python3
"""Internal hosted linker coverage for Wren-native, CORE C and other hosts.

Compilation runs with PATH pointing at a non-existent directory so any hidden
external assembler/linker invocation fails immediately.  Executables are then
checked structurally (and run on the host or via Rosetta where available).
"""
import os
import platform
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CF = os.path.join(ROOT, "cfabric")
NO_TOOLS = {"PATH": "/nonexistent"}


def run(args, env=None, cwd=None):
    e = os.environ.copy()
    if env:
        e.update(env)
    return subprocess.run(args, cwd=cwd, env=e, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True, timeout=120)


def host_arch():
    m = platform.machine().lower()
    return "arm64" if m in ("arm64", "aarch64") else "x64"


def rosetta_works():
    if sys.platform != "darwin" or host_arch() != "arm64":
        return False
    return run(["arch", "-x86_64", "/usr/bin/true"]).returncode == 0


def run_exe(exe, arch=None, env=None):
    if arch == "x64" and host_arch() == "arm64":
        return run(["arch", "-x86_64", exe], env=env)
    return run([exe], env=env)


def check_macho(path, cpu_type, host_run_arch=None):
    b = open(path, "rb").read(32)
    assert b[:4] == b"\xcf\xfa\xed\xfe", "not a Mach-O 64-bit image"
    assert int.from_bytes(b[4:8], "little") == cpu_type, "wrong Mach-O CPU type"
    if shutil.which("codesign"):
        r = run(["codesign", "-v", path])
        assert r.returncode == 0, r
    if shutil.which("otool"):
        r = run(["otool", "-L", path])
        assert r.returncode == 0 and "libSystem" in r.stdout, r.stdout


def check_elf(path, machine):
    b = open(path, "rb").read()
    assert b[:4] == b"\x7fELF" and b[4] == 2 and b[5] == 1
    e_type, e_machine = struct.unpack_from("<HH", b, 16)
    assert e_type == 2 and e_machine == machine, (e_type, e_machine)
    entry = struct.unpack_from("<Q", b, 24)[0]
    assert entry != 0


def check_wren_output(out):
    want = ("hello 42\n[2, 4, 6]\n12\n42\ndone\nél\n"
            "inner\nouter:inner-done\n1398\n5\n")
    assert out == want, repr(out)


WREN_SOURCE = r'''
import "random" for Random
System.print("hello %(6 * 7)")
System.print([1, 2, 3].map {|x| x * 2}.toList)
System.print(Random.new([1, 2, 3, 4, 5, 6, 7, 8]).int(100))
var f = Fiber.new {|x|
  Fiber.yield(x * 2)
  return "done"
}
System.print(f.call(21))
System.print(f.call())
System.print("héllo"[1..3])
var nested = Fiber.new {
  var inner = Fiber.new {
    Fiber.yield("inner")
    return "inner-done"
  }
  Fiber.yield(inner.call())
  return "outer:" + inner.call()
}
System.print(nested.call())
System.print(nested.call())
var stored = []
var i = 0
while (i < 12) {
  var k = i
  stored.add(Fiber.new {
    Fiber.yield(k * 2)
    return k + 100
  })
  i = i + 1
}
var total = 0
for (sf in stored) {
  total = total + sf.call()
  total = total + sf.call()
}
System.print(total)
class NumAcc {
  construct new(v) { _v = v }
  v { _v }
  add(n) {
    _v = _v + n
    return _v
  }
}
var na = NumAcc.new(2)
na.add(3)
System.print(na.v)
'''

C_CORE_SOURCE = r'''
#include <stdio.h>
int main(void) { printf("%u\n", cfrt_mix32(1u, 2u)); return 0; }
'''

TS_CORE_SOURCE = r'''
const xs = [1, 2, 3];
const out = xs.map((x) => x * 2).join(",");
console.log(`core ${out}`);
'''


def main():
    if not os.path.exists(CF):
        print("[SKIP] cfabric not built")
        return 0
    harch = host_arch()
    if sys.platform not in ("darwin", "linux"):
        print("[SKIP] hosted internal linker tests require macOS or Linux")
        return 0

    with tempfile.TemporaryDirectory() as td:
        wren = os.path.join(td, "main.wren")
        with open(wren, "w") as f:
            f.write(WREN_SOURCE)

        # Host-target Wren-native executable: both program and CORE are internal.
        exe = os.path.join(td, "wren-host")
        r = run([CF, "--lang=wren-native", "-o", exe, wren], env=NO_TOOLS)
        assert r.returncode == 0, r.stderr
        r = run_exe(exe)
        assert r.returncode == 0, r.stderr
        check_wren_output(r.stdout)
        r = run_exe(exe, env={"CF_WREN_NATIVE_GC_STRESS": "1"})
        assert r.returncode == 0, r.stderr
        check_wren_output(r.stdout)
        r = run_exe(exe, env={"CF_WREN_NATIVE_GC_STRESS": "1",
                              "CF_WREN_NATIVE_FORCE_DEOPT": "1"})
        assert r.returncode == 0, r.stderr
        check_wren_output(r.stdout)
        if sys.platform == "darwin":
            check_macho(exe, 0x0100000c if harch == "arm64" else 0x01000007)
        else:
            check_elf(exe, 183 if harch == "arm64" else 62)

        # Host C + CORE object merge/fusion.
        csrc = os.path.join(td, "core.c")
        with open(csrc, "w") as f:
            f.write(C_CORE_SOURCE)
        cexe = os.path.join(td, "core-host")
        r = run([CF, "--exe", "-o", cexe, csrc], env=NO_TOOLS)
        assert r.returncode == 0, r.stderr
        r = run_exe(cexe)
        assert r.returncode == 0 and r.stdout.strip() == "2289100554", (r.returncode, r.stdout, r.stderr)

        # TypeScript runtime helpers: internal merge on every host target.
        tssrc = os.path.join(td, "core.ts")
        with open(tssrc, "w") as f:
            f.write(TS_CORE_SOURCE)
        tsexe = os.path.join(td, "ts-core")
        r = run([CF, "--exe", "-o", tsexe, tssrc], env=NO_TOOLS)
        assert r.returncode == 0, r.stderr
        r = run_exe(tsexe)
        assert r.returncode == 0 and r.stdout == "core 2,4,6\n", (r.returncode, r.stdout, r.stderr)

        # Both frontends call helpers from a separately compiled runtime.
        for sample in ("python/fib.py", "rust/sum_sq.rs"):
            src = os.path.join(ROOT, "examples", "micro", sample)
            program = os.path.join(td, os.path.basename(sample) + "-host")
            r = run([CF, "--exe", "-o", program, src], env=NO_TOOLS)
            assert r.returncode == 0, (sample, r.stderr)
            r = run_exe(program)
            assert r.returncode == 0 and r.stdout.strip() == "385", (sample, r)

        # x86-64 on macOS/Linux: run through Rosetta on arm64 macOS when able.
        if sys.platform == "darwin" and harch == "arm64":
            x64exe = os.path.join(td, "wren-x64")
            r = run([CF, "--lang=wren-native", "--arch=x64", "-o", x64exe, wren],
                    env=NO_TOOLS)
            assert r.returncode == 0, r.stderr
            check_macho(x64exe, 0x01000007)
            if rosetta_works():
                r = run_exe(x64exe, "x64")
                assert r.returncode == 0, r.stderr
                check_wren_output(r.stdout)
                r = run_exe(x64exe, "x64",
                            env={"CF_WREN_NATIVE_GC_STRESS": "1"})
                assert r.returncode == 0, r.stderr
                check_wren_output(r.stdout)
                r = run_exe(x64exe, "x64",
                            env={"CF_WREN_NATIVE_GC_STRESS": "1",
                                 "CF_WREN_NATIVE_FORCE_DEOPT": "1"})
                assert r.returncode == 0, r.stderr
                check_wren_output(r.stdout)
            x64core = os.path.join(td, "core-x64")
            r = run([CF, "--arch=x64", "--exe", "-o", x64core, csrc], env=NO_TOOLS)
            assert r.returncode == 0, r.stderr
            check_macho(x64core, 0x01000007)
            if rosetta_works():
                r = run_exe(x64core, "x64")
                assert r.returncode == 0 and r.stdout.strip() == "2289100554", (r.returncode, r.stdout, r.stderr)
            x64ts = os.path.join(td, "ts-x64")
            r = run([CF, "--arch=x64", "--exe", "-o", x64ts, tssrc], env=NO_TOOLS)
            assert r.returncode == 0, r.stderr
            check_macho(x64ts, 0x01000007)
            if rosetta_works():
                r = run_exe(x64ts, "x64")
                assert r.returncode == 0 and r.stdout == "core 2,4,6\n", (r.returncode, r.stdout, r.stderr)

        # Cross-target self-contained Linux ELF executables for both native
        # architectures, still without any external tool on PATH.
        for target, machine in (("aarch64-linux", 183), ("x86_64-linux", 62)):
            out = os.path.join(td, "wren-" + target)
            r = run([CF, "--lang=wren-native", "--target=" + target,
                     "-o", out, wren], env=NO_TOOLS)
            assert r.returncode == 0, (target, r.stderr)
            check_elf(out, machine)
            if sys.platform == "linux" and (
                    (target == "x86_64-linux" and harch == "x64") or
                    (target == "aarch64-linux" and harch == "arm64")):
                r = run_exe(out)
                assert r.returncode == 0, r.stderr
                check_wren_output(r.stdout)
            core_out = os.path.join(td, "core-" + target)
            r = run([CF, "--target=" + target, "--exe", "-o", core_out, csrc],
                    env=NO_TOOLS)
            assert r.returncode == 0, (target, r.stderr)
            check_elf(core_out, machine)
            ts_out = os.path.join(td, "ts-" + target)
            r = run([CF, "--target=" + target, "--exe", "-o", ts_out, tssrc],
                    env=NO_TOOLS)
            assert r.returncode == 0, (target, r.stderr)
            check_elf(ts_out, machine)

        # --linker=system keeps the external path controllable.  With no cc on
        # PATH it must fail instead of silently taking the internal path; with
        # a real cc it must still produce a working executable.
        sysexe = os.path.join(td, "wren-system")
        r = run([CF, "--linker=system", "--lang=wren-native", "-o", sysexe, wren],
                env=NO_TOOLS)
        assert r.returncode != 0, "explicit system linker unexpectedly succeeded without cc"
        r = run([CF, "--linker=cfabric", "--lang=wren-native", "-o", sysexe, wren],
                env=NO_TOOLS)
        assert r.returncode == 0, r.stderr
        check_wren_output(run_exe(sysexe).stdout)
        if shutil.which("cc"):
            r = run([CF, "--linker=system", "--lang=wren-native", "-o", sysexe, wren])
            assert r.returncode == 0, r.stderr
            check_wren_output(run_exe(sysexe).stdout)

    print("[PASS] internal hosted linker (Wren-native, CORE C, x64, Linux ELF, fallback)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
