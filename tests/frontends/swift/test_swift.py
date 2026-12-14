#!/usr/bin/env python3
"""The Swift frontend, S1: the minimal Int subset lowered directly to IR.

No C emission and no VM: a function is a CFabric core and a local is a flop
slot. Each benchmark kernel under bench/swift is compiled by cfabric and its
printed checksum must match the one swiftc produces and the other hosts agree
on (tools/oracle.py checks that comparison); this test keeps the frontend
itself covered without requiring swiftc.
"""
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
CFABRIC = ROOT / "cfabric"
EXPECTED = {"fact": 479001600, "fib": 832040, "gcd": 37476,
            "sumsq": 333833500, "primes": 24133}


def compiler(*args):
    return subprocess.run([str(CFABRIC), *args], capture_output=True, text=True,
                          timeout=180)


def main():
    if not CFABRIC.exists():
        sys.exit("missing cfabric; run make first")
    for name, want in EXPECTED.items():
        path = ROOT / "bench" / "swift" / f"{name}.swift"
        r = compiler(path)
        assert r.returncode == 0 and r.stdout == f"{want}\n", (name, r.returncode, r.stdout, r.stderr)

    r = compiler("--lang=swift", "-e",
                 "var i = 0; var s = 0; while i < 10 { s = s + i; i = i + 1 }; print(s)")
    assert r.returncode == 0 and r.stdout == "45\n", (r.returncode, r.stdout, r.stderr)

    r = compiler("--lang=swift", "-e",
                 "func add(_ a: Int, _ b: Int) -> Int { return a + b }\nprint(add(20, 22))")
    assert r.returncode == 0 and r.stdout == "42\n", (r.returncode, r.stdout, r.stderr)

    r = compiler("--lang=swift", "-e", "print(nope)")
    assert r.returncode != 0 and "unknown variable" in r.stderr, r.stderr

    if shutil.which("verilator"):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "sq.v"
            r = compiler("--verilog", "--tb", "--lang=swift", "-e",
                         "func sq(_ n: Int) -> Int { return n * n }\nprint(sq(7))",
                         "-o", str(out))
            assert r.returncode == 0, r.stderr
            rtl = out.read_text()
            assert "module main (" in rtl and "cfrt_" not in rtl
            obj = Path(tmp) / "obj"
            b = subprocess.run(["verilator", "--binary", "--Wno-lint",
                                "--top-module", "tb_main", "--Mdir", str(obj),
                                "-o", "sim", str(out)], capture_output=True,
                               text=True, timeout=600)
            assert b.returncode == 0, b.stderr
            sim = subprocess.run([str(obj / "sim")], capture_output=True, text=True,
                                 timeout=120)
            assert "PRINTF=49" in sim.stdout, sim.stdout

    print("swift frontend tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
