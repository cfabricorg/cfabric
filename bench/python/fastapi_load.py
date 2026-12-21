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
NATIVE_PY = os.path.join(ROOT, "examples", "python", "native_http_server.py")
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

    cpy_port, cf_port, nat_port = 18001, 18002, 18003
    nat_bin = os.path.join(tempfile.gettempdir(), "cf_native_http_bench")
    subprocess.run([CFABRIC, "-o", nat_bin, NATIVE_PY], check=True)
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
    nat_proc = subprocess.Popen([nat_bin], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    try:
        if not wait_ready(cpy_port):
            raise RuntimeError("CPython FastAPI server failed to start")
        if not wait_ready(cf_port):
            raise RuntimeError("CFabric Hybrid FastAPI server failed to start")
        if not wait_ready(nat_port):
            raise RuntimeError("CFabric Native HTTP server failed to start")

        cases = [
            ("/health", 400, 1),
            ("/compute/prime/999983", 300, 1),
            ("/compute/collatz/837799", 300, 1),
            ("/compute/collatz_max/2000", 80, 1),
            ("/compute/prime_count/10000", 80, 1),
        ]

        lines = [
            "# 3-Way HTTP Load Matrix: CPython+FastAPI vs CFabric Hybrid+FastAPI vs Native CF_RT_GROUP_HTTP",
            "Servers: CPython 3.15 + fastapi 0.168.3 | CFabric Hybrid auto-JIT | 35 KB Native ARM64 HTTP/1.1",
            "",
            "| Endpoint | CPython+FastAPI RPS | Hybrid+FastAPI RPS | **Native HTTP RPS** | Native vs CPython | Native p50 | CPython p50 |",
            "| :--- | ---: | ---: | ---: | ---: | ---: | ---: |",
        ]
        for path, nreq, conc in cases:
            cp_rps, cp50, _, _, _ = run_load(cpy_port, path, nreq, conc)
            cf_rps, cf50, _, _, _ = run_load(cf_port, path, nreq, conc)
            na_rps, na50, _, _, _ = run_load(nat_port, path, nreq, conc)
            sp = na_rps / cp_rps if cp_rps > 0 else 0.0
            row = (
                f"| `{path}` | {cp_rps:,.0f} | {cf_rps:,.0f} | **{na_rps:,.0f}** | **{sp:.1f}×** | "
                f"**{na50:.3f}ms** | {cp50:.2f}ms |"
            )
            lines.append(row)
            print(row, flush=True)
    finally:
        for p in (cpy_proc, cf_proc, nat_proc):
            if p.poll() is None:
                p.terminate()
                try:
                    p.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    p.kill()
        if os.path.exists(nat_bin):
            os.remove(nat_bin)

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
