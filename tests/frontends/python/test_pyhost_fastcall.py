#!/usr/bin/env python3
"""Regression tests for pyhost METH_FASTCALL trampoline, float64 ABI, and cost gate."""
import math
import os
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")

TEST_PY = r"""
import math, _cfabric_native as _cfn

def fib(n):
    if n < 2:
        return n
    return fib(n - 1) + fib(n - 2)

def harmonic(n):
    s = 0.0
    i = 1
    while i <= n:
        s = s + 1.0 / i
        i += 1
    return s

def lerp(a: float, b: float, t: float) -> float:
    return a + (b - a) * t

def dist2(x: float, y: float) -> float:
    return math.sqrt(x * x + y * y)

def scale_int_flt(n: int, k: float) -> float:
    return n * k

def sum4(a, b, c, d):
    s = 0
    for _ in range(a):
        s = s + b + c + d
    return s

def is_prime_cg(n):
    if n < 2:
        return 0
    if n == 2:
        return 1
    if n % 2 == 0:
        return 0
    d = 3
    while d * d <= n:
        if n % d == 0:
            return 0
        d += 2
    return 1

def prime_count_cg(limit):
    cnt = 0
    n = 2
    while n <= limit:
        cnt += is_prime_cg(n)
        n += 1
    return cnt

def cfabric_run():
    global lerp, dist2, scale_int_flt

    # Cost gate: non-loop helpers skipped by default
    assert not _cfn.is_native(lerp), "lerp should be skipped by loop/recursion cost gate"
    assert not _cfn.is_native(dist2), "dist2 should be skipped by loop/recursion cost gate"

    # Self-recursion gate: fib compiled automatically
    assert _cfn.is_native(fib), "fib should be auto-JIT'd via self-recursion gate"
    assert type(fib).__name__ == "builtin_function_or_method"
    assert fib(25) == 75025

    # float64 return from int loop
    assert _cfn.is_native(harmonic)
    exp_h = sum(1.0 / i for i in range(1, 1001))
    assert abs(harmonic(1000) - exp_h) < 1e-11

    # Arity 4 int loop via METH_FASTCALL
    assert _cfn.is_native(sum4)
    assert type(sum4).__name__ == "builtin_function_or_method"
    assert sum4(10, 1, 2, 3) == 60

    # Explicit opt-in for trivial helpers + METH_FASTCALL check
    l2 = _cfn.jit_compile(lerp, allow_trivial=True)
    d2 = _cfn.jit_compile(dist2, allow_trivial=True)
    sc = _cfn.jit_compile(scale_int_flt, allow_trivial=True)
    assert l2 is not None and d2 is not None and sc is not None
    lerp, dist2, scale_int_flt = l2, d2, sc
    assert type(lerp).__name__ == "builtin_function_or_method"
    assert type(dist2).__name__ == "builtin_function_or_method"
    assert type(scale_int_flt).__name__ == "builtin_function_or_method"

    assert abs(lerp(1.5, 5.5, 0.25) - 2.5) < 1e-12
    assert abs(lerp(1, 5, 0.5) - 3.0) < 1e-12
    # Non-scalar fallback to original Python
    assert lerp(1 + 2j, 3 + 4j, 0.5) == (2 + 3j)
    assert abs(dist2(3.0, 4.0) - 5.0) < 1e-12
    assert abs(scale_int_flt(5, 2.5) - 12.5) < 1e-12
    assert abs(scale_int_flt(5, 3) - 15.0) < 1e-12

    # Pure same-module call-graph compilation (prime_count_cg -> is_prime_cg)
    assert _cfn.is_native(prime_count_cg), "prime_count_cg should compile via call-graph JIT"
    assert prime_count_cg(1000) == 168

    print("PASS pyhost_fastcall")
"""


def main():
    with tempfile.NamedTemporaryFile("w", suffix=".py", delete=False) as tf:
        tf.write(TEST_PY)
        path = tf.name
    try:
        r = subprocess.run(
            [CFABRIC, "--py-hybrid", "--py-jit-stats", path],
            capture_output=True, text=True, check=False,
        )
        if r.returncode != 0 or "PASS pyhost_fastcall" not in r.stdout:
            print(r.stdout)
            print(r.stderr, file=sys.stderr)
            raise SystemExit(1)
        if "fallback=0" not in r.stderr:
            print("Expected fallback=0, got:", r.stderr, file=sys.stderr)
            raise SystemExit(1)
        print("PASS: test_pyhost_fastcall")
    finally:
        if os.path.exists(path):
            os.unlink(path)


if __name__ == "__main__":
    main()
