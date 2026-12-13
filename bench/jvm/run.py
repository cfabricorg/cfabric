#!/usr/bin/env python3
"""JVM benchmark: CFabric --jvm vs javac baseline vs the native CFabric JIT.

For every workload in this directory:

  1. emit `CFProgram.class` with `cfabric --jvm`,
  2. run it on a real JVM and compare the printed result with the native JIT's,
  3. compile the equivalent Java source with `javac`,
  4. time both classes in-process with the same MethodHandle harness
     (fixed warmup, fixed measurement window, median of repeats),
  5. time the native CFabric run as a reference (process-per-run, with the
     empty-program startup subtracted).

Usage:
    python3 bench/jvm/run.py                # default settings
    python3 bench/jvm/run.py --quick        # short windows
    python3 bench/jvm/run.py --modes all    # also -Xint and C1-only
    python3 bench/jvm/run.py --split 1000   # also time a force-split class
"""
import argparse
import os
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
CFABRIC = os.path.join(ROOT, "cfabric")

WORKLOADS = [
    # name, C source, Java baseline class, method, argument, repeats
    ("fib",        "fib.c",        "Fib",        "f_bench", "32",      3),
    ("sieve",      "sieve.c",      "Sieve",      "f_bench", "2000000", 3),
    ("mandelbrot", "mandelbrot.c", "Mandelbrot", "f_bench", "0",       3),
    ("collatz",    "collatz.c",    "Collatz",    "f_bench", "2000000", 3),
    ("scale_i32", "scale_i32.c", "ScaleI32", "f_bench", "1048576", 3),
    ("sum_f64",   "sum_f64.c",   "SumF64",   "f_bench", "1048576", 3),
    ("copy_i64",  "copy_i64.c",  "CopyI64",  "f_bench", "262144",  3),
]


def find_jdk():
    candidates = []
    if os.environ.get("JAVA_HOME"):
        candidates.append(os.path.join(os.environ["JAVA_HOME"], "bin"))
    candidates += [
        "/opt/homebrew/opt/openjdk/bin",
        "/usr/local/opt/openjdk/bin",
        "/usr/lib/jvm/default-java/bin",
    ]
    for path in candidates:
        if os.path.exists(os.path.join(path, "java")):
            return path
    path = shutil.which("java")
    if path:
        return os.path.dirname(path)
    return None


def run(cmd, **kwargs):
    return subprocess.run(cmd, capture_output=True, text=True, **kwargs)


def emit_class(src, outdir, env=None):
    os.makedirs(outdir, exist_ok=True)
    e = dict(os.environ)
    if env:
        e.update(env)
    r = run([CFABRIC, "--jvm", "-o", os.path.join(outdir, "CFProgram.class"), src], env=e)
    if r.returncode != 0:
        raise SystemExit("cfabric --jvm failed for %s:\n%s" % (src, r.stderr or r.stdout))


def native_build(src, tmp):
    out = os.path.join(tmp, "native_bin")
    r = run([CFABRIC, "-DCF_NATIVE_MAIN", "-o", out, src])
    if r.returncode != 0:
        raise SystemExit("native build failed for %s:\n%s" % (src, r.stderr or r.stdout))
    return out


def native_time(binary, repeats):
    """The timed driver prints "<result> <ms per call>"; take the median of
    several whole-process runs (the in-process loop already amortizes the
    function call, so process startup only adds noise)."""
    values, times = [], []
    for _ in range(repeats):
        r = run([binary])
        if r.returncode != 0 or not r.stdout.strip():
            raise SystemExit("native timed run failed:\n%s" % (r.stderr or r.stdout))
        val, ms = r.stdout.split()
        values.append(int(val))
        times.append(float(ms))
    return values[0], statistics.median(times) / 1e3


def jvm_result(java, classdir):
    r = run([java, "-cp", classdir, "CFProgram"])
    text = (r.stdout or "") + (r.stderr or "")
    m = re.search(r"result=(-?\d+)", text)
    if not m:
        raise SystemExit("JVM run produced no result:\n" + text)
    return int(m.group(1))


def clang_build(src, tmp):
    clang = shutil.which("clang")
    if not clang:
        return None
    out = os.path.join(tmp, "clang_bin")
    r = run([clang, "-O2", "-DCF_NATIVE_MAIN", "-o", out, src])
    if r.returncode != 0:
        return None
    return out


def time_class(java, classdir, harness_dir, cls, method, arg, warm_ms, meas_ms, flags):
    cmd = [java] + flags + ["-cp", classdir + os.pathsep + harness_dir,
                            "Harness", cls, method, arg, str(warm_ms), str(meas_ms)]
    r = run(cmd)
    if r.returncode != 0:
        raise SystemExit("harness failed for %s:\n%s" % (cls, r.stderr or r.stdout))
    m = re.search(r"nsop=([0-9.]+)", r.stdout)
    if not m:
        raise SystemExit("harness produced no timing:\n" + r.stdout)
    return float(m.group(1)), int(re.search(r"sink=(-?\d+)", r.stdout).group(1))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--quick", action="store_true")
    ap.add_argument("--modes", choices=["tiered", "all"], default="tiered")
    ap.add_argument("--only", default="")
    ap.add_argument("--split", type=int, default=0,
                    help="also emit a class with CF_JVM_FORCE_SPLIT=<n> and time it")
    args = ap.parse_args()

    jdk = find_jdk()
    if not jdk:
        raise SystemExit("no JDK found; set JAVA_HOME or install OpenJDK")
    java = os.path.join(jdk, "java")
    javac = os.path.join(jdk, "javac")

    warm_ms = 500 if args.quick else 2000
    meas_ms = 500 if args.quick else 2000
    reps = 1 if args.quick else 3

    tmp = tempfile.mkdtemp(prefix="cf-jvm-bench-")
    harness_dir = os.path.join(tmp, "harness")
    os.makedirs(harness_dir)
    r = run([javac, "-d", harness_dir,
             os.path.join(HERE, "Harness.java")] + 
            [os.path.join(HERE, "java", f) for f in sorted(os.listdir(os.path.join(HERE, "java")))])
    if r.returncode != 0:
        raise SystemExit("javac failed:\n" + r.stderr)

    modes = [("tiered", [])]
    if args.modes == "all":
        modes = [("tiered", []),
                 ("C2-only", ["-XX:-TieredCompilation"]),
                 ("C1-only", ["-XX:TieredStopAtLevel=1"]),
                 ("interp", ["-Xint"])]

    rows = []
    for name, src, cls, method, arg, _ in WORKLOADS:
        if args.only and args.only != name:
            continue
        src_path = os.path.join(HERE, src)
        jvm_dir = os.path.join(tmp, name)
        emit_class(src_path, jvm_dir)
        split_dir = None
        if args.split:
            split_dir = os.path.join(tmp, name + "-split")
            emit_class(src_path, split_dir, {"CF_JVM_FORCE_SPLIT": str(args.split)})

        nat_bin = native_build(src_path, tmp)
        nat_val, native_secs = native_time(nat_bin, reps)
        clang_ms = None
        cbin = clang_build(src_path, tmp)
        if cbin:
            cval, clang_secs = native_time(cbin, reps)
            if cval != nat_val:
                raise SystemExit("%s: clang result %d != native %d" % (name, cval, nat_val))
            clang_ms = clang_secs * 1e3
        jvm_val = jvm_result(java, jvm_dir)
        if nat_val != jvm_val:
            raise SystemExit("%s: JVM result %d != native %d" % (name, jvm_val, nat_val))
        if split_dir:
            split_val = jvm_result(java, split_dir)
            if split_val != nat_val:
                raise SystemExit("%s: split JVM result %d != native %d"
                                 % (name, split_val, nat_val))

        timings = {}
        split_timings = {}
        for mode, flags in modes:
            cf_nsop, cf_sink = time_class(java, jvm_dir, harness_dir, "CFProgram", method,
                                          arg, warm_ms, meas_ms, flags)
            jc_nsop, jc_sink = time_class(java, harness_dir, harness_dir, cls, method,
                                          arg, warm_ms, meas_ms, flags)
            timings[mode] = (cf_nsop, jc_nsop)
            if split_dir:
                sp_nsop, _ = time_class(java, split_dir, harness_dir, "CFProgram", method,
                                        arg, warm_ms, meas_ms, flags)
                split_timings[mode] = sp_nsop

        rows.append((name, nat_val, native_secs * 1e3, clang_ms, timings, split_timings))

    print()
    print("JVM target benchmark — CFabric stack IR vs javac vs native JIT")
    print("warmup %d ms, measure %d ms, JDK %s" % (warm_ms, meas_ms, run([java, "-version"]).stderr.splitlines()[0]))
    print()
    hdr = "%-11s %14s %14s" % ("workload", "cfabric ms", "clang-O2 ms")
    for mode, _ in modes:
        hdr += " %14s %14s" % (mode + " cf", mode + " jc")
    if args.split:
        for mode, _ in modes:
            hdr += " %14s" % (mode + " split")
    print(hdr)
    for name, val, native_ms, clang_ms, timings, split_timings in rows:
        line = "%-11s %14.3f %14s" % (name, native_ms,
                                      "%.3f" % clang_ms if clang_ms else "-")
        for mode, _ in modes:
            cf_nsop, jc_nsop = timings[mode]
            line += " %14.1f %14.1f" % (cf_nsop, jc_nsop)
        for mode, _ in modes:
            if split_timings:
                line += " %14.1f" % split_timings[mode]
        print(line)
    print()
    print("cf/jc ratio (ns per call, lower is better for the CFabric class):")
    for name, val, native_ms, clang_ms, timings, split_timings in rows:
        line = "%-11s" % name
        for mode, _ in modes:
            cf_nsop, jc_nsop = timings[mode]
            line += "  %s=%.2fx" % (mode, cf_nsop / jc_nsop)
        print(line)
    if args.split:
        print()
        print("split/monolithic ratio (cost of the state trampoline at %d bytes/part):"
              % args.split)
        for name, val, native_ms, clang_ms, timings, split_timings in rows:
            line = "%-11s" % name
            for mode, _ in modes:
                cf_nsop, _ = timings[mode]
                line += "  %s=%.2fx" % (mode, split_timings[mode] / cf_nsop)
            print(line)
    print()
    print("results verified: JVM == native for all %d workloads" % len(rows))
    shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()
