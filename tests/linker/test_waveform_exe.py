#!/usr/bin/env python3
"""Test cfabric -o standalone executable emission and bench/waveform_tool.c."""
import os
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CF = os.path.join(ROOT, "cfabric")
SRC = os.path.join(ROOT, "bench", "waveform_tool.c")


def main():
    with tempfile.TemporaryDirectory() as tmpdir:
        exe = os.path.join(tmpdir, "wf_cf")
        res = subprocess.run([CF, "-o", exe, SRC], capture_output=True, text=True)
        assert res.returncode == 0, f"cfabric -o failed:\n{res.stderr}"
        assert os.path.exists(exe), "Executable was not created"

        # 1. Built-in synthetic VCD benchmark mode
        run_res = subprocess.run([exe], capture_output=True, text=True)
        assert run_res.returncode == 0, f"Executable failed:\n{run_res.stderr}"
        parts = run_res.stdout.strip().split()
        assert len(parts) == 2, f"Unexpected output: {run_res.stdout!r}"
        assert parts[0] == "730286113963360997", f"Checksum mismatch: {parts[0]}"

        # 2. CLI VCD file mode
        vcd_path = os.path.join(tmpdir, "sample.vcd")
        with open(vcd_path, "w") as f:
            f.write(
                "$timescale 1ns $end\n"
                "$var wire 1 ! clk $end\n"
                "$var wire 4 \" bus $end\n"
                "$enddefinitions $end\n"
                "#0\n0!\nb0000 \"\n"
                "#5\n1!\nb1010 \"\n"
            )
        cli_res = subprocess.run([exe, vcd_path], capture_output=True, text=True)
        assert cli_res.returncode == 0, f"CLI mode failed:\n{cli_res.stderr}"
        assert "signals=2 events=4" in cli_res.stdout, f"Unexpected CLI output: {cli_res.stdout!r}"

    print("PASS: test_waveform_exe.py")


if __name__ == "__main__":
    main()
