#!/usr/bin/env python3
"""Run the external Fujitsu compiler test suite (C, non-OpenMP) against CFabric."""

from __future__ import annotations

import argparse
import concurrent.futures
import glob
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

SUITE_URL = "https://github.com/fujitsu/compiler-test-suite.git"


def default_root() -> Path:
    return Path(__file__).resolve().parents[3]


def parse_reference(path: Path):
    text = path.read_bytes()
    if b"\0" in text:
        return None
    text = text.decode("utf-8", "replace")
    match = re.search(r"(?:^|\n)exit[ \t]+(\d+)\s*$", text)
    if not match:
        return None
    out = text[: match.start()]
    if out.endswith("\n"):
        out = out[:-1]
    return out, int(match.group(1))


def openmp_names(cmake: Path) -> set[str] | bool:
    """Names listed in set(openmp_tests ...), or True for ALL."""
    try:
        text = cmake.read_text(errors="ignore")
    except OSError:
        return set()
    match = re.search(r"set\s*\(\s*openmp_tests\s+(.*?)\)", text, re.S)
    if not match:
        return set()
    words = match.group(1).split()
    if "ALL" in words:
        return True
    return set(words)


def is_openmp_only(cmake: Path) -> bool:
    try:
        text = cmake.read_text(errors="ignore")
    except OSError:
        return False
    # Leaf tests guarded by if(NOT ..._OPENMP) are OpenMP-only targets.
    return bool(re.search(r"if\s*\(\s*NOT\s+TEST_SUITE_FUJITSU_ENABLE_\$\{llvm_test_lang\}_OPENMP", text))


def has_complex(paths) -> bool:
    for path in paths:
        try:
            text = path.read_text(errors="ignore")
        except OSError:
            continue
        if "_Complex" in text or "__complex__" in text:
            return True
    return False


def build_jobs(suite: Path, include_complex: bool):
    jobs = []
    skipped_openmp = 0
    skipped_complex = 0
    seen_dirs = set()
    c_root = suite / "C"
    if not c_root.is_dir():
        raise SystemExit(f"{c_root} is not a c-testsuite C source tree")
    for cmake_str in sorted(glob.glob(str(c_root / "**" / "CMakeLists.txt"), recursive=True)):
        cmake = Path(cmake_str)
        directory = cmake.parent
        if is_openmp_only(cmake):
            continue
        om = openmp_names(cmake)
        all_openmp = om is True
        openmp_set = set() if all_openmp else (om or set())

        refs = sorted(directory.glob("*.reference_output"))
        srcs = sorted(directory.glob("*.c"))
        if not refs or not srcs:
            continue
        ref_by_stem = {}
        paired = set()
        for ref in refs:
            stem = ref.name[: -len(".reference_output")]
            ref_by_stem[stem] = ref
            src = directory / (stem + ".c")
            if src in srcs:
                paired.add(src)
        for src in srcs:
            if src not in paired:
                continue
            stem = src.name[:-2]
            if all_openmp or stem in openmp_set:
                skipped_openmp += 1
                continue
            if not include_complex and has_complex([src]):
                skipped_complex += 1
                continue
            jobs.append(("single", str(src.relative_to(suite)), [src], ref_by_stem[stem]))
        extra = [src for src in srcs if src not in paired]
        if extra:
            unpaired = [r for r in refs if (directory / (r.name[: -len(".reference_output")] + ".c")) not in paired]
            ref = unpaired[0] if unpaired else refs[0]
            if all_openmp or (len(extra) == 1 and extra[0].name[:-2] in openmp_set):
                skipped_openmp += 1
            elif not include_complex and has_complex(extra):
                skipped_complex += len(extra)
            else:
                jobs.append(("multi", str(directory.relative_to(suite)), extra, ref))
    return jobs, skipped_openmp, skipped_complex


def collect_include_dirs(suite: Path):
    return sorted(Path(p) for p in glob.glob(str(suite / "C" / "**" / "include"), recursive=True) if Path(p).is_dir())


def run_command(cmd, timeout, cwd=None):
    try:
        return subprocess.run(
            cmd,
            capture_output=True,
            text=True,
            errors="replace",
            timeout=timeout,
            cwd=cwd,
        )
    except subprocess.TimeoutExpired:
        return None


def check_job(job, cfabric: Path, include_dirs, run_timeout: int):
    kind, label, srcs, ref = job
    parsed = parse_reference(ref)
    if parsed is None:
        return None
    want, want_exit = parsed
    tmp = tempfile.mkdtemp(prefix="cf-fujitsu-")
    try:
        exe = Path(tmp) / "a.out"
        if kind == "single":
            cmd = [str(cfabric), "-o", str(exe)]
        else:
            cmd = [str(cfabric), "--link", "-o", str(exe)]
        for inc in include_dirs:
            cmd += ["-I", str(inc)]
        cmd += [str(s) for s in srcs]
        result = run_command(cmd, timeout=30)
        if result is None:
            return (label, kind, "compile-timeout", "")
        if result.returncode != 0:
            detail = (result.stderr or result.stdout).strip().splitlines()
            return (label, kind, "compile-error", detail[0][:240] if detail else f"rc={result.returncode}")
        result = run_command([str(exe)], timeout=run_timeout, cwd=tmp)
        if result is None:
            return (label, kind, "run-timeout", "")
        got = result.stdout + result.stderr
        if got.endswith("\n"):
            got = got[:-1]
        if result.returncode != want_exit:
            return (label, kind, "exit-mismatch", f"want {want_exit} got {result.returncode}: {got[:160]}")
        if got != want:
            return (label, kind, "output-mismatch", f"got {got[:160]!r} want {want[:160]!r}")
        return (label, kind, "pass", "")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def main() -> int:
    root = default_root()
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cfabric", type=Path, default=root / "cfabric",
                        help="path to the cfabric binary (default: repository cfabric)")
    parser.add_argument("--suite-dir", type=Path,
                        default=Path(os.environ.get("CF_COMPILER_TEST_SUITE_DIR", root / "build" / "compiler-test-suite")),
                        help="Fujitsu compiler-test-suite checkout")
    parser.add_argument("--refresh", action="store_true",
                        help="fetch and reset an existing checkout before running")
    parser.add_argument("--include-complex", action="store_true",
                        help="also run tests using _Complex (known unsupported)")
    parser.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 1),
                        help="parallel test workers (default: up to 8)")
    parser.add_argument("--run-timeout", type=int, default=8,
                        help="seconds allowed for each test program (default: 8)")
    parser.add_argument("--max-failures", type=int, default=40,
                        help="print at most this many failures (default: 40)")
    args = parser.parse_args()

    cfabric = args.cfabric.resolve()
    suite = args.suite_dir.resolve()
    if not cfabric.is_file():
        print(f"cfabric binary not found at {cfabric}; run `make` first", file=sys.stderr)
        return 1
    if not shutil.which("git"):
        print("git is required to clone compiler-test-suite", file=sys.stderr)
        return 1
    if not suite.exists():
        print(f"Cloning {SUITE_URL} into {suite}...", file=sys.stderr)
        suite.parent.mkdir(parents=True, exist_ok=True)
        if subprocess.run(["git", "clone", "--depth", "1", SUITE_URL, str(suite)]).returncode != 0:
            print("failed to clone compiler-test-suite", file=sys.stderr)
            return 1
    elif args.refresh:
        print(f"Refreshing compiler-test-suite in {suite}...", file=sys.stderr)
        for cmd in (["git", "-C", str(suite), "fetch", "--depth", "1", "origin"],
                    ["git", "-C", str(suite), "reset", "--hard", "FETCH_HEAD"]):
            if subprocess.run(cmd).returncode != 0:
                print("failed to refresh compiler-test-suite", file=sys.stderr)
                return 1

    jobs, skipped_openmp, skipped_complex = build_jobs(suite, args.include_complex)
    include_dirs = collect_include_dirs(suite)
    print(
        f"Running compiler-test-suite C: {len(jobs)} tests "
        f"(skipped {skipped_openmp} OpenMP, {skipped_complex} _Complex)",
        file=sys.stderr,
    )

    results = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        futures = [pool.submit(check_job, job, cfabric, include_dirs, args.run_timeout) for job in jobs]
        for future in concurrent.futures.as_completed(futures):
            result = future.result()
            if result is not None:
                results.append(result)

    counts = {}
    failures = []
    for label, kind, status, detail in results:
        counts[status] = counts.get(status, 0) + 1
        if status != "pass":
            failures.append((label, kind, status, detail))
    passed = counts.get("pass", 0)
    failed = len(failures)
    print(f"compiler-test-suite: {passed}/{len(results)} passed, {failed} failed")
    print(
        f"skipped: {skipped_openmp} OpenMP, {skipped_complex} _Complex"
        + ("" if args.include_complex else " (pass --include-complex to run)")
    )
    if counts:
        print("statuses: " + ", ".join(f"{k}={v}" for k, v in sorted(counts.items())))
    for label, kind, status, detail in sorted(failures)[: max(0, args.max_failures)]:
        line = f"  {status:16} {kind:6} {label}"
        if detail:
            line += f"  {detail}"
        print(line)
    if failed > args.max_failures:
        print(f"  ... {failed - args.max_failures} more failures (use --max-failures 0 for all)")
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
