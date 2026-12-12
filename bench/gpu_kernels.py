#!/usr/bin/env python3
"""Run real tests/programs kernels on the Apple GPU and check results."""
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CF = os.path.join(ROOT, "cfabric")
# (file, kernel, args, expected result)
CASES = [
    ("03_dsp_fusion.c", "poly_mac", ["2", "3", "4", "5"], 52),
    ("02_mux_and_ternary.c", "classify", ["2"], 25),
    ("11_mandelbrot_int.c", "mandel_iter", ["0", "0", "10"], 10),
]


def run(args, env=None, timeout=300):
    e = dict(os.environ)
    if env:
        e.update(env)
    return subprocess.run(args, cwd=ROOT, capture_output=True, text=True,
                          env=e, timeout=timeout)


def main():
    if not os.path.exists(CF) or not shutil.which("xcrun"):
        print("SKIP: cfabric or xcrun unavailable")
        return 0
    with tempfile.TemporaryDirectory() as td:
        exe = os.path.join(td, "probe")
        c = run(["cc", "-std=c99", "-I" + os.path.join(ROOT, "include"),
                 os.path.join(ROOT, "tests", "backends", "gpu", "gpu_generic_probe.c"),
                 "-L" + ROOT, "-lcfabric", "-o", exe])
        if c.returncode:
            print("FAIL: probe did not build", c.stderr[:200]); return 1
        bad = 0
        print(f"{'kernel':18} {'GPU result':>12} {'expected':>10}")
        for name, kernel, args, expected in CASES:
            msl = os.path.join(td, kernel + ".metal")
            e = run([CF, "--gpu=metal", "--gpu-kernel=" + kernel,
                     os.path.join(ROOT, "tests", "programs", name), "-o", msl])
            if e.returncode:
                print(f"{kernel:18} EMIT FAIL: {e.stderr.strip()[:60]}"); bad += 1; continue
            got = run([exe, msl] + args, {"DYLD_LIBRARY_PATH": ROOT})
            fields = got.stdout.split()
            value = int(fields[1]) if len(fields) > 1 and fields[0] == "0" else None
            print(f"{kernel:18} {str(value):>12} {expected:>10}")
            if value != expected:
                bad += 1
        return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
