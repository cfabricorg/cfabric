#!/usr/bin/env python3
"""Security hardening regression tests for pyhost and CF_RT_GROUP_HTTP."""
import os
import socket
import subprocess
import sys
import tempfile
import threading
import time

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CF = os.path.join(REPO, "cfabric")


def run_hybrid(code, extra_args=()):
    with tempfile.NamedTemporaryFile("w", suffix=".py", delete=False) as f:
        f.write(code)
        path = f.name
    try:
        res = subprocess.run(
            [CF, "--py-hybrid", "--py-jit-stats", *extra_args, path],
            capture_output=True,
            text=True,
            timeout=30,
        )
        return res.returncode, res.stdout, res.stderr
    finally:
        os.unlink(path)


def test_pylong_overflow_fallback():
    code = """def add_loop(x, n):
    acc = x
    i = 0
    while i < n:
        acc += 1
        i += 1
    return acc

big = 1 << 80
neg = -(1 << 80)
assert add_loop(5, 3) == 8
assert add_loop(big, 3) == big + 3
assert add_loop(neg, 3) == neg + 3
print("OK_OVERFLOW")
"""
    rc, out, err = run_hybrid(code)
    assert rc == 0, f"rc={rc}\nstdout={out}\nstderr={err}"
    assert "OK_OVERFLOW" in out, out
    assert "compiled=1" in err, err


def test_raise_guard_int_mixed_and_float():
    code = """def guarded_int(n):
    if n < 0:
        raise ValueError("neg_int")
    r = 1
    i = 2
    while i <= n:
        r *= i
        i += 1
    return r

def guarded_mixed(x, n):
    if n < 0:
        raise ValueError("neg_mixed")
    s = 0
    i = 0
    while i < n:
        if x > 0.0:
            s += 1
        i += 1
    return s

def guarded_float(n):
    if n < 0:
        raise ValueError("neg_float")
    s = 0.0
    i = 1
    while i <= n:
        s += 1.0 / i
        i += 1
    return s

assert guarded_int(5) == 120
assert guarded_mixed(1.5, 4) == 4
assert round(guarded_float(4), 6) == round(1.0 + 0.5 + 1.0/3.0 + 0.25, 6)

for fn, args, msg in [
    (guarded_int, (-1,), "neg_int"),
    (guarded_mixed, (1.5, -1), "neg_mixed"),
    (guarded_float, (-1,), "neg_float"),
]:
    try:
        fn(*args)
        raise AssertionError(f"{fn.__name__} did not raise")
    except ValueError as e:
        assert str(e) == msg, f"{fn.__name__}: got {e!r}, expected {msg!r}"

print("OK_GUARDS")
"""
    rc, out, err = run_hybrid(code)
    assert rc == 0, f"rc={rc}\nstdout={out}\nstderr={err}"
    assert "OK_GUARDS" in out, out


def test_security_module_denylist():
    code = """import hmac, hashlib, secrets, decimal
import _cfabric_native as cfn
for mod in (hmac, hashlib, secrets, decimal):
    for k, v in mod.__dict__.items():
        assert not cfn.is_native(v), f"{mod.__name__}.{k} must not be JIT-compiled"
print("OK_DENYLIST")
"""
    rc, out, err = run_hybrid(code, extra_args=("--py-jit-all", "--py-jit-threshold=1"))
    assert rc == 0, f"rc={rc}\nstdout={out}\nstderr={err}"
    assert "OK_DENYLIST" in out, out


def test_http_smuggling_and_limits():
    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sock.bind(("127.0.0.1", 0))
    port = sock.getsockname()[1]
    sock.close()

    server_src = f"""def health(arg: str) -> str:
    return '{{"ok":true}}'

def main() -> int:
    app = cf_http.app()
    cf_http.route(app, "GET", "/health", health)
    cf_http.serve(app, {port}, 5)
    return 0

if __name__ == "__main__":
    main()
"""
    with tempfile.TemporaryDirectory() as td:
        spath = os.path.join(td, "srv.py")
        exe = os.path.join(td, "srv")
        with open(spath, "w") as f:
            f.write(server_src)
        subprocess.check_call([CF, "-o", exe, spath])
        proc = subprocess.Popen([exe], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            for _ in range(50):
                try:
                    s = socket.create_connection(("127.0.0.1", port), timeout=0.5)
                    break
                except OSError:
                    time.sleep(0.05)
            else:
                proc.kill()
                raise AssertionError(f"HTTP server failed to start: {proc.stderr.read()}")

            def send_raw(payload: bytes) -> str:
                with socket.create_connection(("127.0.0.1", port), timeout=2.0) as c:
                    c.sendall(payload)
                    data = b""
                    while True:
                        chunk = c.recv(4096)
                        if not chunk:
                            break
                        data += chunk
                        if b"Content-Length:" in data and b"\r\n\r\n" in data:
                            break
                    return data.decode("latin1")

            # 1. Valid request on first socket
            s.sendall(b"GET /health HTTP/1.1\r\nHost: localhost\r\n\r\n")
            r1 = s.recv(4096).decode("latin1")
            s.close()
            assert r1.startswith("HTTP/1.1 200 OK"), r1

            # 2. Missing \r\n\r\n terminator -> 400
            r2 = send_raw(b"GET /health HTTP/1.1\r\nHost: x\r\n")
            assert r2.startswith("HTTP/1.1 400 Bad Request"), r2

            # 3. Duplicate Content-Length -> 400
            r3 = send_raw(
                b"GET /health HTTP/1.1\r\nHost: x\r\nContent-Length: 0\r\nContent-Length: 0\r\n\r\n"
            )
            assert r3.startswith("HTTP/1.1 400 Bad Request"), r3

            # 4. CL + TE smuggling probe -> 400
            r4 = send_raw(
                b"GET /health HTTP/1.1\r\nHost: x\r\nContent-Length: 4\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n"
            )
            assert r4.startswith("HTTP/1.1 400 Bad Request"), r4

            # 5. Oversized Content-Length -> 413
            r5 = send_raw(
                b"GET /health HTTP/1.1\r\nHost: x\r\nContent-Length: 999999\r\n\r\n"
            )
            assert r5.startswith("HTTP/1.1 413 Payload Too Large"), r5

            proc.wait(timeout=5)
            assert proc.returncode == 0, proc.stderr.read()
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=3)


if __name__ == "__main__":
    test_pylong_overflow_fallback()
    print("PASS test_pylong_overflow_fallback")
    test_raise_guard_int_mixed_and_float()
    print("PASS test_raise_guard_int_mixed_and_float")
    test_security_module_denylist()
    print("PASS test_security_module_denylist")
    test_http_smuggling_and_limits()
    print("PASS test_http_smuggling_and_limits")
    print("PASS: all security hardening tests passed")
