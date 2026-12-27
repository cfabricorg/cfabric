#!/usr/bin/env python3
"""Tests for the Fabric (.fab) language frontend."""
import ctypes
import os
import platform
import subprocess
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")
LIB_PATH = os.path.join(ROOT, "libcfabric.dylib" if platform.system() == "Darwin" else "libcfabric.so")


def test_cli():
    code = """
even_sum(n: i32) -> i32 =
    0..n
    | keep where it % 2 == 0
    | sum

main() -> i32:
    s := even_sum(10)
    if s != 20:
        return 1
    return 0
"""
    with tempfile.NamedTemporaryFile(suffix=".fab", mode="w", delete=False) as f:
        f.write(code)
        path = f.name
    try:
        res = subprocess.run([CFABRIC, path], capture_output=True, text=True, timeout=15)
        assert res.returncode == 0, f"cfabric failed: {res.stderr}"
    finally:
        os.unlink(path)
    print("  [PASS] .fab CLI pipeline (0..n | keep where it % 2 == 0 | sum)")


def test_libcfabric():
    lib = ctypes.CDLL(LIB_PATH)
    lib.cf_compile_fab.argtypes = [ctypes.c_char_p]
    lib.cf_compile_fab.restype = ctypes.c_int
    lib.cf_get_fn.argtypes = [ctypes.c_char_p]
    lib.cf_get_fn.restype = ctypes.c_void_p

    src = b"""
add_mul(a: i32, b: i32, c: i32) -> i32 = a * b + c

even_sum(n: i32) -> i32 =
    0..n
    | keep where it % 2 == 0
    | sum
"""
    rc = lib.cf_compile_fab(src)
    assert rc == 0, "cf_compile_fab failed"

    add_mul = ctypes.CFUNCTYPE(ctypes.c_int32, ctypes.c_int32, ctypes.c_int32, ctypes.c_int32)(
        lib.cf_get_fn(b"add_mul")
    )
    assert add_mul(3, 4, 5) == 17

    even_sum = ctypes.CFUNCTYPE(ctypes.c_int32, ctypes.c_int32)(lib.cf_get_fn(b"even_sum"))
    assert even_sum(10) == 20
    print("  [PASS] libcfabric cf_compile_fab() + cf_get_fn()")


def test_indexed_sum():
    code = """
sum(x: i64) -> i64 = x + 1

main() -> i32:
    n := 5
    taps: i64 = sum(i in 3, j in 3, i * 3 + j)
    squares: f32 = sum(i in n, i * i)
    empty: f64 = sum(i in 0, 1)
    ordinary: i64 = sum(41)
    if taps != 36 or squares != 30 or empty != 0 or ordinary != 42:
        return 1
    return 0
"""
    run = subprocess.run([CFABRIC, "--lang=fab", "-e", code],
                         capture_output=True, text=True, timeout=15)
    assert run.returncode == 0, run.stderr
    for expr, diagnostic in [
        ("sum(i in n, i in 2, i)", "shadows"),
        ("sum(n in 1, n)", "shadows"),
        ("sum(i in missing, i)", "extent"),
        ("sum(i in 2, )", "expected sum expression"),
        ("sum(i in 2, s)", "own destination"),
        ("sum(i in 2, i) + 1", "entire initializer"),
    ]:
        invalid = f"f(n: i64) -> i64:\n    s: i64 = {expr}\n    return s\n"
        run = subprocess.run([CFABRIC, "--lang=fab", "--emit-only", "-e", invalid],
                             capture_output=True, text=True, timeout=15)
        assert run.returncode != 0 and diagnostic in run.stderr, (expr, run.stderr)
    print("  [PASS] .fab indexed sum, scope and diagnostics")


def test_range_dot(indexed=False):
    # Fab emits a parenthesized upper bound. It should still reach the
    # counted-loop vectorizer, including its scalar tail.
    code = """
dot(a: *f32, b: *f32, n: i32) -> f32:
    s: f32 = 0.0
    for i in 0..n:
        s += a[i] * b[i]
    return s
"""
    if indexed:
        code = """
dot(a: *f32, b: *f32, n: i32) -> f32:
    s: f32 = sum(i in n, a[i] * b[i])
    return s
"""
    if platform.machine().lower() in ("arm64", "aarch64", "x86_64", "amd64"):
        with tempfile.TemporaryDirectory() as work:
            src = os.path.join(work, "dot.fab")
            with open(src, "w") as f:
                f.write(code)
            run = subprocess.run([CFABRIC, "--netlist", "-c", "-o", os.path.join(work, "dot.o"), src],
                                 capture_output=True, text=True, timeout=15, check=True)
            assert "VLOAD" in run.stderr + run.stdout, run.stderr

    lib = ctypes.CDLL(LIB_PATH)
    lib.cf_compile_fab.argtypes = [ctypes.c_char_p]
    lib.cf_get_fn.argtypes = [ctypes.c_char_p]
    lib.cf_get_fn.restype = ctypes.c_void_p
    assert lib.cf_compile_fab(code.encode()) == 0
    ptr = ctypes.POINTER(ctypes.c_float)
    fn = lib.cf_get_fn(b"dot")
    assert fn
    dot = ctypes.CFUNCTYPE(ctypes.c_float, ptr, ptr, ctypes.c_int32)(fn)
    array = ctypes.c_float * 65
    a = array(*(i % 21 - 10 for i in range(65)))
    b = array(*(i % 7 - 3 for i in range(65)))
    for n in (-1, 0, 1, 7, 8, 9, 31, 32, 61, 65):
        assert dot(a, b, n) == sum(a[i] * b[i] for i in range(n)), n
    print("  [PASS] .fab range dot product and vector tails")


def test_natural_types():
    code = """
# Natural types, optional annotations, built-in printf, and struct
struct Point
    x: float
    y: float

add_mul(a, b, c) = a * b + c

even_sum(n) =
    0..n
    | keep where it % 2 == 0
    | sum

main():
    r1 := add_mul(3, 4, 5)
    r2 := even_sum(10)
    if r1 != 17:
        return 1
    if r2 != 20:
        return 2
    return 0
"""
    with tempfile.NamedTemporaryFile(suffix=".fab", mode="w", delete=False) as f:
        f.write(code)
        path = f.name
    try:
        res = subprocess.run([CFABRIC, path], capture_output=True, text=True, timeout=15)
        assert res.returncode == 0, f"cfabric failed: {res.stderr}"
    finally:
        os.unlink(path)
    print("  [PASS] .fab natural types (int, float, # comments, optional : type & -> ret, struct)")


def test_half_open_ranges():
    code = """
total(n: i32) -> int = 0..<n | sum

main() -> i32:
    count := 0
    for i in 0 ..< 3:
        for j in 0..<3:
            count += i * 3 + j
    for i in 3..<3:
        count += 1
    for i in 1+1 ..< 2+3:
        count += i
    if count != 45 or total(5) != 10 or total(0) != 0:
        return 1
    return 0
"""
    run = subprocess.run([CFABRIC, "--lang=fab", "-e", code],
                         capture_output=True, text=True, timeout=15)
    assert run.returncode == 0, run.stderr
    # A small constant stencil must expose all taps to the optimizer.
    code = """
tap(x: *f32, w: *f32) -> f32:
    s: f32 = 0.0
    for i in 0..<3:
        for j in 0..<3:
            s += x[i * 128 + j] * w[i * 3 + j]
    return s
"""
    run = subprocess.run([CFABRIC, "--lang=fab", "--netlist", "--emit-only", "-e", code],
                         capture_output=True, text=True, timeout=15)
    ir = run.stdout + run.stderr
    assert run.returncode == 0 and "MEM_LD" in ir and "BR_CMP" not in ir, ir
    print("  [PASS] .fab half-open ranges and small stencil unrolling")


def test_loops():
    code = """
main():
    total := 0
    for i in 1..=5
        if i == 3:
            skip
        total = total + i
    rem := 3
    while rem > 0
        total = total + 10
        rem = rem - 1
    if total != 42:
        return 1
    return 0
"""
    with tempfile.NamedTemporaryFile(suffix=".fab", mode="w", delete=False) as f:
        f.write(code)
        path = f.name
    try:
        res = subprocess.run([CFABRIC, path], capture_output=True, text=True, timeout=15)
        assert res.returncode == 0, f"cfabric failed: {res.stderr}"
    finally:
        os.unlink(path)
    print("  [PASS] .fab loops (for i in 1..=5, skip, while)")


def test_modules():
    with tempfile.TemporaryDirectory() as d:
        mod_dir = os.path.join(d, "math_mod")
        os.makedirs(mod_dir)
        with open(os.path.join(mod_dir, "ops.fab"), "w") as f:
            f.write("pub add_one(x) = x + 1\n")
        main_path = os.path.join(d, "main.fab")
        with open(main_path, "w") as f:
            f.write("use math_mod.ops (add_one as inc)\n\nmain():\n    if inc(41) != 42:\n        return 1\n    return 0\n")
        res = subprocess.run([CFABRIC, main_path], cwd=d, capture_output=True, text=True, timeout=15)
        assert res.returncode == 0, f"cfabric failed: {res.stderr}"
    print("  [PASS] .fab modules & imports (use math_mod.ops (add_one as inc))")


def test_destructuring():
    code = """
main():
    [a, _, c] := [10, 20, 32]
    if a + c != 42:
        return 1
    return 0
"""
    with tempfile.NamedTemporaryFile(suffix=".fab", mode="w", delete=False) as f:
        f.write(code)
        path = f.name
    try:
        res = subprocess.run([CFABRIC, path], capture_output=True, text=True, timeout=15)
        assert res.returncode == 0, f"cfabric failed: {res.stderr}"
    finally:
        os.unlink(path)
    print("  [PASS] .fab destructuring ([a, _, c] := [10, 20, 32])")


def test_enum():
    code = """
enum ParseError
    EmptyInput
    NegativePoints(value: int)

main():
    e1: ParseError = EmptyInput
    e2: ParseError = NegativePoints(7)
    if e1.tag != ParseError_TAG_EmptyInput:
        return 1
    if e2.u.NegativePoints.value != 7:
        return 2
    when e2
        EmptyInput -> return 3
        NegativePoints(v) -> return v - 7
    return 4
"""
    with tempfile.NamedTemporaryFile(suffix=".fab", mode="w", delete=False) as f:
        f.write(code)
        path = f.name
    try:
        res = subprocess.run([CFABRIC, path], capture_output=True, text=True, timeout=15)
        assert res.returncode == 0, f"cfabric failed: {res.stderr}"
    finally:
        os.unlink(path)
    print("  [PASS] .fab tagged-union enum (EmptyInput, NegativePoints(value: int))")


def test_result():
    code = """
check_pos(x: int) -> Result[int]:
    if x < 0:
        return err("negative")
    return ok(x * 2)

main():
    r1: Result[int] = check_pos(21)
    r2: Result[int] = check_pos(-3)
    when r1
        ok(v) ->
            if v != 42:
                return 1
        err(_) -> return 2
    when r2
        ok(_) -> return 3
        err(_) -> return 0
    return 4
"""
    with tempfile.NamedTemporaryFile(suffix=".fab", mode="w", delete=False) as f:
        f.write(code)
        path = f.name
    try:
        res = subprocess.run([CFABRIC, path], capture_output=True, text=True, timeout=15)
        assert res.returncode == 0, f"cfabric failed: {res.stderr}"
    finally:
        os.unlink(path)
    print("  [PASS] .fab Result[int] (ok/err + when ok(v)/err(_))")


def test_struct_with():
    code = """
struct Point
    x: int
    y: int

main():
    p1: Point = Point(3, 4)
    p2: Point = p1 with (x: 10)
    if p2.x != 10 or p2.y != 4:
        return 1
    return 0
"""
    with tempfile.NamedTemporaryFile(suffix=".fab", mode="w", delete=False) as f:
        f.write(code)
        path = f.name
    try:
        res = subprocess.run([CFABRIC, path], capture_output=True, text=True, timeout=15)
        assert res.returncode == 0, f"cfabric failed: {res.stderr}"
    finally:
        os.unlink(path)
    print("  [PASS] .fab struct constructor & with (Point(3, 4), p1 with (x: 10))")


def test_methods():
    code = """
struct Counter
    value: int
    twice() -> int = self.get() * 2
    add(amount: int = 1):
        self.value += amount
    get() -> int = self.value

struct Meter
    value: int
    get() -> int = self.value * 10

struct Holder
    counter: Counter

make(x: int) -> Counter = Counter(x)
evaluate(code: [int], offset: int = 0) -> int = code.data[0] + offset

total(counters: [Counter]) -> int =
    counters
    | keep where it.get() > 5
    | map(it.twice())
    | sum

main():
    counter: Counter = Counter(20)
    counter.add()
    meter: Meter = Meter(3)
    holder: Holder = Holder(counter)
    holder.counter.add(meter.get())
    if counter.twice() != 42 or holder.counter.get() != 51:
        return 1
    if make(4).twice() != 8 or Counter(5).get() != 5:
        return 2
    data: [int] = [41]
    if data.evaluate(1) != 42 or data.evaluate() != evaluate(data):
        return 3
    counters: [Counter] = [Counter(4), Counter(7), Counter(14)]
    if total(counters) != 42:
        return 4
    return 0
"""
    res = subprocess.run([CFABRIC, "--lang=fab", "-e", code],
                         capture_output=True, text=True, timeout=15)
    assert res.returncode == 0, f"Fab methods failed ({res.returncode}): {res.stderr}"
    print("  [PASS] .fab struct methods, mutation, temporary receivers and receiver-first calls")


def test_method_field_collision():
    code = """
struct Entry
    size: int

size(entry: Entry) -> int = entry.size * 2

main():
    entry: Entry = Entry(21)
    return size(entry) - entry.size - 21
"""
    res = subprocess.run([CFABRIC, "--lang=fab", "-e", code],
                         capture_output=True, text=True, timeout=15)
    assert res.returncode == 0, f"Fab field or free function failed: {res.stderr}"

    bad_code = code.replace("size(entry) - entry.size - 21", "entry.size()")
    res = subprocess.run([CFABRIC, "--lang=fab", "-e", bad_code],
                         capture_output=True, text=True, timeout=15)
    assert res.returncode != 0 and "field 'size' is not callable" in res.stderr, res.stderr
    print("  [PASS] .fab fields take precedence over receiver-first calls")


def test_lists():
    code = """
sum_doubled_evens(nums: [int]) -> int =
    nums
    | keep where it % 2 == 0
    | map(it * 2)
    | sum

main():
    nums: [int] = [1, 2, 3, 4]
    if nums.len != 4 or nums.data[1] != 2:
        return 1
    if sum_doubled_evens(nums) != 12:
        return 2
    return 0
"""
    with tempfile.NamedTemporaryFile(suffix=".fab", mode="w", delete=False) as f:
        f.write(code)
        path = f.name
    try:
        res = subprocess.run([CFABRIC, path], capture_output=True, text=True, timeout=15)
        assert res.returncode == 0, f"cfabric failed: {res.stderr}"
    finally:
        os.unlink(path)
    print("  [PASS] .fab list literal & pipeline (nums | keep where it % 2 == 0 | map(it * 2) | sum)")


def test_forth_word_factoring():
    code = """
is_even(x) -> bool = x % 2 == 0
double_val(x) = x * 2

sum_doubled(nums: [int]) -> int =
    nums
    | keep where is_even(it)
    | map(double_val(it))
    | sum

main():
    nums: [int] = [1, 2, 3, 4]
    if sum_doubled(nums) != 12:
        return 1
    return 0
"""
    with tempfile.NamedTemporaryFile(suffix=".fab", mode="w", delete=False) as f:
        f.write(code)
        path = f.name
    try:
        res = subprocess.run([CFABRIC, path], capture_output=True, text=True, timeout=15)
        assert res.returncode == 0, f"cfabric failed: {res.stderr}"
    finally:
        os.unlink(path)
    print("  [PASS] .fab Forth-style word factoring (is_even(it) | map(double_val(it)) | sum)")


def test_inline_test_block():
    code = """
is_even(n: int) -> bool = n % 2 == 0

test "is_even works"
    assert is_even(4)
    assert not is_even(3)

main():
    return _fab_test_0()
"""
    with tempfile.NamedTemporaryFile(suffix=".fab", mode="w", delete=False) as f:
        f.write(code)
        path = f.name
    try:
        res = subprocess.run([CFABRIC, path], capture_output=True, text=True, timeout=15)
        assert res.returncode == 0, f"cfabric failed: {res.stderr}"
    finally:
        os.unlink(path)
    print("  [PASS] .fab inline test block & assert")


def test_table_cases():
    code = """
add_mul(a, b, c) = a * b + c

test "add_mul across inputs"
    cases
        a  | b  | c  | want
        3  | 4  | 5  | 17
        0  | 10 | 2  | 2
        -2 | 3  | 10 | 4
    do
        assert add_mul(a, b, c) == want

main():
    return _fab_test_0()
"""
    with tempfile.NamedTemporaryFile(suffix=".fab", mode="w", delete=False) as f:
        f.write(code)
        path = f.name
    try:
        res = subprocess.run([CFABRIC, path], capture_output=True, text=True, timeout=15)
        assert res.returncode == 0, f"cfabric failed: {res.stderr}"
    finally:
        os.unlink(path)
    print("  [PASS] .fab table-driven test (cases ... do)")


def test_when_guards():
    code = """
check(x: int) -> Result[int]:
    return ok(x)

main():
    r: Result[int] = check(42)
    when r
        ok(v) if v > 10 -> return 0
        ok(_) -> return 1
        err(_) -> return 2
    return 3
"""
    with tempfile.NamedTemporaryFile(suffix=".fab", mode="w", delete=False) as f:
        f.write(code)
        path = f.name
    try:
        res = subprocess.run([CFABRIC, path], capture_output=True, text=True, timeout=15)
        assert res.returncode == 0, f"cfabric failed: {res.stderr}"
    finally:
        os.unlink(path)
    print("  [PASS] .fab when guards (ok(v) if v > 10 -> ...)")


def test_defer_comptime():
    code = """
extern malloc(sz: u64) -> *u8
extern free(p: *u8)

main():
    buf := malloc(64)
    defer free(buf)
    x := comptime 20 + 22
    if x != 42:
        return 1
    return 0
"""
    with tempfile.NamedTemporaryFile(suffix=".fab", mode="w", delete=False) as f:
        f.write(code)
        path = f.name
    try:
        res = subprocess.run([CFABRIC, path], capture_output=True, text=True, timeout=15)
        assert res.returncode == 0, f"cfabric failed: {res.stderr}"
    finally:
        os.unlink(path)
    print("  [PASS] .fab defer & comptime (defer free(buf), comptime 20 + 22)")


def test_parallel_relu():
    # The i64 loop variable fits the affine proof domain for an i32 extent.
    code = """
extern malloc(sz: u64) -> *f32
extern free(p: *f32)
relu(x: *f32, n: i32):
    for i in 0..<n:
        if x[i] < 0.0:
            x[i] = 0.0
main() -> i32:
    n: i32 = 1048579
    x: *f32 = malloc(4*n)
    for i in 0..<n:
        x[i] = i % 31 - 15
    relu(x, n)
    for i in 0..<n:
        expected: f32 = -1.0
        if i % 31 > 15:
            expected = i % 31 - 15
        else:
            expected = 0.0
        if x[i] != expected:
            return 1
    free(x)
    return 0
"""
    for width in ("i32", "i64"):
        src = code.replace("n: i32", "n: " + width)
        result = subprocess.run(
            [CFABRIC, "--parallel=4", "--explain-parallel", "--lang=fab", "-e", src],
            capture_output=True, text=True, timeout=15)
        assert result.returncode == 0, result.stderr
        if width == "i32":
            assert "[dispatch] chunks=32 " in result.stderr, result.stderr
        else:
            assert "unproven pointer independence" in result.stderr, result.stderr
            assert "[dispatch]" not in result.stderr, result.stderr
    print("  [PASS] .fab parallel ReLU with bounded indices and wide fallback")


def test_stack():
    code = """
main():
    s: stack[int] = stack()
    s | push(10) | push(20) | swap | dup
    if s.len != 3:
        return 1
    if s.data[0] != 20 or s.data[1] != 10 or s.data[2] != 10:
        return 2
    s.drop()
    if s.len != 2:
        return 3
    return 0
"""
    with tempfile.NamedTemporaryFile(suffix=".fab", mode="w", delete=False) as f:
        f.write(code)
        path = f.name
    try:
        res = subprocess.run([CFABRIC, path], capture_output=True, text=True, timeout=15)
        assert res.returncode == 0, f"cfabric failed: {res.stderr}"
    finally:
        os.unlink(path)
    print("  [PASS] .fab Forth-style stack (push, swap, dup, drop, len)")


if __name__ == "__main__":
    test_cli()
    test_libcfabric()
    test_range_dot()
    test_range_dot(indexed=True)
    test_indexed_sum()
    test_natural_types()
    test_half_open_ranges()
    test_parallel_relu()
    test_loops()
    test_modules()
    test_destructuring()
    test_enum()
    test_result()
    test_struct_with()
    test_methods()
    test_method_field_collision()
    test_lists()
    test_forth_word_factoring()
    test_inline_test_block()
    test_defer_comptime()
    test_stack()
