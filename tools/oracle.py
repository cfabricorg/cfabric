#!/usr/bin/env python3
"""Cross-implementation oracle for the Lisp/Swift benchmark kernels.

Each kernel exists in four languages under bench/ and computes the same
integer. The harness builds every available implementation once (clang, gcc,
swiftc, chez) and times one process per run, repeated --reps times (default 5):
the reported number is the median wall time minus the host's own empty-program
baseline, so startup and script loading are not charged to the kernel. The
printed checksum of every host must be identical; a mismatch is an error.

Missing tools are reported as skips, never failures. The bytecode VM is not a
row here: its call depth is 8, so these workloads are outside it by design; the
IR lowering is the Lisp path under test.

    python3 tools/oracle.py [--reps N] [--only fact,fib]
"""
import argparse
import os
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CFABRIC = ROOT / "cfabric"
KERNELS = ["fact", "fib", "gcd", "sumsq", "primes"]


def run_once(command, env=None, timeout=300):
    start = time.perf_counter()
    result = subprocess.run(command, capture_output=True, text=True,
                            timeout=timeout, env=env)
    return result, (time.perf_counter() - start) * 1000.0


def first_int(result):
    for line in result.stdout.splitlines():
        line = line.strip()
        if line and line.lstrip("-").isdigit():
            return int(line)
    return None


def need(tool):
    return shutil.which(tool)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--reps", type=int, default=5)
    parser.add_argument("--only", default="")
    args = parser.parse_args()
    kernels = [k for k in args.only.split(",") if k] if args.only else KERNELS
    tmp = Path(tempfile.mkdtemp(prefix="cf-oracle-"))

    # Each host is (name, build(kernel) -> argv, baseline_argv).
    hosts = []

    def c_builder(compiler, tag):
        def build(kernel):
            out = tmp / f"{tag}_{kernel}"
            r = subprocess.run([compiler, "-O2", str(ROOT / f"bench/c/{kernel}.c"),
                                "-o", str(out)], capture_output=True, text=True)
            if r.returncode != 0:
                raise RuntimeError(f"{compiler}: {r.stderr[:300]}")
            return [str(out)]
        def baseline():
            src = tmp / f"{tag}_empty.c"
            src.write_text("int main(void){return 0;}\n")
            out = tmp / f"{tag}_empty"
            subprocess.run([compiler, "-O2", str(src), "-o", str(out)], check=True)
            return [str(out)]
        return build, baseline

    if need("clang"):
        b, e = c_builder("clang", "clang")
        hosts.append(("clang -O2", b, e))
    else:
        print("SKIP clang")
    if need("gcc"):
        b, e = c_builder("gcc", "gcc")
        hosts.append(("gcc -O2", b, e))
    else:
        print("SKIP gcc")

    if need("swiftc"):
        def swift_build(kernel):
            out = tmp / f"swift_{kernel}"
            r = subprocess.run(["swiftc", "-O", str(ROOT / f"bench/swift/{kernel}.swift"),
                                "-o", str(out)], capture_output=True, text=True, timeout=600)
            if r.returncode != 0:
                raise RuntimeError(f"swiftc: {r.stderr[:300]}")
            return [str(out)]
        def swift_base():
            src = tmp / "swift_empty.swift"
            src.write_text("let _ = 0\n")
            out = tmp / "swift_empty"
            subprocess.run(["swiftc", "-O", str(src), "-o", str(out)],
                           check=True, capture_output=True)
            return [str(out)]
        hosts.append(("swiftc -O", swift_build, swift_base))
    else:
        print("SKIP swiftc")

    chez = need("chez") or need("scheme")
    if chez:
        def chez_build(kernel):
            return [chez, "--script", str(ROOT / f"bench/scheme/{kernel}.scm")]
        def chez_base():
            path = tmp / "empty.scm"
            path.write_text("\n")
            return [chez, "--script", str(path)]
        hosts.append(("chez", chez_build, chez_base))
    else:
        print("SKIP chez")

    def lisp_build(kernel):
        return [str(CFABRIC), str(ROOT / f"bench/lisp/{kernel}.lisp")]
    def lisp_base():
        path = tmp / "empty.lisp"
        path.write_text("0\n")
        return [str(CFABRIC), str(path)]
    hosts.append(("lisp IR", lisp_build, lisp_base))

    if need("swiftc"):
        def swift_ir_build(kernel):
            return [str(CFABRIC), str(ROOT / f"bench/swift/{kernel}.swift")]
        def swift_ir_base():
            path = tmp / "empty.swift"
            path.write_text("print(0)\n")
            return [str(CFABRIC), str(path)]
        hosts.append(("swift IR", swift_ir_build, swift_ir_base))

    baselines = {}
    for name, _, baseline in hosts:
        cmd = baseline()
        times = []
        for _ in range(args.reps):
            _, elapsed = run_once(cmd)
            times.append(elapsed)
        baselines[name] = statistics.median(times)

    rows = {}
    checksums = {}
    for kernel in kernels:
        rows[kernel] = {}
        checksums[kernel] = {}
        for name, build, _ in hosts:
            cmd = build(kernel)
            values, times = [], []
            for _ in range(args.reps):
                result, elapsed = run_once(cmd)
                value = first_int(result)
                if value is None:
                    raise RuntimeError(f"{name}/{kernel}: no result ({result.stderr[:200]})")
                values.append(value)
                times.append(elapsed)
            rows[kernel][name] = max(0.0, statistics.median(times) - baselines[name])
            checksums[kernel][name] = values[0]
        present = set(checksums[kernel].values())
        if len(present) > 1:
            print(f"CHECKSUM MISMATCH for {kernel}: {checksums[kernel]}")
            return 1

    names = [name for name, _, _ in hosts]
    print(f"median wall ms minus empty baseline (reps={args.reps}); checksums agree")
    print("| kernel | checksum | " + " | ".join(names) + " |")
    print("| :--- | ---: | " + " | ".join("---:" for _ in names) + " |")
    for kernel in kernels:
        checksum = next(iter(checksums[kernel].values()))
        cells = [f"{rows[kernel][n]:.2f}" if n in rows[kernel] else "skip" for n in names]
        print(f"| {kernel} | {checksum} | " + " | ".join(cells) + " |")
    return 0


if __name__ == "__main__":
    sys.exit(main())
