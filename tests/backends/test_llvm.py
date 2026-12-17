#!/usr/bin/env python3
"""Exercise textual LLVM output independently of Clang, then link it if available."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
CF = ROOT / "cfabric"
CLANG = shutil.which("clang")


def run(*cmd, status=0, **kwargs):
    p = subprocess.run(cmd, text=True, capture_output=True, timeout=30, **kwargs)
    assert p.returncode == status, (cmd, p.returncode, p.stdout, p.stderr)
    return p


def check(ll, expected, *args):
    if not CLANG:
        return
    exe = ll.with_suffix(".exe")
    for opt in ("-O0", "-O2"):
        run(CLANG, opt, ll, "-lm", "-o", exe)
        p = run(exe, *args)
        assert p.stdout == expected, (opt, ll, p.stdout, expected)


def test_c(tmp):
    source = tmp / "test.c"
    source.write_text(r'''
        #include <stdio.h>
        static int inputs[] = {7, 8, 9};
        int twice(int x) { return x * 2; }
        static int apply(int (*fn)(int), int x) { return fn(x); }
        int main(int argc, char **argv) {
            double total = 0.5;
            for (int i = 0; i < 3; i++)
                if (inputs[i] != 8) total += apply(twice, inputs[i]);
            printf("%s %d %.1f\n", argv[1], argc, total);
            return 0;
        }
    ''')
    ll = tmp / "test.ll"
    p = run(CF, "--arch=llvm", source, "-o", ll, env=dict(os.environ, PATH=""))
    assert not p.stdout
    text = ll.read_text()
    assert "define i32 @twice(i32" in text and "@llvm.global_ctors" in text
    assert "declare i32 @printf(ptr, ...)" in text and "@fprintf" not in text
    assert text == run(CF, "--llvm", source).stdout
    check(ll, "value 2 32.5\n", "value")
    before = source.read_bytes()
    assert "input source" in run(CF, "--llvm", "-o", source, source, status=1).stderr
    assert source.read_bytes() == before
    for flag in ("--exe", "-c", "--verilog", "--bare-metal"):
        assert "llvm" in run(CF, "--arch=llvm", flag, source, status=1).stderr
    p = run(CF, "--arch=llvm", "--stats", "-o", "-", "-e", "int f(void) { return 7; }")
    assert "define i32 @f()" in p.stdout and "[CFabric LLVM]" in p.stderr


def test_records(tmp):
    ll = tmp / "records.ll"
    run(CF, "--llvm", "-o", ll, "-e", r'''
        typedef struct { long a, b, c; } Record;
        static Record bump(Record x) { x.c += x.a; return x; }
        int main(void) {
            Record x = {11, 0, 20};
            Record (*fn)(Record) = bump;
            Record y = bump(fn(x));
            return y.c != 42 || x.c != 20;
        }
    ''')
    assert "ptr %result" in ll.read_text()
    check(ll, "")


def test_varargs(tmp):
    ll = tmp / "varargs.ll"
    run(CF, "--llvm", "-o", ll, "-e", r'''
        #include <stdarg.h>
        static double total(int n, ...) {
            va_list a, b;
            va_start(a, n);
            va_copy(b, a);
            double s = va_arg(b, int);
            for (int i = 0; i < n; i++) s += va_arg(a, int);
            s += va_arg(a, double);
            va_end(b);
            va_end(a);
            return s;
        }
        int main(void) {
            return total(10, 1,2,3,4,5,6,7,8,9,10, 0.5) != 56.5;
        }
    ''')
    assert "@llvm.va_start" in ll.read_text()
    check(ll, "")


def test_control(tmp):
    ll = tmp / "control.ll"
    run(CF, "--llvm", "-o", ll, "-e", r'''
        int main(void) {
            static void *dest[] = { &&fail, &&done };
            int x = 7, expected = 0;
            if (__atomic_fetch_sub(&x, 2, 5) != 7) return 1;
            if (__atomic_compare_exchange_n(&x, &expected, 9, 0, 5, 2)) return 2;
            if (expected != 5) return 3;
            __atomic_thread_fence(5);
            goto *dest[__atomic_compare_exchange_n(&x, &expected, 9, 0, 5, 2)];
        fail: return 4;
        done: return __atomic_load_n(&x, 2) != 9;
        }
    ''')
    text = ll.read_text()
    assert "blockaddress(@main" in text and "indirectbr ptr" in text
    assert "atomicrmw" in text and "cmpxchg" in text and "fence seq_cst" in text
    check(ll, "")


def test_holyc(tmp):
    ll = tmp / "squares.ll"
    run(CF, "--arch=llvm", "-o", ll, ROOT / "examples/holyc/squares.HC")
    assert "define i32 @main(i32" in ll.read_text()
    check(ll, "".join(f"{i} squared is {i*i}\n" for i in range(6)))
    run(CF, "--llvm", "--lang=holyc", "-o", ll, "-e", r'''
        #exe { StreamPrint("I64 Answer() { return %d; }", 6 * 7); }
        "answer=%d\n", Answer;
    ''', env=dict(os.environ, PATH=""))
    assert "define i64 @Answer()" in ll.read_text()
    check(ll, "answer=42\n")
    p = run(CF, "--llvm", "--lang=holyc", "-e", r'#exe { "generating\n"; }')
    assert "generating" in p.stderr and p.stdout.startswith("; CFabric LLVM IR")
    ll.write_text(p.stdout)
    check(ll, "")
    run(CF, "--llvm", "-o", ll, ROOT / "examples/holyc/inline.HC")
    assert "module asm" in ll.read_text()
    check(ll, "AddOne(41)=42\n")
    run(CF, "--llvm", "--lang=holyc", "-o", ll, "-e", "asm { NOP };")
    assert "asm sideeffect" in ll.read_text()
    check(ll, "")


if __name__ == "__main__":
    frontends = sys.argv[1:] or ["c", "holyc"]
    with tempfile.TemporaryDirectory() as td:
        if "c" in frontends:
            test_c(Path(td))
            test_records(Path(td))
            test_varargs(Path(td))
            test_control(Path(td))
        if "holyc" in frontends:
            test_holyc(Path(td))
    print("LLVM IR and Clang execution passed" if CLANG else "LLVM IR passed (Clang unavailable)")
