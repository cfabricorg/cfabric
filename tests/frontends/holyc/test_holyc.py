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


def inline(source, **kwargs):
    return run(CF, "--lang=holyc", "-e", source, **kwargs)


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
        test_exceptions()
        test_exe(Path(directory))
        test_asm(Path(directory))
    test_library()
    print("HolyC frontend checks passed")
