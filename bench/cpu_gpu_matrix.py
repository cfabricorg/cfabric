#!/usr/bin/env python3
"""CPU JIT vs Apple Metal runtime matrix.

For each workload the script emits MSL once, then times repeated executions of
the same kernel on both targets through tests/backends/gpu/unified_probe.c. Compilation and
global setup happen outside the timed loop; the GPU path uses resident device
buffers (no per-launch copies). Results are compared as a sanity check.

Usage: make bench-cpu-gpu-matrix [MATRIX_ITERS=20]
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CF = os.path.join(ROOT, "cfabric")
ITERS = int(os.environ.get("MATRIX_ITERS", "20"))

# name, source, kernel, scenario, extra args, threads, globals MB
CASES = [
    ("raytrace 128x96",   "bench/gpu_raytrace.c",             "k",           0, [],       192,  128),
    ("mandelbrot 256^2",  "examples/c/gpu/mandelbrot.c",        "k",           0, [],     65536,   64),
    ("dot_f32",           "tests/programs/08_floats_f32_f64_fma.c", "dot_f32",   9, [],         1,    4),
    ("prime sieve(100)",  "tests/programs/12_prime_sieve.c",  "prime_sieve", 0, ["100"],    1,    4),
    ("fib(20)",           "tests/programs/14_core_bricks_opt.c", "fib",      0, ["20"],     1,    4),
    ("SIMD dot_i32",      "tests/programs/15_simd_autovec.c", "dot_i32",    17, [],         1,    4),
    ("poly_mac",          "tests/programs/03_dsp_fusion.c",   "poly_mac",    0, [],         1,    4),
]


def run(args, env=None, timeout=300):
    e = dict(os.environ)
    if env:
        e.update(env)
    try:
        return subprocess.run(args, cwd=ROOT, capture_output=True, text=True,
                              env=e, timeout=timeout)
    except subprocess.TimeoutExpired:
        return None


def parse(out):
    if not out:
        return None, None
    m = re.search(r"TIME_NS (\d+)", out.stderr)
    return out.stdout.strip().split()[-1] if out.stdout.strip() else "-", \
           int(m.group(1)) if m else None


def main():
    if not os.path.exists(CF) or not shutil.which("xcrun"):
        print("SKIP: cfabric or xcrun unavailable")
        return 0
    with tempfile.TemporaryDirectory() as td:
        exe = os.path.join(td, "probe")
        c = run(["cc", "-std=c99", "-I" + os.path.join(ROOT, "include"),
                 os.path.join(ROOT, "tests", "backends", "gpu", "unified_probe.c"),
                 "-L" + ROOT, "-lcfabric", "-o", exe])
        if c.returncode:
            print("FAIL: probe build", c.stderr[:300]); return 1
        env = {"DYLD_LIBRARY_PATH": ROOT}
        print(f"=== CPU JIT vs Apple Metal ({ITERS} timed executions per case) ===")
        print(f"{'workload':20} {'threads':>8} {'CPU us':>10} {'GPU us':>10} "
              f"{'speedup':>9}  results")
        bad = 0
        for name, rel, kern, sc, extra, threads, mb in CASES:
            src = os.path.join(ROOT, rel)
            msl = os.path.join(td, kern + ".metal")
            e = run([CF, "--gpu=metal", "--gpu-kernel=" + kern, src, "-o", msl])
            if e.returncode:
                print(f"{name:20} EMIT FAIL {e.stderr.strip()[:60]}"); bad += 1; continue
            common = dict(env, CF_PROBE_THREADS=str(threads),
                           CF_PROBE_GLOBALS_MB=str(mb))
            ce = dict(common); ce["CF_PROBE_ITERS"] = str(ITERS)
            ge = dict(common); ge["CF_PROBE_ITERS"] = str(ITERS + 1)  # 1 warm-up launch
            cr = run([exe, src, "-", kern, "cpu", str(sc)] + extra, env=ce)
            gr = run([exe, src, msl, kern, "gpu", str(sc)] + extra, env=ge)
            cv, ct = parse(cr)
            gv, gt = parse(gr)
            if ct is None or gt is None:
                print(f"{name:20} TIMEOUT/FAIL cpu={cv!r} gpu={gv!r} "
                      f"ct={ct!r} gt={gt!r}")
                if os.environ.get("MATRIX_DEBUG"):
                    print("CPUERR", (cr.stderr if cr else "")[:300])
                    print("GPUERR", (gr.stderr if gr else "")[:300])
                bad += 1; continue
            cus, gus = max(ct, 1) / ITERS / 1000.0, max(gt, 1) / ITERS / 1000.0
            sp = cus / gus if gus else 0.0
            ok = cv == gv
            print(f"{name:20} {threads:8} {cus:10.1f} {gus:10.1f} {sp:8.2f}x  "
                  f"{cv} / {gv}" + ("" if ok else "  MISMATCH"))
            if not ok:
                bad += 1
        print("\nTimings include kernel execution + launch overhead only; "
              "compile and buffer setup are excluded.")
        return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
