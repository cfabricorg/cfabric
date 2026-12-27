#!/usr/bin/env python3
"""Differential test suite for the direct-IR Python frontend + cfpkg Python workflow."""
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")
CFPKG = os.path.join(ROOT, "cfpkg")
PYTHON = sys.executable

CASES = [
    ("bi_root_graph", """
def make(n):
    def get():
        return n
    return get
def repeat():
    a = 1 << 100
    f = make(a)
    bag = []
    for i in range(5000):
        a += 1
        if i == 10:
            f = make(a)
            bag.append([f])
        if i == 20:
            bag.append(bag)
        if i == 30:
            bag.append([a])
    print(f(), bag[2][0])
    seq = [a + i for i in range(3000)]
    print(sum(seq))
    for item in seq:
        a += item
    print(a)
repeat()
"""),
    ("bi_lifetime", """
def churn(n, base):
    a = base
    saved = [base, [base + 7]]
    d = {}
    i = 0
    while i < n:
        i += 1
        a = a * 3 - a * 2 + 1
        if i == 10:
            saved.append(a)
            d[a] = a + 15
        if i % 2:
            continue
        saved[0] = a
    print(saved[0], saved[1][0], saved[2], d[base+10])
    return a
x = 2**100
print((x+1) + churn(5000, x))
for k in range(3):
    y = x + k
    for j in range(2500):
        y += 1
    print(y)
"""),
    ("bi_power", """
def power(n):
    return 2 ** n
n = -3
print(power(n), pow(2, n), 2 ** n, 2 ** -n, power(n) + 1)
print(isinstance(power(n), float), isinstance(power(-n), int))
n = -80
print(3 ** -n, pow(3,-n), int(3 ** -n) == 3 ** 80)
x = 2
x **= n
print(x == 2 ** -80, x > 0)
try:
    print(0 ** n)
except ZeroDivisionError:
    print("zero")
try:
    print(x << 2)
except TypeError:
    print("type")
"""),
    ("bi_aug_ratio", """
a = 2 ** 80
a /= 2
print(a, a > 0, a == 2**79, isinstance(a, float), int(a))
x = 9
for i in range(3):
    x /= 2
print(x, x + 1, x * 2, isinstance(x, int))
y = 2**1200
y /= 2**1200
print(y)
z = 0
z /= 3
print(z, bool(z), not z)
x += 0.5
print(x)
try:
    x /= z
except ZeroDivisionError:
    print("zero")
"""),
    ("bi_ratio", """
a = 2 ** 1200
print(a / a == 1.0, -a / (3*a) == -1.0 / 3.0)
print((a+1) / a == 1.0, a / (a >> 20) == 1048576)
print(1 / (2**1074) > 0.0, 1 / (2**1075) == 0.0)
print((2**53 + 1) / 2**53 == 1.0, (2**53 + 3) / 2**53 > 1.0)
try:
    print(a / 0)
except ZeroDivisionError:
    print("zero")
try:
    print(a / 1)
except OverflowError:
    print("overflow")
"""),
    ("bi_mixed_compare", """
import math
a = 2 ** 80
b = float(a)
print(a + 1 == b, a + 1 > b, b < a + 1, b <= a, -b > -a - 1)
print(0 > -0.5, 0 < 0.5, 1 != math.nan, math.nan >= a)
print(a < math.inf, -math.inf < -a, 9007199254740993 > 9007199254740992.0)
"""),
    ("bi_dict", """
d = {}
x = 9223372036854775807
d[-x] = 42
a = 2 ** 80
for i in range(100):
    d[a + i] = i
print(d[-x], d[1 << 80], d[1208925819614629174706275])
d[2**80] = 101
print(d[a], len(d), -x in d)
"""),
    ("bi_nonfinite", """
import math
try:
    print(int(math.inf))
except OverflowError:
    print("positive")
try:
    print(int(-math.inf))
except OverflowError:
    print("negative")
try:
    print(int(math.nan))
except ValueError:
    print("nan")
print(int(3.75), int(-1e40))
"""),
    ("integer_promotion", """
def factorial(n):
    v = 1
    for i in range(1, n + 1):
        v *= i
    return v

x = 9223372036854775807
print(x + 1, -x - 1, -x - 2, (x + 1) - x, x * x)
print(-9223372036854775808 // -1, abs(-9223372036854775808))
print(factorial(50))
a = 1 << 130
print(a == 2 ** 130, a > x, -a < 0, a >> 100, ~a, a ^ 14, a & x)
print(-a // 3, -a % 3, a // -3, a % -3, -7 // 3, -7 % 3)
print(int(float(a)), int(-9223372036854775808.0), int(1e40))
print(-2 ** 130, pow(2, 130), 2 ** -3, float(a) > 0.0, a / a == 1)
print(12345678901234567890123456789, 0xffff_ffff_ffff_ffff_ffff)
print(int("10000000000000000000000000"), str(a), sum([a, a, 3]))
a **= 2
for i in range(a, a + 3):
    print(i)
try:
    print(a // 0)
except ZeroDivisionError:
    print("zero")
try:
    print(a << -1)
except ValueError:
    print("shift")
"""),
    ("hello", 'print("hello world")\n'),
    ("arith", "print(2 + 3 * 4)\nprint((2 + 3) * 4)\nprint(17 // 5)\nprint(17 % 5)\n"),
    ("unary_bitwise", "print(-7)\nprint(~0)\nprint(6 & 3)\nprint(6 | 3)\nprint(6 ^ 3)\nprint(1 << 4)\nprint(32 >> 2)\n"),
    ("bool_and_tern", "print(True)\nprint(False)\nprint(None)\nprint(1 < 2 and 2 < 3)\nprint(1 > 2 or 3 > 2)\nprint(not False)\nprint(10 if 3 < 5 else 20)\n"),
    ("if_elif_else", """
def classify(x):
    if x < 0:
        return -1
    elif x == 0:
        return 0
    else:
        return 1

print(classify(-5))
print(classify(0))
print(classify(7))
"""),
    ("loops", """
acc = 0
for i in range(1, 11):
    if i == 5:
        continue
    if i == 9:
        break
    acc += i * i
print(acc)

w = 0
k = 1
while k <= 5:
    w += k
    k += 1
print(w)
"""),
    ("recursion_fib", """
def fib(n):
    if n <= 1:
        return n
    return fib(n - 1) + fib(n - 2)

for i in range(10):
    print(fib(i))
"""),
    ("abs_int_bool", "print(abs(-42))\nprint(abs(13))\nprint(int(True))\nprint(bool(0))\nprint(bool(5))\n"),
    ("assert_pass", "assert 2 + 2 == 4\nprint(1)\n"),
    ("name_main", 'if __name__ == "__main__":\n    print("main")\n'),
    ("type_hints", """
def add(a: int, b: int) -> int:
    c: int = a + b
    return c

print(add(19, 23))
"""),
    ("closures_nonlocal_lambda", """
def make_counter(start):
    n = start
    def inc(step=1):
        nonlocal n
        n += step
        return n
    return inc

c = make_counter(10)
print(c(1))
print(c(5))

f = lambda x: x * 2 + 1
print(f(20))
"""),
    ("classes_inherit_super", """
class Base:
    def __init__(self, x):
        self.x = x
    def value(self):
        return self.x

class Doubled(Base):
    def value(self):
        return super().value() * 2

d = Doubled(21)
print(d.value())
print(isinstance(d, Base))
print(isinstance(d, Doubled))
"""),
    ("generators_yield", """
def fib_gen(limit):
    a = 0
    b = 1
    for _ in range(limit):
        yield a
        tmp = a + b
        a = b
        b = tmp

for v in fib_gen(7):
    print(v)
"""),
    ("lists_vec_core", """
xs = [10, 20, 30]
xs.append(40)
print(len(xs))
print(xs[0])
print(xs[-1])
xs[1] = 99
print(xs[1])
xs.reverse()
print(xs[0])
p = xs.pop()
print(p)
print(len(xs))
"""),
    ("floats_and_math", """
import math
from math import sqrt, pi, floor, ceil

print(math.sin(pi / 2))
print(math.cos(0))
print(floor(3.7))
print(ceil(3.2))
print(math.hypot(3, 4))
print(7 / 2)
print(7 // 2)
print(abs(-3.5))
print(int(9.9))
"""),
    ("dicts_sets_unpack_comp", """
d = {"a": 10, "b": 20}
d["c"] = 30
print(len(d))
print(d["b"])
print(d.get("missing", 99))
print("a" in d)
print("z" in d)

s = {1, 2, 3, 2}
print(len(s))
print(2 in s)
print(9 not in s)

a, b = 10, 20
a, b = b, a
print(a)
print(b)

sq = [x * x for x in range(6) if x % 2 == 0]
print(len(sq))
for v in sq:
    print(v)
print(16 in sq)
print(5 in sq)
"""),
    ("strings_fstrings_methods", """
s = "  Hello CFabric  "
t = s.strip()
print(t)
print(t.upper())
print(t.lower())
print(t.replace("CFabric", "Python"))
print(t.startswith("Hello"))
print(t.endswith("bic"))
print(t.find("CFabric"))
print("Fab" in t)
print(t == "Hello CFabric")
print(t != "Other")
print(t[0:5])
print("ab" * 3)
print(len(t))
print(str(42) + "!")
print(chr(65))
print(ord("A"))
name = "World"
x = 7
print(f"Hi {name}, x={x}")
"""),
    ("exceptions_try_finally", """
def boom(x):
    if x < 0:
        raise ValueError("neg")
    return x * 2

try:
    print(boom(5))
    print(boom(-1))
    print(999)
except ValueError:
    print("caught ValueError")
finally:
    print("finally ran")

try:
    raise RuntimeError("x")
except ValueError:
    print("wrong")
except Exception:
    print("caught Exception")
"""),
    ("stdlib_tier1", """
import sys
import random
import string
import os
import time

print(sys.maxsize > 0)
print(len(string.digits))
print(len(string.ascii_lowercase))
random.seed(42)
r = random.randint(1, 10)
print(r >= 1 and r <= 10)
u = random.random()
print(u >= 0.0 and u < 1.0)
print(os.getenv("CFABRIC_MISSING_ENV_XYZ", "fallback"))
print(time.time() > 0)
"""),
    ("stdlib_tier2_hash_io", """
import hashlib
import binascii
import os

print(binascii.hexlify("hi"))
print(hashlib.sha256_hex("abc"))
f = open("/tmp/cfpy_io_test.txt", "w")
f.write("hello io")
f.close()
g = open("/tmp/cfpy_io_test.txt", "r")
print(g.read())
g.close()
os.remove("/tmp/cfpy_io_test.txt")
"""),
    ("dunders_and_builtins", """
class Box:
    def __init__(self, v):
        self.v = v
    def __add__(self, other):
        return self.v + other.v
    def __eq__(self, other):
        return self.v == other.v
    def __lt__(self, other):
        return self.v < other.v
    def __len__(self):
        return self.v

a = Box(10)
b = Box(32)
print(a + b)
print(a == b)
print(a < b)
print(len(b))
print(min(7, 3))
print(max(7, 3))
print(sum([1, 2, 3, 4, 5]))
"""),
    ("boolean_regex", r"""
import re
pattern = re.compile("(error|warning):\\s+\\w+")
def scan():
    print(pattern.search("line 10 warning: done"))
    print(pattern.search("line 10 info: done"))
scan()
print(re.match("id=\\d+$", "id=32"))
print(re.match("id=\\d+$", "xid=32"))
print(re.match("id=\\d+$", "id=32\n"))
print(re.match("a*", ""))
print(re.compile("^ab$").search("abc"))
print(re.compile("^ab$").search("ab"))
print(re.compile("ab$").search("aab"))
print(re.compile("a*bc").search("zzbc"))
print(re.compile("id=\\d+").search("log: nothing to report"))
print(re.compile("id=\\d+").search("unrelated line: id=x id=7"))
print(re.compile("a?").search(""))
print(re.compile("^id=\\d+").search("xid=7"))
print(re.compile("aab").search("aaaab"))
print(re.compile("a+b").search("aaab"))
print(re.compile("a[bc]").search("ac"))
print(re.compile("id").search("i"))
print(re.search("(error|warning):", "a warning:"))
# The compiled candidate at a control-flow join can differ from the live one.
if 0:
    pattern = re.compile("info")
print(pattern.search("error: code"))
for k in range(2):
    print(pattern.search("error: code"))
    pattern = re.compile("info")
p = "b" + "c"
rx = re.compile(p)
print(re.match(p, "abc"))
print(rx.search("abc"))
# CORE-specific syntax, including escaped literals and counted repeats.
print(re.compile("a|b").search("b"))
print(re.compile("[\\d]").search("d"))
print(re.compile("\\D").search("x"))
print(re.compile("a{2,3}").search("aa"))
print(re.compile("a{2,3}").search("a"))
print(re.match("abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnop",
               "abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnop"))
"""),
    ("re_json_with_kwargs", r"""
import re
import json
import os

print(re.match("^abc", "abcdef"))
print(re.match("^xyz", "abcdef"))
print(re.search("\\d+", "hello 42 world"))
print(re.search("[a-z]+", "123 abc 456"))

doc = "{\"name\": \"cfabric\", \"year\": 2026}"
print(json.dumps("hi"))
print(json.get_str(doc, "name"))
print(json.get_i64(doc, "year"))

def sub(a, b=1):
    return a - b

print(sub(b=3, a=10))
print(sub(10))

with open("/tmp/cfpy_with.txt", "w") as f:
    f.write("with ok")
with open("/tmp/cfpy_with.txt", "r") as g:
    print(g.read())
os.remove("/tmp/cfpy_with.txt")
"""),
]


def run_case(name, code, tmpdir):
    src = os.path.join(tmpdir, f"{name}.py")
    exe = os.path.join(tmpdir, name)
    with open(src, "w", encoding="utf-8") as f:
        f.write(code)

    ref = subprocess.run([PYTHON, src], capture_output=True, text=True)
    jit = subprocess.run([CFABRIC, src], capture_output=True, text=True)
    if name in ("re_json_with_kwargs", "boolean_regex"):
        expected = ('True\nFalse\n6\n4\n"hi"\ncfabric\n2026\n7\n9\nwith ok\n'
                    if name == "re_json_with_kwargs" else
                    'True\nFalse\nTrue\nFalse\nFalse\nTrue\nFalse\nTrue\nTrue\nTrue\n'
                    'False\nTrue\nTrue\nFalse\nTrue\nTrue\nTrue\nFalse\n2\n'
                    'True\nTrue\nFalse\nFalse\nTrue\nFalse\nTrue\nFalse\nTrue\nFalse\nTrue\n')
        if name == "boolean_regex":
            obj = exe + ".o"
            subprocess.run([CFABRIC, "-c", "-o", obj, src], check=True)
            with open(obj, "rb") as f:
                symbols = f.read()
            for fn in (b"cfrt_re_test", b"cfrt_re_match", b"cfrt_re_search"):
                assert fn in symbols, f"missing regex path {fn!r}"
        if jit.returncode != 0 or jit.stdout != expected:
            print(f"FAIL [jit] {name}: expected={expected!r} got=({jit.returncode},{jit.stdout!r})")
            return False
        bld = subprocess.run([CFABRIC, "-o", exe, src], capture_output=True, text=True)
        if bld.returncode != 0:
            print(f"FAIL [exe-build] {name}: rc={bld.returncode} err={bld.stderr!r}")
            return False
        out = subprocess.run([exe], capture_output=True, text=True)
        if out.returncode != 0 or out.stdout != expected:
            print(f"FAIL [exe] {name}: expected={expected!r} got=({out.returncode},{out.stdout!r})")
            return False
        print(f"PASS {name} (jit + exe)")
        return True
    if name == "stdlib_tier2_hash_io":
        expected = "6869\nba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad\nhello io\n"
        if jit.returncode != 0 or jit.stdout != expected:
            print(f"FAIL [jit] {name}: expected={expected!r} got=({jit.returncode},{jit.stdout!r})")
            return False
        print(f"PASS {name} (jit)")
        return True
    if name == "floats_and_math":
        ref_vals = [float(x) for x in ref.stdout.split()]
        got_vals = [float(x) for x in jit.stdout.split()]
        if jit.returncode != 0 or len(ref_vals) != len(got_vals) or any(abs(a - b) > 1e-12 for a, b in zip(ref_vals, got_vals)):
            print(f"FAIL [jit] {name}: ref={ref.stdout!r} got={jit.stdout!r} err={jit.stderr!r}")
            return False
        print(f"PASS {name} (jit)")
        return True
    if jit.returncode != ref.returncode or jit.stdout != ref.stdout:
        print(f"FAIL [jit] {name}: ref=({ref.returncode},{ref.stdout!r}) got=({jit.returncode},{jit.stdout!r}) err={jit.stderr!r}")
        return False

    if name in ("closures_nonlocal_lambda", "classes_inherit_super", "generators_yield",
                "lists_vec_core", "dicts_sets_unpack_comp", "strings_fstrings_methods",
                "exceptions_try_finally", "stdlib_tier1", "stdlib_tier2_hash_io",
                "dunders_and_builtins"):
        print(f"PASS {name} (jit)")
        return True
    if name == "re_json_with_kwargs":
        expected = 'True\nFalse\n6\n4\n"hi"\ncfabric\n2026\n7\n9\nwith ok\n'
        if jit.returncode != 0 or jit.stdout != expected:
            print(f"FAIL [jit] {name}: expected={expected!r} got=({jit.returncode},{jit.stdout!r})")
            return False
        bld = subprocess.run([CFABRIC, "-o", exe, src], capture_output=True, text=True)
        if bld.returncode != 0:
            print(f"FAIL [exe-build] {name}: rc={bld.returncode} err={bld.stderr!r}")
            return False
        out = subprocess.run([exe], capture_output=True, text=True)
        if out.returncode != 0 or out.stdout != expected:
            print(f"FAIL [exe] {name}: expected={expected!r} got=({out.returncode},{out.stdout!r})")
            return False
        print(f"PASS {name} (jit + exe)")
        return True
    if name == "stdlib_tier2_hash_io":
        expected = "6869\nba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad\nhello io\n"
        if jit.returncode != 0 or jit.stdout != expected:
            print(f"FAIL [jit] {name}: expected={expected!r} got=({jit.returncode},{jit.stdout!r})")
            return False
        print(f"PASS {name} (jit)")
        return True
    if name == "floats_and_math":
        ref_vals = [float(x) for x in ref.stdout.split()]
        got_vals = [float(x) for x in jit.stdout.split()]
        if len(ref_vals) != len(got_vals) or any(abs(a - b) > 1e-12 for a, b in zip(ref_vals, got_vals)):
            print(f"FAIL [jit] {name}: ref={ref_vals} got={got_vals}")
            return False
        print(f"PASS {name} (jit)")
        return True
    bld = subprocess.run([CFABRIC, "-o", exe, src], capture_output=True, text=True)
    if bld.returncode != 0:
        print(f"FAIL [build] {name}: rc={bld.returncode} err={bld.stderr!r}")
        return False
    out = subprocess.run([exe], capture_output=True, text=True)
    if out.returncode != ref.returncode or out.stdout != ref.stdout:
        print(f"FAIL [exe] {name}: ref=({ref.returncode},{ref.stdout!r}) got=({out.returncode},{out.stdout!r})")
        return False
    print(f"PASS {name}")
    return True


def test_assert_fail(tmpdir):
    src = os.path.join(tmpdir, "assert_fail.py")
    with open(src, "w", encoding="utf-8") as f:
        f.write('assert 1 == 2, "boom"\n')
    res = subprocess.run([CFABRIC, src], capture_output=True, text=True)
    if res.returncode == 0:
        print("FAIL assert_fail: expected non-zero exit")
        return False
    print("PASS assert_fail")
    return True


def test_cfpkg_python(tmpdir):
    ws = os.path.join(tmpdir, "py_ws")
    math_dir = os.path.join(ws, "py_math")
    app_dir = os.path.join(ws, "app")
    os.makedirs(ws, exist_ok=True)

    for cmd in [
        [CFPKG, "new", "--lang", "python", "--lib", math_dir],
        [CFPKG, "new", "--lang", "python", app_dir],
        [CFPKG, "add", "py_math", "--path", "../py_math"],
    ]:
        cwd = app_dir if cmd[1] == "add" else None
        r = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)
        if r.returncode != 0:
            print(f"FAIL cfpkg cmd {cmd}: {r.stderr}")
            return False

    main_py = os.path.join(app_dir, "src", "main.py")
    with open(main_py, "w", encoding="utf-8") as f:
        f.write(
            "import py_math\n"
            "from py_math import add\n\n"
            "def main():\n"
            "    print(py_math.add(10, 32))\n"
            "    print(add(3, 4))\n\n"
            'if __name__ == "__main__":\n'
            "    main()\n"
        )

    r = subprocess.run([CFPKG, "run", "--cfabric", CFABRIC], cwd=app_dir, capture_output=True, text=True)
    if r.returncode != 0 or r.stdout.strip() != "42\n7":
        print(f"FAIL cfpkg run: rc={r.returncode} out={r.stdout!r} err={r.stderr!r}")
        return False

    t = subprocess.run([CFPKG, "test", "--cfabric", CFABRIC], cwd=math_dir, capture_output=True, text=True)
    if t.returncode != 0 or "1 passed; 0 failed" not in t.stdout:
        print(f"FAIL cfpkg test: rc={t.returncode} out={t.stdout!r} err={t.stderr!r}")
        return False

    pp = os.path.join(tmpdir, "pyproject.toml")
    with open(pp, "w", encoding="utf-8") as f:
        f.write(
            "[project]\n"
            'name = "demo-py"\n'
            'version = "0.2.0"\n'
            f'dependencies = ["py_math @ file://{math_dir}"]\n'
        )
    imp = subprocess.run([CFPKG, "import", "pyproject", "--dry-run", pp], capture_output=True, text=True)
    if imp.returncode != 0 or 'language = "python"' not in imp.stdout or "py_math" not in imp.stdout:
        print(f"FAIL import pyproject: rc={imp.returncode} out={imp.stdout!r} err={imp.stderr!r}")
        return False

    print("PASS cfpkg_python_e2e")
    return True


def test_input(tmpdir):
    source = os.path.join(tmpdir, "input.py")
    with open(source, "w") as f:
        f.write('name = input("Name? ")\nprint("Hello", name)\nprint(input())\n')
    executable = os.path.join(tmpdir, "input")
    built = subprocess.run([CFABRIC, "-o", executable, source], capture_output=True, text=True)
    assert built.returncode == 0, built.stderr
    for command in ([CFABRIC, source], [executable]):
        data = subprocess.run(command, input="Alice\n\n", capture_output=True, text=True)
        assert data.returncode == 0 and data.stdout == "Name? Hello Alice\n\n", data
        eof = subprocess.run(command, input="", capture_output=True, text=True)
        assert eof.returncode == 1 and "EOFError" in eof.stderr, eof
    with open(source, "w") as f:
        f.write('try:\n    name = input()\nexcept EOFError:\n    print("caught")\n')
    caught = subprocess.run([CFABRIC, source], input="", capture_output=True, text=True)
    assert caught.returncode == 0 and caught.stdout == "caught\n", caught
    print("PASS input and EOF")
    return True


def main():
    tmpdir = tempfile.mkdtemp(prefix="cfabric_py_test_")
    try:
        ok = True
        for name, code in CASES:
            if not run_case(name, code, tmpdir):
                ok = False
        if not test_input(tmpdir):
            ok = False
        if not test_assert_fail(tmpdir):
            ok = False
        if not test_cfpkg_python(tmpdir):
            ok = False
        if not ok:
            sys.exit(1)
        print(f"PASS: all {len(CASES) + 3} direct-IR Python & cfpkg tests passed")
    finally:
        shutil.rmtree(tmpdir, ignore_errors=True)


if __name__ == "__main__":
    main()
