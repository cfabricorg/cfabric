#!/usr/bin/env python3
"""Multi-language Python extension builder tests (--py-build-ext / --build-py-ext).

Each frontend compiles a small module of scalar functions to a standalone
Stable-ABI CPython extension, which is then imported into stock Python.
Frontends disabled in the current build are skipped.
"""
import importlib
import os
import subprocess
import sys
import tempfile
import types

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CF = os.path.join(REPO, "cfabric")

CASES = [
    {
        "name": "cfx_c",
        "file": "cfx_c.c",
        "source": """
#include <stdint.h>
int64_t cfx_c_add(int64_t a, int64_t b) { return a + b; }
double cfx_c_scale(double x, double k) { return x * k; }
uint32_t cfx_c_u32(uint32_t a, uint32_t b) { return a + b; }
void cfx_c_noop(void) {}
static int64_t cfx_c_hidden(int64_t x) { return x; }
""",
        "exports": {"cfx_c_add", "cfx_c_scale", "cfx_c_u32", "cfx_c_noop"},
        "calls": [
            ("cfx_c_add", (2, 3), 5),
            ("cfx_c_add", (2**40, 5), 2**40 + 5),
            ("cfx_c_scale", (2.0, 3.5), 7.0),
            ("cfx_c_u32", (2**31, 2**31 + 3), 3),
            ("cfx_c_noop", (), None),
        ],
    },
    {
        "name": "cfx_vala",
        "file": "cfx_vala.vala",
        "source": """
int cfx_vala_add (int a, int b) { return a + b; }
double cfx_vala_scale (double x, double k) { return x * k; }
private int cfx_vala_hidden (int x) { return x; }
""",
        "exports": {"cfx_vala_add", "cfx_vala_scale"},
        "calls": [
            ("cfx_vala_add", (2, 3), 5),
            ("cfx_vala_scale", (2.0, 3.5), 7.0),
        ],
    },
    {
        "name": "cfx_ts",
        "file": "cfx_ts.ts",
        "source": """
export function cfx_ts_add(a: number, b: number): number { return a + b; }
export function cfx_ts_fib(n: number): number {
    if (n < 2) return n;
    return cfx_ts_fib(n - 1) + cfx_ts_fib(n - 2);
}
function cfx_ts_hidden(x: number): number { return x; }
""",
        "exports": {"cfx_ts_add", "cfx_ts_fib"},
        "calls": [
            ("cfx_ts_add", (2, 3), 5.0),
            ("cfx_ts_fib", (10,), 55.0),
        ],
    },
    {
        "name": "cfx_tforth",
        "file": "cfx_tforth.tforth",
        "source": """
: cfx_tf_add ( i64 i64 -- i64 ) + ;
: cfx_tf_dbl ( i64 -- i64 ) 2 * ;
: cfx_tf_hidden ( i64 -- i64 ) 1 + ;
""",
        "exports": {"cfx_tf_add", "cfx_tf_dbl", "cfx_tf_hidden"},
        "calls": [
            ("cfx_tf_add", (20, 22), 42),
            ("cfx_tf_dbl", (21,), 42),
        ],
    },
    {
        "name": "cfx_rust",
        "file": "cfx_rust.rs",
        "source": """
pub fn cfx_rs_add(a: i64, b: i64) -> i64 { a + b }
pub fn cfx_rs_scale(x: f64, k: f64) -> f64 { x * k }
fn cfx_rs_hidden(x: i64) -> i64 { x }
""",
        "exports": {"cfx_rs_add", "cfx_rs_scale"},
        "calls": [
            ("cfx_rs_add", (2, 3), 5),
            ("cfx_rs_scale", (2.0, 3.5), 7.0),
        ],
    },
    {
        "name": "cfx_v",
        "file": "cfx_v.v",
        "source": """
@[export: 'cfx_v_add']
pub fn add(a i64, b i64) i64 {
    return a + b
}

@[export: 'cfx_v_scale']
pub fn scale(x f64, k f64) f64 {
    return x * k
}

fn hidden(x i64) i64 {
    return x + 1
}
""",
        "exports": {"cfx_v_add", "cfx_v_scale"},
        "calls": [
            ("cfx_v_add", (2, 3), 5),
            ("cfx_v_scale", (2.0, 3.5), 7.0),
        ],
    },
    {
        "name": "cfx_fab",
        "file": "cfx_fab.fab",
        "source": """
cfx_fab_add(a: int, b: int) -> int = a + b
cfx_fab_scale(x: double, k: double) -> double = x * k
cfx_fab_inner(x: int) -> int = x + 1
""",
        "exports": {"cfx_fab_add", "cfx_fab_scale", "cfx_fab_inner"},
        "calls": [
            ("cfx_fab_add", (2, 3), 5),
            ("cfx_fab_scale", (2.0, 3.5), 7.0),
            ("cfx_fab_inner", (41,), 42),
        ],
    },
    {
        "name": "cfx_holyc",
        "file": "cfx_holyc.HC",
        "source": """
public I64 cfx_hc_add(I64 a, I64 b) { return a + b; }
public F64 cfx_hc_scale(F64 x, F64 k) { return x * k; }
I64 cfx_hc_hidden(I64 x) { return x + 1; }
""",
        "exports": {"cfx_hc_add", "cfx_hc_scale"},
        "calls": [
            ("cfx_hc_add", (2, 3), 5),
            ("cfx_hc_scale", (2.0, 3.5), 7.0),
        ],
    },
    {
        "name": "cfx_py",
        "file": "cfx_py.py",
        "source": """
def cfx_py_sum(n: int) -> int:
    s = 0
    i = 0
    while i <= n:
        s += i
        i += 1
    return s

def cfx_py_scale(x: float, k: float) -> float:
    return x * k
""",
        "exports": {"cfx_py_sum", "cfx_py_scale"},
        "calls": [
            ("cfx_py_sum", (100,), 5050),
            ("cfx_py_scale", (2.0, 3.5), 7.0),
        ],
    },
]


def build_extension(td, case, extra_args=()):
    src = os.path.join(td, case["file"])
    with open(src, "w") as f:
        f.write(case["source"])
    so = os.path.join(td, case["name"] + ".so")
    res = subprocess.run(
        [CF, "--py-build-ext", *extra_args, "-o", so, src],
        capture_output=True, text=True, timeout=60,
    )
    if res.returncode != 0:
        if "disabled at build time" in res.stderr:
            return None
        raise AssertionError(f"{case['name']}: build failed:\n{res.stdout}\n{res.stderr}")
    return so


def load(td, name):
    sys.path.insert(0, td)
    try:
        sys.modules.pop(name, None)
        return importlib.import_module(name)
    finally:
        sys.path.remove(td)


def check_case(case, extra_args=(), exports=None):
    with tempfile.TemporaryDirectory() as td:
        so = build_extension(td, case, extra_args)
        if so is None:
            print(f"SKIP {case['name']} (frontend disabled)")
            return False
        assert os.path.isfile(so), f"{case['name']}: missing {so}"
        mod = load(td, case["name"])
        got = {n for n in dir(mod) if not n.startswith("__")}
        want = exports if exports is not None else case["exports"]
        assert got == want, f"{case['name']}: exports {sorted(got)} != {sorted(want)}"
        for fname in want:
            fn = getattr(mod, fname)
            assert type(fn) is types.BuiltinFunctionType, f"{case['name']}.{fname}: {type(fn)}"
        for fname, args, expected in case["calls"]:
            if fname not in want:
                continue
            gotv = getattr(mod, fname)(*args)
            assert gotv == expected, f"{case['name']}.{fname}{args} = {gotv!r}, want {expected!r}"
        sys.modules.pop(case["name"], None)
    return True


def check_errors():
    case = CASES[0]
    with tempfile.TemporaryDirectory() as td:
        so = build_extension(td, case)
        if so is None:
            return
        mod = load(td, "cfx_c")
        for call, exc in (
            (lambda: mod.cfx_c_add(1), TypeError),
            (lambda: mod.cfx_c_add("1", 2), TypeError),
            (lambda: mod.cfx_c_add(1, 2, 3), TypeError),
            (lambda: mod.cfx_c_add(2**80, 1), OverflowError),
            (lambda: mod.cfx_c_u32(-1, 1), OverflowError),
        ):
            try:
                call()
            except exc:
                pass
            else:
                raise AssertionError(f"expected {exc.__name__} for cfx_c call")
        sys.modules.pop("cfx_c", None)


def check_export_override():
    ts = next(c for c in CASES if c["name"] == "cfx_ts")
    with tempfile.TemporaryDirectory() as td:
        if build_extension(td, ts, ("--py-export=cfx_ts_add,cfx_ts_hidden",)) is None:
            return
        mod = load(td, "cfx_ts")
        got = {n for n in dir(mod) if not n.startswith("__")}
        assert got == {"cfx_ts_add", "cfx_ts_hidden"}, got
        assert mod.cfx_ts_hidden(41) == 41.0
        sys.modules.pop("cfx_ts", None)

    tf = next(c for c in CASES if c["name"] == "cfx_tforth")
    with tempfile.TemporaryDirectory() as td:
        if build_extension(td, tf, ("--build-py-ext", "--py-export=cfx_tf_dbl")) is None:
            return
        mod = load(td, "cfx_tforth")
        got = {n for n in dir(mod) if not n.startswith("__")}
        assert got == {"cfx_tf_dbl"}, got
        assert mod.cfx_tf_dbl(21) == 42
        sys.modules.pop("cfx_tforth", None)

    c = next(c for c in CASES if c["name"] == "cfx_c")
    with tempfile.TemporaryDirectory() as td:
        if build_extension(td, c, ("--build-py-ext",)) is None:
            return
        mod = load(td, "cfx_c")
        got = {n for n in dir(mod) if not n.startswith("__")}
        assert got == c["exports"], got
        assert mod.cfx_c_add(20, 22) == 42
        sys.modules.pop("cfx_c", None)


def main():
    ran = 0
    for case in CASES:
        if check_case(case):
            ran += 1
        print(f"PASS {case['name']}")
    check_errors()
    check_export_override()
    print(f"PASS: multi-language py-ext tests passed ({ran} frontends)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
