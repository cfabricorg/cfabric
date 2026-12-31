#!/usr/bin/env python3
"""Language and direct IR regression tests for src/frontend/rust/."""

import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CF = os.path.join(ROOT, "cfabric")


def run_rs(src, expect_out=None, expect_fail=False, env_extra=None,
           expect_stderr_contains=None):
    with tempfile.NamedTemporaryFile(mode="w", suffix=".rs", delete=False) as f:
        f.write(src)
        path = f.name
    try:
        env = os.environ.copy()
        if env_extra:
            env.update(env_extra)
        res = subprocess.run([CF, path], capture_output=True, text=True, env=env)
        if expect_fail:
            assert res.returncode != 0, f"expected failure, got exit 0:\n{res.stdout}"
            return res.stderr
        assert res.returncode == 0, f"unexpected failure ({res.returncode}):\n{res.stderr}"
        if expect_out is not None:
            assert res.stdout.strip() == expect_out, (
                f"expected {expect_out!r}, got {res.stdout.strip()!r}"
            )
        if expect_stderr_contains is not None:
            assert expect_stderr_contains in res.stderr, (
                f"expected {expect_stderr_contains!r} in stderr, got: {res.stderr!r}"
            )
        return res.stdout
    finally:
        os.unlink(path)


def test_rust_shim_registry_and_strict_mode():
    # The compatibility path remains available by default and can report the
    # exact registered shim used for provenance/audit.
    src = (
        "use std::sync::atomic::Ordering;\n"
        "fn main() -> i32 {\n"
        "    let _x: Ordering = Ordering::Relaxed;\n"
        "    0\n"
        "}\n"
    )
    run_rs(src, expect_out="", env_extra={"CFABRIC_RS_SHIM_TRACE": "1"},
           expect_stderr_contains="rust-shim check.ordering_constants [std-type]")

    # Strict mode rejects fallback-based acceptance with an actionable ID.
    err = run_rs(src, expect_fail=True,
                 env_extra={"CFABRIC_RS_STRICT_SHIMS": "1"})
    assert "rust strict-shims" in err, f"expected strict shim error, got: {err!r}"
    assert "check.ordering_constants" in err, f"missing shim id in: {err!r}"

    # Real type errors must still fail even with shims enabled.
    err = run_rs(
        "fn main() -> i32 {\n    let x: i32 = 5;\n    x[0]\n}\n",
        expect_fail=True,
        env_extra={"CFABRIC_RS_SHIM_TRACE": "1"},
    )
    assert "non-array" in err, f"expected non-array diagnostic, got: {err!r}"

    # An explicit unknown type is reported with provenance during lowering;
    # RS_TY_UNKNOWN is a deliberate approximation, not a silent inference.
    run_rs(
        "fn main() -> i32 {\n    let f = |x| x + 1;\n    0\n}\n",
        expect_out="",
        env_extra={"CFABRIC_RS_SHIM_TRACE": "1"},
        expect_stderr_contains="parser.generic_unknown",
    )


def test_iter_mut_loop_binding_is_reborrowed_reference():
    run_rs("""
        struct Item { x: i32 }
        fn read_item(c: &Item) -> i32 { c.x + 1 }
        fn bump(items: &mut [Item]) -> i32 {
            let mut sum: i32 = 0;
            for child in items.iter_mut() {
                child.x = read_item(child);
                sum += child.x;
            }
            sum
        }
        fn main() -> i32 {
            let mut items: [Item; 2] = [Item { x: 1 }, Item { x: 2 }];
            let s = bump(&mut items);
            println!("{}", s);
            0
        }
    """, expect_out="5")
    # Direct iteration over a mutable slice also yields mutable references.
    run_rs("""
        struct Item { x: i32 }
        fn bump(items: &mut [Item]) -> i32 {
            let mut sum: i32 = 0;
            for child in items {
                child.x += 2;
                sum += child.x;
            }
            sum
        }
        fn main() -> i32 {
            let mut items: [Item; 2] = [Item { x: 1 }, Item { x: 2 }];
            let s = bump(&mut items);
            println!("{}", s);
            0
        }
    """, expect_out="7")


def test_at_pattern_binds_whole_value():
    run_rs("""
        fn main() -> i32 {
            let x: (i32, Option<i32>) = (0, Some(0));
            let y = match x {
                size @ (0, Some(0)) => size.0 + size.1.unwrap(),
                _ => -1,
            };
            println!("{}", y);
            0
        }
    """, expect_out="0")


def test_local_use_imports_unqualified_function():
    run_rs("""
        mod helpers {
            pub fn bump(x: i32) -> i32 { x + 1 }
            pub mod sub {
                pub fn bump2(x: i32) -> i32 { x + 2 }
            }
        }
        fn run() -> i32 {
            use helpers::bump;
            use helpers::{sub::bump2};
            fn nested(x: i32) -> i32 { bump(x) + bump2(0) }
            nested(39)
        }
        fn slice_refs() -> i32 {
            use core::slice::{from_ref, from_mut};
            let mut x: i32 = 42;
            let a = from_ref(&x);
            let b = from_mut(&mut x);
            let _ = (a, b);
            x
        }
        fn main() -> i32 {
            println!("{}", run() + slice_refs() - 42);
            0
        }
    """, expect_out="42")


def test_glob_variant_pattern_shadows_type_import():
    run_rs("""
        mod m {
            pub enum Class { Bytes(i32), Unicode(i32) }
            pub enum HirKind { Class(Class), Empty }
        }
        enum St { Start, Other }
        fn is_start(s: St) -> bool {
            use self::St::*;
            if s != Start { false } else { true }
        }
        fn main() -> i32 {
            use m::{Class, HirKind::*};
            let h = m::HirKind::Class(m::Class::Bytes(42));
            let v = match h {
                Class(Class::Bytes(x)) => x,
                Class(Class::Unicode(x)) => x + 1,
                Empty => 0,
            };
            let st = St::Start;
            let matched = match st {
                St::Start => 40,
                St::Other => 0,
            };
            let extra = if is_start(St::Start) { 2 } else { 0 };
            println!("{}", v - 42 + matched + extra);
            0
        }
    """, expect_out="42")


def test_test_attribute_functions_skipped_in_normal_build():
    run_rs("""
        fn main() -> i32 {
            println!("42");
            0
        }
        #[test]
        fn ignored_test_only() {
            let s = "abcd";
            let _x = &s[..1];
        }
    """, expect_out="42")
    run_rs("""
        #[test]
        fn ignored_test_before_main() {
            assert!(false);
        }
        fn value() -> i32 { 41 }
        fn main() -> i32 {
            println!("{}", value() + 1);
            0
        }
    """, expect_out="42")


def test_primitive_max_min_value_calls():
    run_rs("""
        fn main() -> i32 {
            let m = i64::max_value();
            let lo = i32::min_value();
            if m > 0 && lo < 0 { println!("42"); } else { println!("0"); }
            0
        }
    """, expect_out="42")


def test_primitive_associated_fn_as_value():
    run_rs("""
        fn main() -> i32 {
            let f = usize::checked_next_power_of_two;
            let _ = f;
            println!("42");
            0
        }
    """, expect_out="42")


def test_mut_binding_in_enum_variant_pattern():
    run_rs("""
        enum E { A(i32), B }
        fn main() -> i32 {
            let e = E::A(41);
            let r = match e {
                E::A(mut x) => { x += 1; x }
                E::B => 0
            };
            println!("{}", r);
            0
        }
    """, expect_out="42")


def test_manual_copy_impl_moves():
    run_rs("""
        struct Token { v: i32 }
        impl Copy for Token {}
        impl Clone for Token {
            fn clone(&self) -> Self { *self }
        }
        fn consume(t: Token) -> i32 { t.v }
        fn main() -> i32 {
            let t = Token { v: 21 };
            let a = consume(t);
            let b = consume(t);
            println!("{}", a + b);
            0
        }
    """, expect_out="42")


def test_generic_manual_copy_impl_moves():
    run_rs("""
        struct Tok<T> { v: i32 }
        impl<T> Copy for Tok<T> {}
        impl<T> Clone for Tok<T> {
            fn clone(&self) -> Self { *self }
        }
        impl<T> Tok<T> {
            fn new(v: i32) -> Self { Self { v: v } }
        }
        fn consume(t: Tok<i32>) -> i32 { t.v }
        fn main() -> i32 {
            let t: Tok<i32> = Tok::<i32>::new(21);
            let a = consume(t);
            let b = consume(t);
            println!("{}", a + b);
            0
        }
    """, expect_out="42")


def test_struct_deref_field_access():
    run_rs("""
        struct Inner { v: i32 }
        struct Wrapper { inner: Inner }
        impl Wrapper {
            fn deref(&self) -> &Inner { &self.inner }
        }
        fn main() -> i32 {
            let w = Wrapper { inner: Inner { v: 42 } };
            println!("{}", w.v);
            0
        }
    """, expect_out="42")


def test_static_mut_assignment():
    # A static mut has real storage: its initializer is read first, and
    # assignments persist across reads.
    run_rs("""
        static mut G: i32 = 42;
        fn main() -> i32 {
            println!("{}", G);
            unsafe { G = 7; }
            println!("{}", G);
            0
        }
    """, expect_out="42\n7")


def test_closure_captures_assignment_target():
    run_rs("""
        fn main() -> i32 {
            let mut flag: bool = false;
            let set = || -> bool { flag = true; true };
            set();
            println!("42");
            0
        }
    """, expect_out="42")


def test_loop_definite_initialization_before_break():
    run_rs("""
        fn main() -> i32 {
            let x: i32;
            let mut i: i32 = 0;
            loop {
                i += 1;
                x = 42;
                if i > 0 { break; }
            }
            println!("{}", x);
            0
        }
    """, expect_out="42")


def test_core_hint_imported_calls():
    run_rs("""
        use core::hint::{spin_loop, black_box};
        use core::sync::atomic::{fence, Ordering};
        fn main() -> i32 {
            spin_loop();
            fence(Ordering::Acquire);
            let x = black_box(42);
            println!("{}", x);
            0
        }
    """, expect_out="42")


def test_extern_static_declaration():
    run_rs("""
        extern "C" {
            static mut EXT_VALUE: i32;
            fn unused_external();
        }
        fn main() -> i32 {
            let v = unsafe { EXT_VALUE };
            println!("{}", v);
            0
        }
    """, expect_out="0")


def test_fn_pointer_type_in_let_annotation():
    run_rs("""
        fn main() -> i32 {
            fn id(x: i32) -> i32 { x }
            let f: fn(i32) -> i32 = id;
            let g = f;
            let _ = g;
            println!("42");
            0
        }
    """, expect_out="42")


def test_primitive_char_unicode_version_const():
    run_rs("""
        const V: (u8, u8, u8) = (18, 0, 0);
        fn main() -> i32 {
            if V == char::UNICODE_VERSION { println!("eq"); } else { println!("no"); }
            0
        }
    """, expect_out="eq")


def test_new_key_type_expands_copy_key():
    run_rs("""
        #[derive(Copy, Clone)]
        pub struct KeyData(u64);
        impl KeyData {
            fn as_ffi(self) -> u64 { self.0 }
            fn from_ffi(x: u64) -> KeyData { KeyData(x) }
        }
        pub trait Key { fn data(&self) -> KeyData; }
        new_key_type! { pub struct MyKey; }
        fn take_key(k: MyKey) -> u64 { k.handle }
        fn main() -> i32 {
            let k = MyKey { handle: 41 };
            let a: u64 = take_key(k);
            println!("{}", (a as i32) + (k.handle as i32) - 41);
            0
        }
    """, expect_out="41")


def test_closure_capture_tuple_and_nested_block():
    run_rs("""
        fn main() -> i32 {
            let x: i32 = 5;
            let f = || (x, x + 1);
            let p = f();
            println!("{}", p.0 + p.1);
            0
        }
    """, expect_out="11")


def test_rust_shim_registry_inventory():
    import re
    root = os.path.join(ROOT, "src", "frontend", "rust")
    hdr = open(os.path.join(root, "shims.h"), encoding="utf-8").read()
    src = open(os.path.join(root, "shims.c"), encoding="utf-8").read()
    enum_body = re.search(r"typedef enum \{(.*?)\} RsShimId;", hdr, re.S)
    assert enum_body, "RsShimId enum not found"
    ids = [
        x for x in re.findall(r"\b(RS_SHIM_[A-Z0-9_]+)\b", enum_body.group(1))
        if x not in ("RS_SHIM_NONE", "RS_SHIM_COUNT")
    ]
    assert ids, "no shim IDs declared"
    for sid in ids:
        m = re.search(rf"\[{sid}\]\s*=\s*\{{(.*?)\n    \}}", src, re.S)
        assert m, f"missing registry entry for {sid}"
        strings = re.findall(r'"[^"]*"', m.group(1))
        assert len(strings) >= 3 and all(strings), (
            f"incomplete registry entry for {sid}: {strings}"
        )
        assert "test_microrust.py::test_" in m.group(1), (
            f"missing test ID for {sid}"
        )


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
        "    fn add(&mut self, other: &mut Counter) { self.n += other.n; }\n"
        "    fn get(&self) -> i32 { self.n }\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    let mut c = Counter { n: 1 };\n"
        "    c.add(&mut c);\n"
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
    # A borrow of a scalar local is passed as the local's address, so writes
    # through the parameter update the caller's binding.
    run_rs(
        """
        fn set(x: &mut u8) { *x = 7; }
        fn main() -> i32 {
            let mut b: u8 = 0;
            set(&mut b);
            println!("{}", b as i32);
            0
        }
        """,
        expect_out="7",
    )
    # Reborrowing a slice keeps its length, and iterating a mutable slice
    # yields references so the loop variable can write back.
    run_rs(
        """
        fn fill(buf: &mut [u8]) {
            for slot in &mut *buf {
                *slot = 7;
            }
        }
        fn main() -> i32 {
            let mut a: [u8; 3] = [0, 0, 0];
            fill(&mut a);
            println!("{}", a[0] as i32 + a[1] as i32 + a[2] as i32);
            0
        }
        """,
        expect_out="21",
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


def test_matches_macro_guard_binding():
    run_rs("""
        enum E { V(i32), N }
        fn main() -> i32 {
            let e = E::V(42);
            let ok = matches!(e, E::V(x) if x == 42);
            let no = matches!(e, E::V(x) if x == 7);
            println!("{} {}", ok as i32, no as i32);
            0
        }
    """, expect_out="1 0")


def test_match_ref_subject_binds_reference():
    run_rs("""
        struct S { v: i32 }
        enum E { V(S) }
        fn read(e: &E) -> i32 {
            match e {
                E::V(x) => x.v,
            }
        }
        fn main() -> i32 {
            let e = E::V(S { v: 42 });
            println!("{}", read(&e));
            0
        }
    """, expect_out="42")


def test_self_method_call_with_self_field_argument():
    run_rs("""
        struct Inner { v: i32 }
        struct B { x: Inner }
        impl B {
            fn get(&self) -> i32 { self.x.v }
            fn add(&mut self, n: i32) { self.x.v += n; }
            fn both(&mut self) { self.add(self.get()); }
        }
        fn main() -> i32 {
            let mut b = B { x: Inner { v: 21 } };
            b.both();
            println!("{}", b.x.v);
            0
        }
    """, expect_out="42")
    run_rs("""
        struct Counter { n: i32 }
        impl Counter {
            fn add(&mut self, v: i32) { self.n += v; }
            fn get(&self) -> i32 { self.n }
        }
        fn main() -> i32 {
            let mut c = Counter { n: 1 };
            c.add(c.get());
            println!("{}", c.n);
            0
        }
    """, expect_out="2")


def test_closure_captures_enum_struct_variant_field():
    run_rs("""
        enum E { V { x: i32 } }
        fn main() -> i32 {
            let x: i32 = 42;
            let f = || E::V { x };
            match f() {
                E::V { x } => println!("{}", x),
            }
            0
        }
    """, expect_out="42")


def test_closure_captures_local_const():
    run_rs("""
        fn main() -> i32 {
            const K: i32 = 42;
            let f = || K;
            println!("{}", f());
            0
        }
    """, expect_out="42")


def test_shared_pointer_associated_value():
    run_rs("""
        fn main() -> i32 {
            let _p = Arc::from;
            println!("ok");
            0
        }
    """, expect_out="ok")
    err = run_rs("""
        fn main() -> i32 {
            let _p = Arc::not_a_method;
            0
        }
    """, expect_fail=True)
    assert "unknown enum" in err or "no variant" in err, err


def test_dyn_trait_path_uses_resolved_module_name():
    run_rs("""
        mod inner {
            pub trait Speak { fn speak(&self) -> i32; }
        }
        struct Dog { v: i32 }
        impl inner::Speak for Dog { fn speak(&self) -> i32 { self.v } }
        fn call(s: &dyn inner::Speak) -> i32 { s.speak() }
        fn main() -> i32 {
            let d = Dog { v: 42 };
            println!("{}", call(&d));
            0
        }
    """, expect_out="42")


def test_match_binding_preserves_mutable_reference():
    run_rs("""
        struct S { v: i32 }
        fn id(x: &mut S) -> &mut S { x }
        fn main() -> i32 {
            let mut s = S { v: 1 };
            let p = match Some(id(&mut s)) {
                Some(x) => x,
                None => return 1,
            };
            p.v = 42;
            println!("{}", s.v);
            0
        }
    """, expect_out="42")


def test_closure_captures_if_let_binding():
    run_rs("""
        fn main() -> i32 {
            let maybe: Option<i32> = Some(42);
            let mut out: i32 = 0;
            if let Some(x) = maybe {
                let f = || x;
                out = f();
            }
            println!("{}", out);
            0
        }
    """, expect_out="42")


def test_nested_generic_fn_in_generic_impl_method():
    run_rs("""
        struct S { x: Option<i32> }
        impl S {
            fn f(&self) -> i32 {
                fn unwrap_option<T>(value: Option<T>) -> T {
                    match value {
                        None => 0,
                        Some(value) => value,
                    }
                }
                unwrap_option(self.x)
            }
        }
        fn main() -> i32 {
            let s = S { x: Some(42) };
            println!("{}", s.f());
            0
        }
    """, expect_out="42")


def test_nested_fn_same_name_distinct_arities():
    run_rs("""
        fn a() -> i32 {
            fn f() -> i32 { 1 }
            f()
        }
        fn b() -> i32 {
            fn f(x: i32) -> i32 { x }
            f(41)
        }
        fn main() -> i32 {
            println!("{}", a() + b());
            0
        }
    """, expect_out="42")


def test_local_import_struct_constructors():
    run_rs("""
        mod m {
            pub struct S(pub i32);
            pub struct T { pub v: i32 }
        }
        fn main() -> i32 {
            use crate::m::{S, T};
            let s = S(40);
            let t = T { v: 2 };
            println!("{}", s.0 + t.v);
            0
        }
    """, expect_out="42")


def test_box_field_autoderef():
    run_rs("""
        struct Inner { v: i32 }
        fn main() -> i32 {
            let mut b: Box<Inner> = Box::new(Inner { v: 5 });
            let old = core::mem::replace(&mut b.v, 42);
            println!("{} {}", old, b.v);
            0
        }
    """, expect_out="5 42")
    run_rs("""
        struct Inner { v: i32 }
        fn main() -> i32 {
            let b: Box<Inner> = Box::new(Inner { v: 42 });
            println!("{}", b.v);
            0
        }
    """, expect_out="42")
    err = run_rs("""
        struct Inner { v: i32 }
        fn main() -> i32 {
            let b: Box<Inner> = Box::new(Inner { v: 42 });
            println!("{}", b.missing);
            0
        }
    """, expect_fail=True)
    assert "no field" in err, err


def test_let_struct_pattern_mut_shorthand():
    run_rs("""
        struct Position { offset: usize, line: usize, column: usize }
        fn main() -> i32 {
            let p = Position { offset: 1, line: 2, column: 3 };
            let Position { mut offset, mut line, mut column } = p;
            offset += 10;
            line = 0;
            column = column + 1;
            println!("{} {} {}", offset, line, column);
            0
        }
    """, expect_out="11 0 4")
    err = run_rs("""
        struct Position { offset: usize }
        fn main() -> i32 {
            let p = Position { offset: 1 };
            let Position { offset } = p;
            offset += 1;
            println!("{}", offset);
            0
        }
    """, expect_fail=True)
    assert "immutable" in err, err


def test_for_loop_iter_expr_evaluated_once():
    run_rs("""
        struct Tag { v: i32 }
        fn get(_t: Tag, s: &[i32]) -> &[i32] { s }
        fn main() -> i32 {
            let t = Tag { v: 1 };
            let arr: [i32; 3] = [10, 12, 20];
            let mut sum: i32 = 0;
            for x in get(t, &arr) {
                sum += x;
            }
            println!("{}", sum);
            0
        }
    """, expect_out="42")


def test_primitive_to_ne_bytes_method():
    run_rs("""
        fn main() -> i32 {
            let x: u32 = 0x0403_0201;
            let b = x.to_ne_bytes();
            let y: u16 = 0x0201;
            let c = y.to_ne_bytes();
            println!("{} {} {} {}", b[0], b[1], c[0], c[1]);
            0
        }
    """, expect_out="1 2 1 2")


def test_generic_option_distinct_tuple_arities():
    run_rs("""
        fn main() -> i32 {
            let a: Option<(i32, i32)> = Some((10, 11));
            let b: Option<(i32, i32, i32)> = Some((20, 21, 22));
            let (a0, a1) = match a { Some(v) => v, None => (0, 0) };
            let (b0, b1, b2) = match b { Some(v) => v, None => (0, 0, 0) };
            println!("{}", a0 + a1 + b0 + b1 + b2);
            0
        }
    """, expect_out="84")


def test_generic_closure_capture_shadows_host_param_name():
    run_rs("""
        fn apply<F>(f: F, x: i32) -> i32 {
            f(x) as i32
        }
        fn main() -> i32 {
            let x: i32 = 5;
            println!("{}", apply(|v: i32| -> i32 { v + x }, 37));
            0
        }
    """, expect_out="42")


def test_forward_const_generic_struct_instance():
    run_rs("""
        struct Wrapper {
            buf: FixedBuf<i32, 4>,
        }
        struct FixedBuf<T, const N: usize> {
            data: [T; N],
        }
        fn main() -> i32 {
            let w = Wrapper { buf: FixedBuf::<i32, 4> { data: [10, 12, 20, 0] } };
            println!("{}", w.buf.data[0] + w.buf.data[1] + w.buf.data[2]);
            0
        }
    """, expect_out="42")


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

        target_src = os.path.join(tmp, "target_cfg.rs")
        with open(target_src, "w") as f:
            f.write(
                '#[cfg(target_has_atomic = "ptr")]\n'
                "fn atomic_ptr() -> i32 { 7 }\n"
                '#[cfg(not(target_has_atomic = "ptr"))]\n'
                "fn atomic_ptr() -> i32 { 0 }\n"
                'fn main() -> i32 { println!("{}", atomic_ptr()); 0 }\n'
            )
        res = subprocess.run([CF, target_src], capture_output=True, text=True)
        assert res.returncode == 0, res.stderr
        assert res.stdout.strip() == "7", res.stdout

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
            f.write('fn main() -> i32 { println!("{}", option_env!("MICRO_ENV").unwrap()); 0 }\n')
        res = subprocess.run([CF, src], capture_output=True, text=True, env=env)
        assert res.returncode == 0, res.stderr
        assert res.stdout.strip() == "value", res.stdout
        env.pop("MICRO_ENV", None)
        res = subprocess.run([CF, src], capture_output=True, text=True, env=env)
        assert res.returncode != 0


def test_raw_string_active_extern_block_and_use_crate_group():
    run_rs(
        r"""
        extern "C" {
            fn cfabric_unused_foreign_symbol(x: i32) -> i32;
        }

        use {crate::helper};

        mod helper {
            pub fn value() -> i32 { 40 }
        }

        union Bits {
            value: i32,
            other: i32,
        }

        fn main() -> i32 {
            let u = Bits { value: 2 };
            if r#"raw"# == "raw" {
                println!("raw {}", helper::value() + unsafe { u.value });
            }
            0
        }
        """,
        expect_out="raw 42",
    )


def test_cfg_if_and_extern_macro_shims():
    run_rs(
        """
        cfg_if::cfg_if! {
            if #[cfg(target_os = "definitely-not-this-os")] {
                fn selected() -> i32 { 1 }
            } else if #[cfg(target_has_atomic = "ptr")] {
                fn selected() -> i32 { 40 }
            } else {
                fn selected() -> i32 { 2 }
            }
        }

        s! {
            pub struct Pair {
                pub a: i32,
                pub b: i32,
            }
        }

        type GenericAlias<T> = T;

        trait Sink {
            #[inline]
            fn poll(self);
        }

        fn main() -> i32 {
            let p = Pair { a: 40, b: 2 };
            println!("{}", selected() + p.b);
            0
        }
        """,
        expect_out="42",
    )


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
    run_rs("""
        #[macro_export]
        #[rustc_builtin_macro]
        macro_rules! format_args { ($($arg:tt)*) => {} }
        fn main() {
            let args = crate::format_args!("{:#x}", 42);
            println!("{} {}", args, format_args!("{:#X} {:#o} {:#b}", 42, 8, 0));
        }
    """, expect_out="0x2a 0x2A 0o10 0b0")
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
        fn done() -> () { () }
        fn check() -> Result<(), i32> { Ok(()) }
        fn main() -> i32 {
            done();
            match check() { Ok(_) => 0, Err(n) => n }
        }
    """)
    run_rs("""
        fn main() -> i32 {
            let width: usize = 8;
            assert!((1..=8usize).contains(&width));
            assert!(!(1..8usize).contains(&width));
            assert!((8usize..9usize).contains(&width));
            assert!(!(9usize..=1usize).contains(&width));
            0
        }
    """)
    run_rs("""
        mod methods {
            use crate::Later;
            impl Later { pub fn read(&self) -> i32 { self.value } }
        }
        struct Later { value: i32 }
        fn main() -> i32 { let n = Later { value: 42 }; n.read() - 42 }
    """)
    run_rs("""
        fn read() -> i32 { later::Number::answer() }
        mod later {
            pub struct Number { value: i32 }
            impl Number { pub fn answer() -> i32 { 42 } }
        }
        fn main() -> i32 { read() - 42 }
    """)
    run_rs("""
        fn read(x: Boxed<Boxed<i32>>) -> i32 { x.inner.inner }
        struct Boxed<T> { inner: T }
        fn main() -> i32 {
            let item = Boxed::<i32> { inner: 42 };
            read(Boxed::<Boxed<i32>> { inner: item }) - 42
        }
    """)
    run_rs("""
        fn read(x: Boxed, y: Boxed<i32>) {}
        struct Boxed<T> { inner: T }
        fn main() {}
    """, expect_fail=True)
    run_rs("""
        fn read(x: Boxed<i32, u32>) {}
        struct Boxed<T> { inner: T }
        fn main() {}
    """, expect_fail=True)
    run_rs("""
        fn main() -> i32 {
            let item = Option::<i32>::Some(42);
            if let Some(n) = item { return n - 42; }
            1
        }
    """)
    run_rs("fn main() -> i32 { if let Some(n) = 1 { return n; } 0 }", expect_fail=True)
    run_rs("""
        type Lit = i32;
        enum Gate { Input, And(Lit, Lit), Xor(Lit, Lit) }
        fn evaluate(g: Gate) -> i32 {
            match g {
                Gate::Input => 0,
                Gate::And(a, b) => a + b,
                Gate::Xor(_, b) => b,
            }
        }
        fn main() -> i32 {
            assert_eq!(evaluate(Gate::And(40, 2)), 42);
            assert_eq!(evaluate(Gate::Xor(5, 6)), 6);
            0
        }
    """)
    run_rs("enum E { V(i32,i32) } fn main() { let x = E::V(1); }", expect_fail=True)
    run_rs("""
        fn main() -> i32 {
            let a: [i32; 1] = [42];
            let item = Option::<&i32>::Some(&a[0]);
            if let Some(&v) = item { return v - 42; }
            1
        }
    """)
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
    run_rs("async fn work() {} fn main() {}", expect_out="")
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

        #[cfg(feature = "never")]
        compile_error!("disabled compile_error! must be skipped");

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


def test_struct_let_patterns_and_let_else():
    run_rs("""
        struct Request { work: i32, sender: i32 }
        struct KeyEvent { code: i32, kind: i32, modifiers: i32 }
        fn split(r: Request) -> i32 {
            let Request { work, sender } = r;
            work * 10 + sender
        }
        fn unwrap_some(o: Option<KeyEvent>) -> i32 {
            let Some(KeyEvent { code, kind, .. }) = o else { return -1; };
            code * 10 + kind
        }
        fn unwrap_res(r: Result<i32, i32>) -> i32 {
            let Ok(v) = r else { return 99; };
            v
        }
        fn main() -> i32 {
            let r = Request { work: 2, sender: 3 };
            let o = Option::<KeyEvent>::Some(KeyEvent { code: 4, kind: 5, modifiers: 6 });
            let bad = Option::<KeyEvent>::None;
            println!("{} {} {} {} {}", split(r), unwrap_some(o), unwrap_some(bad),
                unwrap_res(Ok(7)), unwrap_res(Err(8)));
            0
        }
    """, expect_out="23 45 -1 7 99")


def test_option_result_and_is_ok_and_unwrap_err():
    run_rs("""
        fn main() -> i32 {
            let a: Option<i32> = Some(2);
            let b: Option<i32> = None;
            let c = b.and(Some(9));
            let d = a.and(Some(7));
            let r: Result<i32, i32> = Err(4);
            let ok: Result<i32, i32> = Ok(5);
            let flag = ok.is_ok_and(|v| v == 5);
            let cc = match c { Some(v) => v, None => 0 };
            println!("{} {} {} {} {}", cc, d.unwrap(), r.unwrap_err(), flag,
                a.is_some_and(|v| v == 2));
            0
        }
    """, expect_out="0 7 4 true true")


def test_forward_declared_struct_and_enum_types():
    run_rs("""
        fn make() -> Outer {
            Outer { inner: Inner::Pair(2, 3), other: Inner::Unit }
        }
        enum Inner { Unit, Pair(i32, i32) }
        struct Outer { inner: Inner, other: Inner }
        fn main() -> i32 {
            let o = make();
            let v = match o.inner { Inner::Pair(a, b) => a * 10 + b, Inner::Unit => 0 };
            let w = match o.other { Inner::Unit => 1, Inner::Pair(a, _) => a };
            println!("{} {}", v, w);
            0
        }
    """, expect_out="23 1")


def test_structural_equality_structs_tuples_arrays_enums():
    run_rs("""
        #[derive(PartialEq, Clone, Copy)]
        enum E { A, B(i32), C { x: i32, y: i32 } }
        #[derive(PartialEq, Clone, Copy)]
        struct S { a: i32, b: i32 }
        fn main() -> i32 {
            let e1 = E::B(2);
            let e2 = E::B(2);
            let e3 = E::C { x: 1, y: 2 };
            let s1 = S { a: 1, b: 2 };
            let s2 = S { a: 1, b: 2 };
            let t1 = (1, S { a: 1, b: 2 });
            let t2 = (1, S { a: 1, b: 2 });
            let a1 = [S { a: 1, b: 2 }, S { a: 3, b: 4 }];
            let a2 = [S { a: 1, b: 2 }, S { a: 3, b: 4 }];
            println!("{} {} {} {} {} {} {} {}", e1 == e2, e1 == E::A,
                e3 == E::C { x: 1, y: 2 }, s1 == s2, s1 != S { a: 1, b: 3 },
                t1 == t2, a1 == a2,
                Option::<S>::Some(s1) == Option::<S>::Some(s2));
            0
        }
    """, expect_out="true false true true true true true true")


def test_derive_clone_structs_and_enums():
    run_rs("""
        #[derive(Clone)]
        struct Foo { x: i32 }
        #[derive(Clone)]
        enum Baz { A, B(i32) }
        fn main() -> i32 {
            let a = Foo { x: 1 };
            let b = a.clone();
            let c = Baz::B(2).clone();
            let v = match c { Baz::A => 0, Baz::B(x) => x };
            println!("{} {}", b.x, v);
            0
        }
    """, expect_out="1 2")


def test_generic_default_call_and_nested_block_use():
    run_rs("""
        struct W<T> { v: T }
        impl<T: Default> W<T> {
            fn make() -> T { T::default() }
        }
        #[derive(Default)]
        struct Foo { x: i32 }
        fn main() -> i32 {
            use std::sync::{atomic::{Ordering}, Arc};
            let a: i32 = W::<i32>::make();
            let b: Foo = W::<Foo>::make();
            println!("{} {}", a, b.x);
            0
        }
    """, expect_out="0 0")


def test_std_mem_cmp_ptr_prelude_aliases():
    run_rs("""
        fn main() -> i32 {
            let mut x: i32 = 10;
            let mut y: i32 = 20;
            let old = std::mem::replace(&mut x, 3);
            std::mem::swap(&mut x, &mut y);
            let z = mem::take(&mut y);
            let m = std::cmp::min(x + old, z);
            let n = cmp::max(m, 7);
            let p: *const i32 = std::ptr::null::<i32>();
            let pz = p as usize;
            println!("{} {} {} {} {} {}", old, x, y, m, n, pz);
            0
        }
    """, expect_out="10 20 0 3 7 0")


def test_contextual_bare_option_result_variants():
    run_rs("""
        fn maybe(flag: bool) -> Option<i32> {
            if flag { Some(7) } else { None }
        }
        fn result(flag: bool) -> Result<i32, i32> {
            match flag { true => Ok(3), false => Err(4) }
        }
        fn take(o: Option<i32>) -> i32 {
            if let Option::<i32>::Some(v) = o { v } else { 0 }
        }
        fn main() -> i32 {
            let x: Option<i32> = if true { Some(2) } else { None };
            let y: Option<i32> = None;
            let z = maybe(true);
            println!("{} {} {} {} {}", take(if true { Some(5) } else { None }),
                take(x), take(y), match z { Some(v) => v, None => 0 },
                match result(true) { Ok(v) => v, Err(e) => e });
            0
        }
    """, expect_out="5 2 0 7 3")


def test_if_let_and_while_let_nested_struct_patterns():
    run_rs("""
        struct KeyEvent { code: i32, kind: i32, modifiers: i32 }
        enum Event { Key(KeyEvent), Resize(i32, i32), Mouse(KeyEvent), None }
        fn handle(e: Event) -> i32 {
            let mut out = 0;
            if let Event::Key(KeyEvent { code, kind, .. }) = e {
                out += code * 10 + kind;
            } else {
                out += 1;
            }
            if let Event::Resize(w, h) = e {
                out += w * 10 + h;
            }
            if let Event::Mouse(KeyEvent { modifiers, .. }) = e {
                out += modifiers;
            }
            out
        }
        fn first(o: Option<i32>) -> i32 {
            if let Option::<i32>::Some(v) = o { v } else { 0 }
        }
        fn main() -> i32 {
            let mut sum = 0;
            let mut i = 3;
            while let Option::<i32>::Some(v) = if i > 0 {
                Option::<i32>::Some(i)
            } else {
                Option::<i32>::None
            } {
                sum += v;
                i -= 1;
            }
            println!("{} {} {} {}", handle(Event::Key(KeyEvent { code: 2, kind: 3, modifiers: 0 })),
                handle(Event::Resize(4, 5)),
                handle(Event::Mouse(KeyEvent { code: 0, kind: 0, modifiers: 8 })),
                first(Option::<i32>::Some(9)));
            println!("{}", sum);
            0
        }
    """, expect_out="23 46 9 9\n6")


def test_concat_and_repetition_macro_rules():
    run_rs("""
        macro_rules! csi {
            ($( $l:literal ),*) => { concat!("\x1b[", $( $l ),*) };
        }
        fn main() -> i32 {
            let a = csi!("0m");
            let b = csi!("1;", "31m");
            let c = concat!("a", "b", "c");
            if a == "\x1b[0m" && b == "\x1b[1;31m" && c == "abc" {
                println!("ok");
            }
            0
        }
    """, expect_out="ok")


def test_derive_default_and_default_expr():
    run_rs("""
        #[derive(Default)]
        struct Inner { x: i32, flag: bool }
        #[derive(Default)]
        enum Mode { #[default] Fast, Slow }
        #[derive(Default)]
        struct Config {
            width: i32,
            height: i32,
            opt: Option<i32>,
            inner: Inner,
            mode: Mode,
        }
        fn make() -> Config {
            Config { height: 9, ..Default::default() }
        }
        fn main() -> i32 {
            let c = Config { width: 5, ..Default::default() };
            let d = Config::default();
            let m = Mode::default();
            let n: Inner = Default::default();
            let o = make();
            println!("{} {} {} {} {} {} {} {}", c.width, c.height, c.inner.x,
                c.opt.is_none(), d.width, o.height, n.x,
                if matches!(m, Mode::Fast) { 1 } else { 0 });
            0
        }
    """, expect_out="5 0 0 true 0 9 0 1")


def test_struct_enum_variants_and_patterns():
    run_rs("""
        struct KeyEvent { code: i32, kind: i32, modifiers: i32 }
        enum Shape {
            Empty,
            Circle(i32),
            Rect { w: i32, h: i32 },
            Pair(i32, i32),
        }
        enum Event {
            Key(KeyEvent),
            None,
            Resize(i32, i32),
            Rgb { r: i32, g: i32, b: i32 },
        }
        fn area(s: Shape) -> i32 {
            match s {
                Shape::Empty => 0,
                Shape::Circle(r) => r * r,
                Shape::Rect { w, h } => w * h,
                Shape::Pair(a, b) => a + b,
            }
        }
        fn event(e: Event) -> i32 {
            match e {
                Event::Key(KeyEvent { code, kind, .. }) => code + kind,
                Event::None => 0,
                Event::Resize(w, h) => w + h,
                Event::Rgb { r, g: 10, b } => r + b,
                Event::Rgb { r, g, b } => r + g + b,
            }
        }
        fn key(e: KeyEvent) -> i32 {
            match e {
                KeyEvent { code: 7, modifiers, .. } => modifiers,
                KeyEvent { code, .. } => code,
            }
        }
        fn main() -> i32 {
            let a = Shape::Rect { w: 3, h: 4 };
            let b = Shape::Pair(5, 6);
            let c = Shape::Circle(2);
            println!("{} {} {} {}", area(a), area(b), area(c), area(Shape::Empty));
            println!("{} {} {} {}", event(Event::Key(KeyEvent { code: 2, kind: 3, modifiers: 4 })),
                event(Event::Resize(5, 6)), event(Event::Rgb { r: 1, g: 10, b: 2 }),
                event(Event::Rgb { r: 1, g: 2, b: 3 }));
            println!("{} {}", key(KeyEvent { code: 7, kind: 0, modifiers: 9 }),
                key(KeyEvent { code: 4, kind: 0, modifiers: 9 }));
            0
        }
    """, expect_out="12 11 4 0\n5 11 3 6\n9 4")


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
    """, expect_out="2 1 8.25\n4611686018427387903 true\n1 12")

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


def test_dyn_trait_dispatch():
    run_rs("""
        trait Speak {
            fn speak(&self) -> i32;
        }
        trait Bump {
            fn bump(&mut self, delta: i32) -> i32;
        }
        struct Dog { loud: i32 }
        struct Cat { quiet: i32 }

        impl Speak for Dog {
            fn speak(&self) -> i32 { self.loud * 10 }
        }
        impl Speak for Cat {
            fn speak(&self) -> i32 { self.quiet + 1 }
        }
        impl Bump for Dog {
            fn bump(&mut self, delta: i32) -> i32 {
                self.loud = self.loud + delta;
                self.loud
            }
        }

        fn hear(s: &dyn Speak) -> i32 {
            s.speak()
        }
        fn apply_bump(b: &mut dyn Bump, d: i32) -> i32 {
            b.bump(d)
        }

        fn main() -> i32 {
            let mut d = Dog { loud: 3 };
            let c = Cat { quiet: 4 };
            let a = hear(&d);
            let b = hear(&c);
            let e = (&c as &dyn Speak).speak();
            let f = apply_bump(&mut d, 5);
            println!("{} {} {} {} {}", a, b, e, f, d.loud);
            0
        }
    """, expect_out="30 5 5 8 8")


def test_local_grouped_nested_use_imports():
    run_rs("""
        mod outer {
            pub mod inner {
                pub fn f() -> i32 { 40 }
                pub fn g() -> i32 { 2 }
            }
        }
        fn main() -> i32 {
            use crate::outer::{
                inner::{f, g},
            };
            println!("{}", f() + g());
            0
        }
    """, expect_out="42")


def test_dyn_trait_supertrait_method():
    run_rs("""
        trait Base {
            fn base(&self) -> i32;
        }
        trait Sub: Base {}
        struct Dog { v: i32 }
        impl Base for Dog {
            fn base(&self) -> i32 { self.v }
        }
        impl Sub for Dog {}
        fn call(s: &dyn Sub) -> i32 {
            s.base()
        }
        fn main() -> i32 {
            let d = Dog { v: 42 };
            println!("{}", call(&d));
            0
        }
    """, expect_out="42")


def test_shared_cfrt_core_from_rust():
    run_rs("""
        fn main() -> i32 {
            let buf: *mut u8 = cfrt_buf_new(4, 2);
            let mut a: [i32; 1] = [10];
            let mut b: [i32; 1] = [20];
            let mut c: [i32; 1] = [30];
            let mut out: [i32; 1] = [0];
            cfrt_buf_push(buf, a.as_slice_mut().as_mut_ptr() as *mut u8);
            cfrt_buf_push(buf, b.as_slice_mut().as_mut_ptr() as *mut u8);
            cfrt_buf_push(buf, c.as_slice_mut().as_mut_ptr() as *mut u8);
            let popped: i32 = cfrt_buf_pop(buf, out.as_slice_mut().as_mut_ptr() as *mut u8);
            let len: usize = cfrt_buf_len(buf);
            let cap: usize = cfrt_buf_cap(buf);
            cfrt_buf_free(buf);
            println!("{} {} {} {}", len, cap, popped, out[0]);
            0
        }
    """, expect_out="2 4 1 30")
    with tempfile.TemporaryDirectory() as tmp:
        src = os.path.join(tmp, "cfrt_hls.rs")
        with open(src, "w") as f:
            f.write("fn main() -> i32 { let p: *mut u8 = cfrt_buf_new(4, 2); cfrt_buf_free(p); 0 }\n")
        res = subprocess.run([CF, "--verilog", src], capture_output=True, text=True)
        assert res.returncode != 0
        assert "not supported with --verilog" in res.stderr


def test_async_await_eager():
    run_rs("""
        async fn add_one(x: i32) -> i32 {
            x + 1
        }
        async fn compute(x: i32) -> i32 {
            let a: i32 = add_one(x).await;
            let b: i32 = add_one(a).await;
            b * 2
        }
        fn main() -> i32 {
            println!("{}", block_on(compute(19)));
            0
        }
    """, expect_out="42")


def test_future_poll_fn_eager():
    run_rs("""
        use core::future::poll_fn;
        use core::task::Poll;
        fn main() -> i32 {
            let p = poll_fn(|cx| {
                let _ = cx;
                Poll::Ready(42)
            }).await;
            let q = poll_fn(|_| Poll::Ready(7)).await;
            println!("{} {}", p, q);
            0
        }
    """, expect_out="42 7", env_extra={"CFABRIC_RS_SHIM_TRACE": "1"},
           expect_stderr_contains="rust-shim check.future_poll_fn [std-type]")


def test_transmute_reference_target_type():
    run_rs("""
        use core::mem;
        struct S { v: i32 }
        impl S {
            fn set(&mut self) {
                let s2 = unsafe { mem::transmute::<&mut Self, &mut S>(self) };
                s2.v = 42;
            }
        }
        fn main() -> i32 {
            let mut s = S { v: 0 };
            s.set();
            println!("{}", s.v);
            0
        }
    """, expect_out="42")


def test_synthetic_container_lowering_placeholders():
    run_rs("""
        struct S { v: Vec<i32> }
        fn main() -> i32 {
            let mut s = S { v: Vec::new() };
            s.v.push(1);
            let _ = s.v.pop();
            let n = s.v.len();
            let _ = s.v.as_slice();
            println!("{}", n);
            0
        }
    """, expect_out="0", env_extra={"CFABRIC_RS_SHIM_TRACE": "1"},
           expect_stderr_contains="rust-shim lower.container_methods [lowering-placeholder]")


def test_std_io_stream_handles():
    run_rs("""
        use std::io::{self, stdout, stderr};
        fn main() -> i32 {
            let a = stdout();
            let b = stderr();
            let c = std::io::stdout();
            let _ = (a, b, c);
            println!("ok");
            0
        }
    """, expect_out="ok", env_extra={"CFABRIC_RS_SHIM_TRACE": "1"},
           expect_stderr_contains="rust-shim check.std_io_stream [std-type]")


def test_closure_reborrows_captured_self():
    run_rs("""
        struct S { v: i32 }
        impl S {
            fn sum(&self) -> i32 {
                let a = || self.v;
                let b = || self.v + 1;
                a() + b()
            }
        }
        fn main() -> i32 {
            let s = S { v: 20 };
            println!("{}", s.sum());
            0
        }
    """, expect_out="41")


def test_iterator_index_adapter_placeholder():
    # The adapter is modeled with an explicit zero iterator frame and keeps
    # shim provenance; it is no longer an unresolved type.
    run_rs("""
        fn main() -> i32 {
            let a: [u8; 2] = [1, 2];
            let it = a.as_slice().with_state_ids();
            let _ = it;
            0
        }
    """, expect_out="", env_extra={"CFABRIC_RS_SHIM_TRACE": "1"},
           expect_stderr_contains="check.iterator_index_adapter")


def test_qualified_array_try_from():
    # Qualified try_from is modeled as an explicit unresolved value; the
    # unused binding lowers, and shim provenance is still reported.
    run_rs("""
        fn main() -> i32 {
            let a: [u8; 2] = [1, 2];
            let r = <[u8; 2]>::try_from(a.as_slice());
            let _ = r;
            0
        }
    """, expect_out="", env_extra={"CFABRIC_RS_SHIM_TRACE": "1"},
           expect_stderr_contains="check.array_conversions")


def test_any_dyn_methods():
    run_rs("""
        use core::any::Any;
        trait A: Any {
            fn val(&self) -> i32;
        }
        struct Dog { v: i32 }
        impl A for Dog {
            fn val(&self) -> i32 { self.v }
        }
        fn inspect(x: &dyn A) -> i32 {
            let _id = x.type_id();
            let d = x.downcast_ref::<Dog>();
            if d.is_some() { 1 } else { 0 }
        }
        fn main() -> i32 {
            let d = Dog { v: 42 };
            let x: &dyn A = &d;
            let _ = inspect(x);
            println!("{} {}", x.val(), x.type_id());
            0
        }
    """, expect_out="42 0", env_extra={"CFABRIC_RS_SHIM_TRACE": "1"},
           expect_stderr_contains="rust-shim check.any_methods [method-resolution]")


def test_associated_default_used_as_value():
    run_rs("""
        #[derive(Default)]
        struct S { x: i32 }
        fn take(v: S) -> i32 { v.x }
        fn main() -> i32 {
            let s = S::default;
            let t = take(S::default);
            println!("{} {}", s.x, t);
            0
        }
    """, expect_out="0 0")


def test_with_layout_style_props_fields():
    run_rs("""
        enum Display { Flex }
        struct Size;
        struct Gap;
        struct Padding;
        struct Position;
        struct Inset;
        struct Margin;
        struct FlexDirection;
        struct FlexWrap;
        struct FlexBasis;
        struct AlignItems;
        struct AlignContent;
        struct JustifyContent;
        struct Overflow;

        #[with_layout_style_props]
        struct Props {
            base: i32,
        }

        fn read(p: Props) -> i32 {
            let _ = p.display;
            let _ = p.width;
            let _ = p.height;
            let _ = p.min_width;
            let _ = p.gap;
            let _ = p.column_gap;
            let _ = p.padding_left;
            let _ = p.position;
            let _ = p.inset;
            let _ = p.margin_right;
            let _ = p.flex_direction;
            let _ = p.flex_grow;
            let _ = p.flex_shrink;
            let _ = p.align_items;
            let _ = p.justify_content;
            let _ = p.overflow_y;
            p.base
        }

        fn main() -> i32 {
            println!("ok");
            0
        }
    """, expect_out="ok", env_extra={"CFABRIC_RS_SHIM_TRACE": "1"},
           expect_stderr_contains="rust-shim parser.layout_style_props [syntax]")


def test_if_let_slice_pattern_from_vec_as_slice():
    run_rs("""
        struct Item { text: i32, index: i32 }
        struct Line { segments: Vec<Item> }
        impl Line {
            fn first(&self) -> i32 {
                if let [segment] = self.segments.as_slice() {
                    return segment.text + segment.index;
                }
                0
            }
        }
        fn main() -> i32 {
            println!("ok");
            0
        }
    """, expect_out="ok")


def test_large_tuple_destructuring():
    run_rs("""
        enum S { V { a: i32, b: i32 } }
        fn main() -> i32 {
            let (
                a, b, c, d, e, f, g, h, i, j,
            ) = (1, 2, 3, 4, 5, 6, 7, 8, 9, 10);
            let v = match S::V { a: 20, b: 22 } {
                S::V {
                    a, b
                } => (
                    a, b, a, b, a, b, a, b, a, b,
                ),
            };
            println!("{} {} {} {} {}", a + j, b + i, c + h, d + g, e + f);
            0
        }
    """, expect_out="11 11 11 11 11")


def test_include_macro():
    with tempfile.TemporaryDirectory() as tmp:
        inc = os.path.join(tmp, "helper.rs")
        src = os.path.join(tmp, "main.rs")
        with open(inc, "w") as f:
            f.write("fn included_val() -> i32 { 42 }\n")
        with open(src, "w") as f:
            f.write('include!("helper.rs");\nfn main() -> i32 { println!("{}", included_val()); 0 }\n')
        res = subprocess.run([CF, src], capture_output=True, text=True)
        assert res.returncode == 0, res.stderr
        assert res.stdout.strip() == "42", res.stdout


def test_str_slice_type():
    run_rs("""
        fn first_byte(s: &str) -> u8 { s[0] }
        fn main() -> i32 {
            let s: &str = b"Hi";
            println!("{} {}", s.len(), first_byte(s));
            0
        }
    """, expect_out="2 72")


def test_enum_variant_use_alias():
    run_rs("""
        enum Color { Red, Green, Blue }
        use Color::{Red as R, Green as G};
        fn code(c: Color) -> i32 {
            match c {
                Color::Red => 1,
                Color::Green => 2,
                Color::Blue => 3,
            }
        }
        fn main() -> i32 {
            let a = R;
            let b = G;
            println!("{} {}", code(a), code(b));
            0
        }
    """, expect_out="1 2")


def test_unicode_char_escape():
    run_rs("""
        fn main() -> i32 {
            let a: u32 = '\\u{fe0f}';
            let b: u32 = '\\u{41}';
            let c: u32 = '\\u{00_42}';
            let d: u32 = '┌';
            let e: u32 = '一';
            println!("{} {} {} {} {}", a, b, c, d, e);
            0
        }
    """, expect_out="65039 65 66 9484 19968")


def test_bitflags_expansion():
    run_rs("""
        bitflags! {
            pub struct Flags: u8 {
                const A = 0b0001;
                const B = 0b0010;
            }
        }
        fn main() -> i32 {
            let f = Flags::A | Flags::B;
            let a = Flags::A;
            println!("{} {} {}", f.bits(), if f.contains(a) { 1 } else { 0 }, Flags::empty().bits());
            0
        }
    """, expect_out="3 1 0")


def test_default_generic_type_param():
    run_rs("""
        struct Wrap<T, R = ()> {
            val: T,
        }
        fn main() -> i32 {
            let w: Wrap<i32> = Wrap::<i32> { val: 42 };
            println!("{}", w.val);
            0
        }
    """, expect_out="42")


def test_option_take_and_if_let_infer():
    run_rs("""
        struct Pair { x: i32, y: i32 }
        struct Holder { slot: Option<Pair> }
        impl Holder {
            fn take_sum(&mut self) -> i32 {
                if let Some(p) = self.slot.take() {
                    return p.x + p.y;
                }
                -1
            }
        }
        fn main() -> i32 {
            let mut h = Holder { slot: Some(Pair { x: 19, y: 23 }) };
            let a = h.take_sum();
            let b = h.take_sum();
            let prev = h.slot.replace(Pair { x: 10, y: 5 });
            let c: char = 'A';
            println!("{} {} {} {} {}", a, b, if prev.is_none() { 1 } else { 0 }, h.take_sum(), c as u32);
            0
        }
    """, expect_out="42 -1 1 15 65")


def test_macro_doc_rep_and_blanket_impl():
    run_rs("""
        trait Marker { fn mark(&self) -> i32; }
        impl<T: Marker> Marker for T {
            fn mark(&self) -> i32 { 0 }
        }
        macro_rules! mk_enum {
            ($(#[$m:meta])* $name:ident) => {
                $(#[$m])*
                pub enum $name {
                    A,
                    B,
                }
            }
        }
        mk_enum!(
            /// Doc comment skipped in macro args
            Kind
        );
        fn main() -> i32 {
            let k = Kind::B;
            let v = match k {
                Kind::A => 1,
                Kind::B => 7,
            };
            println!("{}", v);
            0
        }
    """, expect_out="7")


def test_option_combinators_and_contextual_return():
    run_rs("""
        fn is_big(x: i32) -> bool { x > 10 }
        fn double(x: i32) -> i32 { x * 2 }
        fn fallback() -> i32 { 99 }
        fn make_opt(flag: bool, v: i32) -> Option<i32> {
            if flag {
                return Some(v);
            }
            None
        }
        fn tail_opt(v: i32) -> Option<i32> {
            Some(v + 1)
        }
        fn main() -> i32 {
            let a = make_opt(true, 12);
            let b = make_opt(false, 0);
            let c = tail_opt(20);
            let r1 = if a.is_some_and(is_big) { 1 } else { 0 };
            let r2 = if b.is_some_and(is_big) { 1 } else { 0 };
            let r3 = a.map_or(0, double);
            let r4 = b.map_or(5, double);
            let r5 = b.unwrap_or_else(fallback);
            let r6 = c.as_ref().unwrap();
            println!("{} {} {} {} {} {}", r1, r2, r3, r4, r5, r6);
            0
        }
    """, expect_out="1 0 24 5 99 21")


def test_option_result_full_combinators():
    run_rs("""
        fn inc(x: i32) -> i32 { x + 1 }
        fn only_even(x: i32) -> bool { x % 2 == 0 }
        fn half_opt(x: i32) -> Option<i32> {
            if x % 2 == 0 { Some(x / 2) } else { None }
        }
        fn def_opt() -> Option<i32> { Some(77) }
        fn mk_opt(ok: bool, v: i32) -> Option<i32> { if ok { Some(v) } else { None } }
        fn mk_res(ok: bool, v: i32) -> Result<i32, i32> { if ok { Ok(v) } else { Err(-1) } }
        fn main() -> i32 {
            let a = mk_opt(true, 10);
            let b = mk_opt(false, 0);
            let r_map = a.map(inc).unwrap_or(0);
            let r_map_n = b.map(inc).unwrap_or(9);
            let r_and = a.and_then(half_opt).unwrap_or(0);
            let r_or = b.or(a).unwrap_or(0);
            let r_ore = b.or_else(def_opt).unwrap_or(0);
            let r_flt1 = a.filter(only_even).unwrap_or(-1);
            let r_flt2 = mk_opt(true, 11).filter(only_even).unwrap_or(-1);
            let r_def = b.unwrap_or_default();
            let r_inline = a.map_or(0, |x: i32| x * 3);
            let res_ok = mk_res(true, 42);
            let res_err = mk_res(false, 0);
            let r_rok = res_ok.ok().unwrap_or(0);
            let r_rmap = res_ok.map(inc).unwrap_or(0);
            let r_rerr = res_err.ok().unwrap_or(5);
            println!("{} {} {} {} {} {} {} {} {} {} {} {}",
                r_map, r_map_n, r_and, r_or, r_ore, r_flt1, r_flt2, r_def, r_inline, r_rok, r_rmap, r_rerr);
            0
        }
    """, expect_out="11 9 5 10 77 10 -1 0 30 42 43 5")


def test_capturing_option_result_combinators():
    run_rs("""
        fn main() -> i32 {
            let base: i32 = 10;
            let mul: i32 = 3;
            let a: Option<i32> = Option::<i32>::Some(5);
            let b: Option<i32> = Option::<i32>::None;
            let r1 = a.map(|x: i32| x + base).unwrap_or(0);
            let r2 = b.map_or(base, |x: i32| x + base);
            let r3 = b.unwrap_or_else(|| base + 2);
            let r4 = a.is_some_and(|x: i32| x + base == 15);
            let r5 = a.and_then(|x: i32| -> Option<i32> {
                if x > 3 { Option::<i32>::Some(x + base) } else { Option::<i32>::None }
            }).unwrap_or(0);
            let r6 = b.or_else(|| -> Option<i32> { Option::<i32>::Some(base) }).unwrap_or(0);
            let r7 = a.filter(|x: i32| x + base == 15).unwrap_or(-1);
            let r8 = a.map(|x: i32| x * mul).unwrap_or(0);
            let r9 = b.map(|x: i32| x * mul).unwrap_or(7);
            println!("{} {} {} {} {} {} {} {} {}", r1, r2, r3, r4, r5, r6, r7, r8, r9);
            0
        }
    """, expect_out="15 10 12 true 15 10 5 15 7")


def test_impl_iterator_2d_tables_and_matches_alternation():
    run_rs("""
        static TABLE: [[u8; 3]; 2] = [[1, 2, 3], [4, 5, 6]];
        enum E { A, B }
        fn f(a: E, b: E) -> i32 {
            use E::{A, B};
            let v = if matches!((a, b), (E::A, E::A) | (E::B, E::A)) { 1 } else { 0 };
            if matches!(a, A) { 10 + v } else { 20 + v }
        }
        fn letters(s: &str) -> impl Iterator<Item = (usize, u32)> {
            s.char_indices()
        }
        fn generic_iter<I: Iterator<Item = (usize, u32)>>(iter: I) -> i32 {
            0
        }
        fn passthrough(s: &str) -> impl Iterator<Item = (usize, u32)> {
            let it = s.char_indices();
            it
        }
        fn compile_iter_param(iter: impl Iterator<Item = (usize, u32)>) -> impl Iterator<Item = (usize, u32)> {
            iter.map(|(i, c)| (i, c + 1))
        }
        fn main() -> i32 {
            let mut it = letters(b"AB");
            let a = it.next().unwrap();
            let b = it.next().unwrap();
            let mut once_it = once(5);
            let mut mapped = compile_iter_param(letters(b"AB"));
            let m0 = mapped.next().unwrap();
            let m1 = mapped.next().unwrap();
            println!("{} {} {} {} {} {} {} {}", TABLE[1][2], f(E::A, E::A), f(E::A, E::B),
                a.0, b.0, once_it.next().unwrap(), m0.1, m1.1);
            0
        }
    """, expect_out="6 11 10 0 1 5 66 67")


def test_box_dyn_trait_coercion():
    run_rs("""
        trait Speak { fn speak(&self) -> i32; }
        struct Dog { v: i32 }
        impl Speak for Dog { fn speak(&self) -> i32 { self.v } }
        fn make() -> Box<dyn Speak> {
            Box::new(Dog { v: 7 })
        }
        fn main() -> i32 {
            let b: Box<dyn Speak> = make();
            let c: Box<dyn Speak> = Box::new(Dog { v: 9 });
            println!("{} {}", b.speak(), c.speak());
            0
        }
    """, expect_out="7 9")


def test_generic_trait_impl_and_box_from_raw():
    run_rs("""
        use core::marker::PhantomData;
        trait DropRaw {
            fn drop_raw(&self, raw: *mut ());
        }
        struct DropRawImpl<T> {
            _marker: PhantomData<T>,
        }
        impl<T> DropRaw for DropRawImpl<T> {
            fn drop_raw(&self, raw: *mut ()) {
                unsafe {
                    let _ = Box::from_raw(raw as *mut T);
                }
            }
        }
        fn main() -> i32 {
            let mut value: i32 = 42;
            let raw: *mut i32 = &mut value;
            let holder = DropRawImpl::<i32> { _marker: PhantomData };
            let d: &dyn DropRaw = &holder;
            d.drop_raw(raw as *mut ());
            let boxed: Box<i32> = Box::new(42);
            let bp = Box::into_raw(boxed);
            let bv = unsafe { *bp };
            println!("ok {}", bv);
            0
        }
    """, expect_out="ok 42")


def test_char_indices_and_iterator_adapters():
    run_rs("""
        fn main() -> i32 {
            let s: &str = b"A\\xc3\\xa9";
            let t: &str = b"Z";
            let mut it = s.char_indices();
            let a = it.next().unwrap();
            let b = it.next().unwrap();
            let mut rev = s.char_indices().rev();
            let r0 = rev.next().unwrap();
            let r1 = rev.next().unwrap();
            let mut mp = s.char_indices().map(|(i, c)| (i, c as u32 + 1));
            let m0 = mp.next().unwrap();
            let mut fm = s.char_indices().filter_map(|(i, c)| -> Option<i32> {
                if c as u32 == 233 { Option::<i32>::Some(i as i32) } else { Option::<i32>::None }
            });
            let mut ch = s.char_indices().chain(t.char_indices());
            let c0 = ch.next().unwrap();
            let c1 = ch.next().unwrap();
            let c2 = ch.next().unwrap();
            let mut fi = s.char_indices();
            let hit = fi.find(|(i, c)| c as u32 == 233).unwrap();
            let mut sc = s.char_indices().scan(None, |state, (i, c)| {
                let prev = state.replace(c as u32);
                Some((i, prev.is_some()))
            });
            let s0 = sc.next().unwrap();
            let s1 = sc.next().unwrap();
            println!("{} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {}",
                a.0, a.1, b.0, b.1, r0.0, r0.1, r1.0, r1.1,
                m0.0, m0.1, fm.next().unwrap(), c0.1, c1.1, c2.1,
                hit.0, s1.1);
            println!("{} {}", s0.1, fi.next().is_none());
            0
        }
    """, expect_out="0 65 1 233 1 233 0 65 0 66 1 65 233 90 1 true\nfalse true")


def test_unsafe_expression_blocks():
    run_rs("""
        fn bump(x: i32) -> i32 {
            unsafe {
                let y: i32 = x + 1;
                y
            }
        }
        fn main() -> i32 {
            let mut arr: [i32; 2] = [40, 2];
            let s: &mut [i32] = &mut arr;
            let p: *mut i32 = s.as_mut_ptr();
            let a: i32 = unsafe { *p };
            let b: i32 = unsafe {
                let q: *const i32 = p;
                *q.add(1)
            };
            let c: i32 = bump(a);
            println!("{} {} {}", a, b, c);
            0
        }
    """, expect_out="40 2 41")

def test_primitive_intrinsic_path_and_trait_impl():
    run_rs("""
        trait CheckedAdd {
            fn checked_add(&self, v: &Self) -> Option<Self>;
        }
        impl CheckedAdd for usize {
            fn checked_add(&self, v: &usize) -> Option<usize> {
                usize::checked_add(*self, *v)
            }
        }
        fn main() -> i32 {
            let a: usize = 5;
            let b: usize = 7;
            let c = usize::checked_add(a, b);
            let d = a.checked_add(b);
            let e = CheckedAdd::checked_add(&a, &b);
            match c { Some(v) => println!("c={}", v), None => println!("c=none") }
            match d { Some(v) => println!("d={}", v), None => println!("d=none") }
            match e { Some(v) => println!("e={}", v), None => println!("e=none") }
            0
        }
    """, expect_out="c=12\nd=12\ne=12")


def test_primitive_checked_overflow_is_none():
    run_rs("""
        fn main() -> i32 {
            let a: u8 = 250;
            let b: u8 = 10;
            match a.checked_add(b) {
                Some(_) => println!("some"),
                None => println!("none"),
            }
            match a.checked_add(5) {
                Some(v) => println!("{}", v),
                None => println!("none"),
            }
            0
        }
    """, expect_out="none\n255")


def test_std_layout_size_align_shim():
    run_rs("""
        use std::alloc::Layout;
        fn main() -> i32 {
            let layout = Layout::from_size_align(16, 8).unwrap();
            let s: usize = layout.size();
            let a: usize = layout.align();
            println!("{} {}", s, a);
            0
        }
    """, expect_out="0 0")


def test_glob_import_enum_variant_resolution():
    run_rs("""
        mod inner {
            pub enum E { A, B(i32) }
            pub fn make() -> E { E::B(3) }
        }
        use inner::*;
        fn main() -> i32 {
            match make() {
                E::A => println!("a"),
                E::B(v) => println!("b={}", v),
            }
            0
        }
    """, expect_out="b=3")


def test_nonnull_as_ptr_mutable():
    run_rs("""
        use core::ptr::NonNull;
        fn main() -> i32 {
            let mut x: i32 = 9;
            let p = NonNull::from(&mut x);
            let raw = p.as_ptr();
            unsafe { *raw = 11; }
            println!("{}", x);
            0
        }
    """, expect_out="11")


def test_leading_core_path_call():
    run_rs("""
        fn main() -> i32 {
            let mut x: i32 = 0;
            unsafe { ::core::ptr::write(&mut x, 17); }
            println!("{}", x);
            0
        }
    """, expect_out="17")


def test_c_abi_type_aliases_and_duration_micros():
    run_rs("""
        use core::time::Duration;
        fn take_aliases(a: size_t, b: ssize_t, c: intptr_t, d: uintptr_t) -> usize {
            a + (b as usize) + (c as usize) + d
        }
        fn main() -> i32 {
            let s = take_aliases(1, 2, 3, 4);
            let d = Duration::new(2, 500_000_000);
            let us = d.as_micros();
            let ms = d.as_millis();
            let d2 = d.saturating_add(Duration::new(1, 0));
            let ok_r: Result<i32, i32> = Ok(7);
            let err_r: Result<i32, i32> = Err(9);
            assert_eq!(s, 10);
            assert_eq!(us, 2_500_000);
            assert_eq!(ms, 2_500);
            assert_eq!(d2.as_secs(), 3);
            assert!(ok_r.is_ok());
            assert!(err_r.is_err());
            println!("ok");
            0
        }
    """, expect_out="ok")


def test_general_layout_intrinsics():
    # Unit layout, offset_of!, size_of_val/align_of_val, and const-generic
    # array lengths all go through the same monomorphized IR.
    src = (
        "struct S { x: i32, y: [u32; 4], z: u128 }\n"
        "fn check<T, const N: usize>(x: &[T; N]) {\n"
        "    let y = x as &[T];\n"
        "    assert_eq!(core::mem::size_of::<[T; N]>(), core::mem::size_of_val(y));\n"
        "    assert_eq!(core::mem::align_of::<[T; N]>(), core::mem::align_of_val(y));\n"
        "    assert_eq!(core::mem::align_of::<T>(), core::mem::align_of_val(y));\n"
        "}\n"
        "fn main() {\n"
        "    assert_eq!(core::mem::size_of::<()>(), 0);\n"
        "    assert_eq!(core::mem::align_of::<()>(), 1);\n"
        "    assert_eq!(core::mem::offset_of!(S, x), 0);\n"
        "    assert_eq!(core::mem::offset_of!(S, y), core::mem::size_of::<i32>());\n"
        "    assert!(core::mem::offset_of!(S, z) >=\n"
        "            core::mem::offset_of!(S, y) + core::mem::size_of::<[u32; 4]>());\n"
        "    assert_eq!(core::mem::size_of::<S>() % core::mem::align_of::<S>(), 0);\n"
        "    check(&[0u8; 7]);\n"
        "    check(&[0u32; 3]);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_qualified_assoc_type():
    # `<T as Trait>::Assoc` in type position used to parse away to an unknown
    # type, so a function returning the projection returned 0.
    src = (
        "trait SignedUnsigned {\n"
        "    type Opposite;\n"
        "    fn convert(self) -> Self::Opposite;\n"
        "}\n"
        "impl SignedUnsigned for isize {\n"
        "    type Opposite = usize;\n"
        "    fn convert(self) -> usize { self as usize }\n"
        "}\n"
        "impl SignedUnsigned for usize {\n"
        "    type Opposite = isize;\n"
        "    fn convert(self) -> isize { self as isize }\n"
        "}\n"
        "fn lit() -> <isize as SignedUnsigned>::Opposite { 7 }\n"
        "fn via_method(x: isize) -> <isize as SignedUnsigned>::Opposite { x.convert() }\n"
        "fn main() {\n"
        "    assert_eq!(lit(), 7);\n"
        "    assert_eq!(via_method(22), 22);\n"
        "    let neg: <usize as SignedUnsigned>::Opposite = -5;\n"
        "    assert_eq!(neg, -5);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_borrow_of_rvalue_and_ref_patterns():
    # `&<rvalue>` used to hand out the value itself as a pointer, and match
    # arms only accepted `_` after `&`.
    src = (
        "fn main() {\n"
        "    let x = &3;\n"
        "    assert_eq!(*x, 3);\n"
        "    let mut n = 0;\n"
        "    match x { &3 => n = n + 1, _ => { } }\n"
        "    match x { &y => n = n + y, _ => { } }\n"
        "    match x { &ref a => n = n + *a, _ => { } }\n"
        "    assert_eq!(n, 7);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_reference_equality():
    # `&x == &y` compares the pointees; raw pointers still compare addresses.
    src = (
        "#[derive(PartialEq)]\n"
        "struct Point { x: isize }\n"
        "fn main() {\n"
        "    let a = 3;\n"
        "    let b = 3;\n"
        "    assert_eq!(&a, &b);\n"
        "    assert!(&a != &4);\n"
        "    assert_eq!(&Point { x: 34 }, &Point { x: 34 });\n"
        "    let pa = &a as *const i32;\n"
        "    let pb = &b as *const i32;\n"
        "    assert!(pa != pb);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_methods_on_vec_reference():
    # `&Vec<T>` receivers share the Vec layout, so len/is_empty/iteration
    # must see the vector, not fall back to an empty default.
    src = (
        "fn main() {\n"
        "    let xs = vec!(1, 2, 3, 4, 5);\n"
        "    let r = &xs;\n"
        "    assert_eq!(r.len(), 5);\n"
        "    assert!(!r.is_empty());\n"
        "    let mut sum = 0;\n"
        "    for x in r { sum += *x; }\n"
        "    assert_eq!(sum, 15);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_to_string_primitives():
    # Integer and bool to_string build real decimal text (String is
    # NUL-terminated and as_str reads it back).
    src = (
        "fn main() {\n"
        "    assert_eq!((42).to_string().as_str(), \"42\");\n"
        "    assert_eq!((0).to_string().as_str(), \"0\");\n"
        "    assert_eq!((-7).to_string().as_str(), \"-7\");\n"
        "    assert_eq!(255u8.to_string().as_str(), \"255\");\n"
        "    assert_eq!(true.to_string().as_str(), \"true\");\n"
        "    assert_eq!(false.to_string().as_str(), \"false\");\n"
        "    assert_eq!((42).to_string(), \"42\");\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_array_element_conversion():
    # Arrays of equal length convert element-wise between numeric element
    # types, and a literal operand takes its type from the other side.
    src = (
        "fn main() {\n"
        "    let a = [1, 2];\n"
        "    let b: [i32; 2] = a;\n"
        "    let c: [u8; 2] = b;\n"
        "    assert_eq!(b[0], 1);\n"
        "    assert_eq!(b[1], 2);\n"
        "    assert_eq!(c[0] as i32, 1);\n"
        "    assert_eq!(c[1] as i32, 2);\n"
        "    let big = 3000000000u64;\n"
        "    assert_eq!(big == 3000000000, true);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_repr_packed():
    # repr(packed) removes inter-field padding and forces alignment 1.
    src = (
        "#[repr(packed)]\n"
        "struct P { a: u8, b: u32, c: u16 }\n"
        "struct Q { a: u8, b: u32, c: u16 }\n"
        "fn main() {\n"
        "    assert_eq!(core::mem::size_of::<P>(), 7);\n"
        "    assert_eq!(core::mem::align_of::<P>(), 1);\n"
        "    assert_eq!(core::mem::size_of::<Q>(), 12);\n"
        "    let p = P { a: 1, b: 2, c: 3 };\n"
        "    assert_eq!(p.a, 1);\n"
        "    assert_eq!(p.b, 2);\n"
        "    assert_eq!(p.c, 3);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_glob_variants_nested_types_dyn():
    # Glob-imported tuple/unit variants work as bare constructors;
    # nested item definitions resolve regardless of order; bare trait
    # objects with assoc bindings type as dyn; char literals are u32.
    src = (
        "enum E { A(i32), B }\n"
        "use E::*;\n"
        "trait Foo { type A; fn boo(&self) -> Self::A; }\n"
        "impl Foo for char { type A = i32; fn boo(&self) -> i32 { 7 } }\n"
        "fn baz(x: &Foo<A=i32>) -> i32 { x.boo() }\n"
        "fn main() {\n"
        "    let e = A(41);\n"
        "    assert_eq!(match e { A(x) => x + 1, B => 0 }, 42);\n"
        "    let u = B;\n"
        "    assert_eq!(match u { A(x) => x, B => 7 }, 7);\n"
        "    assert_eq!(baz(&'a'), 7);\n"
        "    struct Outer { w: Inner }\n"
        "    struct Inner { a: isize }\n"
        "    let mut p = Outer { w: Inner { a: 1 } };\n"
        "    p.w.a = 2;\n"
        "    assert_eq!(p.w.a, 2);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_numeric_field_patterns():
    # Tuple-style fields can be bound by numeric name in struct patterns
    # for both tuple structs and tuple enum variants.
    src = (
        "enum E { A(i32, i32), B }\n"
        "struct S(i32, i32);\n"
        "fn main() {\n"
        "    let e = E::A(42, 7);\n"
        "    match &e { E::A { 0: x, 1: y } => assert_eq!(*x + *y, 49), _ => panic!(\"bad\") }\n"
        "    let s = S(10, 20);\n"
        "    match s { S { 0: x, .. } => assert_eq!(x, 10), _ => panic!(\"bad\") }\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_prelude_type_shadowing():
    # A user struct named like a prelude type (Box) shadows the prelude
    # template instead of resolving to its single `handle` field.
    src = (
        "struct Box { x: usize }\n"
        "impl Box {\n"
        "    fn get(&self) -> &usize { &self.x }\n"
        "    fn set(&mut self, x: usize) { self.x = x; }\n"
        "}\n"
        "fn main() {\n"
        "    let mut a_box = Box { x: 0 };\n"
        "    a_box.set(22);\n"
        "    let v = *a_box.get();\n"
        "    a_box.set(v + 1);\n"
        "    assert_eq!(23, *a_box.get());\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_generic_fn_as_value():
    # A generic fn item bound with `let` instantiates per call site from
    # the argument types (including several instantiations of one binding).
    src = (
        "fn f<T>(x: Vec<T>) -> T { x.into_iter().next().unwrap() }\n"
        "fn id<T>(x: T) -> T { x }\n"
        "fn main() {\n"
        "    let f1 = f;\n"
        "    assert_eq!(f1(vec![1, 2, 3]), 1);\n"
        "    assert_eq!(f1(vec![\"a\".to_string()]), \"a\".to_string());\n"
        "    let g = id;\n"
        "    assert_eq!(g(41) + 1, 42);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_closure_capture_name_collision():
    # A closure passed to a generic fn captures the caller's local even
    # when the generic fn has a parameter of the same name with a
    # different type; mono must not retag the capture from the host param.
    src = (
        "struct X { x: isize }\n"
        "fn f2<F>(a: isize, f: F) -> isize where F: FnOnce(isize) { f(1); a }\n"
        "fn main() {\n"
        "    let mut a = X { x: 1 };\n"
        "    assert_eq!(f2(a.x, |_| a.x = 50), 1);\n"
        "    assert_eq!(a.x, 50);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_generic_slice_params():
    # Generic `&[T]` parameters infer T from array arguments (not UNKNOWN),
    # iteration over them yields references, `(&x).clone()` copies the
    # pointee, and generic structs with `&'a mut [T]` fields infer T from
    # the field initializer.
    src = (
        "struct MS<'a, T> { data: &'a mut [T] }\n"
        "fn first<T>(x: &[T]) -> T where T: Clone { x[0].clone() }\n"
        "fn each<T, F>(x: &[T], mut f: F) where F: FnMut(&T) { for v in x { f(v) } }\n"
        "fn main() {\n"
        "    let a = [10, 20, 30];\n"
        "    assert_eq!(first(&a), 10);\n"
        "    let mut sum = 0_usize;\n"
        "    each(&a, |v| sum += *v);\n"
        "    assert_eq!(sum, 60);\n"
        "    let x = 42;\n"
        "    assert_eq!((&x).clone(), 42);\n"
        "    let mut d = [1_i64, 2, 3];\n"
        "    let s = MS { data: &mut d };\n"
        "    s.data[1] = 9;\n"
        "    assert_eq!(d[1], 9);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_bound_closure_capture_persists():
    # A closure bound with `let` and called in a loop must accumulate into
    # the captured local: the capture cell is spilled once at the
    # definition site, not re-initialized at every call.
    src = (
        "fn main() {\n"
        "    let v = vec![1, 2, 3];\n"
        "    let mut sum = 0;\n"
        "    let f = |i| { sum += *i; };\n"
        "    for x in &v { f(x); }\n"
        "    assert_eq!(sum, 6);\n"
        "    let mut n = 10;\n"
        "    let c = || n += 1;\n"
        "    c();\n"
        "    assert_eq!(n, 11);\n"
        "    c();\n"
        "    assert_eq!(n, 12);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_blanket_impl_methods():
    # Methods from blanket impls (`impl<T: Get> Grab for T`) parse into
    # generic-impl bodies and dispatch on concrete receivers, with
    # associated-type return types resolved through the receiver type.
    src = (
        "trait Get { type Value; fn get(&self) -> &Self::Value; }\n"
        "struct S { x: isize }\n"
        "impl Get for S { type Value = isize; fn get(&self) -> &isize { &self.x } }\n"
        "trait Grab { type U; fn grab(&self) -> &<Self as Grab>::U; }\n"
        "impl<T: Get> Grab for T { type U = <T as Get>::Value; fn grab(&self) -> &<T as Get>::Value { self.get() } }\n"
        "fn main() {\n"
        "    let s = S { x: 100 };\n"
        "    assert_eq!(*s.grab(), 100);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_generic_enum_struct_variants():
    # Generic enum struct variants infer their instance from field values,
    # and associated-type payloads (`K::Value`) are not mistaken for the
    # bare type parameter during substitution.
    src = (
        "enum E<T> { A { v: T }, B }\n"
        "fn main() {\n"
        "    let e = E::A { v: 42 };\n"
        "    match e { E::A { v } => assert_eq!(v, 42), _ => panic!(\"bad\") }\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_borrow_of_payload_free_enum_rvalue():
    # `&C::B` for a payload-free enum must materialize storage: the enum
    # is a scalar tag, so handing out the value wire as a pointer loads
    # from the tag's numeric address.
    src = (
        "enum C { A, B, Cc }\n"
        "fn f(x: &C) -> usize { (*x) as usize }\n"
        "fn main() {\n"
        "    assert_eq!(f(&C::B), 1);\n"
        "    assert_eq!(f(&C::A), 0);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_fn_sharing_struct_name():
    # A free fn sharing its return struct's name wins the call
    # expression over the struct constructor.
    src = (
        "mod kitty {\n"
        "    pub struct cat { meows: usize, name: String }\n"
        "    impl cat { pub fn get_name(&self) -> String { self.name.clone() } }\n"
        "    pub fn cat(in_name: String) -> cat { cat { name: in_name, meows: 0 } }\n"
        "}\n"
        "use kitty::cat;\n"
        "fn main() {\n"
        "    assert_eq!(cat(\"Spreckles\".to_string()).get_name(), \"Spreckles\".to_string());\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_blanket_impl_where_bound():
    # Blanket impls whose bound comes from a where clause are recorded
    # for bound checking, and primitives satisfy builtin traits
    # (Default) when checking generic instantiations.
    src = (
        "trait MyTrait { fn get(&self) -> Self; }\n"
        "impl<T> MyTrait for T where T: Default { fn get(&self) -> T { Default::default() } }\n"
        "fn test_eq<M>(m: M) where M: MyTrait + Default { assert_eq!(m.get(), M::default()); }\n"
        "fn main() {\n"
        "    test_eq(0_usize);\n"
        "    test_eq(42_i32);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_trait_param_assoc_in_defaults():
    # Trait default methods referencing `T::Item` for the trait's own
    # type parameter T, plus bare PhantomData::<T> values.
    src = (
        "use std::marker::PhantomData;\n"
        "trait Trait { type Item; }\n"
        "struct Struct;\n"
        "impl Trait for Struct { type Item = u32; }\n"
        "trait Wrap<T> where T: Trait {\n"
        "    fn via(&self, _: T::Item) -> u32;\n"
        "    fn via_default(&self, _: T::Item) -> u32 { 40 }\n"
        "}\n"
        "struct E<T>(PhantomData<T>);\n"
        "impl<T> Wrap<T> for E<T> where T: Trait {\n"
        "    fn via(&self, x: T::Item) -> u32 { x }\n"
        "}\n"
        "fn main() {\n"
        "    let e = E(PhantomData::<Struct>);\n"
        "    assert_eq!(e.via(2), 2);\n"
        "    assert_eq!(e.via_default(0), 40);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_qualified_assoc_calls():
    # `<Self as Trait>::method()` (and generic variants with turbofish)
    # dispatch to the impl for the qualified self type, including
    # chained `<T as Foo>::U::method()` associated-type paths.
    src = (
        "trait Foo { type U; }\n"
        "trait Bar { fn method() -> u32; fn generic_method<T>() -> usize; }\n"
        "struct MyFoo;\n"
        "struct MyBar;\n"
        "impl Foo for MyFoo { type U = MyBar; }\n"
        "impl Bar for MyBar { fn method() -> u32 { 2u32 } fn generic_method<T>() -> usize { size_of::<T>() } }\n"
        "fn foo<T>() where T: Foo, T::U: Bar {\n"
        "    assert_eq!(2u32, <T as Foo>::U::method());\n"
        "    assert_eq!(8usize, <T as Foo>::U::generic_method::<f64>());\n"
        "}\n"
        "fn main() {\n"
        "    assert_eq!(2u32, <MyBar as Bar>::method());\n"
        "    assert_eq!(8usize, <MyBar as Bar>::generic_method::<f64>());\n"
        "    assert_eq!(8usize, MyBar::generic_method::<f64>());\n"
        "    foo::<MyFoo>();\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_enumerate_items():
    # enumerate() over into_iter()/iter() yields (index, value) with
    # owned values for into_iter and references for iter.
    src = (
        "fn main() {\n"
        "    let vec = vec![10, 20, 30];\n"
        "    let mut sum = 0;\n"
        "    for (i, e) in vec.iter().enumerate() { sum += i * 100 + *e; }\n"
        "    assert_eq!(sum, 0 * 100 + 10 + 1 * 100 + 20 + 2 * 100 + 30);\n"
        "    let vec2 = vec![1, 2, 3];\n"
        "    for (i, e) in vec2.into_iter().enumerate() {\n"
        "        assert_eq!(i + 1, e);\n"
        "    }\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_user_eq_partial_cmp_ops():
    # ==/!= dispatch to the user's PartialEq::eq and ordering operators
    # derive from PartialOrd::partial_cmp, not structural comparison.
    src = (
        "use std::cmp::Ordering;\n"
        "struct Always;\n"
        "impl PartialEq for Always { fn eq(&self, _other: &Always) -> bool { true } }\n"
        "struct RevInt(isize);\n"
        "impl PartialEq for RevInt { fn eq(&self, other: &RevInt) -> bool { let RevInt(this) = *self; let RevInt(other) = *other; this == other } }\n"
        "impl PartialOrd for RevInt { fn partial_cmp(&self, other: &RevInt) -> Option<Ordering> { let RevInt(this) = *self; let RevInt(other) = *other; other.partial_cmp(&this) } }\n"
        "fn main() {\n"
        "    assert!(Always == Always);\n"
        "    assert!(!(Always != Always));\n"
        "    assert!(RevInt(2) < RevInt(1));\n"
        "    assert!(RevInt(1) > RevInt(2));\n"
        "    assert!(RevInt(1) <= RevInt(1));\n"
        "    assert!(RevInt(1) >= RevInt(1));\n"
        "    assert!(RevInt(2) == RevInt(2));\n"
        "    assert!(RevInt(2) != RevInt(1));\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_ref_pattern_bindings():
    # `ref mut x` shorthand fields bind the field's address: writes
    # through *x land in the original struct; plain `mut x` copies.
    src = (
        "struct Foo { x: i32, y: i32 }\n"
        "fn main() {\n"
        "    let mut f = Foo { x: 10, y: 0 };\n"
        "    match f { Foo { ref mut x, .. } => *x = 11 }\n"
        "    assert_eq!(f.x, 11);\n"
        "    match f { Foo { ref x, ref y } => assert_eq!(*x + *y, 11) }\n"
        "    match f { Foo { mut x, y: ref mut y } => { x = 12; *y = 1; } }\n"
        "    assert_eq!(f.x, 11);\n"
        "    assert_eq!(f.y, 1);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_mut_slice_field_assign():
    # Index assignment through a &mut slice field of an immutable
    # binding writes through to the pointee array.
    src = (
        "struct MS<'a> { data: &'a mut [i32] }\n"
        "fn main() {\n"
        "    let mut data: [i32; 3] = [1, 2, 3];\n"
        "    let slice = MS { data: &mut data };\n"
        "    assert_eq!(slice.data[0], 1);\n"
        "    slice.data[0] += 4;\n"
        "    assert_eq!(data[0], 5);\n"
        "    slice.data[1] = 9;\n"
        "    assert_eq!(data[1], 9);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_iterator_next_back():
    # next_back consumes from the back; bound iterators (let-bound and
    # generic parameters) keep their state across calls and loops.
    src = (
        "fn pairwise_sub<T:DoubleEndedIterator<Item=i32>>(mut t: T) -> i32 {\n"
        "    let mut result = 0;\n"
        "    loop {\n"
        "        let front = t.next();\n"
        "        let back = t.next_back();\n"
        "        match (front, back) {\n"
        "            (Some(f), Some(b)) => { result += b - f; }\n"
        "            _ => { return result; }\n"
        "        }\n"
        "    }\n"
        "}\n"
        "fn main() {\n"
        "    let v = vec![1i32, 2, 3, 4, 5, 6];\n"
        "    assert_eq!(pairwise_sub(v.clone().into_iter()), 9);\n"
        "    let mut it = v.into_iter();\n"
        "    assert_eq!(it.next().unwrap(), 1);\n"
        "    assert_eq!(it.next_back().unwrap(), 6);\n"
        "    assert_eq!(it.next().unwrap(), 2);\n"
        "    let mut sum = 0;\n"
        "    for x in vec![1i32, 2, 3, 4].into_iter() { sum += x; }\n"
        "    assert_eq!(sum, 10);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_assoc_binding_inference():
    # `K: Trait<Value=Option<V>>` recovers V from K's impl associated
    # type at instantiation, even though V appears only in K's bound.
    src = (
        "trait UnifyKey { type Value; }\n"
        "struct Node<K:UnifyKey> { pub key: K, pub value: K::Value }\n"
        "impl UnifyKey for i32 { type Value = Option<u32>; }\n"
        "impl UnifyKey for u32 { type Value = Option<i32>; }\n"
        "fn foo<K : UnifyKey<Value=Option<V>>,V : Clone>(node: &Node<K>) -> Option<V> { node.value.clone() }\n"
        "fn main() {\n"
        "    let node: Node<i32> = Node { key: 1, value: Some(22) };\n"
        "    assert_eq!(foo(&node), Some(22));\n"
        "    let node2: Node<u32> = Node { key: 1, value: Some(23) };\n"
        "    assert_eq!(foo(&node2), Some(23));\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_cross_instance_enum_eq():
    # Enums of the same template with different payload types compare
    # by tag and converted payload (Option<u32> vs inferred Option<i64>).
    src = (
        "fn main() {\n"
        "    let a: Option<u32> = Some(22);\n"
        "    assert!(a == Some(22));\n"
        "    assert!(a != Some(23));\n"
        "    let n: Option<u32> = None;\n"
        "    assert!(n != Some(22));\n"
        "    assert!(n == None);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_static_slice_storage():
    # Slice/array statics (and pointers to them) have real inline
    # storage: writes persist, and const chains through other consts
    # keep their length.
    src = (
        "const aa: [isize; 3] = [1, 2, 3];\n"
        "const ab: &'static [isize; 3] = &aa;\n"
        "const ac: &'static [isize] = ab;\n"
        "static mut test: &'static mut [isize] = &mut [1];\n"
        "static mut arr: [i32; 2] = [1, 2];\n"
        "fn main() {\n"
        "    let b: &[isize] = &[1, 2, 3];\n"
        "    assert!(ac == b);\n"
        "    assert_eq!(ac.len(), 3);\n"
        "    unsafe {\n"
        "        test[0] += 1;\n"
        "        assert_eq!(test[0], 2);\n"
        "        arr[0] = 9;\n"
        "        assert_eq!(arr[0], 9);\n"
        "        arr[1] = 12;\n"
        "        assert_eq!(arr[1], 12);\n"
        "    }\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_assoc_return_and_alias_dispatch():
    # `<I as Foo>::A` return types substitute through the impl assoc
    # table at monomorphization, including same-width aliases
    # (impl for isize serving i64 receivers and vice versa).
    src = (
        "trait Foo { type A; fn boo(&self) -> Self::A; }\n"
        "impl Foo for isize { type A = usize; fn boo(&self) -> usize { 42 } }\n"
        "impl Foo for u64 { type A = i32; fn boo(&self) -> i32 { 7 } }\n"
        "fn foo2<I: Foo>(x: I) -> <I as Foo>::A { x.boo() }\n"
        "fn main() {\n"
        "    let a = 42;\n"
        "    assert_eq!(foo2(a), 42);\n"
        "    assert_eq!(foo2(42isize), 42);\n"
        "    assert_eq!(42i64.boo(), 42);\n"
        "    assert_eq!(42u64.boo(), 7);\n"
        "    assert_eq!(foo2(9u64), 7);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_cell_get_set():
    # Cell::new/get/set/replace/take read and write a real heap cell,
    # including through a &Cell receiver.
    src = (
        "use std::cell::Cell;\n"
        "fn main() {\n"
        "    let x = Cell::new(5);\n"
        "    assert_eq!(x.get(), 5);\n"
        "    x.set(7);\n"
        "    assert_eq!(x.get(), 7);\n"
        "    assert_eq!(x.replace(8), 7);\n"
        "    assert_eq!(x.take(), 8);\n"
        "    assert_eq!(x.get(), 0);\n"
        "    let y = &Cell::new(3);\n"
        "    y.set(4);\n"
        "    assert_eq!(y.get(), 4);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_ref_enum_patterns():
    # `&Some(b)` / `&None` patterns test the tag through the reference,
    # tuple patterns included, and &Option methods autoderef.
    src = (
        "fn select<'r>(x: &'r Option<i32>, y: &'r Option<i32>) -> &'r Option<i32> {\n"
        "    match (x, y) {\n"
        "        (&None, &None) => x,\n"
        "        (&Some(_), _) => x,\n"
        "        (&None, &Some(_)) => y,\n"
        "    }\n"
        "}\n"
        "fn main() {\n"
        "    let y: Option<i32> = Some(3);\n"
        "    let z = match &y { &Some(b) => *b, &None => 0 };\n"
        "    assert_eq!(z, 3);\n"
        "    assert_eq!((&y).unwrap(), 3);\n"
        "    assert!((&y).is_some());\n"
        "    assert!(!(&y).is_none());\n"
        "    let n: Option<i32> = None;\n"
        "    assert_eq!((&n).unwrap_or(-1), -1);\n"
        "    let x = None;\n"
        "    assert_eq!(select(&x, &y).unwrap(), 3);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_const_nested_fields():
    # Const-eval follows field chains through const references and
    # nested struct literals (s.b, k.c.e), not just a direct literal.
    src = (
        "struct S { a: i32, b: i32 }\n"
        "struct D { d: i32, e: i32 }\n"
        "struct K { a: i32, b: i32, c: D }\n"
        "const s: S = S { a: 10, b: 20 };\n"
        "const k: K = K { a: 10, b: 20, c: D { d: 30, e: 40 } };\n"
        "const rs: &S = &s;\n"
        "static t: i32 = s.b;\n"
        "static m: i32 = k.c.e;\n"
        "static u: i32 = rs.b;\n"
        "fn main() {\n"
        "    assert_eq!(t, 20);\n"
        "    assert_eq!(m, 40);\n"
        "    assert_eq!(u, 20);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_string_len():
    # String::len/is_empty measure the actual bytes (via strlen), not
    # the container placeholder zero.
    src = (
        "fn main() {\n"
        "    let s = \"hello\".to_string();\n"
        "    assert_eq!(s.len(), 5);\n"
        "    assert!(!s.is_empty());\n"
        "    let e = \"\".to_string();\n"
        "    assert_eq!(e.len(), 0);\n"
        "    assert!(e.is_empty());\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_mutable_closure_capture():
    # A closure mutating a captured variable writes through to the
    # caller's local (mutable captures are by-reference parameters).
    src = (
        "fn main() {\n"
        "    let mut s = 0;\n"
        "    let f = |i| { s += i; };\n"
        "    f(5);\n"
        "    f(7);\n"
        "    assert_eq!(s, 12);\n"
        "    let t = 40;\n"
        "    let g = |i| i + t;\n"
        "    assert_eq!(g(2), 42);\n"
        "    fn apply<F>(mut f: F) where F: FnMut(i32) { f(5); }\n"
        "    apply(|i| { s += i; });\n"
        "    assert_eq!(s, 17);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_enum_ctor_fn_value():
    # An enum variant with a known expected fn-pointer type synthesizes a
    # constructor function (e.g. `static F: fn(usize) -> Option<usize> = { Some }`).
    src = (
        "static MAKE: fn(usize) -> Option<usize> = { Some };\n"
        "fn main() {\n"
        "    assert_eq!(MAKE(200), Some(200));\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_vec_clone_and_borrow_call():
    # Vec::clone produces an independent buffer (its destination slot is
    # zeroed before init), and borrowing a call result materializes a
    # temporary rather than treating the returned value as an address.
    src = (
        "fn bar(v: &mut [usize]) -> Vec<usize> { v.to_vec() }\n"
        "fn forty_one() -> i32 { 41 }\n"
        "fn main() {\n"
        "    let mut v = vec!(1, 2, 3, 100);\n"
        "    let c = v.clone();\n"
        "    assert_eq!(c.len(), 4);\n"
        "    assert_eq!(v.clone(), bar(&mut v));\n"
        "    assert_eq!(*&forty_one(), 41);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_const_patterns_and_block_closures():
    # Module constants in patterns match by value (not as bindings);
    # block-wrapped closures are callable like plain closures.
    src = (
        "const FOO: isize = 10;\n"
        "const BAR: isize = 3;\n"
        "const C: &'static isize = &1000;\n"
        "static D: isize = *C;\n"
        "fn main() {\n"
        "    let x: isize = 3;\n"
        "    assert_eq!(match x { FOO => 1, BAR => 2, _ => 3 }, 2);\n"
        "    let y = match 7 { v => v + 1, _ => 0 };\n"
        "    assert_eq!(y, 8);\n"
        "    assert_eq!(D, 1000);\n"
        "    let f = {|i| i + 1};\n"
        "    assert_eq!(f(41), 42);\n"
        "    let g = {|i| i};\n"
        "    assert_eq!(g(2), 2);\n"
        "    assert_eq!(g(5), 5);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_float_abs_and_const_eval():
    # Float abs() uses OP_FABS, and float/comparison statics evaluate
    # their initializers with real float arithmetic.
    src = (
        "static B: f64 = 3.0 + 2.7;\n"
        "static C: f32 = 1.5;\n"
        "static GE: bool = 1.0f64 >= -2.0;\n"
        "static GT: bool = 2 > -2;\n"
        "fn main() {\n"
        "    assert_eq!((-1.5f64).abs(), 1.5);\n"
        "    assert_eq!((-1.5f32).abs(), 1.5);\n"
        "    assert_eq!(B, 5.7);\n"
        "    assert_eq!(C, 1.5);\n"
        "    let a = &B;\n"
        "    assert_eq!((*a - 5.7).abs() < 1.0e-6, true);\n"
        "    assert!(GE);\n"
        "    assert!(GT);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_box_and_raw_ptr_equality():
    # Box<T> and &T compare pointees; raw pointers compare addresses and
    # .add on a pointer-to-array strides whole arrays.
    src = (
        "struct Point { x: isize }\n"
        "fn main() {\n"
        "    assert_eq!(Box::new(Point{x:34}), Box::new(Point{x:34}));\n"
        "    assert!(&Point{x:34} == &Point{x:34});\n"
        "    let a = Box::new(Point{x:1});\n"
        "    let b = Box::new(Point{x:2});\n"
        "    assert!(a != b);\n"
        "    let arr = [1u8, 2, 3];\n"
        "    let p = &raw const arr;\n"
        "    let q = unsafe { p.add(1) };\n"
        "    assert!(p != q);\n"
        "    assert_eq!((q as usize) - (p as usize), 3);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_ptr_null_and_prim_operator():
    # ptr::null() (with and without turbofish) is a null pointer, and a
    # user Mul impl for a primitive receiver desugars the operator.
    src = (
        "use std::ptr;\n"
        "use std::ops::Mul;\n"
        "struct S { x: *const u8 }\n"
        "static A: S = S { x: 0 as *const u8 };\n"
        "struct Foo { x: f64 }\n"
        "impl Mul<Foo> for f64 {\n"
        "    type Output = Foo;\n"
        "    fn mul(self, rhs: Foo) -> Foo { Foo { x: self + rhs.x } }\n"
        "}\n"
        "fn main() {\n"
        "    assert_eq!(A.x, ptr::null());\n"
        "    assert_eq!(A.x, ptr::null::<u8>());\n"
        "    let f2: Foo = 3.0 * Foo { x: 5.0 };\n"
        "    assert_eq!(f2.x, 8.0);\n"
        "    assert_eq!(core::mem::min_align_of::<u64>(), 8);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_index_through_refs():
    # Indexing autoderefs through any number of reference layers, in
    # expressions and in static initializers alike.
    src = (
        "static A: [u8; 1] = [104];\n"
        "static B: u8 = (&A)[0];\n"
        "static C: &'static &'static [u8; 1] = & &A;\n"
        "static D: u8 = (&C)[0];\n"
        "fn main() {\n"
        "    assert_eq!(B, A[0]);\n"
        "    assert_eq!(D, A[0]);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_format_and_concat_macros():
    # format! builds a String from literal segments and typed arguments;
    # concat! folds string and literal arguments into one literal.
    src = (
        "fn main() {\n"
        "    assert_eq!(format!(\"x{}\", 1).as_str(), \"x1\");\n"
        "    assert_eq!(format!(\"{}\", \"a\").as_str(), \"a\");\n"
        "    assert_eq!(format!(concat!(\"foo\", \"{}\"), \"baz\").as_str(), \"foobaz\");\n"
        "    assert_eq!(concat!(1, 2, 3, 4f32, 4.0, 'a', true), \"12344.0atrue\");\n"
        "    assert_eq!(concat!(-1, 0x10, 1_000), \"-1161000\");\n"
        "    let s = format!(\"{} + {} = {}\", 40, 2, 42);\n"
        "    assert_eq!(s.as_str(), \"40 + 2 = 42\");\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_generic_fn_item_const():
    # A generic function named as a value instantiates at the expected
    # fn-pointer type of the const that holds it.
    src = (
        "fn foo<T>(a: T) -> T { a }\n"
        "static F: fn(usize) -> usize = { foo };\n"
        "static BLK: usize = { struct S { a: usize } S { a: 300 }.a };\n"
        "fn main() {\n"
        "    assert_eq!(F(41), 41);\n"
        "    assert_eq!(BLK, 300);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_atomics_and_static_storage():
    # AtomicUsize locals and statics have real places: fetch_add/CAS
    # mutate them, ATOMIC_USIZE_INIT is zero, and static mut persists.
    src = (
        "use std::sync::atomic::{AtomicUsize, ATOMIC_USIZE_INIT, Ordering};\n"
        "static LOG: AtomicUsize = ATOMIC_USIZE_INIT;\n"
        "static mut G: i32 = 42;\n"
        "fn main() {\n"
        "    let a = AtomicUsize::new(41);\n"
        "    assert_eq!(a.fetch_add(1, Ordering::SeqCst), 41);\n"
        "    assert_eq!(a.load(Ordering::SeqCst), 42);\n"
        "    assert_eq!(a.compare_and_swap(42, 9, Ordering::SeqCst), 42);\n"
        "    assert_eq!(a.load(Ordering::SeqCst), 9);\n"
        "    LOG.fetch_add(5, Ordering::SeqCst);\n"
        "    LOG.fetch_add(2, Ordering::SeqCst);\n"
        "    assert_eq!(LOG.load(Ordering::SeqCst), 7);\n"
        "    assert_eq!(G, 42);\n"
        "    unsafe { G = 7; }\n"
        "    assert_eq!(G, 7);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_mpsc_and_blanket_traits():
    # mpsc channel over a shared queue, blanket trait impls for
    # primitives, and trait default methods on primitive receivers.
    src = (
        "use std::sync::mpsc::{channel, Sender, Receiver};\n"
        "trait Foo : Send { fn foo(self, x: i32) -> i32 { x + 1 } }\n"
        "impl<T: Send> Foo for T {}\n"
        "fn main() {\n"
        "    assert_eq!(5i32.foo(41), 42);\n"
        "    let (tx, rx): (Sender<i64>, Receiver<i64>) = channel();\n"
        "    tx.send(31337).unwrap();\n"
        "    assert_eq!(rx.recv().unwrap(), 31337);\n"
        "    let (tx2, rx2) = channel();\n"
        "    tx2.send(1).unwrap();\n"
        "    tx2.send(2).unwrap();\n"
        "    assert_eq!(rx2.recv().unwrap(), 1);\n"
        "    assert_eq!(rx2.recv().unwrap(), 2);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_pattern_ranges_and_negatives():
    # Negative literal patterns, `..`/`..=`/`...` range patterns, and
    # byte-string patterns against slices all match by content.
    src = (
        "fn main() {\n"
        "    assert_eq!(match -1 { -1 => 1, _ => 0 }, 1);\n"
        "    assert_eq!(match 5 { 1..5 => 1, 5..=9 => 2, _ => 0 }, 2);\n"
        "    assert_eq!(match 100 { b'a' ... b'z' => 1, _ => 0 }, 1);\n"
        "    let buf = vec!(97u8, 98, 99, 100);\n"
        "    assert_eq!(match &buf[0..3] { b\"def\" => 1, b\"abc\" => 2, _ => 3 }, 2);\n"
        "    assert!(\"kitty\" != \"gittx\");\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_qualified_hrtb_types():
    # Qualified associated types as impl targets and where predicates,
    # HRTB fn types, leading-`::` uses, cast array lengths, and a fn
    # sharing its name with a generic struct in a turbofish call.
    src = (
        "trait Int { type T; }\n"
        "trait NonZero { fn non_zero(self) -> bool; }\n"
        "impl Int for i32 { type T = i32; }\n"
        "impl NonZero for <i32 as Int>::T { fn non_zero(self) -> bool { self != 0 } }\n"
        "trait C { fn foo(&self) {} }\n"
        "impl C for for<'a> fn(&'a u8) {}\n"
        "fn foo<I: Int>(t: I) -> bool where <I as Int>::T : NonZero { true }\n"
        "struct cat<U> { v: usize }\n"
        "fn cat<U>(v: usize) -> cat<U> { cat { v } }\n"
        "fn main() {\n"
        "    use ::std::mem;\n"
        "    mem::drop(2_usize);\n"
        "    assert!(NonZero::non_zero(22_i32));\n"
        "    assert!(!NonZero::non_zero(0_i32));\n"
        "    assert!(foo(3_i32));\n"
        "    let _n: cat<isize> = cat::<isize>(52);\n"
        "    let _a: [bool; 1 as usize] = [true; 1 as usize];\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_raw_strings_and_blocks():
    # Raw byte strings keep backslashes literal, line continuations join,
    # ptr-to-array compares by content yet .add strides whole arrays, and
    # const blocks accept pub use and macro_rules with paren bodies.
    src = (
        "static BAZ: &'static [u8] = br\"a\\n\";\n"
        "static BLK: usize = { macro_rules! baz { () => (412) } baz!() };\n"
        "mod foo { pub trait Value { fn value(&self) -> usize; } }\n"
        "static PUBU: usize = { pub use foo::Value; 200 };\n"
        "fn main() {\n"
        "    assert_eq!(BAZ.len(), 3);\n"
        "    assert_eq!(BAZ[1], 92u8);\n"
        "    assert_eq!(BLK, 412);\n"
        "    assert_eq!(PUBU, 200);\n"
        "    let s = b\"a\\\n                 b\";\n"
        "    assert_eq!(s, b\"ab\");\n"
        "    static FA: &'static [u8; 3] = b\"a\\xF0\\t\";\n"
        "    assert_eq!(FA, &[97u8, 240u8, 9u8][..]);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_enum_discriminants():
    # Explicit enum discriminants are honored by integer casts, with
    # implicit variants continuing from the previous value.
    src = (
        "enum E { A = 5, B, C = -2, D }\n"
        "const K: E = E::B;\n"
        "static S: E = E::C;\n"
        "fn main() {\n"
        "    assert_eq!(E::A as i32, 5);\n"
        "    assert_eq!(E::B as i32, 6);\n"
        "    assert_eq!(E::C as i32, -2);\n"
        "    assert_eq!(E::D as i32, -1);\n"
        "    assert_eq!(K as i32, 6);\n"
        "    assert_eq!(S as i32, -2);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_slice_mutation_and_vec_coercion():
    # &mut Vec coerces to &mut [T] over the Vec's elements, slices support
    # reverse/sort, and Vec compares by content with arrays.
    src = (
        "fn rev(v: &mut [i32]) { v.reverse(); }\n"
        "fn sort(v: &mut [i32]) { v.sort(); }\n"
        "fn main() {\n"
        "    let mut a = [1, 2, 3, 4];\n"
        "    rev(&mut a);\n"
        "    assert_eq!(a, [4, 3, 2, 1]);\n"
        "    sort(&mut a);\n"
        "    assert_eq!(a, [1, 2, 3, 4]);\n"
        "    let mut v: Vec<i32> = vec!(3, 1, 2);\n"
        "    rev(&mut v);\n"
        "    sort(&mut v);\n"
        "    assert_eq!(v[0], 1);\n"
        "    assert_eq!(v[2], 3);\n"
        "    assert!(v != [3, 2, 1]);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_tuple_pattern_modifiers():
    # & and ref in tuple let patterns are honored: & dereferences each
    # element, ref borrows it.
    src = (
        "fn main() {\n"
        "    let (&x, &y) = (&3, &'a');\n"
        "    assert_eq!(x, 3);\n"
        "    assert_eq!(y, 'a');\n"
        "    let v = (1, 2);\n"
        "    let (ref a, ref b) = v;\n"
        "    assert_eq!(*a, 1);\n"
        "    assert_eq!(*b, 2);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_borrow_tuple_field():
    # &tuple.0 is the address of the field, not the field value; tuple
    # structs use the same positional field access.
    src = (
        "struct Foo(isize, isize);\n"
        "fn main() {\n"
        "    let v = (1, 2);\n"
        "    let a = &v.0;\n"
        "    let b = &v.1;\n"
        "    assert_eq!(*a, 1);\n"
        "    assert_eq!(*b, 2);\n"
        "    let mut f = Foo(3, 4);\n"
        "    {\n"
        "        let c = &f.0;\n"
        "        let d = &mut f.1;\n"
        "        *d = 9;\n"
        "        assert_eq!(*c, 3);\n"
        "    }\n"
        "    assert_eq!(f.0, 3);\n"
        "    assert_eq!(f.1, 9);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_unit_comparisons():
    # () is comparable: equal to itself and never less than itself.
    src = (
        "fn main() {\n"
        "    assert_eq!((), ());\n"
        "    assert!(!(() != ()));\n"
        "    assert!(!(() < ()));\n"
        "    assert!(() <= ());\n"
        "    assert!(!(() > ()));\n"
        "    assert!(() >= ());\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_operator_trait_methods():
    # The std operator traits on primitives lower to the same operations as
    # their operator spellings.
    src = (
        "fn main() {\n"
        "    assert_eq!(5i32.add(3), 8);\n"
        "    assert_eq!(5i32.sub(3), 2);\n"
        "    assert_eq!(5i32.mul(3), 15);\n"
        "    assert_eq!(5i32.bitand(3), 1);\n"
        "    assert_eq!(5i32.bitor(3), 7);\n"
        "    assert_eq!(5i32.bitxor(3), 6);\n"
        "    assert_eq!(5i32.shl(1), 10);\n"
        "    assert_eq!(true.bitand(true), true);\n"
        "    assert_eq!(false.bitor(true), true);\n"
        "    assert_eq!((5i32).not(), -6);\n"
        "    assert_eq!((5i32).neg(), -5);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_str_slice_view():
    # A &str carrying a length is viewed as a byte slice, so to_string copies
    # its bytes and match on &**string works.
    src = (
        "fn is_kitty(s: &String) -> bool {\n"
        "    match &**s { \"kitty\" => true, _ => false }\n"
        "}\n"
        "fn main() {\n"
        "    let s = \"kitty\".to_string();\n"
        "    assert_eq!(s.as_str(), \"kitty\");\n"
        "    assert!(is_kitty(&s));\n"
        "    assert!(!is_kitty(&\"gata\".to_string()));\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_fat_pointers():
    # *const [T] is a two-word value: through a function parameter, a
    # return value, a struct field, and .cast() to a thin pointer.
    src = (
        "fn thin<T>(x: *const [T]) -> *const T { x.cast::<T>() }\n"
        "struct Holder { s: *const [u8] }\n"
        "fn make(x: &[u8]) -> *const [u8] { x as *const [u8] }\n"
        "fn main() {\n"
        "    let a = [1u8, 2, 3];\n"
        "    let s: &[u8] = &a;\n"
        "    let base = s.as_ptr() as usize;\n"
        "    let fat = make(s);\n"
        "    assert_eq!(core::mem::size_of::<*const [u8]>(),\n"
        "               core::mem::size_of::<usize>() * 2);\n"
        "    assert_eq!((thin(fat) as usize).wrapping_sub(base), 0);\n"
        "    assert_eq!((Holder { s: fat }.s.cast::<u8>() as usize).wrapping_sub(base), 0);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_repr_layout_and_validation():
    src = (
        "#[repr(align(64))]\n"
        "struct A(u8);\n"
        "#[repr(transparent)]\n"
        "struct B<T>(T);\n"
        "#[repr(transparent)]\n"
        "enum E<T> { Only(T) }\n"
        "fn main() {\n"
        "    assert_eq!(core::mem::align_of::<A>(), 64);\n"
        "    assert_eq!(core::mem::size_of::<A>() % 64, 0);\n"
        "    assert_eq!(core::mem::size_of::<B<u32>>(), core::mem::size_of::<u32>());\n"
        "    assert_eq!(core::mem::size_of::<E<u64>>(), core::mem::size_of::<u64>());\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")
    # Invalid repr combinations and non-constant static initializers.
    run_rs("#[repr(transparent)] struct T(u64, u32);", expect_fail=True)
    run_rs("#[repr(transparent, align(16))] struct T(u64);", expect_fail=True)
    run_rs("#[repr(transparent, C)] struct T(u64);", expect_fail=True)
    run_rs("#[repr(transparent)] enum E { A(u8), B(u8) }", expect_fail=True)
    run_rs("fn f(x: u32) { static FOO: u32 = x; let _ = FOO; }",
           expect_fail=True)
    run_rs('extern "C" { static FOO: u32 = 0; }', expect_fail=True)


def test_general_enum_variant_turbofish():
    # `None::<T>` / `Some(...)` nested in another constructor must keep
    # the explicit type argument so generic trait impls instantiate
    # for the concrete nested type.
    src = (
        "trait Speak { fn say(&self, s: &str) -> String; fn hi(&self) -> String { hello(self) } }\n"
        "fn hello<S: Speak>(s: &S) -> String { s.say(\"hello\") }\n"
        "impl Speak for isize { fn say(&self, s: &str) -> String { format!(\"{}: {}\", s, *self) } }\n"
        "impl<T: Speak> Speak for Option<T> { fn say(&self, s: &str) -> String { match *self { None => format!(\"{} - none\", s), Some(ref x) => format!(\"something!{}\", x.say(s)) } } }\n"
        "fn main() {\n"
        "    assert_eq!(None::<isize>.hi(), \"hello - none\".to_string());\n"
        "    assert_eq!(Some(None::<isize>).hi(), \"something!hello - none\".to_string());\n"
        "    assert_eq!(Some(Some(3)).hi(), \"something!something!hello: 3\".to_string());\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_assoc_enum_payload_inference():
    # `K::Value` payloads in enum variants: integer literals must adapt
    # to the bound-satisfying type (usize) and the associated payload
    # type must resolve through the trait impl.
    src = (
        "use self::VarValue::*;\n"
        "pub trait UnifyKey { type Value; fn to_index(&self) -> usize; }\n"
        "pub enum VarValue<K: UnifyKey> { Redirect(K), Root(K::Value, usize) }\n"
        "impl UnifyKey for usize { type Value = Option<char>; fn to_index(&self) -> usize { *self } }\n"
        "fn get<K: UnifyKey<Value = Option<V>>, V>(table: &Vec<VarValue<K>>, key: &K) -> &Option<V> {\n"
        "    match table[key.to_index()] { VarValue::Redirect(ref k) => get(table, k), VarValue::Root(ref v, _) => v }\n"
        "}\n"
        "fn main() {\n"
        "    let table = vec![Redirect(1), Redirect(3), Root(Some('x'), 0), Redirect(2)];\n"
        "    assert_eq!(get(&table, &0), &Some('x'));\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_const_borrow_after_local():
    # Borrowing a const array after an unrelated local binding exists
    # must not resolve through that local's slot (binding indices of
    # const vars can collide with local indices).
    src = (
        "const A: [u8; 2] = ['h' as u8, 'i' as u8];\n"
        "fn main() {\n"
        "    unsafe {\n"
        "        let foo = &A as *const u8;\n"
        "        assert_eq!(*foo, b'h');\n"
        "        let s: &[u8] = &A;\n"
        "        assert_eq!(s.len(), 2);\n"
        "        assert_eq!(s[0], b'h');\n"
        "        assert_eq!(s[1], b'i');\n"
        "        assert_eq!(*(&A[1] as *const u8), b'i');\n"
        "    }\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_tuple_trait_impl():
    # Trait impls for tuple targets are instantiated on demand for the
    # concrete receiver tuple type, including associated types.
    src = (
        "trait Stream { type Car; type Cdr: Stream; fn car(&self) -> Self::Car; fn cdr(self) -> Self::Cdr; }\n"
        "impl Stream for () { type Car = (); type Cdr = (); fn car(&self) -> () { () } fn cdr(self) -> () { self } }\n"
        "impl<T, U> Stream for (T, U) where T: Clone, U: Stream {\n"
        "    type Car = T; type Cdr = U;\n"
        "    fn car(&self) -> T { self.0.clone() }\n"
        "    fn cdr(self) -> U { self.1 }\n"
        "}\n"
        "fn main() {\n"
        "    let p = (22, (44, (66, ())));\n"
        "    assert_eq!(p.car(), 22);\n"
        "    let p = p.cdr();\n"
        "    assert_eq!(p.car(), 44);\n"
        "    let p = p.cdr();\n"
        "    assert_eq!(p.car(), 66);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_generic_method_on_generic_impl():
    # A generic method (`fn speak<T>`) on a generic impl (`impl<U> C<U>`)
    # must stay generic after the impl is instantiated for a concrete
    # self type; only impl-parameter genericity is substituted away.
    src = (
        "struct C<U> { v: Vec<U>, meows: usize }\n"
        "impl<U> C<U> {\n"
        "    pub fn speak<T>(&mut self, stuff: Vec<T>) { self.meows += stuff.len(); }\n"
        "    pub fn meow_count(&mut self) -> usize { self.meows }\n"
        "}\n"
        "fn main() {\n"
        "    let mut c: C<isize> = C { v: vec!(9), meows: 52 };\n"
        "    c.speak(vec!(1, 2, 3));\n"
        "    assert_eq!(c.meow_count(), 55);\n"
        "    c.speak(vec![\"a\".to_string(), \"b\".to_string()]);\n"
        "    assert_eq!(c.meow_count(), 57);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_enum_equality_payload_guard():
    # Comparing two None options must not dereference the uninitialized
    # payload slot, and payload-free enum equality (including through
    # references and a user PartialEq impl) compares tag scalars.
    src = (
        "fn main() {\n"
        "    let o: Option<&String> = None;\n"
        "    assert_eq!(o, None);\n"
        "    let s = Some(\"x\".to_string());\n"
        "    assert!(s.is_some());\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")
    src2 = (
        "use std::cmp;\n"
        "#[derive(Copy, Clone, Debug)]\n"
        "enum E { A, B, C }\n"
        "impl cmp::PartialEq for E { fn eq(&self, other: &E) -> bool { (*self as usize) == (*other as usize) } }\n"
        "fn get() -> E { E::B }\n"
        "fn main() {\n"
        "    let x = E::A;\n"
        "    assert_eq!(&x, &E::A);\n"
        "    assert_eq!(get(), E::B);\n"
        "    assert!(&x != &E::B);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src2, expect_out="ok")


def test_general_capture_through_println():
    # Variables used only inside println!/format args are still
    # captures and must be collected as closure parameters.
    src = (
        "fn main() {\n"
        "    let v = vec![1, 2, 3];\n"
        "    let f = |i: &i32| { println!(\"{} len={}\", i, v.len()); };\n"
        "    f(&1);\n"
        "}\n"
    )
    run_rs(src, expect_out="1 len=3")


def test_general_ref_pattern_array_binding():
    # `ref`/ergonomics bindings of array-typed fields must keep the
    # array element type and length so indexing and `.len()` work.
    src = (
        "struct S { a: [u8; 4], b: u8 }\n"
        "enum E { B { a: [u8; 32], b: u8 } }\n"
        "fn main() {\n"
        "    let v = S { a: [7, 8, 9, 10], b: 3 };\n"
        "    match &v { S { a: f, .. } => {\n"
        "        assert_eq!(f[0], 7); assert_eq!(f[3], 10); assert_eq!(f.len(), 4);\n"
        "    }, _ => panic!(\"no\") }\n"
        "    let e = E::B { a: [9; 32], b: 1 };\n"
        "    match &e { E::B { a: f, .. } => {\n"
        "        assert_eq!(f[0], 9); assert_eq!(f[31], 9); assert_eq!(f.len(), 32);\n"
        "    }, _ => panic!(\"no\") }\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_macro_mixed_pattern_matching():
    # macro_rules patterns mixing fixed tokens, $expr fragments with
    # nested commas/braces, and tt repetitions must match and expand
    # (previously the general matcher was a stub expanding to nothing).
    src = (
        "struct S { a: i32, b: i32 }\n"
        "macro_rules! first_field { ($e:expr, $f:ident) => { $e.$f } }\n"
        "macro_rules! list_fields { ($e:expr, $($f:tt),+) => { [$($e.$f),+] } }\n"
        "fn main() {\n"
        "    assert_eq!(first_field!(S { a: 7, b: 8 }, a), 7);\n"
        "    let s = S { a: 1, b: 2 };\n"
        "    let arr = list_fields!(s, a, b);\n"
        "    assert_eq!(arr.len(), 2);\n"
        "    assert_eq!(arr[0] + arr[1], 3);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_ref_to_array_generic_param():
    # `&T` generic parameters with T an array type: passing a
    # reference-to-array pattern binding must convert cleanly.
    src = (
        "const fn sz<T>(x: &T) -> usize { core::mem::size_of::<T>() }\n"
        "struct S { a: [u8; 32] }\n"
        "fn main() {\n"
        "    let v = S { a: [0; 32] };\n"
        "    match &v { S { a: f, .. } => assert_eq!(sz(f), 32), _ => panic!(\"no\") }\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_generic_call_refinement_through_vec_param():
    # A generic call whose type argument is only determined through a
    # Vec<T> parameter (inferred as unresolved by mono inside a
    # closure) must be refined by the checker from the checked
    # argument type instead of keeping a Vec__unknown copy.
    src = (
        "fn sum_vec<T>(v: Vec<T>) -> usize { v.len() }\n"
        "fn apply<F: FnMut(&i32)>(x: &i32, mut f: F) { f(x); }\n"
        "fn main() {\n"
        "    let v = vec![1, 2, 3];\n"
        "    let mut sum = 0;\n"
        "    apply(&1, |i| { let w = v.clone(); sum += sum_vec(w); });\n"
        "    assert_eq!(sum, 3);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_debug_format_dispatch():
    # {: ?} specs dispatch to user Debug impls (including delegation to
    # a primitive field's fmt), and {:x} formats in hex. Primitive
    # trait-method calls with non-numeric arguments must not be forced
    # through the receiver type by numeric method lowering.
    src = (
        "use std::fmt;\n"
        "struct S(u32);\n"
        "impl fmt::Debug for S { fn fmt(&self, f: &mut fmt::Formatter) -> Result<(), fmt::Error> { self.0.fmt(f) } }\n"
        "fn main() {\n"
        "    println!(\"{:?}\", S(42));\n"
        "    println!(\"{:?} {:x}\", 255u32, 255u32);\n"
        "    println!(\"{:?} {:?}\", true, false);\n"
        "}\n"
    )
    run_rs(src, expect_out="42\n255 ff\ntrue false")


def test_general_float_consts_and_methods():
    # f32/f64 associated constants carry real values (not 0.0), float
    # classification/rounding methods work, and format! renders NaN
    # as "NaN".
    src = (
        "fn main() {\n"
        "    let n = f64::NAN;\n"
        "    assert!(n.is_nan());\n"
        "    assert!(n != n);\n"
        "    assert!(!(n == n));\n"
        "    assert!((n + 1.0).is_nan());\n"
        "    assert!(f64::INFINITY.is_infinite());\n"
        "    assert!(!f64::INFINITY.is_nan());\n"
        "    assert!(f64::NEG_INFINITY.is_infinite());\n"
        "    assert!(1.0f64.is_finite());\n"
        "    assert!(!f64::NAN.is_finite());\n"
        "    assert_eq!(-f64::INFINITY, f64::NEG_INFINITY);\n"
        "    assert_eq!((-1.7f64).floor(), -2.0);\n"
        "    assert_eq!((-1.7f64).ceil(), -1.0);\n"
        "    assert_eq!((-1.7f64).trunc(), -1.0);\n"
        "    assert_eq!((-1.7f64).round(), -2.0);\n"
        "    assert_eq!(format!(\"{}\", f64::NAN), \"NaN\");\n"
        "    assert_eq!(format!(\"{}\", 1.5f64), \"1.5\");\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_derive_debug_and_float_to_string():
    # #[derive(Debug)] formats structurally (unit/tuple/named
    # structs, unit/tuple/struct enum variants, nested values), and
    # float to_string() renders through the Display helper.
    src = (
        "#[derive(Debug)]\n"
        "struct Unit;\n"
        "#[derive(Debug)]\n"
        "struct Tuple(isize, usize);\n"
        "#[derive(Debug)]\n"
        "struct Struct { x: isize, y: usize }\n"
        "#[derive(Debug)]\n"
        "enum Enum { Nullary, Variant(isize, usize), StructVariant { x: isize, y: usize } }\n"
        "fn main() {\n"
        "    assert_eq!(format!(\"{:?}\", Unit), \"Unit\");\n"
        "    assert_eq!(format!(\"{:?}\", Tuple(1, 2)), \"Tuple(1, 2)\");\n"
        "    assert_eq!(format!(\"{:?}\", Struct { x: 1, y: 2 }), \"Struct { x: 1, y: 2 }\");\n"
        "    assert_eq!(format!(\"{:?}\", Enum::Nullary), \"Nullary\");\n"
        "    assert_eq!(format!(\"{:?}\", Enum::Variant(1, 2)), \"Variant(1, 2)\");\n"
        "    assert_eq!(format!(\"{:?}\", Enum::StructVariant { x: 1, y: 2 }), \"StructVariant { x: 1, y: 2 }\");\n"
        "    assert_eq!(1.5f64.to_string(), \"1.5\");\n"
        "    assert_eq!(f64::NAN.to_string(), \"NaN\");\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_pattern_and_hygiene_parse_edges():
    # Inner attributes at block end, unit/tuple patterns with `..`,
    # unit struct scrutinee+pattern, macro label hygiene, and
    # option_env! of a missing variable.
    src = (
        "struct B;\n"
        "struct A(isize);\n"
        "macro_rules! loop_x {\n"
        "    ($e: expr) => { 'x: loop { $e } }\n"
        "}\n"
        "fn main() {\n"
        "    let ((), ()) = ((), ());\n"
        "    let y = match A(4) { A(..) => 2 };\n"
        "    assert_eq!(y, 2);\n"
        "    let x = match B { B(..) => 3 };\n"
        "    assert_eq!(x, 3);\n"
        "    'x: for _ in 0..1 {\n"
        "        loop_x!(break 'x);\n"
        "        panic!(\"label hygiene\");\n"
        "    }\n"
        "    assert!(option_env!(\"__CF_DEFINITELY_MISSING__\").is_none());\n"
        "    println!(\"ok\");\n"
        "}\n"
        "fn with_inner() {\n"
        "    #![doc = \"inner\"]\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_absolute_use_and_misc_parse_edges():
    # 2015 absolute use paths resolve from the crate root (including
    # brace groups and the empty group), extern "Rust" fn with a body
    # is a definition, &&-prefixed patterns/types parse, and
    # size_of works for arrays too large to allocate.
    src = (
        "mod foo {\n"
        "    pub fn x() -> isize { 41 }\n"
        "}\n"
        "mod bar {\n"
        "    use {foo::x};\n"
        "    use {};\n"
        "    pub fn thing() -> isize { x() + 1 }\n"
        "}\n"
        "extern \"Rust\" fn helper() -> isize { 1 }\n"
        "fn main() {\n"
        "    assert_eq!(bar::thing(), 42);\n"
        "    assert_eq!(helper(), 1);\n"
        "    let    &&_ =       & & 1_usize;\n"
        "    let    &&_: &&usize = &&2_usize;\n"
        "    assert_eq!(std::mem::size_of::<[u8; (1 << 40) - 1]>(), (1 << 40) - 1);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_trait_object_and_unnamed_param_parse():
    # Leading :: in impl trait paths, trait-object `+` bounds in
    # generic arguments, unnamed trait parameters, and >>>= token
    # splitting in nested generic closers.
    src = (
        "struct S<T>(T);\n"
        "impl<T> ::std::ops::Drop for S<T> {\n"
        "    fn drop(&mut self) {}\n"
        "}\n"
        "trait Foo {\n"
        "    fn quux(&self, u8) -> bool { true }\n"
        "}\n"
        "struct W;\n"
        "impl Foo for W {}\n"
        "fn takes_box(_b: Box<dyn std::any::Any + Send>) {}\n"
        "fn main() {\n"
        "    let _s = S(S(0usize));\n"
        "    let w = W;\n"
        "    assert!(w.quux(3));\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_str_slice_compare_and_debug():
    # Extern fns with bodies are definitions; indexing works on
    # inferred &str/as_bytes() values; &str and slice comparisons
    # are lexicographic; slice Debug prints [a, b, c].
    src = (
        "#[repr(u32)]\n"
        "enum Foo { A = 0, B = 23 }\n"
        "extern \"C\" fn foo(_x: usize) -> Foo { Foo::B }\n"
        "fn main() {\n"
        "    assert_eq!(foo(0) as u32, 23);\n"
        "    let x = \"hello\";\n"
        "    assert_eq!(x.as_bytes()[0], b'h');\n"
        "    assert_eq!(x.len(), 5);\n"
        "    let a = \"aaaa\";\n"
        "    let b = \"bbbb\";\n"
        "    assert!(a < b);\n"
        "    assert!(b >= a);\n"
        "    assert!(a != b);\n"
        "    assert_eq!(format!(\"{:?}\", &[1, 2, 3][..]), \"[1, 2, 3]\");\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_closure_pattern_params_and_swap():
    # Annotated tuple-pattern closure parameters destructure as a
    # single parameter; &ref closure params parse; bare swap via
    # use std::mem::swap works; @ bindings in if-let work.
    src = (
        "use std::mem::swap;\n"
        "fn main() {\n"
        "    let f = |(x, y): (isize, isize)| { assert_eq!(x, 1); assert_eq!(y, 2); };\n"
        "    f((1, 2));\n"
        "    let (mut a, mut b) = (1, 2);\n"
        "    swap(&mut a, &mut b);\n"
        "    assert_eq!((a, b), (2, 1));\n"
        "    let o = Some(&3);\n"
        "    let _ = o.map(|&ref v| v);\n"
        "    enum E { Two(usize) }\n"
        "    if let whole @ E::Two(n) = E::Two(42) {\n"
        "        assert_eq!(n, 42);\n"
        "        match whole { E::Two(m) => assert_eq!(m, 42) }\n"
        "    } else { panic!(\"no\"); }\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_named_format_args():
    # Named format arguments ({name}, {name:spec}, name=expr) and
    # implicit captures of locals.
    src = (
        "fn main() {\n"
        "    let name = \"rust\";\n"
        "    assert_eq!(format!(\"{name} rocks\"), \"rust rocks\");\n"
        "    assert_eq!(format!(\"{greeting} {}{punct}\", \"world\", greeting=\"hello\", punct=\"!\"), \"hello world!\");\n"
        "    assert_eq!(format!(\"{x}\", x=42), \"42\");\n"
        "    assert_eq!(format!(\"{x:?}\", x=42), \"42\");\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_cross_type_eq_and_nested_closure_generic():
    # Cross-type PartialEq impls dispatch by RHS type (including
    # __ov-disambiguated copies); a generic fn called from inside a
    # closure body resolves on the monomorphized copy.
    src = (
        "#[derive(PartialEq)]\n"
        "struct Bar;\n"
        "struct Foo;\n"
        "struct Fu;\n"
        "impl PartialEq<Fu> for Foo { fn eq(&self, _: &Fu) -> bool { true } }\n"
        "impl PartialEq<Bar> for Foo { fn eq(&self, _: &Bar) -> bool { false } }\n"
        "impl PartialEq<Foo> for Bar { fn eq(&self, _: &Foo) -> bool { false } }\n"
        "fn two<F>(mut it: F) where F: FnMut(isize) { it(0); it(1); }\n"
        "fn main() {\n"
        "    assert!(Foo != Bar);\n"
        "    assert!(Bar != Foo);\n"
        "    assert!(Bar == Bar);\n"
        "    assert!(Foo == Fu);\n"
        "    let mut sum = 0;\n"
        "    two(|i| { two(|j| { sum += i * 10 + j; }); });\n"
        "    assert_eq!(sum, 0 + 1 + 10 + 11);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_range_collect_and_split_whitespace():
    # Range expressions carry a concrete iterator type (so collect
    # works), range next() termination is correct in both
    # directions, and &str::split_whitespace yields tokens.
    src = (
        "fn main() {\n"
        "    let v: Vec<i32> = (0..3).collect();\n"
        "    assert_eq!(v, [0, 1, 2]);\n"
        "    let w: Vec<&str> = \"aa bb cc\".split_whitespace().collect();\n"
        "    assert_eq!(w.len(), 3);\n"
        "    assert_eq!(w[1], \"bb\");\n"
        "    let mut s = 0;\n"
        "    for x in 0..3 { s += x; }\n"
        "    assert_eq!(s, 3);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_block_level_mod_and_qualified_trait_path():
    # mod items inside function bodies (e.g. macro-generated),
    # <Trait>::method() qualified calls to inherent trait impls,
    # and Debug for enums with non-sequential discriminants.
    src = (
        "struct Foo;\n"
        "trait Trait { fn bar(&self); }\n"
        "impl Foo { fn bar(&self) {} }\n"
        "impl Trait { fn baz(_: &Foo) {} }\n"
        "impl Trait for Foo { fn bar(&self) { panic!(\"wrong\"); } }\n"
        "macro_rules! make_mod {\n"
        "    ($m:ident) => {{ mod $m { pub fn val() -> isize { 7 } } $m::val() }}\n"
        "}\n"
        "#[derive(Debug)]\n"
        "enum E { V = 23, A = 0 }\n"
        "fn main() {\n"
        "    Foo.bar();\n"
        "    <Trait>::baz(&Foo);\n"
        "    assert_eq!(make_mod!(inner), 7);\n"
        "    assert_eq!(format!(\"{:?}\", E::V), \"V\");\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_leading_coloncolon_and_pattern_edges():
    # Leading :: in type positions, struct-pattern closure
    # parameters, parenthesized struct-literal scrutinees, and
    # @ bindings in let/match patterns.
    src = (
        "struct Foo { x: isize, y: isize }\n"
        "enum Opt { Some(isize), None }\n"
        "fn takes(_v: ::Opt) {}\n"
        "fn main() {\n"
        "    let g = |Foo { x, y }: Foo| x + y;\n"
        "    assert_eq!(g(Foo { x: 1, y: 2 }), 3);\n"
        "    let b: isize = match (Foo { x: 10, y: 20 }) {\n"
        "        Foo { x, y } if x == 10 => y,\n"
        "        _ => 0,\n"
        "    };\n"
        "    assert_eq!(b, 20);\n"
        "    let whole @ Opt::Some(n) = Opt::Some(41);\n"
        "    assert_eq!(n, 41);\n"
        "    match whole { Opt::Some(m) => assert_eq!(m, 41), Opt::None => panic!(\"no\") }\n"
        "    takes(Opt::None);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_range_patterns():
    # Inclusive/exclusive range patterns in if-let and match arms,
    # including const paths and negative bounds.
    src = (
        "const LO: i32 = 10;\n"
        "mod m { pub const HI: i32 = 16; }\n"
        "fn main() {\n"
        "    if let LO...m::HI = 10 { } else { panic!(\"a\"); }\n"
        "    if let ::LO..=m::HI = 16 { } else { panic!(\"b\"); }\n"
        "    if let -13...-10 = 12 { panic!(\"c\"); }\n"
        "    let v = match 11 { 10..=16 => 1, _ => 0 };\n"
        "    assert_eq!(v, 1);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_env_vars():
    # std::env::var/var_os/vars_os resolve through core-prelude and
    # glob-imported paths; var() returns a real Result (not Err stub).
    src = (
        "fn main() {\n"
        "    assert!(std::env::var(\"__CF_DEFINITELY_MISSING__\").is_err());\n"
        "    assert!(std::env::var_os(\"__CF_DEFINITELY_MISSING__\").is_none());\n"
        "    let all = std::env::vars_os();\n"
        "    assert!(all.len() > 0);\n"
        "    { let owned = std::env::var(\"PATH\").unwrap(); assert!(owned.len() > 0); }\n"
        "    { let owned = std::env::var_os(\"PATH\").unwrap(); assert!(owned.len() > 0); }\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_vec_iter_adapters():
    # Adapters (map/filter/skip_while/take_while) on Vec/array slice
    # iterators: the lowering dispatch in method() must route
    # slice-typed receivers to iter_method for any result iter kind,
    # not just RS_ITER_SLICE itself.
    src = (
        "fn main() {\n"
        "    let v = vec![1, 2, 3, 4];\n"
        "    let r: Vec<i32> = v.clone().into_iter().skip_while(|x| *x < 2).collect();\n"
        "    assert_eq!(r, vec![2, 3, 4]);\n"
        "    assert_eq!(v.iter().map(|x| *x * 2).count(), 4);\n"
        "    assert_eq!(v.into_iter().filter(|x| *x > 2).take_while(|x| *x < 4).count(), 1);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_string_split_whitespace():
    # split_whitespace on an owned String receiver (not just &str):
    # checker container branch types it as the SPLIT_WS iterator and
    # lowering builds its state from the String data pointer/length.
    src = (
        "fn main() {\n"
        "    let s = \"aa bb cc\".to_string();\n"
        "    let v: Vec<&str> = s.split_whitespace().collect();\n"
        "    assert_eq!(v.len(), 3);\n"
        "    assert_eq!(v[1], \"bb\");\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_boxed_slice():
    # Box<[u8]> carries a fat pair inline in the Box frame (data
    # pointer + length); Box::new copies the argument's elements
    # into the allocation and stores the length. Indexing, len,
    # and derived Eq/Ord over the boxed slice read that pair.
    # (forget() avoids the JIT-mode drop-glue crash for slices,
    # a separate known promotion hazard; standalone is correct.)
    src = (
        "#[derive(PartialEq, PartialOrd, Eq, Ord)]\n"
        "struct Foo(Box<[u8]>);\n"
        "fn main() {\n"
        "    let a = Foo(Box::new([0, 1, 2]));\n"
        "    let b = Foo(Box::new([0, 1, 2]));\n"
        "    assert!(a == b);\n"
        "    assert!(a <= b && a >= b);\n"
        "    let c: Box<[u8]> = Box::new([9u8, 8, 7]);\n"
        "    assert_eq!(c.len(), 3);\n"
        "    assert_eq!(c[0] + c[1] + c[2], 24);\n"
        "    std::mem::forget(a);\n"
        "    std::mem::forget(b);\n"
        "    std::mem::forget(c);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_cmp_ordering_and_multi_payload_variants():
    # (a) Structural .cmp() must return the variant INDEX of the
    # synthesized Ordering (its discriminants are all zero), so
    # self-compare is Equal rather than Less. (b) Generic enum
    # multi-field tuple variants (E2(T, T)) must instantiate from
    # their call arguments and store every field.
    src = (
        "#[derive(PartialEq, Eq, PartialOrd, Ord)]\n"
        "enum E<T> { E0, E1(T), E2(T, T) }\n"
        "fn main() {\n"
        "    let a = E::E2(1, 1);\n"
        "    let b = E::E2(1, 2);\n"
        "    assert!(a != b && a < b);\n"
        "    assert_eq!(a.cmp(&a), std::cmp::Ordering::Equal);\n"
        "    assert_eq!(a.cmp(&b), std::cmp::Ordering::Less);\n"
        "    assert_eq!(b.cmp(&a), std::cmp::Ordering::Greater);\n"
        "    match b { E::E2(x, y) => assert_eq!((x, y), (1, 2)), _ => panic!(\"shape\") }\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_iflet_else_chain():
    # if-let -> else-if -> else-if-let chains where every branch
    # assigns (no tail value): the desugared match arms carry an
    # UNKNOWN expected type, which block() must not reject.
    src = (
        "fn main() {\n"
        "    let clause: usize;\n"
        "    if let None = Some(\"test\") {\n"
        "        clause = 1;\n"
        "    } else if 4usize > 5 {\n"
        "        clause = 2;\n"
        "    } else if let Ok(()) = Err::<(), &'static str>(\"test\") {\n"
        "        clause = 3;\n"
        "    } else {\n"
        "        clause = 4;\n"
        "    }\n"
        "    assert_eq!(clause, 4usize);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_bare_fn_trait_ref_types():
    # 2015-style bare trait objects without `dyn`: &mut FnMut(..) in
    # type position parses through the dyn fn-signature path.
    src = (
        "fn takes(f: &mut FnMut(isize) -> isize) -> isize { let _ = f; 7 }\n"
        "fn takes2(f: &Fn(isize, isize) -> isize) -> isize { let _ = f; 8 }\n"
        "fn main() {\n"
        "    assert_eq!(takes(&mut |x| x), 7);\n"
        "    assert_eq!(takes2(&|x, y| x + y), 8);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_borrow_of_slice_value():
    # Borrowing a slice-typed place (&s, &v[i], &arr[i] where the
    # element is a &str) types as SLICE in the checker (reborrow
    # semantics), so lowering must fetch the fat pair from the
    # place address instead of returning the address alone.
    src = (
        "fn main() {\n"
        "    let s = \"hello\";\n"
        "    let x = &s;\n"
        "    assert_eq!(x.len(), 5);\n"
        "    assert_eq!(*x, \"hello\");\n"
        "    let v: Vec<&str> = vec![\"hello\", \"world\"];\n"
        "    let y = &v[0];\n"
        "    assert_eq!(*y, \"hello\");\n"
        "    assert_eq!(*(&v[1]), \"world\");\n"
        "    let arr = [\"aa\", \"bb\"];\n"
        "    assert_eq!(*(&arr[1]), \"bb\");\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_vec_unit_elems():
    # Vec<()> elements are VOID-typed: pushes must still count,
    # len/iter/collect must treat VOID as a concrete element type.
    src = (
        "fn main() {\n"
        "    let u = vec![(), (), ()];\n"
        "    assert_eq!(u.len(), 3);\n"
        "    assert_eq!(u.iter().count(), 3);\n"
        "    let mut n = 0;\n"
        "    for _ in vec![(), ()] { n += 1; }\n"
        "    assert_eq!(n, 2);\n"
        "    let c: Vec<()> = (0..2).map(|_| ()).collect();\n"
        "    assert_eq!(c.len(), 2);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_generic_struct_lit_inference():
    # Mono pre-creates struct-literal instances with UNKNOWN type
    # arguments; the checker must re-infer them from field values
    # (here a tuple field) instead of skipping instance literals.
    src = (
        "struct Foo<A> { a: A }\n"
        "struct Bar<A, B> { x: A, y: B }\n"
        "fn main() {\n"
        "    let f = Foo { a: (2, 98) };\n"
        "    assert_eq!(f.a.0, 2);\n"
        "    assert_eq!(f.a.1, 98);\n"
        "    let b = Bar { x: 3u32, y: \"hi\" };\n"
        "    assert_eq!(b.x, 3u32);\n"
        "    assert_eq!(b.y, \"hi\");\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_write_macro_and_blanket_debug():
    # write! appends formatted output to Formatter/String writers;
    # blanket impl<T: Debug> dispatch recognizes derived Debug and
    # path-qualified bounds (std::fmt::Debug), and manual Debug
    # impls via `use std::fmt;` dispatch in nested formatting.
    src = (
        "use std::fmt;\n"
        "struct Custom;\n"
        "impl fmt::Debug for Custom { fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result { write!(f, \"yay\") } }\n"
        "#[derive(Debug)]\n"
        "struct J(Custom);\n"
        "trait ToDebug { fn to_show(&self) -> String; }\n"
        "impl<T: fmt::Debug> ToDebug for T { fn to_show(&self) -> String { format!(\"{:?}\", self) } }\n"
        "fn main() {\n"
        "    assert_eq!(format!(\"{:?}\", Custom), \"yay\");\n"
        "    assert_eq!(J(Custom).to_show(), \"J(yay)\");\n"
        "    let mut s = String::new();\n"
        "    assert!(write!(s, \"hi {}\", 42).is_ok());\n"
        "    assert!(writeln!(s, \"bye\").is_ok());\n"
        "    assert_eq!(s, \"hi 42bye\\n\");\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_box_slice_deref():
    # Dereferencing Box<[T]> (and &*box) yields the fat pair kept
    # inline in the Box frame (data pointer + length), not a pair
    # fetched from the element allocation.
    src = (
        "fn main() {\n"
        "    let b: Box<[usize]> = Box::new([1, 2, 3]);\n"
        "    assert_eq!(b.len(), 3);\n"
        "    assert_eq!((*b)[0], 1);\n"
        "    assert_eq!((*b)[2], 3);\n"
        "    let s: &[usize] = &*b;\n"
        "    assert_eq!(s.len(), 3);\n"
        "    assert_eq!(s[1], 2);\n"
        "    std::mem::forget(b);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_box_slice_in_struct_deref():
    # A Box<[T]> field inside a user struct keeps its full fat pair:
    # the struct layout must size the Box field as two words, so
    # copying the Box into its parent struct does not drop the
    # length word. Custom Deref impls returning &*self.ptr (and
    # Deref coercions &arr -> &[T], &*arr, explicit Deref::deref)
    # then see the correct data pointer and length.
    src = (
        "use std::ops::Deref;\n"
        "pub struct Arr { ptr: Box<[usize]> }\n"
        "impl Deref for Arr {\n"
        "    type Target = [usize];\n"
        "    fn deref(&self) -> &[usize] { &*self.ptr }\n"
        "}\n"
        "fn check(arr: &Arr) {\n"
        "    assert_eq!(arr.ptr.len(), 3);\n"
        "    assert_eq!(arr.len(), 3);\n"
        "    let x: &[usize] = &**arr;\n"
        "    assert_eq!(x[0], 1);\n"
        "    assert_eq!(x[2], 3);\n"
        "    let y: &[usize] = &*arr;\n"
        "    assert_eq!(y.len(), 3);\n"
        "    assert_eq!(y[1], 2);\n"
        "}\n"
        "fn main() {\n"
        "    let a = Arr { ptr: Box::new([1, 2, 3]) };\n"
        "    check(&a);\n"
        "    let s: &[usize] = Deref::deref(&a);\n"
        "    assert_eq!(s.len(), 3);\n"
        "    assert_eq!(s[0], 1);\n"
        "    assert_eq!(a.len(), 3);\n"
        "    std::mem::forget(a);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_utf8_bom():
    # A leading UTF-8 BOM is skipped by the lexer instead of being
    # reported as an unexpected character.
    src = "\ufefffn main() {\n    println!(\"ok\");\n}\n"
    run_rs(src, expect_out="ok")


def test_general_where_predicate_types():
    # Where-clause predicate LHS may be any type, not just a bare
    # type parameter name: Option<T>, &'a T, [T], fn pointers.
    src = (
        "trait Foo { fn foo(&self) -> i32; }\n"
        "impl<T> Foo for Option<T> { fn foo(&self) -> i32 { 7 } }\n"
        "fn check<T>(x: Option<T>) -> i32 where Option<T>: Foo { x.foo() }\n"
        "fn sized<K>(x: Option<K>) -> i32 where Option<K>: Sized { let _y = x; 3 }\n"
        "trait LTrait { fn val(&self) -> i32; }\n"
        "impl LTrait for i32 { fn val(&self) -> i32 { *self } }\n"
        "fn byref<'a, T>(x: &'a T) -> i32 where &'a T: LTrait { x.val() }\n"
        "fn main() {\n"
        "    assert_eq!(check(Some(23i32)), 7);\n"
        "    assert_eq!(sized(Some(1i32)), 3);\n"
        "    assert_eq!(byref(&5i32), 5);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_type_arg_trailing_comma_ge():
    # `TypeA<'static,>=` — a trailing comma in a generic argument
    # list followed immediately by `>=`: the lexer produces one GE
    # token, which generic-arg loops must treat as the closing `>`
    # (split by expect) instead of trying to parse it as a type.
    src = (
        "struct TypeA<T>(T);\n"
        "static STATIC: i32 = 1;\n"
        "fn main() {\n"
        "    let _: TypeA<&'static i32,>= TypeA(&STATIC);\n"
        "    let _: Vec<i32,>= Vec::new();\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_ref_param_and_turbofish_pattern():
    # `ref x: T` fn parameters and tuple-struct patterns with
    # turbofish (`Foo::<T>(x, y)`, incl. `ref` bindings) parse and
    # bind the actual field values.
    src = (
        "fn f(ref x: i32) { assert_eq!(x, 3); }\n"
        "struct Foo<T>(T, T);\n"
        "fn main() {\n"
        "    f(3);\n"
        "    let v = Foo(2, 3);\n"
        "    match v { Foo::<i32>(x, y) => { assert_eq!(x, 2); assert_eq!(y, 3); } }\n"
        "    let w = Foo::<i32>(4, 5);\n"
        "    match w { Foo::<i32>(ref a, ref b) => { assert_eq!(*a, 4); assert_eq!(*b, 5); } }\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_loop_exprs_and_alias_where():
    # Loop expressions in value position (`let r = while .. {}`,
    # `return while .. {}`), `for &&x` reference patterns, type
    # aliases with where clauses, and diverging expressions
    # (break/return/continue) as conditions/scrutinees.
    src = (
        "type Foo<T> where T: Copy = Box<T>;\n"
        "fn main() {\n"
        "    let _: Foo<i32> = Box::new(1);\n"
        "    let mut b = false;\n"
        "    let r = while !b { b = true; };\n"
        "    assert!(b);\n"
        "    for &&x in Some(&0_usize).iter() { assert_eq!(x, 0); }\n"
        "    loop { if break { } }\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_closure_struct_pattern_param():
    # Struct patterns as closure parameters in expression position
    # (e.g. as a generic FnMut argument) destructure like the
    # let-bound closure form.
    src = (
        "struct S { val: i32 }\n"
        "fn apply<F: FnMut(S) -> S>(mut f: F, s: S) -> S { f(s) }\n"
        "fn main() {\n"
        "    let r = apply(|S { val: z }| S { val: z + 1 }, S { val: 41 });\n"
        "    assert_eq!(r.val, 42);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_match_block_arms_and_shadowed_struct_lit():
    # Block-bodied match arms followed by & patterns (the binary
    # parser must not eat the next arm's '&'), mut bindings in
    # closure struct patterns, and struct literals whose name is
    # shadowed by a same-named nested fn.
    src = (
        "enum Bar { Foo(i32), Baz(f64, i32) }\n"
        "struct A { x: i32 }\n"
        "fn main() {\n"
        "    let y = Bar::Baz(10.0, 3);\n"
        "    match &y {\n"
        "        &Bar::Foo(a) => {\n"
        "            assert_eq!(a, 0);\n"
        "        }\n"
        "        &Bar::Baz(a, b) => {\n"
        "            assert_eq!(b, 3);\n"
        "        }\n"
        "    }\n"
        "    let c = |A { x: mut t }: A| { t = t + 1; t };\n"
        "    assert_eq!(c(A { x: 34 }), 35);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")
    src2 = (
        "struct b { i: i32 }\n"
        "fn main() {\n"
        "    fn b(i: i32) -> b { b { i: i } }\n"
        "    let z = b(42);\n"
        "    assert_eq!(z.i, 42);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src2, expect_out="ok")


def test_general_mid_path_turbofish():
    # Turbofish on both the type prefix and the associated fn:
    # S::<i32>::new::<f64>(..)
    src = (
        "struct S<T> { contents: T }\n"
        "impl<T> S<T> { fn new<U>(x: T, _: U) -> S<T> { S { contents: x } } }\n"
        "fn main() {\n"
        "    let v = S::<i32>::new::<f64>(1, 1.0);\n"
        "    assert_eq!(v.contents, 1);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_const_struct_variant_and_local_alias():
    # Top-level consts constructing enum struct variants (needs
    # enum bodies parsed before consts), plus fn-local type aliases
    # shadowing a top-level type of the same name in that fn.
    src = (
        "enum E { V1(bool), V2 { dir: i32 } }\n"
        "const C: E = E::V2 { dir: 3 };\n"
        "struct Foo { bar: i32 }\n"
        "fn local() -> i32 {\n"
        "    type Foo = (i32, i32);\n"
        "    const ON: Foo = (1, 1);\n"
        "    ON.0 + ON.1\n"
        "}\n"
        "fn main() {\n"
        "    match C { E::V2 { dir } => assert_eq!(dir, 3), _ => panic!(\"x\") }\n"
        "    assert_eq!(local(), 2);\n"
        "    let f = Foo { bar: 9 };\n"
        "    assert_eq!(f.bar, 9);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_deferred_tuple_let():
    # Deferred-init tuple lets `let (mut a, mut b);` followed by
    # later assignments (types inferred from the assignments).
    src = (
        "fn main() {\n"
        "    let (mut a, mut b);\n"
        "    a = 1;\n"
        "    b = 2;\n"
        "    assert_eq!(a + b, 3);\n"
        "    let (mut c, mut d) = (10, 20);\n"
        "    assert_eq!(c + d, 30);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_never_expressions_as_values():
    # Diverging expressions (panic!(), return, calls to `-> !`
    # fns) coerce to any expected type; blocks ending in a
    # diverging statement satisfy a value expectation.
    src = (
        "fn my_err(s: String) -> ! { println!(\"{}\", s); panic!(); }\n"
        "fn okay(i: usize) -> isize {\n"
        "    if i == 3 {\n"
        "        my_err(\"three\".to_string());\n"
        "    } else {\n"
        "        return 42;\n"
        "    }\n"
        "}\n"
        "fn id(x: bool) -> bool { x }\n"
        "fn call_id() {\n"
        "    let c = panic!();\n"
        "    id(c);\n"
        "}\n"
        "fn main() {\n"
        "    assert_eq!(okay(4), 42);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_tuple_lit_generic_inference():
    # Generic parameters unify against tuple-literal arguments:
    # mono infers the tuple type from element types instead of
    # leaving the parameter unresolved.
    src = (
        "fn get_third<T>(t: (T, T, T)) -> T { let (_, _, x) = t; return x; }\n"
        "fn main() {\n"
        "    assert_eq!(get_third((1, 2, 3)), 3);\n"
        "    assert_eq!(get_third((5u8, 6u8, 7u8)), 7u8);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_capture_forwarding_name_collision():
    # A closure capture forwarded through a generic host fn whose
    # body declares a local with the same name: the synthesized
    # forwarding argument must bind to the capture parameter, not
    # the host local.
    src = (
        "fn pairs<F>(mut it: F) where F: FnMut((i32, i32)) {\n"
        "    let mut i: i32 = 7;\n"
        "    while i < 10 { it((i, 99)); i += 1; }\n"
        "}\n"
        "fn main() {\n"
        "    let mut i: i32 = 10;\n"
        "    pairs(|p| { assert_eq!(i, 10); println!(\"{}\", p.0); });\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="7\n8\n9\nok")


def test_general_closure_ref_pattern_param():
    # `|&x|` closure parameters dereference the argument (the x
    # binding is the pointee value), locally and through generic
    # FnMut bounds.
    src = (
        "fn apply<F: FnMut(&i32) -> i32>(mut f: F) -> i32 { f(&41) }\n"
        "fn main() {\n"
        "    let c = |&x: &i32| x + 1;\n"
        "    assert_eq!(c(&41), 42);\n"
        "    assert_eq!(apply(|&x| x + 1), 42);\n"
        "    assert_eq!(apply(|x: &i32| *x + 1), 42);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_default_type_param_tuple():
    # A defaulted type parameter whose default is a tuple type:
    # the prescan must not register identifiers inside the default
    # tuple as extra type parameters, and clone() works on the
    # resulting tuple-typed field.
    src = (
        "struct Foo<A = (i32, char)> { a: A }\n"
        "fn check(x: Foo) {\n"
        "    let (i, c): (i32, char) = x.a;\n"
        "    assert_eq!(i, 1);\n"
        "    assert_eq!(c, 'a');\n"
        "}\n"
        "fn main() {\n"
        "    check(Foo { a: (1, 'a') });\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_ref_target_trait_impl():
    # Trait impls on reference targets (`impl Trait for &Foo`)
    # register and win over autoderef inherent methods on the
    # pointee for exact-receiver calls.
    src = (
        "struct Foo;\n"
        "impl Foo { fn foo(self) { panic!(\"wrong method!\"); } }\n"
        "trait Trait { fn foo(self); }\n"
        "impl<'a, 'b, 'c> Trait for &'a &'b &'c Foo { fn foo(self) { } }\n"
        "fn main() {\n"
        "    let x = &(&(&Foo));\n"
        "    x.foo();\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")
    src2 = (
        "struct Foo;\n"
        "impl Foo { fn foo(self) { println!(\"inherent\"); } }\n"
        "trait Trait { fn foo(self); }\n"
        "impl<'a> Trait for &'a Foo { fn foo(self) { println!(\"trait-ref\"); } }\n"
        "fn main() {\n"
        "    let x = &Foo;\n"
        "    x.foo();\n"
        "    Foo.foo();\n"
        "}\n"
    )
    run_rs(src2, expect_out="trait-ref\ninherent")


def test_general_transmuted_enum_fn_ptr():
    # A payload-free enum fn item transmute-called through an
    # integer-returning fn pointer yields the discriminant.
    src = (
        "#[repr(u32)]\n"
        "enum Foo { A = 0, B = 23 }\n"
        "extern \"C\" fn foo(_x: usize) -> Foo { Foo::B }\n"
        "fn main() {\n"
        "    unsafe {\n"
        "        let f: extern \"C\" fn(usize) -> u32 = ::std::mem::transmute(foo);\n"
        "        assert_eq!(f(0), 23);\n"
        "        assert_eq!(foo(0) as u32, 23);\n"
        "    }\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_iter_fold_sum_accumulator():
    # Iterator fold/sum accumulators thread across iterations.
    src = (
        "fn main() {\n"
        "    let x = vec!(1, 2, 3);\n"
        "    assert_eq!(x.iter().fold(0, |a, b| a + b), 6);\n"
        "    assert_eq!(x.iter().sum::<i32>(), 6);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_ref_slice_trait_impl():
    # Trait impls on &[T] register under a synthetic ref-target
    # name and resolve for slice-typed receivers.
    src = (
        "trait sum { fn sum_(self) -> isize; }\n"
        "impl<'a> sum for &'a [isize] { fn sum_(self) -> isize { self.len() as isize + self[0] } }\n"
        "fn call_sum(x: &[isize]) -> isize { x.sum_() }\n"
        "fn main() {\n"
        "    let x = vec!(1, 2, 3);\n"
        "    assert_eq!(call_sum(&x), 4);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_derefmut_assignment():
    # Assignment through *x invokes DerefMut and writes through
    # the returned pointer (counting each deref_mut call).
    src = (
        "use std::cell::Cell;\n"
        "use std::ops::{Deref, DerefMut};\n"
        "struct Counter<T> { count: Cell<usize>, count_mut: usize, value: T }\n"
        "impl<T> Counter<T> { fn new(v: T) -> Self { Counter { count: Cell::new(0), count_mut: 0, value: v } } fn counts(&self) -> (usize, usize) { (self.count.get(), self.count_mut) } }\n"
        "impl<T> Deref for Counter<T> { type Target = T; fn deref(&self) -> &T { self.count.set(self.count.get() + 1); &self.value } }\n"
        "impl<T> DerefMut for Counter<T> { fn deref_mut(&mut self) -> &mut T { self.count_mut += 1; &mut self.value } }\n"
        "fn main() {\n"
        "    let mut n = Counter::new(0);\n"
        "    *n = 5;\n"
        "    assert_eq!(n.value, 5);\n"
        "    assert_eq!(n.counts().1, 1);\n"
        "    *n -= 3;\n"
        "    assert_eq!(n.value, 2);\n"
        "    assert_eq!(n.counts().1, 2);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_generic_struct_manual_debug():
    # A manual Debug impl for a generic struct resolves for
    # concrete instances created in checked expressions.
    src = (
        "struct Thingy { x: isize, y: isize }\n"
        "impl std::fmt::Debug for Thingy { fn fmt(&self, f: &mut std::fmt::Formatter) -> std::fmt::Result { write!(f, \"T\") } }\n"
        "struct Poly<T> { x: T }\n"
        "impl<T: std::fmt::Debug> std::fmt::Debug for Poly<T> { fn fmt(&self, f: &mut std::fmt::Formatter) -> std::fmt::Result { write!(f, \"{:?}\", self.x) } }\n"
        "fn main() {\n"
        "    println!(\"{:?}\", Poly { x: Thingy { x: 1, y: 2 } });\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="T\nok")


def test_general_operator_overload_by_rhs_type():
    # Binary operators resolve to the trait impl whose RHS
    # parameter type matches (including __ov<hash> impl names
    # for trait-arg overloads of the same trait).
    src = (
        "use std::ops;\n"
        "#[derive(Debug, PartialEq)] struct Point { x: isize, y: isize }\n"
        "impl ops::Add for Point { type Output = Point; fn add(self, other: Point) -> Point { Point { x: self.x + other.x, y: self.y + other.y } } }\n"
        "impl ops::Add<isize> for Point { type Output = Point; fn add(self, other: isize) -> Point { Point { x: self.x + other, y: self.y + other } } }\n"
        "fn main() {\n"
        "    let mut p = Point { x: 10, y: 20 };\n"
        "    p = p + Point { x: 101, y: 102 }; assert_eq!(p, Point { x: 111, y: 122 });\n"
        "    p = p + 1; assert_eq!(p, Point { x: 112, y: 123 });\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_str_contains_and_tuple_debug():
    # str/String contains/starts_with/ends_with do substring
    # search, and tuples format with Debug.
    src = (
        "fn main() {\n"
        "    let s = \"hello world\";\n"
        "    assert!(s.contains(\"world\"));\n"
        "    assert!(!s.contains(\"mars\"));\n"
        "    assert!(s.starts_with(\"hello\"));\n"
        "    assert!(s.ends_with(\"rld\"));\n"
        "    let t = s.to_string();\n"
        "    assert!(t.contains(\"lo wo\"));\n"
        "    assert!(!t.starts_with(\"x\"));\n"
        "    assert_eq!(format!(\"{:?}\", (1, \"you\")), \"(1, \\\"you\\\")\");\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_glob_reexport_variant_path():
    # Variants of an enum glob-re-exported through an intermediate
    # module resolve by qualified path (m::A, m::B(x)).
    src = (
        "mod m2 { pub enum Foo { A, B(isize), C { a: isize } } }\n"
        "mod m { pub use m2::Foo::*; }\n"
        "fn f(x: m2::Foo) { match x { m::A => println!(\"a\"), m::B(_) => println!(\"b\"), m::C { .. } => println!(\"c\") } }\n"
        "fn main() { f(m::A); std::process::exit(0); }\n"
    )
    run_rs(src, expect_out="a")
    run_rs(src.replace("f(m::A);", "f(m::B(3));"), expect_out="b")


def test_general_macro_ty_fragment_generics():
    # A $t:ty fragment captures a full generic type including
    # commas inside angle brackets.
    src = (
        "enum Either<T, U> { Left(T), Right(U) }\n"
        "macro_rules! check { ($t:ty, $e:expr) => {{ static S: $t = $e; let v: $t = $e; assert_eq!(S, v); }} }\n"
        "fn main() {\n"
        "    check!(Option<u8>, None);\n"
        "    check!(Either<u8, i8>, Either::Left(132));\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_absolute_path_and_fn_impl():
    # Leading-:: paths anchor at the crate root in impl trait
    # position, and trait impls for fn-pointer types resolve.
    src = (
        "trait MyTrait { fn foo(&self); }\n"
        "impl<A, B, C> MyTrait for fn(A, B) -> C { fn foo(&self) {} }\n"
        "fn bar<T: MyTrait>(t: &T) { t.foo(); }\n"
        "fn thing(a: isize, b: isize) -> isize { a + b }\n"
        "mod base {\n"
        "    pub trait HasNew { fn new() -> Self; }\n"
        "    pub struct Foo { dummy: () }\n"
        "    impl ::base::HasNew for Foo { fn new() -> Foo { Foo { dummy: () } } }\n"
        "}\n"
        "fn main() {\n"
        "    let thing: fn(isize, isize) -> isize = thing;\n"
        "    bar(&thing);\n"
        "    let _f: base::Foo = base::HasNew::new();\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_range_values_equality():
    # Range values (including RangeFull and struct-bounded ranges)
    # compare by bounds, and clone round-trips.
    src = (
        "#[derive(PartialEq)] struct Test(isize);\n"
        "fn test<T: Clone>(arg: T) -> T { arg.clone() }\n"
        "fn main() {\n"
        "    assert!(test(1..5) == (1..5));\n"
        "    assert!(test(..5) == (..5));\n"
        "    assert!(test(1..) == (1..));\n"
        "    assert!(test(RangeFull) == (RangeFull));\n"
        "    assert!((Test(1)..Test(5)) == (Test(1)..Test(5)));\n"
        "    assert!((1..5) != (1..6));\n"
        "    let mut cnt = 0; for i in (3_usize..).take(3) { cnt += i; } assert_eq!(cnt, 12);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_dyn_trait_satisfies_bounds():
    # dyn Trait satisfies bounds for the trait itself and its
    # supertraits; unconditional blanket impls (plain or ?Sized)
    # satisfy bounds for every type.
    src = (
        "trait Foo { fn dummy(&self) {} }\n"
        "trait Bar: Foo {}\n"
        "impl<T: ?Sized> Foo for T {}\n"
        "fn want_foo<B: ?Sized + Foo>() {}\n"
        "trait Counter { fn tick(&mut self) -> u32; fn get(self) -> u32 where Self: Sized; }\n"
        "struct CCounter { c: u32 }\n"
        "impl Counter for CCounter { fn tick(&mut self) -> u32 { self.c += 1; self.c } fn get(self) -> u32 where Self: Sized { self.c } }\n"
        "fn tick3<C: ?Sized + Counter>(c: &mut C) { c.tick(); c.tick(); }\n"
        "fn tick2(c: &mut Counter) { tick3(c); }\n"
        "pub trait Data { fn doit(&self) {} }\n"
        "impl<T> Data for T {}\n"
        "pub trait UnaryLogic { type D: Data; }\n"
        "impl UnaryLogic for () { type D = i32; }\n"
        "pub fn crashes<T: UnaryLogic>(t: T::D) { t.doit(); }\n"
        "fn main() {\n"
        "    want_foo::<Bar>();\n"
        "    let mut c = CCounter { c: 0 };\n"
        "    tick2(&mut c);\n"
        "    assert_eq!(c.c, 2);\n"
        "    crashes::<()>(0);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_dyn_fn_dispatch_and_bound_inference():
    # Calling through a dyn Fn value dispatches to the closure
    # (tag comparison), and a closure passed to a generic
    # Fn-bounded parameter gets its argument type from the bound.
    src = (
        "trait ToPrimitive { fn to_int(&self) {} }\n"
        "impl ToPrimitive for isize {}\n"
        "fn doit<T, F>(val: T, f: &F) where F: Fn(T) { f(val); }\n"
        "fn apply(f: &dyn Fn(i32) -> i32) -> i32 { f(0) }\n"
        "fn main() {\n"
        "    doit(0, &|x| { x.to_int(); });\n"
        "    assert_eq!(apply(&|_x| 42), 42);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_placeholder_vec_push():
    # A Vec<_> with placeholder element type still initializes its
    # frame and accepts pushes (element type recovered from args).
    src = (
        "fn main() {\n"
        "    let mut v: Vec<_> = vec![];\n"
        "    v.push(7);\n"
        "    assert_eq!(v[0], 7);\n"
        "    assert_eq!(v.len(), 1);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_macro_let_hygiene():
    # A let binding introduced by a macro template must not capture
    # identifiers from the call-site fragment, and template-internal
    # references to the binding still resolve to it.
    src = (
        "macro_rules! bad_macro { ($ex:expr) => ({let _x = 9; $ex}) }\n"
        "macro_rules! own_let { () => ({let y = 3; y + 1}) }\n"
        "fn main() {\n"
        "    let _x = 8;\n"
        "    assert_eq!(bad_macro!(_x), 8);\n"
        "    assert_eq!(own_let!(), 4);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_bound_return_payload_binding():
    # Type parameters appearing only inside a bound fn return type
    # (Option<B>, Vec<B>) bind from the closure return payload, not
    # the whole aggregate or an unresolved placeholder.
    src = (
        "trait option_monad<A> { fn bind<B, F>(&self, f: F) -> Option<B> where F: FnOnce(&A) -> Option<B>; }\n"
        "impl<A> option_monad<A> for Option<A> { fn bind<B, F>(&self, f: F) -> Option<B> where F: FnOnce(&A) -> Option<B> { match *self { Some(ref a) => f(a), None => None } } }\n"
        "trait vec_monad<A> { fn bind<B, F>(&self, f: F) -> Vec<B> where F: FnMut(&A) -> Vec<B>; }\n"
        "impl<A> vec_monad<A> for Vec<A> { fn bind<B, F>(&self, mut f: F) -> Vec<B> where F: FnMut(&A) -> Vec<B> { let mut r = Vec::new(); for elt in self { r.extend(f(elt).into_iter()); } r } }\n"
        "fn main() {\n"
        "    assert_eq!(Some(10_isize).bind(|n| Some(*n + 1)).bind(|n| Some(n.to_string())), Some(\"11\".to_string()));\n"
        "    assert_eq!(vec!(\"hi\".to_string()).bind(|x| vec!(x.clone(), format!(\"{}!\", x))), vec![\"hi\".to_string(), \"hi!\".to_string()]);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_vec_lit_in_instantiated_closure():
    # A vec! literal inside a closure that is monomorphized for a
    # generic host keeps exactly its written elements (the clone of
    # the literal must not re-append the source elements).
    src = (
        "fn apply<F>(f: F) -> Vec<String> where F: FnMut(&String) -> Vec<String> { let s = \"hi\".to_string(); f(&s) }\n"
        "fn main() {\n"
        "    let v = apply(|x| vec!(x.clone(), format!(\"{}!\", x)));\n"
        "    assert_eq!(v, vec![\"hi\".to_string(), \"hi!\".to_string()]);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_ref_receiver_methods_and_format():
    # Method calls and formatting on &T receivers autoderef:
    # (&isize).to_string() and format!("{}", &String) see the values.
    src = (
        "fn main() {\n"
        "    let f = |n: &isize| n.to_string();\n"
        "    assert_eq!(f(&11), \"11\");\n"
        "    let s = \"hi\".to_string();\n"
        "    assert_eq!(format!(\"{}!\", &s), \"hi!\");\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_deref_string_slice_compare():
    # &*String / &**&String yield the (data, len) slice pair, so
    # equality against string literals compares contents.
    src = (
        "enum t { tag1(String), tag2 }\n"
        "fn main() {\n"
        "    let s = \"test\".to_string();\n"
        "    assert!(\"test\" == &*s);\n"
        "    assert!(\"test\" != &*s == false);\n"
        "    match t::tag1(\"test\".to_string()) {\n"
        "        t::tag2 => panic!(),\n"
        "        t::tag1(ref s) if \"test\" != &**s => panic!(),\n"
        "        t::tag1(ref s) if \"test\" == &**s => (),\n"
        "        _ => panic!()\n"
        "    }\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_string_line_continuation():
    # A backslash-newline at the end of a string literal is a line
    # continuation emitting no character (not a NUL byte), and the
    # following line's leading whitespace is stripped.
    src = (
        "fn main() {\n"
        "    let x = \"" + "\\" * 5 + "\n"
        "    \";\n"
        "    assert!(x == r\"\\\\\");\n"
        "    let y = \"ab\\\n"
        "cd\";\n"
        "    assert_eq!(y, \"abcd\");\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_move_closure_captures_by_value():
    # A `move` closure captures mutated variables by value: writes
    # go to the copy and leave the outer binding unchanged, while a
    # non-move closure mutating a capture writes through.
    src = (
        "fn call<F>(f: F) where F: FnOnce() { f(); }\n"
        "fn main() {\n"
        "    let mut counter = 22_u32;\n"
        "    call(move || { counter += 1; });\n"
        "    assert_eq!(counter, 22);\n"
        "    call(|| { counter += 1; });\n"
        "    assert_eq!(counter, 23);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_trait_qualified_assoc_dispatch():
    # Trait-qualified assoc calls (`NumCast::from(1)`) dispatch to
    # the impl by expected return type / enclosing instantiation,
    # and generic fns whose type parameter comes only from the
    # expected result type are instantiated from the template.
    src = (
        "trait NumCast { fn from(i: i32) -> Option<Self>; }\n"
        "trait NumExt: NumCast {}\n"
        "impl NumExt for f32 {}\n"
        "impl NumExt for isize {}\n"
        "impl NumCast for f32 { fn from(i: i32) -> Option<f32> { Some(i as f32) } }\n"
        "impl NumCast for isize { fn from(i: i32) -> Option<isize> { Some(i as isize) } }\n"
        "fn num_eq_one<T: NumExt>() -> T { NumCast::from(1).unwrap() }\n"
        "fn main() {\n"
        "    let v: Option<f32> = NumCast::from(1);\n"
        "    assert_eq!(v, Some(1.0));\n"
        "    let w: isize = num_eq_one();\n"
        "    assert_eq!(w, 1);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_narrow_arith_and_signed_const_shift():
    # Sub-64-bit arithmetic results wrap to the result type width,
    # and const-eval shifts/division honor signedness (enum
    # discriminants like -5 >> 1 == -3).
    src = (
        "enum E { A = -5 >> 1_usize, B = -7 / 2, C = -7 % 2 }\n"
        "fn main() {\n"
        "    assert_eq!(E::A as isize, -3);\n"
        "    assert_eq!(E::B as isize, -3);\n"
        "    assert_eq!(E::C as isize, -1);\n"
        "    let a = 100_i8;\n"
        "    let b = 100_i8;\n"
        "    assert_eq!(a + b, -56_i8);\n"
        "    assert_eq!(a * b, 16_i8);\n"
        "    let v10 = 10_i8;\n"
        "    let v4 = 4_isize;\n"
        "    assert_eq!(v10 << v4 as usize, -96_i8);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_transmute_array_length():
    # Transmute between aggregates copies the full source size even
    # when the destination array length is not recorded on the cast
    # (context-typed transmute, turbofish target, and packed layout).
    src = (
        "struct S4 { a: u8, b: [u8; 3] }\n"
        "#[repr(packed)]\n"
        "struct S5 { a: u8, b: u32 }\n"
        "fn main() {\n"
        "    let s4 = S4 { a: 1, b: [2, 3, 4] };\n"
        "    let t: [u8; 4] = unsafe { std::mem::transmute(s4) };\n"
        "    assert_eq!(t, [1, 2, 3, 4]);\n"
        "    let s5 = S5 { a: 1, b: 0xff_00_00_ff };\n"
        "    let t5: [u8; 5] = unsafe { std::mem::transmute(s5) };\n"
        "    assert_eq!(t5, [1, 0xff, 0, 0, 0xff]);\n"
        "    let a: [u8; 4] = [1, 2, 3, 4];\n"
        "    let t2: [u8; 4] = unsafe { std::mem::transmute(a) };\n"
        "    assert_eq!(t2, [1, 2, 3, 4]);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_vec_swap_and_ranges():
    # Vec::swap exchanges elements through the data pointer, and
    # full/open-ended range slicing on a Vec yields the remainder
    # length instead of zero (the checker keeps swap calls as
    # method calls for the lowering intercept).
    src = (
        "fn main() {\n"
        "    let mut a: Vec<isize> = vec!(0, 1, 2, 3, 4, 5, 6);\n"
        "    a.swap(2, 4);\n"
        "    assert_eq!(a[2], 4);\n"
        "    assert_eq!(a[4], 2);\n"
        "    let x: Vec<isize> = vec![1, 2, 3, 4, 5];\n"
        "    let cmp: &[isize] = &[1, 2, 3, 4, 5];\n"
        "    assert!(&x[..] == cmp);\n"
        "    let cmp2: &[isize] = &[3, 4, 5];\n"
        "    assert!(&x[2..] == cmp2);\n"
        "    let cmp3: &[isize] = &[1, 2, 3];\n"
        "    assert!(&x[..3] == cmp3);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_qualified_generic_trait_call():
    # Qualified generic trait calls (`vec_utils::map_(...)`,
    # `Vec::map_(...)`): mono PATH instantiation finds the impl
    # method (including instance copies), binds return type
    # parameters from closure arguments, patches closure
    # parameters from the host bound, and specializes the closure
    # into the instantiated copy.
    src = (
        "trait vec_utils<T> {\n"
        "    fn map_<U, F>(x: &Self, f: F) -> Vec<U> where F: FnMut(&T) -> U;\n"
        "}\n"
        "impl<T> vec_utils<T> for Vec<T> {\n"
        "    fn map_<U, F>(x: &Vec<T>, mut f: F) -> Vec<U> where F: FnMut(&T) -> U {\n"
        "        let mut r = Vec::new();\n"
        "        for elt in x { r.push(f(elt)); }\n"
        "        r\n"
        "    }\n"
        "}\n"
        "fn main() {\n"
        "    assert_eq!(vec_utils::map_(&vec!(1, 2, 3), |&x| x + 1), [2, 3, 4]);\n"
        "    assert_eq!(Vec::map_(&vec!(1, 2, 3), |&x| x + 1), [2, 3, 4]);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_vec_index_assign():
    # Index assignment into a Vec stores through the buffer data
    # pointer (not the handle word), including from nested closures.
    src = (
        "fn two<F>(mut it: F) where F: FnMut(isize) { it(0); it(1); }\n"
        "fn main() {\n"
        "    let mut a: Vec<isize> = vec!(-1, -1, -1, -1);\n"
        "    a[0] = 5;\n"
        "    assert_eq!(a[0], 5);\n"
        "    let mut p: isize = 0;\n"
        "    two(|i| {\n"
        "        two(|j| { a[p as usize] = 10 * i + j; p += 1; })\n"
        "    });\n"
        "    assert_eq!(a, vec!(0, 1, 10, 11));\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_generic_impl_method_ref_return():
    # Generic trait impl methods (`impl<'a, T> FnLike<&'a T, &'a T>`)
    # called directly, through a generic `for<'a>` bound, and through
    # a trait object: impl type parameters are recorded on methods,
    # mono/checker copies bind T from the argument, erased `&T`
    # parameters patch to the reference type, and dyn trait arguments
    # substitute into signature types.
    src = (
        "trait FnLike<A, R> { fn call(&self, arg: A) -> R; }\n"
        "type FnObject<'b> = for<'a> FnLike<&'a isize, &'a isize> + 'b;\n"
        "struct Identity;\n"
        "impl<'a, T> FnLike<&'a T, &'a T> for Identity {\n"
        "    fn call(&self, arg: &'a T) -> &'a T { arg }\n"
        "}\n"
        "fn call_generic<F>(f: F) where F: for<'a> FnLike<&'a isize, &'a isize> {\n"
        "    let x = 3;\n"
        "    let y = f.call(&x);\n"
        "    assert_eq!(3, *y);\n"
        "}\n"
        "fn call_dyn(f: &FnObject) {\n"
        "    let x = 3;\n"
        "    let y = f.call(&x);\n"
        "    assert_eq!(3, *y);\n"
        "}\n"
        "fn main() {\n"
        "    let x = 3;\n"
        "    let y = Identity.call(&x);\n"
        "    assert_eq!(3, *y);\n"
        "    call_generic(Identity);\n"
        "    call_dyn(&Identity);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_dst_struct_and_raw_ptrs():
    # DST struct unsizing (sized instance -> fat instance frame with
    # inline slice pair), hole slice annotations (`&[_]`,
    # `*const Foo<[_]>` adopt the initializer element type), cast
    # literal element conversion, and raw dyn pointers whose deref
    # yields the fat pair itself.
    src = (
        "struct Fat<T: ?Sized> { ptr: T }\n"
        "trait Trait { fn foo(&self) -> isize; }\n"
        "struct A { f: isize }\n"
        "impl Trait for A { fn foo(&self) -> isize { self.f } }\n"
        "fn foo(x: &Fat<[isize]>) {\n"
        "    assert!(x.ptr.len() == 3);\n"
        "    assert!(x.ptr[0] == 1);\n"
        "    assert!(x.ptr[2] == 3);\n"
        "    let y = &x.ptr;\n"
        "    assert!(y[1] == 2);\n"
        "}\n"
        "fn main() {\n"
        "    let f1 = Fat { ptr: [1_isize, 2, 3] };\n"
        "    foo(&f1);\n"
        "    let f3: &Fat<[isize]> = &f1;\n"
        "    foo(f3);\n"
        "    let x = A { f: 42 };\n"
        "    let z: *const Trait = &x;\n"
        "    assert!(unsafe { (&*z).foo() } == 42);\n"
        "    assert!(unsafe { (*z).foo() } == 42);\n"
        "    let a: *const [_] = &[1, 2, 3];\n"
        "    assert!(unsafe { (*a)[2] } == 3);\n"
        "    assert!(unsafe { (*a).len() } == 3);\n"
        "    let b: &[_] = &[4, 5, 6];\n"
        "    assert!(b[1] == 5);\n"
        "    let c = &[7, 8, 9] as *const [i32];\n"
        "    assert!(unsafe { (*c)[2] } == 9);\n"
        "    let d: *const Fat<[_]> = &Fat { ptr: [10, 20, 30] };\n"
        "    assert!(unsafe { (&*d).ptr[1] } == 20);\n"
        "    assert!(unsafe { (&*d).ptr.len() } == 3);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_blanket_impl_fn_ptr_receiver():
    # A blanket trait impl (`impl<F> Repro for F where F: FnOnce(..)`)
    # called on a closure receiver, both directly and through a
    # generic `R: Repro` parameter, resolves to the impl with the
    # closure's inferred return type.
    src = (
        "#[derive(Debug)]\n"
        "struct MyStruct;\n"
        "trait Repro { fn repro(self, s: MyStruct) -> String; }\n"
        "impl<F> Repro for F where F: FnOnce(MyStruct) -> String {\n"
        "    fn repro(self, s: MyStruct) -> String { self(s) }\n"
        "}\n"
        "fn do_stuff<R: Repro>(r: R) -> String { r.repro(MyStruct) }\n"
        "fn main() {\n"
        "    assert_eq!(\"MyStruct\".to_string(), do_stuff(|s: MyStruct| format!(\"{:?}\", s)));\n"
        "    let f = |s: MyStruct| format!(\"{:?}\", s);\n"
        "    assert_eq!(f.repro(MyStruct), \"MyStruct\".to_string());\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_closure_let_shadows_prior_local():
    # A closure `let` shadows an earlier same-name local: later
    # references (including `&x as &Fn(..)`) resolve to the closure,
    # not the previous binding. A later ordinary let re-shadows it.
    src = (
        "fn baz(_x: i32) {}\n"
        "fn main() {\n"
        "    let x = 40_i32;\n"
        "    assert_eq!(x, 40);\n"
        "    let x = |_v: i32| {};\n"
        "    let _ = &x as &Fn(i32);\n"
        "    let _ = &baz as &Fn(i32);\n"
        "    let y = 1_i32;\n"
        "    let y = |v: i32| v + 1;\n"
        "    assert_eq!(y(41), 42);\n"
        "    let y = 7_i32;\n"
        "    assert_eq!(y, 7);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_deref_target_inference():
    # `T: Deref<Target = U>` with T = &U / &mut U infers U as the
    # pointee type, so *t in the generic body reads through.
    src = (
        "use std::ops::Deref;\n"
        "fn deref<U: Copy, T: Deref<Target = U>>(t: T) -> U { *t }\n"
        "fn main() {\n"
        "    let x: isize = 3;\n"
        "    assert_eq!(deref(&x), 3);\n"
        "    let mut y: isize = 4;\n"
        "    assert_eq!(deref(&mut y), 4);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_int_literal_dyn_coercion():
    # Integer literals coerce to a dyn trait object when exactly
    # one integer type implements the trait; array/slice literals
    # of &dyn convert their elements to the destination type.
    src = (
        "trait Foo { fn dummy(&self) {} }\n"
        "impl Foo for isize {}\n"
        "fn main() {\n"
        "    let x: [&Foo; 2] = [&1, &2];\n"
        "    let y: &[&Foo] = &[&1, &2];\n"
        "    let b: [Box<Foo>; 2] = [Box::new(1), Box::new(2)];\n"
        "    let _ = (x, y, b);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_module_and_type_same_name():
    # A module and a type may share a name (2015-era rustc
    # accepted `mod Foo {}` alongside `struct Foo;`); type
    # lookups prefer the type, path lookups the module.
    src = (
        "mod Foo { pub fn bar() -> i32 { 7 } }\n"
        "struct Foo;\n"
        "impl Foo { fn get(&self) -> i32 { 3 } }\n"
        "fn main() {\n"
        "    let f = Foo;\n"
        "    assert_eq!(f.get(), 3);\n"
        "    assert_eq!(self::Foo::bar(), 7);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_process_command_and_env_args():
    # std::process::Command spawns and captures output (draining
    # pipes), env::args() iterates the real guest argv, and
    # io::stdout().write emits bytes.
    src = (
        "use std::env;\n"
        "use std::process::Command;\n"
        "use std::io::{self, Write};\n"
        "fn main() {\n"
        "    let mut args = env::args();\n"
        "    assert!(args.len() >= 1);\n"
        "    assert!(args.next().is_some());\n"
        "    let rest: Vec<String> = env::args().collect();\n"
        "    assert!(rest.len() >= 1);\n"
        "    let out = Command::new(\"/bin/echo\").arg(\"hello\").output().unwrap();\n"
        "    assert!(out.status.success());\n"
        "    assert_eq!(out.stdout.len(), 6);\n"
        "    let mut so = io::stdout();\n"
        "    so.write_all(b\"wrote\\n\").unwrap();\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="wrote\nok")


def test_general_thread_spawn_join():
    # std::thread::spawn runs the closure (eagerly) and join() yields
    # Ok(value) or Err if the closure panicked.
    src = (
        "use std::thread;\n"
        "fn main() {\n"
        "    let g = thread::spawn(|| { 42 });\n"
        "    assert_eq!(g.join().unwrap(), 42);\n"
        "    let h = std::thread::spawn(|| -> i32 { panic!(\"boom\"); });\n"
        "    assert!(h.join().is_err());\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_array_box_scope_drops():
    # Scope-end drops: plain arrays and Box<[D; n]> drop elements in
    # forward order; locals drop in reverse declaration order.
    src = (
        "struct D(u8);\n"
        "impl Drop for D { fn drop(&mut self) { println!(\"Dropping {}\", self.0); } }\n"
        "fn main() {\n"
        "    let _arr = [D(1), D(2)];\n"
        "    let _b: Box<[D; 2]> = Box::new([D(3), D(4)]);\n"
        "    println!(\"body\");\n"
        "}\n"
    )
    run_rs(src, expect_out="body\nDropping 3\nDropping 4\nDropping 1\nDropping 2")


def test_general_panic_array_prefix_cleanup():
    # A panic mid-array-construction drops the constructed prefix in
    # reverse, then enclosing locals (each a complete array dropping
    # its elements forward).
    src = (
        "struct D(u8);\n"
        "impl Drop for D { fn drop(&mut self) { println!(\"Dropping {}\", self.0); } }\n"
        "fn die() -> D { panic!(\"Oh no\"); }\n"
        "fn main() {\n"
        "    let g = std::thread::spawn(|| {\n"
        "        let _b1: Box<[D; 2]> = Box::new([D(1), D(2)]);\n"
        "        let _b2: Box<[D; 4]> = Box::new([D(9), D(10), die(), D(12)]);\n"
        "    });\n"
        "    assert!(g.join().is_err());\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="Dropping 10\nDropping 9\nDropping 1\nDropping 2\nok")


def test_general_enum_discr_sizing():
    # Payload-free enums size by discriminant type: #[repr(int)] when
    # given, else the smallest integer type fitting all discriminants.
    src = (
        "use std::mem::size_of;\n"
        "enum A { X = 0, Y = 5 }\n"
        "enum B { X = 0, Y = 0x80 }\n"
        "enum C { X = -1, Y = 0 }\n"
        "enum D { X = 0, Y = 0x8000 }\n"
        "#[repr(u8)]\n"
        "enum E { X = 0, Y = 1 }\n"
        "#[repr(i64)]\n"
        "enum F { X = 0, Y = 1 }\n"
        "fn main() {\n"
        "    assert_eq!(size_of::<A>(), 1);\n"
        "    assert_eq!(size_of::<B>(), 1);\n"
        "    assert_eq!(size_of::<C>(), 1);\n"
        "    assert_eq!(size_of::<D>(), 2);\n"
        "    assert_eq!(size_of::<E>(), 1);\n"
        "    assert_eq!(size_of::<F>(), 8);\n"
        "    assert_eq!(B::Y as i32, 128);\n"
        "    assert_eq!(C::X as i32, -1);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_nested_generic_closure_calls():
    # A generic fn called inside a closure that is itself passed to a
    # generic fn: template closure bodies must not bake placeholder
    # copies (Vec__unknown) that specialized copies inherit, and
    # capture parameter types must come from concrete caller syms.
    src = (
        "fn iter_vec<T, F>(v: Vec<T>, mut f: F) where F: FnMut(&T) { for x in &v { f(x); } }\n"
        "fn main() {\n"
        "    let v = vec![1, 2, 3, 4, 5];\n"
        "    let mut sum = 0;\n"
        "    iter_vec(v.clone(), |i| {\n"
        "        iter_vec(v.clone(), |j| { sum += *i * *j; });\n"
        "    });\n"
        "    assert_eq!(sum, 225);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_ref_pattern_binding_address_semantics():
    # `ref` pattern bindings hold the pointee *address* for both scalar
    # and record payloads, and passing them to by-reference parameters
    # (including through recursive generic calls and integer aliases)
    # must not convert the pointer to a pointee-typed integer.
    src = (
        "enum V { R { to: usize }, Root { v: usize } }\n"
        "fn get(t: &Vec<V>, i: usize) -> usize {\n"
        "    match t[i] { V::R { to: ref k } => get(t, *k), V::Root { v: ref x, .. } => *x }\n"
        "}\n"
        "fn main() {\n"
        "    let t = vec![V::R { to: 1 }, V::Root { v: 42 }];\n"
        "    assert_eq!(get(&t, 0), 42);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_trait_default_generic_method_bound_subst():
    # Generic trait default methods on primitive Self types: trait
    # parameters bake from the impl's trait arguments, method type
    # parameters specialize per call, and a bound parameter left at
    # the i64 placeholder unifies to the unique matching impl Self.
    src = (
        "trait A<T> { fn g<U>(&self, x: T, y: U) -> (T, U) { (x, y) } }\n"
        "impl A<i32> for i32 { }\n"
        "impl<T> A<T> for u32 { }\n"
        "fn f<T, U, V: A<T>>(i: V, j: T, k: U) -> (T, U) { i.g(j, k) }\n"
        "trait B { fn h<W>(&self, x: W, y: W) -> (W, W) { (x, y) } }\n"
        "impl B for isize { }\n"
        "fn f2<T, V: B>(i: V, j: T, k: T) -> (T, T) { i.h(j, k) }\n"
        "fn main() {\n"
        "    assert_eq!(f(0, 1, 2), (1, 2));\n"
        "    assert_eq!(f2(0, 1u8, 2u8), (1u8, 2u8));\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_channel_send_infers_element_type():
    # channel() with no explicit element type: the placeholder element
    # type unifies from the first send() argument (checker re-interns
    # Sender/Receiver and retargets bindings; lowering derives the
    # element type from the sent value / recv payload when the
    # instance argument is still the i64 placeholder).
    src = (
        "use std::sync::mpsc::channel;\n"
        "struct Foo { a: i64, b: i64 }\n"
        "fn main() {\n"
        "    let (tx, rx) = channel();\n"
        "    tx.send(Foo { a: 40, b: 2 }).unwrap();\n"
        "    let v = rx.recv().unwrap();\n"
        "    assert_eq!(v.a + v.b, 42);\n"
        "    let (tx2, rx2) = channel();\n"
        "    tx2.send(7u8).unwrap();\n"
        "    assert_eq!(rx2.recv().unwrap(), 7u8);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_fold_deref_pattern_let_type():
    # `let` bindings whose type was stamped UNKNOWN during a first
    # closure check (parameters still unresolved) must adopt the
    # resolved initializer type on re-check; otherwise lowering
    # materializes them as zero. Covers deref-pattern fold closures
    # and body lets initialized by dereference.
    src = (
        "fn main() {\n"
        "    let x = vec![1, 2, 3];\n"
        "    assert_eq!(x.iter().fold(0, |a, &b| a + b), 6);\n"
        "    assert_eq!(x.iter().fold(0, |a, b| { let c = *b; a + c }), 6);\n"
        "    assert_eq!(x.iter().fold(100, |a, &b| a + b), 106);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_vec_autoderef_slice_trait_impl():
    # A trait impl on &[T] must resolve on a Vec<T> receiver through
    # autoderef (no real Vec::deref fn exists; lowering builds the
    # slice pair), including integer-alias element names, and the
    # by-value &[T] receiver conversion must build the fat pair.
    src = (
        "trait sum { fn sum_(self) -> isize; }\n"
        "impl<'a> sum for &'a [isize] {\n"
        "    fn sum_(self) -> isize { self.iter().fold(0, |a, &b| a + b) }\n"
        "}\n"
        "fn call_sum(x: &[isize]) -> isize { x.sum_() }\n"
        "fn main() {\n"
        "    let x = vec![1, 2, 3];\n"
        "    assert_eq!(call_sum(&x), 6);\n"
        "    let s: &[isize] = &x;\n"
        "    assert_eq!(s.sum_(), 6);\n"
        "    assert_eq!(x.sum_(), 6);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_collect_into_option_vec():
    # collect() into Option<Vec<U>>/Result<Vec<U>,E>: the
    # contextualized enum type is preserved by the checker and
    # lowering unwraps items, short-circuiting to None/Err on the
    # first failure item. Element type comes from the item payload.
    src = (
        "fn main() {\n"
        "    let o: Option<Vec<i64>> = (0..3).map(|x| Some(x + 1)).collect();\n"
        "    assert_eq!(o, Some(vec![1, 2, 3]));\n"
        "    let n: Option<Vec<i64>> = vec![Some(1), None, Some(3)].into_iter().collect();\n"
        "    assert_eq!(n, None);\n"
        "    let r: Result<Vec<i64>, i32> = vec![Ok(1), Ok(2)].into_iter().collect();\n"
        "    assert_eq!(r, Ok(vec![1, 2]));\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_display_format_dispatch():
    # Plain {} formatting (println!/format!) of aggregate args with a
    # user Display impl must dispatch to fmt(), including through
    # modules and lifetime-parameterized types; previously the
    # printf path converted the aggregate to a scalar (or printed
    # its first field / address).
    src = (
        "use std::fmt;\n"
        "pub mod d {\n"
        "    use std::fmt;\n"
        "    pub struct D<'a> { name: &'static str, x: u32, log: &'a i64 }\n"
        "    impl<'a> fmt::Display for D<'a> {\n"
        "        fn fmt(&self, w: &mut fmt::Formatter) -> fmt::Result {\n"
        "            write!(w, \"D({} {})\", self.name, self.x)\n"
        "        }\n"
        "    }\n"
        "    impl<'a> D<'a> {\n"
        "        pub fn new(name: &'static str, x: u32, log: &'a i64) -> D<'a> {\n"
        "            let ret = D { name: name, x: x, log: log };\n"
        "            println!(\"made {}\", ret);\n"
        "            ret\n"
        "        }\n"
        "    }\n"
        "}\n"
        "fn main() {\n"
        "    let log = 7;\n"
        "    let d = d::D::new(\"test\", 3, &log);\n"
        "    println!(\"got {}\", d);\n"
        "    println!(\"ref {}\", &d);\n"
        "    assert_eq!(format!(\"v={}\", d), \"v=D(test 3)\");\n"
        "}\n"
    )
    run_rs(src)


def test_general_process_exit_and_status_code():
    # std::process::exit(code) must terminate with that code (it used
    # to desugar to its argument expression and fall through), and
    # ExitStatus::code() must report the child's exit code as
    # Some(code); open-ended range for loops get an INT64_MAX bound.
    src = (
        "use std::process::Command;\n"
        "fn main() {\n"
        "    let st = Command::new(\"/bin/sh\").arg(\"-c\").arg(\"exit 3\").status().unwrap();\n"
        "    assert!(!st.success());\n"
        "    let st0 = Command::new(\"/bin/sh\").arg(\"-c\").arg(\"exit 0\").status().unwrap();\n"
        "    assert!(st0.success());\n"
        "    for _ in 1.. { break; }\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")
    run_rs("fn main() { std::process::exit(2); }\n", expect_fail=True)


def test_general_result_eq_unresolved_payload_and_slice_alias():
    # Comparing Result<T, E> values whose enum instances differ only
    # in an unresolved payload type must fetch both payloads with
    # the resolved type (Err(&str) vs Ok-constructed INFER), and
    # slice element i64/isize aliases are layout-compatible.
    src = (
        "struct Test;\n"
        "impl Test {\n"
        "    fn method1(&mut self, _arg: &str) -> Result<usize, &str> { Ok(1) }\n"
        "}\n"
        "fn thing(x: &[isize]) -> &[isize] { x }\n"
        "fn main() {\n"
        "    let mut t = Test;\n"
        "    assert_eq!(t.method1(\"one\"), Ok(1));\n"
        "    let r = t.method1(\"one\");\n"
        "    assert!(r == Ok(1));\n"
        "    let x = &[1, 2, 3];\n"
        "    let z = thing(x);\n"
        "    assert_eq!(z[2], x[2]);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_box_dyn_fn_call():
    # Calling through Box<dyn Fn()> / Box<Fn()> must dispatch to the
    # boxed closure: convert() preserves the closure value's
    # fid+1 hi word for Fn traits, Box::new restores it into the
    # dyn frame, and sig-less dyn defs (bare Fn sugar) act as
    # return-type wildcards in dispatch while keeping the
    # contextualized call type in the checker.
    src = (
        "fn main() {\n"
        "    let f: Box<dyn Fn() -> i64> = Box::new(|| 42);\n"
        "    assert_eq!((*f)(), 42);\n"
        "    let g: &dyn Fn() -> i64 = &|| 43;\n"
        "    assert_eq!(g(), 43);\n"
        "    let h: Box<Fn() -> Option<i64>> = Box::new(|| Some(42));\n"
        "    let r: Option<i64> = (*h)();\n"
        "    assert_eq!(r, Some(42));\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_channel_turbofish_element_type():
    # channel::<T>() turbofish used to lose both its name and type
    # arguments in finish_turbofish_path (unresolved std paths fell
    # into the __cf_turbofish_fn discard path), so the modeled
    # queue was never created and recv() yielded Err/default.
    # The last path segment and turbofish types are now preserved
    # for channel/sync_channel; checker and lowering intercept by
    # suffix name.
    src = (
        "use std::sync::mpsc::channel;\n"
        "fn main() {\n"
        "    let (tx, rx) = channel::<i64>();\n"
        "    tx.send(7).unwrap();\n"
        "    assert_eq!(rx.recv().unwrap(), 7);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_box_fn_array_and_closure_ret_fallback():
    # [Box<Fn() -> Option<()>>; 1] annotations must contextualize
    # array elements with the element type (not the array type),
    # and closures whose return type was never inferred must not
    # convert their tail value to a default zero in lowering.
    src = (
        "fn main() {\n"
        "    let functions: [Box<Fn() -> Option<()>>; 1] = [Box::new(|| None)];\n"
        "    let f = &functions[0];\n"
        "    let r = (*f)();\n"
        "    assert!(r.is_none());\n"
        "    let v: Vec<Option<()>> = functions.iter().map(|g| (*g)()).collect();\n"
        "    assert!(v.len() == 1);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_format_large_output():
    # format! results larger than the initial manual-format buffer
    # must not truncate: the buffer grows on demand (initial
    # capacity is also sized generously). Doubling via format!
    # reaches lengths past the old fixed 8KiB cap.
    src = (
        "fn main() {\n"
        "    let mut a = \"x\".to_string();\n"
        "    for _ in 0..13 { a = format!(\"{}{}\", a, a); }\n"
        "    assert_eq!(a.len(), 8192);\n"
        "    a = format!(\"{}{}\", a, a);\n"
        "    assert_eq!(a.len(), 16384);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_or_pattern_bindings():
    # Or-pattern alternatives must bind from the alternative that
    # actually matched, in BOTH alternatives (previously alt1+
    # binds landed in slots the body never read). Lowering now
    # pre-binds canonical slots for every distinct name in
    # first-appearance order and writes the taken alternative
    # through into them; VAR lookup falls back to the innermost
    # binding of that name when checker indices misalign.
    # By-value pattern bindings also snapshot record subjects.
    src = (
        "fn main() {\n"
        "    match (1, 2, 3) {\n"
        "        (1, a, b) | (2, b, a) => { assert_eq!(a, 2); assert_eq!(b, 3); },\n"
        "        _ => panic!(),\n"
        "    }\n"
        "    match (2, 3, 4) {\n"
        "        (1, a, b) | (2, b, a) => { assert_eq!(a, 4); assert_eq!(b, 3); },\n"
        "        _ => panic!(),\n"
        "    }\n"
        "    match ((1, \"a\".to_string()), (2, \"b\".to_string())) {\n"
        "        ((1, a), (2, b)) | ((2, b), (1, a)) => { assert_eq!(a, \"a\"); assert_eq!(b, \"b\"); },\n"
        "        _ => panic!(),\n"
        "    }\n"
        "    match ((2, \"b\".to_string()), (1, \"a\".to_string())) {\n"
        "        ((1, a), (2, b)) | ((2, b), (1, a)) => { assert_eq!(a, \"a\"); assert_eq!(b, \"b\"); },\n"
        "        _ => panic!(),\n"
        "    }\n"
        "    let mut x = Box::new(1);\n"
        "    match x { y => { x = Box::new(2); assert_eq!(*y, 1); } }\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_str_parse_int():
    # str::parse::<T>() for integers must actually parse (sign,
    # overflow, invalid digit, empty), not return a default Ok(0).
    src = (
        "fn main() {\n"
        "    assert_eq!(\"1234\".parse::<usize>().unwrap(), 1234);\n"
        "    assert_eq!(\"-42\".parse::<i64>().unwrap(), -42);\n"
        "    assert_eq!(\"+42\".parse::<u32>().unwrap(), 42);\n"
        "    assert!(\"\".parse::<i64>().is_err());\n"
        "    assert!(\"12a\".parse::<i64>().is_err());\n"
        "    assert!(\"-1\".parse::<u32>().is_err());\n"
        "    assert!(\"256\".parse::<u8>().is_err());\n"
        "    assert!(\" 12\".parse::<i64>().is_err());\n"
        "    let v: Result<usize, ()> = \"42\".parse();\n"
        "    assert_eq!(v.unwrap(), 42);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_string_bytes_iter():
    # String::bytes() must iterate the underlying bytes (checker
    # types it as [u8]; lowering converts the String to its slice
    # view). Previously it typed as the String itself and the
    # for loop read iter-state slots from the String frame,
    # yielding zero iterations.
    src = (
        "fn main() {\n"
        "    let s = \"hello\".to_string();\n"
        "    let mut n = 0;\n"
        "    let mut sum = 0;\n"
        "    for c in s.bytes() { n += 1; sum += c as i32; }\n"
        "    assert_eq!(n, 5);\n"
        "    assert_eq!(sum, 532);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_string_from():
    # String::from(arg) was rewritten by the checker to an empty
    # struct literal, discarding the argument (len()/print then
    # read garbage). It now keeps the argument as the handle
    # field; converting String->*const u8 loads the data pointer.
    src = (
        "fn main() {\n"
        "    let a = String::from(\"hello\");\n"
        "    assert_eq!(a.len(), 5);\n"
        "    assert_eq!(a, \"hello\");\n"
        "    let b = String::from(a.clone());\n"
        "    assert_eq!(b, \"hello\");\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_unicode_escape_literals():
    # \u{...} escapes in string literals must decode to UTF-8
    # (previously only the lexer decoded char literals; string
    # lowering left the raw escape text in place).
    src = (
        "fn main() {\n"
        "    let b: String = \"\\u{f60}\\u{f56}\".to_string();\n"
        "    assert_eq!(b.len(), 6);\n"
        "    assert_eq!(b.as_bytes()[0], 224);\n"
        "    assert_eq!(\"\\u{41}\".as_bytes()[0], 65);\n"
        "    assert_eq!(\"\\u{0e0}\".len(), 2);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_string_embedded_nul():
    # String carries a stored byte length (second field), so
    # embedded NULs survive len()/bytes()/equality instead of
    # truncating at the first NUL via strlen. push_str appends
    # against the stored length and must not realloc a buffer
    # that aliases a literal (String::from(&str)).
    src = (
        "fn main() {\n"
        "    let a = \"\\0\\x00ab\".to_string();\n"
        "    assert_eq!(a.len(), 4);\n"
        "    assert_eq!(a.as_bytes()[2], 97);\n"
        "    assert_eq!(a, \"\\0\\x00ab\");\n"
        "    assert!(\"Hello World\" != \"Hello \\0World\");\n"
        "    let mut b = String::from(\"x\");\n"
        "    b.push_str(\"\\0y\");\n"
        "    assert_eq!(b.len(), 3);\n"
        "    assert_eq!(b.as_bytes()[1], 0);\n"
        "    assert_eq!(b.as_bytes()[2], 121);\n"
        "    let mut c = String::new();\n"
        "    c.push_str(\"hi\");\n"
        "    assert_eq!(c.len(), 2);\n"
        "    assert_eq!(c, \"hi\");\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_cell_new_none_contextual():
    # Cell::new(None) inferred Cell<Unknown> when the expected type
    # came from a let annotation, a Vec element type, or a struct
    # array field: the None payload stayed unresolved and lowering
    # defaulted it (CF_RS_UNKNOWN_TRACE). The contextual Cell<T>
    # instance now seeds T in all three positions.
    src = (
        "struct B { a: [Cell<Option<i32>>; 2] }\n"
        "fn main() {\n"
        "    let x: Cell<Option<i32>> = Cell::new(None);\n"
        "    assert_eq!(x.get(), None);\n"
        "    let mut v: Vec<Cell<Option<i32>>> = Vec::new();\n"
        "    v.push(Cell::new(None));\n"
        "    assert_eq!(v.len(), 1);\n"
        "    let b = B { a: [Cell::new(None), Cell::new(None)] };\n"
        "    assert_eq!(b.a[1].get(), None);\n"
        "    b.a[0].set(Some(7));\n"
        "    assert_eq!(b.a[0].get(), Some(7));\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_print_single_eval():
    # print_expr evaluated format arguments twice (once to decide
    # printf-vs-manual, once in the manual {:?} path), so
    # side-effecting calls like it.next() ran twice and shifted
    # the sequence. See print_expr argvals cache.
    src = (
        "fn main() {\n"
        "    let mut it = vec![1, 2, 3].into_iter();\n"
        "    println!(\"n1={:?}\", it.next());\n"
        "    println!(\"n2={:?}\", it.next());\n"
        "    assert_eq!(format!(\"{:?}\", it.next()), \"Some(3)\");\n"
        "    assert_eq!(it.next(), None);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="n1=Some(1)\nn2=Some(2)\nok")


def test_general_iter_min_max():
    # Iterator::min/max were stubbed to always return None in
    # iter_method. They now fold with a real comparison loop.
    src = (
        "fn main() {\n"
        "    assert_eq!(vec![3, 1, 2].into_iter().min(), Some(1));\n"
        "    assert_eq!(vec![3, 1, 2].into_iter().max(), Some(3));\n"
        "    assert_eq!(Vec::<i32>::new().into_iter().max(), None);\n"
        "    assert_eq!(vec![\"b\", \"a\"].into_iter().min(), Some(\"a\"));\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_dyn_iterator():
    # Box<dyn Iterator> / &mut dyn Iterator dispatch: synthetic
    # iter types have no trait_impl records, so dyn_method now
    # branches on the concrete type hash to iter_method, with
    # real iter frames materialized at Box::new / &mut dyn
    # conversion (persistent POS), ExactSizeIterator::len as
    # remaining count, and implicit-for indexing via next().
    src = (
        "fn main() {\n"
        "    let mut b: Box<Iterator<Item=i32>> = Box::new(vec![1, 2, 3].into_iter());\n"
        "    assert_eq!(b.next(), Some(1));\n"
        "    assert_eq!(b.max(), Some(3));\n"
        "    let v = vec![4, 5];\n"
        "    let mut m: &mut Iterator<Item=i32> = &mut v.into_iter();\n"
        "    assert_eq!(m.next(), Some(4));\n"
        "    assert_eq!(m.count(), 1);\n"
        "    let mut s = 0;\n"
        "    for x in Box::new(vec![1, 2, 3].into_iter()) as Box<Iterator<Item=i32>> { s += x; }\n"
        "    assert_eq!(s, 6);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_exit_status_code():
    # ExitStatus::code() carried a stray `struct_id = -1` in the
    # checker that clobbered the Option<i32> result type, crashing
    # payload() when the result was bound and compared. Also pin
    # Result::unwrap typing and bare `process::exit` via
    # `use std::process::{self}` (parse-desugared like
    # thread::spawn; the exiting case is covered by the corpus
    # process-exit.rs self-spawn test).
    src = (
        "use std::process::{self, Command};\n"
        "fn main() {\n"
        "    let s = Command::new(\"true\").status().unwrap();\n"
        "    assert!(s.success());\n"
        "    assert_eq!(s.code(), Some(0));\n"
        "    let c = s.code();\n"
        "    assert_eq!(c, Some(0));\n"
        "    assert_eq!(c.unwrap_or(-1), 0);\n"
        "    let f = Command::new(\"false\").status().unwrap();\n"
        "    assert!(!f.success());\n"
        "    assert_eq!(f.code(), Some(1));\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_generic_fn_string_arg():
    # Generic Fn(&String) -> String application segfaulted: the
    # String->PTR convert loaded the data word even when the
    # destination was &String itself, so the closure received a
    # pointer to the bytes instead of the String frame. Also pin
    # closure params seeded from fn-pointer types.
    src = (
        "fn apply<F: Fn(&String) -> String>(x: &String, f: F) -> String { f(x) }\n"
        "fn main() {\n"
        "    let s = \"hi\".to_string();\n"
        "    let r = apply(&s, |x| x.clone());\n"
        "    assert_eq!(r.len(), 2);\n"
        "    assert_eq!(r, \"hi\");\n"
        "    let f: fn(&String) -> String = |x| x.clone();\n"
        "    assert_eq!(f(&s), \"hi\");\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_digit_sum_blanket():
    # Blanket-impl provided methods (digit_iter) were never
    # instantiated for synthetic iter receivers, and method()'s
    # iter-receiver bypass sent the call to iter_method's default
    # instead of the specialized copy. The checker tail now
    # specializes generic blanket templates, and the bypass only
    # applies to iterator-proper method names.
    src = (
        "trait DigitCollection: Sized {\n"
        "    type Iter: Iterator<Item = u8>;\n"
        "    fn digit_iter(self) -> Self::Iter;\n"
        "    fn digit_sum(self) -> u32 {\n"
        "        self.digit_iter().map(|d: u8| d as u32).fold(0, |s, d| s + d)\n"
        "    }\n"
        "}\n"
        "impl<I> DigitCollection for I where I: Iterator<Item=u8> {\n"
        "    type Iter = I;\n"
        "    fn digit_iter(self) -> I { self }\n"
        "}\n"
        "fn main() {\n"
        "    let xs = vec![1u8, 2, 3, 4, 5];\n"
        "    assert_eq!(xs.into_iter().digit_sum(), 15);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_slice_temp_drops():
    # Array-literal temporaries borrowed as slices must drop
    # their elements at scope exit and during panic unwinding
    # (phase-4 temp registry: register, transfer-on-bind,
    # drop at statement end / panic cleanup).
    src = (
        "struct Foo;\n"
        "static mut DTOR_COUNT: isize = 0;\n"
        "impl Drop for Foo { fn drop(&mut self) { unsafe { DTOR_COUNT += 1; } } }\n"
        "fn main() {\n"
        "    { let x: &[_] = &[Foo, Foo]; }\n"
        "    unsafe { assert_eq!(DTOR_COUNT, 2); }\n"
        "    let _ = std::thread::spawn(|| {\n"
        "        let x: &[_] = &[Foo, Foo];\n"
        "        let _ = &x[3..4];\n"
        "    }).join();\n"
        "    unsafe { assert_eq!(DTOR_COUNT, 4); }\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_struct_field_drops():
    # Struct field drops never ran after a user Drop body (and
    # not at all for plain structs): drop_value_at now drops
    # fields in declaration order after the user drop, guarded
    # so a panic in the body still drops fields before
    # re-panicking. Live-flag addresses are recomputed from the
    # binding index at drop time, since wires created after
    # setjmp may not survive longjmp.
    src = (
        "static mut ORDER: i32 = 0;\n"
        "struct B;\n"
        "impl Drop for B { fn drop(&mut self) { unsafe { ORDER = ORDER * 10 + 2; } } }\n"
        "struct A { b: B }\n"
        "impl Drop for A { fn drop(&mut self) { unsafe { ORDER = ORDER * 10 + 1; } } }\n"
        "fn main() {\n"
        "    { let _a = A { b: B }; }\n"
        "    unsafe { assert_eq!(ORDER, 12); }\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_static_mut_fold():
    # fold_expr substituted a static mut's initializer literal
    # for every read, so !RAN folded to true (its initial value)
    # even after RAN was set -- assert!(RAN) always failed.
    # Mutable statics must read storage, not fold. Also pin the
    # bool NOT normalization for 8-bit static loads.
    src = (
        "static mut RAN: bool = false;\n"
        "static mut N: i32 = 0;\n"
        "fn main() {\n"
        "    unsafe { RAN = true; N = 3; }\n"
        "    assert!(RAN);\n"
        "    assert!(!RAN == false);\n"
        "    assert_eq!(RAN, true);\n"
        "    assert_eq!(N, 3);\n"
        "    unsafe { RAN = false; }\n"
        "    assert!(!RAN);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_ref_numeric_width_eq():
    # &T == &T compares pointees, but only when pointee types
    # matched exactly: &one() (&i32) vs &1 (i64 literal default)
    # fell back to address comparison. Numeric pointees of
    # differing widths now compare converted values.
    src = (
        "fn one() -> i32 { 1 }\n"
        "fn main() {\n"
        "    assert_eq!(vec![&one(), &one(), &2], vec![&1, &1, &(one() + one())]);\n"
        "    assert_eq!(vec![&one(); 2], vec![&1, &one()]);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_never_arm_init():
    # Definite-assignment analysis did not treat calls to
    # never-returning functions (baz() -> !, panic!()) as
    # terminating their match arm, so a variable assigned in the
    # other arm looked possibly uninitialized.
    src = (
        "fn baz() -> ! { panic!(); }\n"
        "fn main() {\n"
        "    match Some::<i32>(5) {\n"
        "        Some::<i32>(_x) => {\n"
        "            let mut bar;\n"
        "            match None::<i32> { None::<i32> => { bar = 5; } _ => { baz(); } }\n"
        "            assert_eq!(bar, 5);\n"
        "        }\n"
        "        None::<i32> => { println!(\"hello\"); }\n"
        "    }\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_unit_trait_impl():
    # `impl Trait for ()` was stored only as a tuple template and
    # never registered in trait_impls, so the mono bound check
    # rejected () despite the impl existing. Unit impls now
    # register a "()" impl record (and rs_parse_type_name knows
    # "()").
    src = (
        "trait to_str { fn to_string_(&self) -> String; }\n"
        "impl to_str for () { fn to_string_(&self) -> String { \"()\".to_string() } }\n"
        "fn show<U: to_str>(_x: U) -> String { \"ok\".to_string() }\n"
        "fn main() {\n"
        "    assert_eq!(show(()), \"ok\");\n"
        "    println!(\"done\");\n"
        "}\n"
    )
    run_rs(src, expect_out="done")


def test_general_dyn_trait_object_calls():
    # &dyn Trait method calls failed three ways: thin &dyn
    # pointers passed hi=0 instead of fetching the fat pair,
    # numeric literal pointees were tagged with the literal's
    # i64 hash instead of the impl's i32, and UFCS Foo::test(a)
    # invoked the trait template with the fat pair as self.
    src = (
        "trait Foo { fn test(&self) -> i32; }\n"
        "impl Foo for i32 { fn test(&self) -> i32 { *self } }\n"
        "fn main() {\n"
        "    let a: &Foo = &22;\n"
        "    assert_eq!(a.test(), 22);\n"
        "    assert_eq!(Foo::test(a), 22);\n"
        "    let b = 22i32;\n"
        "    assert_eq!(Foo::test(&b), 22);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_dyn_fnmut_ref_arg():
    # &mut FnMut(isize) parameters: the closure literal's fid+1
    # hi word was dropped by borrow-of-rvalue materialization,
    # and dyn-Fn candidate matching rejected isize vs i64
    # literal-default param kinds. Both fixed.
    src = (
        "fn foo(f: &mut FnMut(isize) -> isize) -> isize { f(22) }\n"
        "fn main() {\n"
        "    assert_eq!(foo(&mut |x| x * 100), 2200);\n"
        "    let mut c = |x: isize| x + 1;\n"
        "    assert_eq!(foo(&mut c), 23);\n"
        "    let b: Box<dyn FnMut(isize) -> isize> = Box::new(|x| x * 100);\n"
        "    assert_eq!(b(22), 2200);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_multidispatch_get():
    # Same-name trait impls differing only by trait type argument
    # (MyTrait<usize> vs MyTrait<u8> get()): resolution picked the
    # first impl regardless of the expected return type. Method
    # calls now record the contextual expected type, binary
    # operands are contextualized from the other side before
    # checking, and the tail prefers the impl whose return type
    # matches (including __ov-suffixed overload names).
    src = (
        "trait MyTrait<T> { fn get(&self) -> T; }\n"
        "struct MyType { dummy: usize }\n"
        "impl MyTrait<usize> for MyType { fn get(&self) -> usize { self.dummy } }\n"
        "impl MyTrait<u8> for MyType { fn get(&self) -> u8 { self.dummy as u8 } }\n"
        "fn test_eq<T,M>(m: &M, v: T) where M: MyTrait<T> { assert_eq!(m.get(), v); }\n"
        "fn main() {\n"
        "    let value = MyType { dummy: 256 + 22 };\n"
        "    test_eq::<usize, _>(&value, value.dummy);\n"
        "    test_eq::<u8, _>(&value, value.dummy as u8);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_dyn_generic_trait_ref_arg():
    # dyn Trait<T> methods with by-ref slice arguments
    # (&'static str stored as SLICE+is_ref) segfaulted: dyn_method
    # passed the fat pair by value while the callee fetched the
    # pair from the first argv word (the string bytes).
    src = (
        "trait Trait<T> { fn f(&self, x: T); }\n"
        "struct Struct { x: isize, y: isize }\n"
        "impl Trait<&'static str> for Struct { fn f(&self, x: &'static str) { println!(\"Hi, {}!\", x); } }\n"
        "fn main() {\n"
        "    let a = Struct { x: 1, y: 2 };\n"
        "    let c: &Trait<&'static str> = &a;\n"
        "    c.f(\"Joe\");\n"
        "    let b: Box<Trait<&'static str>> = Box::new(a);\n"
        "    b.f(\"Mary\");\n"
        "    println!(\"done\");\n"
        "}\n"
    )
    run_rs(src, expect_out="Hi, Joe!\nHi, Mary!\ndone")


def test_general_borrow_deref_string_pattern():
    # match &**s / &*s against string literals: the reborrow
    # returned the fat slice pair typed as thin &String, so
    # pattern deref read the length from the data bytes (0) and
    # the literal arm never matched.
    src = (
        "fn foo(s: &String) -> bool {\n"
        "    match &**s {\n"
        "        \"kitty\" => true,\n"
        "        _ => false\n"
        "    }\n"
        "}\n"
        "fn main() {\n"
        "    assert!(foo(&\"kitty\".to_string()));\n"
        "    assert!(!foo(&\"gata\".to_string()));\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_enum_discriminant_order():
    # Derived PartialOrd for fieldless enums compares
    # discriminant values, not declaration indices; and
    # discriminant const-eval treated !0 as logical not (1)
    # instead of bitwise (~0, cast-truncated to 255 for u8).
    src = (
        "#[derive(PartialEq, PartialOrd)]\n"
        "#[repr(u8)]\n"
        "enum E2 { Pos2 = 2, PosMax = !0 as u8, Pos1 = 1 }\n"
        "#[derive(PartialEq, PartialOrd)]\n"
        "#[repr(i8)]\n"
        "enum E3 { Pos2 = 2, Neg1 = -1, Pos1 = 1 }\n"
        "fn main() {\n"
        "    assert!(E2::Pos2 > E2::Pos1);\n"
        "    assert!(E2::Pos1 < E2::PosMax);\n"
        "    assert!(E2::Pos2 < E2::PosMax);\n"
        "    assert!(E3::Pos2 > E3::Pos1);\n"
        "    assert!(E3::Pos1 > E3::Neg1);\n"
        "    assert!(E3::Pos2 > E3::Neg1);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_const_str_pattern():
    # match &*s against a named &'static str const: const VAR
    # patterns skip pattern_subject's deref, so the fallback
    # comparison saw a &String pointer vs a slice and errored.
    src = (
        "const X: &'static str = \"12345\";\n"
        "fn test(s: String) -> bool {\n"
        "    match &*s { X => true, _ => false }\n"
        "}\n"
        "fn main() {\n"
        "    assert!(test(\"12345\".to_string()));\n"
        "    assert!(!test(\"999\".to_string()));\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_struct_update_drops():
    # Bare struct-update rvalue statement: overridden base field
    # drops during construction, taken fields drop at statement
    # end; also exercises `let A(i) = *self` inside Drop (a
    # pattern-let on a borrowed place must not drop the place).
    src = (
        "static mut DROPPED: [bool; 2] = [false, false];\n"
        "struct A(usize);\n"
        "struct Foo { _a: A, _b: isize }\n"
        "impl Drop for A {\n"
        "    fn drop(&mut self) {\n"
        "        let A(i) = *self;\n"
        "        unsafe { DROPPED[i] = true; }\n"
        "    }\n"
        "}\n"
        "fn main() {\n"
        "    {\n"
        "        Foo { _a: A(0), ..Foo { _a: A(1), _b: 2 } };\n"
        "    }\n"
        "    unsafe {\n"
        "        assert!(DROPPED[0]);\n"
        "        assert!(DROPPED[1]);\n"
        "    }\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_dyn_field_assoc_call():
    # Inherent assoc call whose argument is &dyn Trait must invoke
    # normally (UFCS dyn routing is for trait paths only); the
    # trait-object stored in a struct field dispatches by hash.
    src = (
        "trait Inner { fn print(&self) -> isize; }\n"
        "impl Inner for isize { fn print(&self) -> isize { *self } }\n"
        "struct Outer<'a> { inner: &'a (Inner+'a) }\n"
        "impl<'a> Outer<'a> {\n"
        "    fn new(inner: &Inner) -> Outer { Outer { inner: inner } }\n"
        "}\n"
        "fn main() {\n"
        "    let inner: isize = 5;\n"
        "    let outer = Outer::new(&inner as &Inner);\n"
        "    assert!(outer.inner.print() == 5);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_ref_string_slice_eq():
    # &String / &*String compare against &str literals by content:
    # thin &String needs a slice view through the pointee frame.
    src = (
        "fn main() {\n"
        "    let s = \"test\".to_string();\n"
        "    assert!(\"test\" == &*s);\n"
        "    assert!(&s == \"test\");\n"
        "    assert!(&*s != \"other\");\n"
        "    assert!(s.clone() == \"test\");\n"
        "    assert!((&s).clone() == \"test\");\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_struct_update_eval_order():
    # Struct-update base evaluates after explicit fields that
    # precede the taken-from-base fields (source order).
    src = (
        "static mut LOG: isize = 0;\n"
        "fn event(tag: isize) { unsafe { LOG = LOG * 256 + tag; } }\n"
        "struct W { wrapped: isize }\n"
        "struct S { f0: W, _f1: isize }\n"
        "fn main() {\n"
        "    let w = W { wrapped: 41 };\n"
        "    let s = S {\n"
        "        f0: { event(1); W { wrapped: w.wrapped + 1 } },\n"
        "        ..S { f0: { event(2); w }, _f1: 23 }\n"
        "    };\n"
        "    assert!(s.f0.wrapped == 42);\n"
        "    assert!(unsafe { LOG } == 0x0102);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_tuple_pattern_drop_count():
    # Destructuring a tuple holding a Drop value drops it exactly
    # once (snapshot subject bindings must not drop fields that
    # extracted bindings own).
    src = (
        "use std::cell::Cell;\n"
        "struct R<'a> { i: &'a Cell<isize> }\n"
        "impl<'a> Drop for R<'a> {\n"
        "    fn drop(&mut self) { self.i.set(self.i.get() + 1); }\n"
        "}\n"
        "fn make(i: &Cell<isize>) -> R { R { i: i } }\n"
        "fn main() {\n"
        "    let i = &Cell::new(0);\n"
        "    {\n"
        "        let a = make(i);\n"
        "        let b = (a, 10);\n"
        "        let (c, _d) = b;\n"
        "        assert!(c.i.get() == 0);\n"
        "    }\n"
        "    assert!(i.get() == 1);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_blanket_impl_primitive_receiver():
    # Blanket impl `impl<T> MyTrait<T> for T where T: Default`
    # called on a primitive receiver inside a generic fn: the
    # checker must specialize the impl template instead of
    # leaving the callee null (identity fallback in lowering).
    src = (
        "trait MyTrait<T> { fn get(&self) -> T; }\n"
        "impl<T> MyTrait<T> for T where T: Default {\n"
        "    fn get(&self) -> T { Default::default() }\n"
        "}\n"
        "#[derive(Copy, Clone)]\n"
        "struct MyType { dummy: usize }\n"
        "impl MyTrait<usize> for MyType {\n"
        "    fn get(&self) -> usize { self.dummy }\n"
        "}\n"
        "fn test_eq<T, M>(m: M, v: T) where T: Eq + std::fmt::Debug, M: MyTrait<T> {\n"
        "    assert_eq!(m.get(), v);\n"
        "}\n"
        "fn main() {\n"
        "    test_eq(22_usize, 0_usize);\n"
        "    let value = MyType { dummy: 278 };\n"
        "    test_eq(value, value.dummy);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_module_path_macro():
    # module_path!() expands to crate + enclosing module chain;
    # file!() expands to the source path.
    src = (
        "mod foo {\n"
        "    pub mod bar {\n"
        "        pub fn name() -> &'static str { module_path!() }\n"
        "    }\n"
        "}\n"
        "fn main() {\n"
        "    assert!(module_path!() == \"main\");\n"
        "    assert!(foo::bar::name() == \"main::foo::bar\");\n"
        "    assert!(file!().len() > 0);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_trait_method_value_dispatch():
    # A trait method taken as a value (`let g = Foo::foo;`) has no
    # declaration fn; calls through the binding must dispatch to
    # the impl for the argument's type.
    src = (
        "trait Foo { fn foo(&self) -> usize; }\n"
        "struct A(usize);\n"
        "impl A { fn bar(&self) -> usize { self.0 } }\n"
        "impl Foo for A { fn foo(&self) -> usize { self.0 * 2 } }\n"
        "fn main() {\n"
        "    let a = A(21);\n"
        "    assert!(Foo::foo(&a) == 42);\n"
        "    let g = Foo::foo;\n"
        "    assert!(g(&a) == 42);\n"
        "    let h = A::bar;\n"
        "    assert!(h(&a) == 21);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_deferred_method_resolution():
    # Method call on a Vec<_> receiver before push() fixes the
    # element type: resolution is deferred to block end and
    # re-resolved against the refined instance.
    src = (
        "trait foo { fn foo(&self) -> i32; }\n"
        "impl foo for Vec<u32> { fn foo(&self) -> i32 { 1 } }\n"
        "impl foo for Vec<i32> { fn foo(&self) -> i32 { 2 } }\n"
        "fn call_uint() -> i32 {\n"
        "    let mut x = Vec::new();\n"
        "    let y = x.foo();\n"
        "    x.push(0u32);\n"
        "    y\n"
        "}\n"
        "fn call_int() -> i32 {\n"
        "    let mut x = Vec::new();\n"
        "    let y = x.foo();\n"
        "    x.push(0i32);\n"
        "    y\n"
        "}\n"
        "fn main() {\n"
        "    assert!(call_uint() == 1);\n"
        "    assert!(call_int() == 2);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_deep_recursion_frame_size():
    # The fixed 256-cell live-flag block cost ~3 KiB of stack per
    # frame; sizing it to the function's bindings keeps deep
    # recursion within the default stack.
    src = (
        "fn f(x: isize) -> isize {\n"
        "    if x == 1 { return 1; } else { let y: isize = 1 + f(x - 1); return y; }\n"
        "}\n"
        "fn main() { assert!(f(5000) == 5000); println!(\"ok\"); }\n"
    )
    run_rs(src, expect_out="ok")


def test_general_lifetime_field_deref():
    # Dereferencing a &'a T struct field: the pointee type comes
    # from the field's recorded elem type when the ptr def still
    # carries the placeholder.
    src = (
        "#[derive(Copy, Clone)]\n"
        "struct Box<'a, T:'a> { t: &'a T }\n"
        "fn main() {\n"
        "    let b1 = Box { t: &3 };\n"
        "    assert!(*b1.t == 3);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_static_fn_pointer_assign():
    # static mut fn-pointer variables have real storage:
    # assignment persists and calls dispatch to the new target.
    src = (
        "fn f(x: isize) -> isize { x }\n"
        "fn g(x: isize) -> isize { 2 * x }\n"
        "static F: fn(isize) -> isize = f;\n"
        "static mut G: fn(isize) -> isize = f;\n"
        "fn id<T>(x: T) -> T { x }\n"
        "static H: fn(isize) -> isize = { id };\n"
        "static I: fn(isize) -> isize = { id::<isize> };\n"
        "fn main() {\n"
        "    assert!(F(42) == 42);\n"
        "    assert!(H(42) == 42);\n"
        "    assert!(I(42) == 42);\n"
        "    unsafe {\n"
        "        assert!(G(42) == 42);\n"
        "        G = g;\n"
        "        assert!(G(42) == 84);\n"
        "    }\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_tuple_eq_mixed_widths():
    # Tuple equality across integer widths compares elementwise
    # with per-side fetched types (not LHS layout on RHS bytes),
    # and &tuple == &tuple compares pointees.
    src = (
        "fn main() {\n"
        "    assert!((23i32, 22i32) == (23, 22));\n"
        "    assert!((23, 22) == (23i32, 22i32));\n"
        "    assert!((23u32, 22u32) == (23, 22));\n"
        "    assert!((23i32, 22i32) == (23i32, 22i32));\n"
        "    let a = (23i32, 22i32);\n"
        "    assert!(&a == &(23, 22));\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_drop_statement_and_match_order():
    # Drop timing: `let _ =` and bare call results drop at
    # statement end; match-arm bindings drop at arm end; enum
    # payloads drop after the enum's own Drop.
    src = (
        "use std::cell::Cell;\n"
        "static mut ORDER: [usize; 3] = [0, 0, 0];\n"
        "static mut INDEX: usize = 0;\n"
        "struct A;\n"
        "impl Drop for A { fn drop(&mut self) { unsafe { ORDER[INDEX] = 1; INDEX += 1; } } }\n"
        "struct B;\n"
        "impl Drop for B { fn drop(&mut self) { unsafe { ORDER[INDEX] = 2; INDEX += 1; } } }\n"
        "struct C;\n"
        "impl Drop for C { fn drop(&mut self) { unsafe { ORDER[INDEX] = 3; INDEX += 1; } } }\n"
        "struct defer<'a> { b: &'a Cell<bool> }\n"
        "impl<'a> Drop for defer<'a> { fn drop(&mut self) { self.b.set(true); } }\n"
        "fn defer(b: &Cell<bool>) -> defer { defer { b: b } }\n"
        "enum E { V(A) }\n"
        "impl Drop for E { fn drop(&mut self) { unsafe { INDEX += 1; } } }\n"
        "fn main() {\n"
        "    let dtor = &Cell::new(false);\n"
        "    let _ = defer(dtor);\n"
        "    assert!(dtor.get());\n"
        "    let dtor2 = &Cell::new(false);\n"
        "    defer(dtor2);\n"
        "    assert!(dtor2.get());\n"
        "    {\n"
        "        let matched = A;\n"
        "        let _outer = C;\n"
        "        {\n"
        "            match matched { _s => {} }\n"
        "            let _inner = B;\n"
        "        }\n"
        "    }\n"
        "    unsafe { assert!(ORDER == [1, 2, 3]); }\n"
        "    let before = unsafe { INDEX };\n"
        "    { let _e = E::V(A); }\n"
        "    unsafe { assert!(INDEX == before + 2); }\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_line_column_macros():
    # line!/column! report the invocation site, including inside
    # macro_rules bodies (nested macros keep the outermost site);
    # macro expansion must not shift later line numbers.
    src = (
        "macro_rules! columnline {\n"
        "    () => ((column!(), line!()))\n"
        "}\n"
        "fn main() {\n"
        "    let a = columnline!();\n"
        "    assert!(a == (12, 5));\n"
        "    assert!(line!() == 7);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_glob_variant_imports():
    # Enum variants re-exported via pub use Enum::* can be imported
    # by name from other modules and used in patterns; nested
    # module paths resolve through enclosing scopes.
    src = (
        "pub use Foo::*;\n"
        "use nest::{Bar, D, E, F};\n"
        "pub enum Foo { A, B(isize), C { a: isize } }\n"
        "fn _f(f: Foo) { match f { A | B(_) | C { .. } => {} } }\n"
        "mod nest {\n"
        "    pub use self::Bar::*;\n"
        "    pub enum Bar { D, E(isize), F { a: isize } }\n"
        "}\n"
        "fn _f2(f: Bar) { match f { D | E(_) | F { .. } => {} } }\n"
        "mod test1 {\n"
        "    mod bar { pub fn p() -> isize { 2 } }\n"
        "    pub mod baz {\n"
        "        use test1::bar::p;\n"
        "        pub fn my_main() { assert!(p() == 2); }\n"
        "    }\n"
        "}\n"
        "fn main() { test1::baz::my_main(); println!(\"ok\"); }\n"
    )
    run_rs(src, expect_out="ok")


def test_general_fn_local_import_calls():
    # Fns and traits brought in by fn-local imports (single, glob)
    # are callable / usable as bare types in that scope.
    src = (
        "mod m {\n"
        "    pub trait T { fn dummy(&self) {} }\n"
        "    pub fn hello() -> isize { 7 }\n"
        "}\n"
        "fn f1() {\n"
        "    use m::hello;\n"
        "    assert!(hello() == 7);\n"
        "}\n"
        "fn f2() {\n"
        "    use m::*;\n"
        "    assert!(hello() == 7);\n"
        "    let _x: Box<T>;\n"
        "}\n"
        "fn main() { f1(); f2(); println!(\"ok\"); }\n"
    )
    run_rs(src, expect_out="ok")


def test_general_const_patterns_struct_enum():
    # Const items used as patterns compare by value, including
    # struct/tuple/enum payloads and nested consts.
    # Each shape in its own program: combining several const-pattern
    # matches in one fn currently crashes the guest (pre-existing,
    # also breaks match-arm-statics.rs standalone).
    run_rs(
        "const TT: (bool, bool) = (true, true);\n"
        "fn main() { assert_eq!(match (true, false) { TT => 1, (true, false) => 4, _ => 9 }, 4); println!(\"ok\"); }\n",
        expect_out="ok")
    run_rs(
        "struct Foo { bar: Option<isize>, baz: bool }\n"
        "const FOO: Foo = Foo { bar: Some(2), baz: true };\n"
        "fn main() { assert_eq!(match (Foo { bar: Some(2), baz: true }) { FOO => 5, _ => 9 }, 5); println!(\"ok\"); }\n",
        expect_out="ok")


def test_general_one_tuple_type():
    # `(T,)` is a 1-tuple type, unlike parenthesized `(T)`.
    src = (
        "fn main() {\n"
        "    let x: (char,) = ('d',);\n"
        "    let (y,) = x;\n"
        "    assert_eq!(y, 'd');\n"
        "    let z: (isize) = 3;\n"
        "    assert_eq!(z, 3);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_cfg_on_macro_rules():
    # #[cfg] on macro_rules! selects which definition is active.
    src = (
        "#[cfg(foo)]\n"
        "macro_rules! foo { () => (1) }\n"
        "#[cfg(not(foo))]\n"
        "macro_rules! foo { () => (2) }\n"
        "fn main() { assert_eq!(foo!(), 2); println!(\"ok\"); }\n"
    )
    run_rs(src, expect_out="ok")


def test_general_macro_body_comments_and_nested():
    # Line comments inside macro bodies survive newline collapsing
    # during expansion; nested invocations whose arguments still
    # contain metavariables expand in a later pass.
    src = (
        "macro_rules! inner { ($e:pat) => ($e) }\n"
        "macro_rules! outer { ($e:pat) => (inner!($e)) }\n"
        "macro_rules! with_comment {\n"
        "    () => ({\n"
        "        // trailing comment\n"
        "        3\n"
        "    })\n"
        "}\n"
        "fn main() {\n"
        "    let outer!(g1) = 13;\n"
        "    assert_eq!(g1, 13);\n"
        "    assert_eq!(with_comment!(), 3);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_drop_exactly_once_moves():
    # Moved values drop exactly once across match subjects, enum
    # call arguments, discarded constructions, and FnOnce closures
    # that move their captures.
    src = (
        "use std::cell::Cell;\n"
        "struct dtor<'a> { x: &'a Cell<isize> }\n"
        "impl<'a> Drop for dtor<'a> { fn drop(&mut self) { self.x.set(self.x.get() - 1); } }\n"
        "fn unwrap(o: Option<dtor>) -> dtor { match o { Some(v) => v, None => panic!() } }\n"
        "fn main() {\n"
        "    let x = &Cell::new(1);\n"
        "    { let b = Some(dtor { x: x }); let _c = unwrap(b); }\n"
        "    assert_eq!(x.get(), 0);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")
    src = (
        "static mut N: isize = 0;\n"
        "struct B;\n"
        "impl Drop for B { fn drop(&mut self) { unsafe { N += 1; } } }\n"
        "fn main() {\n"
        "    { B; }\n"
        "    assert_eq!(unsafe { N }, 1);\n"
        "    { let _b = B; }\n"
        "    assert_eq!(unsafe { N }, 2);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")
    src = (
        "use std::mem;\n"
        "struct DropMe<'a>(&'a mut i32);\n"
        "impl<'a> Drop for DropMe<'a> { fn drop(&mut self) { *self.0 += 1; } }\n"
        "fn main() {\n"
        "    let mut counter = 0;\n"
        "    { let drop_me = DropMe(&mut counter); let tick = || mem::drop(drop_me); tick(); }\n"
        "    assert_eq!(counter, 1);\n"
        "    let mut counter2 = 0;\n"
        "    { let drop_me = DropMe(&mut counter2); let tick = move || mem::drop(drop_me); tick(); }\n"
        "    assert_eq!(counter2, 1);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_channel_unit_payload():
    # Zero-sized channel payloads (inferred or explicit) round-trip.
    src = (
        "use std::sync::mpsc::channel;\n"
        "fn main() {\n"
        "    let (tx, rx) = channel();\n"
        "    tx.send(()).unwrap();\n"
        "    let n: () = rx.recv().unwrap();\n"
        "    assert_eq!(n, ());\n"
        "    let (tx, rx) = channel::<()>();\n"
        "    tx.send(()).unwrap();\n"
        "    let n: () = rx.recv().unwrap();\n"
        "    assert_eq!(n, ());\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_thread_spawn_deferred():
    # Spawned closures run at join: sends before join are visible to
    # the thread's recv, captures/returns round-trip, panics -> Err.
    src = (
        "use std::sync::mpsc::channel;\n"
        "use std::thread;\n"
        "fn main() {\n"
        "    let (tx, rx) = channel::<&'static str>();\n"
        "    let t = thread::spawn(move|| {\n"
        "        assert_eq!(rx.recv().unwrap(), \"hello\");\n"
        "    });\n"
        "    tx.send(\"hello\").unwrap();\n"
        "    t.join().ok().unwrap();\n"
        "    let x = 41;\n"
        "    let t = thread::spawn(move|| x + 1);\n"
        "    assert_eq!(t.join().unwrap(), 42);\n"
        "    let t = thread::spawn(|| panic!(\"boom\"));\n"
        "    match t.join() { Ok(_) => panic!(\"should err\"), Err(_) => {} }\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_unit_receiver_trait_methods():
    # Trait methods on `()` resolve through the tuple-template
    # instantiation machinery (zero target args).
    src = (
        "trait connection { fn read(&self) -> isize; }\n"
        "trait connection_factory<C:connection> { fn create(&self) -> C; }\n"
        "type my_connection = ();\n"
        "type my_connection_factory = ();\n"
        "impl connection for () { fn read(&self) -> isize { 43 } }\n"
        "impl connection_factory<my_connection> for my_connection_factory {\n"
        "    fn create(&self) -> my_connection { () }\n"
        "}\n"
        "fn main() {\n"
        "    let factory = ();\n"
        "    let connection = factory.create();\n"
        "    assert_eq!(connection.read(), 43);\n"
        "    assert_eq!(().read(), 43);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_borrow_mut_temporary():
    # &mut of a temporary (variant constructor) is allowed and the
    # operand is contextualized with the pointee type.
    src = (
        "fn f<T>(o: &mut Option<T>) { assert!(*o == None); }\n"
        "fn main() {\n"
        "    f::<isize>(&mut None);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_fn_local_static_mut_and_diverging_loop():
    # Fn-local `static mut` keeps its mutability; assignments after
    # a diverging loop are unreachable and not diagnosed.
    src = (
        "struct Foo(i32);\n"
        "impl Drop for Foo {\n"
        "    fn drop(&mut self) {\n"
        "        static mut DROPPED: bool = false;\n"
        "        unsafe { DROPPED = true; }\n"
        "    }\n"
        "}\n"
        "fn main() { let _f = Foo(1); println!(\"ok\"); }\n"
    )
    run_rs(src, expect_out="ok")
    src = (
        "fn test(_cond: bool) {\n"
        "    let v: isize;\n"
        "    v = 1;\n"
        "    loop { }\n"
        "    v = 2;\n"
        "}\n"
        "fn main() { println!(\"ok\"); }\n"
    )
    run_rs(src, expect_out="ok")


def test_general_debug_format_many_slots():
    # Debug-formatting a many-field enum exhausts hundreds of flop
    # slots in the caller core; MAX_LOCALS must accommodate it.
    src = (
        "#[derive(Debug)]\n"
        "enum Token { Text(String), Section(Vec<String>, bool, Vec<Token>, String, String) }\n"
        "fn main() {\n"
        "    let t = Token::Text(\"foo\".to_string());\n"
        "    let u = Token::Section(vec![\"a\".to_string()], true, vec![t], \"x\".to_string(), \"y\".to_string());\n"
        "    let v = format!(\"{:?}\", u);\n"
        "    assert!(!v.is_empty());\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_fn_local_trait_and_blanket_dyn_cast():
    # Fn-local traits resolve as dyn types; casts to dyn accept
    # blanket impls whose bounds hold for the concrete type.
    src = (
        "pub fn main() {\n"
        "    trait Text { fn to_string(&self) -> String; }\n"
        "    fn to_string(t: Box<Text>) { println!(\"{}\", (*t).to_string()); }\n"
        "}\n"
    )
    run_rs(src, expect_out="")
    src = (
        "trait B { fn f(&self); }\n"
        "trait T : B {}\n"
        "struct A;\n"
        "impl<U: T> B for U { fn f(&self) {} }\n"
        "impl T for A {}\n"
        "fn main() {\n"
        "    let a = A;\n"
        "    let br = &a as &B;\n"
        "    br.f();\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_macro_brace_invocation():
    # Macro invocations with {} (and []) delimiters expand like ().
    src = (
        "macro_rules! impl_drop {\n"
        "    ($Bound:ident, $Id:ident) => {\n"
        "        struct $Id<T:$Bound>(T);\n"
        "        impl <T:$Bound> Drop for $Id<T> { fn drop(&mut self) { } }\n"
        "    }\n"
        "}\n"
        "impl_drop!{Send, D_Send}\n"
        "fn main() { let d = D_Send(1); println!(\"{}\", d.0); }\n"
    )
    run_rs(src, expect_out="1")


def test_general_dyn_write_not_fd_intercept():
    # A `write` method on a dyn trait receiver dispatches to the
    # trait method (and its Result return), not the fd-write
    # intercept that fires for plain receivers.
    src = (
        "trait Writer { fn write(&mut self, b: &[u8]) -> Result<usize, ()>; }\n"
        "struct S;\n"
        "impl Writer for S { fn write(&mut self, b: &[u8]) -> Result<usize, ()> { Ok(b.len()) } }\n"
        "fn foo(a: &mut Writer) {\n"
        "    let r: Result<usize, ()> = a.write(&[1, 2, 3]);\n"
        "    assert_eq!(r.unwrap(), 3);\n"
        "}\n"
        "fn main() { let mut s = S; foo(&mut s); println!(\"ok\"); }\n"
    )
    run_rs(src, expect_out="ok")


def test_general_bare_transmute_import():
    # Bare transmute() brought in by use std::mem::transmute
    # (module-level and fn-local) desugars to a transmute cast.
    src = (
        "use std::mem::transmute;\n"
        "fn main() {\n"
        "    let x: usize = transmute(42i32);\n"
        "    assert_eq!(x, 42);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")
    src = (
        "fn main() {\n"
        "    use std::mem::transmute;\n"
        "    let x: usize = transmute(42i32);\n"
        "    assert_eq!(x, 42);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_inherent_dyn_impl_parse():
    # `impl ::Foo::Trait+'a { ... }` (inherent impl on a trait
    # object type, no `for`) parses instead of choking on '+'.
    src = (
        "pub mod Foo {\n"
        "    pub trait Trait { fn foo(&self); }\n"
        "}\n"
        "mod Bar {\n"
        "    impl<'a> ::Foo::Trait+'a {\n"
        "        fn bar(&self) { self.foo() }\n"
        "    }\n"
        "}\n"
        "fn main() { println!(\"ok\"); }\n"
    )
    run_rs(src, expect_out="ok")


def test_general_default_ufcs_fn_local_import():
    # `use std::default::Default;` inside a fn + Default::default()
    # resolves through the bare prelude path.
    src = (
        "fn main() {\n"
        "    use std::default::Default;\n"
        "    let x: i32 = Default::default();\n"
        "    assert_eq!(x, 0);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_placeholder_vec_annotation():
    # `Vec<_>` annotations adopt the initializer's concrete
    # instance instead of poisoning it with unresolved args.
    src = (
        "fn main() {\n"
        "    let a: Vec<_> = vec![1usize, 2, 3];\n"
        "    assert_eq!(a.len(), 3);\n"
        "    let b: Vec<_> = (0..5).collect();\n"
        "    assert_eq!(b.len(), 5);\n"
        "    assert_eq!(b[4], 4);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_generic_slice_arg_from_vec():
    # Generic fn taking &[T] called with &Vec<T> infers T (the Vec
    # element), not Vec<T> itself.
    src = (
        "fn view<T>(x: &[T]) -> &[T] { x }\n"
        "fn main() {\n"
        "    let v = vec!(1, 2, 3);\n"
        "    let x = view(&v);\n"
        "    let a: i32 = x[0];\n"
        "    assert_eq!(a, 1);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_float_parse():
    # str::parse::<f64> handles fractions, signs and exponents.
    src = (
        "fn main() {\n"
        "    assert_eq!(\"3.1415\".parse::<f64>().unwrap(), 3.1415);\n"
        "    assert_eq!(\"-2.5\".parse::<f64>().unwrap(), -2.5);\n"
        "    assert_eq!(\"1.5e2\".parse::<f64>().unwrap(), 150.0);\n"
        "    assert!(\"abc\".parse::<f64>().is_err());\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_fn_local_const_discriminant():
    # Enum discriminants can reference fn-local consts declared
    # earlier in the same block.
    src = (
        "fn main() {\n"
        "    const quux: isize = 5;\n"
        "    enum Stuff { Bar = quux }\n"
        "    assert_eq!(Stuff::Bar as isize, quux);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_const_field_array_lengths():
    # Array lengths from const field/tuple projections evaluate.
    src = (
        "struct MyStruct { field: usize }\n"
        "const STRUCT: MyStruct = MyStruct { field: 42 };\n"
        "const TUP: (usize,) = (43,);\n"
        "struct Nested { nested: MyStruct }\n"
        "const NESTED_S: Nested = Nested { nested: MyStruct { field: 5 } };\n"
        "fn main() {\n"
        "    let a = [0; STRUCT.field];\n"
        "    assert_eq!(a.len(), 42);\n"
        "    let b = [0; TUP.0];\n"
        "    assert_eq!(b.len(), 43);\n"
        "    let c = [0; NESTED_S.nested.field];\n"
        "    assert_eq!(c.len(), 5);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_module_const_discriminant():
    # Module-level consts used as discriminants evaluate even
    # though enum bodies are parsed before consts.
    src = (
        "const foo: isize = 4 >> 1;\n"
        "enum bs { thing = foo }\n"
        "fn main() { assert!((bs::thing as isize == foo)); println!(\"ok\"); }\n"
    )
    run_rs(src, expect_out="ok")


def test_general_ref_pattern_unsized():
    # `let ref a = *s` binds a the fat slice value, comparable
    # and indexable as a str.
    src = (
        "fn main() {\n"
        "    let ref a = *\"abcdef\";\n"
        "    assert_eq!(a, \"abcdef\");\n"
        "    match *\"12345\" {\n"
        "        ref b => { assert_eq!(b, \"12345\") }\n"
        "    }\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_bound_solving():
    # Type args are solved from trait bounds: Convert<U> impls pin
    # U from T, and HRTB `&'a T: Bar` bounds pin T itself.
    src = (
        "trait Convert<Target> { fn convert(&self) -> Target; }\n"
        "impl Convert<u32> for i16 { fn convert(&self) -> u32 { *self as u32 } }\n"
        "fn test<T,U>(_: T, _: U) where T : Convert<U> {\n"
        "    assert_eq!(std::mem::size_of::<U>(), 4);\n"
        "}\n"
        "fn main() {\n"
        "    use std::default::Default;\n"
        "    test(22_i16, Default::default());\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")
    src = (
        "static mut COUNT: u32 = 1;\n"
        "trait Bar<'a> { fn bar(&self); }\n"
        "impl<'a, 'b> Bar<'b> for &'a u32 {\n"
        "    fn bar(&self) { unsafe { COUNT *= 2; } }\n"
        "}\n"
        "fn foo1<T>(x: &T) where for<'a, 'b> &'a T: Bar<'b> { x.bar() }\n"
        "fn main() {\n"
        "    let x = 42;\n"
        "    foo1(&x);\n"
        "    unsafe { assert_eq!(COUNT, 2); }\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_plain_const_pattern_value():
    # Plain (non-static) consts used as patterns materialize their
    # initializer value even when the constant flag was lost.
    src = (
        "const NONE: Option<isize> = None;\n"
        "fn main() {\n"
        "    let x: Option<isize> = NONE;\n"
        "    match x {\n"
        "        NONE => println!(\"ok\"),\n"
        "        _ => panic!(\"no\"),\n"
        "    }\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_hashmap_basics():
    # HashMap insert/get/remove/len/contains_key/clear via the CFRT
    # byte-keyed table: &str content keys, int keys/values, slice
    # values, replacement reporting, and fresh-map inference.
    src = (
        "use std::collections::HashMap;\n"
        "fn main() {\n"
        "    let mut m = HashMap::new();\n"
        "    m.insert(\"one\", 111);\n"
        "    m.insert(\"two\", 222);\n"
        "    println!(\"one={:?} two={:?} three={:?} len={}\", "
        "m.get(\"one\"), m.get(\"two\"), m.get(\"three\"), m.len());\n"
        "    let old = m.insert(\"one\", 999);\n"
        "    println!(\"old={:?} cur={:?} contains={}\", old, "
        "m.get(\"one\"), m.contains_key(\"two\"));\n"
        "    let mut n: HashMap<i32, i32> = HashMap::new();\n"
        "    for i in 0..50 { n.insert(i, i * 10); }\n"
        "    let q = 37i32;\n"
        "    println!(\"nlen={} v={:?}\", n.len(), n.get(&q));\n"
        "    n.clear();\n"
        "    println!(\"empty={} len={}\", n.is_empty(), n.len());\n"
        "    let arr = [5, 6, 7];\n"
        "    let mut s = HashMap::new();\n"
        "    s.insert(\"a\", &arr[..]);\n"
        "    match s.get(\"a\") {\n"
        "        Some(v) => println!(\"sl={} {}\", v.len(), v[1]),\n"
        "        None => println!(\"none\"),\n"
        "    }\n"
        "    let r = s.remove(\"a\");\n"
        "    println!(\"removed={:?}\", r.is_some());\n"
        "}\n"
    )
    run_rs(
        src,
        expect_out=(
            "one=Some(111) two=Some(222) three=None len=2\n"
            "old=Some(111) cur=Some(999) contains=true\n"
            "nlen=50 v=Some(370)\n"
            "empty=true len=0\n"
            "sl=3 6\n"
            "removed=true"
        ),
    )


def test_general_nested_const_patterns():
    # Nested const/unit-variant subpatterns must test (not bind or
    # crash): Some(None) vs Some(Some(1)), const NONE/NEW_FALSE fields.
    src = (
        "enum Direction { North, East, South, West }\n"
        "struct NewBool(bool);\n"
        "struct Foo { bar: Option<Direction>, baz: NewBool }\n"
        "const NONE: Option<Direction> = None;\n"
        "const NEW_FALSE: NewBool = NewBool(false);\n"
        "fn main() {\n"
        "    let r = match Some(Some(Direction::North)) {\n"
        "        Some(NONE) => 1,\n"
        "        Some(Some(Direction::North)) => 2,\n"
        "        _ => 9,\n"
        "    };\n"
        "    println!(\"r={}\", r);\n"
        "    let s = match Some(None) {\n"
        "        Some(None) => 1,\n"
        "        _ => 9,\n"
        "    };\n"
        "    println!(\"s={}\", s);\n"
        "    let t = match (Foo { bar: Some(Direction::West), "
        "baz: NewBool(true) }) {\n"
        "        Foo { bar: NONE, baz: NEW_FALSE } => 1,\n"
        "        Foo { bar: _, baz: NEW_FALSE } => 2,\n"
        "        Foo { bar: Some(Direction::West), "
        "baz: NewBool(true) } => 3,\n"
        "        _ => 9,\n"
        "    };\n"
        "    println!(\"t={}\", t);\n"
        "}\n"
    )
    run_rs(src, expect_out="r=2\ns=1\nt=3")


def test_general_arc_box_closure_call():
    # Calling a closure through Arc<Box<closure>>: the Box pointee
    # type is a placeholder (PTR-to-void), so Box::new stores the
    # fat pair (env, fid+1) in the cell and the call recovers the dyn
    # Fn dispatch by signature.
    src = (
        "use std::sync::Arc;\n"
        "fn main() {\n"
        "    let x = 5;\n"
        "    let command = Arc::new(Box::new(|| { x * 2 }));\n"
        "    assert_eq!(command(), 10);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_channel_pairing_order():
    # Two live channels: unifying tx1's element type must retarget
    # rx1 (declared right after tx1), not the newer rx2.
    src = (
        "use std::sync::mpsc::channel;\n"
        "fn main() {\n"
        "    let (tx1, rx1) = channel();\n"
        "    let (tx2, rx2) = channel();\n"
        "    tx1.send(tx2).unwrap();\n"
        "    let tx2 = rx1.recv().unwrap();\n"
        "    tx2.send(10).unwrap();\n"
        "    let i: isize = rx2.recv().unwrap();\n"
        "    assert_eq!(i, 10);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_string_to_string():
    # String::to_string on a String value copies it (the generic
    # to_string intercept must not fall through to the empty string).
    src = (
        "struct S { f0: String, f1: isize }\n"
        "fn main() {\n"
        "    let s = \"Hello, world!\".to_string();\n"
        "    let a = s.to_string();\n"
        "    println!(\"a=[{}] len={}\", a, a.len());\n"
        "    let s = S { f0: s.to_string(), ..S { f0: s, f1: 23 } };\n"
        "    println!(\"f0=[{}] f1={}\", s.f0, s.f1);\n"
        "}\n"
    )
    run_rs(src, expect_out="a=[Hello, world!] len=13\nf0=[Hello, world!] f1=23")


def test_general_where_constructed_subject():
    # `where Option<T>: Foo` bounds are recorded at parse; an
    # unconstrained integer T falls back to i32 (the Result/Option
    # impl set), not the i64 literal placeholder.
    src = (
        "trait Foo { fn foo(&self) -> i32; }\n"
        "impl Foo for Option<i32> { fn foo(&self) -> i32 "
        "{ self.unwrap_or(22) } }\n"
        "impl Foo for Option<u32> { fn foo(&self) -> i32 "
        "{ self.unwrap_or(22) as i32 } }\n"
        "fn check<T>(x: Option<T>) -> (i32, i32) "
        "where Option<T> : Foo {\n"
        "    let y: Option<T> = None;\n"
        "    (x.foo(), y.foo())\n"
        "}\n"
        "fn main() {\n"
        "    assert_eq!(check(Some(23u32)), (23, 22));\n"
        "    assert_eq!(check(Some(23)), (23, 22));\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_generic_closure_ref_param():
    # A closure with a &U parameter invoked from a generic FnMut
    # host: the by-ref argument must pass through as the reference,
    # not be re-wrapped (scalar pointee ids 0 vs -1 broke the
    # passthrough comparisons, yielding pointer-as-value garbage).
    src = (
        "trait to_str { fn to_string_(&self) -> String; }\n"
        "impl to_str for isize { fn to_string_(&self) -> String "
        "{ self.to_string() } }\n"
        "impl to_str for String { fn to_string_(&self) -> String "
        "{ self.clone() } }\n"
        "fn apply<U: to_str, F: FnMut(&U) -> String>(x: &U, "
        "mut f: F) -> String { f(x) }\n"
        "fn apply_vec<T: to_str, F: FnMut(&T) -> String>"
        "(v: &Vec<T>, mut f: F) -> Vec<String> {\n"
        "    let mut out = Vec::new();\n"
        "    for e in v { out.push(f(e)); }\n"
        "    out\n"
        "}\n"
        "fn main() {\n"
        "    println!(\"i={}\", apply(&4isize, |e| e.to_string_()));\n"
        "    println!(\"s={}\", apply(&\"hi\".to_string(), "
        "|e| e.to_string_()));\n"
        "    println!(\"{:?}\", apply_vec(&vec!(4isize, 5isize), "
        "|e| e.to_string_()));\n"
        "}\n"
    )
    run_rs(src, expect_out='i=4\ns=hi\n["4", "5"]')


def test_general_trait_map_method():
    # User trait map<U, F> on Vec<T>: closure params must be seeded
    # from the bound signature even though mono skips map-family
    # Vec receivers, and &() receivers resolve unit impls.
    src = (
        "trait to_str { fn to_string_(&self) -> String; }\n"
        "impl to_str for isize { fn to_string_(&self) -> String "
        "{ self.to_string() } }\n"
        "impl to_str for String { fn to_string_(&self) -> String "
        "{ self.clone() } }\n"
        "impl to_str for () { fn to_string_(&self) -> String "
        "{ \"()\".to_string() } }\n"
        "trait map<T> { fn map<U, F>(&self, f: F) -> Vec<U> "
        "where F: FnMut(&T) -> U; }\n"
        "impl<T> map<T> for Vec<T> {\n"
        "    fn map<U, F>(&self, mut f: F) -> Vec<U> "
        "where F: FnMut(&T) -> U {\n"
        "        let mut r = Vec::new();\n"
        "        for i in self { r.push(f(i)); }\n"
        "        r\n"
        "    }\n"
        "}\n"
        "fn bar<U: to_str, T: map<U>>(x: T) -> Vec<String> {\n"
        "    x.map(|e| e.to_string_())\n"
        "}\n"
        "fn main() {\n"
        "    assert_eq!(bar::<isize, Vec<isize>>(vec!(4, 5)), "
        "[\"4\".to_string(), \"5\".to_string()]);\n"
        "    assert_eq!(bar::<String, Vec<String>>"
        "(vec!(\"x\".to_string(), \"y\".to_string())), "
        "[\"x\".to_string(), \"y\".to_string()]);\n"
        "    assert_eq!(bar::<(), Vec<()>>(vec!(())), "
        "[\"()\".to_string()]);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_trait_method_mut_capture():
    # Trait method on a primitive receiver taking FnMut(usize):
    # the closure's &mut capture must alias the caller's local
    # through the synthesized __cf_cap_ parameter (prefix match is
    # 9 chars), and the generic-param call must resolve directly.
    src = (
        "trait uint_utils { fn multi<F>(&self, f: F) "
        "where F: FnMut(usize); }\n"
        "impl uint_utils for usize {\n"
        "    fn multi<F>(&self, mut f: F) where F: FnMut(usize) {\n"
        "        let mut c = 0_usize;\n"
        "        while c < *self { f(c); c += 1_usize; }\n"
        "    }\n"
        "}\n"
        "fn main() {\n"
        "    let mut x = 0_usize;\n"
        "    10_usize.multi(|_n| x += 2_usize);\n"
        "    assert_eq!(x, 20_usize);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_blanket_impl_str():
    # Blanket impl `impl<T: Eq> Equal for T` on &str/str receivers:
    # slice receivers must resolve generic impls as `str`.
    src = (
        "trait Equal { fn equal(&self, other: &Self) -> bool; }\n"
        "impl<T> Equal for T where T: Eq {\n"
        "    fn equal(&self, other: &T) -> bool { self == other }\n"
        "}\n"
        "fn main() {\n"
        "    assert_eq!(\"hello\".equal(&\"hello\"), true);\n"
        "    assert_eq!(\"hello\".equal(&\"world\"), false);\n"
        "    let a: &str = \"hello\";\n"
        "    assert_eq!(a.equal(&\"hello\"), true);\n"
        "    assert_eq!(3.equal(&3), true);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_user_box_shadow():
    # A user `struct Box` shadows the prelude Box: instances interned
    # from the prelude definition must rebuild against the user
    # definition, and wrapper unwrapping must not steal receivers
    # that have real methods (GetRef::get on the user Box).
    src = (
        "trait GetRef<T> { fn get(&self) -> &T; }\n"
        "#[derive(Copy, Clone)]\n"
        "struct Box<T> { t: T }\n"
        "impl<T: Clone> GetRef<T> for Box<T> {\n"
        "    fn get(&self) -> &T { &self.t }\n"
        "}\n"
        "fn add<G: GetRef<isize>>(g1: G, g2: G) -> isize {\n"
        "    *g1.get() + *g2.get()\n"
        "}\n"
        "fn main() {\n"
        "    let b1 = Box { t: 3isize };\n"
        "    assert_eq!(add(b1, b1), 6);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_generic_ref_arg_binding():
    # Mono param syms must keep the reference: a &usize argument
    # binding T=&usize (not usize) so FnOnce bound-sig seeding
    # patches closure params to &usize.
    src = (
        "fn region_identity(x: &usize) -> &usize { x }\n"
        "fn apply<T, F>(t: T, f: F) -> T where F: FnOnce(T) -> T "
        "{ f(t) }\n"
        "fn parameterized(x: &usize) -> usize {\n"
        "    let z = apply(x, ({|y| region_identity(y)}));\n"
        "    *z\n"
        "}\n"
        "fn main() {\n"
        "    let x = 3;\n"
        "    assert_eq!(parameterized(&x), 3);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_unit_debug_format():
    # Debug/Display of unit values prints () everywhere: direct,
    # in arrays/slices/vecs, in tuples, and nested in Option.
    src = (
        "fn main() {\n"
        "    println!(\"{:?}\", ());\n"
        "    println!(\"{:?}\", [(), ()]);\n"
        "    println!(\"{:?}\", &[(), ()][..]);\n"
        "    println!(\"{:?}\", vec![(), ()]);\n"
        "    println!(\"{:?}\", (1, ()));\n"
        "    println!(\"{:?}\", Some(()));\n"
        "}\n"
    )
    run_rs(
        src,
        expect_out="()\n[(), ()]\n[(), ()]\n[(), ()]\n(1, ())\nSome(())",
    )


_DEREF_COUNTER_PRELUDE = (
    "use std::cell::Cell;\n"
    "use std::ops::{Deref, DerefMut};\n"
    "struct DerefCounter<T> { imm: Cell<usize>, mutc: usize, value: T }\n"
    "impl<T> DerefCounter<T> {\n"
    "    fn new(value: T) -> DerefCounter<T> { DerefCounter { imm: Cell::new(0), mutc: 0, value: value } }\n"
    "    fn counts(&self) -> (usize, usize) { (self.imm.get(), self.mutc) }\n"
    "}\n"
    "impl<T> Deref for DerefCounter<T> {\n"
    "    type Target = T;\n"
    "    fn deref(&self) -> &T { self.imm.set(self.imm.get() + 1); &self.value }\n"
    "}\n"
    "impl<T> DerefMut for DerefCounter<T> {\n"
    "    fn deref_mut(&mut self) -> &mut T { self.mutc += 1; &mut self.value }\n"
    "}\n"
)


def test_general_deref_mut_contexts():
    # Explicit *place derefs choose DerefMut only in mutable place
    # contexts (assignment target, &mut operand, mutating-method
    # receiver through explicit deref); reads/borrows use Deref.
    src = _DEREF_COUNTER_PRELUDE + (
        "fn main() {\n"
        "    let mut n = DerefCounter::new(0);\n"
        "    let _ = *n;\n"
        "    let _ = &*n;\n"
        "    let _ = &mut *n;\n"
        "    *n = 5;\n"
        "    *n -= 3;\n"
        "    println!(\"{:?} {}\", n.counts(), *n);\n"
        "}\n"
    )
    run_rs(src, expect_out="(2, 3) 2")


def test_general_autoderef_field_assign():
    # Field reads, borrows, compound assignment and method calls
    # autoderef through user Deref/DerefMut with correct counts.
    src = _DEREF_COUNTER_PRELUDE + (
        "#[derive(PartialEq, Debug)]\n"
        "struct Point { x: isize, y: isize }\n"
        "impl Point { fn get(&self) -> (isize, isize) { (self.x, self.y) } }\n"
        "fn main() {\n"
        "    let mut p = DerefCounter::new(Point { x: 0, y: 0 });\n"
        "    let _ = p.x;\n"
        "    let _ = &p.x;\n"
        "    let _ = &mut p.y;\n"
        "    p.x += 3;\n"
        "    p.get();\n"
        "    println!(\"{:?}\", p.counts());\n"
        "    assert_eq!(*p, Point { x: 3, y: 0 });\n"
        "}\n"
    )
    run_rs(src, expect_out="(3, 2)")


def test_general_container_through_deref():
    # Prelude container methods (push/len) resolve through user
    # Deref/DerefMut targets, implicit and explicit deref, even
    # when the element type is a placeholder (Vec::new()).
    src = _DEREF_COUNTER_PRELUDE + (
        "fn main() {\n"
        "    let mut v = DerefCounter::new(Vec::new());\n"
        "    v.push(1);\n"
        "    (*v).push(2);\n"
        "    let expected: &[_] = &[1, 2];\n"
        "    println!(\"{:?} {} {}\", v.counts(), (*v).len(), (*v) == expected);\n"
        "}\n"
    )
    run_rs(src, expect_out="(0, 2) 2 true")


def test_general_deref_value_compare():
    # `*place == value` through a custom Deref compares values,
    # not the intermediate &T the desugared call returns.
    src = _DEREF_COUNTER_PRELUDE + (
        "fn main() {\n"
        "    let mut n = DerefCounter::new(2);\n"
        "    assert_eq!(*n, 2);\n"
        "    println!(\"{}\", *n == 2);\n"
        "    println!(\"{}\", *n != 3);\n"
        "}\n"
    )
    run_rs(src, expect_out="true\ntrue")


def test_general_trait_default_tuple_return():
    # Trait default methods returning tuples of the trait parameter
    # ((T, T)) specialize to concrete tuples for generic impls;
    # the unresolved check must recurse into tuple element types.
    src = (
        "trait Getter<T: Clone> {\n"
        "    fn do_get(&self) -> T;\n"
        "    fn do_get2(&self) -> (T, T) { let x = self.do_get(); (x.clone(), x.clone()) }\n"
        "}\n"
        "impl<T: Clone> Getter<T> for Option<T> {\n"
        "    fn do_get(&self) -> T { self.as_ref().unwrap().clone() }\n"
        "}\n"
        "fn main() {\n"
        "    let o = Some(\"hi\".to_string());\n"
        "    let r = o.do_get2();\n"
        "    println!(\"[{}] [{}]\", r.0, r.1);\n"
        "    assert_eq!(3.do_get2(), (3, 3));\n"
        "}\n"
        "impl Getter<isize> for isize { fn do_get(&self) -> isize { *self } }\n"
    )
    run_rs(src, expect_out="[hi] [hi]")


def test_general_vec_connect_join():
    # Vec::connect (and join) build a String by joining elements
    # with a separator, for empty/single/multi-element vecs of
    # String and &str elements.
    src = (
        "fn main() {\n"
        "    let v = vec![\"a\".to_string(), \"bb\".to_string(), \"ccc\".to_string()];\n"
        "    println!(\"[{}]\", v.connect(\"-\"));\n"
        "    let e: Vec<String> = vec![];\n"
        "    println!(\"[{}]\", e.connect(\"-\"));\n"
        "    let o = vec![\"only\".to_string()];\n"
        "    println!(\"[{}]\", o.connect(\"-\"));\n"
        "    let w = vec![\"x\", \"yy\"];\n"
        "    println!(\"[{}]\", w.join(\", \"));\n"
        "}\n"
    )
    run_rs(src, expect_out="[a-bb-ccc]\n[]\n[only]\n[x, yy]")


def test_general_rvalue_temp_receiver_drop():
    # Rvalue temporaries borrowed as method receivers or &T call
    # arguments drop at statement end (exactly once); by-value
    # transfers and let bindings still drop exactly once.
    src = (
        "use std::sync::atomic::{Ordering, AtomicUsize, ATOMIC_USIZE_INIT};\n"
        "struct Noisy(u8);\n"
        "impl Drop for Noisy { fn drop(&mut self) { event(self.0); } }\n"
        "#[derive(Debug)]\n"
        "struct Foo { n0: Noisy, n1: Noisy }\n"
        "impl Foo { fn vals(&self) -> (u8, u8) { (self.n0.0, self.n1.0) } }\n"
        "static LOG: AtomicUsize = ATOMIC_USIZE_INIT;\n"
        "fn event_log() -> usize { LOG.load(Ordering::SeqCst) }\n"
        "fn event(i: u8) { let old = LOG.load(Ordering::SeqCst); LOG.store(old << 4 | i as usize, Ordering::SeqCst); }\n"
        "fn make() -> Foo { Foo { n0: Noisy(3), n1: Noisy(4) } }\n"
        "fn take_ref(f: &Foo) -> (u8, u8) { f.vals() }\n"
        "fn take_val(f: Foo) -> (u8, u8) { f.vals() }\n"
        "fn main() {\n"
        "    make().vals();\n"
        "    println!(\"{:x}\", event_log());\n"
        "    take_ref(&make());\n"
        "    println!(\"{:x}\", event_log());\n"
        "    take_val(make());\n"
        "    println!(\"{:x}\", event_log());\n"
        "    let bound = make();\n"
        "    println!(\"{:x}\", event_log());\n"
        "    drop(bound);\n"
        "    println!(\"{:x}\", event_log());\n"
        "}\n"
    )
    run_rs(src, expect_out="34\n3434\n343434\n343434\n34343434")


def test_general_recv_replays_staged_thread():
    # With deferred thread execution, recv() on an empty channel
    # replays staged spawns from the same function before failing,
    # so producer/consumer patterns without an intervening join work.
    src = (
        "use std::sync::mpsc::channel;\n"
        "fn main() {\n"
        "    let (tx, rx) = channel();\n"
        "    let t = std::thread::spawn(move || { tx.send(42).unwrap(); });\n"
        "    match rx.recv() {\n"
        "        Ok(v) => println!(\"got {}\", v),\n"
        "        Err(_) => println!(\"recv err\"),\n"
        "    }\n"
        "    let _ = t.join();\n"
        "    println!(\"done\");\n"
        "}\n"
    )
    run_rs(src, expect_out="got 42\ndone")


def test_general_fnmut_move_capture_persists():
    # A move closure capturing a mutable variable keeps its own
    # captured state across calls (host variable untouched), both
    # for direct calls and through a generic FnMut host.
    src = (
        "fn apply<F: FnMut() -> i32>(mut f: F) -> i32 { f() + f() }\n"
        "fn main() {\n"
        "    let mut counter = 0;\n"
        "    let v = {\n"
        "        let mut tick = move || { counter += 1; counter };\n"
        "        tick();\n"
        "        tick()\n"
        "    };\n"
        "    println!(\"{} {}\", v, counter);\n"
        "    let mut c = 10;\n"
        "    let mut tick2 = move || { c += 1; c };\n"
        "    println!(\"{} {}\", apply(&mut tick2), c);\n"
        "    let mut x = 0;\n"
        "    let mut inc = || { x += 1; x };\n"
        "    inc();\n"
        "    inc();\n"
        "    println!(\"{}\", x);\n"
        "}\n"
    )
    run_rs(src, expect_out="2 0\n23 10\n2")


def test_general_transmute_ptr_int_address():
    # transmute between a reference and an integer reinterprets
    # the pointer word (address), for concrete and generic by-ref
    # parameters, scalar and record pointees alike.
    src = (
        "use std::mem;\n"
        "fn al_concrete(u: &u64) -> usize { unsafe { mem::transmute(u) } }\n"
        "fn al_generic<A>(u: &A) -> usize { unsafe { mem::transmute(u) } }\n"
        "enum Tag<A, B> { VarA(A), VarB(B) }\n"
        "struct Rec<A, B> { chA: u8, tA: Tag<A, B>, chB: u8, tB: Tag<A, B> }\n"
        "fn main() {\n"
        "    let x = 22u64;\n"
        "    println!(\"{} {}\", al_concrete(&x) % 8, al_generic(&x) % 8);\n"
        "    let r = Rec { chA: 0, tA: Tag::VarA(22u64), chB: 1, tB: Tag::VarB(23u32) };\n"
        "    println!(\"{} {}\", al_generic(&r.tA) % 8, al_generic(&r.tB) % 8);\n"
        "}\n"
    )
    run_rs(src, expect_out="0 0\n0 0")


def test_general_dyn_dst_field_dispatch():
    # Trait-object values stored in DST struct fields: scalar
    # literals coerce to bare dyn values (frame + impl hash), and
    # trait methods named like Cell/atomic intercepts (get) still
    # dispatch through dyn on &dyn pattern bindings.
    src = (
        "trait Get { fn get(&self) -> i32; }\n"
        "impl Get for i32 { fn get(&self) -> i32 { *self } }\n"
        "struct Foo<T: ?Sized> { a: i32, inner: T }\n"
        "fn check(val: &Foo<Get>) {\n"
        "    println!(\"direct {}\", val.inner.get());\n"
        "    match *val {\n"
        "        Foo { a, ref inner } => {\n"
        "            assert_eq!(a, 32);\n"
        "            assert_eq!(inner.get(), 32);\n"
        "        }\n"
        "    }\n"
        "}\n"
        "fn main() {\n"
        "    let foo: &Foo<Get> = &Foo { a: 32, inner: 32 };\n"
        "    check(foo);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="direct 32\nok")


def test_general_generic_copy_slice_elem():
    # Generic copies whose slice/array element type stayed inferred
    # during mono inference get properly typed per-call specialized
    # copies, without poisoning other instantiations sharing the
    # same mono copy name.
    src = (
        "fn show<T: std::fmt::Debug>(obj: T) { println!(\"{:?}\", obj); }\n"
        "fn main() {\n"
        "    let abc = [1, 2, 3];\n"
        "    show(&abc[..]);\n"
        "    show(&[true, false][..]);\n"
        "    show([(), ()]);\n"
        "    show(&abc[..]);\n"
        "}\n"
    )
    run_rs(src, expect_out="[1, 2, 3]\n[true, false]\n[(), ()]\n[1, 2, 3]")


def test_general_vec_lit_elem_unification():
    # Vec literal element types unify across elements: a concrete
    # element type (&i32 from a call) wins over an earlier integer
    # literal element (&1 defaulting to i64), so elements are
    # stored and fetched at the right width.
    src = (
        "fn one() -> i32 { 1 }\n"
        "fn main() {\n"
        "    assert_eq!(vec![&one(), &one(), &2], vec![&1, &1, &(one() + one())]);\n"
        "    assert_eq!(vec![&one(); 2], vec![&1, &one()]);\n"
        "    println!(\"ok {}\", vec![&1, &one()][1]);\n"
        "}\n"
    )
    run_rs(src, expect_out="ok 1")


def test_general_float_lit_bound_inference():
    # A float literal passed to a generic fn whose bound is
    # implemented only by f32 is inferred as f32, not the f64
    # literal default.
    src = (
        "trait Stringify { fn to_string(&self) -> String; }\n"
        "impl Stringify for u32 { fn to_string(&self) -> String { format!(\"u32: {}\", *self) } }\n"
        "impl Stringify for f32 { fn to_string(&self) -> String { format!(\"f32: {}\", *self) } }\n"
        "fn print<T: Stringify>(x: T) -> String { x.to_string() }\n"
        "fn main() {\n"
        "    assert_eq!(&print(5), \"u32: 5\");\n"
        "    assert_eq!(&print(5.0), \"f32: 5\");\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_vec_element_drops():
    # Vec elements drop at scope end (forward order), and a panic
    # mid-construction drops the partial vec in reverse, then the
    # enclosing vecs forward.
    src = (
        "use std::sync::atomic::{AtomicUsize, ATOMIC_USIZE_INIT, Ordering};\n"
        "static LOG: AtomicUsize = ATOMIC_USIZE_INIT;\n"
        "struct D(u8);\n"
        "impl Drop for D {\n"
        "    fn drop(&mut self) {\n"
        "        let old = LOG.load(Ordering::SeqCst);\n"
        "        LOG.compare_and_swap(old, old << 4 | self.0 as usize, Ordering::SeqCst);\n"
        "    }\n"
        "}\n"
        "fn die() -> D { panic!(\"oh no\"); }\n"
        "fn main() {\n"
        "    {\n"
        "        let v = vec![D(1), D(2), D(3)];\n"
        "        assert_eq!(v.len(), 3);\n"
        "    }\n"
        "    assert_eq!(LOG.load(Ordering::SeqCst), 0x123);\n"
        "    let t = std::thread::spawn(|| {\n"
        "        let _v = vec![vec![D(4), D(5)], vec![D(6), die()]];\n"
        "    });\n"
        "    assert!(t.join().is_err());\n"
        "    assert_eq!(LOG.load(Ordering::SeqCst), 0x123645);\n"
        "}\n"
    )
    run_rs(src)


def test_general_small_enum_layout():
    # Payload enums size their discriminant to the variant count
    # (Option<u8> is 2 bytes), payload-free enum values fetch/store
    # at layout width, and nested Option patterns still match.
    src = (
        "use std::mem;\n"
        "enum Direction { North, East, South, West }\n"
        "const NONE: Option<Direction> = None;\n"
        "fn main() {\n"
        "    assert_eq!(mem::size_of::<Option<u8>>(), 2);\n"
        "    assert_eq!(mem::size_of::<Option<i16>>(), 4);\n"
        "    assert_eq!(mem::size_of::<Option<Option<Direction>>>(), 3);\n"
        "    let r = match Some(Some(Direction::North)) {\n"
        "        Some(NONE) => 1,\n"
        "        Some(Some(Direction::North)) => 2,\n"
        "        _ => 4,\n"
        "    };\n"
        "    assert_eq!(r, 2);\n"
        "    static S: Option<u8> = Some(129);\n"
        "    let v: Option<u8> = Some(129);\n"
        "    assert_eq!(S, v);\n"
        "    println!(\"ok {:?}\", Some(Some(Direction::North)));\n"
        "}\n"
    )
    run_rs(src, expect_out="ok Some(Some(North))")


def test_general_option_niche_layout():
    # Option<non-null pointer> packs the discriminant into the
    # pointer word: same size as the pointer, values round-trip.
    src = (
        "use std::mem;\n"
        "fn main() {\n"
        "    assert_eq!(mem::size_of::<Option<&i32>>(), mem::size_of::<&i32>());\n"
        "    assert_eq!(mem::size_of::<Option<Box<i32>>>(), mem::size_of::<usize>());\n"
        "    assert_eq!(mem::size_of::<Option<String>>(), mem::size_of::<String>());\n"
        "    let x = 42;\n"
        "    let o: Option<&i32> = Some(&x);\n"
        "    assert_eq!(o, Some(&x));\n"
        "    assert_eq!(*o.unwrap(), 42);\n"
        "    let n: Option<&i32> = None;\n"
        "    assert!(n.is_none());\n"
        "    assert_eq!(n, None);\n"
        "    let s: Option<String> = Some(\"hi\".to_string());\n"
        "    assert_eq!(s.unwrap().len(), 2);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_as_ref_slice_payload():
    # Option::as_ref on slice payloads yields a usable fat pair:
    # len/index/iterate through unwrap() all see the real slice.
    src = (
        "fn main() {\n"
        "    let words = [\"foo\".to_string(), \"bar\".to_string()];\n"
        "    let ob: Option<&[String]> = Some(&words[..]);\n"
        "    assert_eq!(ob.unwrap()[0], \"foo\");\n"
        "    assert_eq!(ob.as_ref().unwrap()[0], \"foo\");\n"
        "    assert_eq!(ob.as_ref().unwrap()[1], \"bar\");\n"
        "    let r = ob.as_ref().unwrap();\n"
        "    assert_eq!(r[1], \"bar\");\n"
        "    let sl: &[i32] = &[5, 6, 7];\n"
        "    let op: Option<&[i32]> = Some(sl);\n"
        "    assert_eq!(op.as_ref().unwrap()[2], 7);\n"
        "    assert_eq!(op.as_ref().unwrap()[0], 5);\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_unwind_drop_send():
    # A Drop impl that sends on a channel during thread unwinding
    # sees the correct self frame (binding addresses are spilled
    # pre-setjmp so cleanup drops use reloadable addresses).
    src = (
        "use std::sync::mpsc::channel;\n"
        "struct Complainer { tx: std::sync::mpsc::Sender<bool> }\n"
        "impl Drop for Complainer {\n"
        "    fn drop(&mut self) { self.tx.send(true).unwrap(); }\n"
        "}\n"
        "fn f(tx: std::sync::mpsc::Sender<bool>) {\n"
        "    let _c = Complainer { tx: tx };\n"
        "    panic!();\n"
        "}\n"
        "fn main() {\n"
        "    let (tx, rx) = channel();\n"
        "    let t = std::thread::spawn(move || f(tx.clone()));\n"
        "    assert!(rx.recv().unwrap());\n"
        "    assert!(t.join().is_err());\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_unwind_through_drop_free_frame():
    # Panic unwinding must cross frames with no drop glue (which omit
    # the per-frame unwind handler) and still run the enclosing frame's
    # cleanup.
    src = (
        "static mut DROPPED: bool = false;\n"
        "struct Marker;\n"
        "impl Drop for Marker {\n"
        "    fn drop(&mut self) { unsafe { DROPPED = true; } }\n"
        "}\n"
        "fn leaf() { panic!(); }\n"
        "fn middle() { leaf(); }\n"
        "fn guarded() {\n"
        "    let _m = Marker;\n"
        "    middle();\n"
        "}\n"
        "fn main() {\n"
        "    let t = std::thread::spawn(|| guarded());\n"
        "    assert!(t.join().is_err());\n"
        "    assert!(unsafe { DROPPED });\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_closure_env_sizes():
    # Closure types size by their captured environment: by-ref
    # captures are pointer-sized, by-value captures inline, and
    # Option<closure> applies the niche when the first env field
    # is a pointer.
    src = (
        "use std::mem;\n"
        "fn main() {\n"
        "    let a = 10i32;\n"
        "    let b = Some(|| println!(\"{}\", a));\n"
        "    assert_eq!(mem::size_of_val(&b), mem::size_of::<usize>());\n"
        "    let a2 = Box::new(12i32);\n"
        "    let b2 = Some(move || println!(\"{}\", a2));\n"
        "    assert_eq!(mem::size_of_val(&b2), mem::size_of::<Box<i32>>());\n"
        "    let a3 = \"Hello\".to_string();\n"
        "    let b3 = Some(move || println!(\"{}\", a3));\n"
        "    assert_eq!(mem::size_of_val(&b3), mem::size_of::<String>());\n"
        "    let a4 = 14i32;\n"
        "    let b4 = Some(move || println!(\"{}\", a4));\n"
        "    assert_eq!(mem::size_of_val(&b4), mem::size_of::<(i32, i32)>());\n"
        "    println!(\"ok\");\n"
        "}\n"
    )
    run_rs(src, expect_out="ok")


def test_general_string_add():
    # String + String/&str allocate-copy appends, incl. repeated adds on
    # an initially empty String::new() (must print as empty, not (null)).
    src = (
        "fn main() {\n"
        "    let mut s = String::new();\n"
        "    println!(\"[{}]\", s);\n"
        "    s = s + \"| \";\n"
        "    s = s + \"x\";\n"
        "    let t = \"hi\".to_string() + \"!\";\n"
        "    println!(\"{}|{}|{}\", s, t, s.len());\n"
        "}\n"
    )
    run_rs(src, expect_out="[]\n| x|hi!|3")


def test_general_refcell_field_borrow_push():
    # borrow()/borrow_mut() through a &RefCell struct field must reach
    # the same Vec (the __cf_lock_value identity must not be diverted
    # through slice-method lowering for pointer receivers).
    src = (
        "use std::cell::RefCell;\n"
        "struct D<'a> { log: &'a RefCell<Vec<u32>>, uid: u32 }\n"
        "impl<'a> D<'a> {\n"
        "    fn new(log: &'a RefCell<Vec<u32>>, uid: u32) -> D<'a> { D { log: log, uid: uid } }\n"
        "    fn poke(&mut self) { self.log.borrow_mut().push(self.uid); }\n"
        "}\n"
        "fn main() {\n"
        "    let log = RefCell::new(vec![]);\n"
        "    let mut d = D::new(&log, 42);\n"
        "    d.poke();\n"
        "    println!(\"len={} vals={:?}\", log.borrow().len(), &log.borrow()[..]);\n"
        "}\n"
    )
    run_rs(src, expect_out="len=1 vals=[42]")


def test_general_placeholder_vec_index_debug():
    # vec![] filled by pushes through a temporary guard: a later
    # range index through a bound guard must see the pushed elements
    # (placeholder element type refined by the first push).
    src = (
        "use std::cell::RefCell;\n"
        "fn main() {\n"
        "    let log = RefCell::new(vec![]);\n"
        "    log.borrow_mut().push(42u32);\n"
        "    log.borrow_mut().push(7u32);\n"
        "    let b = log.borrow();\n"
        "    let s = &b[..];\n"
        "    println!(\"blen={} slen={} vals={:?}\", b.len(), s.len(), s);\n"
        "    println!(\"inline={:?}\", &log.borrow()[..]);\n"
        "}\n"
    )
    run_rs(src, expect_out="blen=2 slen=2 vals=[42, 7]\ninline=[42, 7]")


def test_general_replace_in_drop_no_double_drop():
    # mem::replace(self, ..) inside Drop: the swapped-out value drops
    # exactly once (statement-end discard must not re-drop match tails).
    src = (
        "use std::mem;\n"
        "struct D(u8);\n"
        "impl Drop for D { fn drop(&mut self) { println!(\"drop D({})\", self.0); } }\n"
        "enum E { A(D, bool), B(D, bool) }\n"
        "impl Drop for E {\n"
        "    fn drop(&mut self) {\n"
        "        match *self {\n"
        "            E::A(ref d, ref flag) => println!(\"E drop A d={} flag={}\", d.0, *flag),\n"
        "            E::B(ref d, ref mut flag) => {\n"
        "                println!(\"E drop B d={} flag={}\", d.0, *flag);\n"
        "                let old_flag = mem::replace(flag, false);\n"
        "                if old_flag { mem::replace(self, E::A(D(99), true)); }\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "}\n"
        "fn main() { let e = E::B(D(5), true); drop(e); println!(\"done\"); }\n"
    )
    run_rs(src, expect_out="E drop B d=5 flag=true\nE drop B d=5 flag=false\ndrop D(5)\ndrop D(99)\ndone")


def test_general_large_static_array_storage():
    # static mut arrays larger than the old 8 KiB cap keep real inline
    # storage: writes persist and reads return the written values.
    src = (
        "static mut A: [i64; 1200] = [0i64; 1200];\n"
        "fn main() {\n"
        "    unsafe { A[0] = 7; A[1199] = 9; }\n"
        "    let x = unsafe { A[0] };\n"
        "    unsafe { println!(\"{} {} {}\", x, A[1199], A[500]); }\n"
        "}\n"
    )
    run_rs(src, expect_out="7 9 0")


def test_general_slice_param_field_assign():
    # a[i].field = v through a &mut [Struct] parameter indexes the slice's
    # data pointer, not its (data, len) descriptor.
    src = (
        "#[derive(Clone, Copy)]\n"
        "struct P { x: i32, y: i32 }\n"
        "fn set(a: &mut [P], i: usize, v: i32) { a[i].x = v; a[i].y = v + 1; }\n"
        "fn main() {\n"
        "    let mut v: Vec<P> = vec![P { x: 0, y: 0 }; 4];\n"
        "    set(&mut v, 2, 5);\n"
        "    println!(\"{} {} {}\", v[0].x, v[2].x, v[2].y);\n"
        "}\n"
    )
    run_rs(src, expect_out="0 5 6")


def test_general_global_array_index_expr():
    # The index expression of a static mut array assignment is type-checked,
    # so a nested static-array read in the index keeps its runtime value.
    src = (
        "static mut COL: [i64; 4] = [0i64; 4];\n"
        "static mut SZ: [i64; 4] = [0i64; 4];\n"
        "fn main() {\n"
        "    unsafe { COL[1] = 3; SZ[(COL[1]) as usize] = 22; }\n"
        "    println!(\"{} {}\", unsafe { SZ[0] }, unsafe { SZ[3] });\n"
        "}\n"
    )
    run_rs(src, expect_out="0 22")


def test_macro_use_chain_in_file_module_with_disabled_cfg():
    # `debug!` expands to `log!(log::debug!(...))`; `log!` then emits a
    # cfg-disabled logging block. The qualified `log::debug!` must not be
    # re-matched against the unrelated bare `debug!` rule on later passes.
    with tempfile.TemporaryDirectory() as tmp:
        files = {
            "main.rs": (
                "#[macro_use]\n"
                "mod macros;\n"
                "mod user;\n"
                "fn main() -> i32 { println!(\"{}\", user::answer()); 0 }\n"
            ),
            "macros.rs": (
                "macro_rules! log {\n"
                "    ($($tt:tt)*) => {\n"
                "        #[cfg(feature = \"logging\")]\n"
                "        { $($tt)* }\n"
                "    }\n"
                "}\n"
                "macro_rules! debug {\n"
                "    ($($tt:tt)*) => { log!(log::debug!($($tt)*)) }\n"
                "}\n"
            ),
            "user.rs": "pub fn answer() -> i32 { debug!(\"disabled\"); 42 }\n",
        }
        for name, body in files.items():
            with open(os.path.join(tmp, name), "w") as f:
                f.write(body)
        result = subprocess.run(
            [CF, os.path.join(tmp, "main.rs")],
            capture_output=True, text=True,
        )
        assert result.returncode == 0, result.stderr
        assert result.stdout.strip() == "42", result.stdout


def main():
    test_macro_use_chain_in_file_module_with_disabled_cfg()
    test_general_large_static_array_storage()
    test_general_slice_param_field_assign()
    test_general_global_array_index_expr()
    test_general_string_add()
    test_general_refcell_field_borrow_push()
    test_general_placeholder_vec_index_debug()
    test_general_replace_in_drop_no_double_drop()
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
    test_matches_macro_guard_binding()
    test_match_ref_subject_binds_reference()
    test_self_method_call_with_self_field_argument()
    test_closure_captures_enum_struct_variant_field()
    test_closure_captures_local_const()
    test_shared_pointer_associated_value()
    test_dyn_trait_path_uses_resolved_module_name()
    test_match_binding_preserves_mutable_reference()
    test_closure_captures_if_let_binding()
    test_nested_fn_same_name_distinct_arities()
    test_nested_generic_fn_in_generic_impl_method()
    test_local_import_struct_constructors()
    test_box_field_autoderef()
    test_let_struct_pattern_mut_shorthand()
    test_for_loop_iter_expr_evaluated_once()
    test_primitive_to_ne_bytes_method()
    test_generic_option_distinct_tuple_arities()
    test_generic_closure_capture_shadows_host_param_name()
    test_forward_const_generic_struct_instance()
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
    test_raw_string_active_extern_block_and_use_crate_group()
    test_cfg_if_and_extern_macro_shims()
    test_cfg_skip_and_extern_crate()
    test_core_mem_ptr_marker_cmp()
    test_associated_types()
    test_operator_traits()
    test_slice_or_range_patterns()
    test_opt_in_alloc_and_drop()
    test_lifetime_syntax_erasure()
    test_array_trait_impl_parse()
    test_macro_rules_nested_parens()
    test_derive_default_and_default_expr()
    test_contextual_bare_option_result_variants()
    test_std_mem_cmp_ptr_prelude_aliases()
    test_generic_default_call_and_nested_block_use()
    test_derive_clone_structs_and_enums()
    test_forward_declared_struct_and_enum_types()
    test_structural_equality_structs_tuples_arrays_enums()
    test_option_result_and_is_ok_and_unwrap_err()
    test_struct_let_patterns_and_let_else()
    test_if_let_and_while_let_nested_struct_patterns()
    test_concat_and_repetition_macro_rules()
    test_struct_enum_variants_and_patterns()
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
    test_dyn_trait_dispatch()
    test_local_grouped_nested_use_imports()
    test_dyn_trait_supertrait_method()
    test_shared_cfrt_core_from_rust()
    test_async_await_eager()
    test_future_poll_fn_eager()
    test_transmute_reference_target_type()
    test_synthetic_container_lowering_placeholders()
    test_std_io_stream_handles()
    test_closure_reborrows_captured_self()
    test_iterator_index_adapter_placeholder()
    test_qualified_array_try_from()
    test_any_dyn_methods()
    test_associated_default_used_as_value()
    test_with_layout_style_props_fields()
    test_if_let_slice_pattern_from_vec_as_slice()
    test_large_tuple_destructuring()
    test_include_macro()
    test_str_slice_type()
    test_enum_variant_use_alias()
    test_unicode_char_escape()
    test_bitflags_expansion()
    test_default_generic_type_param()
    test_option_take_and_if_let_infer()
    test_macro_doc_rep_and_blanket_impl()
    test_option_combinators_and_contextual_return()
    test_option_result_full_combinators()
    test_capturing_option_result_combinators()
    test_impl_iterator_2d_tables_and_matches_alternation()
    test_box_dyn_trait_coercion()
    test_generic_trait_impl_and_box_from_raw()
    test_char_indices_and_iterator_adapters()
    test_unsafe_expression_blocks()
    test_iter_mut_loop_binding_is_reborrowed_reference()
    test_local_use_imports_unqualified_function()
    test_glob_variant_pattern_shadows_type_import()
    test_test_attribute_functions_skipped_in_normal_build()
    test_primitive_max_min_value_calls()
    test_primitive_associated_fn_as_value()
    test_mut_binding_in_enum_variant_pattern()
    test_manual_copy_impl_moves()
    test_generic_manual_copy_impl_moves()
    test_struct_deref_field_access()
    test_static_mut_assignment()
    test_closure_captures_assignment_target()
    test_loop_definite_initialization_before_break()
    test_core_hint_imported_calls()
    test_extern_static_declaration()
    test_fn_pointer_type_in_let_annotation()
    test_primitive_char_unicode_version_const()
    test_new_key_type_expands_copy_key()
    test_at_pattern_binds_whole_value()
    test_closure_capture_tuple_and_nested_block()
    test_rust_shim_registry_inventory()
    test_rust_shim_registry_and_strict_mode()
    test_general_layout_intrinsics()
    test_general_qualified_assoc_type()
    test_general_borrow_of_rvalue_and_ref_patterns()
    test_general_reference_equality()
    test_general_methods_on_vec_reference()
    test_general_to_string_primitives()
    test_general_str_slice_view()
    test_general_operator_trait_methods()
    test_general_unit_comparisons()
    test_general_tuple_pattern_modifiers()
    test_general_slice_mutation_and_vec_coercion()
    test_general_glob_variants_nested_types_dyn()
    test_general_string_len()
    test_general_const_nested_fields()
    test_general_cell_get_set()
    test_general_assoc_return_and_alias_dispatch()
    test_general_static_slice_storage()
    test_general_assoc_binding_inference()
    test_general_cross_instance_enum_eq()
    test_general_iterator_next_back()
    test_general_mut_slice_field_assign()
    test_general_ref_pattern_bindings()
    test_general_user_eq_partial_cmp_ops()
    test_general_enumerate_items()
    test_general_qualified_assoc_calls()
    test_general_trait_param_assoc_in_defaults()
    test_general_blanket_impl_where_bound()
    test_general_fn_sharing_struct_name()
    test_general_numeric_field_patterns()
    test_general_prelude_type_shadowing()
    test_general_generic_fn_as_value()
    test_general_closure_capture_name_collision()
    test_general_generic_slice_params()
    test_general_bound_closure_capture_persists()
    test_general_blanket_impl_methods()
    test_general_generic_enum_struct_variants()
    test_general_borrow_of_payload_free_enum_rvalue()
    test_general_ref_enum_patterns()
    test_general_mutable_closure_capture()
    test_general_enum_ctor_fn_value()
    test_general_vec_clone_and_borrow_call()
    test_general_const_patterns_and_block_closures()
    test_general_float_abs_and_const_eval()
    test_general_box_and_raw_ptr_equality()
    test_general_ptr_null_and_prim_operator()
    test_general_index_through_refs()
    test_general_format_and_concat_macros()
    test_general_generic_fn_item_const()
    test_general_atomics_and_static_storage()
    test_general_mpsc_and_blanket_traits()
    test_general_pattern_ranges_and_negatives()
    test_general_qualified_hrtb_types()
    test_general_raw_strings_and_blocks()
    test_general_enum_discriminants()
    test_general_repr_packed()
    test_general_array_element_conversion()
    test_general_borrow_tuple_field()
    test_general_fat_pointers()
    test_general_repr_layout_and_validation()
    test_general_enum_variant_turbofish()
    test_general_assoc_enum_payload_inference()
    test_general_const_borrow_after_local()
    test_general_tuple_trait_impl()
    test_general_generic_method_on_generic_impl()
    test_general_enum_equality_payload_guard()
    test_general_capture_through_println()
    test_general_ref_pattern_array_binding()
    test_general_macro_mixed_pattern_matching()
    test_general_ref_to_array_generic_param()
    test_general_generic_call_refinement_through_vec_param()
    test_general_debug_format_dispatch()
    test_general_thread_spawn_join()
    test_general_array_box_scope_drops()
    test_general_panic_array_prefix_cleanup()
    test_general_enum_discr_sizing()
    test_general_float_consts_and_methods()
    test_general_derive_debug_and_float_to_string()
    test_general_pattern_and_hygiene_parse_edges()
    test_general_absolute_use_and_misc_parse_edges()
    test_general_trait_object_and_unnamed_param_parse()
    test_general_str_slice_compare_and_debug()
    test_general_closure_pattern_params_and_swap()
    test_general_named_format_args()
    test_general_cross_type_eq_and_nested_closure_generic()
    test_general_range_collect_and_split_whitespace()
    test_general_block_level_mod_and_qualified_trait_path()
    test_general_leading_coloncolon_and_pattern_edges()
    test_general_range_patterns()
    test_general_env_vars()
    test_general_vec_iter_adapters()
    test_general_string_split_whitespace()
    test_general_boxed_slice()
    test_general_cmp_ordering_and_multi_payload_variants()
    test_general_iflet_else_chain()
    test_general_bare_fn_trait_ref_types()
    test_general_borrow_of_slice_value()
    test_general_vec_unit_elems()
    test_general_generic_struct_lit_inference()
    test_general_write_macro_and_blanket_debug()
    test_general_box_slice_deref()
    test_general_box_slice_in_struct_deref()
    test_general_utf8_bom()
    test_general_where_predicate_types()
    test_general_type_arg_trailing_comma_ge()
    test_general_ref_param_and_turbofish_pattern()
    test_general_loop_exprs_and_alias_where()
    test_general_closure_struct_pattern_param()
    test_general_match_block_arms_and_shadowed_struct_lit()
    test_general_mid_path_turbofish()
    test_general_const_struct_variant_and_local_alias()
    test_general_deferred_tuple_let()
    test_general_never_expressions_as_values()
    test_general_tuple_lit_generic_inference()
    test_general_capture_forwarding_name_collision()
    test_general_closure_ref_pattern_param()
    test_general_default_type_param_tuple()
    test_general_ref_target_trait_impl()
    test_general_transmuted_enum_fn_ptr()
    test_general_closure_let_shadows_prior_local()
    test_general_blanket_impl_fn_ptr_receiver()
    test_general_dst_struct_and_raw_ptrs()
    test_general_generic_impl_method_ref_return()
    test_general_vec_index_assign()
    test_general_qualified_generic_trait_call()
    test_general_vec_swap_and_ranges()
    test_general_transmute_array_length()
    test_general_narrow_arith_and_signed_const_shift()
    test_general_trait_qualified_assoc_dispatch()
    test_general_move_closure_captures_by_value()
    test_general_string_line_continuation()
    test_general_deref_string_slice_compare()
    test_general_bound_return_payload_binding()
    test_general_macro_let_hygiene()
    test_general_placeholder_vec_push()
    test_general_dyn_fn_dispatch_and_bound_inference()
    test_general_dyn_trait_satisfies_bounds()
    test_general_range_values_equality()
    test_general_absolute_path_and_fn_impl()
    test_general_macro_ty_fragment_generics()
    test_general_glob_reexport_variant_path()
    test_general_str_contains_and_tuple_debug()
    test_general_operator_overload_by_rhs_type()
    test_general_generic_struct_manual_debug()
    test_general_derefmut_assignment()
    test_general_ref_slice_trait_impl()
    test_general_iter_fold_sum_accumulator()
    test_general_vec_lit_in_instantiated_closure()
    test_general_ref_receiver_methods_and_format()
    test_general_deref_target_inference()
    test_general_int_literal_dyn_coercion()
    test_general_module_and_type_same_name()
    test_general_process_command_and_env_args()
    test_general_nested_generic_closure_calls()
    test_general_ref_pattern_binding_address_semantics()
    test_general_trait_default_generic_method_bound_subst()
    test_general_channel_send_infers_element_type()
    test_general_fold_deref_pattern_let_type()
    test_general_vec_autoderef_slice_trait_impl()
    test_general_collect_into_option_vec()
    test_general_display_format_dispatch()
    test_general_process_exit_and_status_code()
    test_general_result_eq_unresolved_payload_and_slice_alias()
    test_general_box_dyn_fn_call()
    test_general_channel_turbofish_element_type()
    test_general_box_fn_array_and_closure_ret_fallback()
    test_general_format_large_output()
    test_general_or_pattern_bindings()
    test_general_str_parse_int()
    test_general_string_bytes_iter()
    test_general_string_from()
    test_general_string_embedded_nul()
    test_general_cell_new_none_contextual()
    test_general_print_single_eval()
    test_general_iter_min_max()
    test_general_dyn_iterator()
    test_general_exit_status_code()
    test_general_generic_fn_string_arg()
    test_general_digit_sum_blanket()
    test_general_slice_temp_drops()
    test_general_struct_field_drops()
    test_general_static_mut_fold()
    test_general_ref_numeric_width_eq()
    test_general_never_arm_init()
    test_general_unit_trait_impl()
    test_general_dyn_trait_object_calls()
    test_general_dyn_fnmut_ref_arg()
    test_general_multidispatch_get()
    test_general_dyn_generic_trait_ref_arg()
    test_general_borrow_deref_string_pattern()
    test_general_const_str_pattern()
    test_general_struct_update_drops()
    test_general_tuple_pattern_drop_count()
    test_general_blanket_impl_primitive_receiver()
    test_general_module_path_macro()
    test_general_trait_method_value_dispatch()
    test_general_deferred_method_resolution()
    test_general_deep_recursion_frame_size()
    test_general_lifetime_field_deref()
    test_general_static_fn_pointer_assign()
    test_general_tuple_eq_mixed_widths()
    test_general_drop_statement_and_match_order()
    test_general_line_column_macros()
    test_general_glob_variant_imports()
    test_general_fn_local_import_calls()
    test_general_const_patterns_struct_enum()
    test_general_one_tuple_type()
    test_general_cfg_on_macro_rules()
    test_general_macro_body_comments_and_nested()
    test_general_drop_exactly_once_moves()
    test_general_channel_unit_payload()
    test_general_thread_spawn_deferred()
    test_general_unit_receiver_trait_methods()
    test_general_borrow_mut_temporary()
    test_general_fn_local_static_mut_and_diverging_loop()
    test_general_debug_format_many_slots()
    test_general_fn_local_trait_and_blanket_dyn_cast()
    test_general_macro_brace_invocation()
    test_general_dyn_write_not_fd_intercept()
    test_general_bare_transmute_import()
    test_general_inherent_dyn_impl_parse()
    test_general_default_ufcs_fn_local_import()
    test_general_placeholder_vec_annotation()
    test_general_generic_slice_arg_from_vec()
    test_general_float_parse()
    test_general_fn_local_const_discriminant()
    test_general_const_field_array_lengths()
    test_general_module_const_discriminant()
    test_general_ref_pattern_unsized()
    test_general_bound_solving()
    test_general_plain_const_pattern_value()
    test_general_hashmap_basics()
    test_general_nested_const_patterns()
    test_general_arc_box_closure_call()
    test_general_channel_pairing_order()
    test_general_string_to_string()
    test_general_where_constructed_subject()
    test_general_generic_closure_ref_param()
    test_general_trait_map_method()
    test_general_trait_method_mut_capture()
    test_general_blanket_impl_str()
    test_general_user_box_shadow()
    test_general_generic_ref_arg_binding()
    test_general_unit_debug_format()
    test_general_deref_mut_contexts()
    test_general_autoderef_field_assign()
    test_general_container_through_deref()
    test_general_deref_value_compare()
    test_general_trait_default_tuple_return()
    test_general_vec_connect_join()
    test_general_rvalue_temp_receiver_drop()
    test_general_recv_replays_staged_thread()
    test_general_fnmut_move_capture_persists()
    test_general_transmute_ptr_int_address()
    test_general_dyn_dst_field_dispatch()
    test_general_generic_copy_slice_elem()
    test_general_vec_lit_elem_unification()
    test_general_float_lit_bound_inference()
    test_general_vec_element_drops()
    test_general_small_enum_layout()
    test_general_option_niche_layout()
    test_general_as_ref_slice_payload()
    test_general_unwind_drop_send()
    test_general_unwind_through_drop_free_frame()
    test_general_closure_env_sizes()
    test_general_struct_update_eval_order()
    test_general_ref_string_slice_eq()
    test_general_dyn_field_assoc_call()
    test_general_enum_discriminant_order()
    test_general_unicode_escape_literals()
    test_primitive_intrinsic_path_and_trait_impl()
    test_primitive_checked_overflow_is_none()
    test_std_layout_size_align_shim()
    test_glob_import_enum_variant_resolution()
    test_nonnull_as_ptr_mutable()
    test_leading_core_path_call()
    test_c_abi_type_aliases_and_duration_micros()
    test_diagnostics()
    test_integer_range_updates()
    test_direct_ir()
    test_verilog()
    print("microrust/rust Tiers 1-22: all tests passed")


if __name__ == "__main__":
    main()
