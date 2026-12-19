#!/usr/bin/env python3
"""cfpkg M0 smoke tests: CLI skeleton and C selftest binary."""
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
CFPKG = ROOT / "cfpkg"
SELFTEST = ROOT / "build" / "cfpkg_selftest"


def run(args):
    return subprocess.run(
        [str(CFPKG), *args], capture_output=True, text=True, cwd=ROOT
    )


def test_version():
    for flag in ("--version", "-V", "version"):
        res = run([flag])
        assert res.returncode == 0, f"{flag} failed: {res.stderr!r}"
        out = res.stdout.strip()
        assert re.fullmatch(r"cfpkg \d+\.\d+\.\d+", out), f"{flag} -> {out!r}"
        assert res.stderr == "", f"{flag} wrote stderr: {res.stderr!r}"


def test_help():
    for flag in ("--help", "-h", "help"):
        res = run([flag])
        assert res.returncode == 0, f"{flag} failed: {res.stderr!r}"
        assert res.stdout.startswith("Usage: cfpkg <command> [options]"), res.stdout
        assert "--version" in res.stdout
        assert "help" in res.stdout
        assert res.stderr == ""


def test_no_arguments():
    res = run([])
    assert res.returncode == 2, f"expected exit 2, got {res.returncode}"
    assert res.stdout == ""
    assert "Usage: cfpkg" in res.stderr


def test_unknown_command():
    res = run(["frobnicate"])
    assert res.returncode == 2
    assert res.stdout == ""
    assert "unknown command 'frobnicate'" in res.stderr
    assert "Try 'cfpkg --help'" in res.stderr


def test_unknown_option():
    res = run(["--definitely-not-an-option"])
    assert res.returncode == 2
    assert res.stdout == ""
    assert "unknown option '--definitely-not-an-option'" in res.stderr


def test_extra_arguments():
    res = run(["--version", "extra"])
    assert res.returncode == 2
    assert res.stdout == ""
    assert "unexpected argument 'extra'" in res.stderr


def test_selftest():
    assert SELFTEST.is_file(), f"missing selftest binary: {SELFTEST} (run: make test-cfpkg)"
    res = subprocess.run([str(SELFTEST)], capture_output=True, text=True, cwd=ROOT)
    assert res.returncode == 0, f"selftest failed:\n{res.stdout}\n{res.stderr}"
    match = re.search(r"cfpkg selftest: (\d+) checks passed", res.stdout)
    assert match, f"unexpected selftest output: {res.stdout!r}"
    assert int(match.group(1)) > 0
    assert res.stderr == "", f"selftest wrote stderr: {res.stderr!r}"


def main():
    if not CFPKG.is_file():
        print(f"missing cfpkg binary: {CFPKG} (run: make cfpkg)", file=sys.stderr)
        return 1
    tests = [
        test_version,
        test_help,
        test_no_arguments,
        test_unknown_command,
        test_unknown_option,
        test_extra_arguments,
        test_selftest,
    ]
    for test in tests:
        test()
        print(f"ok - {test.__name__}")
    print(f"cfpkg M0 tests: {len(tests)} passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
