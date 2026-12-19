#!/usr/bin/env python3
"""Differential correctness + compile/runtime/size benchmark: CFabric Rust vs rustc."""

import argparse
import os
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
CF = os.path.join(ROOT, "cfabric")
BENCH_DIR = os.path.join(ROOT, "bench", "rust")
WORKLOADS = ["crc32.rs", "chacha20.rs", "bf.rs", "fnv1a.rs", "adler32.rs", "sha256.rs", "micro_grep.rs", "lz77_mini.rs", "base64.rs", "md5.rs", "quicksort.rs", "le_codec.rs", "siphash.rs", "poly1305.rs", "xoshiro256.rs"]


def time_cmd(cmd, repeats, warmup=0):
    for _ in range(warmup):
        subprocess.run(cmd, capture_output=True, text=True)
    times = []
    out = None
    for _ in range(repeats):
        t0 = time.perf_counter()
        res = subprocess.run(cmd, capture_output=True, text=True)
        t1 = time.perf_counter()
        if res.returncode != 0:
            raise RuntimeError(f"command failed: {' '.join(cmd)}\n{res.stderr}")
        times.append((t1 - t0) * 1000.0)
        out = res.stdout.strip()
    return statistics.median(times), min(times), out


def check_verilog(src_path, tmp):
    verilator = shutil.which("verilator")
    yosys = shutil.which("yosys")
    out_v = os.path.join(tmp, os.path.basename(src_path).replace(".rs", ".v"))
    res = subprocess.run([CF, "--verilog", "-o", out_v, src_path], capture_output=True, text=True)
    if res.returncode != 0:
        return f"FAIL (--verilog): {res.stderr.strip()}"
    if verilator:
        vr = subprocess.run(
            [verilator, "--lint-only", "-Wno-WIDTHEXPAND", "-Wno-WIDTHTRUNC", "-Wno-MULTITOP", out_v],
            capture_output=True, text=True,
        )
        if vr.returncode != 0:
            return f"FAIL (verilator): {vr.stderr.strip()[:120]}"
    if yosys:
        yr = subprocess.run(
            [yosys, "-q", "-p", f"read_verilog {out_v}; proc; check"],
            capture_output=True, text=True,
        )
        if yr.returncode != 0:
            return f"FAIL (yosys): {yr.stderr.strip()[:120]}"
    return f"OK ({os.path.getsize(out_v)}B)"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--repeats", type=int, default=5)
    ap.add_argument("--verilog", action="store_true")
    args = ap.parse_args()

    rustc = shutil.which("rustc")
    if not rustc:
        print("rustc not found on PATH", file=sys.stderr)
        return 1

    print("| Workload | Output | cfabric compile | rustc -O0 compile | rustc -O compile | cfabric run | rustc -O run | run ratio (cf/rsO) | cf bin | rsO bin |" + (" Verilog |" if args.verilog else ""))
    print("| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |" + (" :--- |" if args.verilog else ""))

    with tempfile.TemporaryDirectory() as tmp:
        for name in WORKLOADS:
            src = os.path.join(BENCH_DIR, name)
            bin_cf = os.path.join(tmp, name + ".cf")
            bin_rs0 = os.path.join(tmp, name + ".rs0")
            bin_rsO = os.path.join(tmp, name + ".rsO")

            cf_comp_med, _, _ = time_cmd([CF, "-o", bin_cf, src], args.repeats)
            rs0_comp_med, _, _ = time_cmd([rustc, "-C", "opt-level=0", "-C", "overflow-checks=no", "-o", bin_rs0, src], args.repeats)
            rsO_comp_med, _, _ = time_cmd([rustc, "-O", "-C", "overflow-checks=no", "-o", bin_rsO, src], args.repeats)

            cf_run_med, _, cf_out = time_cmd([bin_cf], args.repeats, warmup=1)
            _, _, rs0_out = time_cmd([bin_rs0], 1, warmup=1)
            rsO_run_med, _, rsO_out = time_cmd([bin_rsO], args.repeats, warmup=1)

            # Differential JIT check too
            jit_res = subprocess.run([CF, src], capture_output=True, text=True)
            assert jit_res.returncode == 0, f"cfabric JIT failed on {name}:\n{jit_res.stderr}"
            jit_out = jit_res.stdout.strip()

            assert cf_out == rsO_out == rs0_out == jit_out, (
                f"mismatch on {name}: cf={cf_out!r} jit={jit_out!r} rs0={rs0_out!r} rsO={rsO_out!r}"
            )

            cf_size = os.path.getsize(bin_cf)
            rsO_size = os.path.getsize(bin_rsO)
            run_ratio = cf_run_med / rsO_run_med if rsO_run_med > 0 else 0.0
            row = (
                f"| `{name}` | `{cf_out}` | {cf_comp_med:.1f} ms | {rs0_comp_med:.1f} ms | "
                f"{rsO_comp_med:.1f} ms | {cf_run_med:.1f} ms | {rsO_run_med:.1f} ms | "
                f"{run_ratio:.2f}x | {cf_size // 1024} KB | {rsO_size // 1024} KB |"
            )
            if args.verilog:
                row += f" {check_verilog(src, tmp)} |"
            print(row)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
