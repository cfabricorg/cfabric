#!/usr/bin/env python3
"""Runtime capability synthesis (src/ir/rt_caps.c).

A capability is a function the compiler emits on demand. A program calls a
`cfrt_*` name without declaring it; the C frontend registers the catalog
signature after Pass A, `cf_rt_cap_emit()` writes the body as netlist nodes, and
the call site becomes an ordinary OP_CORE_CALL. Nothing is linked and no runtime
library is searched for.

These tests cover the things that can break independently:

  1. the emitted arithmetic, against an independent Python reference;
  2. the reserved-namespace error path for a name the catalog does not know;
  3. determinism of the synthesized netlist;
  4. RTL agreement -- the same nodes through Verilator must produce the same
     values as the native JIT;
  5. CORE binding in each host that has a linker (JIT, --exe, --link), and the
     diagnostic on the two that do not (-c, --verilog).
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")

M32 = 0xFFFFFFFF


# --- independent references ------------------------------------------------

def ref_crc32(crc, byte):
    """Incremental CRC-32 over one byte, zlib semantics."""
    c = (crc ^ M32) ^ (byte & 0xFF)
    for _ in range(8):
        m = (-(c & 1)) & M32
        c = ((c >> 1) ^ (0xEDB88320 & m)) & M32
    return c ^ M32


def ref_mix32(a, b):
    """cfrt_mix32: the first CORE capability (catalog C source, not nodes)."""
    h = (a ^ ((b + 0x9E3779B9 + (a << 6) + (a >> 2)) & M32)) & M32
    h ^= h >> 16
    h = (h * 0x85EBCA6B) & M32
    h ^= h >> 13
    return h & M32


def ref_sat_add_i16(a, b):
    s = a + b
    if s > 32767:
        return 32767
    if s < -32768:
        return -32768
    return s


# --- harness ---------------------------------------------------------------

def build(src, tmp, name, extra=None, mode=None):
    """Compile `src`. mode None -> run it, else pass mode (e.g. '--verilog')."""
    c_path = os.path.join(tmp, name + ".c")
    with open(c_path, "w") as f:
        f.write(src)
    if mode:
        out = os.path.join(tmp, name + ".v")
        cmd = [CFABRIC, mode, "--tb", "-o", out] + (extra or []) + [c_path]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            raise AssertionError(f"{name}: cfabric failed: {r.stderr}")
        return out
    # Default path: compile and JIT-run in process, which is how cfabric is used.
    cmd = [CFABRIC] + (extra or []) + [c_path]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise AssertionError(f"{name}: cfabric failed: {r.stderr}")
    if "[cfabric IR error]" in r.stderr:
        raise AssertionError(f"{name}: IR error: {r.stderr}")
    return r.returncode, r.stdout.strip()


def run_verilator(v_path, tmp, name):
    if not shutil.which("verilator"):
        return None
    obj = os.path.join(tmp, "obj_" + name)
    sim = subprocess.run(
        ["verilator", "--binary", "-Wno-lint", "-Wno-MULTITOP",
         "--top-module", "tb_main", "--Mdir", obj, "-o", "sim_" + name, v_path],
        capture_output=True, text=True,
    )
    if sim.returncode != 0:
        raise AssertionError(f"{name}: verilator failed:\n{sim.stderr[-2000:]}")
    r = subprocess.run([os.path.join(obj, "sim_" + name)], capture_output=True, text=True)
    vals = re.findall(r"PRINTF=(-?\d+)", r.stdout)
    return [int(v) for v in vals]


# --- cases -----------------------------------------------------------------

def case_crc32(tmp):
    # One capability call per kernel: consecutive inlined copies of the same
    # multi-state body trip an existing HLS scheduling limitation (the plain-C
    # equivalent fails the same way), so the differential below stays at one.
    src = """
#include <stdio.h>
int main(void) {
    unsigned w = 0;
    int i;
    for (i = 0; i < 0x61; i++) w = w + 1;
    printf("%u\\n", cfrt_crc32(0u, w));
    return 0;
}
"""
    rc, out = build(src, tmp, "crc_native")
    want = ref_crc32(0, 0x61)
    assert rc == 0 and out == str(want), f"crc native: got {out}, want {want}"

    v = build(src, tmp, "crc", mode="--verilog")
    sim = run_verilator(v, tmp, "crc")
    if sim is not None:
        assert want in sim, f"crc RTL: got {sim}, want {want}"
    return out, ("verilator" if sim is not None else "skipped")


def case_sat_add(tmp):
    pairs = [(30000, 10000), (-30000, -10000), (100, 200), (-1, -2), (0, 0)]
    body = "".join(f'    printf("%d\\n", cfrt_sat_add_i16({a}, {b}));\n' for a, b in pairs)
    src = "#include <stdio.h>\nint main(void) {\n" + body + "    return 0;\n}\n"
    rc, out = build(src, tmp, "sat_native")
    want = "\n".join(str(ref_sat_add_i16(a, b)) for a, b in pairs)
    assert rc == 0 and out == want, f"sat native: got {out!r}, want {want!r}"
    return out, "native"


def case_rtl_sat(tmp):
    src = """
#include <stdio.h>
int main(void) {
    int s = cfrt_sat_add_i16(30000, 10000);
    s = s + cfrt_sat_add_i16(-30000, -10000);
    s = s + cfrt_sat_add_i16(100, 200);
    printf("%d\\n", s);
    return 0;
}
"""
    rc, out = build(src, tmp, "sat_sum_native")
    v = build(src, tmp, "sat_sum", mode="--verilog")
    sim = run_verilator(v, tmp, "sat_sum")
    if sim is None:
        return out, "skipped"
    assert int(out) in sim, f"sat RTL: got {sim}, want {out}"
    return out, "verilator"


def case_ring_native(tmp):
    """Fill to capacity, overflow, drain part-way, wrap, refill, drain all."""
    src = """
#include <stdio.h>
int main(void) {
    unsigned ring[16];
    unsigned i, ok = 1;
    if (cfrt_ring_init(ring, 5) != 5) ok = 0;
    if (cfrt_ring_count(ring) != 0) ok = 0;
    for (i = 1; i <= 5; i++)
        if (cfrt_ring_push(ring, i * 10 + i) != 1) ok = 0;
    if (cfrt_ring_count(ring) != 5) ok = 0;
    if (cfrt_ring_push(ring, 999) != 0) ok = 0;          /* full */
    printf("%u %u\\n", cfrt_ring_pop(ring), cfrt_ring_pop(ring));
    printf("%u\\n", cfrt_ring_count(ring));
    if (cfrt_ring_push(ring, 66) != 1) ok = 0;
    if (cfrt_ring_push(ring, 77) != 1) ok = 0;
    if (cfrt_ring_push(ring, 88) != 0) ok = 0;           /* full again */
    printf("%u\\n", cfrt_ring_count(ring));
    while (cfrt_ring_count(ring) != 0)
        printf("%u\\n", cfrt_ring_pop(ring));
    printf("%u\\n", ok);
    return 0;
}
"""
    rc, out = build(src, tmp, "ring_native")
    want = "11 22\n3\n5\n33\n44\n55\n66\n77\n1"
    assert rc == 0 and out == want, f"ring native: got {out!r}, want {want!r}"
    return out.splitlines()[0], "native"


def case_ring_rtl(tmp):
    """One capability call per kernel is what the HLS scheduler handles today."""
    src = """
#include <stdio.h>
int main(void) {
    unsigned ring[16];
    cfrt_ring_init(ring, 5);
    printf("%u\\n", cfrt_ring_push(ring, 42));
    return 0;
}
"""
    rc, out = build(src, tmp, "ring_push_native")
    assert rc == 0 and out == "1", f"ring push native: got {out!r}"
    v = build(src, tmp, "ring_push", mode="--verilog")
    sim = run_verilator(v, tmp, "ring_push")
    if sim is not None:
        assert 1 in sim, f"ring push RTL: got {sim}, want 1"
    return out, ("verilator" if sim is not None else "skipped")


def case_ring_roundtrip_rtl(tmp):
    src = """
#include <stdio.h>
int main(void) {
    unsigned ring[16];
    cfrt_ring_init(ring, 5);
    cfrt_ring_push(ring, 42);
    printf("%u\\n", cfrt_ring_pop(ring));
    return 0;
}
"""
    rc, out = build(src, tmp, "ring_rt_native")
    assert rc == 0 and out == "42", f"ring roundtrip native: got {out!r}"
    v = build(src, tmp, "ring_rt", mode="--verilog")
    sim = run_verilator(v, tmp, "ring_rt")
    if sim is not None:
        assert 42 in sim, f"ring roundtrip RTL: got {sim}, want 42"
    return out, ("verilator" if sim is not None else "skipped")


def case_u32_array_rtl(tmp):
    """A u32 array with conditional stores, in a kernel that also prints.

    This is the shape that used to fail: the testbench modelled external memory
    as 64-bit words, so `a[0]` and `a[1]` aliased. It also covers the local-BRAM
    store path, whose narrow-value slices Verilator used to reject.
    """
    src = """
#include <stdio.h>
int main(void) {
    unsigned a[4];
    a[0] = 5;
    a[1] = 0;
    if (a[1] >= a[0]) a[1] = 0; else a[1] = a[1] + 1;
    if (a[1] >= a[0]) a[1] = 0; else a[1] = a[1] + 1;
    printf("%u\\n", a[1]);
    return 0;
}
"""
    rc, out = build(src, tmp, "u32_native")
    assert rc == 0 and out == "2", f"u32 native: got {out!r}"
    v = build(src, tmp, "u32", mode="--verilog")
    sim = run_verilator(v, tmp, "u32")
    if sim is not None:
        assert 2 in sim, f"u32 RTL: got {sim}, want 2"
    return out, ("verilator" if sim is not None else "skipped")


def case_ring_multi_rtl(tmp):
    """Two pushes and a count, in one kernel."""
    src = """
#include <stdio.h>
int main(void) {
    unsigned ring[16];
    cfrt_ring_init(ring, 5);
    cfrt_ring_push(ring, 1);
    cfrt_ring_push(ring, 2);
    printf("%u\\n", cfrt_ring_count(ring));
    return 0;
}
"""
    rc, out = build(src, tmp, "ring_multi_native")
    assert rc == 0 and out == "2", f"ring multi native: got {out!r}"
    v = build(src, tmp, "ring_multi", mode="--verilog")
    sim = run_verilator(v, tmp, "ring_multi")
    if sim is not None:
        assert 2 in sim, f"ring multi RTL: got {sim}, want 2"
    return out, ("verilator" if sim is not None else "skipped")


def case_pool_native(tmp):
    """Allocate, write through the returned pointers, exhaust, reset."""
    src = """
#include <stdio.h>
int main(void) {
    unsigned pool[24];
    unsigned *a, *b, *c, *d;
    unsigned ok = 1;
    if (cfrt_pool_init(pool, 80) != 80) ok = 0;
    if (cfrt_pool_used(pool) != 0) ok = 0;
    a = cfrt_pool_alloc(pool, 8);
    b = cfrt_pool_alloc(pool, 12);
    if (!a || !b) ok = 0;
    a[0] = 11; a[1] = 22;
    b[0] = 33; b[1] = 44; b[2] = 55;
    if (a[0] != 11 || a[1] != 22) ok = 0;
    if (b[0] != 33 || b[1] != 44 || b[2] != 55) ok = 0;
    if (cfrt_pool_used(pool) != 20) ok = 0;
    c = cfrt_pool_alloc(pool, 13);          /* rounds to 16 */
    d = cfrt_pool_alloc(pool, 44);
    if (!c || !d) ok = 0;
    if (cfrt_pool_used(pool) != 80) ok = 0;
    if (cfrt_pool_alloc(pool, 4) != 0) ok = 0;   /* full */
    if (cfrt_pool_reset(pool) != 80) ok = 0;
    if (cfrt_pool_used(pool) != 0) ok = 0;
    printf("%u\\n", ok * 1000 + a[1] + b[2] + cfrt_pool_used(pool));
    return 0;
}
"""
    rc, out = build(src, tmp, "pool_native")
    assert rc == 0 and out == "1077", f"pool native: got {out!r}, want 1077"
    return out, "native"


def case_pool_rtl(tmp):
    src = """
#include <stdio.h>
int main(void) {
    unsigned pool[8];
    unsigned *p;
    cfrt_pool_init(pool, 16);
    p = cfrt_pool_alloc(pool, 8);
    p[0] = 7;
    p[1] = 9;
    printf("%u\\n", p[0] + p[1] + cfrt_pool_used(pool));
    return 0;
}
"""
    rc, out = build(src, tmp, "pool_rtl_native")
    assert rc == 0 and out == "24", f"pool rtl native: got {out!r}"
    v = build(src, tmp, "pool_rtl", mode="--verilog")
    sim = run_verilator(v, tmp, "pool_rtl")
    if sim is not None:
        assert 24 in sim, f"pool RTL: got {sim}, want 24"
    return out, ("verilator" if sim is not None else "skipped")


def case_block_memory(tmp):
    """Shared 8-byte arena allocation plus word copy/fill on native and RTL."""
    src = """
#include <stdio.h>
int main(void) {
    unsigned pool[16] = {0};
    unsigned long src[4] = {0};
    unsigned long dst[4] = {0};
    unsigned long *a = (unsigned long *)cfrt_pool8_alloc(pool, 24, 48);
    unsigned long *b = (unsigned long *)cfrt_pool8_alloc(pool, 24, 48);
    unsigned *c = cfrt_pool8_alloc(pool, 8, 48);
    printf("%u %u %u %u\\n", (unsigned)(a != 0), (unsigned)(b != 0),
           (unsigned)(c != 0), pool[0]);
    if (a) { a[0] = 11; a[1] = 12; a[2] = 13; }
    if (b) { b[0] = 21; b[1] = 22; b[2] = 23; }
    printf("%lu %lu %lu\\n", a ? a[0] : 0, a ? a[2] : 0, b ? b[1] : 0);
    src[0] = 5; src[1] = 6; src[2] = 7; src[3] = 8;
    printf("%u\\n", cfrt_block_copy8(dst, src, 4));
    printf("%lu %lu %lu %lu\\n", dst[0], dst[1], dst[2], dst[3]);
    printf("%u\\n", cfrt_block_fill8(dst, 3, 99));
    printf("%lu %lu %lu %lu\\n", dst[0], dst[1], dst[2], dst[3]);
    return 0;
}
"""
    want = ("1 1 0 48\n11 13 22\n4\n5 6 7 8\n3\n99 99 99 8")
    rc, out = build(src, tmp, "block_native")
    assert rc == 0 and out == want, f"block native: got {out!r}, want {want!r}"
    v = build(src, tmp, "block_rtl", mode="--verilog")
    sim = run_verilator(v, tmp, "block_rtl")
    if sim is not None:
        assert sim == [1, 1, 0, 48, 11, 13, 22, 4,
                       5, 6, 7, 8, 3, 99, 99, 99, 8], f"block RTL: got {sim!r}"
    return out.splitlines()[0], ("verilator" if sim is not None else "native")


def case_unknown(tmp):
    src = """
int main(void) {
    return cfrt_does_not_exist(1);
}
"""
    c_path = os.path.join(tmp, "unknown.c")
    with open(c_path, "w") as f:
        f.write(src)
    r = subprocess.run([CFABRIC, "-o", os.path.join(tmp, "unknown"), c_path],
                       capture_output=True, text=True)
    assert r.returncode != 0, "unknown capability compiled"
    assert "unknown runtime capability" in r.stderr, r.stderr
    assert "cfrt_does_not_exist" in r.stderr, r.stderr
    return "rejected", "native"


VM_PROGRAM = """
#include <stdio.h>
int main(void) {
    unsigned code[128];

__CODE__

    printf("%d\\n", (int)__VM__(code, __COUNT__));
    return 0;
}
"""

# The expressions the compiler must handle. Bytecode is no longer written by
# hand: cfrt_lisp_compile produces it, and the lowered VM executes it.
VM_SOURCES = [
    "(+ 1 (* 2 3))",
    "(- 10 4)",
    "(* (+ 1 2) (- 9 4))",
    "(if (< 1 2) 10 20)",
    "(if (< 2 1) 10 20)",
    "(+ 1 (* 2 (- 9 4)))",
    "(if (< (* 2 3) (+ 2 5)) (* 6 7) (- 100 1))",
    # Negatives: a 28-bit payload has to be sign-extended and `<` has to be a
    # signed compare, or a literal -1 arrives as 2^28 - 1 and compares as huge.
    "(if (< -1 0) 1 2)",
    "(/ -7 2)",
    "(/ 5 0)",
    "(% 100 7)",
]

# A program is a sequence of forms: the defines bind names, the last form is the
# value. Parameters are frame slots, the call is a jump and a return address, and
# `fact` recurses because its name is a compile-time binding, not a value.
VM_PROGRAMS = [
    (["(define fact (lambda (n) (if (< n 2) 1 (* n (fact (- n 1))))))",
      "(fact 5)"], 120),
    (["(define fib (lambda (n) (if (< n 2) n (+ (fib (- n 1)) (fib (- n 2))))))",
      "(fib 8)"], 21),
    (["(define k 10)",
      "(define sq (lambda (n) (* n n)))",
      "(define scale (lambda (x) (* x k)))",
      "(scale (sq 4))"], 160),
    # let and set! need no new opcode: a binding is a frame slot the compiler
    # allocates, and assignment is a STORE followed by the LOAD that makes the
    # expression worth its value.
    (["(define f (lambda (x) (let ((x (* x 2)) (y 3)) (+ x y))))", "(f 4)"], 11),
    (["(define g 5)",
      "(define bump (lambda () (set! g (+ g 1))))",
      "(bump)", "(bump)", "g"], 7),
    (["(define acc (lambda (n) (let ((s 0)) (set! s (* n n)) s)))", "(acc 9)"], 81),
    # Division in a recursive program: the VM keeps one divider site and derives
    # the remainder from the quotient, because the emitter builds one sequential
    # divider per function (see docs/rt-runtime.md).
    (["(define gcd (lambda (a b) (if (< b 1) a (gcd b (% a b)))))",
      "(gcd 1071 462)"], 21),
    (["(define half (lambda (x) (/ x 2)))", "(half -7)"], -3),
    # A function is a value: its index. A call through a parameter tests the
    # value against each candidate of the right arity and calls directly in each
    # arm, so the machine needs no indirect call and no tagged words.
    (["(define sq (lambda (n) (* n n)))",
      "(define twice (lambda (f x) (f (f x))))",
      "(twice sq 3)"], 81),
    (["(define inc (lambda (n) (+ n 1)))",
      "(define dbl (lambda (n) (* n 2)))",
      "(define apply1 (lambda (g v) (g v)))",
      "(+ (apply1 inc 41) (apply1 dbl 21))"], 84),
    # Capture: the environment is the VM's own bump-allocated array and the
    # closure value carries its offset, so two live closures keep different
    # frames -- the second `make-adder` must not overwrite the first.
    (["(define make-adder (lambda (x) (lambda (y) (+ x y))))",
      "(define add3 (make-adder 3))",
      "(define add4 (make-adder 4))",
      "(+ (add3 1) (add4 1))"], 9),
    # A closure passed as an argument travels through another function's frame
    # and still finds its own environment when it is finally called.
    (["(define twice (lambda (f x) (f (f x))))",
      "(define addn (lambda (n) (lambda (x) (+ x n))))",
      "(twice (addn 3) 4)"], 10),
    # A capture of a `let` binding, not just a parameter.
    (["(define make (lambda (n) (let ((k (* n 2))) (lambda (x) (+ x k)))))",
      "(define f (make 5))", "(f 1)"], 11),
]


def synth_main(v_path, tmp, name):
    """Synthesize the generated design; returns (luts, bram) or None."""
    yosys = shutil.which("yosys")
    if not yosys:
        return None
    js = os.path.join(tmp, name + ".json")
    r = subprocess.run([yosys, "-q", "-p",
                        f"read_verilog {v_path}; synth_ice40 -top main -json {js}"],
                       capture_output=True, text=True)
    assert r.returncode == 0, f"yosys failed:\n{r.stderr[-1000:]}"
    import json
    cells = json.load(open(js))["modules"]["main"]["cells"]
    kinds = {}
    for cell in cells.values():
        kinds[cell["type"]] = kinds.get(cell["type"], 0) + 1
    bram = sum(n for t, n in kinds.items() if t.startswith("SB_RAM"))
    return kinds.get("SB_LUT4", 0), bram


def case_lisp_vm_rtl(tmp):
    """Source -> bytecode (native) -> the lowered VM (Verilog).

    The reader and compiler are host code; the evaluator is the circuit. The
    test compiles each expression or program with the CORE Lisp, embeds the
    emitted words into a program that only calls the LOWERED VM, and simulates
    it. The CORE evaluator evaluates the same source, so the chain is checked
    end to end: one source, two execution models, one answer.
    """
    driver = ("#include <stdio.h>\nstatic unsigned heap[2048];\n"
              "static unsigned code[128];\nint main(void) {\n"
              "    unsigned n, i;\n    int oracle;\n")
    # Expressions: one form, so the oracle is one evaluation.
    for source in VM_SOURCES:
        driver += ("    cfrt_lisp_init(heap, 900);\n"
                   '    n = cfrt_lisp_compile(heap, "%s", code, 128);\n'
                   "    cfrt_lisp_init(heap, 900);\n"
                   '    oracle = cfrt_lisp_to_int(cfrt_lisp_eval(heap, "%s"));\n'
                   '    printf("%%d %%d %%u %%u", oracle,'
                   ' n ? (int)(cfrt_lisp_captures() ? cfrt_lisp_vm_capture(code, n)'
                   ' : cfrt_lisp_vm(code, n)) : 0, n, cfrt_lisp_captures());\n'
                   "    for (i = 0; i < n; i++) printf(\" %%08X\", code[i]);\n"
                   '    printf("\\n");\n') % (source, source)
    # Programs: every form but the last binds a name; the last is the value.
    for forms, want in VM_PROGRAMS:
        text = " ".join(forms)
        driver += "    cfrt_lisp_init(heap, 900);\n"
        for form in forms[:-1]:
            driver += '    (void)cfrt_lisp_eval(heap, "%s");\n' % form
        driver += ('    oracle = cfrt_lisp_to_int(cfrt_lisp_eval(heap, "%s"));\n'
                   '    if (oracle != %d) printf("oracle %%d for %s\\n", oracle);\n'
                   % (forms[-1], want, text))
        driver += ("    cfrt_lisp_init(heap, 1500);\n"
                   '    n = cfrt_lisp_compile(heap, "%s", code, 128);\n'
                   % text)
        driver += ('    printf("%d %d %u %u", oracle,'
                   ' n ? (int)(cfrt_lisp_captures() ? cfrt_lisp_vm_capture(code, n)'
                   ' : cfrt_lisp_vm(code, n)) : 0, n, cfrt_lisp_captures());\n'
                   "    for (i = 0; i < n; i++) printf(\" %08X\", code[i]);\n"
                   '    printf("\\n");\n')
    driver += "    return 0;\n}\n"

    rc, out = build(driver, tmp, "lisp_compile")
    lines = [line.split() for line in out.splitlines()]
    total = len(VM_SOURCES) + len(VM_PROGRAMS)
    assert rc == 0 and len(lines) == total, f"compile driver: {out!r}"

    cases = [(s, None) for s in VM_SOURCES] + [(p[0][-1], p) for p in VM_PROGRAMS]
    for index, ((label, program), fields) in enumerate(zip(cases, lines)):
        oracle, native, count = int(fields[0]), int(fields[1]), int(fields[2])
        capture = int(fields[3])
        words = fields[4:]
        vm = "cfrt_lisp_vm_capture" if capture else "cfrt_lisp_vm"
        if program:
            assert oracle == program[1], f"{label}: core evaluator {oracle} != {program[1]}"
        assert len(words) == count, f"{label}: {count} words, got {len(words)}"
        assert oracle == native, f"{label}: core evaluator {oracle} != lowered vm {native}"

        stores = "\n".join("    code[%d] = 0x%su;" % (i, word) for i, word in enumerate(words))
        src = (VM_PROGRAM.replace("__CODE__", stores)
               .replace("__COUNT__", str(count)).replace("__VM__", vm))
        name = "lisp_vm_%d" % index
        rc, out = build(src, tmp, name + "_native")
        assert rc == 0 and out == str(oracle), f"{label}: lowered native {out!r} != {oracle}"
        v = build(src, tmp, name, mode="--verilog")
        sim = run_verilator(v, tmp, name)
        if sim is not None:
            assert oracle in sim, f"{label}: rtl {sim} != {oracle}"

    # The cost is reported for the largest program, so the number describes the
    # machine rather than whichever case happened to be written last.
    fields = max(lines[len(VM_SOURCES):], key=lambda f: int(f[2]))
    words = fields[4:]
    vm = "cfrt_lisp_vm_capture" if int(fields[3]) else "cfrt_lisp_vm"
    stores = "\n".join("    code[%d] = 0x%su;" % (i, word) for i, word in enumerate(words))
    design_c = os.path.join(tmp, "lisp_vm_design.c")
    with open(design_c, "w") as f:
        f.write(VM_PROGRAM.replace("__CODE__", stores)
                .replace("__COUNT__", fields[2]).replace("__VM__", vm))
    design_v = os.path.join(tmp, "lisp_vm_design.v")
    r = subprocess.run([CFABRIC, "--verilog", "-o", design_v, design_c],
                       capture_output=True, text=True)
    assert r.returncode == 0, f"design: {r.stderr[-500:]}"
    stats = synth_main(design_v, tmp, "lisp_vm")
    how = "verilator" if shutil.which("verilator") else "skipped"
    if stats:
        assert stats[1] > 0, "the Lisp VM's local frame should infer block RAM"
        how += f", luts={stats[0]} bram={stats[1]}"
    return f"{len(VM_SOURCES)} expressions + {len(VM_PROGRAMS)} programs", how


def case_sched(tmp):
    """The scheduler's decision: round-robin over a readiness mask.

    No channels here -- the decision is a function of the mask and the cursor,
    so the sequence is checkable exactly. The actor loop that uses it is in
    tests/backends/fpga/test_sched.py, where the readiness comes from real
    queues and the answer is checked in Verilator.
    """
    src = """
#include <stdio.h>
int main(void) {
    printf("%u\\n", cfrt_sched_next(0u, 0u));            /* nobody ready */
    printf("%u\\n", cfrt_sched_next(7u, 0u));            /* 0 */
    printf("%u\\n", cfrt_sched_next(7u, 1u));            /* 1 */
    printf("%u\\n", cfrt_sched_next(7u, 2u));            /* 2 */
    printf("%u\\n", cfrt_sched_next(7u, 3u));            /* 0, wraps */
    printf("%u\\n", cfrt_sched_next(10u, 0u));           /* 1 (0b1010) */
    printf("%u\\n", cfrt_sched_next(10u, 2u));           /* 3 */
    printf("%u\\n", cfrt_sched_next(10u, 31u));          /* 1, wraps */
    printf("%u\\n", cfrt_sched_next(0x80000000u, 0u));   /* 31, wraparound */
    return 0;
}
"""
    rc, out = build(src, tmp, "sched")
    want = "4294967295\n0\n1\n2\n0\n1\n3\n1\n31"
    assert rc == 0 and out == want, f"sched: got {out!r}, want {want!r}"
    return "round-robin sequence", "compiled C"


def case_actor(tmp):
    """Actor mailboxes are the channel storage under actor-facing names.

    Checks the full/empty edges, nonblocking send backpressure, ready polling,
    receive order and wraparound, plus both spellings of the round-robin
    scheduler sharing one lowered body in the same translation unit.
    """
    src = """
#include <stdio.h>
int main(void) {
    unsigned mailbox[8];             /* 4 header words + 4 slots */
    unsigned ok = 1;
    mailbox[3] = 1;                 /* init must clear a stale producer lock */
    if (cfrt_actor_init(mailbox, 4) != 4) ok = 0;
    if (cfrt_actor_ready(mailbox) != 0) ok = 0;
    if (cfrt_actor_send(mailbox, 10) != 1) ok = 0;
    if (cfrt_actor_ready(mailbox) != 1) ok = 0;
    if (cfrt_actor_send(mailbox, 20) != 1) ok = 0;
    if (cfrt_actor_send(mailbox, 30) != 1) ok = 0;
    if (cfrt_actor_send(mailbox, 40) != 1) ok = 0;
    if (cfrt_actor_send(mailbox, 50) != 0) ok = 0;      /* full */
    printf("%u\\n", cfrt_actor_recv(mailbox));
    if (cfrt_actor_send(mailbox, 50) != 1) ok = 0;      /* wraps */
    printf("%u %u %u %u\\n", cfrt_actor_recv(mailbox), cfrt_actor_recv(mailbox),
           cfrt_actor_recv(mailbox), cfrt_actor_recv(mailbox));
    if (cfrt_actor_ready(mailbox) != 0) ok = 0;
    if (cfrt_actor_recv(mailbox) != 0) ok = 0;
    printf("%u\\n", ok);
    printf("%u %u %u %u\\n", cfrt_actor_next(0u, 0u), cfrt_actor_next(7u, 1u),
           cfrt_actor_next(10u, 2u), cfrt_actor_next(0x80000000u, 0u));
    printf("%u\\n", cfrt_sched_next(10u, 2u) + cfrt_actor_next(10u, 2u));
    return 0;
}
"""
    rc, out = build(src, tmp, "actor")
    want = ("10\n20 30 40 50\n1\n"
            "4294967295 1 3 31\n6")
    assert rc == 0 and out == want, f"actor: got {out!r}, want {want!r}"
    return "mailbox edges + actor scheduler", "native"


def case_sched_fresh(tmp):
    """The generated scheduler unit must match src/runtime/sched.c."""
    tool = os.path.join(ROOT, "tools", "gen_core_unit.py")
    source = os.path.join(ROOT, "src", "runtime", "sched.c")
    out = os.path.join(tmp, "sched_unit.inc")
    r = subprocess.run([sys.executable, tool, out, source], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    generated = open(out).read()
    committed = open(os.path.join(ROOT, "src", "ir", "sched_unit.inc")).read()
    assert generated == committed, (
        "src/ir/sched_unit.inc is stale: python3 tools/gen_core_unit.py "
        "src/ir/sched_unit.inc src/runtime/sched.c")
    return "matches sched.c", "native"


def case_core_native(tmp):
    """A CORE capability is C the compiler compiles itself and binds by address.

    Unlike every other case here, no netlist body exists: the call is an ordinary
    call to a symbol that cf_rt_core_prepare() compiled into the slab first. The
    trace line is the witness that the binding happened rather than a library.
    """
    pairs = [(1, 2), (0xDEADBEEF, 7), (0, 0), (M32, M32)]
    body = "".join(f'    printf("%u\\n", cfrt_mix32({a}u, {b}u));\n' for a, b in pairs)
    src = "#include <stdio.h>\nint main(void) {\n" + body + "    return 0;\n}\n"
    c_path = os.path.join(tmp, "core_native.c")
    with open(c_path, "w") as f:
        f.write(src)
    env = dict(os.environ, CF_RT_CORE_TRACE="1")
    r = subprocess.run([CFABRIC, c_path], capture_output=True, text=True, env=env)
    assert r.returncode == 0, f"core native failed: {r.stderr}"
    want = "\n".join(str(ref_mix32(a, b)) for a, b in pairs)
    assert r.stdout.strip() == want, f"core native: got {r.stdout!r}, want {want!r}"
    assert "[rt-core] cfrt_mix32" in r.stderr, f"no CORE binding trace: {r.stderr}"
    # --rt=synth selects the same mechanism for a C program; the values are the
    # values, whichever flag asked for them.
    synth = subprocess.run([CFABRIC, "--rt=synth", c_path], capture_output=True, text=True)
    assert synth.returncode == 0, f"core native under --rt=synth failed: {synth.stderr}"
    assert synth.stdout.strip() == want, f"--rt=synth changed the values: {synth.stdout!r}"
    # Force an error in the nested C compilation. Wrapping it must preserve
    # the parser's diagnostic even though cf_die writes into the same buffer.
    bad = subprocess.run([CFABRIC, "-Dcfrt_mix32=0", c_path], capture_output=True, text=True)
    assert bad.returncode != 0 and "CORE runtime unit" in bad.stderr, bad
    assert "expected declaration identifier" in bad.stderr, bad.stderr
    return r.stdout.splitlines()[0], "compiled C"


def case_core_targets(tmp):
    """CORE has no netlist body, so every target without a link step must say so."""
    src = '#include <stdio.h>\nint main(void) { printf("%u\\n", cfrt_mix32(1u, 2u)); return 0; }\n'
    c_path = os.path.join(tmp, "core_targets.c")
    with open(c_path, "w") as f:
        f.write(src)
    out_v = os.path.join(tmp, "core_targets.v")
    out_o = os.path.join(tmp, "core_targets.o")
    for args in (["--verilog", "-o", out_v], ["-c", "-o", out_o]):
        r = subprocess.run([CFABRIC, *args, c_path], capture_output=True, text=True)
        assert r.returncode != 0, f"{args[0]} accepted a CORE capability"
        assert "is CORE" in r.stderr and "cfrt_mix32" in r.stderr, r.stderr
    return "rejected twice", "native"


def case_core_exe(tmp):
    """--exe: the unit becomes a second object, bound by the host linker.

    This is the path where "no archive, no -l" is observable: the binary is
    linked from two objects the compiler emitted, and the capability resolves
    through the second one.
    """
    if not shutil.which("cc"):
        return "skipped", "no cc"
    pairs = [(1, 2), (0xDEADBEEF, 7)]
    body = "".join(f'    printf("%u\\n", cfrt_mix32({a}u, {b}u));\n' for a, b in pairs)
    src = "#include <stdio.h>\nint main(void) {\n" + body + "    return 0;\n}\n"
    c_path = os.path.join(tmp, "core_exe.c")
    with open(c_path, "w") as f:
        f.write(src)
    exe = os.path.join(tmp, "core_exe")
    r = subprocess.run([CFABRIC, "--exe", "-o", exe, c_path], capture_output=True, text=True)
    assert r.returncode == 0, f"core --exe failed: {r.stderr[-800:]}"
    want = "\n".join(str(ref_mix32(a, b)) for a, b in pairs)
    run = subprocess.run([exe], capture_output=True, text=True)
    assert run.returncode == 0 and run.stdout.strip() == want, \
        f"core --exe: got {run.stdout!r}, want {want!r}"
    # Hosted C uses the same source when building the second object.
    # A stdin source cannot be reopened for this pass.
    piped = os.path.join(tmp, "core_pipe")
    subprocess.run([CFABRIC, "--exe", "-o", piped, "-"], input=src, text=True, check=True)
    assert subprocess.check_output([piped], text=True).strip() == want
    return "linked", "cc"


def case_core_link(tmp):
    """--link: the unit is one more translation unit, resolved by the finalizer."""
    a_src = """
#include <stdio.h>
unsigned helper(unsigned v);
int main(void) {
    printf("%u\\n", cfrt_mix32(helper(3u), 9u));
    return 0;
}
"""
    b_src = "unsigned helper(unsigned v) { return v * 7u + 1u; }\n"
    a = os.path.join(tmp, "core_link_a.c")
    b = os.path.join(tmp, "core_link_b.c")
    for path, text in ((a, a_src), (b, b_src)):
        with open(path, "w") as f:
            f.write(text)
    r = subprocess.run([CFABRIC, "--link", a, b], capture_output=True, text=True)
    assert r.returncode == 0, f"core --link failed: {r.stderr[-800:]}"
    want = str(ref_mix32(22, 9))
    assert r.stdout.strip() == want, f"core --link: got {r.stdout!r}, want {want!r}"
    return want, "link"


def case_lisp(tmp):
    """A runtime written as ordinary C and generated into the catalog.

    Lisp is the second CORE runtime and the first one authored in C rather than
    transcribed: tools/gen_core_unit.py turns src/runtime/lisp/lisp_core.c into
    the unit text. The program supplies the heap, so the same cells serve the
    reader, the evaluator and the result.
    """
    src = """
#include <stdio.h>
static int eval_str(char *text, unsigned cells) {
    unsigned heap[128];
    cfrt_lisp_init(heap, cells);
    return cfrt_lisp_to_int(cfrt_lisp_eval(heap, text));
}
int main(void) {
    printf("%d\\n", eval_str("(+ 1 (* 2 3))", 60));
    printf("%d\\n", eval_str("(if (< 1 2) 10 20)", 60));
    printf("%d\\n", eval_str("(+ 1 (- 10 4))", 60));
    printf("%d\\n", eval_str("(quote 7)", 60));
    printf("%d\\n", eval_str("(* (+ 1 2) (- 9 4))", 60));
    printf("%d\\n", eval_str("(- 5)", 60));
    printf("%d\\n", eval_str("(+ 1 2", 60));            /* unbalanced: nil */
    printf("%d\\n", eval_str("(+ 1 (* 2 3))", 2));      /* out of cells: nil */
    return 0;
}
"""
    rc, out = build(src, tmp, "lisp_native")
    want = "7\n10\n7\n7\n15\n-5\n0\n0"
    assert rc == 0 and out == want, f"lisp: got {out!r}, want {want!r}"

    # A persistent heap: define, lambda, recursion and a closure over a global.
    # Values live in the caller's cells, so `init` is the reset point.
    env_src = """
#include <stdio.h>
static unsigned heap[1024];
static void ev(char *text) { printf("%d\\n", cfrt_lisp_to_int(cfrt_lisp_eval(heap, text))); }
static void def(char *text) { (void)cfrt_lisp_eval(heap, text); }
int main(void) {
    cfrt_lisp_init(heap, 400);
    def("(define x 42)");
    ev("(+ x 1)");
    def("(define sq (lambda (n) (* n n)))");
    ev("(sq 7)");
    def("(define fact (lambda (n) (if (< n 2) 1 (* n (fact (- n 1))))))");
    ev("(fact 5)");
    def("(define twice (lambda (f x) (f (f x))))");
    ev("(twice sq 3)");
    def("(define addx (lambda (y) (+ x y)))");
    ev("(addx 8)");
    return 0;
}
"""
    rc, out = build(env_src, tmp, "lisp_env")
    want_env = "43\n49\n120\n81\n50"
    assert rc == 0 and out == want_env, f"lisp env: got {out!r}, want {want_env!r}"

    # The printer formats into the caller's buffer, so the unit stays libc-free.
    print_src = """
#include <stdio.h>
static unsigned heap[1024];
static void show(char *text) {
    unsigned value = cfrt_lisp_eval(heap, text);
    char buffer[128];
    cfrt_lisp_print(heap, value, buffer, sizeof buffer);
    printf("%s\\n", buffer);
}
int main(void) {
    cfrt_lisp_init(heap, 400);
    show("(quote (a (b c)))");
    show("(quote (1 . 2))");
    show("(quote ())");
    show("(quote x)");
    show("(+ 40 2)");
    show("(quote -7)");
    /* A 13-byte name needs three packed cells plus two for the quote. */
    cfrt_lisp_init(heap, 5);
    show("(quote identifier-13)");
    cfrt_lisp_init(heap, 4);
    show("(quote identifier-13)");
    return 0;
}
"""
    rc, out = build(print_src, tmp, "lisp_print")
    want_print = "(a (b c))\n(1 . 2)\nnil\nx\n42\n-7\nidentifier-13\nnil"
    assert rc == 0 and out == want_print, f"lisp print: got {out!r}, want {want_print!r}"

    # Outside the bytecode subset the compiler answers zero and the CORE
    # evaluator stays the answer: a closure needs a heap environment, five
    # parameters do not fit a frame, and an unknown name has no target.
    limit_src = """
#include <stdio.h>
static unsigned heap[2048];
static unsigned code[64];
static unsigned compiled(char *text) {
    unsigned n;
    cfrt_lisp_init(heap, 1500);
    n = cfrt_lisp_compile(heap, text, code, 64);
    return n ? cfrt_lisp_vm(code, n) : 0u;      /* 0 when out of the subset */
}
static int closure(void) {
    cfrt_lisp_init(heap, 1500);
    (void)cfrt_lisp_eval(heap, "(define adder (lambda (a) (lambda (b) (+ a b))))");
    return cfrt_lisp_to_int(cfrt_lisp_eval(heap, "((adder 2) 3)"));
}
int main(void) {
    printf("%u\\n", compiled("(define five (lambda () 5)) (five)"));
    printf("%u\\n", compiled("(define sum5 (lambda (a b c d e) (+ a e))) (sum5 1 2 3 4 5)"));
    printf("%u\\n", compiled("(define f (lambda (a b c d e g h i j) a))"));
    printf("%u\\n", compiled("(define adder (lambda (a) (lambda (b) (+ a b))))"));
    printf("%u\\n", compiled("(define f (lambda (n) (g n)))"));
    printf("%d\\n", closure());
    return 0;
}
"""
    rc, out = build(limit_src, tmp, "lisp_limits")
    want_limits = "5\n6\n0\n0\n0\n5"   # and the CORE evaluator still closes over a
    assert rc == 0 and out == want_limits, f"lisp limits: got {out!r}, want {want_limits!r}"

    # CORE is native-only: a Verilog kernel that calls Lisp must be told so.
    c_path = os.path.join(tmp, "lisp_targets.c")
    with open(c_path, "w") as f:
        f.write(src)
    r = subprocess.run([CFABRIC, "--verilog", "-o", os.path.join(tmp, "lisp.v"), c_path],
                       capture_output=True, text=True)
    assert r.returncode != 0 and "is CORE" in r.stderr, r.stderr
    return out.splitlines()[0], "compiled C"


def case_lisp_fresh(tmp):
    """The generated Lisp unit must match src/runtime/lisp/lisp_core.c."""
    tool = os.path.join(ROOT, "tools", "gen_core_unit.py")
    source = os.path.join(ROOT, "src", "runtime", "lisp", "lisp_core.c")
    out = os.path.join(tmp, "lisp_core_unit.inc")
    r = subprocess.run([sys.executable, tool, out, source], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    with open(out) as f:
        generated = f.read()
    with open(os.path.join(ROOT, "src", "ir", "lisp_core_unit.inc")) as f:
        committed = f.read()
    assert generated == committed, (
        "src/ir/lisp_core_unit.inc is stale: python3 tools/gen_core_unit.py "
        "src/ir/lisp_core_unit.inc src/runtime/lisp/lisp_core.c")
    return "matches lisp_core.c", "native"


def case_lisp_vm_fresh(tmp):
    """The generated hardware-evaluator unit must match lisp_vm.c."""
    tool = os.path.join(ROOT, "tools", "gen_core_unit.py")
    source = os.path.join(ROOT, "src", "runtime", "lisp", "lisp_vm.c")
    out = os.path.join(tmp, "lisp_vm_unit.inc")
    r = subprocess.run([sys.executable, tool, out, source], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    generated = open(out).read()
    committed = open(os.path.join(ROOT, "src", "ir", "lisp_vm_unit.inc")).read()
    assert generated == committed, (
        "src/ir/lisp_vm_unit.inc is stale: python3 tools/gen_core_unit.py "
        "src/ir/lisp_vm_unit.inc src/runtime/lisp/lisp_vm.c")
    return "matches lisp_vm.c", "native"


def case_lisp_vm_capture_fresh(tmp):
    """The generated capture-evaluator unit must match lisp_vm_capture.c."""
    tool = os.path.join(ROOT, "tools", "gen_core_unit.py")
    source = os.path.join(ROOT, "src", "runtime", "lisp", "lisp_vm_capture.c")
    out = os.path.join(tmp, "lisp_vm_capture_unit.inc")
    r = subprocess.run([sys.executable, tool, out, source], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    generated = open(out).read()
    committed = open(os.path.join(ROOT, "src", "ir", "lisp_vm_capture_unit.inc")).read()
    assert generated == committed, (
        "src/ir/lisp_vm_capture_unit.inc is stale: python3 tools/gen_core_unit.py "
        "src/ir/lisp_vm_capture_unit.inc src/runtime/lisp/lisp_vm_capture.c")
    return "matches lisp_vm_capture.c", "native"


def case_bigint_lifetime(tmp):
    """Repeated sweeps must recycle slots without changing live handles."""
    if not shutil.which("cc"):
        return "skipped", "no cc"
    src = os.path.join(tmp, "bigint_lifetime.c")
    exe = os.path.join(tmp, "bigint_lifetime")
    with open(src, "w") as f:
        f.write(r"""
#include "bigint_core.c"
int main(void) {
    long long base = cfrt_bigint_parse("1237940039285380274899124224");
    long long epoch = cfrt_bigint_epoch();
    long long x = base;
    int sweeps = 0;
    for (int i = 0; i < 100000; i++) {
        x = cfrt_bigint_op('+', x, 1);
        if (cfrt_bigint_due(epoch)) {
            cfrt_bigint_mark(x);
            cfrt_bigint_sweep(epoch);
            sweeps++;
        }
    }
    if (!sweeps || bi_capacity > 4096) return 1;
    if (cfrt_bigint_op('-', x, base) != 100000) return 2;
    if (cfrt_bigint_op('+', base, 100000) != x) return 3;
    cfrt_bigint_clear();
    return bi_used || bi_bytes || bi_capacity;
}
""")
    subprocess.run(["cc", "-std=c99", "-I", os.path.join(ROOT, "src/runtime/bigint"),
                    src, "-lm", "-o", exe], check=True)
    subprocess.run([exe], check=True)
    return "bounded handle table across 100,000 additions", "native"


def case_bigint_fresh(tmp):
    tool = os.path.join(ROOT, "tools", "gen_core_unit.py")
    out = os.path.join(tmp, "bigint_core_unit.inc")
    source = "src/runtime/bigint/bigint_core.c"
    subprocess.run([sys.executable, tool, out, source], cwd=ROOT, check=True)
    with open(out) as generated, open(os.path.join(ROOT, "src/ir/bigint_core_unit.inc")) as committed:
        assert generated.read() == committed.read(), "regenerate bigint_core_unit.inc with gen_core_unit.py"
    return "matches shared integer runtime", "native"


def case_ts_node_fresh(tmp):
    """The embedded TypeScript units must match their runtime sources."""
    tool = os.path.join(ROOT, "tools", "gen_core_unit.py")
    units = {
        "node": ("utf8", "node", "buffer", "os", "fs", "path", "child_process", "crypto", "util", "callbacks", "events", "arrays", "collections", "url", "dirent", "prototypes", "descriptors", "regexp", "text", "globals", "views", "date", "fs_ops", "process", "async"),
        "object": ("object",),
        "error": ("error", "promise"),
        "search": ("search",),
        "bigint": ("bigint",),
    }
    for unit, names in units.items():
        sources = [f"src/runtime/ts/ts_{name}.c" for name in names]
        out = os.path.join(tmp, f"ts_{unit}_unit.inc")
        path = f"src/ir/ts_{unit}_unit.inc"
        subprocess.run([sys.executable, tool, out, *sources], cwd=ROOT, check=True)
        with open(out) as generated, open(os.path.join(ROOT, path)) as committed:
            assert generated.read() == committed.read(), (
                f"{path} is stale: python3 tools/gen_core_unit.py {path} " + " ".join(sources))
    return "matches TypeScript runtime sources", "native"


def case_json_fresh(tmp):
    """The generated JSON unit must match ts_json.c."""
    tool = os.path.join(ROOT, "tools", "gen_ts_json_unit.py")
    generated = subprocess.run([sys.executable, tool], capture_output=True, text=True)
    assert generated.returncode == 0, generated.stderr
    path = os.path.join(ROOT, "src", "ir", "ts_json_unit.inc")
    with open(path) as f:
        committed = f.read()
    assert generated.stdout == committed, (
        "src/ir/ts_json_unit.inc is stale: "
        "python3 tools/gen_ts_json_unit.py > src/ir/ts_json_unit.inc")
    return "matches ts_json.c", "native"


def case_prelude_fresh(tmp):
    """The generated TypeScript prelude must match its headers.

    A CORE unit is compiled without headers, so its layouts are text. Deriving
    that text by hand drifts silently; this is the check that it does not.
    """
    tool = os.path.join(ROOT, "tools", "gen_ts_core_prelude.py")
    generated = subprocess.run([sys.executable, tool], capture_output=True, text=True)
    assert generated.returncode == 0, generated.stderr
    path = os.path.join(ROOT, "src", "ir", "ts_core_prelude.inc")
    with open(path) as f:
        committed = f.read()
    assert generated.stdout == committed, (
        "src/ir/ts_core_prelude.inc is stale: "
        "python3 tools/gen_ts_core_prelude.py > src/ir/ts_core_prelude.inc")
    return "matches headers", "native"


def case_gc_fresh(tmp):
    """The generated GC core unit/header must match their sources."""
    tool = os.path.join(ROOT, "tools", "gen_core_unit.py")
    checks = [
        ("src/runtime/gc/gc_core.c", "src/ir/gc_core_unit.inc"),
        ("src/runtime/gc/gc_core.h", "src/ir/gc_core_header.inc"),
    ]
    for source_rel, committed_rel in checks:
        source = os.path.join(ROOT, source_rel)
        out = os.path.join(tmp, os.path.basename(committed_rel))
        r = subprocess.run([sys.executable, tool, out, source], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        generated = open(out).read()
        committed = open(os.path.join(ROOT, committed_rel)).read()
        assert generated == committed, (
            f"{committed_rel} is stale: python3 tools/gen_core_unit.py "
            f"{committed_rel} {source_rel}")
    return "matches gc_core.c and gc_core.h", "native"


def case_fiber_fresh(tmp):
    """The generated fiber core unit must match src/runtime/fiber/fiber_core.c."""
    tool = os.path.join(ROOT, "tools", "gen_core_unit.py")
    source = os.path.join(ROOT, "src", "runtime", "fiber", "fiber_core.c")
    out = os.path.join(tmp, "fiber_core_unit.inc")
    r = subprocess.run([sys.executable, tool, out, source], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    generated = open(out).read()
    committed = open(os.path.join(ROOT, "src", "ir", "fiber_core_unit.inc")).read()
    assert generated == committed, (
        "src/ir/fiber_core_unit.inc is stale: python3 tools/gen_core_unit.py "
        "src/ir/fiber_core_unit.inc src/runtime/fiber/fiber_core.c")
    return "matches fiber_core.c", "native"


def case_fiber_core(tmp):
    """The shared fiber CORE runtime yields, resumes and completes."""
    src = """
#include <stdio.h>
static int vals[4];
static void *entry(void *arg) {
    int base = *(int *)arg;
    vals[0] = base;
    vals[1] = base + 1;
    void *r = cfrt_fiber_yield((void *)&vals[1]);
    vals[2] = *(int *)r;
    return (void *)&vals[2];
}
int main(void) {
    int start = 10, resume = 30;
    void *f = cfrt_fiber_create((void *)entry, (void *)&start, 0);
    void *y = cfrt_fiber_resume(f, (void *)&start);
    printf("%d %u %d\\n", *(int *)y, cfrt_fiber_done(f), vals[0]);
    void *d = cfrt_fiber_resume(f, (void *)&resume);
    printf("%d %u %d\\n", *(int *)d, cfrt_fiber_done(f), vals[2]);
    cfrt_fiber_free(f);
    return 0;
}
"""
    rc, out = build(src, tmp, "fiber_core")
    want = "11 0 10\n30 1 30"
    assert rc == 0 and out == want, f"fiber core: rc={rc} out={out!r}"
    c_path = os.path.join(tmp, "fiber_core.c")
    if shutil.which("cc"):
        exe = os.path.join(tmp, "fiber_core_exe")
        r = subprocess.run([CFABRIC, "--exe", "-o", exe, c_path],
                           capture_output=True, text=True)
        assert r.returncode == 0, f"fiber core --exe failed: {r.stderr[-800:]}"
        run = subprocess.run([exe], capture_output=True, text=True)
        assert run.returncode == 0 and run.stdout.strip() == want, \
            f"fiber core --exe: got {run.stdout!r}, want {want!r}"
    link = subprocess.run([CFABRIC, "--link", c_path], capture_output=True, text=True)
    assert link.returncode == 0 and link.stdout.strip() == want, \
        f"fiber core --link: rc={link.returncode} out={link.stdout!r} err={link.stderr!r}"
    return "create/yield/resume/done/free; JIT, --exe, --link", "native"


def case_shared_cores_fresh(tmp):
    """Generated units/header for the shared map, UTF-8 and IC cores match."""
    tool = os.path.join(ROOT, "tools", "gen_core_unit.py")
    checks = [
        ("src/runtime/obj/obj_core.c", "src/ir/obj_core_unit.inc"),
        ("src/runtime/vec/vec_core.c", "src/ir/vec_core_unit.inc"),
        ("src/runtime/map/ordered_map.c", "src/ir/map_core_unit.inc"),
        ("src/runtime/str/utf8_core.c", "src/ir/utf8_core_unit.inc"),
        ("src/runtime/ic/ic_core.c", "src/ir/ic_core_unit.inc"),
        ("src/runtime/ic/ic_core.h", "src/ir/ic_core_header.inc"),
        ("src/runtime/buf/buf_core.c", "src/ir/buf_core_unit.inc"),
    ]
    for source_rel, committed_rel in checks:
        source = os.path.join(ROOT, source_rel)
        out = os.path.join(tmp, os.path.basename(committed_rel))
        r = subprocess.run([sys.executable, tool, out, source], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        generated = open(out).read()
        committed = open(os.path.join(ROOT, committed_rel)).read()
        assert generated == committed, (
            f"{committed_rel} is stale: python3 tools/gen_core_unit.py "
            f"{committed_rel} {source_rel}")
    return "matches map/utf8/ic sources", "native"


def case_map_core(tmp):
    """The shared ordered map preserves insertion order, updates and grows."""
    src = r"""
#include <stdio.h>
static unsigned long long key_hash(const void *p) {
    return *(const unsigned long long *)p * 11400714819323198485ull;
}
static int key_eq(const void *a, const void *b) {
    return *(const unsigned long long *)a == *(const unsigned long long *)b;
}
int main(void) {
    void *m = cfrt_omap_create(8u, 8u, (void *)key_hash, (void *)key_eq);
    unsigned long long k = 5, v = 50, k2 = 2, v2 = 20, missing = 99;
    cfrt_omap_set(m, &k, &v);
    cfrt_omap_set(m, &k2, &v2);
    v = 55;
    cfrt_omap_set(m, &k, &v);
    printf("%llu %llu %llu %llu %d\n",
           (unsigned long long)cfrt_omap_count(m),
           *(unsigned long long *)cfrt_omap_key_at(m, 0),
           *(unsigned long long *)cfrt_omap_get(m, &k),
           *(unsigned long long *)cfrt_omap_get(m, &k2),
           cfrt_omap_get(m, &missing) == 0);
    for (unsigned long long i = 0; i < 40; i++) {
        unsigned long long val = i * 3;
        cfrt_omap_set(m, &i, &val);
    }
    printf("%llu %llu %llu\n",
           (unsigned long long)cfrt_omap_count(m),
           *(unsigned long long *)cfrt_omap_key_at(m, 39),
           *(unsigned long long *)cfrt_omap_val_at(m, 39));
    cfrt_omap_free(m);
    return 0;
}
"""
    rc, out = build(src, tmp, "map_core")
    want = "2 5 55 20 1\n40 39 117"
    assert rc == 0 and out == want, f"map core: rc={rc} out={out!r}"
    return "insert/update/lookup/order/grow", "native"


def case_utf8_core(tmp):
    """The shared UTF-8/string core counts, hashes, searches and decodes."""
    src = r"""
#include <stdio.h>
int main(void) {
    const char *s = "a\xc3\xa9\xe2\x82\xac\xf0\x9f\x98\x80";
    unsigned char enc[4] = {0, 0, 0, 0};
    unsigned long long elen = (unsigned long long)cfrt_utf8_encode(233, enc);
    printf("%llu %llu %u %u %u\n",
           (unsigned long long)cfrt_utf8_count("a\xc3\xa9\xe2\x82\xac", 6),
           (unsigned long long)cfrt_str_hash("hello", 5),
           (unsigned)cfrt_str_contains("hello", 5, "ell", 3),
           (unsigned)cfrt_str_contains("hello", 5, "xyz", 3),
           (unsigned)cfrt_str_contains("hello", 5, "", 0));
    printf("%d %d %d %d %d\n",
           (int)cfrt_utf8_decode(s, 10),
           (int)cfrt_utf8_decode(s + 1, 9),
           (int)cfrt_utf8_decode(s + 3, 7),
           (int)cfrt_utf8_decode(s + 6, 4),
           (int)cfrt_utf8_decode(s + 1, 1));
    printf("%llu %llu %llu %llu %llu %llu\n",
           (unsigned long long)cfrt_utf8_decode_len(0xe2),
           (unsigned long long)cfrt_utf8_decode_len(0x80),
           (unsigned long long)cfrt_utf8_encode_len(128512),
           elen,
           (unsigned long long)enc[0],
           (unsigned long long)enc[1]);
    printf("%llu %llu %llu %llu %llu\n",
           (unsigned long long)cfrt_utf8_cp_to_byte(s, 10, 0),
           (unsigned long long)cfrt_utf8_cp_to_byte(s, 10, 1),
           (unsigned long long)cfrt_utf8_cp_to_byte(s, 10, 2),
           (unsigned long long)cfrt_utf8_cp_to_byte(s, 10, 3),
           (unsigned long long)cfrt_utf8_cp_to_byte(s, 10, 4));
    printf("%llu %llu %llu %d %d\n",
           (unsigned long long)cfrt_str_find("hello", 5, "ll", 2),
           (unsigned long long)cfrt_str_find("hello", 5, "l", 1),
           (unsigned long long)cfrt_str_find("hello", 5, "h", 1),
           (int)(cfrt_str_find("hello", 5, "ell", 3) == 1),
           (int)(cfrt_str_find("hello", 5, "", 0) == 0));
    return 0;
}
"""
    rc, out = build(src, tmp, "utf8_core")
    want = ("3 25347132070217633 1 0 1\n"
            "97 233 8364 128512 -1\n"
            "3 0 4 2 195 169\n"
            "0 1 3 6 10\n"
            "2 2 0 1 1")
    assert rc == 0 and out == want, f"utf8 core: rc={rc} out={out!r}"
    return "count/hash/search/decode/encode/offset", "native"


def case_ic_core(tmp):
    """The shared monomorphic inline cache hits, misses and invalidates."""
    src = r"""
#include <stdio.h>
typedef struct CfRtICEntry {
    unsigned long long key1;
    unsigned long long key2;
    void *value;
    unsigned int valid;
    unsigned long long key1_b;
    unsigned long long key2_b;
    void *value_b;
    unsigned int valid_b;
} CfRtICEntry;
static int calls;
static int slots[4];
static void *resolve(unsigned long long k1, unsigned long long k2) {
    calls++;
    slots[calls & 3] = (int)(k1 * 10 + k2);
    return (void *)&slots[calls & 3];
}
int main(void) {
    CfRtICEntry e = {0, 0, 0, 0, 0, 0, 0, 0};
    int *a = (int *)cfrt_ic_get(&e, 1, 2, (void *)resolve);
    int va = *a;
    int *b = (int *)cfrt_ic_get(&e, 1, 2, (void *)resolve);
    int *c = (int *)cfrt_ic_get(&e, 3, 4, (void *)resolve);
    int after_two = calls;
    int *c2 = (int *)cfrt_ic_get(&e, 1, 2, (void *)resolve);
    cfrt_ic_clear(&e);
    int *d = (int *)cfrt_ic_get(&e, 3, 4, (void *)resolve);
    printf("%d %d %d %d %d %d %d\n",
           va, *b, a == b, after_two, c2 == a, calls, c == d);
    return 0;
}
"""
    rc, out = build(src, tmp, "ic_core")
    want = "12 12 1 2 1 3 0"
    assert rc == 0 and out == want, f"ic core: rc={rc} out={out!r}"
    return "hit/miss/clear", "native"


def case_buf_core(tmp):
    """The shared growable buffer/byte-string core pushes, pops, grows and frees."""
    src = r"""
#include <stdio.h>
int main(void) {
    void *v = cfrt_buf_new(4u, 2u);
    int a = 10, b = 20, c = 30, out = 0;
    cfrt_buf_push(v, &a);
    cfrt_buf_push(v, &b);
    cfrt_buf_push(v, &c);
    int popped = cfrt_buf_pop(v, &out);
    int *p0 = (int *)cfrt_buf_get(v, 0u);
    int *p1 = (int *)cfrt_buf_get(v, 1u);
    printf("%lu %d %d %d %d %d\n",
           (unsigned long)cfrt_buf_len(v), popped, out, *p0, *p1,
           cfrt_buf_get(v, 99u) == 0);
    cfrt_buf_clear(v);
    printf("%lu %d\n", (unsigned long)cfrt_buf_len(v), cfrt_buf_pop(v, &out));
    cfrt_buf_free(v);

    void *s = cfrt_buf_new(1u, 4u);
    cfrt_buf_push_bytes(s, "hi ", 3u);
    cfrt_buf_push_bytes(s, "cf", 2u);
    unsigned char nul = 0u;
    cfrt_buf_push(s, &nul);
    printf("%s %lu\n", (char *)cfrt_buf_data(s), (unsigned long)cfrt_buf_len(s));
    cfrt_buf_free(s);
    return 0;
}
"""
    rc, out = build(src, tmp, "buf_core")
    want = "2 1 30 10 20 1\n0 0\nhi cf 6"
    assert rc == 0 and out == want, f"buf core: rc={rc} out={out!r}"
    return "new/push/pop/get/clear/push_bytes/free", "native"


def case_q_core(tmp):
    """The statevector simulator: a CORE unit written in ordinary C."""
    src = r"""
#include <stdio.h>
int main(void) {
    void *q;
    long long i, ones = 0, agree = 0, same, extra;
    cfrt_q_seed(12345);
    for (i = 0; i < 100; i++) {
        q = cfrt_q_alloc(2);
        cfrt_q_gate1(q, 0, 0, 0.0);
        cfrt_q_gate2(q, 0, 1, 0, 0.0);
        {
            long long a = cfrt_q_measure(q, 0);
            long long b = cfrt_q_measure(q, 1);
            if (a) ones++;
            if (a == b) agree++;
        }
        cfrt_q_free(q);
    }
    printf("bell %d %lld\n", ones > 0 && ones < 100, agree);
    q = cfrt_q_alloc(1);
    cfrt_q_gate1(q, 0, 0, 0.0);
    cfrt_q_gate1(q, 0, 0, 0.0);
    printf("hh %.4f\n", cfrt_q_prob(q, 0));
    cfrt_q_gate1(q, 0, 1, 0.0);
    printf("x %.4f\n", cfrt_q_prob(q, 0));
    cfrt_q_free(q);
    q = cfrt_q_alloc(1);
    cfrt_q_gate1(q, 0, 0, 0.0);
    cfrt_q_gate1(q, 0, 8, 3.14159265358979323846);
    cfrt_q_gate1(q, 0, 0, 0.0);
    printf("rz %.4f\n", cfrt_q_prob(q, 0));
    cfrt_q_free(q);
    q = cfrt_q_alloc(1);
    cfrt_q_gate1(q, 0, 0, 0.0);
    cfrt_q_gate1(q, 0, 5, 0.0);
    cfrt_q_gate1(q, 0, 0, 0.0);
    printf("t %.4f\n", cfrt_q_prob(q, 0));
    cfrt_q_free(q);
    q = cfrt_q_alloc(2);
    cfrt_q_gate1(q, 0, 1, 0.0);
    cfrt_q_gate2(q, 0, 1, 0, 0.0);
    printf("cx %.4f %.4f\n", cfrt_q_prob(q, 0), cfrt_q_prob(q, 1));
    cfrt_q_free(q);
    q = cfrt_q_alloc(2);
    cfrt_q_gate1(q, 0, 1, 0.0);
    cfrt_q_gate2(q, 0, 1, 3, 0.0);
    printf("swap %.4f %.4f\n", cfrt_q_prob(q, 0), cfrt_q_prob(q, 1));
    cfrt_q_free(q);
    q = cfrt_q_alloc(3);
    cfrt_q_gate1(q, 0, 1, 0.0);
    cfrt_q_gate1(q, 1, 1, 0.0);
    cfrt_q_gate3(q, 0, 1, 2, 0);
    printf("ccx %.4f\n", cfrt_q_prob(q, 2));
    cfrt_q_free(q);
    q = cfrt_q_alloc(1);
    cfrt_q_gate1(q, 0, 0, 0.0);
    cfrt_q_reset(q, 0);
    printf("reset %.4f\n", cfrt_q_prob(q, 0));
    cfrt_q_free(q);
    cfrt_q_seed(42);
    q = cfrt_q_alloc(1); cfrt_q_gate1(q, 0, 0, 0.0);
    same = cfrt_q_measure(q, 0); cfrt_q_free(q);
    cfrt_q_seed(42);
    q = cfrt_q_alloc(1); cfrt_q_gate1(q, 0, 0, 0.0);
    printf("seed %d\n", same == cfrt_q_measure(q, 0));
    cfrt_q_free(q);
    q = cfrt_q_alloc(2);
    cfrt_q_gate1(q, 0, 0, 0.0);
    cfrt_q_gate2(q, 0, 1, 0, 0.0);
    same = cfrt_q_sample(q, 3);
    printf("sample %d\n", same == 0 || same == 3);
    cfrt_q_free(q);
    q = cfrt_q_alloc(1);
    cfrt_q_bitflip(q, 0, 1.0);
    printf("bitflip %.4f\n", cfrt_q_prob(q, 0));
    cfrt_q_free(q);
    q = cfrt_q_alloc(1);
    cfrt_q_gate1(q, 0, 0, 0.0);
    cfrt_q_phaseflip(q, 0, 1.0);
    cfrt_q_gate1(q, 0, 0, 0.0);
    printf("phaseflip %.4f\n", cfrt_q_prob(q, 0));
    cfrt_q_free(q);
    q = cfrt_q_alloc(1);
    cfrt_q_gate1(q, 0, 1, 0.0);
    cfrt_q_depolarize(q, 0, 0.0);
    printf("depol %.4f\n", cfrt_q_prob(q, 0));
    cfrt_q_free(q);
    extra = cfrt_q_alloc(12) != 0;
    printf("bounds %d %d %d\n", cfrt_q_alloc(0) == 0, cfrt_q_alloc(25) == 0,
           extra);
    cfrt_q_free(cfrt_q_alloc(12));
    return 0;
}
"""
    rc, out = build(src, tmp, "q_core")
    want = ("bell 1 100\nhh 0.0000\nx 1.0000\nrz 1.0000\nt 0.1464\n"
            "cx 1.0000 1.0000\nswap 0.0000 1.0000\nccx 1.0000\nreset 0.0000\n"
            "seed 1\nsample 1\nbitflip 1.0000\nphaseflip 1.0000\ndepol 1.0000\n"
            "bounds 1 1 1")
    assert rc == 0 and out == want, f"q core: rc={rc} out={out!r} want={want!r}"
    return "statevector + gates + measure", "native"


def case_dm(tmp):
    """Density-matrix runtime: mixed-state gates, channels, probabilities, purity."""
    src = r"""
#include <stdio.h>
int main(void) {
    void *d = cfrt_dm_alloc(2);
    cfrt_dm_gate1(d, 0, 0, 0.0);          /* H */
    cfrt_dm_gate2(d, 0, 1, 0, 0.0);       /* CX -> Bell */
    printf("bell %.4f %.4f %.4f\n", cfrt_dm_prob(d, 0), cfrt_dm_prob(d, 1),
           cfrt_dm_purity(d));
    printf("idx %.4f %.4f\n", cfrt_dm_prob_index(d, 0), cfrt_dm_prob_index(d, 3));
    cfrt_dm_depolarize(d, 0, 1.0);
    printf("depol %.4f\n", cfrt_dm_prob(d, 0));
    cfrt_dm_free(d);

    d = cfrt_dm_alloc(1);
    cfrt_dm_bitflip(d, 0, 0.5);
    printf("bitflip %.4f %.4f\n", cfrt_dm_prob(d, 0), cfrt_dm_purity(d));
    cfrt_dm_free(d);

    d = cfrt_dm_alloc(1);
    cfrt_dm_gate1(d, 0, 0, 0.0);
    cfrt_dm_phaseflip(d, 0, 1.0);
    cfrt_dm_gate1(d, 0, 0, 0.0);
    printf("phaseflip %.4f\n", cfrt_dm_prob(d, 0));
    cfrt_dm_free(d);

    d = cfrt_dm_alloc(4);
    cfrt_dm_u3(d, 1, 1.0, 2.0, 3.0);
    cfrt_dm_gate1(d, 0, 0, 0.0);
    printf("big %.4f %d\n", cfrt_dm_purity(d), cfrt_dm_alloc(11) == 0);
    cfrt_dm_free(d);

    d = cfrt_dm_alloc(2);
    cfrt_dm_gate1(d, 0, 0, 0.0);
    cfrt_dm_gate2(d, 0, 1, 0, 0.0);
    printf("re %.4f %.4f im %.4f\n", cfrt_dm_re(d, 0, 0), cfrt_dm_re(d, 0, 3),
           cfrt_dm_im(d, 0, 3));
    cfrt_dm_free(d);

    d = cfrt_dm_alloc(2);
    cfrt_dm_gate1(d, 0, 0, 0.0);
    cfrt_dm_cgate(d, 1LL, 1, 1, 0.0);
    printf("cgate %.4f %.4f\n", cfrt_dm_prob(d, 1), cfrt_dm_purity(d));
    cfrt_dm_free(d);

    d = cfrt_dm_alloc(1);
    cfrt_dm_gate1(d, 0, 0, 0.0);
    cfrt_dm_phase_mask(d, 1LL, 3.14159265358979323846);
    cfrt_dm_gate1(d, 0, 0, 0.0);
    printf("pmask %.4f\n", cfrt_dm_prob(d, 0));
    cfrt_dm_free(d);

    d = cfrt_dm_alloc(3);
    cfrt_dm_gate1(d, 0, 1, 0.0);
    cfrt_dm_gate1(d, 1, 1, 0.0);
    cfrt_dm_gate3(d, 0, 1, 2, 0);
    printf("gate3 %.4f\n", cfrt_dm_prob(d, 2));
    cfrt_dm_free(d);

    d = cfrt_dm_alloc(2);
    cfrt_dm_gate1(d, 0, 0, 0.0);
    cfrt_dm_gate2(d, 0, 1, 0, 0.0);
    cfrt_dm_reset(d, 0);
    printf("reset %.4f %.4f\n", cfrt_dm_prob(d, 0), cfrt_dm_prob(d, 1));
    cfrt_dm_free(d);

    d = cfrt_dm_alloc(1);
    cfrt_dm_gate1(d, 0, 1, 0.0);
    cfrt_dm_amplitude_damp(d, 0, 0.25);
    printf("damp %.4f\n", cfrt_dm_prob(d, 0));
    cfrt_dm_free(d);

    d = cfrt_dm_alloc(1);
    cfrt_dm_gate1(d, 0, 1, 0.0);
    printf("dmeas %lld %.1f\n", cfrt_dm_measure(d, 0), cfrt_dm_prob(d, 0));
    cfrt_dm_free(d);

    d = cfrt_dm_alloc(1);
    cfrt_dm_bitflip(d, 0, 0.5);
    printf("lent %.4f %.4f\n", cfrt_dm_purity(d), cfrt_dm_linear_entropy(d));
    cfrt_dm_free(d);
    return 0;
}
"""
    rc, out = build(src, tmp, "dm")
    want = ("bell 0.5000 0.5000 1.0000\nidx 0.5000 0.5000\n"
            "depol 0.5000\nbitflip 0.5000 0.5000\nphaseflip 1.0000\n"
            "big 1.0000 1\nre 0.5000 0.5000 im 0.0000\n"
            "cgate 0.5000 1.0000\npmask 1.0000\ngate3 1.0000\n"
            "reset 0.0000 0.5000\ndamp 0.7500\ndmeas 1 1.0\n"
            "lent 0.5000 0.5000")
    assert rc == 0 and out == want, f"dm core: rc={rc} out={out!r} want={want!r}"
    return "density matrix gates/channels/purity", "native"


def case_dm_fresh(tmp):
    tool = os.path.join(ROOT, "tools", "gen_core_unit.py")
    out = os.path.join(tmp, "qdm_core_unit.inc")
    source = os.path.join(ROOT, "src", "runtime", "q", "qdm_core.c")
    r = subprocess.run([sys.executable, tool, out, source], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    assert open(out).read() == open(os.path.join(ROOT, "src", "ir", "qdm_core_unit.inc")).read(), \
        "regenerate qdm_core_unit.inc with gen_core_unit.py"
    return "matches qdm_core.c", "native"


def case_st(tmp):
    """Stabilizer runtime: compare marginals with the statevector backend,
    check X/Y-basis measurement correlations and 64-qubit bounds."""
    src = r"""
#include <stdio.h>
static void check(const char *tag, void *q, void *st, int n) {
    int i;
    double diff = 0.0, d;
    for (i = 0; i < n; i++) {
        d = cfrt_q_prob(q, i) - cfrt_st_prob(st, i);
        if (d < 0) d = -d;
        if (d > diff) diff = d;
    }
    printf("%s %.4f\n", tag, diff);
}
int main(void) {
    void *q = cfrt_q_alloc(4);
    void *st = cfrt_st_alloc(4);
    void *c;
    long long smp;
    int m0, m1, i;
    cfrt_q_gate1(q, 0, 0, 0.0); cfrt_st_gate1(st, 0, 0);
    check("h0", q, st, 4);
    cfrt_q_gate1(q, 0, 4, 0.0); cfrt_st_gate1(st, 0, 4);
    cfrt_q_gate2(q, 0, 1, 0, 0.0); cfrt_st_gate2(st, 0, 1, 0);
    check("cx", q, st, 4);
    cfrt_q_gate1(q, 1, 0, 0.0); cfrt_st_gate1(st, 1, 0);
    cfrt_q_gate2(q, 1, 2, 1, 0.0); cfrt_st_gate2(st, 1, 2, 1);
    cfrt_q_gate2(q, 2, 3, 3, 0.0); cfrt_st_gate2(st, 2, 3, 2);
    check("cz_swap", q, st, 4);
    cfrt_q_gate2(q, 0, 2, 2, 0.0); cfrt_st_gate2(st, 0, 2, 3);
    cfrt_q_gate1(q, 3, 9, -1.5707963267948966); cfrt_st_gate1(st, 3, 5);
    cfrt_q_gate1(q, 1, 2, 0.0); cfrt_st_gate1(st, 1, 2);
    cfrt_q_gate1(q, 2, 0, 0.0); cfrt_st_gate1(st, 2, 0);
    check("cy_sdg_y_h", q, st, 4);
    cfrt_q_gate2(q, 3, 0, 0, 0.0); cfrt_st_gate2(st, 3, 0, 0);
    cfrt_q_gate1(q, 1, 0, 0.0); cfrt_st_gate1(st, 1, 0);
    cfrt_q_gate2(q, 2, 3, 1, 0.0); cfrt_st_gate2(st, 2, 3, 1);
    cfrt_q_gate1(q, 0, 4, 0.0); cfrt_st_gate1(st, 0, 4);
    cfrt_q_gate2(q, 1, 2, 0, 0.0); cfrt_st_gate2(st, 1, 2, 0);
    cfrt_q_gate1(q, 2, 9, -1.5707963267948966); cfrt_st_gate1(st, 2, 5);
    check("more", q, st, 4);
    cfrt_q_free(q);
    cfrt_st_free(st);

    st = cfrt_st_alloc(1);
    cfrt_st_gate1(st, 0, 0);
    cfrt_st_gate1(st, 0, 4);
    m0 = (int)cfrt_st_measure(st, 0, 2);
    cfrt_st_free(st);
    st = cfrt_st_alloc(1);
    cfrt_st_gate1(st, 0, 0);
    cfrt_st_gate1(st, 0, 5);
    m1 = (int)cfrt_st_measure(st, 0, 2);
    cfrt_st_free(st);
    printf("ybasis %d %d\n", m0, m1);

    st = cfrt_st_alloc(2);
    cfrt_st_gate1(st, 0, 0);
    cfrt_st_gate2(st, 0, 1, 0);
    m0 = (int)cfrt_st_measure(st, 0, 1);
    m1 = (int)cfrt_st_measure(st, 1, 1);
    printf("bellx %d\n", m0 == m1);
    cfrt_st_free(st);

    st = cfrt_st_alloc(2);
    cfrt_st_gate1(st, 0, 0);
    cfrt_st_gate2(st, 0, 1, 0);
    printf("before %d\n", (int)(cfrt_st_prob(st, 0) * 100.0));
    m0 = (int)cfrt_st_measure(st, 0, 2);
    m1 = (int)cfrt_st_measure(st, 1, 2);
    printf("belly %d\n", m0 != m1);
    cfrt_st_free(st);

    st = cfrt_st_alloc(64);
    printf("bounds %d %d %d\n", cfrt_st_alloc(0) == 0, cfrt_st_alloc(1025) == 0, st != 0);
    cfrt_st_free(st);

    st = cfrt_st_alloc(2);
    cfrt_st_gate1(st, 0, 0);
    cfrt_st_gate2(st, 0, 1, 0);
    printf("expectbell %lld %lld %lld %lld\n",
           (long long)cfrt_st_expect(st, 3ULL, 0ULL),
           (long long)cfrt_st_expect(st, 0ULL, 3ULL),
           (long long)cfrt_st_expect(st, 3ULL, 3ULL),
           (long long)cfrt_st_expect(st, 1ULL, 2ULL));
    cfrt_st_free(st);

    st = cfrt_st_alloc(100);
    cfrt_st_gate1(st, 0, 0);
    for (i = 1; i < 100; i++) cfrt_st_gate2(st, i - 1, i, 0);
    printf("ghz100 %.2f %.2f\n", cfrt_st_prob(st, 0), cfrt_st_prob(st, 99));
    printf("expect100 %lld %lld\n", (long long)cfrt_st_expect(st, 0ULL, 3ULL),
           (long long)cfrt_st_expect(st, 0ULL, 1ULL));
    c = cfrt_st_clone(st);
    m0 = (int)cfrt_st_measure(c, 0, 0);
    m1 = 1;
    for (i = 1; i < 100; i++) if ((int)cfrt_st_measure(c, i, 0) != m0) m1 = 0;
    printf("clone100 %d %.2f\n", m1, cfrt_st_prob(st, 0));
    cfrt_st_free(c);
    smp = cfrt_st_sample(st, 1LL << 7);
    printf("sample100 %d\n", smp == 0 || smp == (1LL << 7));
    cfrt_st_reset(st, 0);
    printf("streset %.0f\n", cfrt_st_prob(st, 0));
    cfrt_st_free(st);
    return 0;
}
"""
    rc, out = build(src, tmp, "st_core")
    want = ("h0 0.0000\ncx 0.0000\ncz_swap 0.0000\ncy_sdg_y_h 0.0000\nmore 0.0000\n"
            "ybasis 0 1\nbellx 1\nbefore 50\nbelly 1\nbounds 1 1 1\n"
            "expectbell 1 1 -1 0\nghz100 0.50 0.50\nexpect100 1 0\n"
            "clone100 1 0.50\nsample100 1\nstreset 0")
    assert rc == 0 and out == want, f"stab core: rc={rc} out={out!r} want={want!r}"
    return "tableau gates + X/Y measurement", "native"


def case_st_fresh(tmp):
    tool = os.path.join(ROOT, "tools", "gen_core_unit.py")
    out = os.path.join(tmp, "stab_core_unit.inc")
    source = os.path.join(ROOT, "src", "runtime", "q", "stab_core.c")
    r = subprocess.run([sys.executable, tool, out, source], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    assert open(out).read() == open(os.path.join(ROOT, "src", "ir", "stab_core_unit.inc")).read(), \
        "regenerate stab_core_unit.inc with gen_core_unit.py"
    return "matches stab_core.c", "native"


def case_q_fresh(tmp):
    """The generated simulator unit must match src/runtime/q/q_core.c."""
    tool = os.path.join(ROOT, "tools", "gen_core_unit.py")
    out = os.path.join(tmp, "q_core_unit.inc")
    source = os.path.join(ROOT, "src", "runtime", "q", "q_core.c")
    r = subprocess.run([sys.executable, tool, out, source], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    generated = open(out).read()
    committed = open(os.path.join(ROOT, "src", "ir", "q_core_unit.inc")).read()
    assert generated == committed, (
        "src/ir/q_core_unit.inc is stale: python3 tools/gen_core_unit.py "
        "src/ir/q_core_unit.inc src/runtime/q/q_core.c")
    return "matches q_core.c", "native"


def case_gc_core(tmp):
    """The shared tracing GC core allocates, traces, collects and stresses."""
    src = """
#include <stdio.h>
typedef struct Node { int v; struct Node *next; } Node;
static void *heap;
static Node *root;
static void trace(void *ctx, void *obj, unsigned int kind) {
    (void)ctx; (void)kind;
    Node *n = (Node *)obj;
    if (n->next) cfrt_gc_mark(heap, n->next);
}
static void roots(void *ctx) {
    (void)ctx;
    if (root) cfrt_gc_mark(heap, root);
}
int main(void) {
    heap = cfrt_gc_init();
    cfrt_gc_set_trace(heap, (void *)trace, 0, heap);
    cfrt_gc_set_root(heap, (void *)roots, heap);
    root = (Node *)cfrt_gc_alloc(heap, sizeof(Node), 1u);
    root->v = 7; root->next = 0;
    for (int i = 0; i < 5; i++) {
        Node *n = (Node *)cfrt_gc_alloc(heap, sizeof(Node), 1u);
        n->v = i; n->next = root; root = n;
    }
    int sum = 0;
    for (Node *n = root; n; n = n->next) sum += n->v;
    printf("%d\\n", sum);
    cfrt_gc_set_stress(heap, 1u);
    Node *keep = (Node *)cfrt_gc_alloc(heap, sizeof(Node), 1u);
    keep->v = 99; keep->next = 0;
    root = keep;
    cfrt_gc_collect(heap);
    printf("%d\\n", root->v);
    return 0;
}
"""
    rc, out = build(src, tmp, "gc_core")
    assert rc == 0 and out == "17\n99", f"gc core: rc={rc} out={out!r}"
    return "alloc/trace/collect/stress", "native"


def case_deterministic(tmp):
    src = """
int main(void) {
    return (int)(cfrt_crc32(0u, 0x61u) ^ (unsigned)cfrt_sat_add_i16(1, 2));
}
"""
    c_path = os.path.join(tmp, "det.c")
    with open(c_path, "w") as f:
        f.write(src)
    outs = []
    for _ in range(2):
        # The netlist is dumped on stderr and the process then runs main, so the
        # exit status is the program's own; only the dump is compared.
        r = subprocess.run([CFABRIC, "--netlist", c_path], capture_output=True, text=True)
        assert "IP Core:" in r.stderr, r.stderr[-500:]
        outs.append(r.stderr)
    assert outs[0] == outs[1], "synthesized netlist is not deterministic"
    return "stable", "native"


def case_list(tmp):
    r = subprocess.run([CFABRIC, "--rt-list"], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    for name in ("cfrt_crc32", "cfrt_sat_add_i16", "cfrt_mix32", "cfrt_sched_next",
                 "cfrt_actor_init", "cfrt_actor_send", "cfrt_actor_recv",
                 "cfrt_actor_ready", "cfrt_actor_next", "cfrt_pool8_alloc",
                 "cfrt_block_copy8", "cfrt_block_fill8", "cfrt_gc_init",
                 "cfrt_gc_alloc", "cfrt_gc_mark", "cfrt_gc_collect",
                 "cfrt_fiber_create", "cfrt_fiber_resume", "cfrt_fiber_yield",
                 "cfrt_omap_create", "cfrt_omap_get", "cfrt_utf8_count",
                 "cfrt_utf8_decode", "cfrt_utf8_decode_len",
                 "cfrt_utf8_encode", "cfrt_utf8_encode_len",
                 "cfrt_utf8_cp_to_byte", "cfrt_str_hash", "cfrt_str_find",
                 "cfrt_ic_get", "cfrt_ic_clear",
                 "cfrt_buf_new", "cfrt_buf_free", "cfrt_buf_len",
                 "cfrt_buf_cap", "cfrt_buf_data", "cfrt_buf_clear",
                 "cfrt_buf_push", "cfrt_buf_pop", "cfrt_buf_get",
                 "cfrt_buf_push_bytes"):
        assert name in r.stdout, f"{name} missing from --rt-list: {r.stdout}"
    for name in ("cfrt_q_alloc", "cfrt_q_free", "cfrt_q_gate1", "cfrt_q_u3",
                 "cfrt_q_gate2", "cfrt_q_gate3", "cfrt_q_cgate",
                 "cfrt_q_phase_mask", "cfrt_q_measure", "cfrt_q_reset",
                 "cfrt_q_prob", "cfrt_q_re", "cfrt_q_im", "cfrt_q_sample",
                 "cfrt_q_bitflip", "cfrt_q_phaseflip", "cfrt_q_depolarize",
                 "cfrt_q_seed"):
        assert name in r.stdout, f"{name} missing from --rt-list: {r.stdout}"
    for name in ("cfrt_dm_alloc", "cfrt_dm_free", "cfrt_dm_gate1", "cfrt_dm_u3",
                 "cfrt_dm_gate2", "cfrt_dm_bitflip", "cfrt_dm_phaseflip",
                 "cfrt_dm_depolarize", "cfrt_dm_prob", "cfrt_dm_prob_index",
                 "cfrt_dm_purity", "cfrt_dm_seed", "cfrt_dm_cgate",
                 "cfrt_dm_phase_mask", "cfrt_dm_gate3", "cfrt_dm_reset",
                 "cfrt_dm_amplitude_damp", "cfrt_dm_measure", "cfrt_dm_re",
                 "cfrt_dm_im", "cfrt_dm_linear_entropy"):
        assert name in r.stdout, f"{name} missing from --rt-list: {r.stdout}"
    for name in ("cfrt_st_alloc", "cfrt_st_free", "cfrt_st_seed", "cfrt_st_gate1",
                 "cfrt_st_gate2", "cfrt_st_measure", "cfrt_st_prob", "cfrt_st_clone",
                 "cfrt_st_reset", "cfrt_st_sample", "cfrt_st_expect"):
        assert name in r.stdout, f"{name} missing from --rt-list: {r.stdout}"
    assert "[native only: compiled C]" in r.stdout, f"CORE not marked in --rt-list: {r.stdout}"
    assert re.search(r"^cf_map_insert\s+u64\(void \*, void \*, u64, void \*, void \*\)",
                     r.stdout, re.M), "cf_map_insert must include its old-value output pointer"
    return "listed", "native"


def case_no_capability(tmp):
    src = """
#include <stdio.h>
int main(void) { printf("%d\\n", 6 * 7); return 0; }
"""
    rc, out = build(src, tmp, "plain")
    assert rc == 0 and out == "42", f"plain program changed: {out}"
    return out, "native"


CASES = [
    ("crc32", case_crc32),
    ("sat_add", case_sat_add),
    ("rtl_sat", case_rtl_sat),
    ("ring_native", case_ring_native),
    ("ring_rtl", case_ring_rtl),
    ("ring_roundtrip_rtl", case_ring_roundtrip_rtl),
    ("ring_multi_rtl", case_ring_multi_rtl),
    ("pool_native", case_pool_native),
    ("pool_rtl", case_pool_rtl),
    ("block_memory", case_block_memory),
    ("u32_array_rtl", case_u32_array_rtl),
    ("sched", case_sched),
    ("actor", case_actor),
    ("sched_fresh", case_sched_fresh),
    ("core_native", case_core_native),
    ("core_targets", case_core_targets),
    ("core_exe", case_core_exe),
    ("core_link", case_core_link),
    ("prelude_fresh", case_prelude_fresh),
    ("bigint_lifetime", case_bigint_lifetime),
    ("bigint_fresh", case_bigint_fresh),
    ("ts_node_fresh", case_ts_node_fresh),
    ("json_fresh", case_json_fresh),
    ("lisp", case_lisp),
    ("lisp_vm_rtl", case_lisp_vm_rtl),
    ("lisp_fresh", case_lisp_fresh),
    ("lisp_vm_fresh", case_lisp_vm_fresh),
    ("lisp_vm_capture_fresh", case_lisp_vm_capture_fresh),
    ("gc_fresh", case_gc_fresh),
    ("gc_core", case_gc_core),
    ("fiber_fresh", case_fiber_fresh),
    ("fiber_core", case_fiber_core),
    ("shared_cores_fresh", case_shared_cores_fresh),
    ("map_core", case_map_core),
    ("utf8_core", case_utf8_core),
    ("ic_core", case_ic_core),
    ("buf_core", case_buf_core),
    ("q_core", case_q_core),
    ("q_fresh", case_q_fresh),
    ("dm_core", case_dm),
    ("dm_fresh", case_dm_fresh),
    ("st_core", case_st),
    ("st_fresh", case_st_fresh),
    ("unknown_capability", case_unknown),
    ("deterministic", case_deterministic),
    ("rt_list", case_list),
    ("no_capability", case_no_capability),
]


def main():
    if not os.path.exists(CFABRIC):
        sys.exit(f"missing {CFABRIC}; run make first")
    failed = 0
    with tempfile.TemporaryDirectory() as tmp:
        for name, fn in CASES:
            try:
                _, how = fn(tmp)
                print(f"PASS {name:<22} {how}")
            except AssertionError as e:
                failed += 1
                print(f"FAIL {name}: {e}")
    if failed:
        sys.exit(f"{failed} runtime capability test(s) failed")
    print(f"{len(CASES)}/{len(CASES)} runtime capability tests passed")


if __name__ == "__main__":
    main()
