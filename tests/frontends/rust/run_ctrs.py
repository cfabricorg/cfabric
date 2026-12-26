#!/usr/bin/env python3
"""Run the brson/ctrs conformance corpus through cfpkg/cfabric.

The corpus (https://github.com/brson/ctrs, "Conformance Tests for Rust")
is a tree of standalone Rust files from the 1.1-1.4 era:

    test/<version>/<group>/<name>.rs

Its own runner (run.py, Python 2) compiles each file as a binary, runs it
and requires exit status 0.  Two line markers change that:

    // ctrs-test-only   compile with --test (we use ``cfpkg test``)
    // ctrs-broken      skip the file entirely

We drive it with cfpkg: every selected file becomes a ``[[bin]]`` target
in a generated ``cfabric.toml`` at the checkout root.  The corpus is much
larger and older than rust-spec-conformance, so runs are meant to be
subset by group and capped; the JSON report is what makes progress
comparable between runs.

Usage:
    python3 tests/frontends/rust/run_ctrs.py --fetch-only
    python3 tests/frontends/rust/run_ctrs.py --version 1.1.0 --group run-pass --limit 200
    python3 tests/frontends/rust/run_ctrs.py --group run-pass --name iterator -v
    python3 tests/frontends/rust/run_ctrs.py --version 1.1.0 --group run-pass \
        --limit 500 --sample 50 --always-file tests/frontends/rust/ctrs_always.txt
"""

import argparse
import concurrent.futures
import hashlib
import json
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile
import threading

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
DEFAULT_SUITE = os.path.join(ROOT, "build", "ctrs-conformance")
DEFAULT_CFPKG = os.path.join(ROOT, "cfpkg")
DEFAULT_CFABRIC = os.path.join(ROOT, "cfabric")
DEFAULT_REPORT = os.path.join(ROOT, "build", "ctrs-report.json")

REPO = "https://github.com/brson/ctrs"
# Pinned so progress numbers stay comparable between runs.
PIN = "cd0a46bf647f439067f45238f59a445181c8cb6d"

DEFAULT_TIMEOUT = 20


def log(msg):
    print(msg, flush=True)


def fetch_suite(suite):
    """Clone/check out the pinned corpus revision. Idempotent."""
    if not os.path.isdir(os.path.join(suite, ".git")):
        os.makedirs(os.path.dirname(suite), exist_ok=True)
        log(f"fetching {REPO} -> {suite}")
        subprocess.run(["git", "clone", REPO, suite], check=True)
    head = subprocess.run(
        ["git", "-C", suite, "rev-parse", "HEAD"],
        capture_output=True, text=True, check=True,
    ).stdout.strip()
    if head != PIN:
        log(f"checking out ctrs {PIN}")
        subprocess.run(["git", "-C", suite, "checkout", "-q", PIN], check=True)


def bin_name(version, group, name):
    """A short, unique, identifier-safe target name.

    cfpkg caps target names at 64 characters, and several ctrs file names are
    longer than that on their own, so keep a readable prefix and append a
    hash of the full test path.
    """
    stem = re.sub(r"[^A-Za-z0-9_]", "_", name)[:40]
    digest = hashlib.sha1(f"{version}/{group}/{name}".encode()).hexdigest()[:8]
    return f"ctrs_{stem}_{digest}"


def discover(suite):
    cases = []
    test_root = os.path.join(suite, "test")
    for version in sorted(os.listdir(test_root)):
        version_dir = os.path.join(test_root, version)
        if not os.path.isdir(version_dir):
            continue
        for group in sorted(os.listdir(version_dir)):
            group_dir = os.path.join(version_dir, group)
            if not os.path.isdir(group_dir):
                continue
            for filename in sorted(os.listdir(group_dir)):
                if not filename.endswith(".rs"):
                    continue
                path = os.path.join(group_dir, filename)
                with open(path, "rb") as f:
                    source = f.read().decode("utf-8", "replace")
                cases.append({
                    "path": path,
                    "rel": os.path.relpath(path, suite),
                    "version": version,
                    "group": group,
                    "name": filename,
                    "bin": bin_name(version, group, filename[:-3]),
                    "mode": "test" if "// ctrs-test-only" in source else "run",
                    "skip": "// ctrs-broken" in source,
                })
    cases.sort(key=lambda c: (c["version"], c["group"], c["name"]))
    names = {}
    for case in cases:
        assert case["bin"] not in names, (
            f"duplicate bin name {case['bin']} for {case['rel']} and {names[case['bin']]}")
        names[case["bin"]] = case["rel"]
    return cases


def write_manifest(suite, cases):
    """Write cfabric.toml at the corpus root.

    ``build = false`` matters: the corpus ships its own ``build.rs`` (for its
    runtime crate), and cfpkg would otherwise try to compile it for us.
    """
    lines = [
        "[package]",
        'name = "ctrs-conformance"',
        'version = "0.1.0"',
        'language = "rust"',
        'kind = "bin"',
        'build = false',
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


PATH_PREFIX_RE = re.compile(r"^cfabric: .*?:\d+(?::\d+)?: ")
QUOTED_RE = re.compile(r"'[^']*'")
NUMBER_RE = re.compile(r"\b\d+\b")


PROGRESS_RE = re.compile(r"^(Compiling|Fresh|Finished|Running|Blocking) ")


def diagnostic(output, code):
    """The first diagnostic line, or the last meaningful line."""
    lines = [line.strip() for line in output.splitlines() if line.strip()]
    lines = [line for line in lines if not PROGRESS_RE.match(line)]
    for line in lines:
        if PATH_PREFIX_RE.match(line):
            return PATH_PREFIX_RE.sub("", line)
        if re.search(r"\berror\b", line, re.I):
            return line
        if "panicked at" in line:
            return line
    for line in reversed(lines):
        # Skip the caret/underline rows of a multi-line diagnostic.
        if not re.fullmatch(r"[\^|~\-=+ ]+", line):
            return line
    return f"exit {code}"


def signature(reason):
    """Normalize a diagnostic so equal causes group together."""
    text = QUOTED_RE.sub(lambda m: m.group(0)[:24], reason)
    text = NUMBER_RE.sub("N", text)
    return text[:160]


def run_case(case, suite, cfpkg, cfabric, timeout):
    """Return (ok, reason)."""
    cmd = [cfpkg, case["mode"], "--bin", case["bin"], "--cfabric", cfabric]
    try:
        res = subprocess.run(cmd, cwd=suite, capture_output=True, text=True,
                             errors="replace", timeout=timeout)
    except subprocess.TimeoutExpired:
        return False, f"timeout after {timeout}s"
    if res.returncode == 0:
        return True, ""
    return False, diagnostic((res.stdout or "") + (res.stderr or ""),
                             res.returncode)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--suite", default=DEFAULT_SUITE)
    parser.add_argument("--cfpkg", default=DEFAULT_CFPKG)
    parser.add_argument("--cfabric", default=DEFAULT_CFABRIC)
    parser.add_argument("--report", default=DEFAULT_REPORT,
                        help="JSON report path (default: build/ctrs-report.json)")
    parser.add_argument("--fetch-only", action="store_true")
    parser.add_argument("--no-fetch", action="store_true",
                        help="do not clone/checkout the corpus")
    parser.add_argument("--version", action="append", default=None,
                        help="only this corpus version, e.g. 1.1.0 (repeatable)")
    parser.add_argument("--group", action="append", default=None,
                        help="only this group, e.g. run-pass (repeatable)")
    parser.add_argument("--name", default=None,
                        help="only files whose name contains this")
    parser.add_argument("--limit", type=int, default=None,
                        help="run at most N selected files")
    parser.add_argument("--sample", type=int, default=0,
                        help="run this many files chosen at random from the "
                             "selected pool (plus --always matches); "
                             "0 runs the whole pool")
    parser.add_argument("--seed", type=int, default=None,
                        help="seed for --sample (default: random, recorded "
                             "in the report)")
    parser.add_argument("--always-file", default=None,
                        help="file with filenames (one per line, # comments) "
                             "that are always run when selected")
    parser.add_argument("--always", action="append", default=None,
                        help="filename pattern always run when selected "
                             "(repeatable)")
    parser.add_argument("--timeout", type=int, default=DEFAULT_TIMEOUT,
                        help=f"per-file timeout in seconds (default: {DEFAULT_TIMEOUT})")
    parser.add_argument("--jobs", type=int, default=1,
                        help="run this many files in parallel (default: 1); "
                             "parallel workers use isolated suite copies "
                             "so cfpkg builds do not race a shared target dir")
    parser.add_argument("--min-pass", type=int, default=0,
                        help="exit nonzero if fewer than N files pass")
    parser.add_argument("--list", action="store_true",
                        help="list the selected files and exit")
    parser.add_argument("--verbose", "-v", action="store_true")
    args = parser.parse_args(argv)

    suite = os.path.abspath(args.suite)
    if not args.no_fetch:
        fetch_suite(suite)
    if args.fetch_only:
        return 0
    if not os.path.isdir(os.path.join(suite, "test")):
        parser.error(f"{suite} does not look like the ctrs corpus; "
                     "run without --no-fetch first")

    cfpkg = os.path.abspath(args.cfpkg)
    cfabric = os.path.abspath(args.cfabric)
    for tool in (cfpkg, cfabric):
        if not os.access(tool, os.X_OK):
            parser.error(f"{tool} is missing or not executable (build it first)")

    cases = discover(suite)
    selected = []
    skipped = 0
    for case in cases:
        if args.version and case["version"] not in args.version:
            continue
        if args.group and case["group"] not in args.group:
            continue
        if args.name and args.name not in case["name"]:
            continue
        if case["skip"]:
            skipped += 1
            continue
        selected.append(case)
    if args.limit is not None:
        selected = selected[:args.limit]

    pool_size = len(selected)
    sample_seed = None
    always_count = 0
    if args.sample:
        if args.sample < 0:
            parser.error("--sample must be >= 0")
        always_names = set()
        if args.always:
            always_names.update(args.always)
        if args.always_file:
            always_path = os.path.abspath(args.always_file)
            if not os.path.isfile(always_path):
                parser.error(f"--always-file {always_path} not found")
            with open(always_path) as f:
                for line in f:
                    line = line.strip()
                    if line and not line.startswith("#"):
                        always_names.add(line)
        def is_always(case):
            return (case["name"] in always_names or
                    case["rel"] in always_names or
                    case["name"][:-3] in always_names)
        always_cases = [c for c in selected if is_always(c)]
        rest = [c for c in selected if not is_always(c)]
        always_count = len(always_cases)
        if len(rest) > args.sample:
            sample_seed = args.seed
            if sample_seed is None:
                sample_seed = random.SystemRandom().randrange(2 ** 31)
            chosen = random.Random(sample_seed).sample(rest, args.sample)
            keep_ids = {id(c) for c in always_cases}
            keep_ids.update(id(c) for c in chosen)
            selected = [c for c in selected if id(c) in keep_ids]
        log(f"sample: {len(selected)} of {pool_size} selected "
            f"({always_count} always + {len(selected) - always_count} "
            f"random, seed={sample_seed})")

    if args.list:
        for case in selected:
            log(case["rel"])
        return 0
    if not selected:
        parser.error("no files selected")

    write_manifest(suite, selected)

    head = subprocess.run(["git", "-C", suite, "rev-parse", "--short=7", "HEAD"],
                          capture_output=True, text=True).stdout.strip()
    log(f"ctrs @ {head} ({len(selected)} files selected, {skipped} broken skipped)")

    if args.jobs < 1:
        parser.error("--jobs must be >= 1")

    results = [None] * len(selected)
    passed = 0

    # Parallel workers each get an isolated suite copy (cfpkg writes
    # shared target/cfg state; concurrent builds in one tree race).
    worker_local = threading.local()
    worker_dirs = []

    def worker_suite():
        if args.jobs == 1:
            return suite
        existing = getattr(worker_local, "suite", None)
        if existing is None:
            tmp = tempfile.mkdtemp(prefix="ctrs-worker-")
            copy = os.path.join(tmp, "suite")
            shutil.copytree(
                suite, copy,
                ignore=shutil.ignore_patterns(".git", "target", "cfabric.toml"))
            write_manifest(copy, selected)
            worker_local.suite = copy
            worker_dirs.append(tmp)
            existing = copy
        return existing

    def run_indexed(index_case):
        index, case = index_case
        ok, reason = run_case(case, worker_suite(), cfpkg, cfabric,
                              args.timeout)
        return index, case, ok, reason

    try:
        if args.jobs == 1:
            outcomes = [run_indexed(ic) for ic in enumerate(selected)]
            for index, case, ok, reason in outcomes:
                results[index] = {
                    "version": case["version"],
                    "group": case["group"],
                    "name": case["name"],
                    "bin": case["bin"],
                    "mode": case["mode"],
                    "ok": ok,
                    "reason": reason,
                    "signature": signature(reason) if reason else "",
                }
                if ok:
                    passed += 1
                else:
                    log(f"  FAIL {case['version']}/{case['group']}/{case['name']}: {reason}")
                if args.verbose:
                    log(f"  [{index + 1}/{len(selected)}] {case['rel']}: {'ok' if ok else 'FAIL'}")
                elif (index + 1) % 50 == 0:
                    log(f"  ... {index + 1}/{len(selected)} ({passed} passed)")
        else:
            with concurrent.futures.ThreadPoolExecutor(
                    max_workers=args.jobs) as pool:
                futures = {pool.submit(run_indexed, ic): ic[0]
                           for ic in enumerate(selected)}
                done = 0
                for fut in concurrent.futures.as_completed(futures):
                    index, case, ok, reason = fut.result()
                    results[index] = {
                        "version": case["version"],
                        "group": case["group"],
                        "name": case["name"],
                        "bin": case["bin"],
                        "mode": case["mode"],
                        "ok": ok,
                        "reason": reason,
                        "signature": signature(reason) if reason else "",
                    }
                    done += 1
                    if ok:
                        passed += 1
                    else:
                        log(f"  FAIL {case['version']}/{case['group']}/{case['name']}: {reason}")
                    if args.verbose:
                        log(f"  [{done}/{len(selected)}] {case['rel']}: {'ok' if ok else 'FAIL'}")
                    elif done % 50 == 0:
                        log(f"  ... {done}/{len(selected)} ({passed} passed)")
    finally:
        for tmp in worker_dirs:
            shutil.rmtree(tmp, ignore_errors=True)

    groups = {}
    for result in results:
        key = f"{result['version']}/{result['group']}"
        stats = groups.setdefault(key, [0, 0])
        stats[1] += 1
        if result["ok"]:
            stats[0] += 1

    log("")
    for key in sorted(groups):
        passed_g, total_g = groups[key]
        log(f"{key:<24} {passed_g:>4}/{total_g}")

    failures = [r for r in results if not r["ok"]]
    repeats = {}
    for result in failures:
        repeats[result["signature"]] = repeats.get(result["signature"], 0) + 1
    if repeats:
        log("")
        log(f"top causes ({len(failures)} failing):")
        for sig, count in sorted(repeats.items(), key=lambda kv: -kv[1])[:15]:
            log(f"  {count:>4}x {sig}")

    report = {
        "suite": "brson/ctrs",
        "pin": PIN,
        "head": head,
        "timeout": args.timeout,
        "selected": len(selected),
        "pool": pool_size,
        "sample_requested": args.sample,
        "sample_seed": sample_seed,
        "always": always_count,
        "jobs": args.jobs,
        "passed": passed,
        "skipped_broken": skipped,
        "results": results,
    }
    report_path = os.path.abspath(args.report)
    os.makedirs(os.path.dirname(report_path), exist_ok=True)
    with open(report_path, "w") as f:
        json.dump(report, f, indent=1)
        f.write("\n")
    log(f"report: {report_path}")

    if passed < args.min_pass:
        log(f"FAILED: {passed} passed, need at least {args.min_pass}")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
