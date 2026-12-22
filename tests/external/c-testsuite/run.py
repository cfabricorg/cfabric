#!/usr/bin/env python3
"""Run the external c-testsuite single-exec suite against CFabric."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys

SUITE_URL = "https://github.com/c-testsuite/c-testsuite.git"


def default_root() -> Path:
    return Path(__file__).resolve().parents[3]


def write_runner(suite_dir: Path, cfabric: Path) -> Path:
    runner = suite_dir / "runners" / "single-exec" / "cfabric"
    runner.parent.mkdir(parents=True, exist_ok=True)
    script = f"""#!/bin/sh
set -u
t="$1"
tmp=$(mktemp -d "${{TMPDIR:-/tmp}}/cfabric-ctest.XXXXXX") || exit 1
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

if ! {shlex.quote(str(cfabric))} -o "$tmp/a.out" "$t" >"$tmp/compile" 2>&1; then
    cat "$tmp/compile" >&2
    exit 1
fi
if ! "$tmp/a.out" >"$tmp/out" 2>&1; then
    cat "$tmp/out"
    exit 1
fi
diff -u "$t.expected" "$tmp/out"
"""
    runner.write_text(script)
    runner.chmod(0o755)
    return runner


def ensure_suite(suite_dir: Path, refresh: bool) -> None:
    if suite_dir.exists():
        if refresh:
            print(f"Refreshing c-testsuite in {suite_dir}...", file=sys.stderr)
            subprocess.run(
                ["git", "-C", str(suite_dir), "fetch", "--depth", "1", "origin"],
                check=True,
            )
            subprocess.run(
                ["git", "-C", str(suite_dir), "reset", "--hard", "FETCH_HEAD"],
                check=True,
            )
        return
    print(f"Cloning {SUITE_URL} into {suite_dir}...", file=sys.stderr)
    suite_dir.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(
        ["git", "clone", "--depth", "1", SUITE_URL, str(suite_dir)],
        check=True,
    )


def main() -> int:
    root = default_root()
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--cfabric",
        type=Path,
        default=root / "cfabric",
        help="path to the cfabric binary (default: repository cfabric)",
    )
    parser.add_argument(
        "--suite-dir",
        type=Path,
        default=Path(os.environ.get("CF_CTESTSUITE_DIR", root / "build" / "c-testsuite")),
        help="c-testsuite checkout (default: build/c-testsuite or CF_CTESTSUITE_DIR)",
    )
    parser.add_argument(
        "--refresh",
        action="store_true",
        help="fetch and reset an existing c-testsuite checkout before running",
    )
    args = parser.parse_args()

    cfabric = args.cfabric.resolve()
    suite_dir = args.suite_dir.resolve()
    if not cfabric.is_file():
        print(
            f"cfabric binary not found at {cfabric}; run `make` first",
            file=sys.stderr,
        )
        return 1
    if not shutil.which("git"):
        print("git is required to clone c-testsuite", file=sys.stderr)
        return 1

    try:
        ensure_suite(suite_dir, args.refresh)
    except subprocess.CalledProcessError as exc:
        print(f"failed to prepare c-testsuite: {exc}", file=sys.stderr)
        return 1

    runner = write_runner(suite_dir, cfabric)
    if not runner.exists():
        print(f"failed to create runner {runner}", file=sys.stderr)
        return 1

    single_exec = suite_dir / "single-exec"
    if not single_exec.is_file():
        print(f"{single_exec} not found in c-testsuite checkout", file=sys.stderr)
        return 1

    print(f"Running c-testsuite single-exec with {cfabric}", file=sys.stderr)
    proc = subprocess.Popen(
        [str(single_exec), "cfabric"],
        cwd=suite_dir,
        stdout=subprocess.PIPE,
        text=True,
        bufsize=1,
    )
    passed = 0
    failed = 0
    assert proc.stdout is not None
    for line in proc.stdout:
        sys.stdout.write(line)
        sys.stdout.flush()
        if line.startswith("not ok "):
            failed += 1
        elif line.startswith("ok "):
            passed += 1
    rc = proc.wait()
    if rc != 0:
        return rc
    print(f"c-testsuite single-exec: {passed} passed, {failed} failed", file=sys.stderr)
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
