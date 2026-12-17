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
    (tmp / "inc").mkdir()
    (tmp / "inc" / "value.HH").write_text("#define ANSWER (FACTOR * 7)\n")
    source = tmp / "answer.hc"
    source.write_text('#include "value.HH"\nreturn ANSWER;\n')
    run(CF, "-I", tmp / "inc", "-DFACTOR=6", source, status=42)
    source.write_text("I64 x = 1;\nNotDeclared;\n")
    err = run(CF, source, status=1)
    assert f"{source}:2: holyc:" in err and "NotDeclared" in err, err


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


def test_library():
    lib = ctypes.CDLL(str(ROOT / ("libcfabric.dylib" if sys.platform == "darwin" else "libcfabric.so")))
    lib.cf_get_fn.restype = ctypes.c_void_p
    lib.cf_last_error.restype = ctypes.c_char_p
    compile_hc = lib.cf_compile_holyc
    assert compile_hc(b"I64 Twice(I64 x) { return 2*x; }") == 0
    twice = ctypes.CFUNCTYPE(ctypes.c_int64, ctypes.c_int64)(lib.cf_get_fn(b"Twice"))
    assert twice(21) == 42
    assert compile_hc(b"#exe { BadName; }") == -1
    assert b"BadName" in lib.cf_last_error()
    assert compile_hc(b'#exe { StreamPrint("I64 Result() { return %d; }", 42); }') == 0
    result = ctypes.CFUNCTYPE(ctypes.c_int64)(lib.cf_get_fn(b"Result"))
    assert result() == 42 and twice(10) == 20


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        test_language(Path(directory))
        test_exe(Path(directory))
    test_library()
    print("HolyC frontend checks passed")
