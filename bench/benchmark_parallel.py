#!/usr/bin/env python3
"""CFabric --parallel vs gcc -fopenmp on the shared benchmark kernels.

The kernels are extracted from benchmark_vs_clang.py so the C99 source is
identical to the serial benchmarks. For every kernel we report:

  serial      CFabric with no flags            (in-process `--stats exec`)
  parallel    CFabric --parallel               (same source, one flag, no pragma)
  omp t=N     gcc -O3 -fopenmp                 (a human wrote the pragma)

The OpenMP column only exists for kernels where a pragma is known (see
OMP_PRAGMAS): CFabric finds those loops automatically, OpenMP needs help. For
the rest the column is n/a -- and so is the parallel column, because their loops
are loop-carried (Collatz, the sieve, fib, both sudokus, both sorts).

Every parallel result is checked against the serial one: this is a pure
optimization, so a mismatch is a bug, not a tolerance.

Usage: python3 bench/benchmark_parallel.py [--reps N] [--json out.json]
"""
import argparse
import json
import os
import platform
import re
import shutil
import statistics
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CF = os.path.join(ROOT, "cfabric")

# Pragmas needed to give OpenMP the same parallelism CFabric derives for free.
# (kernel name) -> (pragma, regex of the loop line to insert it before)
OMP_PRAGMAS = {
    "Mandelbrot 240x160": (
        "#pragma omp parallel for reduction(+:total) schedule(dynamic,4)",
        r"\n(\s*for\s*\(\s*int\s+py\s*=)"),
    "Raytracer 320x200 (f64)": (
        "#pragma omp parallel for reduction(+:checksum) schedule(dynamic,4)",
        r"\n(\s*for\s*\(\s*int\s+y\s*=)"),
}

HARNESS_MAIN = """
#include <time.h>
static double now_ms(void){ struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec*1e3 + t.tv_nsec/1e6; }
int main(void){
    unsigned long long r = 0;
    struct timespec t0; clock_gettime(CLOCK_MONOTONIC, &t0);
    double a = now_ms();
    for (int rep = 0; rep < %d; rep++) r ^= (unsigned long long)bench_kernel(1 + rep);
    double b = now_ms();
    printf("%%llu %%.4f\\n", r, (b - a) / %d.0);
    return 0;
}
"""


def kernels():
    """(name, body) pairs, straight out of benchmark_vs_clang.py."""
    src = open(os.path.join(ROOT, "bench", "benchmark_vs_clang.py")).read()
    pat = re.compile(r'"([^"]+)":\s*\(\s*\d+\s*,\s*\d+\s*,\s*"""(.*?)"""\s*\)', re.S)
    return [(n, b) for n, b in pat.findall(src) if "bench_kernel" in b]


def alias_kernels():
    """Run the same numeric loop on adjacent and shifted buffers."""
    body = """
static double samples[32768];
static void smooth(double *dst, const double *src, int n) {
    for (int i = 0; i < n; i++) {
        double x = src[i];
        for (int j = 0; j < 72; j++) {
            x = x + 0.001 * (x * (1.0 - x));
        }
        dst[i] = x;
    }
}
static uint64_t bench_kernel(int seed) {
    int n = 16384;
    int i = 0;
    while (i < n) {
        samples[i] = ((i + seed) % 97 + 1) * 0.01;
        i++;
    }
    double *out = samples + OFFSET;
    smooth(out, samples, n);
    uint64_t sum = 0;
    i = 0;
    while (i < n) {
        sum += (uint64_t)(out[i] * 1000000.0);
        i++;
    }
    return sum;
}
"""
    return [("Adjacent buffers", body.replace("OFFSET", "n")),
            ("Overlapping buffers", body.replace("OFFSET", "1"))]


def cf_run(args, timeout=600):
    return subprocess.run([CF] + args, capture_output=True, text=True, timeout=timeout)


def cf_timings(path, runs):
    """Alternate the order and compare every timed run with the first output."""
    samples = [[], []]
    expected = None
    match = True
    for i in range(runs):
        for parallel in ((1, 0) if i % 2 else (0, 1)):
            args = (["--parallel"] if parallel else []) + ["--stats", path]
            r = cf_run(args)
            r.check_returncode()
            m = re.search(r"compile=([0-9.]+) us.*exec=([0-9.]+) ms", r.stderr)
            if not m or not r.stdout.strip():
                raise RuntimeError(f"missing stats or kernel output for {path} {r.stderr[:300]}")
            if expected is None:
                expected = r.stdout
            match &= r.stdout == expected
            samples[parallel].append(tuple(map(float, m.groups())))
    timings = []
    for group in samples:
        compile_us, exec_ms = zip(*group)
        timings.append((statistics.median(compile_us), statistics.median(exec_ms), min(exec_ms)))
    return timings[0], timings[1], match


def find_openmp_cc():
    for cand in ("gcc-16", "gcc-15", "gcc-14", "gcc-13", "gcc-12", "gcc", "cc"):
        path = shutil.which(cand)
        if not path:
            continue
        with tempfile.NamedTemporaryFile("w", suffix=".c", delete=False) as f:
            f.write("int main(void){return 0;}\n")
            probe = f.name
        try:
            ok = subprocess.run([path, "-fopenmp", probe, "-o", probe + ".bin"],
                                capture_output=True).returncode == 0
        finally:
            os.unlink(probe)
            if os.path.exists(probe + ".bin"):
                os.unlink(probe + ".bin")
        if ok:
            return path
    return None


def omp_ms(src, bodies, pragma, reps, threads, cc):
    """Build an OpenMP variant with one pragma inserted and time it in-process."""
    body, rx = pragma
    patched, n = re.subn(rx, "\n" + body + "\n" + r"\1", bodies, count=1)
    if n == 0:
        return None
    with tempfile.TemporaryDirectory() as td:
        c = os.path.join(td, "k.c")
        exe = os.path.join(td, "k")
        hdr = ("#include <stdio.h>\n#include <stdlib.h>\n#include <stdint.h>\n#include <math.h>\n")
        open(c, "w").write(hdr + patched + HARNESS_MAIN % (reps, reps))
        r = subprocess.run([cc, "-O3", "-std=c99", "-fopenmp", c, "-lm", "-o", exe],
                           capture_output=True, text=True)
        if r.returncode != 0:
            return None
        env = dict(os.environ, OMP_NUM_THREADS=str(threads))
        best = float("inf")
        for _ in range(3):
            rr = subprocess.run([exe], capture_output=True, text=True, env=env)
            if rr.returncode == 0 and rr.stdout.strip():
                best = min(best, float(rr.stdout.split()[1]))
        return best if best != float("inf") else None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--reps", type=int, default=5)
    ap.add_argument("--cf-runs", type=int, default=3, help="paired CFabric samples per kernel")
    ap.add_argument("--include-alias", action="store_true",
                    help="also measure disjoint and overlapping views of one buffer")
    ap.add_argument("--json")
    args = ap.parse_args()
    if args.cf_runs < 1:
        ap.error("--cf-runs must be positive")

    if not os.path.exists(CF):
        print(f"missing {CF}; run make first")
        return 1
    cc = find_openmp_cc()
    nthreads = min(8, os.cpu_count() or 1)
    tcounts = [t for t in (1, 2, 4, 8) if t <= nthreads]

    print(f"\n=== CFabric --parallel vs gcc -fopenmp "
          f"({platform.machine()}, {os.cpu_count()} logical CPUs) ===")
    if cc:
        print(f"  OpenMP reference compiler: {cc} -O3 -fopenmp")
    else:
        print("  no compiler with -fopenmp found: OpenMP column disabled")

    rows = []
    for name, body in kernels() + (alias_kernels() if args.include_alias else []):
        hdr = "#include <stdio.h>\n#include <stdlib.h>\n#include <stdint.h>\n#include <math.h>\n"
        with tempfile.TemporaryDirectory() as td:
            path = os.path.join(td, "k.c")
            open(path, "w").write(hdr + body +
                                  "\nint main(void){ printf(\"%llu\\n\","
                                  "(unsigned long long)bench_kernel(1)); return 0; }\n")
            serial, parallel, ok = cf_timings(path, args.cf_runs)
            nl = cf_run(["--parallel", "--netlist", path])
            nl.check_returncode()
            regions = nl.stderr.count("IP Core: __cf_par_")
            serial_ms = serial[2]
            par_ms = parallel[2] if regions else None

        omp = {}
        if regions and cc and name in OMP_PRAGMAS:
            for t in tcounts:
                v = omp_ms(name, body, OMP_PRAGMAS[name], args.reps, t, cc)
                if v:
                    omp[t] = v

        rows.append({"kernel": name, "regions": regions, "serial_ms": serial_ms,
                     "cf_runs": args.cf_runs,
                     "serial_compile_us_median": serial[0], "parallel_compile_us_median": parallel[0],
                     "serial_exec_ms_median": serial[1], "parallel_exec_ms_median": parallel[1],
                     "parallel_ms": par_ms, "omp_ms": omp, "match": ok})

    w = 26
    hdr = f"  {'kernel':{w}} {'serial':>9} {'--parallel':>11} {'speedup':>8}"
    for t in tcounts:
        hdr += f" {'omp t=%d' % t:>9}"
    print(hdr)
    print("  " + "-" * (len(hdr) - 2))
    for r in rows:
        line = f"  {r['kernel']:{w}} {r['serial_ms']:9.3f} "
        if r["parallel_ms"]:
            sp = r["serial_ms"] / r["parallel_ms"]
            line += f"{r['parallel_ms']:11.3f} {sp:7.2f}x"
        else:
            line += f"{'-':>11} {'not eligible':>8}"
        for t in tcounts:
            v = r["omp_ms"].get(t)
            line += f" {v:9.3f}" if v else f" {'-':>9}"
        if not r["match"]:
            line += "   MISMATCH"
        print(line)

    bad = [r["kernel"] for r in rows if not r["match"]]
    elig = [r for r in rows if r["regions"]]
    print(f"\n  {len(elig)}/{len(rows)} kernels with outlined loops; "
          f"{len(bad)} output mismatch(es)")
    if bad:
        print("  FAIL: " + ", ".join(bad))
    if args.json:
        open(args.json, "w").write(json.dumps(rows, indent=1))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
