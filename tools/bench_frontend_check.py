#!/usr/bin/env python3
"""Measure staged frontend checks through cfabric.

Examples:
  python3 tools/bench_frontend_check.py
  python3 tools/bench_frontend_check.py --repeat 5 --filter-symbol main bench/rust/raytracer.rs
  python3 tools/bench_frontend_check.py --cfabric ./cfabric --json file.cpp
"""
import argparse
import json
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_CFABRIC = ROOT / "cfabric"


def make_fixture(directory: Path) -> Path:
    path = directory / "bench_frontend.rs"
    count = 1200
    lines = []
    for i in range(count):
        lines.append(
            f"fn item_{i}(x: i64) -> i64 {{ "
            f"let y = x.wrapping_add({i}); y.wrapping_mul(3).wrapping_add(1) }}\n"
        )
    lines.append("fn main() -> i32 { let _ = item_0(1); 0 }\n")
    path.write_text("".join(lines))
    return path


def run_once(cmd, allow_fail):
    start = time.perf_counter()
    res = subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
                         text=True)
    elapsed = time.perf_counter() - start
    if res.returncode != 0 and not allow_fail:
        raise SystemExit(
            f"command failed ({res.returncode}): {' '.join(map(str, cmd))}\n"
            f"{res.stderr[:2000]}"
        )
    return elapsed


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("files", nargs="*", help="source file(s); a synthetic Rust fixture is used when omitted")
    ap.add_argument("--cfabric", default=str(DEFAULT_CFABRIC))
    ap.add_argument("--repeat", type=int, default=3)
    ap.add_argument("--filter-symbol", default="main")
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--allow-fail", action="store_true")
    args = ap.parse_args()
    if args.repeat < 1:
        ap.error("--repeat must be >= 1")

    temp = None
    if args.files:
        files = args.files
    else:
        temp = tempfile.TemporaryDirectory()
        files = [str(make_fixture(Path(temp.name)))]

    cfabric = str(Path(args.cfabric).resolve())
    modes = [
        ("parse", ["--check-only", "--stop-after=parse"]),
        ("check", ["--check-only", "--stop-after=check"]),
        (f"check+filter:{args.filter_symbol}",
         ["--check-only", "--stop-after=check",
          f"--filter-symbol={args.filter_symbol}"]),
        ("lower", ["--stop-after=lower"]),
    ]
    results = []
    try:
        for name, flags in modes:
            cmd = [cfabric, *flags, *files]
            samples = [run_once(cmd, args.allow_fail) for _ in range(args.repeat)]
            results.append({
                "mode": name,
                "median_ms": round(statistics.median(samples) * 1000.0, 3),
                "samples_ms": [round(s * 1000.0, 3) for s in samples],
            })
    finally:
        if temp is not None:
            temp.cleanup()

    check_ms = next(r["median_ms"] for r in results if r["mode"] == "check")
    for r in results:
        r["relative_to_check"] = round(r["median_ms"] / check_ms, 3) if check_ms else None
    if args.json:
        print(json.dumps({"files": files, "repeat": args.repeat, "results": results}, indent=2))
    else:
        print(f"files={len(files)} repeat={args.repeat}")
        print(f"{'mode':28} {'median_ms':>10} {'vs_check':>9}")
        for r in results:
            rel = "1.000" if r["relative_to_check"] is None else f"{r['relative_to_check']:.3f}"
            print(f"{r['mode']:28} {r['median_ms']:10.3f} {rel:>9}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
