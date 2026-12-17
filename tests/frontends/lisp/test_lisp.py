#!/usr/bin/env python3
"""The Lisp frontend, end to end: source in, native and Verilog out.

Check direct IR against the VM and Verilator, including the capture fallback.
Programs outside the bytecode subset must fail and name the offending form.
"""
import os
import platform
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
CFABRIC = ROOT / "cfabric"

FACT = """\
; Factorial, recursively. Comments are the reader's, not the VM's; the value of
; the last form is the program's result.
(define fact (lambda (n) (if (< n 2) 1 (* n (fact (- n 1))))))
(fact 5)
"""

TWICE = """\
; A function is its index, and a call through a parameter dispatches on it.
(define sq (lambda (n) (* n n)))
(define twice (lambda (f x) (f (f x))))
(twice sq 3)
"""

# A lambda over a frame is an environment: the CLOSURE opcodes copy the captured
# words into the VM's own array, and the value carries the offset. Two live
# closures from the same creation site must keep two frames.
CLOSURES = """\
(define make-adder (lambda (x) (lambda (y) (+ x y))))
(define add3 (make-adder 3))
(define add4 (make-adder 4))
(+ (add3 1) (add4 1))
"""

NESTED = """\
(define outer (lambda (x) (lambda (y) (lambda (z) (+ (+ x y) z)))))
(define f ((outer 1) 2))
(f 3)
"""

# Still out: quoted data. The reader knows it; the bytecode subset carries only
# numbers. This must fail and name the form.
UNSUPPORTED = """\
(define pair (lambda (x) (quote (1 2))))
(pair 7)
"""


def compiler(*args, no_opt=False, timeout=180):
    env = os.environ.copy()
    if no_opt:
        env["CF_NO_OPT"] = "1"
    return subprocess.run([str(CFABRIC), *args], env=env, capture_output=True,
                          text=True, timeout=timeout)


def write(directory, name, text):
    path = Path(directory) / name
    path.write_text(text)
    return str(path)


def check_native(tmp):
    path = write(tmp, "fact.lisp", FACT)
    for no_opt in (False, True):
        result = compiler(path, no_opt=no_opt)
        mode = "unoptimized" if no_opt else "optimized"
        assert result.returncode == 120 and result.stdout == "120\n", \
            f"{mode}: {result.returncode} {result.stdout!r} {result.stderr!r}"

    result = compiler(write(tmp, "twice.lisp", TWICE))
    assert result.returncode == 81 and result.stdout == "81\n", result

    result = compiler(write(tmp, "closures.lisp", CLOSURES))
    assert result.returncode == 9 and result.stdout == "9\n", result

    result = compiler(write(tmp, "nested.lisp", NESTED))
    assert result.returncode == 6 and result.stdout == "6\n", result

    result = compiler("--lang=lisp", "-e",
                      "(define fib (lambda (n) (if (< n 2) n "
                      "(+ (fib (- n 1)) (fib (- n 2)))))) (fib 8)")
    assert result.returncode == 21 and result.stdout == "21\n", result
    return 6


def check_verilog(tmp):
    # The rule110 benchmark exercises vectors, bitwise ops and tail loops
    # together; its checksum matches bench/c/rule110.c (49282).
    rule = ROOT / "bench" / "lisp" / "rule110.lisp"
    direct = compiler(str(rule))
    vm_env = os.environ.copy(); vm_env["CF_LISP_VM"] = "1"
    vm = subprocess.run([str(CFABRIC), str(rule)], env=vm_env, capture_output=True,
                        text=True, timeout=180)
    assert direct.stdout == "49282\n" and vm.stdout == "49282\n", (direct, vm)

    if not shutil.which("verilator"):
        print("SKIP verilog (verilator not installed)")
        return 0

    def run_rtl(name, source, want, vm=None):
        path = write(tmp, name + ".lisp", source)
        out = Path(tmp) / (name + ".v")
        result = compiler("--verilog", "--tb", "-o", str(out), path)
        assert result.returncode == 0, result.stderr
        rtl = out.read_text()
        if vm:
            assert f"module {vm} (" in rtl, f"the {vm} capability was not synthesized"
            other = "cfrt_lisp_vm_capture" if vm == "cfrt_lisp_vm" else "cfrt_lisp_vm"
            assert f"module {other} (" not in rtl, f"unused {other} was synthesized"
        else:
            assert "cfrt_lisp_vm" not in rtl, "a recursive program still pulled in the VM"
            assert "lmem [" in rtl, "the explicit stack did not use core-local memory"
        assert "UNSUPPORTED" not in rtl, "the RTL still has a hole in it"
        obj = Path(tmp) / ("obj_" + name)
        build = subprocess.run(
            ["verilator", "--binary", "--Wno-lint", "--top-module", "tb_main",
             "--Mdir", str(obj), "-o", "sim", str(out)],
            capture_output=True, text=True, timeout=600,
        )
        assert build.returncode == 0, build.stderr
        sim = subprocess.run([str(obj / "sim")], capture_output=True, text=True,
                             timeout=120)
        assert f"PRINTF={want}" in sim.stdout, sim.stdout
        assert f"RESULT={want}" in sim.stdout, sim.stdout

    # Closures still select the capture VM; recursion now uses the explicit
    # hardware stack and must not mention either VM module.
    run_rtl("closures", CLOSURES, 9, "cfrt_lisp_vm_capture")
    run_rtl("fact10", FACT.replace("(fact 5)", "(fact 10)"), 3628800)
    run_rtl("fib", "(define fib (lambda (n) (if (< n 2) n "
                    "(+ (fib (- n 1)) (fib (- n 2)))))) (fib 8)", 21)
    run_rtl("loop", "(define loop (lambda (n acc) "
                    "(if (< n 1) acc (loop (- n 1) (+ acc n))))) "
                    "(loop 1000 0)", 500500)
    run_rtl("rule110", (ROOT / "bench" / "lisp" / "rule110.lisp").read_text(), 49282)
    return 5


IR_SEVEN = """\
(define sq (lambda (n) (* n n)))
(sq 7)
"""


def check_ir(tmp):
    # Recursion is lowered to ordinary cores: a depth of 10 exceeds the VM's
    # bound of 8, so a value here proves the direct path ran.
    deep = "(define fact (lambda (n) (if (< n 2) 1 (* n (fact (- n 1)))))) (fact 10)"
    result = compiler("--lang=lisp", "-e", deep)
    assert result.returncode == 0 and result.stdout == "3628800\n", result

    # The VM stays the oracle for the same source.
    # Tail calls reuse the frame: a loop of 1000 iterations is depth 1 in the
    # VM and must not be confused with recursion of depth 1000.
    loop = ("(define loop (lambda (n acc) (if (< n 1) acc (loop (- n 1) (+ acc n))))) "
            "(loop 1000 0)")
    for source, want in ((FACT, 120), (TWICE, 81), (loop, 500500),
                         ("(+ 3 (- 11))", -8),
                         ("(define long-identifier-A 30) (define long-identifier-B 12) "
                          "(+ long-identifier-A; comment\r\n long-identifier-B\r\n)", 42),
                         # The first result must be discarded even when the caller
                         # has a live left operand below the function arguments.
                         ("(define f (lambda (n) (set! n (+ n 1)) (* n n))) (+ 7 (f 2))", 16),
                         ("(define f (lambda (n) (+ 2 (if (< n 3) (+ 5 n) (- n 1))))) "
                          "(+ (f 1) (f 9))", 18),
                         # A self tail call evaluates every argument before overwriting any.
                         ("(define spin (lambda (n a b c) (if (< n 1) (+ (* a 100) (* b 10) c) "
                          "(spin (- n 1) b c a)))) (spin 1000 1 2 3)", 231),
                         ("(define even (lambda (n) (if (< n 1) 1 (odd (- n 1))))) "
                          "(define odd (lambda (n) (if (< n 1) 0 (even (- n 1))))) (even 99)", 0),
                         ("(define q (lambda (a b) (/ a b))) (define r (lambda (a b) (% a b))) (+ (q 7 2) (r 7 2))", 4),
                         ("(define gcd (lambda (a b) (if (< b 1) a (gcd b (% a b))))) (gcd 1071 462)", 21),
                         ("(/ 5 0)", 0),
                         ("(define rem (lambda (n d) (% n d))) (+ (rem -7 3) (rem 8 0))", -1),
                         ("(+ (& 12 10) (| 1 2) (^ 12 10) (<< 3 4) (>> 48 2))", 77),
                         ("(>> -1 1)", 2147483647),
                         ("(define v (make-vector 4)) (vector-set! v 0 10) (vector-set! v 3 7) (+ (vector-ref v 0) (vector-ref v 3))", 17),
                         ("(vector-ref (make-vector 3) 9)", 0),
                         # A write just beyond the allocated heap must not
                         # turn a subsequent out-of-range read into a hit.
                         ("(define v (make-vector 3)) (vector-set! v 3 23) (vector-ref v 3)", 0),
                         ("(define make (lambda (v) (lambda (i) (vector-ref v i)))) "
                          "(define v (make-vector 3)) (define get (make v)) "
                          "(vector-set! v 3 23) (get 3)", 0)):
        direct = compiler("--lang=lisp", "-e", source)
        vm_env = os.environ.copy()
        vm_env["CF_LISP_VM"] = "1"
        vm = subprocess.run([str(CFABRIC), "--lang=lisp", "-e", source], env=vm_env,
                            capture_output=True, text=True, timeout=180)
        assert direct.stdout == f"{want}\n" and direct.returncode == (want & 0xFF), ("direct", source, direct)
        assert vm.stdout == f"{want}\n" and vm.returncode == (want & 0xFF), ("VM", source, vm)

    if not shutil.which("verilator"):
        print("SKIP ir verilog (verilator not installed)")
        return 1
    path = write(tmp, "sq.lisp", IR_SEVEN)
    out = Path(tmp) / "sq.v"
    result = compiler("--verilog", "--tb", "-o", str(out), path)
    assert result.returncode == 0, result.stderr
    rtl = out.read_text()
    assert "cfrt_lisp_vm" not in rtl, "a non-recursive program still pulled in the VM"
    assert "module main (" in rtl, "the lowered program has no main core"
    obj = Path(tmp) / "obj_sq"
    build = subprocess.run(
        ["verilator", "--binary", "--Wno-lint", "--top-module", "tb_main",
         "--Mdir", str(obj), "-o", "sim", str(out)],
        capture_output=True, text=True, timeout=600,
    )
    assert build.returncode == 0, build.stderr
    sim = subprocess.run([str(obj / "sim")], capture_output=True, text=True, timeout=120)
    assert "PRINTF=49" in sim.stdout and "RESULT=49" in sim.stdout, sim.stdout
    return 1


def check_codegen(tmp):
    # This exceeds the VM's call depth. The accumulator loop must preserve
    # signed 32-bit wrap and compute the same result as unoptimized recursion.
    source = ("(define f (lambda (n) (if (< n 1) -11 (+ 50000000 (f (- n 1)))))) "
              "(f 60)")
    for no_opt in (False, True):
        result = compiler("--netlist", "--lang=lisp", "-e", source, no_opt=no_opt)
        assert result.stdout == "-1294967307\n" and result.returncode == (-1294967307 & 255), result
        if not no_opt and not os.getenv("CF_NO_OPT"):
            assert "CORE_CALL" not in result.stderr and "LABEL" in result.stderr, result.stderr

    # ELF64 density builds must work without the host linker. Exercise both
    # scalar code and multiple separately relocated Lisp globals on each ISA.
    env = dict(os.environ, PATH="/nonexistent")
    for arch in ("x86_64", "aarch64"):
        for name, want in (("sumsq", 333833500), ("rule110", 49282)):
            path = ROOT / "bench" / "lisp" / (name + ".lisp")
            exe = Path(tmp) / (arch + "-" + name)
            build = subprocess.run([CFABRIC, "--target=" + arch + "-linux", "--density",
                                    "--exe", "-o", exe, path], env=env, capture_output=True,
                                   text=True, timeout=60)
            assert build.returncode == 0, build.stderr
            data = exe.read_bytes()
            assert data.startswith(b"\x7fELF\x02") and len(data) < 8192, (exe, len(data))
            if sys.platform == "linux" and platform.machine() == arch:
                run = subprocess.run([exe], capture_output=True, text=True, timeout=10)
                assert run.stdout == f"{want}\n" and run.returncode == (want & 255), run
    return 5


def check_unsupported(tmp):
    path = write(tmp, "unsupported.lisp", UNSUPPORTED)
    result = compiler(path)
    assert result.returncode != 0, "quoted data must not compile"
    assert "outside the bytecode subset" in result.stderr, result.stderr
    assert "quote" in result.stderr, \
        f"the diagnostic does not name the form: {result.stderr!r}"
    assert result.stdout == "", result.stdout
    duplicate = compiler("--lang=lisp", "-e", "(define f (lambda (same-name same-name) 1))")
    assert duplicate.returncode != 0 and "outside the bytecode subset" in duplicate.stderr, duplicate
    return 1


def main():
    if not CFABRIC.exists():
        sys.exit(f"missing {CFABRIC}; run make first")
    passed = 0
    with tempfile.TemporaryDirectory() as tmp:
        for name, case in (("native", check_native), ("verilog", check_verilog),
                           ("ir", check_ir), ("codegen", check_codegen),
                           ("unsupported", check_unsupported)):
            try:
                passed += case(tmp)
                print(f"PASS {name}")
            except AssertionError as error:
                print(f"FAIL {name}: {error}")
                return 1
    print(f"{passed} lisp frontend checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
