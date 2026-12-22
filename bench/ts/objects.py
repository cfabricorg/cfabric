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


def measure(probe, out, baseline):
    source = Path(__file__).with_name(probe + ".ts").read_text()
    count = int(re.search(r"console\.log\(sum\((\d+)\)\)", source)[1])
    commands = {}
    for scale in (1, 10):
        path = out / f"{probe}{scale}.ts"
        path.write_text(source.replace(f"sum({count})", f"sum({count * scale})"))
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


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline", type=Path, help="older cfabric binary for the short runs")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        for name in ("classes", "literals", "field"):
            measure(name, Path(tmp), args.baseline.resolve() if args.baseline else None)
