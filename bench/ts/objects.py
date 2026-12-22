#!/usr/bin/env python3
"""Measure object probes at two lengths to separate loop cost from startup."""
import argparse
import random
import re
import statistics
import subprocess
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def measure(probe, out, baseline, program=None):
    if program is None:
        source = Path(__file__).with_name(probe + ".ts").read_text()
        count = int(re.search(r"console\.log\(sum\((\d+)\)\)", source)[1])
        programs = {1: source, 10: source.replace(f"sum({count})", f"sum({count * 10})")}
    else:
        programs = {1: program}
    commands = {}
    for scale, source in programs.items():
        path = out / f"{probe}{scale}.ts"
        path.write_text(source)
        for mode, compiler in (("CFabric", ROOT / "cfabric"), ("Before", baseline)):
            if not compiler or (mode == "Before" and scale > 1):
                continue
            exe = out / f"{mode}-{probe}{scale}"
            subprocess.run([compiler, "--exe", "-o", exe, path], check=True)
            commands[mode, scale] = [exe]
        exe = out / f"bun-{probe}{scale}"
        subprocess.run(["bun", "build", "--compile", path, "--outfile", exe], check=True,
                       stdout=subprocess.DEVNULL)
        commands["Bun source", scale] = ["bun", path]
        commands["Bun compiled", scale] = [exe]

    samples = {key: [] for key in commands}
    outputs = {}
    order = list(commands)
    rng = random.Random(0)
    for i in range(8):
        rng.shuffle(order)
        for key in order:
            start = time.perf_counter_ns()
            output = subprocess.check_output(commands[key])
            ms = (time.perf_counter_ns() - start) / 1e6
            if output != outputs.setdefault(key[1], output):
                raise RuntimeError(f"{probe} output mismatch for {key}: {output!r}")
            if i:
                samples[key].append(ms)
    medians = {k: statistics.median(v) for k, v in samples.items()}
    for mode, scale in commands:
        if scale != 1:
            continue
        ms = medians[mode, 1]
        print(f"{probe:10} {mode:14} {ms:8.2f} ms", end="")
        if (mode, 10) in medians:
            long_ms = medians[mode, 10]
            ns = (long_ms - ms) * 1e6 / (9 * count)
            print(f"  {long_ms:8.2f} ms at 10x  {ns:6.3f} ns/iteration", end="")
        print(flush=True)


def properties(out, baseline):
    source = Path(__file__).with_name("properties.ts").read_text()
    for ways in range(1, 6):
        call = f"console.log(sum(make(1200, {ways}), 20000));"
        measure(f"named-{ways}", out, baseline, source + call)
    measure("50k", out, baseline, source + "console.log(sum(make(50000, 1), 480));")
    for ways in (1, 3):
        call = f'console.log(column(make(1200, {ways}), 3333, "x"));'
        measure(f"key-{ways}", out, baseline, source + call)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline", type=Path, help="older cfabric binary for the short runs")
    parser.add_argument("--properties", action="store_true", help="measure named and computed keys across layouts")
    args = parser.parse_args()
    baseline = args.baseline.resolve() if args.baseline else None
    with tempfile.TemporaryDirectory() as tmp:
        if args.properties:
            properties(Path(tmp), baseline)
        else:
            for name in ("classes", "literals", "field"):
                measure(name, Path(tmp), baseline)
