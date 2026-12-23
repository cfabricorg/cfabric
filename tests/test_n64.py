#!/usr/bin/env python3
"""Nintendo 64 (MIPS R4300i, big-endian MIPS III) target tests.

Checks:
  - Cartridge layout: the supplied IPL3 image stays at offset 0, a 256-byte
    aligned ELF32 follows it, with entry/load at 0x80000400 and a RWX PT_LOAD
    whose p_memsz covers bss.
  - The boot stub sets the stack and enables the FPU.
  - MIPS III instruction selection: no SPECIAL2 (mul/clz), which the R4300i
    lacks; the emitter must lower them (needs llvm-mc for the scan).
  - Rejections: a missing --n64-ipl3 and non-bare-metal output.
  - Floating point is allowed (unlike the PS1's R3000A).

The CPU code itself is covered by the existing mips32 (big-endian) and
mipsel (MIPS-I lowerings) QEMU differential probes.  The VI picture can only
be checked in an N64 emulator.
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
EXAMPLE = os.path.join(ROOT, "examples", "mandelbrot_n64.c")
LLVM_MC = shutil.which("llvm-mc")

N64_BASE = 0x80000400
STUB_SIZE = 0x100


def run(cmd, timeout=120):
    return subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=timeout)


def ipl3_fixture(td):
    """A synthetic .z64 IPL3: magic plus filler, so no bootcode is vendored."""
    path = os.path.join(td, "ipl3.z64")
    blob = bytearray(0x1000)
    blob[0:4] = b"\x80\x37\x12\x40"
    blob[8:12] = struct.pack(">I", N64_BASE)
    for i in range(0x40, 0x1000):
        blob[i] = (i * 7) & 0xFF
    open(path, "wb").write(blob)
    return path


def build(source, out, ipl3=None):
    cmd = [CF, "--arch=n64", "--stats"]
    if ipl3:
        cmd.append("--n64-ipl3=" + ipl3)
    return run(cmd + ["-o", out, source])


def u32(data, off):
    return struct.unpack_from(">I", data, off)[0]


def test_rom_layout(td, ipl3):
    print("\n=== N64 cartridge layout ===")
    rom = os.path.join(td, "mandel.z64")
    r = build(EXAMPLE, rom, ipl3)
    assert r.returncode == 0, "N64 build failed: %s" % r.stderr
    data = open(rom, "rb").read()
    ipl3_data = open(ipl3, "rb").read()
    assert data[:len(ipl3_data)] == ipl3_data, "IPL3 image is not at offset 0"
    elf_off = data.find(b"\x7fELF")
    assert elf_off >= len(ipl3_data), "ELF overlaps the IPL3 image"
    assert elf_off % 256 == 0, "ELF is not 256-byte aligned (IPL3 requirement)"
    e = data[elf_off:]
    assert e[4] == 1 and e[5] == 2, "not a big-endian ELF32"
    assert struct.unpack_from(">H", e, 16)[0] == 2, "not ET_EXEC"
    assert struct.unpack_from(">H", e, 18)[0] == 8, "not EM_MIPS"
    entry = u32(e, 24)
    assert entry == N64_BASE, "bad entry 0x%x" % entry
    p_type, p_off, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags = \
        struct.unpack_from(">IIIIIII", e, 52)
    assert p_type == 1, "not PT_LOAD"
    assert p_vaddr == N64_BASE and p_paddr == N64_BASE, "segment not at 0x80000400"
    assert p_off % 2 == 0, "segment file offset is not 2-byte aligned"
    assert p_memsz >= p_filesz, "p_memsz smaller than p_filesz"
    assert p_flags == 7, "segment is not readable/writable/executable"
    payload = e[p_off:p_off + p_filesz]
    assert len(payload) == p_filesz, "truncated payload"
    stub = payload[:STUB_SIZE]
    assert struct.unpack_from(">I", stub, 0)[0] == 0x3C1D803F, "stub does not start with lui $sp"
    assert struct.unpack_from(">I", stub, 8)[0] == 0x40086000, "stub does not enable the FPU"
    print("  [PASS] IPL3 at 0, ELF32 at 0x%x, entry 0x%08x, filesz %d, memsz %d"
          % (elf_off, entry, p_filesz, p_memsz))


def test_instruction_set(td, ipl3):
    print("\n=== MIPS III instruction selection ===")
    if not LLVM_MC:
        print("  [SKIP] llvm-mc not installed")
        return
    rom = os.path.join(td, "isa.z64")
    r = build(EXAMPLE, rom, ipl3)
    assert r.returncode == 0, "N64 build failed: %s" % r.stderr
    m = re.search(r"code=(\d+) B", r.stderr)
    assert m, "could not read the code size from --stats"
    code_len = int(m.group(1))
    data = open(rom, "rb").read()
    e = data[data.find(b"\x7fELF"):]
    p_off = u32(e, 56)
    code = e[p_off + STUB_SIZE:p_off + STUB_SIZE + code_len]
    hexes = "\n".join(" ".join("0x%02x" % b for b in code[i:i + 4])
                     for i in range(0, len(code), 4))
    d = subprocess.run([LLVM_MC, "--disassemble", "--triple=mips"], input=hexes,
                       capture_output=True, text=True)
    assert d.returncode == 0, "llvm-mc failed: %s" % d.stderr
    forbidden = {"mul", "clz", "rotr", "rotrv", "ext", "ins", "seb", "seh",
                 "movz", "movn", ".word"}
    bad = [ln.strip() for ln in d.stdout.splitlines()
           if ln.startswith("\t") and ln.split() and ln.split()[0] in forbidden]
    assert not bad, "instructions the R4300i cannot execute:\n  " + "\n  ".join(bad[:10])
    assert "mult" in d.stdout and "mflo" in d.stdout, "MUL was not lowered to mult/mflo"
    print("  [PASS] %d bytes of example code use only the MIPS III subset" % code_len)


def test_rejections(td):
    print("\n=== N64 target limits ===")
    r = build(EXAMPLE, os.path.join(td, "no_ipl3.z64"))
    assert r.returncode != 0, "a ROM without IPL3 should be rejected"
    assert "n64-ipl3" in r.stderr, "unexpected diagnostic: %s" % r.stderr
    print("  [PASS] missing IPL3 rejected: %s" % r.stderr.strip().splitlines()[0])

    r = run([CF, "--arch=n64", "-c", "-o", os.path.join(td, "x.o"), EXAMPLE])
    assert r.returncode != 0, "object output should be rejected for N64"
    assert "Nintendo 64" in r.stderr, "unexpected diagnostic: %s" % r.stderr
    print("  [PASS] object output rejected: %s" % r.stderr.strip().splitlines()[0])

    fp = os.path.join(td, "fp.c")
    open(fp, "w").write("int main(int argc, char **argv) {\n"
                        "    float x = argc * 1.5f;\n"
                        "    return (int)x;\n"
                        "}\n")
    r = build(fp, os.path.join(td, "fp.z64"), ipl3_fixture(td))
    assert r.returncode == 0, "floating point should be allowed on the N64: %s" % r.stderr
    print("  [PASS] floating point accepted (the R4300i has an FPU)")


def main():
    if not os.path.exists(CF):
        print("cfabric binary not found; run `make` first")
        return 1
    with tempfile.TemporaryDirectory() as td:
        ipl3 = ipl3_fixture(td)
        test_rom_layout(td, ipl3)
        test_instruction_set(td, ipl3)
        test_rejections(td)
    print("\n[N64] all checks passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
