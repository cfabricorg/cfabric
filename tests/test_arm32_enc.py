#!/usr/bin/env python3
"""Cross-check CFabric's ARM32 (A32) encoders against clang's ARM assembler.

The probe binary (tests/arm32_enc_probe.c) prints "<assembly text>\\t<word>".
This script assembles each text with `clang --target=armv7-none-eabi
-mcpu=cortex-a15`, extracts .text from the ELF object, and compares the word.

clang is not a build dependency; without it the test skips (77).

    python3 tests/test_arm32_enc.py
"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PROBE_SRC = os.path.join(ROOT, "tests", "arm32_enc_probe.c")
ENC_SRC = os.path.join(ROOT, "src", "arch", "arm32_enc.c")
INC = os.path.join(ROOT, "src")


def skip(msg):
    print(f"SKIP: {msg}")
    sys.exit(77)


def find_clang():
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return shutil.which(name)
    return None


def build_probe(td):
    exe = os.path.join(td, "probe")
    cc = os.environ.get("CC", "cc")
    r = subprocess.run([cc, "-O2", "-std=c99", "-Wall", "-Wextra", "-I", INC,
                        "-o", exe, PROBE_SRC, ENC_SRC],
                       capture_output=True, text=True)
    if r.returncode != 0:
        print(r.stderr, file=sys.stderr)
        raise SystemExit("failed to build encoder probe")
    return exe


def text_section(data):
    e_shoff = struct.unpack_from("<I", data, 0x20)[0]
    e_shentsize = struct.unpack_from("<H", data, 0x2e)[0]
    e_shnum = struct.unpack_from("<H", data, 0x30)[0]
    e_shstrndx = struct.unpack_from("<H", data, 0x32)[0]
    shstr = struct.unpack_from("<I", data, e_shoff + e_shstrndx * e_shentsize + 0x10)[0]
    for i in range(e_shnum):
        base = e_shoff + i * e_shentsize
        name = struct.unpack_from("<I", data, base)[0]
        off = struct.unpack_from("<I", data, base + 0x10)[0]
        size = struct.unpack_from("<I", data, base + 0x14)[0]
        end = data.index(b"\0", shstr + name)
        if data[shstr + name:end] == b".text":
            return data[off:off + size]
    return b""


def assemble_one(td, clang, text):
    src = os.path.join(td, "one.s")
    obj = os.path.join(td, "one.o")
    with open(src, "w") as f:
        f.write("    .text\n    .syntax unified\n    .fpu vfpv3\n    .arm\n    " + text + "\n")
    r = subprocess.run([clang, "--target=armv7-none-eabi", "-mcpu=cortex-a15",
                        "-mfpu=vfpv3", "-c", src, "-o", obj],
                       capture_output=True, text=True)
    if r.returncode != 0:
        return None, r.stderr.strip().splitlines()[-1]
    text_bytes = text_section(open(obj, "rb").read())
    if len(text_bytes) < 4:
        return None, "no .text bytes"
    return struct.unpack_from("<I", text_bytes, 0)[0], None


def main():
    clang = find_clang()
    if not clang:
        skip("no clang for the ARM assembler")
    with tempfile.TemporaryDirectory() as td:
        probe = build_probe(td)
        out = subprocess.run([probe], capture_output=True, text=True)
        if out.returncode != 0:
            raise SystemExit("encoder probe crashed")
        failures = 0
        total = 0
        for line in out.stdout.splitlines():
            asm, word = line.split("\t")
            expected = int(word, 16)
            got, err = assemble_one(td, clang, asm)
            total += 1
            if got is None:
                print(f"  [FAIL] {asm}: assembler error: {err}")
                failures += 1
            elif got != expected:
                print(f"  [FAIL] {asm}: cfabric={expected:08x} clang={got:08x}")
                failures += 1
        print(f"[ARM32 enc] {total - failures}/{total} match clang.")
        if failures:
            sys.exit(1)


if __name__ == "__main__":
    main()
