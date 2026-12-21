#!/usr/bin/env python3
"""Production feature regression tests (Phases 1-4):
- Phase 1: CFABRIC_PY_JIT=0 kill-switch, --py-jit-allowlist, --py-jit-stats-json, overflow_fallbacks
- Phase 2: PEP 669 sys.monitoring runtime hot-function auto-JIT (lazy import + threshold)
- Phase 3: --py-build-ext ahead-of-time C-extension builder (.so importable from stock CPython)
- Phase 4: PyUnicode_* fastcall ABI readiness (make_str_fastcall exposed & non-null)
"""
import json
import os
import subprocess
import sys
import tempfile
import types

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CF = os.path.join(REPO, "cfabric")


def run_hybrid(code, extra_args=(), env_extra=None):
    env = os.environ.copy()
    if env_extra:
        env.update(env_extra)
    with tempfile.NamedTemporaryFile("w", suffix=".py", delete=False) as f:
        f.write(code)
        path = f.name
    try:
        res = subprocess.run(
            [CF, "--py-hybrid", *extra_args, path],
            capture_output=True,
            text=True,
            env=env,
            timeout=30,
        )
        return res.returncode, res.stdout, res.stderr
    finally:
        os.unlink(path)


def test_kill_switch():
    code = """def hot(n):
    s = 0
    i = 0
    while i < n:
        s += i
        i += 1
    return s

assert hot(10) == 45
print("OK_KILLSWITCH")
"""
    rc, out, err = run_hybrid(code, extra_args=("--py-jit-stats-json",), env_extra={"CFABRIC_PY_JIT": "0"})
    assert rc == 0, f"rc={rc}\nout={out}\nerr={err}"
    assert "OK_KILLSWITCH" in out
    assert err.strip() == "", f"expected no JIT stats when CFABRIC_PY_JIT=0, got: {err!r}"


def test_allowlist_and_json_stats():
    with tempfile.TemporaryDirectory() as td:
        with open(os.path.join(td, "allowed_mod.py"), "w") as f:
            f.write("""def acc_ok(n):
    s = 0
    i = 0
    while i < n:
        s += i
        i += 1
    return s
""")
        with open(os.path.join(td, "blocked_mod.py"), "w") as f:
            f.write("""def acc_no(n):
    s = 0
    i = 0
    while i < n:
        s += i
        i += 1
    return s
""")
        driver = os.path.join(td, "drv.py")
        with open(driver, "w") as f:
            f.write("""import allowed_mod, blocked_mod, hmac
import _cfabric_native as cfn
assert allowed_mod.acc_ok(10) == 45
assert blocked_mod.acc_no(10) == 45
print("OK_ALLOW")
""")
        res = subprocess.run(
            [CF, "--py-hybrid", "--py-jit-allowlist=allowed_mod,hmac", "--py-jit-stats-json", driver],
            capture_output=True, text=True, timeout=30,
        )
        assert res.returncode == 0, f"rc={res.returncode}\nout={res.stdout}\nerr={res.stderr}"
        assert "OK_ALLOW" in res.stdout
        stats = json.loads(res.stderr.strip().splitlines()[-1])
        for key in ("eligible", "compiled", "hot_promoted", "skipped_dynamic", "fallback", "overflow_fallbacks", "compile_ms", "fns"):
            assert key in stats, f"missing {key} in {stats}"
        assert any("allowed_mod.acc_ok" in n for n in stats["fns"]), stats
        assert not any("blocked_mod.acc_no" in n for n in stats["fns"]), stats
        assert not any(n.startswith("hmac.") for n in stats["fns"]), stats


def test_overflow_counter_in_json():
    code = """def add_loop(x, n):
    acc = x
    i = 0
    while i < n:
        acc += 1
        i += 1
    return acc

def cfabric_run():
    assert add_loop(1 << 80, 2) == (1 << 80) + 2
    print("OK_OVF")
"""
    rc, out, err = run_hybrid(code, extra_args=("--py-jit-stats-json",))
    assert rc == 0, f"rc={rc}\nout={out}\nerr={err}"
    stats = json.loads(err.strip().splitlines()[-1])
    assert stats["overflow_fallbacks"] >= 1, stats


def test_runtime_hot_jit_lazy_import():
    with tempfile.TemporaryDirectory() as td:
        with open(os.path.join(td, "lazy_kern.py"), "w") as f:
            f.write("""def hot_sum(n):
    s = 0
    i = 0
    while i < n:
        s += i
        i += 1
    return s

def cold_sum(n):
    s = 0
    i = 0
    while i < n:
        s += i
        i += 1
    return s
""")
        driver = os.path.join(td, "drv.py")
        with open(driver, "w") as f:
            f.write("""import importlib
import _cfabric_native as cfn

def run():
    m = importlib.import_module('lazy_kern')
    # Call cold_sum only twice (< threshold 5)
    assert m.cold_sum(5) == 10
    assert m.cold_sum(5) == 10
    # Call hot_sum 8 times (>= threshold 5)
    for _ in range(8):
        assert m.hot_sum(10) == 45
    assert cfn.is_native(m.hot_sum), "hot_sum should be promoted at runtime"
    assert not cfn.is_native(m.cold_sum), "cold_sum should stay cold"
    print("OK_HOT_JIT")

run()
""")
        res = subprocess.run(
            [CF, "--py-hybrid", "--py-jit-threshold=5", "--py-jit-stats-json", driver],
            capture_output=True, text=True, timeout=30,
        )
        assert res.returncode == 0, f"rc={res.returncode}\nout={res.stdout}\nerr={res.stderr}"
        assert "OK_HOT_JIT" in res.stdout
        stats = json.loads(res.stderr.strip().splitlines()[-1])
        assert stats["hot_promoted"] >= 1, stats


def test_build_ext_aot():
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "kernels.py")
        so = os.path.join(td, "kernels.so")
        with open(src, "w") as f:
            f.write("""def sum_to(n: int) -> int:
    s = 0
    i = 0
    while i <= n:
        s += i
        i += 1
    return s

def add_f(a: float, b: float) -> float:
    return a + b
""")
        bld = subprocess.run([CF, "--py-build-ext", "-o", so, src], capture_output=True, text=True, timeout=30)
        assert bld.returncode == 0, f"build-ext failed:\n{bld.stderr}"
        assert os.path.isfile(so), "missing .so output"

        chk = subprocess.run(
            [
                sys.executable, "-c",
                f"import sys, types; sys.path.insert(0, {td!r}); import kernels; "
                "assert type(kernels.sum_to) is types.BuiltinFunctionType; "
                "assert kernels.sum_to(100) == 5050; "
                "assert abs(kernels.add_f(1.5, 2.25) - 3.75) < 1e-12; "
                "print('OK_EXT')"
            ],
            capture_output=True, text=True, timeout=30,
        )
        assert chk.returncode == 0, f"import check failed:\nout={chk.stdout}\nerr={chk.stderr}"
        assert "OK_EXT" in chk.stdout


def test_unicode_abi_ready():
    code = """import _cfabric_native as cfn
assert cfn.make_str_fastcall is not None
print("OK_UNI")
"""
    rc, out, err = run_hybrid(code)
    assert rc == 0, f"rc={rc}\nout={out}\nerr={err}"
    assert "OK_UNI" in out


def test_build_ext_bench_modules():
    names = ("collatz", "fib_rec", "gcd_sum", "harmonic", "mandelbrot",
             "pi_leibniz", "sieve_count", "sin_sum", "sqrt_sum", "sum_sq")
    with tempfile.TemporaryDirectory() as td:
        for name in names:
            src = os.path.join(REPO, "bench", "python", f"{name}.py")
            so = os.path.join(td, f"{name}.so")
            bld = subprocess.run([CF, "--py-build-ext", "-o", so, src], capture_output=True, text=True, timeout=30)
            assert bld.returncode == 0, f"{name}: build-ext failed:\n{bld.stderr}"
            chk = subprocess.run(
                [
                    sys.executable, "-c",
                    f"import importlib.util, types\n"
                    f"sp_py = importlib.util.spec_from_file_location('py_{name}', {src!r})\n"
                    f"m_py = importlib.util.module_from_spec(sp_py); sp_py.loader.exec_module(m_py)\n"
                    f"sp_so = importlib.util.spec_from_file_location({name!r}, {so!r})\n"
                    f"m_so = importlib.util.module_from_spec(sp_so); sp_so.loader.exec_module(m_so)\n"
                    f"assert type(m_so.run) is types.BuiltinFunctionType\n"
                    f"a, b = m_py.run(), m_so.run()\n"
                    f"ok = (a == b) if isinstance(a, int) else abs(a - b) < 1e-6 * max(1.0, abs(a))\n"
                    f"assert ok, f'{name}: {{a}} != {{b}}'\n"
                ],
                capture_output=True, text=True, timeout=30,
            )
            assert chk.returncode == 0, f"{name}: parity failed:\n{chk.stderr}"


if __name__ == "__main__":
    for fn in (
        test_kill_switch,
        test_allowlist_and_json_stats,
        test_overflow_counter_in_json,
        test_runtime_hot_jit_lazy_import,
        test_build_ext_aot,
        test_build_ext_bench_modules,
        test_unicode_abi_ready,
    ):
        fn()
        print(f"PASS {fn.__name__}")
    print("PASS: all production feature tests passed")
