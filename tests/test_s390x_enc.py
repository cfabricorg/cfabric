#!/usr/bin/env python3
"""Cross-check CFabric's s390x encoders against llvm-mc.

The probe (tests/s390x_enc_probe.c) prints "<assembly text>\\t<hex bytes>".
This script assembles every line with llvm-mc for s390x-linux-gnu and
compares the bytes.  llvm-mc is not a build dependency; without it the test
skips (77).

    python3 tests/test_s390x_enc.py
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PROBE_SRC = os.path.join(ROOT, "tests", "s390x_enc_probe.c")
ENC_SRC = os.path.join(ROOT, "src", "arch", "s390x_enc.c")
INC = os.path.join(ROOT, "src")


def skip(msg):
    print(f"SKIP: {msg}")
    sys.exit(77)


def find_mc():
    candidates = [os.environ.get("LLVM_MC"), "llvm-mc"]
    for name in candidates:
        if name and shutil.which(name):
            return shutil.which(name)
    # Homebrew keeps llvm-mc outside PATH on macOS.
    for base in ("/opt/homebrew/opt/llvm/bin", "/usr/local/opt/llvm/bin"):
        p = os.path.join(base, "llvm-mc")
        if os.path.exists(p):
            return p
    return None


def build_probe(td):
    exe = os.path.join(td, "probe")
    cc = os.environ.get("CC", "cc")
    r = subprocess.run([cc, "-O2", "-std=c99", "-I", INC, "-o", exe,
                        PROBE_SRC, ENC_SRC],
                       capture_output=True, text=True)
    if r.returncode != 0:
        print(r.stderr, file=sys.stderr)
        raise SystemExit("failed to build s390x encoder probe")
    return exe


def assemble(mc, lines, td):
    asm = os.path.join(td, "probe.s")
    with open(asm, "w") as f:
        f.write("\n".join(lines) + "\n")
    r = subprocess.run([mc, "-triple=s390x-linux-gnu", "-show-encoding", asm],
                       capture_output=True, text=True)
    if r.returncode != 0:
        print(r.stderr, file=sys.stderr)
        raise SystemExit("llvm-mc rejected the probe assembly")
    enc = []
    for line in r.stdout.splitlines():
        m = re.search(r"encoding: \[([^\]]*)\]", line)
        if m:
            enc.append(bytes(int(x, 16) for x in m.group(1).split(",")))
    if len(enc) != len(lines):
        raise SystemExit("llvm-mc did not report one encoding per line")
    return enc


def main():
    mc = find_mc()
    if not mc:
        skip("llvm-mc not found")
    with tempfile.TemporaryDirectory() as td:
        exe = build_probe(td)
        out = subprocess.run([exe], capture_output=True, text=True, check=True).stdout
        cases = []
        for line in out.splitlines():
            text, hexbytes = line.split("\t")
            cases.append((text, bytes.fromhex(hexbytes)))
        enc = assemble(mc, [c[0] for c in cases], td)
        bad = 0
        for (text, got), want in zip(cases, enc):
            if got != want:
                bad += 1
                print(f"FAIL {text}\n  cfabric: {got.hex()}\n  llvm-mc: {want.hex()}")
        if bad:
            raise SystemExit(f"{bad} encoder mismatches")
        print(f"ok: {len(cases)} s390x encodings match llvm-mc")


if __name__ == "__main__":
    main()
