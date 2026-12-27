#!/usr/bin/env python3
"""Run the external Fujitsu compiler test suite (C++) against CFabric.

The C++ tree mirrors the C one: each test source is paired with a
``<stem>.reference_output`` holding expected combined stdout+stderr and a
final ``exit N`` line. Multi-source directories link all remaining sources
against the directory's unpaired reference output. OpenMP tests (listed in
the suite CMakeLists) and compile-only sources are skipped.

``--census`` walks the tree without compiling and reports per-directory
test counts plus a feature census (class/template/STL/...), which is the
baseline the C++ frontend roadmap is prioritised against.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import glob
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from collections import Counter, defaultdict
from pathlib import Path

SUITE_URL = "https://github.com/fujitsu/compiler-test-suite.git"
CPP_EXTS = (".cpp", ".cc", ".cxx", ".C")
FEATURES = {
    "class": r"\bclass\b",
    "struct": r"\bstruct\b",
    "template": r"\btemplate\s*<",
    "namespace": r"\bnamespace\b",
    "using-namespace": r"\busing\s+namespace\b",
    "virtual": r"\bvirtual\b",
    "inheritance": r"\b(?:class|struct)\s+\w+\s*:\s*(?:public|private|protected)?\s*\w+",
    "operator-overload": r"\boperator\s*(?:<<|>>|\+|-|\*|/|==|!=|<|>|\(\)|\[\])",
    "constructor": r"\b\w+\s*\([^)]*\)\s*(?::[^{;]*\{|;)",
    "reference-param": r"&\s*\w+\s*[,)]",
    "new-delete": r"\b(?:new|delete)\b",
    "exception": r"\b(?:try|catch|throw)\b",
    "iostream": r"#include\s*<iostream",
    "fstream": r"#include\s*<fstream",
    "sstream": r"#include\s*<sstream",
    "vector": r"#include\s*<vector\s*>|\bstd::vector\b|\bvector\s*<",
    "string": r"#include\s*<string\s*>|\bstd::string\b",
    "stl-container": r"#include\s*<(?:map|set|unordered_map|unordered_set|list|deque|queue|stack)\s*>",
    "algorithm": r"#include\s*<algorithm\s*>",
    "std-scope": r"\bstd::",
    "auto": r"\bauto\b",
    "constexpr": r"\bconstexpr\b",
    "lambda": r"\[[^\]]*\]\s*\(",
    "nullptr": r"\bnullptr\b",
    "friend": r"\bfriend\b",
    "typedef-using": r"\b(?:typedef|using)\s+\w+\s*=",
    "printf-family": r"\b(?:printf|fprintf|sprintf|snprintf)\s*\(",
    "c-header": r'#include\s*<c[a-z]+\.h\s*>|#include\s*[<"](?:stdio|stdlib|string|math|ctype|assert)\.h[>"]',
}
FEATURE_RES = {name: re.compile(pat) for name, pat in FEATURES.items()}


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


def cmake_names(cmake: Path, var: str):
    try:
        text = cmake.read_text(errors="ignore")
    except OSError:
        return set()
    match = re.search(rf"set\s*\(\s*{var}\s+(.*?)\)", text, re.S)
    if not match:
        return set()
    return set(match.group(1).split())


def compile_only_sources(cmake: Path) -> set[str]:
    try:
        text = cmake.read_text(errors="ignore")
    except OSError:
        return set()
    names = set(re.findall(r"llvm_singlesource_compile_only_file\s*\(\s*([^\s)]+)", text))
    if re.search(r"llvm_singlesource_compile_only_directory\s*\(", text):
        names.add("*")
    return names


def cpp_sources(directory: Path) -> list[Path]:
    out = []
    for ext in CPP_EXTS:
        out += sorted(directory.glob(f"*{ext}"))
    return sorted(set(out))


def build_jobs(suite: Path, only: str | None, limit_per_dir: int):
    jobs, skipped_openmp, skipped_compile_only = [], 0, 0
    root = suite / "C++"
    if not root.is_dir():
        raise SystemExit(f"{root} is not a compiler-test-suite C++ source tree")
    for cmake_str in sorted(glob.glob(str(root / "**" / "CMakeLists.txt"), recursive=True)):
        cmake = Path(cmake_str)
        directory = cmake.parent
        rel = directory.relative_to(root)
        shard = rel.parts[0] if rel.parts else "."
        if only and shard != only and str(rel) != only:
            continue
        refs = sorted(directory.glob("*.reference_output"))
        srcs = cpp_sources(directory)
        if not refs or not srcs:
            continue
        openmp = cmake_names(cmake, "openmp_tests")
        all_openmp = "ALL" in openmp
        compile_only = compile_only_sources(cmake)
        ref_by_stem = {r.name[: -len(".reference_output")]: r for r in refs}
        paired, dir_jobs = set(), []
        for src in srcs:
            stem = next(src.name[: -len(ext)] for ext in CPP_EXTS if src.name.endswith(ext))
            ref = ref_by_stem.get(stem)
            if not ref:
                continue
            paired.add(src)
            if "*" in compile_only or src.name in compile_only:
                skipped_compile_only += 1
                continue
            if all_openmp or stem in openmp:
                skipped_openmp += 1
                continue
            dir_jobs.append(("single", f"{shard}/{src.name}", [src], ref))
        extra = [s for s in srcs if s not in paired
                 and "*" not in compile_only and s.name not in compile_only]
        skipped_compile_only += len(srcs) - len(paired) - len(extra)
        unpaired = [r for stem, r in ref_by_stem.items()
                    if not any(directory / (stem + ext) in paired for ext in CPP_EXTS)]
        if extra and unpaired and not all_openmp:
            dir_jobs.append(("multi", str(rel), extra, unpaired[0]))
        if limit_per_dir:
            dir_jobs = dir_jobs[:limit_per_dir]
        jobs += dir_jobs
    return jobs, skipped_openmp, skipped_compile_only


def census(suite: Path, only: str | None) -> int:
    root = suite / "C++"
    if not root.is_dir():
        raise SystemExit(f"{root} is not a compiler-test-suite C++ source tree")
    per_dir_files, per_dir_refs = Counter(), Counter()
    feature_files = Counter()
    per_dir_features: dict[str, Counter] = defaultdict(Counter)
    for src in sorted(p for ext in CPP_EXTS for p in root.glob(f"**/*{ext}")):
        rel = src.relative_to(root)
        shard = rel.parts[0] if rel.parts else "."
        if only and shard != only:
            continue
        per_dir_files[shard] += 1
        try:
            text = src.read_text(errors="ignore")
        except OSError:
            continue
        for name, rx in FEATURE_RES.items():
            if rx.search(text):
                feature_files[name] += 1
                per_dir_features[shard][name] += 1
    for ref in root.glob("**/*.reference_output"):
        rel = ref.relative_to(root)
        shard = rel.parts[0] if rel.parts else "."
        if only and shard != only:
            continue
        per_dir_refs[shard] += 1
    total = sum(per_dir_files.values())
    print(f"compiler-test-suite C++ census: {total} sources, "
          f"{sum(per_dir_refs.values())} reference outputs")
    print("per-directory (sources / reference_outputs):")
    for shard in sorted(per_dir_files):
        print(f"  {shard:8} {per_dir_files[shard]:5} / {per_dir_refs.get(shard, 0):5}")
    print("feature census (files matching, % of sources):")
    for name, count in feature_files.most_common():
        pct = 100.0 * count / total if total else 0.0
        print(f"  {name:20} {count:5} {pct:5.1f}%")
    if only:
        print(f"features in {only}: " + ", ".join(
            f"{k}={v}" for k, v in per_dir_features[only].most_common()))
    return 0


def collect_include_dirs(suite: Path):
    return sorted(Path(p) for p in glob.glob(str(suite / "C++" / "**" / "include"), recursive=True)
                  if Path(p).is_dir())


def run_command(cmd, timeout, cwd=None):
    try:
        return subprocess.run(cmd, capture_output=True, text=True, errors="replace",
                              timeout=timeout, cwd=cwd)
    except subprocess.TimeoutExpired:
        return None


def check_job(job, cfabric: Path, include_dirs, run_timeout: int):
    kind, label, srcs, ref = job
    parsed = parse_reference(ref)
    if parsed is None:
        return None
    want, want_exit = parsed
    tmp = tempfile.mkdtemp(prefix="cf-fujitsu-cpp-")
    try:
        exe = Path(tmp) / "a.out"
        cmd = [str(cfabric)] + ([] if kind == "single" else ["--link"]) + ["-o", str(exe)]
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
        got = (result.stdout + result.stderr).rstrip("\n")
        want = want.rstrip("\n")
        if result.returncode != want_exit:
            return (label, kind, "exit-mismatch", f"want {want_exit} got {result.returncode}: {got[:160]}")
        if got != want:
            return (label, kind, "output-mismatch", f"got {got[:160]!r} want {want[:160]!r}")
        return (label, kind, "pass", "")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def ensure_suite(suite: Path, refresh: bool):
    if not suite.exists():
        print(f"Cloning {SUITE_URL} into {suite}...", file=sys.stderr)
        suite.parent.mkdir(parents=True, exist_ok=True)
        if subprocess.run(["git", "clone", "--depth", "1", SUITE_URL, str(suite)]).returncode != 0:
            raise SystemExit("clone failed")
    elif refresh:
        for cmd in (["git", "-C", str(suite), "fetch", "--depth", "1", "origin"],
                    ["git", "-C", str(suite), "reset", "--hard", "FETCH_HEAD"]):
            if subprocess.run(cmd).returncode != 0:
                raise SystemExit("refresh failed")


def main() -> int:
    root = Path(__file__).resolve().parents[3]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cfabric", type=Path, default=root / "cfabric")
    parser.add_argument("--suite-dir", type=Path,
                        default=Path(os.environ.get("CF_COMPILER_TEST_SUITE_DIR",
                                                    root / "build" / "compiler-test-suite")))
    parser.add_argument("--refresh", action="store_true")
    parser.add_argument("--census", action="store_true", help="feature census only, no compiling")
    parser.add_argument("--only", default=None, help="limit to one shard (e.g. 0000, cxx17)")
    parser.add_argument("--limit-per-dir", type=int, default=0)
    parser.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 1))
    parser.add_argument("--run-timeout", type=int, default=8)
    parser.add_argument("--max-failures", type=int, default=40)
    parser.add_argument("--json", action="store_true", help="print summary as JSON")
    args = parser.parse_args()

    suite = args.suite_dir.resolve()
    if not shutil.which("git"):
        print("git is required to clone compiler-test-suite", file=sys.stderr)
        return 1
    ensure_suite(suite, args.refresh)
    if args.census:
        return census(suite, args.only)

    cfabric = args.cfabric.resolve()
    if not cfabric.is_file():
        print(f"cfabric binary not found at {cfabric}; run `make` first", file=sys.stderr)
        return 1
    jobs, skipped_openmp, skipped_compile_only = build_jobs(suite, args.only, args.limit_per_dir)
    include_dirs = collect_include_dirs(suite)
    print(f"Running compiler-test-suite C++: {len(jobs)} tests "
          f"(skipped {skipped_openmp} OpenMP, {skipped_compile_only} compile-only)", file=sys.stderr)
    results = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        futures = [pool.submit(check_job, job, cfabric, include_dirs, args.run_timeout) for job in jobs]
        for future in concurrent.futures.as_completed(futures):
            result = future.result()
            if result is not None:
                results.append(result)
    counts = Counter(status for _, _, status, _ in results)
    failures = [r for r in results if r[2] != "pass"]
    per_shard = Counter()
    for label, _, status, _ in results:
        if status == "pass":
            per_shard[label.split("/")[0]] += 1
    passed = counts.get("pass", 0)
    if args.json:
        print(json.dumps({"total": len(results), "passed": passed,
                          "counts": dict(counts), "by_shard_pass": dict(sorted(per_shard.items()))}))
    else:
        print(f"compiler-test-suite C++: {passed}/{len(results)} passed, {len(failures)} failed")
        print(f"skipped: {skipped_openmp} OpenMP, {skipped_compile_only} compile-only")
        if counts:
            print("statuses: " + ", ".join(f"{k}={v}" for k, v in sorted(counts.items())))
        limit = len(failures) if args.max_failures == 0 else max(0, args.max_failures)
        for label, kind, status, detail in sorted(failures)[:limit]:
            print(f"  {status:16} {kind:6} {label}" + (f" {detail}" if detail else ""))
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
