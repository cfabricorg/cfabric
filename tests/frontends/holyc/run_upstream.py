#!/usr/bin/env python3
"""Compare native or LLVM builds against a trusted aholyc checkout."""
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
    llvm = "--llvm" in sys.argv
    cases = EXAMPLES + TESTS
    if not llvm and platform.machine().lower().startswith("riscv"):
        cases.remove("bits")  # RV64 has no byte atomic RMW lowering.
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "program"
        def build(src, *extra):
            if llvm:
                module = exe.with_suffix(".ll")
                check(b"", CF, "-I", root, "--llvm", "-o", module, src)
                check(b"", "clang", "-O2", module, *extra, "-lm", "-o", exe)
            else:
                check(b"", CF, "-I", root, "--exe", "-o", exe, src, *extra)

        for name in cases:
            base = "args" if name == "args-none" else name
            src = (root / "examples" if name in EXAMPLES else tests) / (base + ".HC")
            args = ["alpha", "two words", "", "-x", "not-source.HC"] if name == "args" else []
            expected = (tests / "expected" / (name + ".out")).read_bytes()
            if not llvm:
                check(expected, CF, "-I", root, src, *args)
            build(src)
            check(expected, exe, *args)
        mode = "through LLVM IR and Clang" if llvm else "in both JIT and executable modes"
        print(f"Matched {len(cases)} aholyc programs {mode}")
        if "--with-c" in sys.argv:
            build(tests / "varargs.HC", tests / "varargs_ffi.c")
            check((tests / "expected" / "varargs_ffi.out").read_bytes(), exe)
            print("Matched the mixed HolyC and C variadic call test")


if __name__ == "__main__":
    main()
