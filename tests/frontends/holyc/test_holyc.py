#!/usr/bin/env python3
"""HolyC through the CLI, host compile-time JIT and library API."""
import ctypes
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[3]
CF = ROOT / "cfabric"
EXAMPLES = ROOT / "examples" / "holyc"


def run(*args, expected="", status=0):
    proc = subprocess.run(args, text=True, capture_output=True, timeout=15)
    assert (proc.returncode, proc.stdout) == (status, expected), (args, proc)
    return proc.stderr


def inline(source, *opts, **kwargs):
    return run(CF, "--lang=holyc", *opts, "-e", source, **kwargs)


def test_language(tmp):
    run(CF, EXAMPLES / "hello.HC", expected="Hello World!\n")
    run(CF, EXAMPLES / "hello.HC", "Terry", expected="Hello Terry!\n")
    run(CF, "--lang=hc", "-e", "return 42;", status=42)
    inline(r'''
        I64 Fib(I64 n) { if (n < 2) return n; return Fib(n-1) + Fib(n-2); }
        I64 Add(I64 a=1, I64 b, I64 c=3) { return a+b+c; }
        I64 i=3;
        if (1 < i++ < 10 && !(0 && i++))
            "%d %d %d %d %.2f\n", Fib(10), Add(,2), i, 1 << 2 * 3, 2`3;
    ''', expected="55 6 4 12 8.00\n")
    inline(r'''
        class Point { I64 x; };
        class Pair : Point { U8 y; };
        I64 Apply(I64 (*cb)(Pair *), Pair *p) { return cb(p); }
        I64 Sum(Pair *p) { return p->x + p->y; }
        Pair a[2];
        a[1].x = 40;
        a[1].y = 258;
        switch (Apply(&Sum, a + 1)) {
            case 41...43: "%d %d %c\n", a[1].y, offset(Pair.y), 'OK'; break;
            default: return 1;
        }
    ''', expected="2 8 OK\n")
    inline(r'''
        F64 Total(...) {
            I64 i;
            F64 s = 0.0;
            for (i = 0; i < argc; i++) s += argv[i](F64);
            return s;
        }
        U8 *s = MStrPrint("%04X %.2f", 255, Total(1.25, 2.5));
        "%s %d\n", s, StrLen(s);
        Free(s);
    ''', expected="00FF 3.75 9\n")
    inline(r'''
        class P { U8 x; $$ = $$ + 3; I64 y; };
        U8 *here = $$;
        "%d %d %d\n", offset(P.y), sizeof(P), here != NULL;
    ''', expected="4 12 1\n")
    inline(r'''
        #ifdef IS_RISCV
        return 0;
        #else
        U8 field[2];
        if (LBts(field, 9) || !LBtr(field, 9) || LBtc(field, 9)) return 1;
        if (!LBEqu(field, 9, FALSE) || field[1]) return 2;
        #endif
    ''')
    # The optimizer may turn this short circuit into a mux with a true
    # fallback, then split it back into two branches.
    inline(r'''
        I64 Count(I64 a, I64 b, I64 c) {
            I64 i = 0;
            for (;;) {
                if (a >= b || !c) break;
                i++;
                if (i == 2) break;
            }
            return i;
        }
        "%d %d %d %d\n", Count(1,2,1), Count(2,1,1), Count(2,2,1), Count(1,2,0);
    ''', expected="2 0 0 0\n")
    (tmp / "inc").mkdir()
    (tmp / "inc" / "value.HH").write_text("#define ANSWER (FACTOR * 7)\n")
    source = tmp / "answer.hc"
    source.write_text('#include "value.HH"\nreturn ANSWER;\n')
    run(CF, "-I", tmp / "inc", "-DFACTOR=6", source, status=42)
    source.write_text("I64 x = 1;\nNotDeclared;\n")
    err = run(CF, source, status=1)
    assert f"{source}:2: holyc:" in err and "NotDeclared" in err, err


def test_parser(tmp):
    # This layout used to exhaust the 32 MiB arena. Constant bounds exercise
    # the token and expression trees without generating a large IR program.
    layout = tmp / "layout.HC"
    fields = "".join(f"U8 row{i}[1 + 2 * 3];\n" for i in range(14000))
    layout.write_text('class Data {\n' + fields + '};\n"%d\\n", sizeof(Data);\n')
    run(CF, layout, expected="98000\n")

    # The preprocessor compares left to right. Program comparisons chain.
    inline(r'''
        #define K (2 + 5 & 3)
        #if !defined(K) || K != 3 || !(3 < 2 < 1) || 2 * 3 << 1 != 12
        Invalid;
        #endif
        I64 i = 3, a = 0, b = 0;
        if (3 < 2 < 1 || !(5 >= i++ > 1) || i != 4) return 1;
        if (5 < i++ < ++b || i != 5 || b != 0) return 2;
        a = b = 8;
        a <<= 2; a >>= 1; a /= 2; a *= 5; a %= 9;
        a |= 2; a &= 7; a ^= 3; a -= 1;
        I64 values[] = {7, 8};
        values[b++ - 8] += a;
        "%d %d %d %d %d\n", values[0], b, K, 1 || 1 ^^ 1, 16 / 4 / 2;
    ''', expected="11 9 3 1 2\n")
    # Defaults are shared across calls. Their argument list links must not be.
    inline(r'''
        I64 Digits(I64 a=1, I64 b=2, I64 c=3) { return a*100+b*10+c; }
        Digits *ptr = &Digits;
        I64 x = 7, *p = &x, y = 9;
        I64 F(I64 x) {
            { I64 x = 3, Digits = 4; if (x + Digits != 7) return 0; }
            return Digits(,x,);
        }
        "%d %d %d %d %d %d\n", F(4), Digits(,5), Digits(), Digits(6,,7),
            ptr(8,9,0), *p + y;
    ''', expected="143 153 123 627 890 16\n")
    inline(r'''
        for (I64 i = 0; i < 6; i++) switch (i) {
            case 0: "0";
            start: "[";
                case 1: "A"; break;
                case 2: "B"; break;
            end: "]"; break;
            start: "(";
                case 3: "C"; break;
                case 4: "D"; break;
            end: ")"; break;
            default: "!";
        }
    ''', expected="0[A][A][B](C)(D)!")
    # Hints apply to one expansion, even through an empty macro.
    inline(r'''
        #define BYTE U8
        #define EMPTY
        /* @bits=4 */ BYTE x = 31;
        /* @bits=3 */ EMPTY BYTE y = 31;
        BYTE z = 31;
        "%d %d %d\n", x, y, z;
    ''', expected="15 7 31\n")
    # Rewriting the spelling of + to * must affect operator selection.
    inline(r'''
        #define N 12
        #define N 17
        #undef N
        #ifdef N
        Invalid;
        #endif
        #define N 3
        #define TWICE (N + N)
        #if defined N && TWICE == 6
        I64 value = TWICE;
        #endif
        #exe { Token *t = ExeStream(); t = t->next->next; t->str = t->next->next->str; }
        return value + 7 * 1;
    ''', status=42)
    for source, msg in [
        ("I64 F(I64 n) { return n; } auto p = &F; p();", "too few arguments"),
        ("I64 F(I64 n) { return n; } auto p = &F; p(1,2);", "too many arguments"),
        ("I64 F(I64 n=1) { return n; } auto p = &F; p(,);", "require a direct call"),
        ("I64 F(I64 n) { return n; } F();", "missing argument"),
        ("U0 F(...) {} F(1,);", "empty variadic argument"),
        ("I64 F(I64); I64 F(U8 n) { return n; }", "conflicting declaration"),
        ("I64 F() { return argc; }", "undefined symbol"),
    ]:
        err = inline(source, status=1)
        assert msg in err, (source, err)


def test_examples(tmp):
    mean = "Mean of valid readings: 10.75\n"
    side = "Side: 9.0 (F32, 4 bytes)\n"
    standard = [
        ("grades", [], "Ada A B A\nSam C D F (Score out of range)\n"),
        ("readings", [], mean),
        ("transpose", [], "  1  4\n  2  5\n  3  6\n"),
    ]
    extensions = [
        ("initials", ["holy", "", "code"], "HC\n"),
        ("mode", [], "Running in the JIT\n" + side),
        ("palette", [], "#183060 -> #E7CF9F\n#FF8000 -> #007FFF\n#00C0A0 -> #FF3F5F\n"),
        ("primes", [], "Primes: 2 3 5 7 11 13 17 19 23 29\n"),
        ("readings", [], mean),
    ]
    for folder, flag, cases in [
        ("standard", "-std=holyc", standard),
        ("extensions", "-std=holyc-lang", extensions),
    ]:
        for name, args, output in cases:
            source = EXAMPLES / folder / (name + ".HC")
            run(CF, flag, source, *args, expected=output)
            run(CF, flag, "--exe", "-o", tmp / name, source)
            native = "Compiled ahead of time\n" + side if name == "mode" else output
            run(tmp / name, *args, expected=native)
            if folder == "extensions":
                assert "requires -std=holyc-lang" in run(CF, "-std=holyc", source, status=1)


def test_dialects(tmp):
    core, extended = "-std=holyc", "-std=holyc-lang"
    source = r'''
        /* @align */ class C { U8 x; I64 y; };
        #ifdef __HOLYC_LANG__
        auto n = sizeof(C);
        I32 Main() { return n; }
        #else
        #if defined(__HCC_JIT__) || defined(__HCC_AOT__)
        Invalid;
        #endif
        I64 auto = 1, continue = 2, F32 = 3;
        I64 typeof(I64 x) { return x; }
        return typeof(auto + continue + F32) + sizeof(C);
        #endif
    '''
    inline(source, extended, core, status=15)
    inline(source, core, extended, status=16)
    inline("I32 Main() { return 7; }", core)
    inline("I32 Main() { return 7; } return Main;", core, status=7)
    inline('class IntVec { I64 n; }; IntVec v = {42}; return v.n;', core, status=42)
    inline('#exe { StreamPrint("return 42;"); }', core, status=42)
    for src in [
        "auto n = 1;", "F32 x;", "typeof(1);", "alignof(I64);",
        "while (0) continue;", "I64 a[2]; for (I64 x : a) ;",
        "if (I64 x = 1) ;", "if (1; 0) ;", 'extern "c" I32 puts(U8 *);',
        "class C { I64 x; }; U0 F(C x) {}", "class C {}; U0 (*f)(C);",
        "#ifjit\n#endif", "#ifaot\n#endif", "#if 0\n#elif 1\n#endif",
        "#if 1\n#elif 0\n#endif", "#exe { auto n = 1; }",
        '#exe { StreamPrint("auto n = 1;"); }',
    ]:
        assert "requires -std=holyc-lang" in inline(src, core, status=1), src
    (tmp / "extra.HH").write_text("auto x = 42;")
    err = inline('#include "extra.HH"', core, "-I", tmp, status=1)
    assert "extra.HH:1" in err and "requires -std=holyc-lang" in err, err
    inline('#include "extra.HH"\nreturn x;', extended, "-I", tmp, status=42)


def test_holyc_lang(tmp):
    modes = r'''
        #ifjit
        #ifaot
        Invalid;
        #endif
        #ifdef __HCC_JIT__
        return 11;
        #endif
        #else
        #ifaot
        #ifdef __HCC_AOT__
        return 22;
        #endif
        #endif
        #endif
    '''
    inline(modes, status=11)
    run(CF, "--exe", "-o", tmp / "modes", "--lang=hc", "-e", modes)
    run(tmp / "modes", status=22)
    inline(r'''
        #define SIX (2 * \
                     3)
        #if 0
        #ifaot
        Invalid;
        #endif
        #elif defined(SIX) && \
              SIX == 6
        return SIX * 7;
        #elif 1 / 0
        Invalid;
        #else
        Invalid;
        #endif
    ''', status=42)
    inline(r'''
        auto x = 1, y = 2.5;
        I32 Narrow() { x++; return 0; }
        U8 bytes[] = "ab" "c";
        I16 table[][2] = {{1,2},{3,4}};
        "%s %s %s %s %s %s\n", typeof(x++), typeof(y), typeof(Narrow()),
            typeof(&x), typeof(U8 **), typeof("ok");
        "%d %d %d %d %d %d\n", alignof(F32), alignof(table), sizeof(bytes),
            sizeof(table[0]), sizeof("a\0b"), x;
    ''', expected="I64 F64 I32 I64 * U8 ** U8[3]\n4 2 4 4 4 1\n")
    inline(r'''
        I64 n = 0;
        I32 Main() {
            if (auto n = 4; I64 product = n * 2; product == 8) n++;
            if (U8 x = 256) return 1; else if (x != 0) return 2;
            if (n != 0) return 3;
            do { if (++n < 3) continue; n += 3; } while (n < 3);
            while (n < 9) { n++; if (n == 7) continue; n++; }
            for (auto i = 0; i < 5; i++) {
                switch (i) { case 2: continue; default: break; }
                n++;
            }
            return n;
        }
    ''', status=13)
    inline(r'''
        U0 Main() { "once\n"; }
        Main;
    ''', expected="once\n")
    inline(r'''
        class Row { I64 size; I32 *entries; };
        I32 items[] = {2,3,7,9};
        Row row = {4, items};
        I64 calls = 0;
        auto Next() { calls++; return &row; }
        I64 sum = 0;
        for (auto item : Next()) {
            if (item == 3) continue;
            if (item == 9) break;
            sum += item;
        }
        for (I32 *p = items; p < items + 2; p++) sum += *p;
        "%d %d\n", calls, sum;
    ''', expected="1 14\n")
    inline(r'''
        auto ints = IntVecNew(0), floats = FloatVecNew(1), ptrs = PtrVecNew(1);
        for (auto i = 1; i <= 8; i++) IntVecPush(ints, i);
        for (auto x : ints) FloatVecPush(floats, x * 0.5);
        PtrVecPush(ptrs, floats);
        F64 sum = 0;
        for (FloatVec *v : ptrs) for (auto f : v) sum += f;
        "%d %.1f\n", ints->size, sum;
        IntVecRelease(ints);
        FloatVecRelease(floats);
        PtrVecRelease(ptrs);
    ''', expected="8 18.0\n")
    inline(r'''
        class Point { F32 x, y; };
        Point Move(Point p, F32 dx) { p.x += dx; return p; }
        Point p = {1.5, 2.5};
        auto fn = &Move;
        auto q = fn(p, 2);
        F32 f = 16777217.0;
        "%s %d %.1f %.1f %.1f\n", typeof(q), sizeof(p), p.x, q.x, f;
    ''', expected="Point 8 1.5 3.5 16777216.0\n")
    inline(r'''
        U64 count = 1;
        I64 n = -8;
        "%ld %lld\n", n >> count, ~count >> 63;
    ''', expected="-4 1\n")
    for source, msg in [
        ("#define ADD(a,b) a+b\n", "function-like macros"),
        ("auto a;", "initializer"),
        ("auto F();", "requires a definition"),
        ("auto F() { return F(); }", "return type"),
        ("I64 a[];", "requires an initializer"),
        ("I64 a[2][] = {};", "array bound"),
        ("I64 a[][1] = {{1,2}};", "too many array"),
        ("class C { I64 x; }; C c = {1,2};", "too many class"),
        ("I64 n; for (auto x : n) ;", "range requires"),
        ("class C { I64 size; }; C c; for (auto x : c) ;", "entries"),
        ("if (I64 a = 1) ; a++;", "undefined symbol"),
        ("continue;", "outside of a loop"),
        ('extern "rust" U0 F();', 'expected "c"'),
        ('class C { I64 x; }; extern "c" U0 F(C c);', "by pointer"),
    ]:
        err = inline(source, status=1)
        assert msg in err, (source, err)


def test_exceptions():
    inline(r'''
        U0 Risky(I64 n) {
            if (n) Risky(n-1);
            else throw('Deep');
        }
        U0 Invoke(U0 (*fn)(I64)) { fn(2); }
        try {
            try { Invoke(&Risky); return 1; }
            catch { PutExcept(FALSE); }
            return 2;
        } catch {
            "caught %c\n", Fs->except_ch;
            Fs->catch_except = TRUE;
        }
        try { throw(42); } catch { PutExcept; }
    ''', expected="Except:Deep\ncaught Deep\nExcept:*\n")
    assert "Unhandled Exception 'Oops'" in inline("throw('Oops');", status=1)
    assert "Unhandled Exception 'Oops'" in inline("#exe { throw('Oops'); }", status=1)


def test_exe(tmp):
    expected = "".join(f"{i} squared is {i*i}\n" for i in range(6))
    run(CF, EXAMPLES / "squares.HC", expected=expected)
    inline(r'''
        "startup\n";
        #exe { StreamPrint("#define ANSWER %d", 3*14); }
        I64 Get() {
            #exe { StreamPrint("return %d;", ANSWER); }
        }
        #exe { Token *t = ExeStream(); t->next->next->next->ival *= 2; }
        I64 x = 21;
        "%d %d\n", x, Get;
    ''', expected="startup\n42 42\n")
    run(CF, "--lang=holyc", "--emit-only", "-e",
        '#exe { "compile-time\\n"; }\n"runtime\\n";', expected="compile-time\n")
    native = tmp / "squares"
    run(CF, "--exe", "-o", native, EXAMPLES / "squares.HC")
    run(native, expected=expected)
    rtl = tmp / "value.v"
    run(CF, "--verilog", "-o", rtl, "--lang=holyc", "-e",
        '#exe { StreamPrint("return %d;", 6*7); }')
    assert "module main" in rtl.read_text()
    # Host assembly runs even when the output itself has no assembly backend.
    run(CF, "--verilog", "-o", rtl, "--lang=holyc", "-e", r'''
        #exe {
            I64 answer = 0;
            asm {
            #ifdef IS_HOST_ARM_64
                MOV X9, 42
                STR X9, [&answer]
            #endif
            #ifdef IS_HOST_X86_64
                MOVQ RAX, 42
                MOVQ [&answer], RAX
            #endif
            #ifdef IS_HOST_RISCV
                li t0, 42
                sd t0, 0(&answer)
            #endif
            };
            if (answer != 42) throw('BadAsm');
            StreamPrint("return %d;", answer);
        }
    ''')
    assert "module main" in rtl.read_text()
    err = run(CF, "--verilog", "-o", rtl, "--lang=holyc", "-e",
              "#exe { asm { NOP }; }\nasm { NOP };", status=1)
    assert "asm blocks require" in err, err


def test_asm(tmp):
    source = EXAMPLES / "inline.HC"
    run(CF, source, expected="AddOne(41)=42\n")
    native = tmp / "inline"
    run(CF, "--gc-functions", "--exe", "-o", native, source)
    run(native, expected="AddOne(41)=42\n")
    inline(source.read_text() + '#exe { StreamPrint("return %d;", AddOne(41)); }',
           expected="AddOne(41)=42\n", status=42)
    inline("asm { NOP; NOP };")
    inline("""
        #define ANSWER 42
        asm {
        _ANSWER::
        #ifdef IS_ARM_64
            MOV X0, ANSWER
        #endif
        #ifdef IS_X86_64
            MOVQ RAX, ANSWER
        #endif
        #ifdef IS_RISCV
            li a0, ANSWER
        #endif
            RET
        };
        public _extern _ANSWER I64 Answer();
        U0 CountDown() {
            asm {
            #ifdef IS_ARM_64
                MOV X9, 2
            @@loop: SUBS X9, X9, 1
                B.NE @@loop
            #endif
            #ifdef IS_X86_64
                MOVQ R10, 2
            @@loop: SUBQ R10, 1
                JNZ @@loop
            #endif
            #ifdef IS_RISCV
                li t0, 2
            @@loop: addi t0, t0, -1
                bnez t0, @@loop
            #endif
            };
        }
        CountDown;
        return Answer;
    """, status=42)
    for arch, encoding in [
        ("arm64", "090040f9 29050091 090000f9 c0035fd6"),
        ("x64", "488b07 4883c001 488907 c3"),
        ("rv64", "83320500 93821200 23305500 67800000"),
    ]:
        obj = tmp / f"inline-{arch}.o"
        run(CF, "--arch=" + arch, "--os=linux", "-c", "-o", obj, source)
        assert bytes.fromhex(encoding) in obj.read_bytes(), arch
    assert "unsupported asm instruction" in inline("asm { INVALID };", status=1)
    assert "unknown asm variable" in inline("asm { MOV &unknown };", status=1)


def test_library():
    lib = ctypes.CDLL(str(ROOT / ("libcfabric.dylib" if sys.platform == "darwin" else "libcfabric.so")))
    lib.cf_get_fn.restype = ctypes.c_void_p
    lib.cf_last_error.restype = ctypes.c_char_p
    compile_hc = lib.cf_compile_holyc
    assert compile_hc(b"I64 Twice(I64 x) { return 2*x; }") == 0
    twice = ctypes.CFUNCTYPE(ctypes.c_int64, ctypes.c_int64)(lib.cf_get_fn(b"Twice"))
    assert twice(21) == 42
    assert compile_hc(b"F32 Half(F32 x) { return x / 2.0; }") == 0
    half = ctypes.CFUNCTYPE(ctypes.c_float, ctypes.c_float)(lib.cf_get_fn(b"Half"))
    assert half(7.5) == 3.75
    assert compile_hc((EXAMPLES / "inline.HC").read_bytes()) == 0
    add_one = ctypes.CFUNCTYPE(ctypes.c_int64, ctypes.c_int64)(lib.cf_get_fn(b"AddOne"))
    assert add_one(41) == 42
    assert not lib.cf_get_fn(b"__hc_asm_1")
    assert compile_hc(b"#exe { asm { INVALID }; }") == -1
    assert b"unsupported asm instruction" in lib.cf_last_error()
    assert compile_hc(b"#exe { BadName; }") == -1
    assert b"BadName" in lib.cf_last_error()
    assert compile_hc(b'#exe { StreamPrint("I64 Result() { return %d; }", 42); }') == 0
    result = ctypes.CFUNCTYPE(ctypes.c_int64)(lib.cf_get_fn(b"Result"))
    assert result() == 42 and twice(10) == 20 and add_one(1) == 2


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        test_language(Path(directory))
        test_parser(Path(directory))
        test_examples(Path(directory))
        test_dialects(Path(directory))
        test_holyc_lang(Path(directory))
        test_exceptions()
        test_exe(Path(directory))
        test_asm(Path(directory))
    test_library()
    print("HolyC frontend checks passed")
