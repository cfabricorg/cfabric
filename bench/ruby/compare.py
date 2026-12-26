"""Compare the same .rb scripts in fresh processes and after warmup."""
import argparse
import csv
import ctypes
import os
from pathlib import Path
import random
import shutil
from statistics import median
import subprocess
import sys
import tempfile
from time import perf_counter_ns

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
CF = ROOT / "cfabric"
LIB = ROOT / ("libcfabric.dylib" if sys.platform == "darwin" else "libcfabric.so")
RUBY = shutil.which("ruby")
CASES = {
    "blocks": "4250357000000",
    "fib": "2178309",
    "harmonic": "16002164",
    "collatz": "323",
    "strings": "538893",
}

# Load the original script once and repeat its last statement, including
# output, in the same process. Timings are sent separately from the results.
MRI_WORKER = """
load ARGV.fetch(0)
Integer(ARGV.fetch(1)).times do
  start = Process.clock_gettime(Process::CLOCK_MONOTONIC, :nanosecond)
  puts run
  elapsed = Process.clock_gettime(Process::CLOCK_MONOTONIC, :nanosecond) - start
  STDERR.puts elapsed
end
"""


def cf_worker(path, count):
    lib = ctypes.CDLL(str(LIB))
    lib.cf_compile_ruby.argtypes = [ctypes.c_char_p]
    lib.cf_get_fn.argtypes = [ctypes.c_char_p]
    lib.cf_get_fn.restype = ctypes.c_void_p
    if lib.cf_compile_ruby(path.read_bytes()):
        lib.cf_last_error.restype = ctypes.c_char_p
        raise RuntimeError(lib.cf_last_error().decode())
    entry = ctypes.CFUNCTYPE(ctypes.c_int)(lib.cf_get_fn(b"main"))
    for i in range(count + 1):
        start = perf_counter_ns()
        status = entry()
        elapsed = perf_counter_ns() - start
        if status:
            raise RuntimeError(f"{path} returned {status}")
        if i:
            print(elapsed, file=sys.stderr)


def measure(cmd, expected, repeats=1):
    start = perf_counter_ns()
    run = subprocess.run(cmd, capture_output=True, timeout=90, check=True)
    elapsed = perf_counter_ns() - start
    if run.stdout != (expected + "\n").encode() * repeats:
        raise ValueError(f"{cmd} produced {run.stdout!r}, expected {expected} x {repeats}")
    return elapsed, run.stderr


def report(case, mode, samples, rows):
    medians = {engine: median(times) / 1e6 for engine, times in samples.items()}
    print(f"{mode:6} {case:10}", *(f"{name} {ms:8.3f}" for name, ms in medians.items()),
          f" Ruby/CF {medians['Ruby']/medians['CF']:.2f}x", flush=True)
    for name, times in samples.items():
        rows.extend((case, mode, name, i, ns) for i, ns in enumerate(times, 1))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rounds", type=int, default=11)
    parser.add_argument("--warmups", type=int, default=2)
    parser.add_argument("--csv", type=Path)
    parser.add_argument("--mode", choices=("all", "cli", "warm"), default="all")
    args = parser.parse_args()
    if args.rounds < 1 or args.warmups < 0:
        parser.error("need at least one round and nonnegative warmups")
    if not RUBY:
        parser.error("ruby is required for comparison")
    os.environ.pop("RUBYOPT", None)
    engines = {"Ruby": [RUBY], "no-gems": [RUBY, "--disable-gems"]}
    yjit = [RUBY, "--disable-gems", "--yjit", "--yjit-call-threshold=1"]
    probe = subprocess.run([*yjit, "-e", "exit RubyVM::YJIT.enabled?"],
                           capture_output=True, timeout=10)
    if probe.returncode == 0:
        engines["YJIT"] = yjit
    for cmd in ([RUBY, "--version"], [CF, "--version"]):
        subprocess.run(cmd, check=True)
    print("Median milliseconds per run. YJIT uses --disable-gems --yjit-call-threshold=1.")
    rows = []
    rng = random.Random(42)
    total = args.warmups + args.rounds
    if args.mode != "warm":
        with tempfile.TemporaryDirectory() as tmp:
            for name, expected in {"squares": "Result: 55", **CASES}.items():
                folder = ROOT / "examples/ruby" if name == "squares" else HERE
                src = folder / f"{name}.rb"
                exe = Path(tmp) / name
                subprocess.run([CF, "-o", exe, src], check=True, timeout=15)
                jobs = {k: [*cmd, src] for k, cmd in engines.items()}
                jobs.update({"CF": [CF, src], "CF-exe": [exe]})
                samples = {k: [] for k in jobs}
                order = list(jobs)
                for i in range(total):
                    rng.shuffle(order)
                    for engine in order:
                        elapsed, _ = measure(jobs[engine], expected)
                        if i >= args.warmups:
                            samples[engine].append(elapsed)
                report(name, "cli", samples, rows)
    if args.mode != "cli":
        for name, expected in CASES.items():
            src = HERE / f"{name}.rb"
            jobs = {k: [*cmd, "-e", MRI_WORKER, src, str(total)]
                    for k, cmd in engines.items() if k != "no-gems"}
            jobs["CF"] = [sys.executable, __file__, "--worker", src, str(total)]
            samples = {k: [] for k in jobs}
            order = list(jobs)
            rng.shuffle(order)
            for engine in order:
                _, log = measure(jobs[engine], expected, total + 1)
                times = [int(line) for line in log.splitlines() if line.isdigit()]
                if len(times) != total:
                    raise ValueError(f"missing timings for {engine} {name}: {log!r}")
                samples[engine] = times[args.warmups:]
            report(name, "warm", samples, rows)
    if args.csv:
        with args.csv.open("w", newline="") as out:
            writer = csv.writer(out)
            writer.writerow(["case", "mode", "engine", "round", "ns"])
            writer.writerows(rows)


if __name__ == "__main__":
    if len(sys.argv) == 4 and sys.argv[1] == "--worker":
        cf_worker(Path(sys.argv[2]), int(sys.argv[3]))
    else:
        main()
