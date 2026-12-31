#!/usr/bin/env python3
"""Compile-time and code-size matrix: CFabric vs GCC vs TinyCC vs Clang vs FTLC.

All five compile the *same* source for the host ISA (arm64 here). Different
artefact models, so two kinds of number are reported:

  compile time
    - Wall-to-wall is the only cross-engine basis: each figure times a whole
      process invocation (exec, dynamic loading, system headers, codegen and,
      for GCC/TinyCC/Clang/FTLC, linking).  CFabric is timed with `--emit-only`
      (compile+emit, never executes), matching the native engines' build.
    - CFabric's in-process pipeline (`--stats compile=`) is reported
      separately as informational: its counter starts once the compiler is
      resident, so it excludes process start/dylib load and must not be
      compared with the wall figures.  A one-time empty-program cost is also
      measured for each engine so a marginal (wall - one-time) rate can be
      derived.
    - GCC / TinyCC / Clang / FTLC: wall time of a full `-std=c99 -O2 -o <exe>`
      build, i.e. parse + codegen + write Mach-O, including process start.
      FTLC is invoked at explicit `-O2` like GCC/Clang (its own default is
      `-O3`) and keeps its default multicore parallelism (`-j` per core),
      which is part of what is being measured. A program FTLC fails to build
      is reported as `-` (NaN), never as a fast time.
    - FTLC is optional, like TinyCC: located via $FTLC, ~/.ftlc/bin/ftlc,
      /opt/homebrew/bin/ftlc, /usr/local/bin/ftlc, then PATH. When absent its
      columns are `-` and the rest of the matrix is unaffected.

  code size
    - CFabric: `code=` from --stats: the bytes of machine code + literal pool it
      JITs. CFabric produces no standalone executable (it is a JIT; the only
      image it writes is the bare-metal kernel).
    - GCC / TinyCC / Clang: the `__text` section of the produced executable
      (generated machine code, excluding CRT/PLT/strings), plus total file size
      for context.
    - FTLC: `__text` of its executable, which statically embeds the parts of
      FTLC's own runtime/libc the program pulls in, so it is not directly
      comparable with the other engines' `__text` on small programs. Total
      file size is the fairer FTLC comparison.

Usage:  python3 bench/compile_matrix.py [--quick]
"""
import glob
import os
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CF = os.path.join(ROOT, "cfabric")

TCC_CANDIDATES = ["/tmp/tinycc/tcc", "/tmp/tcc-inst/bin/tcc", "/tmp/tcc-bench/arm64/bin/tcc"]
FTLC_CANDIDATES = [os.path.expanduser("~/.ftlc/bin/ftlc"), "/opt/homebrew/bin/ftlc",
                   "/usr/local/bin/ftlc"]
CLANG = shutil.which("clang") or "/usr/bin/clang"
SIZE = shutil.which("size")


def find_tcc():
    for c in TCC_CANDIDATES:
        if os.path.exists(c):
            return c
    return shutil.which("tcc")


def find_ftlc():
    env = os.environ.get("FTLC")
    if env:
        return env if os.path.exists(env) else shutil.which(env)
    for c in FTLC_CANDIDATES:
        if os.path.exists(c):
            return c
    return shutil.which("ftlc")


def find_gcc():
    """A real GCC, not the /usr/bin/gcc -> clang shim macOS ships."""
    for name in ("gcc-16", "gcc-15", "gcc-14", "gcc-13", "gcc-12"):
        c = shutil.which(name)
        if c:
            return c
    for c in sorted(glob.glob("/opt/homebrew/bin/gcc-*")):
        if os.path.basename(c) in ("gcc-ar-16",):
            continue
        return c
    c = shutil.which("gcc")
    if c:
        r = run([c, "--version"])
        if "Apple clang" not in r.stdout:
            return c
    return None


TCC = find_tcc()
FTLC = find_ftlc()
GCC = find_gcc()

FILES = sorted(glob.glob(os.path.join(ROOT, "tests", "programs", "*.c")))
EXAMPLES = ["bitcoin_sim", "chess_sim", "raytracer", "sort_merge", "sort_quick", "sudoku", "sudoku_dlx"]
for e in EXAMPLES:
    p = os.path.join(ROOT, "examples", "c", e + ".c")
    if os.path.exists(p):
        FILES.append(p)


def run(cmd, cwd=None, timeout=120):
    return subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout)


def best_clock(cmd, runs=5, cwd=None):
    """Fastest of `runs` invocations (first run discarded as a warm-up).

    The benchmark machine is shared, so a median mostly measures whatever else
    happened to be running; the minimum is the run least disturbed by other
    load and reproduces an idle machine's median to within a few percent."""
    run(cmd, cwd=cwd)   # warm-up: cold page cache / dylib resolution
    best = float("inf")
    for _ in range(runs):
        t0 = time.perf_counter()
        r = run(cmd, cwd=cwd)
        best = min(best, (time.perf_counter() - t0) * 1000.0)
    return best, r


def text_bytes(path):
    """Exact .text/__text section size (falls back to file size)."""
    if SIZE:
        r = run([SIZE, "-m", path])
        # Xcode's ld puts code in __text; GCC's ld64 wrapper uses __text_startup
        # for the same bytes, so sum every __text* section.
        secs = re.findall(r"Section (__text\w*):\s*(\d+)", r.stdout)
        if secs:
            return sum(int(v) for _, v in secs)
        # GNU size has no -m: its default table is "text data bss dec hex file".
        r = run([SIZE, path])
        m = re.search(r"^\s*(\d+)\s+\d+\s+\d+", r.stdout, re.MULTILINE)
        if m:
            return int(m.group(1))
    return os.path.getsize(path)


def cfabric_stats(src):
    """(in-process compile us, code bytes) from --stats; runs the program (native)."""
    best_us, best_code = None, None
    for _ in range(5):
        r = run([CF, "--stats", src], cwd=ROOT)
        m = re.search(r"compile=([0-9.]+) us .*?code=(\d+) B", r.stderr)
        if not m:
            raise RuntimeError(f"no cfabric stats for {src}: {r.stderr[:300]}")
        us, code = float(m.group(1)), int(m.group(2))
        best_us = us if best_us is None else min(best_us, us)
        best_code = code
    return best_us, best_code


def fnum(v, nd=1):
    return ("%." + str(nd) + "f") % v if v == v else "-"


def fint(v):
    return "%d" % v if v == v else "-"


def fbest(vals, ref):
    ok = [v for v in vals if v == v and v > 0]
    return "%.2f×" % (ref / min(ok)) if ok and ref == ref else "-"


def main():
    quick = "--quick" in sys.argv
    files = FILES[:6] if quick else FILES
    if not os.path.exists(CF):
        print("cfabric not built")
        return 1

    rows = []
    ftlc_failures = []
    print("Compile-time / code-size matrix (%d programs)" % len(files))
    print("  timings: fastest of 5 runs; host load %.2f %.2f %.2f" % os.getloadavg())
    print("  engines: CFabric, %s, %s, %s, %s\n" % (
        ("GCC " + GCC) if GCC else "GCC MISSING",
        ("TinyCC " + TCC) if TCC else "TinyCC MISSING", CLANG,
        ("FTLC " + FTLC) if FTLC else "FTLC MISSING"))

    for src in files:
        name = os.path.relpath(src, ROOT)
        nlines = sum(1 for _ in open(src, errors="ignore"))
        cf_us, cf_code = cfabric_stats(src)
        # like-for-like wall clock: compile-only, never executes the program
        cf_wall, _ = best_clock([CF, "--emit-only", src], runs=5, cwd=ROOT)

        gcc_ms = gcc_text = gcc_file = float("nan")
        if GCC:
            with tempfile.TemporaryDirectory() as td:
                out = os.path.join(td, "a.out")
                gcc_ms, r = best_clock([GCC, "-std=c99", "-O2", "-o", out, src, "-lm"], runs=5)
                if r.returncode == 0 and os.path.exists(out):
                    gcc_text = text_bytes(out)
                    gcc_file = os.path.getsize(out)

        tcc_ms = tcc_text = tcc_file = float("nan")
        if TCC:
            with tempfile.TemporaryDirectory() as td:
                out = os.path.join(td, "a.out")
                tcc_ms, r = best_clock([TCC, "-std=c99", "-o", out, src], runs=5)
                if r.returncode == 0 and os.path.exists(out):
                    tcc_text = text_bytes(out)
                    tcc_file = os.path.getsize(out)

        with tempfile.TemporaryDirectory() as td:
            out = os.path.join(td, "a.out")
            cl_ms, r = best_clock([CLANG, "-std=c99", "-O2", "-o", out, src, "-lm"], runs=5)
            cl_text = cl_file = float("nan")
            if r.returncode == 0 and os.path.exists(out):
                cl_text = text_bytes(out)
                cl_file = os.path.getsize(out)

        ft_ms = ft_text = ft_file = float("nan")
        if FTLC:
            with tempfile.TemporaryDirectory() as td:
                out = os.path.join(td, "a.out")
                ft_ms, r = best_clock([FTLC, "-std=c99", "-O2", "-o", out, src], runs=5)
                if r.returncode == 0 and os.path.exists(out):
                    ft_text = text_bytes(out)
                    ft_file = os.path.getsize(out)
                else:
                    # A failed build must not count as a fast compile.
                    ft_ms = float("nan")
                    ftlc_failures.append(name)

        rows.append(dict(name=name, nlines=nlines, cf_us=cf_us, cf_code=cf_code, cf_wall=cf_wall,
                         gcc_ms=gcc_ms, gcc_text=gcc_text, gcc_file=gcc_file,
                         tcc_ms=tcc_ms, tcc_text=tcc_text, tcc_file=tcc_file,
                         cl_ms=cl_ms, cl_text=cl_text, cl_file=cl_file,
                         ft_ms=ft_ms, ft_text=ft_text, ft_file=ft_file))
        print("  %-42s cf %6.3f ms | gcc %6.1f ms | tcc %6.1f ms | clang %6.1f ms | ftlc %6.1f ms" %
              (name, cf_wall, gcc_ms, tcc_ms, cl_ms, ft_ms))

    def geo(vals):
        vals = [v for v in vals if v == v and v > 0]
        return statistics.geometric_mean(vals) if vals else float("nan")

    # One-time cost: an empty program, built the same way each engine is used.
    fixed = {"cf": float("nan"), "gcc": float("nan"),
             "tcc": float("nan"), "cl": float("nan"), "ft": float("nan")}
    with tempfile.TemporaryDirectory() as td:
        esrc = os.path.join(td, "empty.c")
        with open(esrc, "w") as f:
            f.write("int main(void){return 0;}\n")
        eout = os.path.join(td, "a.out")
        fixed["cf"] = best_clock([CF, "--emit-only", esrc], runs=7, cwd=ROOT)[0]
        if GCC:
            fixed["gcc"] = best_clock([GCC, "-std=c99", "-O2", "-o", eout, esrc], runs=7)[0]
        if TCC:
            fixed["tcc"] = best_clock([TCC, "-std=c99", "-o", eout, esrc], runs=7)[0]
        fixed["cl"] = best_clock([CLANG, "-std=c99", "-O2", "-o", eout, esrc], runs=7)[0]
        if FTLC:
            ft_fixed_ms, r = best_clock([FTLC, "-std=c99", "-O2", "-o", eout, esrc], runs=7)
            fixed["ft"] = ft_fixed_ms if r.returncode == 0 else float("nan")

    def klps(r, key, subtract=0.0):
        denom = r[key] - subtract
        return r["nlines"] / denom if denom == denom and denom > 0 else float("nan")

    def kfmt(v):
        if v != v:
            return "-"
        return ("%.0f" % v) if v >= 10 else ("%.1f" % v)

    print("\n## Compile time, wall-to-wall, ms (lower is better)\n")
    print("Each figure times a whole process invocation: exec, dynamic loading, "
          "system headers, codegen and (for the native engines) linking.\n")
    print("| Program | **CFabric** | **GCC `-O2`** | **TinyCC** | **Clang `-O2`** | **FTLC `-O2`** |")
    print("| :--- | ---: | ---: | ---: | ---: | ---: |")
    for r in rows:
        print("| %s | **%.3f** | %s | %s | %s | %s |" %
              (r["name"], r["cf_wall"],
               fnum(r["gcc_ms"]), fnum(r["tcc_ms"]), fnum(r["cl_ms"]), fnum(r["ft_ms"])))
    print("| **Geometric mean** | **%.3f** | **%s** | **%s** | **%s** | **%s** |" %
          (geo([r["cf_wall"] for r in rows]),
           fnum(geo([r["gcc_ms"] for r in rows])), fnum(geo([r["tcc_ms"] for r in rows])),
           fnum(geo([r["cl_ms"] for r in rows])), fnum(geo([r["ft_ms"] for r in rows]))))
    print("| **Empty program (one-time)** | **%s** | **%s** | **%s** | **%s** | **%s** |" %
          (fnum(fixed["cf"], 2), fnum(fixed["gcc"]), fnum(fixed["tcc"]),
           fnum(fixed["cl"]), fnum(fixed["ft"])))

    print("\n## Throughput, geometric-mean Klps (wall; higher is better)\n")
    print("Tiny programs are dominated by the one-time cost, which is the point: "
          "the marginal row subtracts the empty-program baseline.\n")
    print("| | **CFabric** | **GCC `-O2`** | **TinyCC** | **Clang `-O2`** | **FTLC `-O2`** |")
    print("| :--- | ---: | ---: | ---: | ---: | ---: |")
    print("| Wall | **%s** | %s | %s | %s | %s |" % (
        kfmt(geo([klps(r, "cf_wall") for r in rows])),
        kfmt(geo([klps(r, "gcc_ms") for r in rows])),
        kfmt(geo([klps(r, "tcc_ms") for r in rows])),
        kfmt(geo([klps(r, "cl_ms") for r in rows])),
        kfmt(geo([klps(r, "ft_ms") for r in rows]))))
    print("| Wall − one-time | %s | %s | %s | %s | %s |" % (
        kfmt(geo([klps(r, "cf_wall", fixed["cf"]) for r in rows])),
        kfmt(geo([klps(r, "gcc_ms", fixed["gcc"]) for r in rows])),
        kfmt(geo([klps(r, "tcc_ms", fixed["tcc"]) for r in rows])),
        kfmt(geo([klps(r, "cl_ms", fixed["cl"]) for r in rows])),
        kfmt(geo([klps(r, "ft_ms", fixed["ft"]) for r in rows]))))

    print("\n## CFabric core pipeline, ms — informational (excludes process start/dylib load)\n")
    print("Not comparable with the wall figures above; useful for tracking the "
          "compiler's own passes.\n")
    print("| Program | pipeline |")
    print("| :--- | ---: |")
    for r in rows:
        print("| %s | %.3f |" % (r["name"], r["cf_us"] / 1000.0))
    print("| **Geometric mean** | **%.3f** |" % geo([r["cf_us"] / 1000.0 for r in rows]))

    print("\n## Generated machine code, bytes (lower is better)\n")
    print("| Program | **CFabric `code=`** | GCC `-O2` `__text` | TinyCC `__text` | Clang `-O2` `__text` | FTLC `-O2` `__text` | CFabric vs best |")
    print("| :--- | ---: | ---: | ---: | ---: | ---: | ---: |")
    for r in rows:
        print("| %s | **%d** | %s | %s | %s | %s | %s |" %
              (r["name"], r["cf_code"], fint(r["gcc_text"]), fint(r["tcc_text"]),
               fint(r["cl_text"]), fint(r["ft_text"]),
               fbest([r["gcc_text"], r["tcc_text"], r["ft_text"], r["cl_text"]], r["cf_code"])))
    g_cf = geo([r["cf_code"] for r in rows])
    g_all = [geo([r[k] for r in rows]) for k in ("cf_code", "gcc_text", "tcc_text", "cl_text", "ft_text")]
    print("| **Geometric mean** | **%.0f** | **%.0f** | **%.0f** | **%.0f** | **%.0f** | **%s** |" %
          (g_cf, g_all[1], g_all[2], g_all[3], g_all[4],
           fbest(g_all[1:], g_cf)))
    print("\nFTLC `__text` includes the parts of its statically embedded "
          "runtime/libc the program pulls in; see the docstring.")

    print("\n## Total executable size, bytes (GCC/TinyCC/Clang/FTLC; CFabric is a JIT)\n")
    print("| Program | GCC `-O2` | TinyCC | Clang `-O2` | FTLC `-O2` |")
    print("| :--- | ---: | ---: | ---: | ---: |")
    for r in rows:
        print("| %s | %s | %s | %s | %s |" %
              (r["name"], fint(r["gcc_file"]), fint(r["tcc_file"]), fint(r["cl_file"]),
               fint(r["ft_file"])))
    print("| **Geometric mean** | **%.0f** | **%.0f** | **%.0f** | **%.0f** |" %
          (geo([r["gcc_file"] for r in rows]), geo([r["tcc_file"] for r in rows]),
           geo([r["cl_file"] for r in rows]), geo([r["ft_file"] for r in rows])))
    if ftlc_failures:
        print("\nFTLC failed to build %d/%d programs: %s" %
              (len(ftlc_failures), len(rows), ", ".join(ftlc_failures)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
