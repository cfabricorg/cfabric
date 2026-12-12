#!/usr/bin/env python3
"""Cross-check CFabric's RV64C encoders against LLVM's RISC-V assembler.

The probe binary (tests/backends/rv64/rv64_enc_probe.c) prints "<assembly text>\\t<word>\\t2".
This script feeds each text to `llvm-mc -triple=riscv64 -mattr=+c
-show-encoding`, reads the emitted bytes, and compares them.

LLVM is not a build dependency; without llvm-mc the test skips (77).

    python3 tests/backends/rv64/test_rv64_enc.py
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
PROBE_SRC = os.path.join(ROOT, "tests", "backends", "rv64", "rv64_enc_probe.c")
ENC_SRC = os.path.join(ROOT, "src", "arch", "rv64_enc.c")
INC = os.path.join(ROOT, "src")

MC = (os.environ.get("LLVM_MC")
      or shutil.which("llvm-mc")
      or "/opt/homebrew/opt/llvm/bin/llvm-mc")


def skip(msg):
    print(f"SKIP: {msg}")
    sys.exit(77)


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


def assemble_one(td, text):
    """Return the 16-bit word LLVM emits for one instruction."""
    src = os.path.join(td, "one.s")
    with open(src, "w") as f:
        f.write("    " + text + "\n")
    r = subprocess.run([MC, "-triple=riscv64", "-mattr=+c,+m,+a,+f,+d",
                        "-show-encoding", src],
                       capture_output=True, text=True)
    if r.returncode != 0:
        return None, r.stderr.strip()
    m = re.search(r"encoding: \[([0-9a-fx, ]+)\]", r.stdout)
    if not m:
        return None, "no encoding in llvm-mc output"
    raw = [int(x, 16) for x in m.group(1).split(",")]
    if len(raw) != 2:
        return None, f"expected 2 bytes, got {len(raw)}"
    return raw[0] | (raw[1] << 8), None


def main():
    if not os.path.exists(MC):
        skip(f"llvm-mc not found ({MC})")

    with tempfile.TemporaryDirectory() as td:
        probe = build_probe(td)
        out = subprocess.run([probe], capture_output=True, text=True)
        if out.returncode != 0:
            raise SystemExit("encoder probe failed")

        fails = total = 0
        for line in out.stdout.splitlines():
            if not line.strip():
                continue
            text, want_s, width_s = line.split("\t")
            want = int(want_s, 16)
            total += 1
            got, err = assemble_one(td, text)
            if got is None:
                print(f"FAIL {text!r}: {err}")
                fails += 1
            elif got != want:
                print(f"FAIL {text!r}: cfabric=0x{want:04x} llvm=0x{got:04x}")
                fails += 1

        if fails:
            print(f"\n{fails}/{total} RV64C encodings mismatched")
            return 1
        print(f"\nOK: {total}/{total} RV64C encodings match llvm-mc")
        return 0


if __name__ == "__main__":
    sys.exit(main())
