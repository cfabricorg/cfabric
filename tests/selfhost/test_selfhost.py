#!/usr/bin/env python3
"""Self-hosting gate: can CFabric compile its own sources?

Every translation unit listed on the command line is compiled with the
compiler under test (`-c`, i.e. frontend + synthesizer + emitter + object
writer), and the result is compared against a per-platform baseline of
translation units that are known not to compile yet.

    python3 tests/selfhost/test_selfhost.py --cc ./cfabric --cflags "..." \\
        tests/selfhost/known_failures.darwin.txt src/*.c

A unit that fails without being in the baseline is a regression and fails the
run; a baseline entry that now compiles is reported as progress (it does not
fail the run, so fixing a gap never needs the baseline and the fix in the same
commit).  When nothing fails any more the gate also links the self-hosted
compiler (`--link`, all units at once) and uses it to compile and run a smoke
program, whose output has to match what the native compiler produces.

`--update` rewrites the baseline from the current tree.
"""
import argparse
import os
import platform
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
BASELINE_DIR = os.path.join(ROOT, "tests", "selfhost")


def host_os_name():
    """darwin/linux, the names used by the baseline files."""
    return "darwin" if sys.platform == "darwin" else platform.system().lower()


def default_baseline():
    return os.path.join(BASELINE_DIR, "known_failures.%s.txt" % host_os_name())


def read_baseline(path):
    entries = []
    if not os.path.exists(path):
        return entries
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.split("#", 1)[0].strip()
            if line:
                entries.append(line)
    return entries


def write_baseline(path, reasons):
    header = [
        "# Translation units CFabric cannot compile with itself yet.",
        "#",
        "# Measured on %s with `make test-selfhost`: a unit that stops compiling"
        % host_os_name(),
        "# and is not listed here fails the gate.  Delete a line once its unit",
        "# compiles; `make test-selfhost` names the stale entries.  Regenerate with",
        "# the same arguments `make test-selfhost` uses plus --update.",
        "",
    ]
    body = []
    for name in sorted(reasons):
        body.append("%s  # %s" % (name, reasons[name]) if reasons[name] else name)
    with open(path, "w", encoding="utf-8") as f:
        f.write("\n".join(header + body) + "\n")


def first_error(text):
    for line in text.splitlines():
        line = line.strip()
        if line:
            return line[:200]
    return "failed"


def rel(source):
    try:
        return os.path.relpath(os.path.abspath(source), ROOT)
    except ValueError:
        return source


def compile_unit(cc, flags, source, out_dir, index):
    obj = os.path.join(out_dir, "tu%03d.o" % index)
    cmd = [cc, "-c"] + flags + [source, "-o", obj]
    try:
        done = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=120)
    except subprocess.TimeoutExpired:
        return False, "timed out after 120 s"
    if done.returncode != 0:
        return False, first_error(done.stderr or done.stdout)
    return True, ""


def run_native_smoke(cc, smoke):
    done = subprocess.run([cc, smoke], cwd=ROOT, capture_output=True, text=True, timeout=300)
    return done.returncode, done.stdout, done.stderr


def run_selfhosted_smoke(cc, flags, sources, smoke):
    cmd = [cc, "--link"] + flags + sources + ["--", smoke]
    done = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=900)
    return done.returncode, done.stdout, done.stderr


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--cc", default="./cfabric", help="compiler under test")
    parser.add_argument("--cflags", default="", help="flags the sources need (include paths, -D)")
    parser.add_argument("--baseline", default=None,
                        help="known-failure list (default: tests/selfhost/known_failures.<os>.txt)")
    parser.add_argument("--update", action="store_true", help="rewrite the baseline from this tree")
    parser.add_argument("--smoke", default="tests/programs/01_arith_and_unsigned.c",
                        help="program the self-hosted compiler has to build once every unit compiles")
    parser.add_argument("--no-smoke", action="store_true", help="skip the link-and-run phase")
    parser.add_argument("--jobs", type=int, default=0, help="parallel compiles (default: CPU count)")
    parser.add_argument("sources", nargs="+", help="CFabric translation units")
    args = parser.parse_args()

    cc = args.cc
    if not os.path.isabs(cc):
        cc = os.path.abspath(os.path.join(ROOT, cc))
        if not os.path.exists(cc):
            cc = shutil.which(args.cc) or cc
    if not os.path.exists(cc):
        sys.exit("selfhost: no compiler at %s (run `make` first)" % cc)
    flags = args.cflags.split()
    baseline_path = args.baseline or default_baseline()
    baseline = set(read_baseline(baseline_path))

    jobs = args.jobs or (os.cpu_count() or 1)
    t0 = time.time()
    results = {}
    with tempfile.TemporaryDirectory(prefix="cf-selfhost-") as out_dir:
        # A tiny worker pool: the compiler is fast (a few ms per unit), so the
        # pool only hides process-spawn latency, but 200 units make that count.
        from concurrent.futures import ThreadPoolExecutor
        with ThreadPoolExecutor(max_workers=jobs) as pool:
            futures = {
                pool.submit(compile_unit, cc, flags, source, out_dir, i): source
                for i, source in enumerate(args.sources)
            }
            for future in futures:
                results[rel(futures[future])] = future.result()
    elapsed = time.time() - t0

    failed = {name: detail for name, (ok, detail) in sorted(results.items()) if not ok}
    regressions = sorted(name for name in failed if name not in baseline)
    stale = sorted(name for name in baseline if name not in failed and name in results)
    total = len(results)
    passed = total - len(failed)

    print("selfhost: %d/%d translation units compile with %s (%.1f s)"
          % (passed, total, os.path.basename(cc), elapsed))
    for name, detail in failed.items():
        marker = "known" if name in baseline else "NEW"
        print("  [%s] %s: %s" % (marker, name, detail))
    if stale:
        print("selfhost: %d baseline entries compile now, drop them from %s:"
              % (len(stale), os.path.relpath(baseline_path, ROOT)))
        for name in stale:
            print("  %s" % name)

    if args.update:
        write_baseline(baseline_path, failed)
        print("selfhost: wrote %s (%d entries)"
              % (os.path.relpath(baseline_path, ROOT), len(failed)))
        return 0

    if regressions:
        print("selfhost: FAIL: %d unit(s) do not compile and are not in %s"
              % (len(regressions), os.path.relpath(baseline_path, ROOT)))
        return 1

    if failed:
        print("selfhost: %d unit(s) still in the baseline, so the link-and-run phase that "
              "builds the self-hosted compiler is skipped" % len(failed))
        return 0
    if args.no_smoke or "src/main.c" not in results:
        return 0

    # Every unit compiles: prove the linked result is a working compiler by
    # having it build a program and comparing against the native compiler.
    status, expected, err = run_native_smoke(cc, args.smoke)
    if status != 0:
        print("selfhost: native smoke failed, nothing to compare against: %s" % first_error(err))
        return 1
    status, actual, err = run_selfhosted_smoke(cc, flags, args.sources, args.smoke)
    if status != 0:
        print("selfhost: FAIL: the self-hosted compiler did not build %s: %s"
              % (args.smoke, first_error(err)))
        return 1
    if actual != expected:
        print("selfhost: FAIL: the self-hosted compiler produced different output for %s"
              % args.smoke)
        print("--- native ---")
        print(expected)
        print("--- self-hosted ---")
        print(actual)
        return 1
    print("selfhost: the self-hosted compiler built and ran %s, output matches the native build"
          % args.smoke)
    return 0


if __name__ == "__main__":
    sys.exit(main())
