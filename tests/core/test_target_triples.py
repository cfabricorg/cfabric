#!/usr/bin/env python3
"""Target triple parsing and --print-target."""
import os
import subprocess
import sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CF = os.path.join(ROOT, "cfabric")

CASES = [
    ("--target=aarch64-freebsd", "aarch64-freebsd"),
    ("--target=x86_64-pc-windows-msvc", "x86_64-windows"),
    ("--target=riscv64-unknown-openbsd", "riscv64-openbsd"),
    ("--target=i686-unknown-netbsd", "i386-netbsd"),
    ("--target=x86_64-apple-darwin", "x86_64-macos"),
    ("--target=armv7-unknown-linux-gnueabihf", "armv7-linux"),
    ("--target=x86_64-unknown-dragonfly", "x86_64-dragonfly"),
    ("--target=aarch64-pc-windows-msvc", "aarch64-windows"),
    ("--target=i686-pc-windows-msvc", "i386-windows"),
    ("--os=openbsd --arch=arm64", "aarch64-openbsd"),
    ("--os=dragonfly --arch=x64", "x86_64-dragonfly"),
    ("--target=i386-dos", "i386-dos"),
    ("--target=i686-unknown-msdos", "i386-dos"),
    ("--os=dos --arch=i686", "i386-dos"),
]


def main():
    for args, want in CASES:
        p = subprocess.run([CF, "--print-target", *args.split()], capture_output=True, text=True)
        if p.returncode != 0 or p.stdout.strip() != "target=" + want:
            print(f"[FAIL] {args}: rc={p.returncode} out={p.stdout!r} err={p.stderr!r}")
            return 1
    for bad in ("--target=", "--target=badthing", "--target=x86_64-plan9", "--target=mips64-linux"):
        p = subprocess.run([CF, "--print-target", bad], capture_output=True, text=True)
        if p.returncode <= 0 or "target triple" not in p.stderr:
            print(f"[FAIL] {bad} should be rejected")
            return 1
    print(f"[PASS] {len(CASES)} target triples")
    return 0


if __name__ == "__main__":
    sys.exit(main())
