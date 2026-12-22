#!/usr/bin/env python3
"""PlayStation 1 (MIPS R3000A, little-endian MIPS I) backend tests.

Checks:
  - PS-X EXE structure: magic, entry/load at 0x80010000, file size, stack.
  - MIPS I instruction selection in the Mandelbrot example: no SPECIAL2
    (mul/clz), no ll/sc/sync, no COP1 (the R3000A has neither FPU nor ll/sc).
  - Rejections: runtime floating point and atomics report clear diagnostics.
  - Little-endian differential execution of tests/mips32/probe.c under
    qemu-system-mipsel -M malta (the `--target=mipsel-bare` test flavour
    shares the PS1 codegen; the PS1 itself needs an emulator for the GPU).

Tools are optional: the QEMU probe skips without qemu-system-mipsel and the
instruction scan skips without llvm-mc.
"""
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CF = os.path.join(ROOT, "cfabric")
HELLO = os.path.join(ROOT, "tests", "ps1", "hello.c")
EXAMPLE = os.path.join(ROOT, "examples", "mandelbrot_ps1.c")
PROBE = os.path.join(ROOT, "tests", "mips32", "probe.c")
QEMU = shutil.which("qemu-system-mipsel")
LLVM_MC = shutil.which("llvm-mc")

PSX_BASE = 0x80010000
PSX_STACK = 0x801FFFF0
QEMU_ARGS = ["-M", "malta", "-display", "none",
             "-serial", "null", "-serial", "null", "-serial", "stdio"]

FORBIDDEN = {
    "mul", "clz", "ll", "sc", "sync", "madd", "msub", "madd.s", "madd.d",
    "msub.s", "msub.d", "rotr", "rotrv", "ext", "ins", "seb", "seh",
    "movz", "movn", "teq", "tne", "tge", "tlt",
    "lwc1", "swc1", "ldc1", "sdc1", "mfc1", "mtc1", "cfc1", "ctc1",
    "bc1t", "bc1f",
}


def run(cmd, timeout=120):
    return subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True,
                          timeout=timeout)


def build(source, out, extra=()):
    r = run([CF, "--arch=ps1", "--stats"] + list(extra) + ["-o", out, source])
    return r


def u32(data, off):
    return struct.unpack_from("<I", data, off)[0]


def test_exe_header(td):
    print("\n=== PS-X EXE structure ===")
    exe = os.path.join(td, "hello.exe")
    r = build(HELLO, exe)
    assert r.returncode == 0, "PS1 build failed: %s" % r.stderr
    data = open(exe, "rb").read()
    assert data[:8] == b"PS-X EXE", "missing PS-X EXE magic"
    assert u32(data, 0x10) == PSX_BASE, "bad initial PC 0x%x" % u32(data, 0x10)
    assert u32(data, 0x18) == PSX_BASE, "bad load address 0x%x" % u32(data, 0x18)
    assert u32(data, 0x1C) == len(data) - 0x800, "file size field does not match the image"
    assert u32(data, 0x30) == PSX_STACK, "bad initial stack 0x%x" % u32(data, 0x30)
    assert len(data) > 0x800, "no payload"
    first = u32(data, 0x800)
    assert first == 0x3C1D801F, "stub does not start with lui $sp, 0x801F (got 0x%08x)" % first
    print("  [PASS] PS-X EXE header: entry/load 0x%08x, %d-byte payload, sp 0x%08x"
          % (PSX_BASE, len(data) - 0x800, PSX_STACK))


def test_instruction_set(td):
    print("\n=== MIPS I instruction selection ===")
    if not LLVM_MC:
        print("  [SKIP] llvm-mc not installed")
        return
    exe = os.path.join(td, "mandel.exe")
    r = build(EXAMPLE, exe)
    assert r.returncode == 0, "Mandelbrot build failed: %s" % r.stderr
    m = re.search(r"code=(\d+) B", r.stderr)
    assert m, "could not read the code size from --stats"
    code = int(m.group(1))
    data = open(exe, "rb").read()
    chunk = data[0x800 + 0x100:0x800 + 0x100 + code]
    hexes = "\n".join(" ".join("0x%02x" % b for b in chunk[i:i + 4])
                     for i in range(0, len(chunk), 4))
    d = subprocess.run([LLVM_MC, "--disassemble", "--triple=mipsel"], input=hexes,
                       capture_output=True, text=True)
    assert d.returncode == 0, "llvm-mc failed: %s" % d.stderr
    bad = []
    for line in d.stdout.splitlines():
        if not line.startswith("\t"):
            continue
        parts = line.split()
        if not parts:
            continue
        mn = parts[0]
        if mn == ".word" or mn in FORBIDDEN or mn.endswith(".s") or mn.endswith(".d"):
            bad.append(line.strip())
    assert not bad, "instructions the R3000A cannot execute:\n  " + "\n  ".join(bad[:10])
    print("  [PASS] %d bytes of example code use only the MIPS I subset" % code)


def test_rejections(td):
    print("\n=== PS1 target limits ===")
    fp = os.path.join(td, "fp.c")
    with open(fp, "w") as f:
        f.write("int main(int argc, char **argv) {\n"
                "    float x = argc * 1.5f;\n"
                "    return (int)x;\n"
                "}\n")
    r = build(fp, os.path.join(td, "fp.exe"))
    assert r.returncode != 0, "floating point should be rejected for PS1"
    assert "floating point" in r.stderr, "unexpected FP diagnostic: %s" % r.stderr
    print("  [PASS] floating point rejected: %s" % r.stderr.strip().splitlines()[0])

    atom = os.path.join(td, "atom.c")
    with open(atom, "w") as f:
        f.write("int main(void) {\n"
                "    int x = 0;\n"
                "    return __atomic_fetch_add(&x, 1, __ATOMIC_SEQ_CST);\n"
                "}\n")
    r = build(atom, os.path.join(td, "atom.exe"))
    assert r.returncode != 0, "atomics should be rejected for PS1"
    assert "atomics are not supported" in r.stderr, "unexpected atomic diagnostic: %s" % r.stderr
    print("  [PASS] atomics rejected: %s" % r.stderr.strip().splitlines()[0])

    r = run([CF, "--arch=ps1", "-c", "-o", os.path.join(td, "hello.o"), HELLO])
    assert r.returncode != 0, "object output should be rejected for PS1"
    assert "PS-X EXE" in r.stderr, "unexpected object-output diagnostic: %s" % r.stderr
    print("  [PASS] object output rejected: %s" % r.stderr.strip().splitlines()[0])


def test_qemu_differential(td):
    print("\n=== Little-endian MIPS differential probe (qemu malta) ===")
    if not QEMU:
        print("  [SKIP] qemu-system-mipsel not installed")
        return
    cc = next((shutil.which(n) for n in ("clang", "cc", "gcc") if shutil.which(n)), None)
    if not cc:
        print("  [SKIP] no host C compiler for the reference build")
        return
    elf = os.path.join(td, "probe_le.elf")
    ref = os.path.join(td, "probe_host")
    r = run([CF, "--target=mipsel-bare", "-o", elf, PROBE])
    assert r.returncode == 0, "mipsel probe build failed: %s" % r.stderr
    data = open(elf, "rb").read()
    assert data[0:4] == b"\x7fELF" and data[4] == 1 and data[5] == 1, \
        "not a little-endian ELF32 image"
    assert struct.unpack_from("<H", data, 0x12)[0] == 8, "not EM_MIPS"
    r = run([cc, "-O1", "-std=c99", "-o", ref, PROBE])
    assert r.returncode == 0, "host reference build failed: %s" % r.stderr
    want = run([ref]).stdout
    try:
        q = run([QEMU] + QEMU_ARGS + ["-kernel", elf], timeout=6)
        got = q.stdout
    except subprocess.TimeoutExpired as exc:
        got = exc.stdout or ""
        if isinstance(got, bytes):
            got = got.decode("latin-1")
    if got != want:
        import difflib
        diff = "".join(difflib.unified_diff(want.splitlines(True), got.splitlines(True),
                                           fromfile="host", tofile="mipsel"))
        raise AssertionError("little-endian MIPS output differs from the host:\n" + diff)
    print("  [PASS] qemu-system-mipsel output matches the host reference (%d lines)"
          % len(want.splitlines()))


def main():
    if not os.path.exists(CF):
        print("cfabric binary not found; run `make` first")
        return 1
    with tempfile.TemporaryDirectory() as td:
        test_exe_header(td)
        test_instruction_set(td)
        test_rejections(td)
        test_qemu_differential(td)
    print("\n[PS1] all checks passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
