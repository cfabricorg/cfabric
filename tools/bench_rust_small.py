#!/usr/bin/env python3
"""Compare cargo/rustc and cfabric/cfpkg build times on a Rust crate.

The crate directory must contain a cfpkg.toml (produced by
`cfpkg import cargo`) and a Cargo.toml usable by cargo (offline).
For crates whose optional dependencies are not in the cargo cache,
pass --cargo-dir pointing at a stripped copy for the cargo runs.

Examples:
  CFPKG_HOME=/path/to/home python3 tools/bench_rust_small.py \
      /tmp/opencode/aho-test
  CFPKG_HOME=/path/to/home python3 tools/bench_rust_small.py \
      /tmp/opencode/regex-syntax-test \
      --cargo-dir /tmp/opencode/bench/rs-cargo --phases
"""
import argparse
import os
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_CFPKG = ROOT / "cfpkg"
DEFAULT_CFABRIC = ROOT / "cfabric"


def run_timed(cmd, cwd, env, timeout=600):
    e = os.environ.copy()
    e.update(env)
    t0 = time.perf_counter()
    try:
        p = subprocess.run(cmd, cwd=cwd, env=e, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, text=True,
                           timeout=timeout)
        rc = p.returncode
        out = p.stdout
    except subprocess.TimeoutExpired:
        rc = 124
        out = "timeout"
    dt = time.perf_counter() - t0
    return dt, rc, out


def run_once(label, cmd, cwd, env, ledger):
    dt, rc, out = run_timed(cmd, cwd, env)
    ledger.append((label, dt, rc))
    return dt, rc, out


def median_of(ledger, label):
    vals = [dt for lab, dt, rc in ledger if lab == label and rc == 0]
    fails = [rc for lab, dt, rc in ledger if lab == label and rc != 0]
    if not vals:
        return None, fails[-1] if fails else 1
    return statistics.median(vals), 0


def bench_pair(name, cargo_cmd, cfpkg_cmd, cargo_dir, cfpkg_dir,
                cargo_env, cfpkg_env, repeat, ledger):
    rows = []
    for mode in ("cold", "warm"):
        if mode == "cold":
            for d in (cargo_dir, cfpkg_dir):
                shutil.rmtree(d / "target", ignore_errors=True)
            shutil.rmtree(cargo_env["CARGO_TARGET_DIR"], ignore_errors=True)
        label = f"{name} ({mode})"
        c_dt, c_rc, _ = run_once(label + " cargo", cargo_cmd, cargo_dir,
                                  cargo_env, ledger)
        f_dt, f_rc, f_out = run_once(label + " cfpkg", cfpkg_cmd, cfpkg_dir,
                                      cfpkg_env, ledger)
        rows.append((label, c_dt, c_rc, f_dt, f_rc, f_out))
        for _ in range(repeat - 1):
            if mode == "cold":
                for d in (cargo_dir, cfpkg_dir):
                    shutil.rmtree(d / "target", ignore_errors=True)
                shutil.rmtree(cargo_env["CARGO_TARGET_DIR"], ignore_errors=True)
            run_once(label + " cargo", cargo_cmd, cargo_dir, cargo_env, ledger)
            run_once(label + " cfpkg", cfpkg_cmd, cfpkg_dir, cfpkg_env, ledger)
    return rows


def summarize(ledger, name, mode):
    def med(which):
        vals = [dt for lab, dt, rc in ledger
                if lab == f"{name} ({mode}) {which}" and rc == 0]
        fails = [rc for lab, dt, rc in ledger
                 if lab == f"{name} ({mode}) {which}" and rc != 0]
        if not vals:
            return None, fails[-1] if fails else 1
        return statistics.median(vals), 0
    return med("cargo"), med("cfpkg")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("crate_dir")
    ap.add_argument("--cargo-dir", default=None,
                    help="directory used for cargo runs (default: crate_dir)")
    ap.add_argument("--cfpkg", default=str(DEFAULT_CFPKG))
    ap.add_argument("--cfabric", default=str(DEFAULT_CFABRIC))
    ap.add_argument("--repeat", type=int, default=3)
    ap.add_argument("--cargo-target",
                    default=os.path.join(tempfile.gettempdir(),
                                          "cfabric-rust-bench-cargo"))
    ap.add_argument("--skip-lib", action="store_true")
    ap.add_argument("--skip-test", action="store_true")
    ap.add_argument("--phases", action="store_true",
                    help="print cfpkg --stats/--timing phase breakdown")
    args = ap.parse_args()

    cfpkg_dir = Path(args.crate_dir).resolve()
    cargo_dir = Path(args.cargo_dir).resolve() if args.cargo_dir else cfpkg_dir
    cargo_env = {"CARGO_TARGET_DIR": args.cargo_target}
    cfpkg_env = {}
    if "CFPKG_HOME" in os.environ:
        cfpkg_env["CFPKG_HOME"] = os.environ["CFPKG_HOME"]
    ledger = []
    rows = []
    if not args.skip_lib:
        rows += bench_pair(
            "check", ["cargo", "check", "--offline", "--lib"],
            [args.cfpkg, "check", "--lib"],
            cargo_dir, cfpkg_dir, cargo_env, cfpkg_env, args.repeat, ledger)
        rows += bench_pair(
            "build", ["cargo", "build", "--offline", "--lib"],
            [args.cfpkg, "build", "--lib"],
            cargo_dir, cfpkg_dir, cargo_env, cfpkg_env, args.repeat, ledger)
    if not args.skip_test:
        rows += bench_pair(
            "test --no-run", ["cargo", "test", "--offline", "--no-run"],
            [args.cfpkg, "test", "--no-run"],
            cargo_dir, cfpkg_dir, cargo_env, cfpkg_env, args.repeat, ledger)

    print(f"crate: {cfpkg_dir}")
    print(f"{'benchmark':<22} {'cargo (median)':>16} {'cfpkg (median)':>16} "
          f"{'cfpkg/cargo':>12}")
    for row in rows:
        label = row[0]
        name, mode = label.rsplit(" (", 1)
        mode = mode.rstrip(")")
        (c_dt, c_rc), (f_dt, f_rc) = summarize(ledger, name, mode)
        c_s = f"{c_dt:.3f} s" if c_dt is not None else f"FAIL rc={c_rc}"
        f_s = f"{f_dt:.3f} s" if f_dt is not None else f"FAIL rc={f_rc}"
        ratio = f"{f_dt / c_dt:.2f}x" if (c_dt and f_dt) else "-"
        print(f"{label:<22} {c_s:>16} {f_s:>16} {ratio:>12}")

    failures = [(lab, rc) for lab, dt, rc in ledger if rc != 0]
    if failures:
        print("\nfailures:")
        for lab, rc in failures:
            print(f"  {lab}: rc={rc}")
        # show last cfpkg failure output
        for row in rows:
            if row[4] != 0:
                print(f"\n[{row[0]} cfpkg output]")
                print("\n".join(row[5].strip().splitlines()[-8:]))
                break

    if args.phases:
        print("\n=== cfpkg phase breakdown (cfabric direct, lib build) ===")
        graph = cfpkg_dir / "target" / "cfg" / "rust-crates.txt"
        if not graph.exists():
            print("target/cfg/rust-crates.txt missing; run a build first")
        else:
            cmd = [args.cfabric, "-g", "--grow-buffers", "--crate-graph",
                   str(graph), "--timing", "--stats", "-c", "-o",
                   "/tmp/opencode/bench/phase_probe.o", "src/lib.rs"]
            dt, rc, out = run_timed(cmd, cfpkg_dir, cfpkg_env)
            print(f"cfabric direct: {dt:.3f} s rc={rc}")
            for line in out.splitlines():
                if ("timing phase=" in line or
                        line.startswith("[CFabric object]") or
                        line.startswith("[opt]")):
                    print(line)
    sys.exit(0 if not failures else 1)


if __name__ == "__main__":
    main()
