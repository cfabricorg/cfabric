#!/usr/bin/env python3
"""Run a Rust --rust-part partition sweep and summarize IR node usage.

The compiler emits opt-in partition planning/lowering statistics when
CF_RUST_PART_STATS=1 is set. This wrapper runs the requested partitions in
parallel, parses those lines, and reports estimated vs actual node totals plus
the largest functions in each partition. It is intended for tuning partition
cost balancing and diagnosing per-object netlist node-limit failures.
"""
from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

PLAN_RE = re.compile(r"^rust-part-plan part=(\d+) idx=(\d+) est=(\d+) fn=(.*)$")
PLAN_TOTAL_RE = re.compile(r"^rust-part-plan-total part=(\d+) est=(\d+) funcs=(\d+)$")
LOWER_RE = re.compile(r"^rust-part-lower part=(\d+) idx=(\d+) nodes=(\d+) est=(\d+) fn=(.*)$")
TOTAL_RE = re.compile(r"^rust-part-total part=(\d+) nodes=(\d+) funcs=(\d+)$")


def find_cfabric(explicit: str | None) -> str:
    for cand in (explicit, os.environ.get("CFABRIC"), shutil.which("cfabric"),
                 str(ROOT / "cfabric")):
        if cand and Path(cand).is_file():
            return str(Path(cand).resolve())
    raise SystemExit("rust_partition_stats: cannot find cfabric")


def parse_stats(part: int, stderr: str) -> dict:
    info = {
        "part": part,
        "plan_total": None,
        "plan_funcs": None,
        "reported_nodes": None,
        "reported_funcs": None,
        "functions": [],
        "error": None,
    }
    for raw in stderr.splitlines():
        line = raw.strip()
        m = PLAN_TOTAL_RE.match(line)
        if m:
            info["plan_total"] = int(m.group(2))
            info["plan_funcs"] = int(m.group(3))
            continue
        m = PLAN_RE.match(line)
        if m:
            continue  # per-function plan is represented in LOWER_RE once lowered
        m = LOWER_RE.match(line)
        if m:
            info["functions"].append({
                "idx": int(m.group(2)),
                "nodes": int(m.group(3)),
                "est": int(m.group(4)),
                "name": m.group(5),
            })
            continue
        m = TOTAL_RE.match(line)
        if m:
            info["reported_nodes"] = int(m.group(2))
            info["reported_funcs"] = int(m.group(3))
            continue
        if line.startswith("{"):
            try:
                diag = json.loads(line)
            except json.JSONDecodeError:
                continue
            if diag.get("severity") == "error":
                msg = str(diag.get("message") or "")
                sym = diag.get("symbol")
                if sym:
                    msg = f"{sym}: {msg}"
                info["error"] = msg
    return info


def run_partition(cfabric: str, ns, part: int, total: int) -> dict:
    cmd = [cfabric, "--diag-format=jsonl"]
    if ns.crate_graph:
        cmd += ["--crate-graph", ns.crate_graph]
    cmd += [f"--rust-part={part}/{total}"]
    if ns.emit_object:
        out_path = Path(ns.emit_object).with_name(
            f"{Path(ns.emit_object).stem}.p{part}{Path(ns.emit_object).suffix}")
        cmd += ["-c", "-o", str(out_path)]
    else:
        cmd += ["-c", "-o", ns._scratch_object(part)]
    cmd.append(ns.source)
    if ns.cfabric_args:
        cmd += ns.cfabric_args
    env = dict(os.environ)
    env["CF_RUST_PART_STATS"] = "1"
    try:
        proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              text=True, env=env, timeout=ns.timeout)
        rc = proc.returncode
        stderr = proc.stderr
    except subprocess.TimeoutExpired as exc:
        rc = 124
        stderr = (exc.stderr or "")
        if isinstance(stderr, bytes):
            stderr = stderr.decode(errors="replace")
    info = parse_stats(part, stderr)
    info["rc"] = rc
    info["cmd"] = cmd
    return info


def fmt_top(items: list[dict], top: int) -> str:
    if not items:
        return "-"
    ordered = sorted(items, key=lambda x: (-x["nodes"], x["idx"]))
    shown = ordered[:top]
    parts = []
    for fn in shown:
        est = fn["est"]
        ratio = f"/e{est}" if est else ""
        parts.append(f"{fn['name']}={fn['nodes']}{ratio}")
    if len(ordered) > len(shown):
        parts.append(f"+{len(ordered) - len(shown)} more")
    return ", ".join(parts)


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--cfabric")
    ap.add_argument("--crate-graph")
    ap.add_argument("--source", required=True)
    ap.add_argument("--parts", type=int, default=16)
    ap.add_argument("--part", action="append", type=int,
                    help="limit to specific partition index (repeatable)")
    ap.add_argument("--jobs", type=int, default=0,
                    help="parallel jobs (default: min(parts, 4))")
    ap.add_argument("--timeout", type=float, default=300.0)
    ap.add_argument("--top", type=int, default=5,
                    help="number of largest functions to show per partition")
    ap.add_argument("--emit-object",
                    help="write object files using this path as the stem")
    ap.add_argument("--json", action="store_true",
                    help="emit machine-readable JSON instead of a table")
    ap.add_argument("cfabric_args", nargs=argparse.REMAINDER,
                    help="extra cfabric flags (use -- before them)")
    ns = ap.parse_args(argv)
    cfabric = find_cfabric(ns.cfabric)
    total = ns.parts
    if total <= 0:
        raise SystemExit("rust_partition_stats: --parts must be positive")
    parts = ns.part if ns.part else list(range(total))
    for p in parts:
        if p < 0 or p >= total:
            raise SystemExit(f"rust_partition_stats: part {p} out of range 0..{total - 1}")
    jobs = ns.jobs if ns.jobs > 0 else min(len(parts), 4, os.cpu_count() or 1)
    scratch = None if ns.emit_object else tempfile.TemporaryDirectory(
        prefix="rust-part-stats-")
    if scratch is not None:
        out_dir = Path(scratch.name)
        ns._scratch_object = lambda part: out_dir / f"part{part}.o"
    results = []
    try:
        with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
            futs = [pool.submit(run_partition, cfabric, ns, p, total) for p in parts]
            for fut in concurrent.futures.as_completed(futs):
                results.append(fut.result())
    finally:
        if scratch is not None:
            scratch.cleanup()
    results.sort(key=lambda r: r["part"])

    for r in results:
        r["max_nodes"] = r["reported_nodes"]
        if r["max_nodes"] is None and r["functions"]:
            # Failed before writing the final line; report best known cumulative count.
            r["max_nodes"] = sum(fn["nodes"] for fn in r["functions"])
        r["top"] = sorted(r["functions"],
                          key=lambda x: (-x["nodes"], x["idx"]))

    if ns.json:
        print(json.dumps(results, indent=2))
    else:
        print(f"{'part':>4} {'rc':>3} {'nodes':>7} {'est':>8} {'funcs':>5}  top functions")
        total_nodes = 0
        failed = 0
        for r in results:
            nodes = r["reported_nodes"]
            if nodes is None:
                nodes = r["max_nodes"] or 0
            if r["rc"] != 0:
                failed += 1
            total_nodes += nodes if r["rc"] == 0 else 0
            est = r["plan_total"] if r["plan_total"] is not None else 0
            funcs = r["reported_funcs"]
            if funcs is None:
                funcs = len(r["functions"])
            print(f"{r['part']:>4} {r['rc']:>3} {nodes:>7} {est:>8} {funcs:>5}  "
                  f"{fmt_top(r['functions'], ns.top)}")
            if r["error"]:
                print(f"     error: {r['error']}")
        print(f"sweep: {len(results) - failed}/{len(results)} partitions passed, "
              f"completed node total={total_nodes}")
    return 0 if all(r["rc"] == 0 for r in results) else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
