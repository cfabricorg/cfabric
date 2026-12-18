#!/usr/bin/env python3
"""Simple Wren benchmark matrix: original wren_cli vs cfabric profiles.

Reports external wall-clock medians. Source-run engines (wren_cli, --lang=wrenvm,
native JIT) include startup + compile + execute; native AOT splits compile and
run of a prebuilt binary. See docs/wren-native.md for profile definitions.
"""
import argparse
import datetime
import json
import os
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
CFABRIC = os.path.join(ROOT, "cfabric")
WREN_DIR = os.path.join(ROOT, "bench", "wren")

WORKLOADS = [
    ("noop", "noop.wren", True, "startup baseline"),
    ("fib", "fib.wren", True, "recursive static method calls"),
    ("loops", "loops.wren", True, "boxed arithmetic in a for range"),
    ("dispatch", "dispatch.wren", True, "alternating classes at one call site"),
    ("alloc", "alloc.wren", True, "object/string allocation and GC throughput"),
    ("interp", "interp.wren", True, "string interpolation and toString dispatch"),
    ("lists", "lists.wren", True, "list growth, indexing and iteration"),
    ("maps", "maps.wren", True, "map literals, lookups and updates"),
    ("inherit", "inherit.wren", True, "inherited getters, super calls and operators"),
    ("builtins", "builtins.wren", True, "number and string primitive built-ins"),
    ("closures", "closures.wren", True, "closure calls and upvalue mutation"),
    ("collections", "collections.wren", False, "lists, maps, closures and collection APIs"),
    ("fibers", "fibers.wren", False, "fiber yield/resume switches"),
]


def run(args, cwd=None):
    return subprocess.run(args, cwd=cwd, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True)


def find_wren(explicit):
    candidates = []
    if explicit:
        candidates.append(explicit)
    if os.environ.get("WREN"):
        candidates.append(os.environ["WREN"])
    for name in ("wren_cli", "wren"):
        p = shutil.which(name)
        if p:
            candidates.append(p)
    for c in candidates:
        if os.path.isfile(c) and os.access(c, os.X_OK):
            return c
        p = shutil.which(c)
        if p:
            return p
    return None


def clock_ms(cmd, verify=False):
    t0 = time.perf_counter_ns()
    r = run(cmd)
    dt = (time.perf_counter_ns() - t0) / 1e6
    if r.returncode != 0:
        sys.stderr.write(f"command failed ({r.returncode}): {' '.join(cmd)}\n")
        if r.stdout:
            sys.stderr.write(r.stdout + "\n")
        if r.stderr:
            sys.stderr.write(r.stderr + "\n")
        raise SystemExit(2)
    return dt, (r.stdout if verify else None)


def sample(cmd, runs, warmups, verify=False):
    for _ in range(warmups):
        dt, out = clock_ms(cmd, verify=verify)
        if verify:
            last = out
    vals = []
    got = last if verify and warmups else None
    for _ in range(runs):
        dt, out = clock_ms(cmd, verify=verify)
        vals.append(dt)
        if verify:
            got = out
    s = sorted(vals)
    return {
        "median_ms": statistics.median(vals),
        "min_ms": s[0],
        "max_ms": s[-1],
        "samples_ms": vals,
        "stdout": got,
    }


def git_head():
    try:
        r = run(["git", "-C", ROOT, "rev-parse", "--short", "HEAD"])
        return r.stdout.strip() if r.returncode == 0 else "unknown"
    except OSError:
        return "unknown"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--wren", default="", help="path to original wren_cli")
    ap.add_argument("--runs", type=int, default=7)
    ap.add_argument("--warmups", type=int, default=1)
    ap.add_argument("--check", action="store_true",
                    help="verify outputs only; do not time")
    ap.add_argument("--json", default="", help="write full timings to JSON")
    ap.add_argument("--only", default="", help="comma-separated workload names")
    args = ap.parse_args()

    if not os.path.isfile(CFABRIC):
        sys.stderr.write(f"missing {CFABRIC}; run make first\n")
        return 2
    wren = find_wren(args.wren)
    if not wren:
        sys.stderr.write("cannot find wren_cli (use --wren PATH or set WREN)\n")
        return 2
    if args.runs < 1:
        sys.stderr.write("--runs must be >= 1\n")
        return 2

    wanted = [w for w in WORKLOADS if not args.only or w[0] in args.only.split(",")]
    wr_ver = run([wren, "--version"])
    version = (wr_ver.stdout or wr_ver.stderr).strip() if wr_ver.returncode == 0 else "unknown"
    meta = {
        "date_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
        "host": platform.platform(),
        "machine": platform.machine(),
        "wren_cli": os.path.abspath(wren),
        "wren_version": version,
        "cfabric_commit": git_head(),
        "runs": args.runs,
        "warmups": args.warmups,
    }

    results = {}
    with tempfile.TemporaryDirectory(prefix="cf_wren_bench_") as tmp:
        for name, fname, native, desc in wanted:
            src = os.path.join(WREN_DIR, fname)
            if not os.path.isfile(src):
                sys.stderr.write(f"missing workload {src}\n")
                return 2
            exe = os.path.join(tmp, name + "_native")
            cmds = {
                "original": [wren, src],
                "wrenvm": [CFABRIC, "--lang=wrenvm", src],
            }
            if native:
                cmds["native_jit"] = [CFABRIC, "--lang=wren-native", src]
                cmds["native_compile"] = [CFABRIC, "--lang=wren-native", "-o", exe, src]
                cmds["native_run"] = [exe]

            # Verify every supported engine against original Wren's stdout.
            expected = None
            for key, cmd in cmds.items():
                r = run(cmd)
                if r.returncode != 0:
                    sys.stderr.write(f"FAIL {name}/{key}: {' '.join(cmd)}\n{r.stderr}")
                    return 2
                if key == "native_compile":
                    continue
                if expected is None:
                    expected = r.stdout
                elif r.stdout != expected:
                    sys.stderr.write(
                        f"FAIL {name}/{key}: output differs from original Wren\n"
                        f"expected={expected!r}\nactual={r.stdout!r}\n")
                    return 2
            row = {"description": desc, "native_supported": native,
                   "expected_stdout": expected}
            if args.check:
                print(f"PASS {name:12s} {desc} (native={'yes' if native else 'no'})")
                results[name] = row
                continue

            row["timings"] = {}
            for key in ("original", "wrenvm", "native_jit", "native_run"):
                if key not in cmds:
                    continue
                row["timings"][key] = sample(cmds[key], args.runs, args.warmups)
            if native:
                # Recompile once so the binary used for run timings exists even
                # if compile samples were not requested separately before.
                _, _ = clock_ms(cmds["native_compile"])
                row["timings"]["native_compile"] = sample(
                    cmds["native_compile"], args.runs, args.warmups)
            results[name] = row
            print(f"done {name}")

    if args.check:
        print("all outputs match")
        return 0

    print()
    print(f"Original: {meta['wren_cli']} ({meta['wren_version']}); "
          f"cfabric {meta['cfabric_commit']}; runs={args.runs} median ms; "
          f"warmups={args.warmups}")
    print(f"Host: {meta['host']} ({meta['machine']})")
    print()
    header = ("| Workload | Wren CLI | wrenvm | Native JIT | AOT compile | "
              "AOT run | AOT total | Run × | AOT total × |")
    print(header)
    print("| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
    for name, fname, native, desc in wanted:
        row = results[name]
        t = row.get("timings", {})
        def f(k):
            return f"{t[k]['median_ms']:.2f}" if k in t else "—"
        orig = t.get("original", {}).get("median_ms")
        if native and orig:
            run_ratio = orig / t["native_run"]["median_ms"]
            aot_total = (t["native_compile"]["median_ms"] +
                         t["native_run"]["median_ms"])
            aot_ratio = orig / aot_total
            aot_total_s = f"{aot_total:.2f}"
            rr = f"{run_ratio:.2f}×"
            ar = f"{aot_ratio:.2f}×"
        else:
            aot_total_s = "—"
            rr = ar = "—"
        print(f"| `{name}` | {f('original')} | {f('wrenvm')} | {f('native_jit')} | "
              f"{f('native_compile')} | {f('native_run')} | {aot_total_s} | {rr} | {ar} |")
    print()
    print("All timings are external wall-clock medians in milliseconds. "
          "Wren CLI, wrenvm and Native JIT are whole source runs "
          "(startup + compile + execute). AOT compile/run/total separate a "
          "prebuilt native executable; Run × = Wren CLI / AOT run and "
          "AOT total × = Wren CLI / (AOT compile + AOT run).")
    print("See docs/wren-native.md for the accepted native subset and "
          "docs/wren-hosted.md for the hosted VM profile.")

    if args.json:
        with open(args.json, "w") as fp:
            json.dump({"metadata": meta, "results": results}, fp, indent=2)
        print(f"wrote {args.json}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
