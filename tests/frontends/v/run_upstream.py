#!/usr/bin/env python3
"""Run the upstream V language tests through CFabric."""

import argparse
from collections import Counter
from contextlib import suppress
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


def skip_reason(path, base, qualifier):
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

    with path.open(encoding="utf-8", errors="replace") as source:
        for line in source:
            comment = line.strip()
            if comment.startswith("// vtest ") and not comment.startswith("// vtest retry:"):
                return f"unsupported directive: {comment}"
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
    if not math.isfinite(args.timeout) or args.timeout <= 0:
        parser.error("--timeout must be a positive number")

    env = {**os.environ, "VROOT": str(vroot), "VLIBROOT": str(vroot / "vlib")}
    counts = Counter()
    args.report.parent.mkdir(parents=True, exist_ok=True)
    with args.report.open("w", encoding="utf-8", buffering=1) as report:
        for path, base, qualifier in discover(suite):
            reason = skip_reason(path, base, qualifier)
            if reason:
                result = {"status": "skip", "reason": reason}
            else:
                command = [compiler, "--lang=v", "--grow-buffers", path]
                result = run_case(command, vroot, env, args.timeout)
            name = path.relative_to(suite).as_posix()
            report.write(json.dumps({"path": name, **result}) + "\n")
            status = result["status"]
            counts[status] += 1
            detail = f" ({reason})" if reason else ""
            print(f"{status.upper():7} {name}{detail}", flush=True)

    if not (counts["pass"] or counts["fail"] or counts["timeout"]):
        parser.error(f"no eligible native test files under {suite}")
    print(f"Upstream V: {counts['pass']} passed, {counts['fail']} failed, "
          f"{counts['timeout']} timed out, {counts['skip']} skipped")
    return 0 if args.report_only else int(bool(counts["fail"] or counts["timeout"]))


if __name__ == "__main__":
    raise SystemExit(main())
