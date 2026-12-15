#!/usr/bin/env python3
"""Run the slow test suites concurrently.

Every suite below is an independent process that talks to the compiler through
the filesystem and its own temporary directory, so the wall clock is dominated
by running them one after another rather than by any suite's own work -- on a
10-core host the full matrix drops from ~3 minutes to well under one.

Usage:
    python3 tools/run_suites.py                 # min(8, CPUs) workers
    python3 tools/run_suites.py --jobs 4
    python3 tools/run_suites.py --only gameboy,tooling
    python3 tools/run_suites.py --list

`make test-par` runs the same list as `make test`.  Output is printed per suite
in completion order (a suite's output is buffered so it never interleaves), and
the exit status is non-zero if any suite failed.
"""
import argparse
import os
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

SUITES = [
    ("run_tests",       ["python3", "tests/differential/run_tests.py", "--wasm"]),
    ("libcfabric",      ["python3", "tests/integration/test_libcfabric.py"]),
    ("checked_ir",      ["make", "test-checked"]),
    ("vala",            ["python3", "tests/frontends/vala/test_vala.py"]),
    ("ts",              ["python3", "tests/micro/ts/test_ts.py"]),
    ("lisp",            ["python3", "tests/micro/lisp/test_lisp.py"]),
    ("swift",           ["python3", "tests/micro/swift/test_swift.py"]),
    ("micro_layout",    ["python3", "tests/micro/test_micro_layout.py"]),
    ("micro_q2",        ["python3", "tests/micro/test_micro_q2.py"]),
    ("micro_java",      ["python3", "tests/micro/test_micro_java.py"]),
    ("pkgconfig",       ["python3", "tests/integration/test_pkgconfig.py"]),
    ("verilog_bm",      ["python3", "tests/backends/fpga/test_verilog_and_bm.py"]),
    ("actor",           ["python3", "tests/backends/fpga/test_actor.py"]),
    ("rv64_qemu",       ["python3", "tests/backends/rv64/test_rv64_qemu.py"]),
    ("tigr",            ["python3", "tests/integration/test_tigr.py"]),
    ("juggler",         ["python3", "tests/integration/test_juggler.py"]),
    ("2d_arrays",       ["python3", "tests/frontends/c/test_2d_arrays.py"]),
    ("ffi_surface",     ["python3", "tests/integration/test_ffi_surface.py"]),
    ("wasm",            ["python3", "tests/backends/test_wasm.py"]),
    ("gameboy",         ["python3", "tests/integration/gameboy/test_gameboy.py"]),
    ("gameboy_web",     ["python3", "tests/integration/gameboy/test_gameboy_web.py"]),
    ("include_limits",  ["python3", "tests/frontends/c/test_include_limits.py"]),
    ("pp_lines",        ["python3", "tests/frontends/c/test_pp_lines.py"]),
    ("many_locals",     ["python3", "tests/frontends/c/test_many_locals.py"]),
    ("hosted",          ["python3", "tests/integration/test_hosted.py"]),
    ("boundaries",      ["python3", "tests/frontends/c/test_boundaries.py"]),
    ("correctness",     ["python3", "tests/core/test_correctness_fixes.py"]),
    ("timing",          ["python3", "tests/core/test_timing.py"]),
    ("redeclarations",  ["python3", "tests/frontends/c/test_redeclarations.py"]),
    ("switch_dispatch", ["python3", "tests/core/test_switch_dispatch.py"]),
    ("tooling",         ["python3", "tests/integration/test_tooling.py"]),
    ("parallel",        ["python3", "tests/core/test_parallel.py"]),
    ("varargs",         ["python3", "tests/linker/test_varargs.py"]),
    ("link",            ["python3", "tests/linker/test_link.py"]),
    ("link_parallel",   ["python3", "tests/linker/test_link_parallel.py"]),
    ("fuzz_diff",       ["python3", "tests/fuzz/fuzz_diff.py", "--cases", "6",
                         "--seed", "20261129", "--targets", "native,wasm"]),
]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--jobs", type=int, default=0,
                    help="parallel suites (default: min(8, CPUs))")
    ap.add_argument("--only", default="",
                    help="comma-separated suite names (see --list)")
    ap.add_argument("--list", action="store_true")
    args = ap.parse_args()

    if args.list:
        for name, _ in SUITES:
            print(name)
        return 0

    chosen = SUITES
    if args.only:
        want = {s.strip() for s in args.only.split(",") if s.strip()}
        chosen = [(n, c) for n, c in SUITES if n in want]
        unknown = want - {n for n, _ in SUITES}
        if unknown:
            print("run_suites: unknown suite(s): %s" % ", ".join(sorted(unknown)),
                  file=sys.stderr)
            return 2
        if not chosen:
            print("run_suites: no suites selected", file=sys.stderr)
            return 2

    jobs = args.jobs or int(os.environ.get("CF_TEST_JOBS", 0)) or min(8, os.cpu_count() or 4)
    jobs = max(1, jobs)

    def run(item):
        name, cmd = item
        t0 = time.monotonic()
        p = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True,
                           env=dict(os.environ, PYTHONUNBUFFERED="1"))
        dt = time.monotonic() - t0
        return name, p.returncode, p.stdout, p.stderr, dt

    print("run_suites: %d suites, %d workers" % (len(chosen), jobs))
    failed = []
    t0 = time.monotonic()
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        for name, rc, out, err, dt in pool.map(run, chosen):
            status = "PASS" if rc == 0 else "FAIL"
            print("\n=== [%s] %s (%.1fs) ===" % (status, name, dt))
            if out:
                print(out.rstrip())
            if err:
                print(err.rstrip(), file=sys.stderr)
            if rc != 0:
                failed.append(name)

    total = time.monotonic() - t0
    print("\n%d/%d suites passed in %.1fs." % (len(chosen) - len(failed), len(chosen), total))
    if failed:
        print("failed: %s" % ", ".join(failed), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
