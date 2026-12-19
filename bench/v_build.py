#!/usr/bin/env python3
"""Time V executable builds, including startup, C compilation and linking.

    python3 bench/v_build.py --baseline /tmp/old-cfabric --calc ../vtk/app/calc.v

The final executables are run outside the timed region to compare stdout.
"""
import argparse
import os
from pathlib import Path
import re
from statistics import median
import subprocess
import tempfile
import time


ROOT = Path(__file__).resolve().parents[1]
PHASES = re.compile(rb"parse=([\d.]+) ir=([\d.]+) opt=([\d.]+) codegen=([\d.]+)")


def measure(args, tmp, name, source, uses_c):
    modes = ["warm", "-O0"]
    if uses_c:
        modes.insert(0, "empty")
    if args.baseline:
        modes.insert(0, "baseline")
    samples = {mode: [] for mode in modes}
    env = os.environ.copy()
    for key in ("CF_NO_OPT", "CF_SKIP_PASS", "CF_LINK_TRACE", "CF_OPT_TRACE"):
        env.pop(key, None)
    for i in range(-2, args.runs):
        start = i % len(modes)
        for mode in modes[start:] + modes[:start]:
            compiler = args.baseline if mode == "baseline" else args.compiler
            flags = ["-O0"] if mode == "-O0" else []
            cache = "warm" if mode == "-O0" else mode
            if mode == "empty":
                cache = f"empty-{i}"
            env["CF_V_CACHE"] = str(tmp / f"{name}-cache-{cache}")
            cmd = [compiler, *flags, "--stats", "-o", tmp / (name + mode), source]
            begin = time.perf_counter_ns()
            result = subprocess.run(cmd, capture_output=True, env=env)
            wall = (time.perf_counter_ns() - begin) / 1e6
            phases = PHASES.search(result.stderr + result.stdout)
            if result.returncode or not phases:
                raise SystemExit(f"{cmd} failed or omitted --stats\n{result.stderr.decode(errors='replace')}")
            if i >= 0:
                samples[mode].append([wall, *(float(v) / 1000 for v in phases.groups())])

    reference = None
    for mode in modes:
        flags = ["--app-info"] if name == "calc" else []
        output = subprocess.check_output([tmp / (name + mode), *flags])
        if reference is not None and output != reference:
            raise SystemExit(f"{name} stdout differs between {modes[0]} and {mode}")
        reference = output
        times = " ".join(f"{median(column):8.2f}" for column in zip(*samples[mode]))
        print(f"{name:12} {mode:9} {times}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path, default=ROOT / "cfabric")
    parser.add_argument("--baseline", type=Path, help="another CFabric binary to compare")
    parser.add_argument("--calc", type=Path, help="include VTK app/calc.v and run its --app-info")
    parser.add_argument("--runs", type=int, default=9, help="timed builds per mode after two warmups")
    args = parser.parse_args()
    if args.runs < 1:
        parser.error("--runs must be positive")
    args.compiler = args.compiler.resolve()
    if args.baseline:
        args.baseline = args.baseline.resolve()
    print(f"Median of {args.runs} executable builds (ms)")
    print("Program      Mode          Wall    Parse       IR      Opt  Codegen")
    with tempfile.TemporaryDirectory() as directory:
        tmp = Path(directory).resolve()
        for example in ("hello", "control_flow"):
            measure(args, tmp, example, ROOT / "examples/v" / (example + ".v"), False)
        for module, expr in (("math", "math.sqrt(2.0)"), ("os", "os.args.len")):
            source = tmp / (module + ".v")
            source.write_text(f"import {module}\nfn main() {{\n    println({expr})\n}}\n")
            measure(args, tmp, module, source, module == "os")
        if args.calc:
            measure(args, tmp, "calc", args.calc.resolve(), True)


if __name__ == "__main__":
    main()
