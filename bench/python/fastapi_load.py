#!/usr/bin/env python3
"""Real HTTP load benchmark comparing CPython + FastAPI vs CFabric Hybrid (auto-JIT) + FastAPI."""
import argparse
import concurrent.futures
import http.client
import os
import statistics
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
APP_DIR = os.path.join(ROOT, "examples", "cfpkg-fastapi-hybrid")
APP_PY = os.path.join(APP_DIR, "src", "app.py")
VENV_PY = os.path.join(APP_DIR, ".venv", "bin", "python3")
SITE_PKGS = os.path.join(APP_DIR, ".venv", "lib", "python3.15", "site-packages")
CFABRIC = os.path.join(ROOT, "cfabric")


def wait_ready(port, timeout_s=15.0):
    deadline = time.time() + timeout_s
    while time.time() < deadline:
        try:
            conn = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
            conn.request("GET", "/health")
            r = conn.getresponse()
            r.read()
            conn.close()
            if r.status == 200:
                return True
        except OSError:
            time.sleep(0.1)
    return False


def worker_requests(port, path, count):
    latencies = []
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=30)
    last_body = None
    try:
        for _ in range(count):
            t0 = time.perf_counter()
            conn.request("GET", path)
            r = conn.getresponse()
            body = r.read()
            dt_ms = (time.perf_counter() - t0) * 1000.0
            if r.status != 200:
                raise RuntimeError(f"HTTP {r.status} on {path}: {body!r}")
            latencies.append(dt_ms)
            last_body = body
    finally:
        conn.close()
    return latencies, last_body


def run_load(port, path, total_reqs, concurrency, warmup=10):
    # Warmup
    worker_requests(port, path, warmup)
    per = max(1, total_reqs // concurrency)
    actual = per * concurrency
    t0 = time.perf_counter()
    lats = []
    last_body = None
    with concurrent.futures.ThreadPoolExecutor(max_workers=concurrency) as ex:
        futs = [ex.submit(worker_requests, port, path, per) for _ in range(concurrency)]
        for f in futs:
            wl, b = f.result()
            lats.extend(wl)
            last_body = b
    wall_s = time.perf_counter() - t0
    lats.sort()
    p50 = lats[int(0.50 * (len(lats) - 1))]
    p95 = lats[int(0.95 * (len(lats) - 1))]
    p99 = lats[int(0.99 * (len(lats) - 1))]
    rps = actual / wall_s if wall_s > 0 else 0.0
    return rps, p50, p95, p99, last_body


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--save", type=str, default=os.path.join(HERE, "fastapi_results.txt"))
    args = ap.parse_args()

    cpy_port, cf_port = 18001, 18002
    cpy_cmd = [VENV_PY, APP_PY, "--serve", str(cpy_port)]
    cf_cmd = [
        CFABRIC, "--py-hybrid",
        "--py-site-packages", SITE_PKGS,
        "--py-jit-threshold", "1",
        "--py-jit-stats",
        APP_PY, "--serve", str(cf_port),
    ]

    cpy_err = tempfile.TemporaryFile("w+")
    cf_err = tempfile.TemporaryFile("w+")
    cpy_proc = subprocess.Popen(cpy_cmd, stdout=subprocess.DEVNULL, stderr=cpy_err, text=True)
    cf_proc = subprocess.Popen(cf_cmd, stdout=subprocess.DEVNULL, stderr=cf_err, text=True)

    try:
        if not wait_ready(cpy_port):
            raise RuntimeError("CPython FastAPI server failed to start")
        if not wait_ready(cf_port):
            raise RuntimeError("CFabric Hybrid FastAPI server failed to start")

        cases = [
            ("/health", 400, 1),
            ("/health", 400, 8),
            ("/compute/prime/999983", 300, 1),
            ("/compute/collatz/837799", 300, 1),
            ("/compute/collatz_max/2000", 80, 1),
            ("/compute/collatz_max/2000", 80, 8),
            ("/compute/prime_count/10000", 80, 1),
            ("/compute/prime_count/10000", 80, 8),
        ]

        lines = [
            "# FastAPI Load Matrix: CPython 3.15 vs CFabric Hybrid (auto-JIT ARM64)",
            "Server: real PyPI fastapi 0.168.3 + pydantic 2.14.4 + uvicorn 0.58.0",
            "",
            "| Endpoint | C | CPython RPS | CFabric RPS | Speedup | CPython p50 | CFabric p50 | CPython p99 | CFabric p99 |",
            "| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |",
        ]
        for path, nreq, conc in cases:
            cp_rps, cp50, _, cp99, cp_body = run_load(cpy_port, path, nreq, conc)
            cf_rps, cf50, _, cf99, cf_body = run_load(cf_port, path, nreq, conc)
            if cp_body != cf_body:
                print(f"MISMATCH {path}: cpy={cp_body!r} cf={cf_body!r}", file=sys.stderr)
            sp = cf_rps / cp_rps if cp_rps > 0 else 0.0
            row = (
                f"| `{path}` | {conc} | {cp_rps:,.0f} | {cf_rps:,.0f} | **{sp:.2f}×** | "
                f"{cp50:.2f}ms | {cf50:.2f}ms | {cp99:.2f}ms | {cf99:.2f}ms |"
            )
            lines.append(row)
            print(row, flush=True)
    finally:
        for p in (cpy_proc, cf_proc):
            if p.poll() is None:
                p.terminate()
                try:
                    p.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    p.kill()

    cf_err.seek(0)
    cf_stderr = cf_err.read()
    cpy_err.close()
    cf_err.close()
    jit_lines = [ln for ln in cf_stderr.splitlines() if "[cfabric py-jit]" in ln]
    if jit_lines:
        lines.append("")
        lines.extend(jit_lines)
        for ln in jit_lines:
            print(ln)

    if args.save:
        with open(args.save, "w", encoding="utf-8") as f:
            f.write("\n".join(lines) + "\n")


if __name__ == "__main__":
    main()
