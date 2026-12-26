"""Time fresh CLI processes, including startup, and check every result."""
import csv
from pathlib import Path
import random
from statistics import median
import subprocess
import sys
import tempfile
from time import perf_counter_ns

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
CF = ROOT / "cfabric"
CASES = [
    ROOT / "examples/lua/weighted.lua",
    *(HERE / (name + ".lua") for name in ("series", "recursive", "calls", "tables", "fractal")),
]
ROUNDS = 15
WARMUPS = 2


def main():
    rng = random.Random(42)
    raw = []
    with tempfile.TemporaryDirectory() as tmp:
        folder = Path(tmp)
        for src in CASES:
            expected = subprocess.check_output(["lua", src], timeout=10)
            bc, lj, exe = (folder / name for name in ("a.luac", "a.ljc", "a.out"))
            phases = {
                "build": [
                    ["luac", "-o", bc, src],
                    ["luajit", "-b", src, lj],
                    [CF, "-o", exe, src],
                ],
                "prebuilt": [["lua", bc], ["luajit", lj], [exe]],
                "source": [["lua", src], ["luajit", src], [CF, src]],
            }
            print(src.stem, expected.decode().strip(), flush=True)
            for phase, commands in phases.items():
                samples = {name: [] for name in ("Lua", "LuaJIT", "CFabric")}
                jobs = list(zip(samples, commands))
                for i in range(-WARMUPS, ROUNDS):
                    rng.shuffle(jobs)
                    for name, cmd in jobs:
                        start = perf_counter_ns()
                        result = subprocess.check_output(cmd)
                        ms = (perf_counter_ns() - start) / 1e6
                        if phase != "build" and result != expected:
                            raise ValueError((src, phase, name, result, expected))
                        if i >= 0:
                            samples[name].append(ms)
                            raw.append((src.stem, phase, name, i + 1, ms))
                print(phase, *(f"{k} {median(v):.3f}" for k, v in samples.items()), flush=True)
            print("bytes", *(f.stat().st_size for f in (bc, lj, exe)), flush=True)
    if len(sys.argv) > 1:
        with open(sys.argv[1], "w", newline="") as out:
            writer = csv.writer(out)
            writer.writerow(["case", "phase", "engine", "round", "ms"])
            writer.writerows(raw)


if __name__ == "__main__":
    main()
