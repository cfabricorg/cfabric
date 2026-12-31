#!/usr/bin/env python3
"""Run Rust --virtual-check probes and summarize structured diagnostics.

This is a thin workflow wrapper around `cfabric --virtual-check`; all parsing,
specialization, checking, and lowering-validation still happens in the same
Rust frontend. Example:

  tools/rust_virtual_check.py --crate-graph rg.graph \
      --source crates/core/main.rs --probe 'to_value::<&str>'

For single-file probes, `--emit-fixture DIR` delta-reduces the source while
preserving the first failing diagnostic and writes a regression fixture. For
crate-graph probes it writes a structured repro record + shell command because
the source is not standalone.
"""
from __future__ import annotations

import argparse
import json
import math
import shlex
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def find_cfabric(explicit: str | None) -> str:
    for cand in (explicit, shutil.which("cfabric"), str(ROOT / "cfabric")):
        if cand and Path(cand).is_file():
            return cand
    raise SystemExit("rust_virtual_check: cannot find cfabric")


def build_cmd(cfabric: str, ns, source: str) -> list[str]:
    cmd = [cfabric, "--virtual-check", "--diag-format=jsonl"]
    if ns.timing:
        cmd.append("--timing")
    if ns.crate_graph:
        cmd += ["--crate-graph", ns.crate_graph]
    if ns.virtual_deps:
        cmd.append(f"--virtual-deps={ns.virtual_deps}")
    for p in ns.probe:
        cmd += ["--probe", p]
    if ns.stop_after:
        cmd += ["--stop-after", ns.stop_after]
    cmd.append(source)
    cmd += ns.cfabric_args
    return cmd


def parse_diags(stderr: str) -> list[dict]:
    diags = []
    for line in stderr.splitlines():
        line = line.strip()
        if line.startswith("{"):
            try:
                diags.append(json.loads(line))
            except json.JSONDecodeError:
                pass
    return diags


def run_check(cmd: list[str], timeout: float | None = None):
    try:
        proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              text=True, timeout=timeout)
        return proc.returncode, proc.stdout, proc.stderr
    except subprocess.TimeoutExpired:
        return 124, "", ""


def reduce_source(cfabric: str, ns, source_text: str, message: str,
                  time_budget: float) -> tuple[str, int]:
    """Greedy line delta-reduction preserving the failing diagnostic message."""
    if time_budget <= 0 or not message:
        return source_text, 0
    lines = source_text.splitlines(keepends=True)
    if len(lines) <= 1:
        return source_text, 0
    deadline = time.monotonic() + time_budget
    tmpdir = Path(tempfile.mkdtemp(prefix="virt-reduce-"))
    cand = tmpdir / Path(ns.source).name
    runs = 0

    def fails(ls: list[str]) -> bool:
        nonlocal runs
        if time.monotonic() >= deadline:
            return False
        runs += 1
        cand.write_text("".join(ls))
        cmd = build_cmd(cfabric, ns, str(cand))
        rc, _, err = run_check(cmd, timeout=max(1.0, min(20.0, deadline - time.monotonic())))
        if rc == 0:
            return False
        for d in parse_diags(err):
            dm = str(d.get("message") or "")
            if dm == message or (message and message in dm):
                return True
        return False

    try:
        if not fails(lines):
            return source_text, 0
        n = 2
        while len(lines) >= 2 and time.monotonic() < deadline:
            chunk = max(1, math.ceil(len(lines) / n))
            reduced = False
            for start in range(0, len(lines), chunk):
                if time.monotonic() >= deadline:
                    break
                cand_lines = lines[:start] + lines[start + chunk:]
                if not cand_lines:
                    continue
                if fails(cand_lines):
                    lines = cand_lines
                    n = max(2, n - 1)
                    reduced = True
                    break
            if not reduced:
                if n >= len(lines):
                    break
                n = min(len(lines), n * 2)
        return "".join(lines), runs
    finally:
        shutil.rmtree(tmpdir, ignore_errors=True)


def toml_escape(s: str) -> str:
    return s.replace("\\", "\\\\").replace('"', '\\"')


def emit_fixture(ns, cfabric: str, diags: list[dict], source_text: str,
                 repro_cmd: list[str]) -> None:
    out_dir = Path(ns.emit_fixture)
    out_dir.mkdir(parents=True, exist_ok=True)
    stem = Path(ns.source).stem
    first = diags[0] if diags else {}
    message = str(first.get("message") or "")
    signature = message
    single_file = not ns.crate_graph

    if single_file and source_text:
        budget = ns.reduce_time
        reduced, runs = reduce_source(cfabric, ns, source_text, signature, budget)
        if runs:
            print(f"reduced {len(source_text.splitlines())} -> "
                  f"{len(reduced.splitlines())} lines ({runs} runs)",
                  file=sys.stderr)
        name = f"{stem}_virtual_probe"
        (out_dir / f"{name}.rs").write_text(reduced)
        probe_args = []
        for p in ns.probe:
            probe_args += ["--probe", p]
        if ns.virtual_deps:
            probe_args.append(f"--virtual-deps={ns.virtual_deps}")
        args_toml = ", ".join(f'"{toml_escape(a)}"' for a in
                              ["--virtual-check"] + probe_args)
        expect_msg = message[:160] if message else "virtual probe"
        toml = (
            f'name = "rust-{stem}-virtual-probe"\n'
            f'language = "rust"\n'
            f'mode = "lower"\n'
            f'source = "{name}.rs"\n'
            f'jsonl = true\n'
            f'args = [{args_toml}]\n'
            f'expect_exit = 1\n'
            f'expect = {{ jsonl_contains = {{ message_contains = '
            f'"{toml_escape(expect_msg)}" }} }}\n'
        )
        (out_dir / f"{name}.toml").write_text(toml)
        print(f"emitted fixture: {out_dir / (name + '.toml')}")
        return

    # Cross-crate: cannot standalone-reduce safely yet; emit exact repro data.
    (out_dir / f"{stem}_virtual_probe.json").write_text(json.dumps({
        "command": repro_cmd,
        "probes": ns.probe,
        "source": str(Path(ns.source).resolve()),
        "crate_graph": str(Path(ns.crate_graph).resolve()) if ns.crate_graph else None,
        "diagnostics": diags,
    }, indent=2) + "\n")
    script = out_dir / f"{stem}_virtual_probe.sh"
    script.write_text("#!/bin/sh\nexec " + " ".join(shlex.quote(x) for x in repro_cmd) + "\n")
    script.chmod(0o755)
    print(f"emitted repro: {out_dir / (stem + '_virtual_probe.json')}")
    print(f"emitted script: {script}")


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--cfabric")
    ap.add_argument("--crate-graph")
    ap.add_argument("--source", required=True)
    ap.add_argument("--probe", action="append", required=True,
                    help="probe spec, e.g. fn::<T>, name::<T>, Type::method")
    ap.add_argument("--virtual-deps", choices=("auto", "full"))
    ap.add_argument("--stop-after")
    ap.add_argument("--timing", action="store_true")
    ap.add_argument("--pass-through", action="store_true",
                    help="print raw cfabric output instead of parsing JSONL")
    ap.add_argument("--emit-fixture", metavar="DIR",
                    help="emit a minimized fixture (single-file) or repro record")
    ap.add_argument("--reduce-time", type=float, default=15.0,
                    help="time budget for single-file delta reduction (seconds)")
    ap.add_argument("cfabric_args", nargs=argparse.REMAINDER,
                    help="extra flags passed after --source (use -- before them)")
    ns = ap.parse_args(argv)
    cfabric = find_cfabric(ns.cfabric)
    cmd = build_cmd(cfabric, ns, ns.source)
    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          text=True)
    if ns.pass_through:
        sys.stdout.write(proc.stdout)
        sys.stderr.write(proc.stderr)
    diags = parse_diags(proc.stderr)
    if not ns.pass_through:
        for line in proc.stderr.splitlines():
            line = line.strip()
            if line.startswith("{") or line.startswith("cfabric: virtual probe") or (
                    ns.timing and line.startswith("cfabric: timing")) or (
                    ns.timing and line.startswith("cfabric: virtual-deps")):
                if not line.startswith("{"):
                    print(line, file=sys.stderr)
        if proc.returncode == 0:
            print(f"virtual-check ok: {len(ns.probe)} probe(s)")
        else:
            print(f"virtual-check failed: rc={proc.returncode} "
                  f"diagnostics={len(diags)}", file=sys.stderr)
            for d in diags:
                loc = d.get("path") or ""
                if d.get("line"):
                    loc += f":{d.get('line')}:{d.get('column', 0)}"
                print(f"  [{d.get('phase') or '?'}] {loc}: {d.get('message')}",
                      file=sys.stderr)
                if d.get("symbol"):
                    print(f"    symbol: {d['symbol']}", file=sys.stderr)
                for frame in d.get("provenance") or []:
                    print(f"    in {frame}", file=sys.stderr)
            if not diags and proc.stderr:
                sys.stderr.write(proc.stderr)
    if proc.returncode != 0 and ns.emit_fixture:
        try:
            source_text = Path(ns.source).read_text(errors="replace")
        except OSError:
            source_text = ""
        emit_fixture(ns, cfabric, diags, source_text, cmd)
    return proc.returncode if proc.returncode != 0 else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
