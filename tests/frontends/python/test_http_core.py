#!/usr/bin/env python3
"""Regression tests for shared CF_RT_GROUP_HTTP CORE runtime (Python + TypeScript)."""
import http.client
import os
import subprocess
import sys
import tempfile
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")
NATIVE_PY = os.path.join(ROOT, "examples", "python", "native_http_server.py")


def test_python_helpers():
    code = (
        "import cf_http\n"
        'print(cf_http.route_match("/items/{id}", "/items/42"))\n'
        'print(cf_http.route_match("/items/{id}", "/users/42"))\n'
        'print(cf_http.query_get("/search?q=cfabric&n=42", "q"))\n'
        'print(cf_http.query_get("/search?q=cfabric&n=42", "n"))\n'
    )
    with tempfile.NamedTemporaryFile("w", suffix=".py", delete=False) as tf:
        tf.write(code)
        p = tf.name
    try:
        out = subprocess.check_output([CFABRIC, p], text=True).strip().splitlines()
        assert out == ["1", "0", "cfabric", "42"], f"unexpected Python cf_http output: {out}"
        print("PASS http_core (Python helpers)")
    finally:
        os.unlink(p)


def test_ts_helpers():
    code = (
        'console.log(cf_http.route_match("/items/{id}", "/items/42"));\n'
        'console.log(cf_http.route_match("/items/{id}", "/users/42"));\n'
        'console.log(cf_http.query_get("/search?q=cfabric&n=42", "q"));\n'
        'console.log(cf_http.query_get("/search?q=cfabric&n=42", "n"));\n'
    )
    with tempfile.NamedTemporaryFile("w", suffix=".ts", delete=False) as tf:
        tf.write(code)
        p = tf.name
    try:
        out = subprocess.check_output([CFABRIC, p], text=True).strip().splitlines()
        assert out == ["1", "0", "cfabric", "42"], f"unexpected TS cf_http output: {out}"
        print("PASS http_core (TypeScript reuse)")
    finally:
        os.unlink(p)


def test_live_server():
    with tempfile.TemporaryDirectory() as td:
        exe = os.path.join(td, "http_srv")
        subprocess.check_call([CFABRIC, "-o", exe, NATIVE_PY])
        srv = subprocess.Popen([exe])
        try:
            time.sleep(0.3)
            c = http.client.HTTPConnection("127.0.0.1", 18003, timeout=5)
            c.request("GET", "/health")
            r = c.getresponse()
            body = r.read().decode()
            assert r.status == 200 and '"status":"ok"' in body, f"health failed: {r.status} {body}"

            c.request("POST", "/echo", body='{"ok":true}', headers={"Content-Type": "application/json"})
            r = c.getresponse()
            ebody = r.read().decode()
            assert r.status == 200 and ebody == '{"echo":{"ok":true}}', f"echo failed: {r.status} {ebody}"

            c.request("GET", "/missing")
            r = c.getresponse()
            r.read()
            assert r.status == 404, f"expected 404 got {r.status}"
            c.close()
            print("PASS http_core (live poll() server GET/POST/404)")
        finally:
            srv.terminate()
            srv.wait(timeout=3)


def main():
    test_python_helpers()
    test_ts_helpers()
    test_live_server()
    print("PASS: all shared CF_RT_GROUP_HTTP tests passed")


if __name__ == "__main__":
    main()
