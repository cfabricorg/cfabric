#!/usr/bin/env python3
"""Focused Tier 1 test suite for the modular MicroRust (src/micro/rust/) compiler."""

import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CF = os.path.join(ROOT, "cfabric")


def run_rs(src, expect_out=None, expect_fail=False):
    with tempfile.NamedTemporaryFile(mode="w", suffix=".rs", delete=False) as f:
        f.write(src)
        path = f.name
    try:
        res = subprocess.run([CF, path], capture_output=True, text=True)
        if expect_fail:
            assert res.returncode != 0, f"expected failure, got exit 0:\n{res.stdout}"
            return res.stderr
        assert res.returncode == 0, f"unexpected failure ({res.returncode}):\n{res.stderr}"
        if expect_out is not None:
            assert res.stdout.strip() == expect_out, (
                f"expected {expect_out!r}, got {res.stdout.strip()!r}"
            )
        return res.stdout
    finally:
        os.unlink(path)


def test_examples():
    for rel, expected in [
        ("examples/micro/rust/sum_sq.rs", "385"),
        ("examples/fpga/mimas_v2/vga_bars.rs", "538"),
    ]:
        res = subprocess.run([CF, os.path.join(ROOT, rel)], capture_output=True, text=True)
        assert res.returncode == 0, f"{rel} failed:\n{res.stderr}"
        assert res.stdout.strip() == expected, f"{rel}: {res.stdout!r} != {expected!r}"


def test_core_language():
    # Implicit tail return + forward call + precedence + hex/bin/underscore literals
    run_rs(
        """
        /* nested /* block */ comment */
        fn main() -> i32 {
            let x: i64 = compute(0x10, 0b1_010);
            println!("{}", x);
            0
        }
        fn compute(a: i64, b: i64) -> i64 {
            a + b * 2 - 1
        }
        """,
        expect_out="35",
    )

    # if/else expression, while, loop/break/continue, for ..= inclusive
    run_rs(
        """
        fn max2(a: i64, b: i64) -> i64 {
            if a > b { a } else { b }
        }
        fn main() -> i32 {
            let mut s: i64 = 0;
            for i in 1..=5 {
                s += i;
            }
            let mut w: i64 = 0;
            while w < 4 {
                w += 1;
            }
            let mut k: i64 = 0;
            loop {
                k += 1;
                if k == 2 { continue; }
                if k >= 5 { break; }
                s += k;
            }
            let r: i64 = max2(s, w) + (3.7 as i64);
            println!("{}", r);
            0
        }
        """,
        expect_out="26",
    )


def test_diagnostics():
    err = run_rs(
        "fn main() -> i32 {\n    let x: i32 = ;\n    0\n}\n",
        expect_fail=True,
    )
    assert "microrust:" in err, f"expected microrust diagnostic prefix, got: {err!r}"
    assert "2:" in err, f"expected line 2 in diagnostic, got: {err!r}"


def test_verilog():
    verilator = shutil.which("verilator")
    yosys = shutil.which("yosys")
    with tempfile.TemporaryDirectory() as tmp:
        for rel in [
            "examples/fpga/mimas_v2/vga_bars.rs",
            "examples/micro/rust/sum_sq.rs",
        ]:
            out_v = os.path.join(tmp, os.path.basename(rel).replace(".rs", ".v"))
            res = subprocess.run(
                [CF, "--verilog", "-o", out_v, os.path.join(ROOT, rel)],
                capture_output=True, text=True,
            )
            assert res.returncode == 0, f"--verilog {rel} failed:\n{res.stderr}"
            if verilator:
                vr = subprocess.run(
                    [verilator, "--lint-only", "-Wno-WIDTHEXPAND", "-Wno-WIDTHTRUNC", "-Wno-MULTITOP", out_v],
                    capture_output=True, text=True,
                )
                assert vr.returncode == 0, f"verilator failed on {rel}:\n{vr.stderr}"
            if yosys:
                yr = subprocess.run(
                    [yosys, "-q", "-p", f"read_verilog {out_v}; proc; check"],
                    capture_output=True, text=True,
                )
                assert yr.returncode == 0, f"yosys failed on {rel}:\n{yr.stderr}"


def main():
    test_examples()
    test_core_language()
    test_diagnostics()
    test_verilog()
    print("microrust Tier 1: all tests passed")


if __name__ == "__main__":
    main()
