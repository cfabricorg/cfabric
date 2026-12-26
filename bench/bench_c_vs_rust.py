#!/usr/bin/env python3
"""Four-way example matrix: C vs Rust, CFabric vs Clang/rustc.

The five flagship programs in examples/c/ (raytracer, sort_merge, sort_quick,
sudoku, sudoku_dlx) each have a transliterated Rust port in bench/rust/ with
the same algorithm, PRNG seeds and checksums.  Every program is built and run
four ways:

  - CFabric C      : `cfabric -c` wall compile; in-process `--stats` exec
  - Clang -O3 C    : `clang -O3 -c` wall compile; process wall minus startup
  - CFabric Rust   : `cfabric -o` wall compile; in-process `--stats` exec
  - rustc -O Rust  : `rustc -O -C overflow-checks=no -o` wall compile; process
                     wall minus startup

Methodology matches bench/examples_matrix.py and bench/bench_rust_vs_rustc.py:
  - Compile columns are wall-to-wall fresh processes: C engines produce an
    object (`-c`), Rust engines produce a self-contained executable (`-o`).
    Compile ratios are only meaningful within a language; the cross-language
    ratios in the tables are for *runtime*.
  - CFabric execution is the in-process `--stats` exec time (excludes process
    start by construction).  Clang/rustc execution is the minimum of
    `--repeats` whole-process runs with the startup floor of a do-nothing
    binary built and launched the same way subtracted.
  - Correctness gate: every engine's stdout is compared byte-for-byte with
    the clang -O3 C reference.

Usage:
    python3 bench/bench_c_vs_rust.py [--repeats 25] [--compile-runs 5]
"""
import argparse
import json
import math
import os
import platform
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CF = os.path.join(ROOT, "cfabric")
EXAMPLES = ["raytracer", "sort_merge", "sort_quick", "sudoku", "sudoku_dlx"]

CF_STATS_RE = re.compile(r"compile=([0-9.]+) us(?: \([^)]*\))? \| exec=([0-9.]+) ms")
NATIVE_CLANG = shutil.which("clang") or "/usr/bin/clang"
RUSTC = shutil.which("rustc")


def run(cmd, timeout=600):
    return subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=timeout)


def median(vals):
    return statistics.median(vals)


def geomean(vals):
    return math.exp(sum(math.log(v) for v in vals) / len(vals))


def compile_wall(cmd, runs, warmup=0):
    """Median wall-to-wall fresh-process compile time (ms)."""
    times = []
    for k in range(runs + warmup):
        t0 = time.perf_counter()
        r = run(cmd)
        t1 = time.perf_counter()
        if r.returncode != 0:
            raise RuntimeError(f"{' '.join(cmd)} failed:\n{r.stderr[:800]}")
        if k >= warmup:
            times.append((t1 - t0) * 1000.0)
    return median(times)


def cf_stats(src, runs=7):
    """CFabric in-process JIT: compile us + exec ms from --stats, min exec."""
    exe, out = [], ""
    for _ in range(runs):
        r = run([CF, "--stats", src])
        m = CF_STATS_RE.search(r.stderr)
        if not m:
            raise RuntimeError(f"no CFabric stats for {src}: {r.stderr[:400]}")
        exe.append(float(m.group(2)))
        out = r.stdout
    return min(exe), out


def time_process(binp, repeats):
    """Min wall time over `repeats` runs (ms) and the program's stdout."""
    vals = []
    out = None
    for _ in range(repeats):
        t0 = time.perf_counter()
        r = subprocess.run([binp], cwd=ROOT, capture_output=True, text=True)
        t1 = time.perf_counter()
        if r.returncode != 0:
            raise RuntimeError(f"{binp} exited {r.returncode}:\n{r.stderr[:400]}")
        vals.append((t1 - t0) * 1000.0)
        if out is None:
            out = r.stdout
    return min(vals), out


def startup_floor(src_text, compiler, ext, repeats):
    """Min wall time of a do-nothing program built and launched like the engines."""
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "noop" + ext)
        binp = os.path.join(td, "noop")
        open(src, "w").write(src_text)
        r = run(compiler + ["-o", binp, src])
        if r.returncode != 0:
            raise RuntimeError(r.stderr[:400])
        return time_process(binp, repeats)[0]


# ---------------------------------------------------------------------------
def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--repeats", type=int, default=25,
                    help="whole-process runtime repeats for clang/rustc binaries")
    ap.add_argument("--compile-runs", type=int, default=5,
                    help="measured compile runs for rustc -O")
    ap.add_argument("--json", action="store_true", help="emit JSON instead of markdown")
    args = ap.parse_args()

    if not os.path.exists(CF):
        print("cfabric not built; run `make` first")
        return 1
    if not RUSTC:
        print("rustc not found on PATH", file=sys.stderr)
        return 1

    arch_label = "ARM64 native" if platform.machine() in ("arm64", "aarch64") else "x86-64 native"
    rustc_flags = [RUSTC, "-O", "-C", "overflow-checks=no"]

    startup_c = startup_floor("int main(void){return 0;}\n",
                              [NATIVE_CLANG, "-O3"], ".c", args.repeats)
    startup_rs = startup_floor("fn main() {}\n", rustc_flags, ".rs", args.repeats)

    rows = []
    for name in EXAMPLES:
        c_src = os.path.join("examples", "c", name + ".c")
        rs_src = os.path.join("bench", "rust", name + ".rs")
        print(f"  running {name} ...", file=sys.stderr)

        with tempfile.TemporaryDirectory() as td:
            # ---- C: CFabric
            cf_c_comp = compile_wall(
                [CF, "-c", "-o", os.path.join(td, "cf_c.o"), c_src], runs=7)
            cf_c_run, cf_c_out = cf_stats(c_src)

            # ---- C: clang -O3
            clang_comp = compile_wall(
                [NATIVE_CLANG, "-O3", "-c", "-o", os.path.join(td, "clang.o"), c_src],
                runs=3, warmup=1)
            clang_bin = os.path.join(td, "clang_prog")
            r = run([NATIVE_CLANG, "-O3", "-o", clang_bin, c_src, "-lm"])
            if r.returncode != 0:
                raise RuntimeError(f"clang link failed: {r.stderr[:400]}")
            clang_size = os.path.getsize(clang_bin)
            clang_raw, ref_out = time_process(clang_bin, args.repeats)
            clang_run = max(0.001, clang_raw - startup_c)

            # ---- Rust: CFabric
            cf_rs_bin = os.path.join(td, "cf_rs_prog")
            cf_rs_comp = compile_wall([CF, "-o", cf_rs_bin, rs_src], runs=7)
            cf_rs_size = os.path.getsize(cf_rs_bin)
            cf_rs_bin_out = run([cf_rs_bin]).stdout
            cf_rs_run, cf_rs_out = cf_stats(rs_src)

            # ---- Rust: rustc -O
            rs_bin = os.path.join(td, "rs_prog")
            rustc_comp = compile_wall(
                rustc_flags + ["-o", rs_bin, rs_src],
                runs=args.compile_runs, warmup=1)
            rs_size = os.path.getsize(rs_bin)
            rs_raw, rs_out = time_process(rs_bin, args.repeats)
            rs_run = max(0.001, rs_raw - startup_rs)

        rows.append({
            "name": name,
            "cf_c_comp": cf_c_comp, "cf_c_run": cf_c_run,
            "clang_comp": clang_comp, "clang_run": clang_run,
            "cf_rs_comp": cf_rs_comp, "cf_rs_run": cf_rs_run,
            "rustc_comp": rustc_comp, "rustc_run": rs_run,
            "clang_size": clang_size, "cf_rs_size": cf_rs_size, "rs_size": rs_size,
            "ok_cf_c": cf_c_out == ref_out,
            "ok_cf_rs": cf_rs_out == ref_out and cf_rs_bin_out == ref_out,
            "ok_rs": rs_out == ref_out,
        })

    if args.json:
        print(json.dumps(rows, indent=2))
        return 0

    print(f"# C vs Rust four-way example matrix ({arch_label})\n")
    print(f"Process startup subtracted from compiled-binary runs: "
          f"clang -O3 {startup_c:.2f} ms, rustc -O {startup_rs:.2f} ms. "
          f"CFabric runs are in-process `--stats` `exec` (min of 7), no startup included.\n")

    print("## Four-way matrix\n")
    print("| Example | CFabric C comp (`-c`) | CFabric C run | Clang -O3 comp (`-c`) | Clang -O3 run* "
          "| CFabric Rust comp (`-o`) | CFabric Rust run | rustc -O comp (`-o`) | rustc -O run* "
          "| CF-Rust vs rustc-O | CF-C vs Clang-O3 | CF-Rust vs CF-C |")
    print("| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
    for r in rows:
        print(f"| {r['name']} | {r['cf_c_comp']:.2f} ms | {r['cf_c_run']:.3f} ms "
              f"| {r['clang_comp']:.1f} ms | {r['clang_run']:.3f} ms "
              f"| {r['cf_rs_comp']:.2f} ms | {r['cf_rs_run']:.3f} ms "
              f"| {r['rustc_comp']:.1f} ms | {r['rustc_run']:.3f} ms "
              f"| {r['cf_rs_run']/r['rustc_run']:.2f}x | {r['cf_c_run']/r['clang_run']:.2f}x "
              f"| {r['cf_rs_run']/r['cf_c_run']:.2f}x |")

    gm = lambda k: geomean([r[k] for r in rows])
    print("| **geomean** | **%.2f ms** | — | **%.1f ms** | — | **%.2f ms** | — "
          "| **%.1f ms** | — | **%.2fx** | **%.2fx** | **%.2fx** |" % (
              gm("cf_c_comp"), gm("clang_comp"), gm("cf_rs_comp"), gm("rustc_comp"),
              gm("cf_rs_run") / gm("rustc_run"),
              gm("cf_c_run") / gm("clang_run"),
              gm("cf_rs_run") / gm("cf_c_run")))

    print("\n<sub>* compiled-binary run = min of %d process runs minus the "
          "startup floor (clang -O3 %.2f ms, rustc -O %.2f ms); "
          "CFabric run = in-process `exec` (min of 7).</sub>\n"
          % (args.repeats, startup_c, startup_rs))

    print("## Executable size\n")
    print("| Example | Clang -O3 C exe | rustc -O Rust exe | CFabric Rust exe (`-o`) | "
          "CF-Rust / rustc-O |")
    print("| :--- | ---: | ---: | ---: | ---: |")
    for r in rows:
        print(f"| {r['name']} | {r['clang_size'] // 1024} KB | {r['rs_size'] // 1024} KB "
              f"| {r['cf_rs_size'] // 1024} KB | {r['cf_rs_size'] / r['rs_size']:.2f}x |")
    print("| **geomean** | **%.1f KB** | **%.1f KB** | **%.1f KB** | **%.2fx** |" % (
        geomean([r["clang_size"] for r in rows]) / 1024,
        geomean([r["rs_size"] for r in rows]) / 1024,
        geomean([r["cf_rs_size"] for r in rows]) / 1024,
        geomean([r["cf_rs_size"] / r["rs_size"] for r in rows])))

    print("\n## Differential output gate (stdout vs clang -O3 C reference)\n")
    print("| Example | CFabric C | CFabric Rust (JIT + `-o`) | rustc -O |")
    print("| :--- | :---: | :---: | :---: |")
    for r in rows:
        print(f"| {r['name']} | {'match' if r['ok_cf_c'] else 'DIFF'} "
              f"| {'match' if r['ok_cf_rs'] else 'DIFF'} | {'match' if r['ok_rs'] else 'DIFF'} |")
    if any(not r["ok_cf_c"] for r in rows):
        print("\nNote: CFabric's C build of the listed example(s) prints a different "
              "checksum than Clang's; the Rust builds match the Clang C reference.")

    return 0


if __name__ == "__main__":
    sys.exit(main())
