#!/usr/bin/env python3
"""Run real crate test suites through cfpkg/cfabric with a per-test ledger.

For every crate directory this tool:
  1. runs `cfpkg check --lib` (compile gate),
  2. runs `cfpkg test --no-run` (test build gate),
  3. locates the produced test binary(ies),
  4. lists tests with `--list`,
  5. runs each test in its own process, in parallel, with a timeout,
  6. records PASS/FAIL/TIMEOUT/SIGNAL plus duration and output in a ledger.

It never stops at the first failure.  Example:

    CFPKG_HOME=/tmp/opencode/cfpkg-home \\
        python3 tools/run_crate_suite.py /tmp/opencode/aho-test --jobs 32

The ledger is written under --ledger-dir (default
/tmp/opencode/crate-suite-ledger/<crate>).
"""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_CFPKG = ROOT / "cfpkg"
SHOULD_PANIC_SUFFIX = " [should_panic]"


def log(msg: str = "") -> None:
    print(msg, flush=True)


def run_cmd(argv, *, cwd=None, timeout=None, env=None):
    started = time.perf_counter()
    try:
        proc = subprocess.run(argv, cwd=cwd, env=env,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              text=True, errors="replace", timeout=timeout)
        return proc.returncode, proc.stdout, proc.stderr, time.perf_counter() - started
    except subprocess.TimeoutExpired as exc:
        out = exc.stdout.decode(errors="replace") if isinstance(exc.stdout, bytes) else (exc.stdout or "")
        err = exc.stderr.decode(errors="replace") if isinstance(exc.stderr, bytes) else (exc.stderr or "")
        return 124, out, err + "\n[suite] command timed out\n", time.perf_counter() - started
    except OSError as exc:
        return 127, "", f"[suite] {exc}\n", time.perf_counter() - started


def last_error_snippet(out: str, err: str, limit: int = 3) -> str:
    lines = [ln for ln in (out + "\n" + err).splitlines() if ln.strip()]
    tail = lines[-limit:]
    return " | ".join(ln.strip() for ln in tail)


def find_test_binaries(crate_dir: Path) -> list[Path]:
    target = crate_dir / "target"
    if not target.is_dir():
        return []
    found = []
    for path in target.rglob("*-test"):
        if path.is_file() and os.access(path, os.X_OK):
            found.append(path)
    found.sort(key=lambda p: p.stat().st_mtime_ns, reverse=True)
    return found


def parse_list(output: str) -> list[tuple[str, bool]]:
    tests = []
    for raw in output.splitlines():
        line = raw.rstrip("\r")
        if not line.strip():
            continue
        if line.endswith(SHOULD_PANIC_SUFFIX):
            name = line[: -len(SHOULD_PANIC_SUFFIX)]
            tests.append((name, True))
        else:
            tests.append((line, False))
    return tests


def run_one(binary: Path, name: str, expect_panic: bool, timeout: float,
             ledger_dir: Path, env: dict) -> dict:
    safe = re.sub(r"[^A-Za-z0-9_.-]+", "_", name)
    out_path = ledger_dir / (safe + ".out")
    err_path = ledger_dir / (safe + ".err")
    started = time.perf_counter()
    timed_out = False
    proc = subprocess.Popen([str(binary), name], stdout=subprocess.PIPE,
                             stderr=subprocess.PIPE, text=True,
                             errors="replace", env=env,
                             start_new_session=True)
    try:
        out, err = proc.communicate(timeout=timeout)
        rc = proc.returncode
    except subprocess.TimeoutExpired:
        timed_out = True
        try:
            os.killpg(os.getpgid(proc.pid), signal.SIGKILL)
        except (ProcessLookupError, PermissionError):
            proc.kill()
        out, err = proc.communicate()
        rc = 124
    dur = time.perf_counter() - started
    out_path.write_text(out)
    err_path.write_text(err)
    if timed_out:
        status = "TIMEOUT"
    elif rc < 0:
        status = "SIGNAL"
    elif expect_panic:
        # A should_panic test must fail at runtime, but not via a signal.
        status = "PASS" if rc > 0 else "FAIL"
    else:
        status = "PASS" if rc == 0 else "FAIL"
    signature = ""
    if status not in ("PASS",):
        lines = [ln.strip() for ln in (err + "\n" + out).splitlines()
                 if ln.strip()]
        signature = lines[0] if lines else f"exit {rc}"
        if len(signature) > 160:
            signature = signature[:157] + "..."
    return {
        "binary": str(binary),
        "name": name,
        "should_panic": expect_panic,
        "status": status,
        "rc": rc,
        "duration": round(dur, 3),
        "signature": signature,
        "out": str(out_path),
        "err": str(err_path),
    }


def run_crate(crate_dir: Path, args, env: dict) -> dict:
    crate_dir = crate_dir.resolve()
    crate = crate_dir.name
    ledger_root = Path(args.ledger_dir) / crate
    shutil.rmtree(ledger_root, ignore_errors=True)
    ledger_root.mkdir(parents=True, exist_ok=True)
    cfpkg = args.cfpkg
    base = [cfpkg]
    if args.cfabric:
        base += ["--cfabric", str(Path(args.cfabric).resolve())]
    if args.no_cache:
        base += ["--no-cache"]

    result = {
        "crate": crate,
        "dir": str(crate_dir),
        "check": {"rc": None, "duration": 0.0, "snippet": ""},
        "test_build": {"rc": None, "duration": 0.0, "snippet": ""},
        "binaries": [],
        "tests": [],
        "summary": {},
    }

    rc, out, err, dur = run_cmd(base + ["check", "--lib"], cwd=crate_dir,
                                 timeout=args.build_timeout, env=env)
    result["check"] = {"rc": rc, "duration": round(dur, 3),
                        "snippet": last_error_snippet(out, err) if rc else ""}
    log(f"[{crate}] check rc={rc} ({dur:.2f}s)")
    if rc != 0:
        result["summary"] = {"total": 0, "pass": 0, "fail": 0,
                              "timeout": 0, "signal": 0}
        return result

    rc, out, err, dur = run_cmd(base + ["test", "--no-run"], cwd=crate_dir,
                                 timeout=args.build_timeout, env=env)
    result["test_build"] = {"rc": rc, "duration": round(dur, 3),
                             "snippet": last_error_snippet(out, err) if rc else ""}
    log(f"[{crate}] test --no-run rc={rc} ({dur:.2f}s)")
    if rc != 0:
        result["summary"] = {"total": 0, "pass": 0, "fail": 0,
                              "timeout": 0, "signal": 0}
        return result

    binaries = find_test_binaries(crate_dir)
    result["binaries"] = [str(b) for b in binaries]
    if not binaries:
        log(f"[{crate}] no test binary found under {crate_dir / 'target'}")
        result["summary"] = {"total": 0, "pass": 0, "fail": 0,
                              "timeout": 0, "signal": 0}
        return result

    all_tests: list[tuple[Path, str, bool]] = []
    for binary in binaries:
        rc, out, err, _ = run_cmd([str(binary), "--list"], cwd=crate_dir,
                                   timeout=args.timeout, env=env)
        if rc != 0:
            log(f"[{crate}] {binary} --list rc={rc}: {last_error_snippet(out, err)}")
            continue
        for name, expect_panic in parse_list(out):
            if args.filter and args.filter not in name:
                continue
            all_tests.append((binary, name, expect_panic))

    if args.cargo_list:
        cargo_names = cargo_test_names(crate_dir)
        result["cargo_test_count"] = (len(cargo_names)
                                       if cargo_names is not None else None)
        if cargo_names is not None:
            cfpkg_names = [name for _, name, _ in all_tests]
            missing = [name for name in cargo_names
                       if not any(n == name or n.endswith("::" + name)
                                   for n in cfpkg_names)]
            result["cargo_missing_tests"] = missing
            log(f"[{crate}] cargo lists {len(cargo_names)} tests, "
                f"cfpkg lists {len(all_tests)}"
                + (f" ({len(missing)} missing)" if missing else ""))
            for name in missing[:5]:
                log(f"  missing: {name}")
            if len(missing) > 5:
                log(f"  ... and {len(missing) - 5} more")

    log(f"[{crate}] running {len(all_tests)} tests, jobs={args.jobs}, "
        f"timeout={args.timeout}s")
    records = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        futures = [
            pool.submit(run_one, binary, name, expect_panic, args.timeout,
                         ledger_root, env)
            for binary, name, expect_panic in all_tests
        ]
        for fut in concurrent.futures.as_completed(futures):
            rec = fut.result()
            records.append(rec)
            if args.progress:
                log(f"  {rec['status']:7s} {rec['name']} "
                    f"rc={rec['rc']} {rec['duration']:.2f}s")

    records.sort(key=lambda r: r["name"])
    result["tests"] = records
    summary = {"total": len(records), "pass": 0, "fail": 0,
               "timeout": 0, "signal": 0}
    for rec in records:
        if rec["status"] == "PASS":
            summary["pass"] += 1
        elif rec["status"] == "TIMEOUT":
            summary["timeout"] += 1
        elif rec["status"] == "SIGNAL":
            summary["signal"] += 1
        else:
            summary["fail"] += 1
    result["summary"] = summary

    with open(ledger_root / "results.txt", "w") as fh:
        for rec in records:
            fh.write(f"{rec['status']} {rec['name']} rc={rec['rc']} "
                     f"dur={rec['duration']:.2f}\n")
    (ledger_root / "summary.json").write_text(json.dumps(result, indent=2))
    log(f"[{crate}] {summary['pass']} pass, {summary['fail']} fail, "
        f"{summary['timeout']} timeout, {summary['signal']} signal "
        f"of {summary['total']}")
    return result


def cargo_test_names(crate_dir: Path) -> list[str] | None:
    env = os.environ.copy()
    env.setdefault("CARGO_TARGET_DIR",
                    str(Path("/tmp/opencode/bench/cargo-target")))
    try:
        proc = subprocess.run(
            ["cargo", "test", "--offline", "--tests", "--", "--list"],
            cwd=crate_dir, env=env, stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL, text=True, timeout=120)
    except (OSError, subprocess.TimeoutExpired):
        return None
    if proc.returncode != 0:
        return None
    names = []
    for line in proc.stdout.splitlines():
        if line.endswith(": test"):
            names.append(line[: -len(": test")])
    return names


def print_table(results: list[dict]) -> None:
    log("")
    log(f"{'crate':<22} {'check':<5} {'build':<5} {'total':>5} "
        f"{'pass':>5} {'fail':>5} {'timeout':>7} {'signal':>6}")
    for r in results:
        s = r["summary"]
        log(f"{r['crate']:<22} "
            f"{'ok' if r['check']['rc'] == 0 else 'FAIL':<5} "
            f"{'ok' if r['test_build']['rc'] == 0 else 'FAIL':<5} "
            f"{s.get('total', 0):>5} {s.get('pass', 0):>5} "
            f"{s.get('fail', 0):>5} {s.get('timeout', 0):>7} "
            f"{s.get('signal', 0):>6}")
    log("")
    for r in results:
        if r["check"]["rc"] not in (0,):
            log(f"{r['crate']} check: {r['check']['snippet']}")
        if r["test_build"]["rc"] not in (0,):
            log(f"{r['crate']} test build: {r['test_build']['snippet']}")
        sigs = {}
        for t in r["tests"]:
            if t["status"] != "PASS":
                key = t["signature"] or t["status"]
                sigs.setdefault(key, []).append(t["name"])
        for sig, names in list(sigs.items())[:8]:
            log(f"{r['crate']} x{len(names)} {sig}  (e.g. {names[0]})")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("crates", nargs="+", help="crate directories")
    ap.add_argument("--cfpkg", default=str(DEFAULT_CFPKG))
    ap.add_argument("--cfabric", default=None)
    ap.add_argument("--ledger-dir", default="/tmp/opencode/crate-suite-ledger")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 4)
    ap.add_argument("--timeout", type=float, default=10.0,
                    help="per-test timeout in seconds")
    ap.add_argument("--build-timeout", type=float, default=600.0)
    ap.add_argument("--filter", default=None,
                    help="only run tests whose name contains this substring")
    ap.add_argument("--no-cache", action="store_true")
    ap.add_argument("--cargo-list", action="store_true",
                    help="compare cfpkg test count with cargo --lib --list")
    ap.add_argument("--json", default=None,
                    help="write combined JSON results to this path")
    ap.add_argument("--progress", action="store_true")
    ap.add_argument("--strict", action="store_true",
                    help="exit nonzero if any crate fails to build or any test fails")
    args = ap.parse_args()

    env = os.environ.copy()
    results = []
    for crate in args.crates:
        results.append(run_crate(Path(crate), args, env))

    print_table(results)
    if args.json:
        Path(args.json).write_text(json.dumps(results, indent=2))
    if args.strict:
        for r in results:
            if r["check"]["rc"] != 0 or r["test_build"]["rc"] != 0:
                return 1
            s = r["summary"]
            if s.get("fail", 0) or s.get("timeout", 0) or s.get("signal", 0):
                return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
