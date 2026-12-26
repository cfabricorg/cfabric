#!/usr/bin/env python3
"""Run the lccc rust-spec-conformance suite through cfpkg/cfabric.

The suite (https://github.com/lccc-project/rust-spec-conformance) is a
directory tree of standalone Rust files carrying ``//@`` metadata:

    //@ run-pass | run-fail | compile-only | compile-fail
    //@ skip
    //@ edition: 2021
    //@ reference: ...

We drive it with cfpkg: every suite file becomes a ``[[bin]]`` target in a
generated ``cfabric.toml`` at the checkout root. Run tests go through
``cfpkg test`` (which executes each ``#[test]`` in its own process and
understands ``#[should_panic]``); compile-only and compile-fail go through
``cfpkg check``.

Usage:
    python3 tests/frontends/rust/run_spec.py             # fetch if needed, run
    python3 tests/frontends/rust/run_spec.py --fetch-only
    python3 tests/frontends/rust/run_spec.py --filter layout --verbose
"""

import argparse
import os
import re
import subprocess
import sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
DEFAULT_SUITE = os.path.join(ROOT, "build", "rust-spec-conformance")
DEFAULT_CFPKG = os.path.join(ROOT, "cfpkg")
DEFAULT_CFABRIC = os.path.join(ROOT, "cfabric")

REPO = "https://github.com/lccc-project/rust-spec-conformance"
# Pinned so progress numbers stay comparable between runs.
PIN = "b7179cb5bcb02d8aab1b5fffa08c173871f6ecb7"

MODES = ("run-pass", "run-fail", "compile-only", "compile-fail")


def log(msg):
    print(msg, flush=True)


def fetch_suite(suite):
    """Clone/check out the pinned suite revision. Idempotent."""
    if not os.path.isdir(os.path.join(suite, ".git")):
        os.makedirs(os.path.dirname(suite), exist_ok=True)
        log(f"fetching {REPO} -> {suite}")
        subprocess.run(["git", "clone", REPO, suite], check=True)
    head = subprocess.run(
        ["git", "-C", suite, "rev-parse", "HEAD"],
        capture_output=True, text=True, check=True,
    ).stdout.strip()
    if head != PIN:
        log(f"checking out rust-spec-conformance {PIN}")
        subprocess.run(["git", "-C", suite, "checkout", "-q", PIN], check=True)


def parse_metadata(path):
    """Return (mode, skip) following the suite's header rules."""
    with open(path, "rb") as f:
        # The suite contains a deliberately invalid-UTF-8 test.
        text = f.read().decode("utf-8", "replace")
    mode = None
    skip = False
    for line in text.splitlines():
        # Hashbang lines (and, deliberately, leading inner attributes) are
        # ignored by the official runner while scanning metadata.
        if line.startswith("#!"):
            continue
        stripped = line.strip()
        if not stripped:
            continue
        if not stripped.startswith("//"):
            break
        comment = stripped[2:]
        if comment.startswith("!@"):
            continue  # disabled directive
        comment = comment.lstrip()
        if not comment.startswith("@"):
            continue
        directive = comment[1:].strip()
        key_match = re.match(r"[\w-]+", directive)
        key = key_match.group(0) if key_match else ""
        if key == "skip":
            skip = True
        elif key in MODES:
            mode = key
        # reference / edition / anything else: not relevant for pass-fail.
    return (mode or "compile-only"), skip


def bin_name(rel_path):
    stem = rel_path[:-3] if rel_path.endswith(".rs") else rel_path
    return re.sub(r"[^A-Za-z0-9_]", "_", stem)


def discover(suite):
    cases = []
    for dirpath, _dirnames, filenames in os.walk(os.path.join(suite, "suite")):
        for filename in sorted(filenames):
            if not filename.endswith(".rs"):
                continue
            path = os.path.join(dirpath, filename)
            rel = os.path.relpath(path, suite)
            mode, skip = parse_metadata(path)
            with open(path, "rb") as f:
                source = f.read().decode("utf-8", "replace")
            cases.append({
                "path": path,
                "rel": rel,
                "bin": bin_name(rel),
                "mode": mode,
                "skip": skip,
                "source": source,
            })
    cases.sort(key=lambda c: c["rel"])
    names = {}
    for case in cases:
        assert case["bin"] not in names, (
            f"duplicate bin name {case['bin']} for {case['rel']} and {names[case['bin']]}")
        names[case["bin"]] = case["rel"]
    return cases


def write_manifest(suite, cases):
    lines = [
        "[package]",
        'name = "rust-spec-conformance"',
        'version = "0.1.0"',
        'language = "rust"',
        'kind = "bin"',
        "",
    ]
    for case in cases:
        lines += [
            "[[bin]]",
            f'name = "{case["bin"]}"',
            f'path = "{case["rel"]}"',
            "",
        ]
    with open(os.path.join(suite, "cfabric.toml"), "w") as f:
        f.write("\n".join(lines))


def expects_tests(source):
    if "#[test]" in source or "#[test(" in source:
        return True
    return re.search(r"cfg_attr\([^)]*\btest\b", source) is not None


TEST_RESULT_RE = re.compile(r"test result: \w+\. (\d+) passed; (\d+) failed")


def run_case(case, suite, cfpkg, cfabric):
    """Return (ok, reason)."""
    mode = case["mode"]
    cmd = [cfpkg, "test" if mode.startswith("run") else "check",
           "--bin", case["bin"], "--cfabric", cfabric]
    # The suite contains a deliberately invalid-UTF-8 file, and the compiler
    # echoes source context, so never let decoding abort the run.
    res = subprocess.run(cmd, cwd=suite, capture_output=True, text=True,
                         errors="replace")
    out = (res.stdout or "") + (res.stderr or "")
    match = TEST_RESULT_RE.search(out)
    passed = int(match.group(1)) if match else 0
    failed = int(match.group(2)) if match else 0
    compiled = match is not None or "running " in out

    if mode == "run-pass":
        if res.returncode != 0:
            reason = "test failure" if compiled else "compile error"
            return False, reason
        if expects_tests(case["source"]) and passed + failed == 0:
            return False, "no tests executed"
        return True, ""
    if mode == "run-fail":
        if not compiled:
            return False, "compile error"
        if res.returncode == 0:
            return False, "unexpected success"
        return True, ""
    if mode == "compile-only":
        return (res.returncode == 0), ("" if res.returncode == 0 else "compile error")
    if mode == "compile-fail":
        return (res.returncode != 0), ("" if res.returncode != 0 else "unexpected success")
    raise AssertionError(mode)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--suite", default=DEFAULT_SUITE)
    parser.add_argument("--cfpkg", default=DEFAULT_CFPKG)
    parser.add_argument("--cfabric", default=DEFAULT_CFABRIC)
    parser.add_argument("--fetch-only", action="store_true")
    parser.add_argument("--no-fetch", action="store_true",
                        help="do not clone/checkout the suite")
    parser.add_argument("--filter", default=None,
                        help="only run suite files whose relative path contains this")
    parser.add_argument("--verbose", "-v", action="store_true")
    args = parser.parse_args(argv)

    suite = os.path.abspath(args.suite)
    if not args.no_fetch:
        fetch_suite(suite)
    if args.fetch_only:
        return 0
    if not os.path.isdir(os.path.join(suite, "suite")):
        parser.error(f"{suite} does not look like the conformance suite; "
                     "run without --no-fetch first")

    cfpkg = os.path.abspath(args.cfpkg)
    cfabric = os.path.abspath(args.cfabric)
    for tool in (cfpkg, cfabric):
        if not os.access(tool, os.X_OK):
            parser.error(f"{tool} is missing or not executable (build it first)")

    cases = discover(suite)
    write_manifest(suite, cases)

    head = subprocess.run(["git", "-C", suite, "rev-parse", "--short=7", "HEAD"],
                          capture_output=True, text=True).stdout.strip()
    log(f"rust-spec-conformance @ {head} ({len(cases)} files)")

    totals = {mode: [0, 0] for mode in MODES}
    skipped = 0
    failures = []
    for case in cases:
        if args.filter and args.filter not in case["rel"]:
            continue
        if case["skip"]:
            skipped += 1
            continue
        ok, reason = run_case(case, suite, cfpkg, cfabric)
        totals[case["mode"]][1] += 1
        if ok:
            totals[case["mode"]][0] += 1
        else:
            failures.append((case["mode"], case["rel"], reason))
        if args.verbose or not ok:
            status = "ok" if ok else f"FAIL ({reason})"
            log(f"  {case['mode']:<12} {case['rel']}: {status}")

    log("")
    passed_total = total_total = 0
    for mode in MODES:
        passed, total = totals[mode]
        passed_total += passed
        total_total += total
        log(f"{mode:<12} {passed:>3}/{total}")
    log(f"{'total':<12} {passed_total:>3}/{total_total}   ({skipped} skipped)")
    if failures:
        log("")
        log(f"{len(failures)} failing:")
        for mode, rel, reason in failures:
            log(f"  [{mode}] {rel}: {reason}")
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
