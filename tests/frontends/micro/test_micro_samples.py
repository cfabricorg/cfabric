#!/usr/bin/env python3
"""Verify micro-language samples and Java println output."""
import os
import shutil
import subprocess
import sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")
SAMPLES_DIR = os.path.join(ROOT, "examples", "micro")

CASES = [
    ("python/fib.py",       "385"),
    ("rust/sum_sq.rs",      "385"),
    ("go/dot.go",           "385"),
    ("javascript/fir.js",   "385"),
    ("java/Hello.java",     "Hello World"),
    ("java/matmul.java",    "385"),
    ("php/gcd.php",         "385"),
    ("basic/sum.bas",       "385"),
    ("forth/fact.fs",       "385"),
    ("julia/tri.jl",        "385"),
    ("lua/ema.lua",         "385"),
    ("r/stats.r",           "385"),
    ("fortran/stencil.f90", "385"),
    ("pascal/tri.pas",      "385"),
    ("cpp/fib.cpp",         "385"),
    ("csharp/sum.cs",       "385"),
    ("vala/tri.vala",       "385"),
    ("zig/sum_sq.zig",      "385"),
    ("nim/sum_sq.nim",      "385"),
    ("matlab/sum_sq.m",     "385"),
    ("wren/sum_sq.wren",    "385"),
    ("chapel/sum_sq.chpl",  "385"),
]

def run(cmd):
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)

def test_java_println():
    source = os.path.join(ROOT, "tests", "programs", "micro_java_example.java")
    result = run([CFABRIC, source])
    expected = 'Hello World\nclass A { main(String[] args) "%s"\n\n42\n'
    if result.returncode != 0 or result.stdout != expected:
        sys.exit(f"FAIL Java println: got {result.stdout!r}, expected {expected!r}: {result.stderr}")

def main():
    test_java_println()
    has_verilator = shutil.which("verilator") is not None
    for fname, expected in CASES:
        src = os.path.join(SAMPLES_DIR, fname)
        stem = fname.replace("/", "_").replace(".", "_")
        bin_path = f"/tmp/cf_micro_{stem}"
        v_path = f"{bin_path}.v"

        # 1. Native binary compilation & stdout check
        compiler = [CFABRIC, "--lang=microlua"] if fname.endswith(".lua") else [CFABRIC]
        cmd = compiler.copy()
        if fname.endswith(".vala"):
            cmd.append("--profile=libc")
        cmd.extend(["-o", bin_path, src])
        r = run(cmd)
        if r.returncode != 0:
            print(f"FAIL compile {fname}: {r.stderr}")
            sys.exit(1)
        r_run = run([bin_path])
        if r_run.returncode != 0 or r_run.stdout.strip() != expected:
            print(f"FAIL run {fname}: rc={r_run.returncode} got={r_run.stdout.strip()!r} expected={expected!r}")
            sys.exit(1)

        # 2. FPGA Verilog + Testbench emission
        rv = run([*compiler, "--verilog", "--tb", "-o", v_path, src])
        if rv.returncode != 0 or not os.path.exists(v_path):
            print(f"FAIL verilog {fname}: {rv.stderr}")
            sys.exit(1)
        if has_verilator:
            rl = run(["verilator", "--lint-only", "--timing", "-Wall", "-Wno-BLKSEQ", "-Wno-DECLFILENAME", "-Wno-UNUSED", "-Wno-WIDTH", "-Wno-MULTITOP", "-Wno-PINMISSING", v_path])
            if rl.returncode != 0:
                print(f"FAIL verilator lint {fname}: {rl.stderr}")
                sys.exit(1)

        print(f"PASS {fname:20s} -> stdout={r_run.stdout.strip():4s} | verilog={os.path.getsize(v_path)}B")

    print(f"PASS: all {len(CASES)} micro-language samples verified (native + FPGA Verilog)")

if __name__ == "__main__":
    main()
