#!/usr/bin/env python3
"""Run the upstream V language tests through CFabric."""

import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from contextlib import suppress
from functools import lru_cache
import json
import math
import os
from pathlib import Path
import platform
import re
import signal
import subprocess
import tempfile
import time


TEST_NAME = re.compile(r"(.*)_test(?:\.([^.]+))?\.v")
ARCH_NAMES = {
    "amd64": "amd64", "x64": "amd64", "x86_64": "amd64",
    "arm64": "arm64", "aarch64": "arm64",
}
HOST_OS = platform.system().lower().replace("darwin", "macos")
MACHINE = platform.machine().lower()
HOST_ARCH = ARCH_NAMES.get(MACHINE, MACHINE)
BSD_TARGETS = {"macos", "freebsd", "openbsd", "netbsd", "dragonfly"}
OS_SUFFIXES = {
    "android_outside_termux": {"android"},
    "bsd": BSD_TARGETS,
    "darwin": {"macos"},
    **{name: {name} for name in BSD_TARGETS | {
        "android", "haiku", "ios", "linux", "qnx", "serenity", "solaris",
        "termux", "vinix", "wasm32_emscripten", "windows",
    }},
}
OUTPUT_LIMIT = 16 * 1024


def discover(root):
    for directory, subdirs, files in os.walk(root):
        subdirs[:] = sorted(name for name in subdirs if name != "testdata")
        for name in sorted(files):
            match = TEST_NAME.fullmatch(name)
            if match:
                path = Path(directory) / name
                if path.is_file():
                    yield path, *match.groups()


def platform_reason(base, qualifier):
    if qualifier in ARCH_NAMES:
        if ARCH_NAMES[qualifier] != HOST_ARCH:
            return f"requires {qualifier}"
    elif qualifier not in (None, "c"):
        return f"unsupported test suffix .{qualifier}.v"

    if base.endswith("_nix") and HOST_OS == "windows":
        return "requires nix"
    for suffix, hosts in OS_SUFFIXES.items():
        if base.endswith("_" + suffix):
            if HOST_OS not in hosts:
                return f"requires {suffix}"
            break

    return None


def tool_present(*command):
    try:
        return subprocess.run(command, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                              stderr=subprocess.DEVNULL, timeout=5).returncode == 0
    except (OSError, subprocess.TimeoutExpired):
        return False


@lru_cache(maxsize=None)
def build_flag(name):
    if name in ARCH_NAMES:
        return ARCH_NAMES[name] == HOST_ARCH
    if name in OS_SUFFIXES:
        return HOST_OS in OS_SUFFIXES[name]
    if name == "present_node?":
        return tool_present("node", "--version")
    if name == "present_sqlite3?" and HOST_OS != "windows":
        return tool_present("sqlite3", "--version") and tool_present("pkg-config", "sqlite3", "--libs")
    if name in {"gcc", "tinyc", "msvc", "clang"}:
        return False  # The test is compiled by CFabric's native backend.
    if name in {"sanitize-address-gcc", "sanitize-address-clang",
                "sanitize-address-clang-without-gc", "sanitize-memory-clang", "sanitize-memory-gcc"}:
        return os.environ.get("GITHUB_JOB") == name
    return None


def directives(path, flags, overrides):
    """Translate only directives with native equivalents, checking every line."""
    with path.open(encoding="utf-8", errors="replace") as source:
        for line in source:
            if not line.startswith("// vtest "):
                continue
            directive = line[len("// vtest "):].partition("//")[0].strip()
            if directive.startswith("retry:"):
                retries = directive.partition(":")[2].strip()
                if not retries.isdecimal():
                    return f"unsupported directive: {line.strip()}"
                overrides["VTEST_RETRY_MAX"] = retries
                continue
            if directive in {"hide_retries", "ownership"}:
                continue
            if directive.startswith("build:"):
                condition = directive[len("build:"):].strip()
                for term in condition.split("&&"):
                    term = term.strip()
                    enabled = build_flag(term.removeprefix("!"))
                    if enabled is None:
                        return f"unsupported build condition: {condition}"
                    if enabled == term.startswith("!"):
                        return f"requires {condition}"
                continue
            if not directive.startswith("vflags:"):
                return f"unsupported directive: {line.strip()}"
            words = iter(directive[len("vflags:"):].split())
            for word in words:
                # CFabric permits globals, has no GC and never retries a failed compile.
                if word in {"-enable-globals", "-no-retry-compilation"}:
                    continue
                if word in {"-w", "-W"}:
                    overrides["CF_V_WARNINGS"] = "off" if word == "-w" else "error"
                    continue
                if word == "-gc" and next(words, None) == "none":
                    continue
                if word == "-nocache":
                    overrides["CF_V_CACHE"] = "0"
                    continue
                if word == "-d":
                    define = next(words, "")
                    if re.fullmatch(r"[a-zA-Z_]\w*(?:=\S+)?", define):
                        flags.append("-D" + define)
                        continue
                return f"unsupported directive: {line.strip()}"
    return None


def captured_output(stream):
    stream.seek(0)
    data = stream.read(OUTPUT_LIMIT + 1)
    result = data[:OUTPUT_LIMIT].decode("utf-8", errors="replace")
    if len(data) > OUTPUT_LIMIT:
        result += "\n[output truncated]"
    return result


def run_case(command, cwd, env, timeout):
    started = time.monotonic()
    with tempfile.TemporaryFile() as stdout, tempfile.TemporaryFile() as stderr:
        with subprocess.Popen(command, cwd=cwd, env=env, stdin=subprocess.DEVNULL,
                              stdout=stdout, stderr=stderr, start_new_session=True) as process:
            try:
                process.wait(timeout=timeout)
                status = "pass" if process.returncode == 0 else "fail"
            except subprocess.TimeoutExpired:
                status = "timeout"
            finally:
                if process.returncode is None:
                    with suppress(ProcessLookupError):
                        os.killpg(process.pid, signal.SIGKILL)

        return {
            "status": status, "returncode": process.returncode,
            "seconds": round(time.monotonic() - started, 3),
            "stdout": captured_output(stdout), "stderr": captured_output(stderr),
        }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", required=True, type=Path)
    parser.add_argument("--vroot", required=True, type=Path)
    parser.add_argument("--jobs", type=int, default=1, help="maximum number of concurrent test files")
    parser.add_argument("--timeout", type=float, default=15, help="seconds per test file")
    parser.add_argument("--report", required=True, type=Path, help="per-file JSON Lines report")
    parser.add_argument("--report-only", action="store_true",
                        help="report test failures and timeouts without failing the run")
    args = parser.parse_args()
    compiler = args.compiler.resolve()
    vroot = args.vroot.resolve()
    suite = vroot / "vlib/v/tests"
    if not compiler.is_file() or not os.access(compiler, os.X_OK):
        parser.error(f"CFabric executable not found: {compiler}")
    if not suite.is_dir():
        parser.error(f"upstream test directory not found: {suite}")
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    if not math.isfinite(args.timeout) or args.timeout <= 0:
        parser.error("--timeout must be a positive number")

    env = {**os.environ, "VROOT": str(vroot), "VLIBROOT": str(vroot / "vlib")}
    # Match @VEXE for tests that launch V through os.getenv('VEXE').
    if (vroot / "v").is_file():
        env["VEXE"] = str(vroot / "v")
    counts = Counter()
    args.report.parent.mkdir(parents=True, exist_ok=True)

    def run_file(case):
        path, base, qualifier = case
        name = path.relative_to(suite).as_posix()
        flags, overrides = [], {}
        reason = platform_reason(base, qualifier) or directives(path, flags, overrides)
        if reason:
            return name, {"status": "skip", "reason": reason}
        command = [compiler, "--lang=v", "--grow-buffers", *flags, path]
        retries = int(overrides.get("VTEST_RETRY_MAX", 0))
        elapsed = 0
        for attempt in range(retries + 1):
            if retries:
                overrides["VTEST_RETRY"] = str(attempt)
            result = run_case(command, vroot, {**env, **overrides}, args.timeout)
            elapsed += result["seconds"]
            if result["status"] != "fail" or result["returncode"] < 0:
                break
        if retries:
            result.update(attempts=attempt + 1, seconds=round(elapsed, 3))
        if flags or overrides:
            result.update(flags=flags, env=overrides)
        return name, result

    with args.report.open("w", encoding="utf-8", buffering=1) as report, \
            ThreadPoolExecutor(max_workers=args.jobs) as pool:
        for name, result in pool.map(run_file, discover(suite)):
            reason = result.get("reason")
            report.write(json.dumps({"path": name, **result}) + "\n")
            status = result["status"]
            counts[status] += 1
            detail = f" ({reason})" if reason else ""
            print(f"{status.upper():7} {name}{detail}", flush=True)

    executed = counts["pass"] + counts["fail"] + counts["timeout"]
    total = executed + counts["skip"]
    if not executed:
        parser.error(f"no eligible native test files under {suite}")
    print(f"Upstream V: {counts['pass']} passed, {counts['fail']} failed, "
          f"{counts['timeout']} timed out, {counts['skip']} skipped")
    print(f"Passed {counts['pass'] / executed:.2%} of {executed} executed files "
          f"and {counts['pass'] / total:.2%} of {total} discovered files")
    return 0 if args.report_only else int(bool(counts["fail"] or counts["timeout"]))


if __name__ == "__main__":
    raise SystemExit(main())
