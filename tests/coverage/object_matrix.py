#!/usr/bin/env python3
"""Measure Linux object compilation across targets without linking or executing."""
import argparse
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
# ELF class, byte order, e_machine
TARGETS = {
    "loongarch64": (2, 1, 258),
    "arm64": (2, 1, 183),
    "arm32": (1, 1, 40),
    "rv32": (1, 1, 243),
    "rv64": (2, 1, 243),
    "mips32": (1, 2, 8),
    "or1k": (1, 2, 92),
    "ppc32": (1, 2, 20),
    "s390x": (2, 2, 22),
    "x64": (2, 1, 62),
    "i386": (1, 1, 3),
}


def valid_object(path, arch):
    if not path.is_file():
        return False
    with path.open("rb") as obj:
        header = obj.read(64)
    cls, endian, machine = TARGETS[arch]
    order = "little" if endian == 1 else "big"
    return (len(header) >= (52 if cls == 1 else 64)
            and header[:7] == b"\x7fELF" + bytes([cls, endian, 1])
            and int.from_bytes(header[16:18], order) == 1  # ET_REL
            and int.from_bytes(header[18:20], order) == machine)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("targets", nargs="*", default=list(TARGETS))
    parser.add_argument("-v", "--verbose", action="store_true", help="show rejected programs")
    args = parser.parse_args()
    for arch in args.targets:
        if arch not in TARGETS:
            parser.error(f"unknown matrix target {arch}")
    failed = False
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
                if result.returncode == 0 and valid_object(obj, arch):
                    passed += 1
                elif args.verbose:
                    reason = result.stderr.strip() or "missing or incorrect ELF header"
                    print(f"{arch} {program.name}: {reason}")
            failed |= passed != len(programs)
            print(f"{arch:16} {passed:5}/{len(programs)} {passed / len(programs):8.1%}")
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
