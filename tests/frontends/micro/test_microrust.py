#!/usr/bin/env python3
"""Language and direct IR regression tests for src/frontend/rust/."""

import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CF = os.path.join(ROOT, "cfabric")


def run_rs(src, expect_out=None, expect_fail=False):
    with tempfile.NamedTemporaryFile(mode="w", suffix=".rs", delete=False) as f:
        f.write(src)
        path = f.name
    try:
        res = subprocess.run([CF, path], capture_output=True, text=True)
        if expect_fail:
            assert res.returncode != 0, f"expected failure, got exit 0:\n{res.stdout}"
            return res.stderr
        assert res.returncode == 0, f"unexpected failure ({res.returncode}):\n{res.stderr}"
        if expect_out is not None:
            assert res.stdout.strip() == expect_out, (
                f"expected {expect_out!r}, got {res.stdout.strip()!r}"
            )
        return res.stdout
    finally:
        os.unlink(path)


def test_examples():
    for rel, expected in [
        ("examples/micro/rust/sum_sq.rs", "385"),
        ("examples/fpga/mimas_v2/vga_bars.rs", "538"),
    ]:
        res = subprocess.run([CF, os.path.join(ROOT, rel)], capture_output=True, text=True)
        assert res.returncode == 0, f"{rel} failed:\n{res.stderr}"
        assert res.stdout.strip() == expected, f"{rel}: {res.stdout!r} != {expected!r}"


def test_core_language():
    # Implicit tail return + forward call + precedence + hex/bin/underscore literals
    run_rs(
        """
        /* nested /* block */ comment */
        fn main() -> i32 {
            let x: i64 = compute(0x10, 0b1_010);
            println!("{}", x);
            0
        }
        fn compute(a: i64, b: i64) -> i64 {
            a + b * 2 - 1
        }
        """,
        expect_out="35",
    )

    # if/else expression, while, loop/break/continue, for ..= inclusive
    run_rs(
        """
        fn max2(a: i64, b: i64) -> i64 {
            if a > b { a } else { b }
        }
        fn main() -> i32 {
            let mut s: i64 = 0;
            for i in 1..=5 {
                s += i;
            }
            let mut w: i64 = 0;
            while w < 4 {
                w += 1;
            }
            let mut k: i64 = 0;
            loop {
                k += 1;
                if k == 2 { continue; }
                if k >= 5 { break; }
                s += k;
            }
            let r: i64 = max2(s, w) + (3.7 as i64);
            println!("{}", r);
            0
        }
        """,
        expect_out="26",
    )


def test_diagnostics():
    err = run_rs(
        "fn main() -> i32 {\n    let x: i32 = ;\n    0\n}\n",
        expect_fail=True,
    )
    assert "rust:" in err, f"expected rust diagnostic prefix, got: {err!r}"
    assert "2:" in err, f"expected line 2 in diagnostic, got: {err!r}"

    err = run_rs(
        "fn main() -> i32 {\n    let x: i64 = 1;\n    x = 2;\n    0\n}\n",
        expect_fail=True,
    )
    assert "immutable" in err, f"expected immutable diagnostic, got: {err!r}"

    err = run_rs(
        "fn main() -> i32 {\n    println!(\"{}\", missing);\n    0\n}\n",
        expect_fail=True,
    )
    assert "undefined variable" in err, f"expected undefined var diagnostic, got: {err!r}"

    err = run_rs(
        "fn add(a: i64, b: i64) -> i64 { a + b }\nfn main() -> i32 {\n    add(1);\n    0\n}\n",
        expect_fail=True,
    )
    assert "expects 2 argument" in err, f"expected arity diagnostic, got: {err!r}"

    err = run_rs(
        "struct Point { x: i32, y: i32 }\nfn main() -> i32 {\n    let p = Point { x: 1, z: 2 };\n    0\n}\n",
        expect_fail=True,
    )
    assert "no field 'z'" in err, f"expected unknown field diagnostic, got: {err!r}"

    err = run_rs(
        "enum Dir { Up, Down }\nfn main() -> i32 {\n    let d = Dir::Side;\n    0\n}\n",
        expect_fail=True,
    )
    assert "no variant 'Side'" in err, f"expected unknown variant diagnostic, got: {err!r}"

    err = run_rs(
        "fn main() -> i32 {\n    let x: i32 = 5;\n    println!(\"{}\", x[0]);\n    0\n}\n",
        expect_fail=True,
    )
    assert "non-array" in err, f"expected non-array index diagnostic, got: {err!r}"

    err = run_rs(
        "struct Counter { n: i32 }\n"
        "impl Counter {\n"
        "    fn add(&mut self, v: i32) { self.n += v; }\n"
        "    fn get(&self) -> i32 { self.n }\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    let mut c = Counter { n: 1 };\n"
        "    c.add(c.get());\n"
        "    0\n"
        "}\n",
        expect_fail=True,
    )
    assert "also borrowed" in err, f"expected aliasing borrow diagnostic, got: {err!r}"

    err = run_rs(
        "trait Score { fn score(&self) -> i32; }\n"
        "struct Plain { x: i32 }\n"
        "fn read_score<T: Score>(x: T) -> i32 { x.score() }\n"
        "fn main() -> i32 {\n"
        "    let p = Plain { x: 1 };\n"
        "    println!(\"{}\", read_score(p));\n"
        "    0\n"
        "}\n",
        expect_fail=True,
    )
    assert "does not implement trait 'Score'" in err, f"expected trait bound diagnostic, got: {err!r}"

    err = run_rs(
        "enum Light { Red, Yellow, Green }\n"
        "fn main() -> i32 {\n"
        "    let l = Light::Red;\n"
        "    let x: i32 = match l {\n"
        "        Light::Red => 1,\n"
        "        Light::Green => 2,\n"
        "    };\n"
        "    println!(\"{}\", x);\n"
        "    0\n"
        "}\n",
        expect_fail=True,
    )
    assert "non-exhaustive match" in err and "Yellow" in err, f"expected exhaustiveness diagnostic, got: {err!r}"

    err = run_rs(
        "fn main() -> i32 {\n"
        "    let b: bool = true;\n"
        "    let x: i32 = match b {\n"
        "        true => 1,\n"
        "    };\n"
        "    println!(\"{}\", x);\n"
        "    0\n"
        "}\n",
        expect_fail=True,
    )
    assert "non-exhaustive match on bool" in err and "false" in err, f"expected bool exhaustiveness diagnostic, got: {err!r}"


def test_tier3a_features():
    # Fixed-size arrays, repeat init [0; 4], indexing, mutation
    run_rs(
        """
        fn main() -> i32 {
            let a: [i32; 4] = [10, 20, 30, 40];
            let mut b = [0; 4];
            let mut sum: i32 = 0;
            for i in 0..4 {
                b[i] = a[i] + 1;
                sum += b[i];
            }
            println!("{}", sum);
            0
        }
        """,
        expect_out="104",
    )

    # C-style enum + match (variants, |, ..=, _) + impl associated fn
    run_rs(
        """
        enum Dir { North, East, South, West }
        struct Vec2 { x: i32, y: i32 }
        impl Vec2 {
            fn make(x: i32, y: i32) -> Vec2 {
                Vec2 { x: x, y: y }
            }
            fn score(v: Vec2, d: Dir) -> i32 {
                match d {
                    Dir::North | Dir::South => v.y,
                    Dir::East => v.x + 1,
                    _ => v.x - 1,
                }
            }
        }
        fn classify(n: i32) -> i32 {
            match n {
                0..=5 => 10,
                6 | 7 => 20,
                _ => 30,
            }
        }
        fn main() -> i32 {
            let v: Vec2 = Vec2::make(10, 5);
            let r: i32 = Vec2::score(v, Dir::East) + classify(4) + classify(7);
            println!("{}", r);
            0
        }
        """,
        expect_out="41",
    )


def test_tier2_features():
    # Lexical shadowing + inner block scope + constant folding (incl. if true)
    run_rs(
        """
        fn main() -> i32 {
            let x: i64 = 10;
            {
                let x: i64 = x + 5;
                println!("{}", x);
            }
            let folded: i64 = if (2 * 3 == 6) { x + (100 / 4) } else { 0 };
            println!("{}", folded);
            0
        }
        """,
        expect_out="15\n35",
    )

    # Struct definitions, literals, field reads, and mutable field writes
    run_rs(
        """
        struct Vec2 { x: i32, y: i32 }
        #[hw]
        fn dot2(a: Vec2, b: Vec2) -> i32 {
            a.x * b.x + a.y * b.y
        }
        fn main() -> i32 {
            let mut v = Vec2 { x: 3, y: 4 };
            v.x = 5;
            let w: Vec2 = Vec2 { x: 2, y: 10 };
            println!("{}", dot2(v, w));
            0
        }
        """,
        expect_out="50",
    )


def test_verilog():
    verilator = shutil.which("verilator")
    yosys = shutil.which("yosys")
    with tempfile.TemporaryDirectory() as tmp:
        for rel in [
            "examples/fpga/mimas_v2/vga_bars.rs",
            "examples/micro/rust/sum_sq.rs",
        ]:
            out_v = os.path.join(tmp, os.path.basename(rel).replace(".rs", ".v"))
            res = subprocess.run(
                [CF, "--verilog", "-o", out_v, os.path.join(ROOT, rel)],
                capture_output=True, text=True,
            )
            assert res.returncode == 0, f"--verilog {rel} failed:\n{res.stderr}"
            if verilator:
                vr = subprocess.run(
                    [verilator, "--lint-only", "-Wno-WIDTHEXPAND", "-Wno-WIDTHTRUNC", "-Wno-MULTITOP", out_v],
                    capture_output=True, text=True,
                )
                assert vr.returncode == 0, f"verilator failed on {rel}:\n{vr.stderr}"
            if yosys:
                yr = subprocess.run(
                    [yosys, "-q", "-p", f"read_verilog {out_v}; proc; check"],
                    capture_output=True, text=True,
                )
                assert yr.returncode == 0, f"yosys failed on {rel}:\n{yr.stderr}"

        # Tier 6-8 HLS regression: type alias, shorthand struct + ..base,
        # tuple destructuring, Option<T> prelude, and if let -> Verilog.
        hls_rs = os.path.join(tmp, "tier9_hls.rs")
        hls_v = os.path.join(tmp, "tier9_hls.v")
        with open(hls_rs, "w") as f:
            f.write(
                "type Word = i32;\n"
                "struct Pt { x: Word, y: Word }\n"
                "#[hw]\n"
                "fn compute(x: Word, y: Word) -> Word {\n"
                "    let p1 = Pt { x, y };\n"
                "    let p2 = Pt { x: x + 1, ..p1 };\n"
                "    let (a, b) = (p2.x, p2.y);\n"
                "    let mut acc: Word = a + b;\n"
                "    let opt: Option<i32> = Option::<i32>::Some(4);\n"
                "    if let Option::<i32>::Some(v) = opt {\n"
                "        acc += v;\n"
                "    }\n"
                "    acc\n"
                "}\n"
                "fn main() -> i32 { compute(1, 2) }\n"
            )
        res = subprocess.run([CF, "--verilog", "-o", hls_v, hls_rs], capture_output=True, text=True)
        assert res.returncode == 0, f"--verilog tier9_hls.rs failed:\n{res.stderr}"
        if verilator:
            vr = subprocess.run(
                [verilator, "--lint-only", "-Wno-WIDTHEXPAND", "-Wno-WIDTHTRUNC", "-Wno-MULTITOP", hls_v],
                capture_output=True, text=True,
            )
            assert vr.returncode == 0, f"verilator failed on tier9_hls.rs:\n{vr.stderr}"


def test_tier3b_features():
    # const items + self / &self / &mut self methods + micro-grep-style byte matcher
    run_rs(
        """
        const BASE_SCORE: i32 = 10 * 2;
        enum Kind { Miss, Hit }
        struct Counter {
            hits: i32,
        }
        impl Counter {
            fn new() -> Counter {
                Counter { hits: 0 }
            }
            fn record(&mut self, k: Kind) {
                let inc: i32 = match k {
                    Kind::Hit => 1,
                    Kind::Miss => 0,
                };
                self.hits += inc;
            }
            fn total(&self) -> i32 {
                self.hits + BASE_SCORE
            }
            fn add_bonus(self, b: i32) -> i32 {
                self.hits + b
            }
        }
        fn main() -> i32 {
            // Byte stream representing "ababa" searched for 'a' (97)
            let buf: [u8; 5] = [97, 98, 97, 98, 97];
            let mut c = Counter::new();
            for i in 0..5 {
                let k: Kind = if buf[i] == 97 { Kind::Hit } else { Kind::Miss };
                c.record(k);
            }
            println!("{}", c.total() + c.add_bonus(5));
            0
        }
        """,
        expect_out="31",
    )


def test_tier4a_borrow_and_init():
    # Valid: initialized on both branches + moved variable restored by reassignment
    run_rs(
        """
        struct BoxVal { v: i32 }
        fn take(b: BoxVal) -> i32 { b.v }
        fn main() -> i32 {
            let mut x: i32;
            if 1 < 2 { x = 10; } else { x = 20; }
            let mut b = BoxVal { v: x };
            let r1: i32 = take(b);
            b = BoxVal { v: 5 };
            let r2: i32 = take(b);
            println!("{}", r1 + r2);
            0
        }
        """,
        expect_out="15",
    )

    # Error: uninitialized read
    err = run_rs(
        "fn main() -> i32 {\n    let x: i32;\n    println!(\"{}\", x);\n    0\n}\n",
        expect_fail=True,
    )
    assert "uninitialized" in err, f"expected uninitialized diagnostic, got: {err!r}"

    # Error: partial branch init
    err = run_rs(
        "fn main() -> i32 {\n    let mut x: i32;\n    if 1 < 2 { x = 1; }\n    println!(\"{}\", x);\n    0\n}\n",
        expect_fail=True,
    )
    assert "uninitialized" in err, f"expected partial-init diagnostic, got: {err!r}"

    # Error: use after move
    err = run_rs(
        """
        struct S { a: i32 }
        fn drop_s(s: S) -> i32 { s.a }
        fn main() -> i32 {
            let s = S { a: 7 };
            let r = drop_s(s);
            println!("{}", s.a + r);
            0
        }
        """,
        expect_fail=True,
    )
    assert "moved" in err, f"expected moved diagnostic, got: {err!r}"

    # Error: &mut self on immutable variable
    err = run_rs(
        """
        struct C { n: i32 }
        impl C {
            fn inc(&mut self) { self.n += 1; }
        }
        fn main() -> i32 {
            let c = C { n: 0 };
            c.inc();
            0
        }
        """,
        expect_fail=True,
    )
    assert "cannot borrow immutable" in err, f"expected mut-borrow diagnostic, got: {err!r}"


def test_tier5_roadmap():
    # Delayed immutable init (assigned once across both branches)
    run_rs(
        """
        fn main() -> i32 {
            let x: i32;
            if 1 < 2 { x = 10; } else { x = 20; }
            println!("{}", x);
            0
        }
        """,
        expect_out="10",
    )

    # Error: second assignment to delayed-init immutable variable
    err = run_rs(
        "fn main() -> i32 {\n    let x: i32;\n    x = 1;\n    x = 2;\n    0\n}\n",
        expect_fail=True,
    )
    assert "immutable" in err, f"expected double-init immutable diagnostic, got: {err!r}"

    # Struct array field + self.arr[i] = v;
    run_rs(
        """
        struct Buf { data: [i32; 4] }
        impl Buf {
            fn set(&mut self, i: usize, v: i32) {
                self.data[i] = v;
            }
            fn get(&self, i: usize) -> i32 {
                self.data[i]
            }
        }
        fn main() -> i32 {
            let mut b = Buf { data: [0; 4] };
            b.set(0, 12);
            b.set(3, 30);
            println!("{}", b.get(0) + b.get(3));
            0
        }
        """,
        expect_out="42",
    )

    # Tagged enum with payload + destructuring match
    run_rs(
        """
        enum OptI32 { None, Some(i32) }
        fn unwrap_or(o: OptI32, d: i32) -> i32 {
            match o {
                OptI32::Some(v) => v,
                OptI32::None => d,
            }
        }
        fn main() -> i32 {
            let a: OptI32 = OptI32::Some(40);
            let b: OptI32 = OptI32::None;
            println!("{}", unwrap_or(a, 0) + unwrap_or(b, 2));
            0
        }
        """,
        expect_out="42",
    )

    # Tuples: creation, function return, .0 / .1 indexing
    run_rs(
        """
        fn swap(a: i32, b: i32) -> (i32, i32) {
            (b, a)
        }
        fn main() -> i32 {
            let t: (i32, i32) = swap(10, 32);
            println!("{}", t.0 + t.1);
            0
        }
        """,
        expect_out="42",
    )

    # Slices: &[T], &arr coercion, s.len(), s[i]
    run_rs(
        """
        fn sum_slice(data: &[u8]) -> u32 {
            let mut acc: u32 = 0;
            let mut i: usize = 0;
            while i < data.len() {
                acc += data[i] as u32;
                i += 1;
            }
            acc
        }
        fn main() -> i32 {
            let buf: [u8; 4] = [10, 12, 8, 12];
            println!("{}", sum_slice(&buf));
            0
        }
        """,
        expect_out="42",
    )

    # Generic function monomorphization (inferred per concrete call site)
    run_rs(
        """
        fn max_of<T>(a: T, b: T) -> T {
            if a > b { a } else { b }
        }
        fn id<T>(x: T) -> T { x }
        fn main() -> i32 {
            let a: i32 = max_of(10i32, 32i32);
            let b: i64 = id(10i64);
            println!("{}", (a as i64) + b);
            0
        }
        """,
        expect_out="42",
    )

    # Traits + pub + impl Trait for Type
    run_rs(
        """
        pub trait Accum {
            fn add(&mut self, v: i32);
            fn value(&self) -> i32;
        }
        pub struct Sum { n: i32 }
        impl Accum for Sum {
            fn add(&mut self, v: i32) { self.n += v; }
            fn value(&self) -> i32 { self.n }
        }
        fn main() -> i32 {
            let mut s = Sum { n: 10 };
            s.add(32);
            println!("{}", s.value());
            0
        }
        """,
        expect_out="42",
    )

    # Error: missing trait method
    err = run_rs(
        """
        trait Foo {
            fn a(&self) -> i32;
            fn b(&self) -> i32;
        }
        struct Bar { x: i32 }
        impl Foo for Bar {
            fn a(&self) -> i32 { self.x }
        }
        fn main() -> i32 { 0 }
        """,
        expect_fail=True,
    )
    assert "missing method 'b'" in err, f"expected missing trait method diagnostic, got: {err!r}"

    # Byte-string literals (b"...") as &[u8] + inline mod / use
    run_rs(
        """
        mod bytes {
            pub fn first_and_len(s: &[u8]) -> u32 {
                (s[0] as u32) + (s.len() as u32)
            }
        }
        use bytes::first_and_len;
        fn main() -> i32 {
            let s: &[u8] = b"hello";
            println!("{}", first_and_len(s));
            0
        }
        """,
        expect_out="109",
    )

    # Non-capturing closures: || expr and |a: i32, b: i32| expr
    run_rs(
        """
        fn main() -> i32 {
            let base = || 10;
            let add = |a: i32, b: i32| -> i32 { a + b };
            println!("{}", (base() as i32) + add(12, 20));
            0
        }
        """,
        expect_out="42",
    )

    # Capturing closures + '?' early-return propagation on tagged enums
    run_rs(
        """
        enum OptI32 { None, Some(i32) }
        fn checked_add(a: OptI32, b: OptI32) -> OptI32 {
            let x: i32 = a?;
            let y: i32 = b?;
            OptI32::Some(x + y)
        }
        fn unwrap_or(o: OptI32, d: i32) -> i32 {
            match o {
                OptI32::Some(v) => v,
                OptI32::None => d,
            }
        }
        fn main() -> i32 {
            let bias: i32 = 2;
            let add_bias = |v: i32| -> i32 { v + bias };
            let r1: OptI32 = checked_add(OptI32::Some(10), OptI32::Some(30));
            let r2: OptI32 = checked_add(OptI32::Some(10), OptI32::None);
            println!("{}", add_bias(unwrap_or(r1, 0)) + unwrap_or(r2, 0));
            0
        }
        """,
        expect_out="42",
    )


def test_tier6_generics_and_traits():
    # Generic structs and enums: Pair<T, U>, Opt<T>, Res<T, E> + '?'
    run_rs(
        """
        struct Pair<T, U> { a: T, b: U }
        enum Opt<T> { None, Some(T) }
        enum Res<T, E> { Err(E), Ok(T) }
        fn add_opts(a: Opt<i32>, b: Opt<i32>) -> Opt<i32> {
            let x: i32 = a?;
            let y: i32 = b?;
            Opt::<i32>::Some(x + y)
        }
        fn unwrap_opt(o: Opt<i32>) -> i32 {
            match o {
                Opt::<i32>::Some(v) => v,
                Opt::<i32>::None => 0,
            }
        }
        fn unwrap_res(r: Res<i32, i32>) -> i32 {
            match r {
                Res::<i32, i32>::Ok(v) => v,
                Res::<i32, i32>::Err(e) => e,
            }
        }
        fn main() -> i32 {
            let p: Pair<i32, bool> = Pair::<i32, bool> { a: 40, b: true };
            let r: Res<i32, i32> = Res::<i32, i32>::Ok(2);
            let o: Opt<i32> = add_opts(Opt::<i32>::Some(10), Opt::<i32>::Some(30));
            let base: i32 = if p.b { p.a } else { 0 };
            println!("{}", base + unwrap_res(r) + unwrap_opt(o) - 40);
            0
        }
        """,
        expect_out="42",
    )

    # Trait bounds on generic functions + concrete impl on generic enum
    run_rs(
        """
        trait Score { fn score(&self) -> i32; }
        struct Boxed { val: i32 }
        impl Score for Boxed {
            fn score(&self) -> i32 { self.val * 2 }
        }
        enum Opt<T> { None, Some(T) }
        impl Opt<i32> {
            fn unwrap_or(&self, d: i32) -> i32 {
                match self {
                    Opt::<i32>::Some(v) => v,
                    Opt::<i32>::None => d,
                }
            }
        }
        fn double_score<T: Score>(x: T) -> i32 {
            x.score()
        }
        fn main() -> i32 {
            let b = Boxed { val: 20 };
            let o: Opt<i32> = Opt::<i32>::Some(2);
            println!("{}", double_score(b) + o.unwrap_or(0));
            0
        }
        """,
        expect_out="42",
    )


def test_tier7_patterns_and_sugar():
    # Built-in Option<T> / Result<T, E> prelude + '?' with no enum declaration
    run_rs(
        """
        fn add_pair(a: Option<i32>, b: Option<i32>) -> Option<i32> {
            let x: i32 = a?;
            let y: i32 = b?;
            Option::<i32>::Some(x + y)
        }
        fn wrap_ok(v: i32) -> Result<i32, i32> {
            Result::<i32, i32>::Ok(v)
        }
        fn main() -> i32 {
            let r: i32 = match add_pair(Option::<i32>::Some(10), Option::<i32>::Some(30)) {
                Option::<i32>::Some(v) => v,
                Option::<i32>::None => 0,
            };
            let k: i32 = match wrap_ok(2) {
                Result::<i32, i32>::Ok(v) => v,
                Result::<i32, i32>::Err(e) => e,
            };
            println!("{}", r + k);
            0
        }
        """,
        expect_out="42",
    )

    # if let / while let with built-in Option<T> prelude
    run_rs(
        """
        fn next_val(n: i32) -> Option<i32> {
            if n > 0 { Option::<i32>::Some(n) } else { Option::<i32>::None }
        }
        fn main() -> i32 {
            let mut sum: i32 = 0;
            let mut cur: i32 = 5;
            while let Option::<i32>::Some(v) = next_val(cur) {
                sum += v;
                cur -= 1;
            }
            if let Option::<i32>::Some(x) = Option::<i32>::Some(27) {
                sum += x;
            } else {
                sum += 999;
            }
            if let Option::<i32>::Some(_) = Option::<i32>::None {
                sum += 999;
            }
            println!("{}", sum);
            0
        }
        """,
        expect_out="42",
    )

    # Built-in Option/Result helper methods: is_some/is_none/is_ok/is_err/unwrap/unwrap_or
    run_rs(
        """
        fn main() -> i32 {
            let a: Option<i32> = Option::<i32>::Some(20);
            let b: Option<i32> = Option::<i32>::None;
            let c: Result<i32, i32> = Result::<i32, i32>::Ok(10);
            let d: Result<i32, i32> = Result::<i32, i32>::Err(5);
            let mut total: i32 = 0;
            if a.is_some() { total += a.unwrap(); }
            if b.is_none() { total += b.unwrap_or(8); }
            if c.is_ok() { total += c.unwrap(); }
            if d.is_err() { total += d.unwrap_or(4); }
            println!("{}", total);
            0
        }
        """,
        expect_out="42",
    )

    # Tuple destructuring in let: let (a, mut b) = pair;
    run_rs(
        """
        fn make_pair(x: i32) -> (i32, i32) {
            (x, x + 2)
        }
        fn main() -> i32 {
            let (a, mut b) = make_pair(14);
            b += 10;
            let (c, _) = (2, 99);
            println!("{}", a + b + c);
            0
        }
        """,
        expect_out="42",
    )


def test_tier8_to_11_ergonomics():
    # Struct shorthand init (Point { x, y }), struct update (..p), type aliases, char literals
    run_rs(
        """
        type Coord = i32;
        struct Point { x: Coord, y: Coord }
        fn main() -> i32 {
            let x: Coord = 10;
            let y: Coord = 12;
            let p1 = Point { x, y };
            let p2 = Point { x: 20, ..p1 };
            let ch: i32 = 'A' - 55;
            println!("{}", p2.x + p2.y + ch);
            0
        }
        """,
        expect_out="42",
    )

    # Byte literal b'A', exhaustive bool match, and multi-file `mod helper;`
    with tempfile.TemporaryDirectory() as tmp:
        with open(os.path.join(tmp, "helper.rs"), "w") as f:
            f.write("pub fn add_bias(v: u8) -> i32 { (v as i32) - 25 }\n")
        main_rs = os.path.join(tmp, "main.rs")
        with open(main_rs, "w") as f:
            f.write(
                "mod helper;\n"
                "use helper::add_bias;\n"
                "fn main() -> i32 {\n"
                "    let b: u8 = b'A';\n"
                "    let flag: bool = true;\n"
                "    let bonus: i32 = match flag { true => 2, false => 0 };\n"
                "    println!(\"{}\", add_bias(b) + bonus);\n"
                "    0\n"
                "}\n"
            )
        res = subprocess.run([CF, main_rs], capture_output=True, text=True)
        assert res.returncode == 0, f"mod helper failed:\n{res.stderr}"
        assert res.stdout.strip() == "42", f"expected '42', got {res.stdout.strip()!r}"

    # Integer wrapping_*/rotate_*/min/max methods + assert!/assert_eq!
    run_rs(
        """
        fn main() -> i32 {
            let x: u32 = 1;
            let r: u32 = x.rotate_left(4).rotate_right(1);
            assert_eq!(r, 8);
            let w: u32 = x.wrapping_add(10).wrapping_mul(3).wrapping_sub(1);
            assert!(w == 32);
            let m: i32 = 10.min(4) + 2.max(6);
            assert_eq!(m, 10);
            println!("{}", r + w + (m as u32) - 8);
            0
        }
        """,
        expect_out="42",
    )
    run_rs(
        """
        fn main() -> i32 {
            assert_eq!(1, 2);
            0
        }
        """,
        expect_fail=True,
    )

    # for x in slice, assert_ne!, and count_ones/leading_zeros/trailing_zeros
    run_rs(
        """
        fn main() -> i32 {
            let arr: [i32; 4] = [2, 3, 4, 5];
            let s: &[i32] = &arr;
            let mut sum: i32 = 0;
            for x in s {
                sum += x;
            }
            assert_eq!(sum, 14);
            assert_ne!(sum, 0);
            let b: u32 = 0x0f;
            let ones: u32 = b.count_ones();
            let tz: u32 = (8 as u32).trailing_zeros();
            let lz: u32 = (0x01000000 as u32).leading_zeros();
            assert_eq!(ones, 4);
            assert_eq!(tz, 3);
            assert_eq!(lz, 7);
            println!("{}", sum + (ones as i32) + (tz as i32) + (lz as i32) + 14);
            0
        }
        """,
        expect_out="42",
    )


def test_tier12_13_drop_labels_macros():
    # Drop / RAII LIFO destructors, labeled loops, unsafe {}, and common attributes
    run_rs(
        """
        #[derive(Copy, Clone)]
        struct Guard { id: i32 }
        impl Drop for Guard {
            fn drop(&mut self) {
                println!("{}", self.id);
            }
        }
        #[inline]
        #[allow(dead_code)]
        fn search() -> i32 {
            let mut found: i32 = 0;
            'outer: for i in 1..6 {
                for j in 1..6 {
                    if i * j == 12 {
                        found = i * 10 + j;
                        break 'outer;
                    }
                }
            }
            unsafe {
                let g1 = Guard { id: 1 };
                let g2 = Guard { id: 2 };
                let _ = g1.id + g2.id;
            }
            found
        }
        fn main() -> i32 {
            let v: i32 = search();
            println!("{}", v);
            0
        }
        """,
        expect_out="2\n1\n34",
    )

    # Move-aware Drop (no double-drop) + minimal single-arm macro_rules!
    run_rs(
        """
        macro_rules! sq {
            ($x:expr) => { ($x) * ($x) };
        }
        macro_rules! add2 {
            ($a:expr, $b:expr) => { ($a) + ($b) };
        }
        struct Tok { id: i32 }
        impl Drop for Tok {
            fn drop(&mut self) {
                println!("{}", self.id);
            }
        }
        fn take(t: Tok) {
            let _ = t.id;
        }
        fn main() -> i32 {
            let t = Tok { id: 99 };
            take(t);
            let v: i32 = add2!(sq!(6), 6);
            println!("{}", v);
            0
        }
        """,
        expect_out="99\n42",
    )


def test_unicode_char_escapes():
    run_rs(r'''fn main() { println!(r##"a"#b\nc"##); }''', r'a"#b\nc')
    run_rs(r'''fn main() { println!(r"a\nb"); }''', r'a\nb')
    run_rs(r"""
        fn main() -> i32 {
            assert_eq!('Σ' as u32, 0x3a3);
            assert_eq!('€' as u32, 0x20ac);
            assert_eq!('🦀' as u32, 0x1f980);
            assert_eq!('\u{1_f980}' as u32, 0x1f980);
            assert_eq!('\u{10ffff}' as u32, 0x10ffff);
            0
        }
    """)
    for literal in ["b'Σ'", r"'\u{}'", r"'\u{D800}'", r"'\u{110000}'", r"b'\u{1}'"]:
        err = run_rs(f"fn main() -> i32 {{ {literal} as i32 }}", expect_fail=True)
        assert "Unicode" in err, err


def test_slice_rest():
    run_rs("""
        fn after_plus(bytes: &[u8]) -> usize {
            match bytes { [b'+', rest @ ..] => rest.len(), [_, ..] => 8, _ => 9 }
        }
        fn main() -> i32 {
            assert_eq!(after_plus(b"+12"), 2);
            let x = match b"x" { [1, 2] | [120] => 42, _ => 0 };
            assert_eq!(x, 42);
            assert_eq!(after_plus(b"+"), 0);
            assert_eq!(after_plus(b"1"), 8);
            assert_eq!(after_plus(b""), 9);
            0
        }
    """)


def test_decl_macros():
    args = ", ".join(f"$arg{i}:expr" for i in range(40))
    values = ", ".join(str(i) for i in range(40))
    run_rs(f"""
        macro_rules! many {{ ({args}) => {{ $arg3 + $arg39 }} }}
        fn main() -> i32 {{ many!({values}) - 42 }}
    """)
    run_rs("""
        macro_rules! def {
            ($name:tt; $body:tt;) => { fn value() -> i32 $body }
        }
        def! { "x86"; { 42 }; }
        fn main() -> i32 { value() - 42 }
    """)
    run_rs("""
        macro_rules! def {
            (@CFG: $cfg:meta;) => { #[cfg($cfg)] fn f() -> i32 { 42 } }
        }
        def! { @CFG: any(false, true); }
        fn main() -> i32 { f() - 42 }
    """)
    run_rs("""
        #[rustc_builtin_macro]
        #[macro_export]
        macro_rules! assert_eq { ($($args:tt)*) => { compile_error!("placeholder") } }
        mod checks {
            use crate::assert_eq;
            pub fn verify() { assert_eq!(42, 42); }
        }
        fn main() -> i32 { checks::verify(); 0 }
    """)
    run_rs("""
        mod api { pub fn answer() -> i32 { 42 } }
        macro_rules! def {
            ($( $tokens:tt )*) => { $( $tokens )* }
        }
        def! { use api::answer; }
        fn main() -> i32 { answer() - 42 }
    """)
    run_rs("""
        macro_rules! def {
            ($($tokens:tt)*) => {
                // Expanding $($tokens)* here would break the comment.
                $($tokens)*
            }
        }
        def! { fn answer() -> i32 {
            42
        } }
        fn main() -> i32 { answer() - 42 }
    """)
    run_rs("""
        macro_rules! def {
            ($a:expr, $b:expr) => { fn value() -> i32 { $b } }
        }
        def! { size_of::<Result<(), Pair<T, U>>>(), 42 }
        fn main() -> i32 { value() - 42 }
    """)
    run_rs("""
        macro_rules! inner {
            (#[doc $($rest:tt)*] $name:ident) => { fn $name() -> i32 { 42 } }
        }
        macro_rules! outer { ($($t:tt)+) => { inner! { $($t)+ } } }
        outer! {
            /// An "answer".
            answer
        }
        fn main() -> i32 { answer() - 42 }
    """)
    run_rs("""
        cfg_select!(any() => { fn value() -> i32 { 0 } }
                    _ => { fn value() -> i32 { 40 } });
        macro_rules! one { () => { 1 } }
        const N: i32 = one!();
        const M: i32 = cfg_select!(any() => 0, _ => 1);
        fn main() -> i32 { value() + N + M - 42 }
    """)
    run_rs("""
        macro_rules! scalar { () => { i32 } }
        macro_rules! def {
            (ty: $ty:ty;) => { fn value() -> $ty { 42 } }
        }
        def! { ty: scalar!(); }
        fn main() -> i32 { value() - 42 }
    """)
    run_rs("""
        macro_rules! def {
            (default: $n:expr;) => { fn value() -> i32 { $n } }
        }
        def! { default: 40 + 2; }
        fn main() -> i32 { value() - 42 }
    """)
    run_rs("""
        macro_rules! def {
            ({ $($it:item)* }) => { $(#[cfg(all())] $it)* }
        }
        def! { { const N: i32 = 40; fn answer() -> i32 { N + 2 } } }
        fn main() -> i32 { answer() - 42 }
    """)
    run_rs("""
        macro_rules! def {
            ([$($m:meta),*]) => { fn answer() -> i32 { ${count($m)} } }
        }
        def! { [all(a, b), target_os = "linux", unix] }
        fn main() -> i32 { answer() - 3 }
    """)
    run_rs("""
        macro_rules! def {
            ($(if $n:ident) else * else { $last:ident }) => {
                $(fn $n() -> i32 { 14 })* fn $last() -> i32 { 14 }
            }
        }
        def! { if a else if b else { c } }
        fn main() -> i32 { a() + b() + c() - 42 }
    """)
    run_rs("""
        macro_rules! def {
            ($a:ty, $b:ty,) => { fn answer() -> i32 { 42 } }
        }
        def! { Pair<T, A>, Vec<U, A>, }
        fn main() -> i32 { answer() - 42 }
    """)
    run_rs("""
        macro_rules! def {
            ($a:ty => $b:ty) => { fn answer() -> i32 { 42 } }
        }
        def! { Simd<T, N> => Pair<A, B> }
        fn main() -> i32 { answer() - 42 }
    """)
    run_rs("""
        macro_rules! def {
            (impl $ty:ty { fn $name:ident }) => { fn $name() -> i32 { 42 } }
        }
        def! { impl Vec<T, N> { fn answer } }
        fn main() -> i32 { answer() - 42 }
    """)
    run_rs(r'''
        macro_rules! def {
            ($size:literal = $name:ident) => { fn $name() -> i32 { 42 } }
        }
        def!("8-bit, \"mask\"" = answer);
        fn main() -> i32 { answer() - 42 }
    ''')
    run_rs("""
        macro_rules! def {
            ($vis:vis $name:ident) => { $vis fn $name() -> i32 { 14 } };
        }
        def!(a);
        def!(pub b);
        def!(pub(crate) c);
        fn main() -> i32 { a() + b() + c() - 42 }
    """)
    run_rs("""
        macro_rules! def {
            ($name:ident ) => { 1 };
            (@impl $name:ident) => { 42 };
        }
        fn main() -> i32 { def!(@impl a) - 42 }
    """)
    run_rs("""
        macro_rules! size {
            ($($name:ident),*) => { ${count($name)} };
        }
        fn main() -> i32 { size!(a,b,c) + size!() - 3 }
    """)
    run_rs("""
        macro_rules! indices {
            ($($name:ident),+) => { 0 $( + ${ignore($name)} ${index()} )+ };
        }
        fn main() -> i32 { indices!(a,b,c,d) - 6 }
    """)
    run_rs("""
        macro_rules! both {
            ($($name:ident)&&+) => { $($name)&&+ };
        }
        fn main() -> i32 {
            let yes = true;
            let no = false;
            if both!(yes && no) { 1 } else { 0 }
        }
    """)
    run_rs("""
        macro_rules! forward {
            ($name:ident) => { forward!(@impl $name) };
            (@impl $name:ident) => { 42 };
        }
        fn main() -> i32 { forward!(answer) - 42 }
    """)
    run_rs("""
        macro_rules! def {
            (#[$attr : meta] $name:ident) => { fn $name() -> i32 { 42 } }
        }
        def! {
            /// Nameable function
            answer
        }
        fn main() -> i32 { answer() - 42 }
    """)
    run_rs("""
        macro_rules! def {
            ($($name : ident),*) => { $(fn $name() -> i32 { 21 })* }
        }
        def!(a,b);
        fn main() -> i32 { a() + b() - 42 }
    """)
    run_rs("""
        macro_rules! def {
            ($($name:ident -> $ret:ty $body:block;)+) => {
                $(fn $name() -> $ret $body)+
            }
        }
        def! { a -> i32 { 40 }; b -> i32 { 2 }; }
        fn main() -> i32 { a() + b() - 42 }
    """)
    run_rs("""
        macro_rules! wrap { ($item:item) => { $item } }
        wrap! { fn first<A,B>(x: A, y: B) -> A { x } }
        fn main() -> i32 { first(42, 2) - 42 }
    """)
    run_rs(r'''
        fn quote() -> u8 { b'"' }
        macro_rules! value { () => { 42 } }
        fn main() -> i32 { value!() - 42 }
    ''')
    run_rs("""
        macro_rules! generate {
            ($name:ident) => {
                fn ${concat($name, _small)}() -> i32 { 42 }
                fn $name() -> i32 { ${concat($name, _small)}() }
            }
        }
        generate!(display_u64);
        fn main() -> i32 { display_u64() - 42 }
    """)
    run_rs("""
        mod types { pub struct Entry { pub value: i32 } }
        macro_rules! def {
            { $name:ident = $t:ty; $($attr:tt)* } => {
                $($attr)* fn $name(x: $t) -> i32 { x.value }
            };
        }
        def! { read = types::Entry; #[inline] }
        fn main() -> i32 { read(types::Entry { value: 42 }) - 42 }
    """)
    run_rs("""
        macro_rules! def {
            ($(($($name:ident)*) => $v:expr),*) => {
                $($(fn $name() -> i32 { $v })*)*
            };
        }
        def! { (a b) => 10 + 1, (c) => (4 * 5) }
        fn main() -> i32 { a() + b() + c() - 42 }
    """)
    run_rs("""
        macro_rules! count {
            () => { 0 };
            ($t:ty $(, $($tail:tt)*)?) => { 1 + count!($($($tail)*)?) };
        }
        fn main() -> i32 { count!((), [u8; 3], &i32, *const i32) - 4 }
    """)
    run_rs("""
        macro_rules! sum {
            () => { 0 };
            ($x:expr, $($rest:tt)*) => { $x + sum!($($rest)*) };
        }
        fn main() -> i32 { sum!(1, 2, 3, 4, 5, 6, 21,) - 42 }
    """)
    err = run_rs("""
        macro_rules! again { () => { again!() }; }
        fn main() -> i32 { again!() }
    """, expect_fail=True)
    assert "macro expansion limit" in err, err
    with tempfile.TemporaryDirectory() as tmp:
        with open(os.path.join(tmp, "main.rs"), "w") as f:
            f.write("mod nested; fn main() {}")
        with open(os.path.join(tmp, "nested.rs"), "w") as f:
            f.write("macro_rules! again { () => { again!() }; } again!()")
        result = subprocess.run([CF, os.path.join(tmp, "main.rs")], capture_output=True, text=True)
        assert result.returncode and "nested.rs" in result.stderr, result.stderr
    run_rs("""
        macro_rules! def {
            ($name:ident($($body:tt)*);) => { fn $name() -> i32 { $($body)* } };
        }
        def!(answer(40 + (1 + 1)););
        fn main() -> i32 { answer() - 42 }
    """)
    run_rs("""
        macro_rules! def {
            ($name:ident<$lt:lifetime>) => {
                fn $name<$lt>(v: &$lt [i32]) -> i32 { v[0] }
            };
        }
        def!(first<'a>);
        fn main() -> i32 { let x: [i32; 1] = [42]; first(&x) - 42 }
    """)
    run_rs("""
        macro_rules! text { (#[doc = $line:literal]) => { $line }; }
        fn main() -> i32 {
            let line = text!(
                ///message
            );
            assert!(line == "message");
            0
        }
    """)
    run_rs("""
        mod types { pub struct Entry { v: i32 } }
        struct Pair<A, B> { a: A, b: B }
        macro_rules! count { ($($t:ty),+) => { 0 $( + core::mem::size_of::<$t>() )+ }; }
        fn main() -> i32 {
            let n = count!(u32, types::Entry, Pair<i32, i32>);
            assert!(n > 4);
            0
        }
    """)
    run_rs("""
        #[rustc_builtin_macro]
        macro_rules! assert { ($cond:expr) => {{ /* compiler built-in */ }}; }
        fn main() -> i32 { assert!(false); 0 }
    """, expect_fail=True)
    run_rs("""
        pub macro calc {
            {add $x:expr} => {{ $x + 2 }},
            [sub $x:expr] => {{ $x - 2 }},
        }
        fn main() -> i32 { let a = calc!(add 40); a - calc!(sub 44) }
    """)
    run_rs("""
        macro_rules! def {
            ($(#[$m:meta])* fn $($sig:tt)*) => { $(#[$m])* fn $($sig)* { 21 } };
        }
        def!(#[inline] fn a() -> i32);
        def!(
            /// A "documented" function.
            /// Another line.
            fn b() -> i32
        );
        fn main() -> i32 { a() + b() - 42 }
    """)
    run_rs("""
        macro_rules! def {
            (@internal $name:ident => $($tokens:tt)*) => { $($tokens)* };
        }
        def! { @internal answer => pub fn answer() -> i32 { 42 } }
        fn main() -> i32 { answer() - 42 }
    """)
    run_rs("""
        macro_rules! def {
            ($( $(#[$m:meta])* $name:ident($n:expr); )+) => {
                $( $(#[$m])* fn $name() -> i32 { $n } )+
            }
        }
        def! { a(20); #[inline] #[allow(unused)] b(22); }
        fn main() -> i32 { a() + b() - 42 }
    """)
    run_rs("""
        fn value() -> i32 { 42 }
        macro_rules! root_value { () => { $crate::value() }; }
        mod inner {
            fn value() -> i32 { 0 }
            pub fn get() -> i32 { root_value!() }
        }
        fn main() -> i32 { inner::get() - 42 }
    """)
    run_rs("""
        macro_rules! def {
            // Emit a function (including its body).
            ($name:ident, // Return value.
             $n:expr) => { fn $name() -> i32 { $n } };
        }
        def!(answer, /* outer /* nested */ */ 42);
        fn main() -> i32 { answer() - 42 }
    """)
    run_rs("""
        macro_rules! def {
            ($($name:ident($value:expr)),+ $(,)?) => (
                $( fn $name() -> i32 { $value } )+
            );
        }
        def!(a(20), b(22),);
        def!(c(42));
        fn main() -> i32 { a() + b() - c() }
    """)
    run_rs("""
        macro_rules! def { ($n:ident) => (pub fn $n() -> i32 { 42 }); }
        macro_rules! inc { ($n:ident) => { $n += 1 }; }
        mod outer { pub mod inner { def!(answer); } }
        fn main() -> i32 {
            let mut n = 0;
            inc!(n);
            outer::inner::answer() - n - 41
        }
    """)
    run_rs("""
        macro_rules! def {
            ($($name:ident: add($v:expr);)*) => (
                $( fn $name() -> i32 { $v } )*
            );
        }
        def! { a: add(10); b: add(32); }
        macro_rules! sum { ($($v:ident),+) => { 0 $( + $v() )+ }; }
        fn main() -> i32 { sum!(a, b) - 42 }
    """)
    run_rs("""
        macro_rules! op {
            (minus, $n:expr) => { 40 - $n };
            (plus, $n:expr) => { 40 + $n };
        }
        fn main() -> i32 { op!(plus, 2) - 42 }
    """)
    run_rs("""
        macro_rules! def {
            ($x:ident) => (def!($x, 42););
            ($x:ident, $v:expr) => (fn $x() -> i32 { $v });
        }
        def! { answer }
        fn main() -> i32 { answer() - 42 }
    """)
    run_rs("""
        macro_rules! def {
            ($name:ident, #[$attr:meta]) => ( #[$attr] fn $name() -> i32 { 42 } );
        }
        def! { answer, #[allow(dead_code, unused)] }
        fn main() -> i32 { answer() - 42 }
    """)
    run_rs("""
        macro_rules! def { ($name:ident) => (fn $name() -> i32 { 40 }); }
        macro_rules! add { ($a:expr, $b:expr) => [($a) + ($b)]; }
        def! { answer }
        fn main() -> i32 {
            println!("{}", add![answer(), /* ] */ 2]);
            0
        }
    """, "42")
    run_rs("""
        #[cfg(feature = "disabled")]
        macro_rules! result { () => { 0 }; }
        macro_rules! result { () => { 42 }; }
        fn main() -> i32 { println!("{}", result!()); 0 }
        #[macro_export]
        macro_rules! last { () => { 1 }; }
    """, "42")
    definitions = "".join(f"macro_rules! m{i} {{ () => {{ {i} }}; }}\n" for i in range(80))
    run_rs(definitions + 'fn main() -> i32 { println!("{}", m0!() + m79!()); 0 }', "79")
    run_rs("""
        macro_rules! r#try { ($x:expr) => { $x + 1 }; }
        fn main() -> i32 {
            let r#type = 20;
            println!("{}", r#try!(r#type) + try!(20));
            0
        }
    """, "42")
    run_rs("""
        mod earlier {
            use crate::later::twice;
            pub fn answer() -> i32 { twice!(21) }
        }
        mod later { pub macro twice($x:expr) { ($x) * 2 } }
        fn main() -> i32 { earlier::answer() - 42 }
    """)
    run_rs("""
        pub macro declare {
            ($name:ident $( -> $ret:ty )? :) => {
                fn $name() $( -> $ret )? { panic!("failed") }
            }
        }
        declare!(stop -> !:);
        fn main() -> i32 { 0 }
    """)
    run_rs("""
        pub macro twice($x:expr) { ($x) * 2 }
        pub(crate) macro choose {
            () => { 2 },
            ($x:expr) => { $x },
        }
        fn main() -> i32 {
            println!("{}", twice!(choose!(20)) + choose!());
            0
        }
    """, "42")


def test_tier14_features():
    # loop returning a value via `break expr;` + multi-arm macro_rules! + panic!/todo!
    run_rs(
        """
        macro_rules! sum {
            () => { 0 };
            ($a:expr) => { $a };
            ($a:expr, $b:expr) => { ($a) + ($b) };
        }
        fn main() -> i32 {
            let mut i: i32 = 0;
            let x: i32 = loop {
                i += 1;
                if i == 7 {
                    break i * 5;
                }
            };
            let y: i32 = sum!() + sum!(2) + sum!(2, 3);
            println!("{}", x + y);
            0
        }
        """,
        expect_out="42",
    )
    run_rs(
        """
        fn main() -> i32 {
            panic!("boom");
            0
        }
        """,
        expect_fail=True,
    )


def test_tier15_features():
    # print! (no newline), matches! macro, const fn, and static items
    run_rs(
        """
        static BASE: i32 = 40;
        const fn add(a: i32, b: i32) -> i32 { a + b }
        fn main() -> i32 {
            let x: i32 = add(BASE, 2);
            if matches!(x, 40..=45) {
                print!("{}", 4);
                println!("{}", 2);
            }
            0
        }
        """,
        expect_out="42",
    )


def test_tier16_mut_slices():
    # &mut [T] slices, indexed mutation s[i] = v, and sub-slicing &arr[lo..hi]
    run_rs(
        """
        fn reverse_slice(s: &mut [i32]) {
            let mut l: usize = 0;
            let mut r: usize = s.len();
            while l + 1 < r {
                r -= 1;
                let tmp: i32 = s[l];
                s[l] = s[r];
                s[r] = tmp;
                l += 1;
            }
        }
        fn main() -> i32 {
            let mut arr: [i32; 5] = [1, 10, 20, 12, 99];
            reverse_slice(&mut arr[1..4]);
            let win: &[i32] = &arr[1..4];
            println!("{}", win[0] + win[1] + win[2]);
            0
        }
        """,
        expect_out="42",
    )


def test_tier17_const_generics():
    # const generics on structs: FixedBuf<T, const N: usize> { data: [T; N] }
    run_rs(
        """
        struct FixedBuf<T, const N: usize> {
            data: [T; N],
            len: usize,
        }
        fn main() -> i32 {
            let mut b: FixedBuf<i32, 4> = FixedBuf::<i32, 4> { data: [10, 12, 20, 0], len: 3 };
            let mut sum: i32 = 0;
            for i in 0..b.len {
                sum += b.data[i];
            }
            println!("{}", sum);
            0
        }
        """,
        expect_out="42",
    )


def test_tier18_raw_ptrs():
    # *const T, *mut T, deref read/write, p.add(n), size_of::<T>()
    run_rs(
        """
        fn main() -> i32 {
            let mut arr: [i32; 3] = [10, 20, 0];
            let s: &mut [i32] = &mut arr;
            let p: *mut i32 = s.as_mut_ptr();
            let mut out: i32 = 0;
            unsafe {
                let q: *mut i32 = p.add(2);
                *q = 4;
                let r: *const i32 = s.as_ptr();
                out = *r + *r.add(1) + *r.add(2) + (size_of::<u64>() as i32);
            }
            println!("{}", out);
            0
        }
        """,
        expect_out="42",
    )


def test_tier19_match_guards():
    # match guards (if cond) and tuple patterns (a, b)
    run_rs(
        """
        fn eval_opt(o: Option<i32>) -> i32 {
            match o {
                Option::<i32>::Some(x) if x > 10 => x,
                Option::<i32>::Some(x) => x + 1,
                Option::<i32>::None => 0,
            }
        }
        fn eval_pair(p: (i32, i32)) -> i32 {
            match p {
                (0, y) => y,
                (x, y) if x == y => x + y,
                (x, y) => x * y,
            }
        }
        fn main() -> i32 {
            let a: i32 = eval_opt(Option::<i32>::Some(20));
            let b: i32 = eval_opt(Option::<i32>::Some(4));
            let c: i32 = eval_pair((0, 7));
            let d: i32 = eval_pair((5, 5));
            println!("{}", a + b + c + d);
            0
        }
        """,
        expect_out="42",
    )


def test_tier20_self_where_assoc():
    # Self type, where clauses, and associated constants on impl
    run_rs(
        """
        trait Score {
            fn score(&self) -> i32;
        }
        struct Vec2 { x: i32, y: i32 }
        impl Vec2 {
            const BASE: i32 = 10;
            fn new(x: i32, y: i32) -> Self {
                Self { x: x, y: y }
            }
        }
        impl Score for Vec2 {
            fn score(&self) -> i32 {
                self.x + self.y
            }
        }
        fn eval<T>(v: T) -> i32 where T: Score {
            v.score()
        }
        fn main() -> i32 {
            let v: Vec2 = Vec2::new(12, 20);
            println!("{}", eval(v) + Vec2::BASE);
            0
        }
        """,
        expect_out="42",
    )


def test_tier21_core_methods():
    # from_le_bytes/from_be_bytes, swap_bytes, saturating_add/sub, abs, clamp, slice swap/is_empty/first/last
    run_rs(
        """
        fn main() -> i32 {
            let b: [u8; 4] = [0x01, 0x02, 0x03, 0x04];
            let le: u32 = u32::from_le_bytes(b);
            let be: u32 = u32::from_be_bytes(b);
            assert_eq!(le, 0x04030201);
            assert_eq!(be, 0x01020304);
            assert_eq!(le.swap_bytes(), be);
            let le_b: [u8; 4] = le.to_le_bytes();
            let be_b: [u8; 4] = be.to_be_bytes();
            assert_eq!(u32::from_le_bytes(le_b), le);
            assert_eq!(u32::from_be_bytes(be_b), be);
            let s1: u8 = (250 as u8).saturating_add(10);
            let s2: u8 = (5 as u8).saturating_sub(10);
            assert_eq!(s1, 255);
            assert_eq!(s2, 0);
            assert_eq!((-7 as i32).abs(), 7);
            assert_eq!((100 as i32).clamp(0, 42), 42);
            let mut arr: [i32; 3] = [10, 20, 32];
            let s: &mut [i32] = &mut arr;
            assert!(!s.is_empty());
            s.swap(0, 2);
            let o: Option<i32> = s.first();
            println!("{}", o.unwrap() + s.last().unwrap());
            0
        }
        """,
        expect_out="42",
    )


def test_tier22_i128_u128():
    # Two-word i128/u128 arithmetic, shifts, and casts
    run_rs(
        """
        fn main() -> i32 {
            let a: u128 = (1 as u128) << 64;
            let b: u128 = 42 as u128;
            let c: u128 = a + b;
            let lo: u64 = c as u64;
            let hi: u64 = (c >> 64) as u64;
            assert_eq!(lo, 42);
            assert_eq!(hi, 1);
            let p: u128 = (6 as u128) * (7 as u128);
            assert_eq!(p as i32, 42);
            let q: u128 = ((1 as u128) << 64) / (1000000000 as u128);
            assert_eq!(q as u64, 18446744073);
            let r: u128 = ((1 as u128) << 64) % (1000000000 as u128);
            assert_eq!(r as u64, 709551616);
            let neg: i128 = -10 as i128;
            let pos: i128 = 52 as i128;
            assert_eq!(((-84 as i128) / (2 as i128)) as i32, -42);
            println!("{}", (neg + pos) as i32);
            0
        }
        """,
        expect_out="42",
    )


def test_modules_and_use():
    run_rs("""
        mod prelude { pub fn value() -> i32 { 40 } }
        #[prelude_import] use prelude::*;
        mod a { pub fn get() -> i32 { value() } }
        mod b { fn value() -> i32 { 2 } pub fn get() -> i32 { value() } }
        fn main() -> i32 { a::get() + b::get() - 42 }
    """)
    run_rs("""
        extern crate self as local;
        fn answer() -> i32 { 42 }
        mod user { use local::answer; pub fn run() -> i32 { answer() } }
        fn main() -> i32 { user::run() - 42 }
    """)
    run_rs("""
        mod primitive { pub use i32; pub use bool; }
        use primitive::i32 as Int;
        fn result(t: primitive::bool) -> Int { if t { 42 } else { 0 } }
        fn main() -> i32 { result(true) - 42 }
    """)
    run_rs("""
        mod defs { pub(crate) macro add($n:expr) { $n + 2 } }
        use defs::add;
        fn main() -> i32 { add!(40) - 42 }
    """)
    run_rs("""
        mod defs { macro_rules! private { () => { 0 } } }
        fn main() -> i32 { private!() }
    """, expect_fail=True)
    run_rs("""
        mod api { pub enum State { Ready, Waiting } }
        use api::State::{self as S, Ready, Waiting};
        fn check(s: S) -> i32 { match s { Ready => 0, Waiting => 1 } }
        fn main() -> i32 { check(Ready) }
    """)
    run_rs("""
        mod a { fn value() -> i32 { 0 } }
        mod b { pub fn value() -> i32 { 42 } }
        mod api { pub use crate::a::*; pub use crate::b::*; }
        use api::value;
        fn main() -> i32 { value() - 42 }
    """)
    run_rs("""
        mod a { fn hidden() -> i32 { 0 } }
        mod api { pub use crate::a::*; }
        use api::hidden;
        fn main() -> i32 { hidden() }
    """, expect_fail=True)
    run_rs("""
        use api::chain;
        mod api {
            mod chain { pub fn chain() -> i32 { 42 } }
            pub use self::chain::chain;
        }
        fn main() -> i32 { chain() - 42 }
    """)
    run_rs("""
        mod api {
            mod chain { pub fn chain() -> i32 { 42 } }
            pub use self::chain::chain;
        }
        use api::chain;
        fn main() -> i32 { chain() - 42 }
    """)
    error = run_rs("""
        mod api {
            mod chain { pub fn chain() -> i32 { 42 } }
            pub use self::chain::chain;
        }
        fn main() -> i32 { api::chain::chain() - 42 }
    """, expect_fail=True)
    assert "private" in error, error
    run_rs("""
        mod api { pub trait A {} pub trait B {} }
        use api::{A as _, B as _};
        fn main() -> i32 { 0 }
    """)
    error = run_rs("use crate::missing as _; fn main() {}", expect_fail=True)
    assert "unresolved import" in error, error
    run_rs("""
        use self::Code::*;
        enum Code { Good, Bad }
        fn check(c: Code) -> i32 { match c { Good => 0, Bad => 1 } }
        fn main() -> i32 { check(Good) + check(Bad) - 1 }
    """)
    run_rs("""
        enum Code { Good, Bad }
        use Code::Good as Success;
        fn main() -> i32 { match Success { Code::Good => 0, Code::Bad => 1 } }
    """)
    with tempfile.TemporaryDirectory() as tmp:
        for name, body in {
            "main.rs": "mod defs; mod prelude; use prelude::value; fn main() -> i32 { value!() - 42 }",
            "defs.rs": "pub macro value() { 42 }",
            "prelude.rs": "mod value {} pub use crate::defs::*;",
        }.items():
            with open(os.path.join(tmp, name), "w") as f:
                f.write(body)
        subprocess.run([CF, os.path.join(tmp, "main.rs")], check=True)

    run_rs("""
        mod api {
            pub fn map() -> i32 { 40 }
            pub mod map { pub fn extra() -> i32 { 2 } }
        }
        use api::map;
        fn main() -> i32 { map() + map::extra() - 42 }
    """)
    with tempfile.TemporaryDirectory() as tmp:
        for name, body in {
            "main.rs": "mod user; mod defs; fn main() -> i32 { user::answer() - 42 }",
            "defs.rs": "pub(crate) macro define() { pub fn answer() -> i32 { 42 } }",
            "user.rs": "crate::defs::define!();",
        }.items():
            with open(os.path.join(tmp, name), "w") as f:
                f.write(body)
        subprocess.run([CF, os.path.join(tmp, "main.rs")], check=True)

    with tempfile.TemporaryDirectory() as tmp:
        for name, body in {
            "main.rs": "mod defs; mod user; fn main() -> i32 { user::answer() - 42 }",
            "defs.rs": "#[macro_export] macro_rules! value { () => { 42 } }",
            "user.rs": "pub fn answer() -> i32 { crate::value!() }",
        }.items():
            with open(os.path.join(tmp, name), "w") as f:
                f.write(body)
        subprocess.run([CF, os.path.join(tmp, "main.rs")], check=True)

    with tempfile.TemporaryDirectory() as tmp:
        for name, body in {
            "main.rs": "mod user; mod defs; fn main() -> i32 { user::answer() - 42 }",
            "user.rs": "use crate::defs::define; const N: i32 = 42; define! { answer }",
            "defs.rs": "pub(crate) macro define($name:ident) { pub fn $name() -> i32 { N } }",
        }.items():
            with open(os.path.join(tmp, name), "w") as f:
                f.write(body)
        subprocess.run([CF, os.path.join(tmp, "main.rs")], check=True)

    with tempfile.TemporaryDirectory() as tmp:
        with open(os.path.join(tmp, "main.rs"), "w") as f:
            f.write("mod defs; use defs::value; fn main() -> i32 { value!() - 42 }")
        with open(os.path.join(tmp, "defs.rs"), "w") as f:
            f.write("#[doc(hidden)] pub(crate) macro value() { 42 }")
        subprocess.run([CF, os.path.join(tmp, "main.rs")], check=True)

    run_rs("""
        mod api {
            pub struct entry { pub code: i32 }
            pub fn entry() -> i32 { 40 }
        }
        use api::entry;
        fn main() -> i32 {
            let item: entry = entry { code: 2 };
            entry() + item.code - 42
        }
    """)
    run_rs("fn f() {} fn f() {} fn main() {}", expect_fail=True)
    run_rs("struct f; fn f() {} fn main() {}", expect_fail=True)
    run_rs("struct f(i32); fn f() {} fn main() {}", expect_fail=True)
    with tempfile.TemporaryDirectory() as tmp:
        with open(os.path.join(tmp, "main.rs"), "w") as f:
            f.write("mod defs; use defs::private_macro; fn main() -> i32 { private_macro!() }")
        with open(os.path.join(tmp, "defs.rs"), "w") as f:
            f.write("macro_rules! private_macro { () => { 0 } }")
        result = subprocess.run([CF, os.path.join(tmp, "main.rs")], capture_output=True, text=True)
        assert result.returncode and "unresolved import" in result.stderr, result.stderr

    with tempfile.TemporaryDirectory() as tmp:
        for name, body in {
            "main.rs": "mod defs; use defs::value as get; fn main() -> i32 { get!() - 42 }",
            "defs.rs": "mod inner; pub(crate) use inner::value;",
            "defs/inner.rs": "macro_rules! value { () => { 42 } } pub(crate) use value;",
        }.items():
            os.makedirs(os.path.dirname(os.path.join(tmp, name)), exist_ok=True)
            with open(os.path.join(tmp, name), "w") as f:
                f.write(body)
        subprocess.run([CF, os.path.join(tmp, "main.rs")], check=True)

    with tempfile.TemporaryDirectory() as tmp:
        with open(os.path.join(tmp, "main.rs"), "w") as f:
            f.write("mod inner; fn main() {}")
        with open(os.path.join(tmp, "inner.rs"), "w") as f:
            f.write("use crate::missing;")
        error = subprocess.run([CF, os.path.join(tmp, "main.rs")], capture_output=True, text=True)
        assert error.returncode and "inner.rs:1" in error.stderr, error.stderr

    with tempfile.TemporaryDirectory() as tmp:
        for name, body in {
            "main.rs": 'include!("items.rs"); fn main() -> i32 { answer!() - 42 }',
            "items.rs": "fn value() -> i32 { 42 } macro_rules! answer { () => { value() } }",
        }.items():
            with open(os.path.join(tmp, name), "w") as f:
                f.write(body)
        subprocess.run([CF, os.path.join(tmp, "main.rs")], check=True)
        with open(os.path.join(tmp, "items.rs"), "w") as f:
            f.write('include!("items.rs");')
        error = subprocess.run([CF, os.path.join(tmp, "main.rs")], capture_output=True, text=True)
        assert error.returncode and "include! expansion limit" in error.stderr, error.stderr

    # Force growth during nested module scans and import resolution.
    modules = "".join(f"mod m{i} {{ pub const V: i32 = {i}; }}\n" for i in range(530))
    aliases = "".join(f"use m{i}::V as n{i};\n" for i in range(530))
    run_rs(modules + aliases + "fn main() -> i32 { n529 - 529 }")

    with tempfile.TemporaryDirectory() as tmp:
        for name, body in {
            "main.rs": "#[macro_use] mod defs; mod sub; fn main() -> i32 { val!() + sub::f() - 42 }",
            "defs.rs": "macro_rules! val { () => { 21 }; }",
            "sub.rs": "pub fn f() -> i32 { val!() }",
        }.items():
            with open(os.path.join(tmp, name), "w") as f:
                f.write(body)
        subprocess.run([CF, os.path.join(tmp, "main.rs")], check=True)

    with tempfile.TemporaryDirectory() as tmp:
        for name, body in {
            "main.rs": "mod outer; fn main() -> i32 { outer::value() - 42 }",
            "outer.rs": '#[path = "alt.rs"] mod inner; pub fn value() -> i32 { inner::get() }',
            "alt.rs": "pub fn get() -> i32 { 42 }",
        }.items():
            with open(os.path.join(tmp, name), "w") as f:
                f.write(body)
        subprocess.run([CF, os.path.join(tmp, "main.rs")], check=True)

    with tempfile.TemporaryDirectory() as tmp:
        os.mkdir(os.path.join(tmp, "outer"))
        for name, body in {
            "main.rs": 'mod outer { #[path = "alt.rs"] pub mod inner; } fn main() -> i32 { outer::inner::get() - 42 }',
            "outer/alt.rs": "pub fn get() -> i32 { 42 }",
            "alt.rs": "pub fn get() -> i32 { 1 }",
        }.items():
            with open(os.path.join(tmp, name), "w") as f:
                f.write(body)
        subprocess.run([CF, os.path.join(tmp, "main.rs")], check=True)

    # Inline modules, qualified paths, use aliases/groups/globs, and
    # collision-free items across modules.
    run_rs(
        """
        mod a {
            pub fn f() -> i32 { 10 }
            pub struct Item { pub v: i32 }
            pub const K: i32 = 1;
            pub enum E { A, B(i32) }
        }
        mod b {
            pub fn f() -> i32 { 20 }
            pub struct Item { pub v: i32 }
        }
        use a::f as af;
        use a::{Item as AItem, K, E};
        use b::f as bf;
        fn f() -> i32 { 5 }
        fn main() -> i32 {
            let x: AItem = AItem { v: 2 };
            let y: b::Item = b::Item { v: 3 };
            let e: E = E::B(4);
            let z: i32 = match e { E::A => 0, E::B(n) => n };
            println!("{}", af() + bf() + f() + K + x.v + y.v + z);
            0
        }
        """,
        expect_out="45",
    )

    # super::, self:: and crate:: paths.
    run_rs(
        """
        const BASE: i32 = 100;
        mod outer {
            pub mod inner {
                pub fn calc(x: i32) -> i32 {
                    super::helper(x) + self::local(x) + crate::BASE
                }
                fn local(x: i32) -> i32 { x * 2 }
            }
            pub fn helper(x: i32) -> i32 { x + 1 }
        }
        use outer::inner::calc;
        fn main() -> i32 {
            println!("{}", calc(5));
            0
        }
        """,
        expect_out="116",
    )

    run_rs("""
        mod outer {
            mod inner {
                pub(in crate::outer) fn a() -> i32 { 40 }
                pub(in super) fn b() -> i32 { 2 }
            }
            pub fn get() -> i32 { inner::a() + inner::b() }
        }
        fn main() -> i32 { outer::get() - 42 }
    """)
    err = run_rs("""
        mod outer { pub mod inner { pub(super) fn hidden() -> i32 { 0 } } }
        use outer::inner::hidden;
        fn main() -> i32 { hidden() }
    """, expect_fail=True)
    assert "private" in err, err

    # pub(crate) visibility across sibling modules and private child access.
    run_rs(
        """
        mod a {
            pub(crate) fn shared() -> i32 { 7 }
            fn hidden() -> i32 { 8 }
            pub fn call_hidden() -> i32 { self::hidden() }
        }
        mod b {
            use crate::a::shared;
            pub fn go() -> i32 { shared() + crate::a::call_hidden() }
        }
        use b::go;
        fn main() -> i32 {
            println!("{}", go());
            0
        }
        """,
        expect_out="15",
    )

    # Private items cannot be imported by a sibling module.
    err = run_rs(
        """
        mod a {
            fn hidden() -> i32 { 8 }
        }
        use a::hidden;
        fn main() -> i32 { println!("{}", hidden()); 0 }
        """,
        expect_fail=True,
    )
    assert "private" in err, f"expected privacy diagnostic, got: {err!r}"

    # Hierarchical file modules: outer/mod.rs + outer/inner.rs.
    with tempfile.TemporaryDirectory() as tmp:
        os.makedirs(os.path.join(tmp, "outer"))
        with open(os.path.join(tmp, "outer", "mod.rs"), "w") as f:
            f.write(
                "pub mod inner;\n"
                "pub fn top() -> i32 { inner::val() + 1 }\n"
            )
        with open(os.path.join(tmp, "outer", "inner.rs"), "w") as f:
            f.write("pub fn val() -> i32 { 41 }\n")
        main_rs = os.path.join(tmp, "main.rs")
        with open(main_rs, "w") as f:
            f.write(
                "mod outer;\n"
                "use outer::top;\n"
                "fn main() -> i32 { println!(\"{}\", top()); 0 }\n"
            )
        res = subprocess.run([CF, main_rs], capture_output=True, text=True)
        assert res.returncode == 0, f"nested file modules failed:\n{res.stderr}"
        assert res.stdout.strip() == "42", res.stdout


def test_cfg_and_test_mode():
    with tempfile.TemporaryDirectory() as tmp:
        src = os.path.join(tmp, "cfg.rs")
        with open(src, "w") as f:
            f.write(
                '#[cfg(feature = "foo")]\nfn which() -> i32 { 10 }\n'
                '#[cfg(not(feature = "foo"))]\nfn which() -> i32 { 20 }\n'
                '#[cfg(all(feature = "foo", test))]\nconst BONUS: i32 = 5;\n'
                '#[cfg(not(test))]\nconst BONUS: i32 = 0;\n'
                'fn main() -> i32 { println!("{}", which() + BONUS); 0 }\n'
            )
        for args, expect in [
            ([], "20"),
            (["--cfg", 'feature="foo"'], "10"),
            (["--cfg", 'feature="foo"', "--cfg", "test"], "15"),
        ]:
            res = subprocess.run([CF, *args, src], capture_output=True, text=True)
            assert res.returncode == 0, f"cfg {args} failed:\n{res.stderr}"
            assert res.stdout.strip() == expect, f"cfg {args}: {res.stdout!r}"

        test_src = os.path.join(tmp, "tests.rs")
        with open(test_src, "w") as f:
            f.write(
                "fn main() -> i32 { 0 }\n"
                "#[test]\nfn passes() { assert_eq!(2 + 2, 4); }\n"
                "#[test]\nfn fails() { assert_eq!(1, 2); }\n"
            )
        binary = os.path.join(tmp, "test_bin")
        res = subprocess.run([CF, "--rust-test", "-o", binary, test_src],
                             capture_output=True, text=True)
        assert res.returncode == 0, f"test harness build failed:\n{res.stderr}"
        listed = subprocess.run([binary, "--list"], capture_output=True, text=True)
        assert listed.returncode == 0, listed.stderr
        names = [line.strip() for line in listed.stdout.splitlines() if line.strip()]
        assert names == ["main::passes", "main::fails"], names
        ok = subprocess.run([binary, "main::passes"], capture_output=True, text=True)
        bad = subprocess.run([binary, "main::fails"], capture_output=True, text=True)
        assert ok.returncode == 0, ok.stderr
        assert bad.returncode != 0
        assert "assertion failed" in (bad.stdout + bad.stderr), bad.stdout + bad.stderr


def test_env_macro():
    with tempfile.TemporaryDirectory() as tmp:
        src = os.path.join(tmp, "env.rs")
        with open(src, "w") as f:
            f.write(
                "fn main() -> i32 {\n"
                '    if env!("MICRO_ENV") == "value" { println!("ok"); }\n'
                '    else { println!("bad"); }\n'
                "    0\n"
                "}\n"
            )
        env = os.environ.copy()
        env.pop("MICRO_ENV", None)
        res = subprocess.run([CF, src], capture_output=True, text=True, env=env)
        assert res.returncode != 0
        assert "environment variable 'MICRO_ENV' is not defined" in res.stderr
        env["MICRO_ENV"] = "value"
        res = subprocess.run([CF, src], capture_output=True, text=True, env=env)
        assert res.returncode == 0, res.stderr
        assert res.stdout.strip() == "ok", res.stdout
        with open(src, "w") as f:
            f.write('fn main() -> i32 { println!("{}", option_env!("MICRO_ENV")); 0 }\n')
        res = subprocess.run([CF, src], capture_output=True, text=True, env=env)
        assert res.returncode != 0
        assert "option_env! is not supported yet" in res.stderr


def test_opaque_types():
    run_rs("""
        fn nested() -> i32 { { let n = 40; { n + 2 } } }
        fn main() -> i32 { nested() - 42 }
    """)
    run_rs("""
        pub unsafe extern "C" fn add(x: i32) -> i32 { x + 1 }
        extern "C" fn safe_add(x: i32) -> i32 { unsafe { let n = add(x); n } }
        fn main() -> i32 { safe_add(41) - 42 }
    """)
    error = run_rs("""
        unsafe extern "C" fn add(x: i32) -> i32 { x + 1 }
        fn main() -> i32 { add(41) - 42 }
    """, expect_fail=True)
    assert "unsafe" in error, error
    run_rs("""
        unsafe extern "C" {
            #[cfg(any())] pub static value: i32;
            #[cfg(any())] pub static mut other: i32;
            safe fn abs(x: i32) -> i32;
        }
        fn main() -> i32 { abs(-42) - 42 }
    """)
    error = run_rs('unsafe extern "C" { static mut counter: i32; } fn main() {}', expect_fail=True)
    assert "unsupported foreign static 'counter'" in error, error
    run_rs("""
        unsafe extern "Rust" {
            type Handle;
            #[cfg(any())] fn unused();
        }
        fn identity(h: *mut Handle) -> *mut Handle { h }
        fn main() -> i32 { 0 }
    """)
    error = run_rs('unsafe extern "Rust" { fn active(); } fn main() {}', expect_fail=True)
    assert "unsupported foreign ABI 'Rust' for 'active'" in error, error
    run_rs("""
        unsafe extern "C" { type Handle; }
        fn identity(h: *mut Handle) -> *mut Handle { h }
        fn main() -> i32 { 0 }
    """)
    run_rs("""
        unsafe extern "C" { type Handle; }
        fn main() -> i32 { let h = Handle {}; 0 }
    """, expect_fail=True)


def test_union():
    run_rs("""
        union Word { x: u32, y: i32 }
        fn main() -> i32 {
            let mut word = Word { x: 41 };
            let mut n = 0;
            unsafe { n = word.y; }
            word.x = 1;
            unsafe { n += word.y; }
            n - 42
        }
    """)
    for body, message in [("let w = Word { x: 0 }; w.y", "unsafe block"),
                          ("let w = Word { x: 0, y: 1 }; 0", "exactly one field")]:
        err = run_rs("union Word { x: u32, y: i32 } fn main() -> i32 {" + body + "}",
                     expect_fail=True)
        assert message in err, err


def test_cfg_select():
    run_rs("""
        crate::cfg_select! {
            any() => { mod missing; }
            all(not(any()), all()) => { fn value() -> i32 { 40 } }
            _ => { fn value() -> i32 { 0 } }
        }
        fn main() -> i32 {
            let v = cfg_select! { any() => 0, _ => 2 };
            value() + v - 42
        }
    """)


def test_const_impl():
    run_rs("""
        fn other() -> i32 { const N: i32 = 1; N }
        fn main() -> i32 {
            let a = N;
            const N: i32 = M + 1;
            const M: i32 = 40;
            { const N: i32 = 5; assert_eq!(N, 5); }
            a + other() - 42
        }
    """)
    run_rs("fn main() -> i32 { { const N: i32 = 1; } N }", expect_fail=True)
    run_rs("fn main() -> i32 { let n = 2; const N: i32 = n; N }", expect_fail=True)
    run_rs("""
        trait Convert { unsafe fn convert(self) -> i32; }
        struct Number { n: i32 }
        impl Convert for Number { unsafe fn convert(self) -> i32 { self.n } }
        fn main() -> i32 { let n = Number { n: 42 }; unsafe { return n.convert() - 42; } }
    """)
    error = run_rs("""
        trait Convert { unsafe fn convert(self) -> i32; }
        struct Number { n: i32 }
        impl Convert for Number { fn convert(self) -> i32 { self.n } }
        fn main() {}
    """, expect_fail=True)
    assert "safety differs" in error, error
    err = run_rs("""
        unsafe fn identity<T>(n: T) -> T { n }
        fn main() -> i32 { identity(42) }
    """, expect_fail=True)
    assert "requires an unsafe block" in err, err
    run_rs("""
        unsafe fn identity<T>(n: T) -> T { n }
        fn main() -> i32 { unsafe { return identity(42) - 42; } }
    """)
    run_rs("""
        trait Convert<T> { fn convert(self) -> T; }
        impl Convert<i32> for i32 { fn convert(self) -> i32 { self } }
        impl Convert<u32> for i32 { fn convert(self) -> u32 { self as u32 } }
        fn main() -> i32 { 0 }
    """)
    err = run_rs("""
        trait Convert<T> { fn convert(self) -> T; }
        impl Convert<u32> for i32 { fn convert(self) -> i32 { self } }
        fn main() {}
    """, expect_fail=True)
    assert "trait return type mismatch" in err, err
    err = run_rs("""
        trait Convert<T> { fn convert(self) -> T; }
        impl Convert<i32> for i32 { fn convert(self) -> i32 { self } }
        impl Convert<i32> for i32 { fn convert(self) -> i32 { self } }
        fn main() {}
    """, expect_fail=True)
    assert "duplicate generic trait implementation" in err, err
    err = run_rs("""
        fn main() -> i32 { Convert::<i32>::convert(42) }
        trait Convert<T> { fn convert(self) -> T; }
    """, expect_fail=True)
    assert "no implementation of Convert<i32>" in err, err
    run_rs("""
        trait Convert<T> { fn convert(self) -> T; }
        impl Convert<i32> for i32 { fn convert(self) -> i32 { self + 1 } }
        impl Convert<u32> for i32 { fn convert(self) -> u32 { (self as u32) + 2u32 } }
        fn choose<T>(n: i32, hint: T) -> T { Convert::<T>::convert(n) }
        fn main() -> i32 {
            assert_eq!(Convert::<i32>::convert(40i32), 41);
            assert_eq!(Convert::<u32>::convert(40i32), 42u32);
            assert_eq!(choose(40, 0i32), 41);
            assert_eq!(choose(40, 0u32), 42u32);
            0
        }
    """)
    run_rs("""
        trait Cast<T> { unsafe fn cast(self) -> T; }
        impl Cast<i32> for f64 { unsafe fn cast(self) -> i32 { self as i32 } }
        fn main() -> i32 { unsafe { return Cast::<i32>::cast(42.5f64) - 42; } }
    """)
    err = run_rs("""
        trait Cast<T> { unsafe fn cast(self) -> T; }
        impl Cast<i32> for f64 { unsafe fn cast(self) -> i32 { self as i32 } }
        fn main() -> i32 { Cast::<i32>::cast(42.5f64) }
    """, expect_fail=True)
    assert "requires an unsafe block" in err, err
    run_rs("""
        fn main() -> i32 {
            #[cfg(any())] const fn add(x: Missing) -> i32 { 0 }
            let n = add(40);
            const fn add(x: i32) -> i32 { x + 2 }
            { fn add(x: i32) -> i32 { x + 1 } assert_eq!(add(40), 41); }
            n - 42
        }
    """)
    run_rs("fn main() -> i32 { let n = 0; fn f() -> i32 { n } f() }", expect_fail=True)
    run_rs("fn main() -> i32 { { fn f() -> i32 { 0 } } f() }", expect_fail=True)
    run_rs("""
        #[macro_export]
        #[rustc_builtin_macro(core_panic)]
        macro_rules! panic { ($($arg:tt)*) => {} }
        fn stop() -> ! { crate::panic!("failed") }
        fn abort() -> ! { stop() }
        fn main() -> i32 { 0 }
    """)
    run_rs("fn stop() -> ! { 42 } fn main() {}", expect_fail=True)
    run_rs("fn stop() -> ! { return; } fn main() {}", expect_fail=True)
    run_rs("""
        fn main() -> i32 { ; { assert!(true); }; ; 0 }
    """)
    run_rs("""
        #[rustc_allow_incoherent_impl] fn main() {}
    """, expect_fail=True)
    run_rs("""
        trait Value: Sized { fn value(self) -> i32; }
        impl Value for i32 { fn value(self) -> i32 { self } }
        fn main() -> i32 { 0 }
    """)
    run_rs("trait Value: Sized + Missing {} fn main() {}", expect_fail=True)
    run_rs("""
        #[macro_export]
        #[rustc_builtin_macro]
        macro_rules! cfg { ($($arg:tt)*) => {} }
        fn main() -> i32 { assert!(crate::cfg!(all())); assert!(!crate::cfg!(any())); 0 }
    """)
    run_rs("""
        struct Number { value: i32 }
        impl Number {
            const STEP: i32 = 2;
            fn answer() -> i32 { 40 + <Self>::STEP }
        }
        fn main() -> i32 { <Number>::answer() - 42 }
    """)
    run_rs("""
        mod values { pub fn n() -> i32 { 40 } pub fn step() -> i32 { 2 } }
        fn main() -> i32 {
            let a = get();
            use crate::values::{n as get, step};
            { use crate::values::step as get; assert_eq!(get(), 2); }
            a + step() - 42
        }
    """)
    run_rs("""
        mod values { pub fn n() -> i32 { 0 } }
        fn main() -> i32 { { use crate::values::n; } n() }
    """, expect_fail=True)
    run_rs("""
        fn main() -> i32 {
            let a: [i32; 3] = [10, 12, 20];
            assert_eq!(a.len(), 3usize);
            let mut n = 0;
            for x in a { n += x; }
            n - 42
        }
    """)
    run_rs("""
        fn main() -> i32 {
            let pairs: [(i32, i32); 2] = [(10, 11), (8, 11)];
            let mut n = 0;
            for (a, mut b) in pairs { b += 1; n += a + b; }
            n - 42
        }
    """)
    run_rs("""
        fn main() -> i32 {
            let mut n = 0;
            for i in (0..5).rev() { if i == 3 { continue; } n = n * 10 + i; }
            assert_eq!(n, 4210);
            for i in (2..2).rev() { n += i; }
            for i in (4..=1).rev() { n += i; }
            assert_eq!(n, 4210);
            let mut m = 0;
            for i in (1..=3).rev() { m = m * 10 + i; }
            assert_eq!(m, 321);
            0
        }
    """)
    run_rs("""
        fn set(a: &mut [i32; 2]) { a[1] = 42; }
        fn read(a: &[i32; 2]) -> i32 { a[1] }
        fn main() -> i32 {
            let mut a: [i32; 2] = [1, 2];
            set(&mut a);
            read(&a) - 42
        }
    """)
    run_rs("""
        fn read(a: &[i32; 2]) -> i32 { a[1] }
        fn main() -> i32 { let a: [i32; 1] = [1]; read(&a) }
    """, expect_fail=True)
    run_rs("""
        fn main() -> i32 {
            let a: [i32; 2] = [40, 2];
            let (x, &y) = (a[0], &a[1]);
            x + y - 42
        }
    """)
    run_rs("""
        fn unwrap(n: Later<i32>) -> i32 {
            match n { Later::Value(x) => x, Later::Empty => 0 }
        }
        enum Later<T> { Empty, Value(T) }
        fn main() -> i32 { unwrap(Later::<i32>::Value(42)) - 42 }
    """)
    run_rs("""
        fn read_raw(n: Later) {}
        fn read(n: Later<i32>) {}
        enum Later<T> { A(T) }
        fn main() {}
    """, expect_fail=True)
    run_rs("""
        fn read(n: Later<i32>) {}
        enum Later<T, U> { A(T), B(U) }
        fn main() {}
    """, expect_fail=True)
    run_rs("""
        fn read(value: Later<'_>) -> i32 { value.n }
        struct Later<'a> { n: i32, data: &'a [i32] }
        fn main() -> i32 {
            let a: [i32; 1] = [1];
            read(Later { n: 42, data: &a }) - 42
        }
    """)
    run_rs("""
        fn read(x: later::Value) -> i32 { x }
        mod later { pub type Value = Inner; type Inner = i32; }
        fn main() -> i32 { read(42) - 42 }
    """)
    error = run_rs("type A = B; type B = A; fn main() {}", expect_fail=True)
    assert "cyclic type alias" in error, error
    err = run_rs("""
        #[macro_export]
        #[rustc_builtin_macro]
        macro_rules! format_args { ($($arg:tt)*) => {} }
        fn main() { let args = crate::format_args!("{:#x}", 42); }
    """, expect_fail=True)
    assert "core::fmt::Arguments" in err, err
    run_rs("""
        struct Enumeration<T = u64> { value: T }
        fn read(x: Enumeration) -> u64 { x.value }
        fn other(x: Enumeration<i32>) -> i32 { x.value }
        fn main() -> i32 {
            let a = Enumeration::<u64> { value: 40u64 };
            let b = Enumeration::<i32> { value: 2 };
            read(a) as i32 + other(b) - 42
        }
    """)
    run_rs("struct Bad<T = i32, U> { value: U } fn main() {}", expect_fail=True)
    run_rs("""
        use later::Category;
        fn classify() -> Category { Category::Normal }
        mod later { pub enum Category { Infinite, Normal } }
        fn main() -> i32 { match classify() { Category::Infinite => 1, Category::Normal => 0 } }
    """)
    run_rs("""
        #[rustc_diagnostic_item = concat!(stringify!(identity), "_fn")]
        #[rustc_allow_const_fn_unstable(const_eval_select)]
        #[lang = "contract_build_check_ensures"]
        pub const fn identity<T>(value: T) -> T { value }
        fn main() -> i32 { identity(42) - 42 }
    """)
    error = run_rs("""
        #[lang = "duplicate"] fn a() {}
        #[lang = "duplicate"] fn b() {}
        fn main() {}
    """, expect_fail=True)
    assert "duplicate language item" in error, error
    run_rs("""
        #[expect(deprecated, reason = "compatibility")]
        fn value() -> i32 { 42 }
        fn main() -> i32 { value() - 42 }
    """)
    run_rs("""
        #![feature(decl_macro, const_trait_impl,)]
        pub macro answer() { 42 }
        fn main() -> i32 { answer!() - 42 }
    """)
    run_rs("#![feature(foo = 3)] fn main() {}", expect_fail=True)
    run_rs("""
        #![no_core]
        #![rustc_coherence_is_core]
        impl i32 {
            const STEP: i32 = 1;
            #[rustc_allow_incoherent_impl]
            fn increment(self) -> Self { self + Self::STEP }
        }
        fn main() -> i32 { let n: i32 = 41; n.increment() - 42 }
    """)
    run_rs("impl i32 { fn test(self) {} } fn main() {}", expect_fail=True)
    run_rs("#![no_core] fn main() -> i32 { 0 }")
    error = run_rs("#![no_core] fn f(x: Option<i32>) {} fn main() {}", expect_fail=True)
    assert "unknown type" in error, error
    run_rs("""
        #![stable(feature = "core", since = "1.6.0")]
        #[unstable(feature = "internal", issue = "none")]
        #[rustc_const_stable(feature = "answer", since = "1.0.0")]
        const fn answer() -> i32 { 42 }
        fn main() -> i32 { answer() - 42 }
    """)
    run_rs("""
        #[cfg(target_pointer_width = "64")]
        const WIDTH: usize = 8;
        #[cfg(target_pointer_width = "32")]
        const WIDTH: usize = 4;
        fn main() -> i32 { assert_eq!(WIDTH, core::mem::size_of::<usize>()); 0 }
    """)
    source = """
        unsafe auto trait Mark {}
        struct X { v: i32 }
        struct Y { x: X }
        fn check<T: Mark>(v: T) -> i32 { 0 }
        fn main() -> i32 { check(Y { x: X { v: 42 } }) }
    """
    run_rs(source)
    err = run_rs(source + "impl !Mark for X {}", expect_fail=True)
    assert "does not implement" in err, err
    run_rs("""
        pub const unsafe trait Marker {}
        struct X { v: i32 }
        unsafe impl const Marker for X {}
        fn main() -> i32 { 0 }
    """)
    run_rs("const _: i32 = 1; const _: i32 = 2; fn main() -> i32 { 0 }")
    run_rs("const _: i32 = 1; fn main() -> i32 { _ }", expect_fail=True)
    run_rs("const _: i32 = missing(); fn main() -> i32 { 0 }", expect_fail=True)
    run_rs("""
        #[cfg(feature = "off")]
        pub unsafe trait Cast<T, const N: usize = { 1 << 2 }> where T: Copy {}
        fn main() -> i32 { 0 }
    """)
    run_rs("""
        struct Answer { n: i32 }
        const trait Read { fn read(&self) -> i32; }
        impl const Read for Answer { fn read(&self) -> i32 { self.n } }
        const impl Answer { fn twice(&self) -> i32 { self.read() * 2 } }
        fn main() -> i32 { let x = Answer { n: 21 }; x.twice() - 42 }
    """)


def test_cfg_skip_and_extern_crate():
    with tempfile.TemporaryDirectory() as tmp:
        path = os.path.join(tmp, "main.rs")
        with open(path, "w") as f:
            f.write("#![rustc_preserve_ub_checks] fn main() -> i32 { if cfg!(ub_checks) { 1 } else { 0 } }")
        for flags, expected in [([], 0), (["--cfg", "ub_checks"], 1)]:
            result = subprocess.run([CF, *flags, path], capture_output=True, text=True)
            assert result.returncode == expected and not result.stderr, result.stderr
    run_rs("""
        fn main() -> i32 {
            assert!(cfg!(all(true, not(any())),));
            assert!(!cfg!(feature = "absent"));
            0
        }
    """)
    run_rs("""
        #[cfg(target_has_atomic_load_store)]
        macro_rules! def { () => { fn value() -> i32 { 42 } } }
        #[cfg(target_has_atomic_load_store = "8")] def!();
        #[cfg(not(target_has_atomic_load_store = "8"))] fn value() -> i32 { 42 }
        fn main() -> i32 { value() - 42 }
    """)
    run_rs("""
        #[cfg(any(target_arch = "aarch64", target_arch = "x86_64"))]
        #[cfg(not(all(target_has_atomic = "ptr", target_has_atomic_load_store = "64",
                      target_has_atomic_equal_alignment = "8", not(target_has_atomic = "128"))))]
        compile_error!("wrong atomic widths");
        fn main() -> i32 { 0 }
    """)
    run_rs("""
        #[cfg(false)] fn answer() -> i32 { 0 }
        #[cfg(all(true, not(false)))] fn answer() -> i32 { 42 }
        fn main() -> i32 { answer() - 42 }
    """)
    many = ", ".join(f'feature = "x{i}"' for i in range(100))
    run_rs(f"""
        #[cfg(any({many}, all()))]
        fn first() -> i32 {{ 21 }}
        cfg_select! {{ any({many}, all()) => {{ fn second() -> i32 {{ 21 }} }} }}
        fn main() -> i32 {{ first() + second() - 42 }}
    """)
    run_rs("""
        #[cfg(any())] pub async unsafe fn cleanup<T: ?Sized>(p: *mut T) {}
        #[cfg(any())] async fn other() {}
        fn main() -> i32 { 0 }
    """)
    error = run_rs("async fn work() {} fn main() {}", expect_fail=True)
    assert "Future lowering" in error, error
    run_rs("""
        #[cfg(feature = "disabled")]
        compile_error!("disabled");
        #[cfg(any())] other::unknown! { [()] }
        fn main() -> i32 { 0 }
    """)
    run_rs("""
        macro_rules! many { () => { fn first() {} fn second() {} } }
        #[cfg(any())] many!();
        fn second() {}
        fn main() -> i32 { 0 }
    """)
    for trait, impl, fail in [("unsafe", "unsafe", False), ("unsafe", "", True),
                              ("", "unsafe", True)]:
        result = run_rs(f"""
            {trait} trait Marker {{}}
            struct Entry {{ n: i32 }}
            {impl} impl Marker for Entry {{}}
            fn main() -> i32 {{ 0 }}
        """, expect_fail=fail)
        if fail:
            assert "unsafe impl" in result, result
    run_rs("""
        mod ffi {
            unsafe extern "C" { pub(crate) safe fn abs(x: i32) -> i32; }
        }
        fn answer() -> i32 { ffi::abs(-42) }
        fn main() -> i32 { answer() - 42 }
    """)
    err = run_rs("""
        unsafe extern "C" { fn abs(x: i32) -> i32; }
        fn main() -> i32 { abs(0) }
    """, expect_fail=True)
    assert "requires an unsafe block" in err, err
    run_rs("""
        const unsafe fn answer() -> i32 { 42 }
        unsafe fn wrapper() -> i32 { answer() }
        fn main() -> i32 {
            let mut x = 0;
            unsafe { x = wrapper(); }
            x - 42
        }
    """)
    err = run_rs("""
        unsafe fn hidden() -> i32 { 0 }
        fn main() -> i32 { unsafe { hidden(); } hidden() }
    """, expect_fail=True)
    assert "requires an unsafe block" in err, err
    run_rs("""
        #[cfg(feature = "wide")]
        const WIDE: f128 = 3.141592653589793238462643383279502884197169_f128;
        fn main() -> i32 { 0 }
    """)
    run_rs("fn main() -> i32 { if 1.25e+0_2_f64 == 125.0 { 0 } else { 1 } }")
    run_rs("fn main() -> i32 { let n = 6. / 2.; assert!(n == 3.); for _i in 0..2 {} 0 }")
    run_rs("const HALF: f16 = 3.14159265358979323846264338327950288_f16; fn main() -> i32 { 0 }")
    err = run_rs("const N: f16 = 1.0_f16; fn main() -> i32 { N as i32 }", expect_fail=True)
    assert "binary16 lowering" in err, err
    run_rs("const TINY: f128 = 3.36210314311209350626267781732175260e-4932_f128; fn main() -> i32 { 0 }")
    err = run_rs("const N: f128 = 1.0_f128; fn main() -> i32 { N as i32 }", expect_fail=True)
    assert "binary128 lowering" in err, err
    err = run_rs("fn main() -> i32 { let n = 1.0_f999; 0 }", expect_fail=True)
    assert "unknown numeric suffix" in err, err
    # Disabled extern crate / extern "C" / macro_rules! / union under #[cfg]
    # must be skipped cleanly; active extern crate core/alloc are accepted
    # (alloc rejected under --verilog; unknown crates rejected).
    run_rs(
        """
        #[cfg(feature = "alloc")]
        #[doc(hidden)]
        pub extern crate alloc;

        #[cfg(feature = "never")]
        extern "C" {
            fn missing_symbol();
        }

        #[cfg(feature = "never")]
        macro_rules! skipped_macro {
            () => { 1 };
        }

        #[cfg(feature = "never")]
        union SkippedUnion {
            a: i32,
            b: f32,
        }

        extern crate core;

        fn main() -> i32 {
            println!("ok");
            0
        }
        """,
        expect_out="ok",
    )
    run_rs(
        """
        pub extern crate alloc;
        fn main() -> i32 { println!("alloc"); 0 }
        """,
        expect_out="alloc",
    )
    with tempfile.TemporaryDirectory() as tmp:
        src = os.path.join(tmp, "alloc_hls.rs")
        with open(src, "w") as f:
            f.write("pub extern crate alloc;\nfn main() -> i32 { 0 }\n")
        res = subprocess.run([CF, "--verilog", src], capture_output=True, text=True)
        assert res.returncode != 0
        assert "extern crate alloc is not supported with --verilog" in res.stderr

        bad = os.path.join(tmp, "bad_crate.rs")
        with open(bad, "w") as f:
            f.write("extern crate nope;\nfn main() -> i32 { 0 }\n")
        res = subprocess.run([CF, bad], capture_output=True, text=True)
        assert res.returncode != 0
        assert "unknown extern crate 'nope'" in res.stderr


def test_core_mem_ptr_marker_cmp():
    run_rs(
        """
        extern crate core;

        fn main() -> i32 {
            let sz: usize = core::mem::size_of::<u64>();
            let al: usize = core::mem::align_of::<u32>();
            let nd: bool = core::mem::needs_drop::<i32>();
            let mut x: i32 = 10;
            let mut y: i32 = 20;
            let old: i32 = core::mem::replace(&mut x, 30);
            core::mem::swap(&mut x, &mut y);
            core::mem::forget(42);
            let mn: i32 = core::cmp::min(x, y);
            let mx: i32 = core::cmp::max(x, y);
            let p: *const i32 = core::ptr::null::<i32>();
            let mut q: *mut i32 = core::ptr::null_mut::<i32>();
            let mut arr: [i32; 2] = [7, 8];
            let s: &mut [i32] = &mut arr;
            unsafe {
                let q: *mut i32 = s.as_mut_ptr();
                core::ptr::write(q, 99);
                let rv: i32 = core::ptr::read(q);
                println!("{} {} {} {} {} {} {} {} {}",
                         sz, al, if nd { 1 } else { 0 }, old, x, y, mn, mx, rv);
            }
            if p == core::ptr::null::<i32>() {
                println!("null-ok");
            }
            0
        }
        """,
        expect_out="8 4 0 10 20 30 20 30 99\nnull-ok",
    )


def test_associated_types():
    run_rs(
        """
        trait CounterIter {
            type Item;
            const LIMIT: i32;
            fn next_val(&mut self) -> Self::Item;
        }

        struct Counter {
            cur: i32,
        }

        impl CounterIter for Counter {
            type Item = i32;
            const LIMIT: i32 = 3;
            fn next_val(&mut self) -> Self::Item {
                self.cur = self.cur + 1;
                self.cur
            }
        }

        fn main() -> i32 {
            let mut c = Counter { cur: 0 };
            let a = c.next_val();
            let b = c.next_val();
            let d = c.next_val();
            println!("{} {} {} {}", a, b, d, Counter::LIMIT);
            0
        }
        """,
        expect_out="1 2 3 3",
    )


def test_operator_traits():
    run_rs(
        """
        trait Add {
            fn add(self, rhs: Self) -> Self;
        }
        trait Neg {
            fn neg(self) -> Self;
        }
        trait Index {
            fn index(&self, i: usize) -> i32;
        }

        struct Vec2 { x: i32, y: i32 }

        impl Add for Vec2 {
            fn add(self, rhs: Vec2) -> Vec2 {
                Vec2 { x: self.x + rhs.x, y: self.y + rhs.y }
            }
        }
        impl Neg for Vec2 {
            fn neg(self) -> Vec2 {
                Vec2 { x: -self.x, y: -self.y }
            }
        }
        impl Index for Vec2 {
            fn index(&self, i: usize) -> i32 {
                if i == 0 { self.x } else { self.y }
            }
        }

        fn main() -> i32 {
            let a = Vec2 { x: 3, y: 4 };
            let b = Vec2 { x: 10, y: 20 };
            let c = a + b;
            let e = Vec2 { x: 3, y: 4 };
            let d = -e;
            println!("{} {} {} {} {} {}", c.x, c.y, d.x, d.y, c[0], c[1]);
            0
        }
        """,
        expect_out="13 24 -3 -4 13 24",
    )


def test_slice_or_range_patterns():
    run_rs(
        """
        fn classify_byte(b: u8) -> i32 {
            match b {
                0 | 1..=3 => 10,
                4..=9 => 20,
                _ => 30,
            }
        }

        fn match_pair(a: &[i32]) -> i32 {
            match a {
                [0, y] => y + 100,
                [x, y] => x + y,
                _ => -1,
            }
        }

        fn main() -> i32 {
            let p1 = classify_byte(0);
            let p2 = classify_byte(2);
            let p3 = classify_byte(7);
            let p4 = classify_byte(99);
            let arr1: [i32; 2] = [0, 5];
            let arr2: [i32; 2] = [3, 4];
            let m1 = match_pair(&arr1);
            let m2 = match_pair(&arr2);
            println!("{} {} {} {} {} {}", p1, p2, p3, p4, m1, m2);
            0
        }
        """,
        expect_out="10 10 20 30 105 7",
    )


def test_opt_in_alloc_and_drop():
    run_rs(
        """
        extern crate alloc;

        struct HeapVec {
            ptr: *mut i32,
            len: usize,
            cap: usize,
        }

        impl HeapVec {
            fn new(cap: usize) -> HeapVec {
                let raw: *mut u8 = alloc::alloc::alloc_bytes(cap * 4);
                HeapVec { ptr: raw as *mut i32, len: 0, cap: cap }
            }
            fn push(&mut self, val: i32) {
                if self.len == self.cap {
                    let new_cap: usize = self.cap * 2;
                    let raw: *mut u8 = alloc::alloc::realloc_bytes(self.ptr as *mut u8, new_cap * 4);
                    self.ptr = raw as *mut i32;
                    self.cap = new_cap;
                }
                unsafe {
                    let slot: *mut i32 = self.ptr.add(self.len);
                    *slot = val;
                }
                self.len = self.len + 1;
            }
            fn get(&self, idx: usize) -> i32 {
                unsafe {
                    let slot: *mut i32 = self.ptr.add(idx);
                    return *slot;
                }
            }
            fn drop(&mut self) {
                alloc::alloc::dealloc_bytes(self.ptr as *mut u8);
                println!("dropped");
            }
        }

        fn main() -> i32 {
            let mut v = HeapVec::new(2);
            v.push(10);
            v.push(20);
            v.push(30);
            println!("{} {} {} {}", v.len, v.get(0), v.get(1), v.get(2));
            0
        }
        """,
        expect_out="3 10 20 30\ndropped",
    )
    with tempfile.TemporaryDirectory() as tmp:
        src = os.path.join(tmp, "alloc_call_hls.rs")
        with open(src, "w") as f:
            f.write(
                "fn main() -> i32 {\n"
                "    let p = alloc::alloc::alloc_bytes(16);\n"
                "    alloc::alloc::dealloc_bytes(p);\n"
                "    0\n"
                "}\n"
            )
        res = subprocess.run([CF, "--verilog", src], capture_output=True, text=True)
        assert res.returncode != 0
        assert "alloc is not supported with --verilog" in res.stderr


def test_lifetime_syntax_erasure():
    run_rs(
        """
        struct SliceView<T> {
            len: usize,
            tag: T,
        }

        fn first_elem<'a>(s: &'a [i32]) -> i32 {
            s[0]
        }

        fn sum_two<'a>(s: &'a mut [i32]) -> i32 {
            s[0] = s[0] + s[1];
            s[0]
        }

        fn main() -> i32 {
            let mut a: [i32; 2] = [10, 32];
            let f = first_elem(&a);
            let t = sum_two(&mut a);
            let v = SliceView::<i32> { len: 2, tag: 7 };
            println!("{} {} {} {}", f, t, v.len, v.tag);
            0
        }
        """,
        expect_out="10 42 2 7",
    )


def test_array_trait_impl_parse():
    run_rs(
        """
        trait Array {
            type Item;
            const CAPACITY: usize;
            fn as_slice(&self) -> &[Self::Item];
        }

        impl<T, const N: usize> Array for [T; N] {
            type Item = T;
            const CAPACITY: usize = N;
            fn as_slice(&self) -> &[T] {
                &*self
            }
        }

        fn main() -> i32 {
            println!("ok");
            0
        }
        """,
        expect_out="ok",
    )


def test_macro_rules_nested_parens():
    # Ensure #[macro_export] macro_rules! with nested $(...)* matchers and
    # nested { ... } bodies does not leak stray braces at module scope.
    run_rs(
        """
        #[macro_export]
        macro_rules! complex_vec {
            ($t:ty => $($elem:expr),* $(,)?) => {
                {
                    let mut x = 0;
                    $( x = x + $elem; )*
                    x
                }
            };
            () => {
                0
            };
        }

        fn main() -> i32 {
            println!("ok");
            0
        }
        """,
        expect_out="ok",
    )


def test_use_core_and_alloc_imports():
    run_rs(
        """
        use core::{
            cmp::PartialEq,
            default::Default,
            mem::{replace, swap},
        };
        use alloc::vec::Vec;

        fn main() -> i32 {
            println!("ok");
            0
        }
        """,
        expect_out="ok",
    )


def test_integer_range_updates():
    src = """
        fn work(lo: i64, hi: i64, x: i64) -> i64 {
            let mut s: i64 = 7;
            for i in lo..hi { s += x * 3; }
            for i in lo..hi { s -= i; }
            s
        }
        fn main() {
            println!("{}", work(-2, 4, 5));
            println!("{}", work(2, 2, 5));
            println!("{}", work(9, 2, 5));
        }
    """
    run_rs(src, "94\n7\n7")
    for arch in ("arm64", "x64", "rv64"):
        ir = subprocess.run([CF, "--lang=rust", "--arch=" + arch, "--emit-only", "--netlist", "-"],
                            input=src, text=True, capture_output=True, check=True).stderr
        assert "IP Core:" in ir and " JMP " not in ir, ir

    # Changing operands, side effects and inclusive bounds stay scalar.
    run_rs("""
        fn ping() -> i64 { println!("ping"); 1 }
        fn main() {
            let mut s: i64 = 1;
            for i in 0..4 { s += s; }
            for i in 0..3 { s += i * 2; }
            for i in 0..2 { s += ping(); }
            for i in 1..=3 { s -= i; }
            println!("{}", s);
        }
    """, "ping\nping\n18")


def test_direct_ir():
    # C keywords are ordinary Rust identifiers. Neither the C lexer nor
    # the C synthesizer should run for any of the Rust language aliases.
    src = """
        fn switch(typedef: i32) -> i32 { typedef + 2 }
        fn main() { let auto = 40; println!("{}%", switch(auto)); }
    """
    for lang in ("rust", "rs", "microrust"):
        res = subprocess.run(
            [CF, "--lang=" + lang, "-"], input=src, text=True, capture_output=True,
            env={**os.environ, "CF_JIT_TRACE": "1"},
        )
        assert res.returncode == 0 and res.stdout == "42%\n", res
        assert "[step] lex" not in res.stderr and "[step] synth" not in res.stderr, res.stderr

    # A moved return value must outlive the callee. Each exit drops only
    # the objects that are still live, including a failed '?' and continue.
    run_rs("""
        struct Guard { id: i32 }
        impl Drop for Guard {
            fn drop(&mut self) { println!("drop {}", self.id); }
        }
        fn make(id: i32) -> Guard { let g = Guard { id }; g }
        fn consume(g: Guard) { println!("take {}", g.id); }
        fn maybe(take: bool) {
            let g = make(1);
            if take { consume(g); }
        }
        fn early(o: Option<i32>) -> Option<i32> {
            let g = make(2);
            let x = o?;
            Option::<i32>::Some(x + g.id)
        }
        fn main() {
            maybe(true);
            maybe(false);
            let x = early(Option::<i32>::None);
            for i in 3..6 {
                let g = make(i);
                if i == 3 { continue; }
                break;
            }
        }
    """, expect_out="take 1\ndrop 1\ndrop 1\ndrop 2\ndrop 3\ndrop 4")

    # Recursive aggregate returns use caller-owned storage. Branches with
    # early returns do not contribute a value to the join.
    run_rs("""
        fn pair(n: i32) -> (i32, i32) {
            if n == 0 { return (0, 1); } else {
                let p = pair(n - 1);
                (p.1, p.0 + p.1)
            }
        }
        fn f(n: i32) -> i32 { if n > 0 { return 7; } else { 6 } }
        fn side() -> bool { println!("unexpected"); true }
        fn main() {
            let p = pair(10);
            let a = false && side();
            let b = true || side();
            println!("{} {} {} {}", p.0, p.1, f(1), f(0));
        }
    """, expect_out="55 89 7 6")

    # Packed loads must snapshot the array before the source is modified.
    # A returned u32 also exercises ARM64 byte reversal followed by UXTW.
    run_rs("""
        fn read(s: &mut [u8], i: usize) -> u32 {
            let b: [u8; 4] = [s[i], s[i+1], s[i+2], s[i+3]];
            s[i] = 0;
            u32::from_be_bytes(b)
        }
        fn main() {
            let mut bytes: [u8; 5] = [9, 1, 2, 3, 4];
            let x = read(&mut bytes, 1);
            let a = [1, 2];
            let mut b: [i64; 2] = a;
            b[0] = 3;
            println!("{} {} {} {}", x, bytes[1], a[0], b[0]);
        }
    """, expect_out="16909060 0 1 3")

    run_rs("""
        struct Point { x: i32, y: i32 }
        fn mixed(x: f32, y: i32, z: f64) -> f64 {
            let mut a: f32 = x;
            a += 1.25f32;
            (a as f64) + (y as f64) + z
        }
        fn main() {
            let mut p = Point { x: 1, y: 2 };
            p = Point { x: p.y, y: p.x };
            println!("{} {} {}", p.x, p.y, mixed(2.5f32, 4, 0.5));
            println!("{} {}", 0xffffffffffffffffu64 / 4u64, 0xffffffffffffffffu64 > 1u64);
            let a: u128 = (1u128 << 80) + 1u128;
            println!("{} {}", (a >> 80) as u64, size_of::<[u32; 3]>());
        }
    """, expect_out="2 1 8.25\n4611686018427387903 1\n1 12")

    err = run_rs("""
        fn set(s: &mut [i32]) { s[0] = 9; }
        fn main() {
            let a: [i32; 2] = [1, 2];
            let s: &[i32] = &a;
            set(s);
        }
    """, expect_fail=True)
    assert "mutable slice" in err, err


def test_generic_impl_instantiation():
    run_rs("""
        struct Pair<T> { a: T, b: T }
        impl<T> Pair<T> {
            fn new(a: T, b: T) -> Self {
                Self { a: a, b: b }
            }
            fn first(&self) -> T {
                self.a
            }
            fn second(&self) -> T {
                self.b
            }
        }
        fn main() -> i32 {
            let p: Pair<i32> = Pair::<i32>::new(12, 30);
            println!("{}", p.first() + p.second());
            0
        }
    """, expect_out="42")


def test_assert_message_args():
    run_rs("""
        fn main() -> i32 {
            let x: i32 = 10;
            assert!(x == 10, "expected ten, got {}", x);
            assert_eq!(x + 2, 12, "bad sum: {}", x);
            assert_ne!(x, 9, "should differ");
            debug_assert!(x > 0, "positive: {}", x);
            println!("{}", x);
            0
        }
    """, expect_out="10")


def test_generic_assoc_const():
    run_rs("""
        struct Tag { v: i32 }
        impl Tag {
            const CAP: usize = 7;
        }
        struct Holder<T> { dummy: i32 }
        impl<T> Holder<T> {
            fn cap() -> usize {
                T::CAP
            }
        }
        struct ArrHolder<A> { dummy: i32 }
        impl<A> ArrHolder<A> {
            fn cap() -> usize {
                A::CAPACITY
            }
        }
        fn main() -> i32 {
            println!("{}", Holder::<Tag>::cap() + ArrHolder::<[i32; 4]>::cap());
            0
        }
    """, expect_out="11")


def test_core_mem_take_and_array_item():
    run_rs("""
        struct ArrBox<A> { dummy: i32 }
        impl<A> ArrBox<A> {
            fn pick(v: A::Item) -> A::Item {
                v
            }
        }
        fn main() -> i32 {
            let mut x: i32 = 42;
            let old: i32 = core::mem::take(&mut x);
            let y: i32 = ArrBox::<[i32; 4]>::pick(old);
            println!("{} {}", y, x);
            0
        }
    """, expect_out="42 0")


def test_deref_method_resolution():
    run_rs("""
        struct Inner { v: i32 }
        impl Inner {
            fn doubled(&self) -> i32 { self.v * 2 }
        }
        struct Wrap { inner: Inner }
        impl Wrap {
            fn deref(&self) -> Inner { self.inner }
        }
        fn main() -> i32 {
            let w = Wrap { inner: Inner { v: 21 } };
            println!("{}", w.doubled());
            0
        }
    """, expect_out="42")


def test_generic_trait_impl_instantiation():
    run_rs("""
        trait Score {
            fn score(&self) -> i32;
        }
        struct Boxed<T> { v: T }
        impl<T> Score for Boxed<T> {
            fn score(&self) -> i32 {
                self.v as i32
            }
        }
        fn read_score<X: Score>(x: X) -> i32 {
            x.score()
        }
        fn main() -> i32 {
            let b: Boxed<i32> = Boxed::<i32> { v: 42 };
            println!("{}", read_score(b));
            0
        }
    """, expect_out="42")


def test_primitive_minmax_consts():
    run_rs("""
        fn main() -> i32 {
            println!("{} {} {} {}", u8::MAX, u16::MAX, i8::MIN, i8::MAX);
            0
        }
    """, expect_out="255 65535 -128 127")


def test_bare_prelude_match_patterns():
    run_rs("""
        fn check_ok(v: i32) -> Result<i32, i32> {
            if v > 0 { Ok(v * 2) } else { Err(-1) }
        }
        fn maybe(v: i32) -> Option<i32> {
            if v > 0 { Some(v) } else { None }
        }
        fn main() -> i32 {
            let a: i32 = match check_ok(10) {
                Ok(x) => x,
                Err(_) => 0,
            };
            let b: i32 = match maybe(22) {
                Some(y) => y,
                None => 0,
            };
            println!("{}", a + b);
            0
        }
    """, expect_out="42")


def test_arrayvec_end_to_end():
    run_rs("""
        struct ArrayVec<A> {
            len: usize,
            data: A,
        }
        impl<A> ArrayVec<A> {
            fn new() -> Self {
                Self { len: 0, data: A::default() }
            }
            fn len(&self) -> usize {
                self.len
            }
            fn try_push(&mut self, val: A::Item) -> Option<A::Item> {
                if self.len >= A::CAPACITY {
                    return Some(val);
                }
                self.data[self.len] = val;
                self.len += 1;
                None
            }
            fn push(&mut self, val: A::Item) {
                let x = self.try_push(val);
                assert!(x.is_none(), "capacity overflow");
            }
        }
        fn main() -> i32 {
            let mut av: ArrayVec<[i32; 4]> = ArrayVec::<[i32; 4]>::new();
            av.push(10);
            av.push(32);
            println!("{} {} {}", av.len(), av.data[0], av.data[1]);
            0
        }
    """, expect_out="2 10 32")


def test_checked_arith_methods():
    run_rs("""
        fn main() -> i32 {
            let a: usize = 10;
            let b: usize = 4;
            let c: usize = 12;
            let r1: usize = match a.checked_sub(b) {
                Some(v) => v,
                None => 99,
            };
            let r2: usize = match a.checked_sub(c) {
                Some(v) => v,
                None => 99,
            };
            let r3: usize = match a.checked_div(0) {
                Some(v) => v,
                None => 7,
            };
            println!("{} {} {}", r1, r2, r3);
            0
        }
    """, expect_out="6 99 7")


def test_closure_param_monomorphization():
    run_rs("""
        fn double(x: i32) -> i32 { x * 2 }
        fn apply<F>(f: F, x: i32) -> i32 {
            f(x) as i32
        }
        fn main() -> i32 {
            let a: i32 = apply(|v: i32| -> i32 { v + 1 }, 41);
            let b: i32 = apply(|v| v * 2, 21);
            let c: i32 = apply(double, 21);
            println!("{} {} {}", a, b, c);
            0
        }
    """, expect_out="42 42 42")


def test_method_closure_param_mono():
    run_rs("""
        struct Calc { bias: i32 }
        impl Calc {
            fn apply<F>(&self, f: F, x: i32) -> i32 {
                (f(x) as i32) + self.bias
            }
        }
        fn main() -> i32 {
            let c = Calc { bias: 2 };
            println!("{}", c.apply(|v: i32| -> i32 { v * 2 }, 20));
            0
        }
    """, expect_out="42")


def test_capturing_inline_closure_mono():
    run_rs("""
        fn apply<F>(f: F, x: i32) -> i32 {
            f(x) as i32
        }
        fn main() -> i32 {
            let bias: i32 = 2;
            println!("{}", apply(|v: i32| -> i32 { v * 2 + bias }, 20));
            0
        }
    """, expect_out="42")


def test_slice_borrow_elem_and_arrayvec_ops():
    run_rs("""
        struct ArrayVec<A> {
            len: usize,
            data: A,
        }
        impl<A> ArrayVec<A> {
            fn new() -> Self {
                Self { len: 0, data: A::default() }
            }
            fn len(&self) -> usize {
                self.len
            }
            fn push(&mut self, val: A::Item) {
                match self.data.as_slice_mut().get_mut(self.len) {
                    None => assert!(false, "capacity overflow"),
                    Some(slot) => {
                        *slot = val;
                        self.len += 1;
                    }
                }
            }
            fn pop(&mut self) -> Option<A::Item> {
                if self.len > 0 {
                    self.len -= 1;
                    let out = core::mem::take(&mut self.data.as_slice_mut()[self.len]);
                    Some(out)
                } else {
                    None
                }
            }
            fn swap_remove(&mut self, index: usize) -> A::Item {
                assert!(index < self.len, "oob");
                if index == self.len - 1 {
                    self.pop().unwrap()
                } else {
                    let i = self.pop().unwrap();
                    replace(&mut self.data.as_slice_mut()[index], i)
                }
            }
        }
        fn main() -> i32 {
            let mut av: ArrayVec<[i32; 4]> = ArrayVec::<[i32; 4]>::new();
            av.push(10);
            av.push(20);
            av.push(30);
            let popped = av.pop().unwrap();
            av.push(40);
            let sr = av.swap_remove(0);
            println!("{} {} {} {}", popped, sr, av.data[0], av.len());
            0
        }
    """, expect_out="30 10 40 2")


def main():
    test_examples()
    test_core_language()
    test_tier2_features()
    test_tier3a_features()
    test_tier3b_features()
    test_tier4a_borrow_and_init()
    test_tier5_roadmap()
    test_tier6_generics_and_traits()
    test_tier7_patterns_and_sugar()
    test_tier8_to_11_ergonomics()
    test_tier12_13_drop_labels_macros()
    test_unicode_char_escapes()
    test_slice_rest()
    test_decl_macros()
    test_tier14_features()
    test_tier15_features()
    test_tier16_mut_slices()
    test_tier17_const_generics()
    test_tier18_raw_ptrs()
    test_tier19_match_guards()
    test_tier20_self_where_assoc()
    test_tier21_core_methods()
    test_tier22_i128_u128()
    test_modules_and_use()
    test_cfg_and_test_mode()
    test_env_macro()
    test_opaque_types()
    test_union()
    test_cfg_select()
    test_const_impl()
    test_cfg_skip_and_extern_crate()
    test_core_mem_ptr_marker_cmp()
    test_associated_types()
    test_operator_traits()
    test_slice_or_range_patterns()
    test_opt_in_alloc_and_drop()
    test_lifetime_syntax_erasure()
    test_array_trait_impl_parse()
    test_macro_rules_nested_parens()
    test_use_core_and_alloc_imports()
    test_generic_impl_instantiation()
    test_assert_message_args()
    test_generic_assoc_const()
    test_core_mem_take_and_array_item()
    test_deref_method_resolution()
    test_generic_trait_impl_instantiation()
    test_primitive_minmax_consts()
    test_bare_prelude_match_patterns()
    test_arrayvec_end_to_end()
    test_checked_arith_methods()
    test_closure_param_monomorphization()
    test_method_closure_param_mono()
    test_capturing_inline_closure_mono()
    test_slice_borrow_elem_and_arrayvec_ops()
    test_diagnostics()
    test_integer_range_updates()
    test_direct_ir()
    test_verilog()
    print("microrust/rust Tiers 1-22: all tests passed")


if __name__ == "__main__":
    main()
