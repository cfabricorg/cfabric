#!/usr/bin/env python3
"""Cross-check CFabric's Xtensa encoder against the Espressif assembler.

The probe binary (tests/backends/xtensa/xtensa_enc_probe.c) prints "<assembly text>\\t<word>".
This script feeds each text to the real `xtensa-esp-elf-as`, reads the emitted
instruction back with objdump, and compares the 24-bit words byte for byte.

The toolchain is not a build dependency of CFabric; point ADDR at it:

    XTENSA_TOOLCHAIN=/tmp/xtensa-toolchain python3 tests/backends/xtensa/test_xtensa_enc.py

Exit status 0 = every instruction matched, 1 = mismatch/failure, 77 = skip.
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
PROBE_SRC = os.path.join(ROOT, "tests", "backends", "xtensa", "xtensa_enc_probe.c")
ENC_SRC = os.path.join(ROOT, "src", "arch", "xtensa_enc.c")
ENC_INC = os.path.join(ROOT, "src")

TC = os.environ.get("XTENSA_TOOLCHAIN", "/tmp/xtensa-toolchain")
AS = os.path.join(TC, "bin", "xtensa-esp-elf-as")
OBJDUMP = os.path.join(TC, "bin", "xtensa-esp-elf-objdump")
DYNCONFIG = os.path.join(TC, "lib", "xtensa_esp32.so")


def skip(msg):
    print(f"SKIP: {msg}")
    sys.exit(77)


def build_probe(td):
    exe = os.path.join(td, "probe")
    cc = os.environ.get("CC", "cc")
    r = subprocess.run([cc, "-O2", "-std=c99", "-Wall", "-Wextra", "-I", ENC_INC,
                        "-o", exe, PROBE_SRC, ENC_SRC],
                       capture_output=True, text=True)
    if r.returncode != 0:
        print(r.stderr, file=sys.stderr)
        raise SystemExit("failed to build encoder probe")
    return exe


def assemble_one(td, text):
    """Assemble a single instruction; return (word, hex-bytes, error)."""
    src = os.path.join(td, "one.s")
    obj = os.path.join(td, "one.o")
    with open(src, "w") as f:
        f.write("    .text\n    .align 4\n")
        # A relative branch/jump/call needs a following byte to exist; the
        # .+8 form only references the address, so a trailing nop is enough.
        f.write("    " + text + "\n    nop\n")
    r = subprocess.run([AS, f"--dynconfig={DYNCONFIG}", "--no-transform",
                        "-o", obj, src], capture_output=True, text=True)
    if r.returncode != 0:
        return None, None, r.stderr.strip()
    d = subprocess.run([OBJDUMP, "-d", obj], capture_output=True, text=True).stdout
    m = re.search(r"^\s*[0-9a-f]+:\s+([0-9a-f]+)\s", d, re.M)
    if not m:
        return None, None, "no instruction decoded"
    return int(m.group(1), 16), m.group(1), None


def main():
    if not os.path.exists(AS) or not os.path.exists(OBJDUMP):
        skip(f"Espressif Xtensa toolchain not found at {TC}")

    with tempfile.TemporaryDirectory() as td:
        probe = build_probe(td)
        out = subprocess.run([probe], capture_output=True, text=True)
        if out.returncode != 0:
            raise SystemExit("encoder probe failed")

        fails = 0
        total = 0
        l32r_want = None
        bcall_want = None
        for line in out.stdout.splitlines():
            if not line.strip():
                continue
            text, want_s, width_s = line.split("\t")
            want = int(want_s, 16)
            width = int(width_s)
            if text.startswith("l32r "):
                l32r_want = want
                continue
            if text == "call0 .Lfoo":
                bcall_want = want
                continue
            got, got_hex, err = assemble_one(td, text)
            total += 1
            if got is None:
                print(f"FAIL {text!r}: assembler rejected it: {err}")
                fails += 1
            elif got != want:
                print(f"FAIL {text!r}: cfabric=0x{want:06x} asm=0x{got:06x}")
                fails += 1
            elif len(got_hex) != width * 2:
                print(f"FAIL {text!r}: expected {width}-byte encoding, got {len(got_hex)//2} (0x{got:06x})")
                fails += 1

        # Backward CALL0: 16 nops put .Lfoo at 0 and the call at 0x30.
        src = os.path.join(td, "bcall.s")
        obj = os.path.join(td, "bcall.o")
        with open(src, "w") as f:
            f.write("    .text\n    .align 4\n.Lfoo:\n")
            f.write("    nop\n" * 16)
            f.write("    call0 .Lfoo\n")
        r = subprocess.run([AS, f"--dynconfig={DYNCONFIG}", "--no-transform",
                            "-o", obj, src], capture_output=True, text=True)
        if r.returncode == 0 and bcall_want is not None:
            d = subprocess.run([OBJDUMP, "-d", obj], capture_output=True, text=True).stdout
            m = re.search(r"^\s*[0-9a-f]+:\s+([0-9a-f]+)\s+call0", d, re.M)
            total += 1
            if not m or int(m.group(1), 16) != bcall_want:
                print(f"FAIL backward call0: cflash=0x{bcall_want:06x} asm={m.group(1) if m else 'n/a'}")
                fails += 1

        # L32R is PC-relative; check the derived formula against a real pool.
        src = os.path.join(td, "l32r.s")
        obj = os.path.join(td, "l32r.o")
        with open(src, "w") as f:
            f.write("    .text\n    .align 4\n"
                    ".L1:\n    .word 0x12345678\n"
                    "f:\n    l32r a2, .L1\n")
        r = subprocess.run([AS, f"--dynconfig={DYNCONFIG}", "--no-transform",
                            "-o", obj, src], capture_output=True, text=True)
        if r.returncode == 0 and l32r_want is not None:
            d = subprocess.run([OBJDUMP, "-d", obj], capture_output=True, text=True).stdout
            m = re.search(r"^\s*[0-9a-f]+:\s+([0-9a-f]+)\s+l32r", d, re.M)
            total += 1
            if not m or int(m.group(1), 16) != l32r_want:
                print(f"FAIL l32r a2, .L1: cflash=0x{l32r_want:06x} asm={m.group(1) if m else 'n/a'}")
                fails += 1

        if fails:
            print(f"\n{fails}/{total} Xtensa encodings mismatched")
            return 1
        print(f"OK: {total}/{total} Xtensa encodings match xtensa-esp-elf-as")
        return 0


if __name__ == "__main__":
    sys.exit(main())
