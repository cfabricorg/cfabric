#!/usr/bin/env python3
"""Compare the JIT and hosted executables against a trusted aholyc checkout."""
from pathlib import Path
import platform
import subprocess
import sys
import tempfile

CF = Path(__file__).resolve().parents[3] / "cfabric"
EXAMPLES = """
    arena bits classes defaultargs exceptions exe exe_symbols exetokens fib
    fizzbuzz font function_pointers goto hello inih json lastclass linear
    markdown memory offsets operators pool regex strbuf strings strs subint
    switch text varargs
""".split()
TESTS = ["align", "args", "args-none", "asm", "exceptions_lowering", "hints"]


def check(expected, *cmd):
    proc = subprocess.run(cmd, capture_output=True, timeout=15)
    if proc.returncode or proc.stdout != expected:
        raise SystemExit(f"{cmd} exited with {proc.returncode}\n{proc.stderr.decode(errors='replace')}"
                         f"\nExpected {expected!r}\nReceived {proc.stdout!r}")


def main():
    root = Path(sys.argv[1]).resolve()
    tests = root / "tests"
    if not (tests / "expected").is_dir():
        raise SystemExit(f"Set AHOLYC_ROOT to an aholyc checkout. Missing {tests / 'expected'}")
    cases = EXAMPLES + TESTS
    if platform.machine().lower().startswith("riscv"):
        cases.remove("bits")  # RV64 has no byte atomic RMW lowering.
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "program"
        for name in cases:
            base = "args" if name == "args-none" else name
            src = (root / "examples" if name in EXAMPLES else tests) / (base + ".HC")
            args = ["alpha", "two words", "", "-x", "not-source.HC"] if name == "args" else []
            expected = (tests / "expected" / (name + ".out")).read_bytes()
            check(expected, CF, "-I", root, src, *args)
            check(b"", CF, "-I", root, "--exe", "-o", exe, src)
            check(expected, exe, *args)
        print(f"Matched {len(cases)} aholyc programs in both JIT and executable modes")
        if "--with-c" in sys.argv:
            check(b"", CF, "--exe", "-o", exe, tests / "varargs.HC", tests / "varargs_ffi.c")
            check((tests / "expected" / "varargs_ffi.out").read_bytes(), exe)
            print("Matched the mixed HolyC and C variadic call test")


if __name__ == "__main__":
    main()
