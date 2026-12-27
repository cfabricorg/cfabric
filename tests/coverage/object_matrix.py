#!/usr/bin/env python3
"""Measure Linux object compilation across targets without linking or executing."""
import argparse
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
TARGETS = "loongarch64 arm64 arm32 rv32 rv64 mips32 or1k ppc32 s390x x64 i386".split()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("targets", nargs="*", default=TARGETS)
    parser.add_argument("-v", "--verbose", action="store_true", help="show rejected programs")
    args = parser.parse_args()
    programs = sorted((ROOT / "tests/programs").glob("*.c"))
    with tempfile.TemporaryDirectory() as tmp:
        print(f"{'Target':16} {'Objects':>8} {'Rate':>8}")
        for arch in args.targets:
            passed = 0
            for i, program in enumerate(programs):
                obj = Path(tmp) / f"{i}.o"
                obj.unlink(missing_ok=True)
                result = subprocess.run([ROOT / "cfabric", f"--target={arch}-linux",
                                         "-c", "-o", obj, program],
                                        capture_output=True, text=True, timeout=30)
                if result.returncode == 0 and obj.is_file() and obj.stat().st_size:
                    passed += 1
                elif args.verbose:
                    print(f"{arch} {program.name}: {result.stderr.strip()}")
            print(f"{arch:16} {passed:5}/{len(programs)} {passed / len(programs):8.1%}")


if __name__ == "__main__":
    main()
