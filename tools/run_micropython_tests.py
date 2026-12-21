#!/usr/bin/env python3
"""Report-only differential conformance runner against upstream MicroPython tests.

Compares stdout of standalone tests from `micropython/tests/{basics,float}`
between CPython 3 and CFabric's direct-IR Python frontend. Never vendors the
MicroPython repo — pass --mp-root or let it fetch a shallow sparse checkout
into a temporary directory.
"""
import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
CF = os.path.join(REPO, "cfabric")
MP_URL = "https://github.com/micropython/micropython.git"
DEFAULT_SUBDIRS = ("tests/basics", "tests/float")


def fetch_micropython_tests(dest):
    subprocess.check_call(
        ["git", "clone", "--depth", "1", "--filter=blob:none", "--sparse", MP_URL, dest],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    subprocess.check_call(
        ["git", "-C", dest, "sparse-checkout", "set", *DEFAULT_SUBDIRS],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )


def collect_tests(mp_root, subdirs, limit):
    files = []
    for sd in subdirs:
        d = os.path.join(mp_root, sd)
        if not os.path.isdir(d):
            continue
        for fn in sorted(os.listdir(d)):
            if not fn.endswith(".py"):
                continue
            if fn.endswith(".exp.py") or fn.startswith("_"):
                continue
            files.append(os.path.join(d, fn))
    if limit > 0:
        files = files[:limit]
    return files


def run_one(path, extra_flags, timeout):
    try:
        ref = subprocess.run(
            [sys.executable, path],
            capture_output=True, text=True, timeout=timeout,
        )
    except subprocess.TimeoutExpired:
        return "skip", "cpython_timeout"
    if ref.returncode != 0:
        return "skip", "cpython_err"

    try:
        got = subprocess.run(
            [CF, *extra_flags, path],
            capture_output=True, text=True, timeout=timeout,
        )
    except subprocess.TimeoutExpired:
        return "timeout", "cf_timeout"
    if got.returncode != 0:
        msg = (got.stderr.strip().splitlines() or ["error"])[-1][:160]
        return "compile_err", msg
    if got.stdout == ref.stdout:
        return "pass", ""
    return "fail", f"stdout mismatch (got {len(got.stdout)}B vs ref {len(ref.stdout)}B)"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--mp-root", default="", help="Path to existing MicroPython checkout")
    ap.add_argument("--limit", type=int, default=0, help="Max tests to run (0 = all)")
    ap.add_argument("--timeout", type=float, default=5.0)
    ap.add_argument("--lang", default="", help="Extra --lang=<name> flag (e.g. micropython)")
    ap.add_argument("--report", default="", help="Optional JSONL output path")
    ap.add_argument("--report-only", action="store_true", help="Always exit 0")
    args = ap.parse_args()

    extra_flags = [f"--lang={args.lang}"] if args.lang else []
    tmp = None
    mp_root = args.mp_root
    try:
        if not mp_root:
            tmp = tempfile.mkdtemp(prefix="cf_mpy_")
            print(f"Fetching sparse checkout of {MP_URL} ...")
            fetch_micropython_tests(tmp)
            mp_root = tmp

        tests = collect_tests(mp_root, DEFAULT_SUBDIRS, args.limit)
        counts = {"pass": 0, "fail": 0, "compile_err": 0, "timeout": 0, "skip": 0}
        rows = []
        for p in tests:
            rel = os.path.relpath(p, mp_root)
            status, detail = run_one(p, extra_flags, args.timeout)
            counts[status] += 1
            rows.append({"test": rel, "status": status, "detail": detail})

        if args.report:
            with open(args.report, "w", encoding="utf-8") as f:
                for row in rows:
                    f.write(json.dumps(row) + "\n")

        run_total = counts["pass"] + counts["fail"] + counts["compile_err"] + counts["timeout"]
        pct = (100.0 * counts["pass"] / run_total) if run_total else 0.0
        print(
            f"MicroPython compat: {counts['pass']}/{run_total} ({pct:.1f}%) passed "
            f"| fail={counts['fail']} compile_err={counts['compile_err']} "
            f"timeout={counts['timeout']} skip={counts['skip']}"
        )
        if not args.report_only and (counts["fail"] or counts["compile_err"] or counts["timeout"]):
            return 1
        return 0
    finally:
        if tmp:
            shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
