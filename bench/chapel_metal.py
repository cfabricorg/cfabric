#!/usr/bin/env python3
"""Compile Chapel projection kernels to Metal and benchmark them on Apple Silicon.

Unlike bench/chapel_mlx.py this needs neither MLX nor Python Metal bindings:
cfabric emits the MSL, and bench/chapel_metal.c launches it through the
in-process Metal runtime, checks the result against integer reference math and
reports GPU timestamps from MTLCommandBuffer (kernelStartTime..kernelEndTime).
"""
from pathlib import Path
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CF = ROOT / "cfabric"
EXAMPLES = ROOT / "examples/chapel"
HARNESS = ROOT / "bench/chapel_metal.c"
BINARY = ROOT / "build/chapel_metal"


def run(args, env=None):
    e = dict(os.environ)
    if env:
        e.update(env)
    return subprocess.run([str(a) for a in args], cwd=ROOT, capture_output=True,
                          text=True, env=e, timeout=300)


def build_harness():
    BINARY.parent.mkdir(exist_ok=True)
    build = run(["cc", "-std=c99", "-D_POSIX_C_SOURCE=200809L", "-O2",
                 "-I" + str(ROOT / "include"), HARNESS,
                 "-L" + str(ROOT), "-lcfabric", "-o", BINARY])
    if build.returncode:
        raise SystemExit("cannot build Metal harness:\n" + build.stderr)


def emit_msl(name, kernel, *flags):
    """Return (path, emit_ms) for the generated MSL."""
    directory = Path(tempfile.mkdtemp(prefix="chapel_metal_"))
    path = directory / (name + ".metal")
    import time
    start = time.perf_counter()
    result = run([CF, "--gpu=metal", "--gpu-auto-loop", "--gpu-kernel=" + kernel,
                  *flags, EXAMPLES / (name + ".chpl"), "-o", path])
    emit_ms = (time.perf_counter() - start) * 1e3
    if result.returncode:
        raise SystemExit(f"MSL emission failed for {name}:\n{result.stderr}")
    return path, emit_ms


def offline_compile_ms(path):
    """Compile the emitted MSL with xcrun metal and return (ms, error)."""
    import time
    air = path.with_suffix(".air")
    start = time.perf_counter()
    result = run(["xcrun", "metal", "-c", path, "-o", air])
    elapsed = (time.perf_counter() - start) * 1e3
    if result.returncode:
        return None, result.stderr.strip()[:160]
    return elapsed, None


def bench(msl, dims, group, simdgroup=False, reps=16):
    args = [BINARY, msl, *dims, f"--group={group}", f"--reps={reps}"]
    if simdgroup:
        args.append("--simdgroup")
    result = run(args, {"DYLD_LIBRARY_PATH": str(ROOT), "LD_LIBRARY_PATH": str(ROOT)})
    if result.returncode:
        return None, (result.stderr or result.stdout).strip()
    fields = dict(re.findall(r"(\w+)=(-?[0-9.]+|ok|fail|skipped)", result.stdout))
    return fields, None


def row(label, fields):
    us = float(fields["gpu_ns"]) / 1e3
    wall = float(fields["wall_ns"]) / 1e3
    print(f"{label:34} {int(fields['rows']):6} {int(fields['cols']):6} "
          f"{int(fields['batch']):3} {us:10.1f} {wall:10.1f} "
          f"{float(fields['gflops']):9.1f} {float(fields['gbps']):8.1f} "
          f"{fields['verify']}", flush=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--quick", action="store_true", help="only the small sizes")
    parser.add_argument("--reps", type=int, default=16)
    args = parser.parse_args()

    if not CF.exists() or not shutil.which("xcrun"):
        print("SKIP: cfabric or xcrun unavailable")
        return 0
    build_harness()
    failures = 0

    print("=== Chapel -> Metal projection (GPU kernel time) ===")
    print(f"{'variant':34} {'rows':>6} {'cols':>6} {'b':>3} "
          f"{'gpu us':>10} {'wall us':>10} {'GFLOP/s':>9} {'GB/s':>8} verify")
    for fmt in ("FP32", "BF16"):
        msl, emit_ms = emit_msl("project", "project", "-sweightFormat=" + fmt)
        air_ms, error = offline_compile_ms(msl)
        build_note = f"{air_ms:.0f} ms offline" if air_ms else f"offline build: {error}"
        print(f"# project weightFormat={fmt}: MSL emit {emit_ms:.1f} ms, {build_note}")
        for rows, cols in ((257, 513), (1024, 1024), (4096, 4096)):
            if args.quick and rows > 1024:
                continue
            for group, label in ((32, "simd"), (1, "serial")):
                fields, error = bench(msl, [f"rows={rows}", f"cols={cols}"],
                                      group, reps=args.reps)
                if not fields:
                    print(f"project {fmt} {label} failed: {error}")
                    failures += 1
                    continue
                if fields["verify"] != "ok":
                    failures += 1
                row(f"project {fmt} {label}", fields)

    msl, emit_ms = emit_msl("project_batch", "project_batch")
    air_ms, error = offline_compile_ms(msl)
    build_note = f"{air_ms:.0f} ms offline" if air_ms else f"offline build: {error}"
    print(f"# project_batch: MSL emit {emit_ms:.1f} ms, {build_note}")
    for rows, cols, batch in ((256, 1024, 16), (512, 2880, 8), (2880, 4096, 4)):
        if args.quick and rows > 512:
            continue
        for simdgroup, label in ((False, "vector"), (True, "simdgroup")):
            fields, error = bench(msl, [f"rows={rows}", f"cols={cols}", f"batch={batch}"],
                                  32, simdgroup=simdgroup, reps=args.reps)
            if not fields:
                print(f"project_batch {label} failed: {error}")
                failures += 1
                continue
            if fields["verify"] != "ok":
                failures += 1
            row(f"project_batch {label}", fields)

    if failures:
        print(f"{failures} configuration(s) failed verification or launch")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
