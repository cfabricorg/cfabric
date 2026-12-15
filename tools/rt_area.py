#!/usr/bin/env python3
"""What each runtime capability costs in a real design, on iCE40 and Spartan-6 LX9.

`--rt-list` says what a capability is; this says what choosing it costs. Each
row is a small, complete kernel that calls that capability and nothing else,
compiled with `--verilog` and synthesized by Yosys twice: `synth_ice40` and
`synth_xilinx -family xc6s` (the XC6SLX9 used by the Mimas V2). The `empty` row
is the harness itself -- an FSMD loop with no capability -- so a reader can
subtract it and see the capability's own price.

The numbers are tool- and Yosys-version dependent. The point is the shape (an
INLINE capability is cheap, the Lisp VM is most of an FPGA), not the last digit;
`docs/rt-runtime.md` records the measured table and the versions it came from.
"""
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
CFABRIC = os.path.join(ROOT, "cfabric")

EMPTY = """
int main(void) {
    unsigned x = 0, i;
    for (i = 0; i < 8u; i = i + 1u) x = x + i;
    return (int)x;
}
"""

LOCAL_ARRAY = """
int main(void) {
    unsigned a[64];
    unsigned s = 0, i;
    for (i = 0; i < 64u; i = i + 1u) a[i] = i;
    for (i = 0; i < 64u; i = i + 1u) s = s + a[i];
    return (int)s;
}
"""

CRC32 = """
int main(void) {
    unsigned crc = 0xFFFFFFFFu, i;
    for (i = 0; i < 8u; i = i + 1u) crc = cfrt_crc32(crc, i);
    return (int)(crc & 0xFFu);
}
"""

SAT_ADD = """
int main(void) {
    unsigned acc = 0;
    int i;
    for (i = 0; i < 16; i = i + 1) acc = cfrt_sat_add_i16(acc, 4000 + i);
    return (int)acc;
}
"""

RING = """
unsigned ring[16];
int main(void) {
    unsigned i, sum = 0;
    cfrt_ring_init(ring, 8);
    for (i = 1; i <= 6u; i = i + 1u) cfrt_ring_push(ring, i);
    while (cfrt_ring_count(ring) > 0u) sum = sum + cfrt_ring_pop(ring);
    return (int)sum;
}
"""

POOL = """
unsigned pool[24];
int main(void) {
    unsigned a, b;
    cfrt_pool_init(pool, 80);
    a = (unsigned)cfrt_pool_alloc(pool, 8);
    b = (unsigned)cfrt_pool_alloc(pool, 12);
    return (int)(cfrt_pool_used(pool) + (a != 0) + (b != 0));
}
"""

SCHED = """
int main(void) {
    unsigned ready = 5u, start = 0, i, sum = 0;
    for (i = 0; i < 6u; i = i + 1u) {
        unsigned who = cfrt_sched_next(ready, start);
        start = who + 1u;
        sum = sum + who;
    }
    return (int)sum;
}
"""

# Two kernels and one channel: the PORT kind has no single-kernel form, so this
# row is the whole design, not a delta.
FIFO = """
unsigned chan[12];

unsigned producer(void) {
    unsigned i;
    for (i = 1; i <= 8u; i = i + 1u) while (!cfrt_fifo_push(chan, i)) { }
    return 0;
}

unsigned consumer(void) {
    unsigned i, v, sum = 0;
    for (i = 0; i < 8u; i = i + 1u) {
        while (cfrt_fifo_count(chan) == 0u) { }
        v = cfrt_fifo_pop(chan);
        sum = sum + v;
    }
    return sum;
}
"""

LISP_IR = """
(define sq (lambda (n) (* n n)))
(sq 7)
"""

LISP_MIN = "5\n"
LISP_FACT = """
(define fact (lambda (n) (if (< n 2) 1 (* n (fact (- n 1))))))
(fact 5)
"""
LISP_FACT10 = """
(define fact (lambda (n) (if (< n 2) 1 (* n (fact (- n 1))))))
(fact 10)
"""
SWIFT_FIB8 = """
func fib(_ n: Int) -> Int {
    if n < 2 { return n }
    let a: Int = fib(n - 1)
    let b: Int = fib(n - 2)
    return a + b
}
print(fib(8))
"""

SWIFT_MUTUAL = """
func even(_ n: Int) -> Int {
    if n < 1 { return 1 }
    return odd(n - 1)
}
func odd(_ n: Int) -> Int {
    if n < 1 { return 0 }
    return even(n - 1)
}
print(even(10) * 10 + odd(9) + even(7))
"""

SWIFT_MUTUAL_LOCALS = """
func f(_ n: Int) -> Int {
    if n < 1 { return 1 }
    let x: Int = n * 2
    let y: Int = g(n - 1)
    return x + y
}
func g(_ n: Int) -> Int {
    if n < 1 { return 3 }
    let z: Int = n
    return z + f(n - 1)
}
print(f(4))
"""
LISP_FIB = """
(define fib (lambda (n) (if (< n 2) n (+ (fib (- n 1)) (fib (- n 2))))))
(fib 8)
"""

LISP_CLOSURE = """
(define make-adder (lambda (x) (lambda (y) (+ x y))))
(define add3 (make-adder 3))
(define add4 (make-adder 4))
(+ (add3 1) (add4 1))
"""

CASES = [
    ("empty", "c", EMPTY, "main", "the harness: a loop, no capability"),
    ("local array (64 x u32)", "c", LOCAL_ARRAY, "main", "core-local BRAM, sync read + wait state"),
    ("cfrt_crc32", "c", CRC32, "main", "INLINE"),
    ("cfrt_sat_add_i16", "c", SAT_ADD, "main", "INLINE"),
    ("cfrt_ring_*", "c", RING, "main", "INLINE, four entry points"),
    ("cfrt_pool_*", "c", POOL, "main", "INLINE, four entry points"),
    ("cfrt_sched_next", "c", SCHED, "main", "LOWERED"),
    ("cfrt_fifo_*", "c", FIFO, "cf_top", "PORT: two kernels + one module"),
    ("lisp IR (sq 7)", "lisp", LISP_IR, "main", "direct IR, folded"),
    ("lisp IR (fact 10)", "lisp", LISP_FACT10, "main", "direct IR, explicit stack"),
    ("swift IR (fib 8)", "swift", SWIFT_FIB8, "main", "direct IR, explicit stack"),
    ("swift IR (mutual even/odd 10)", "swift", SWIFT_MUTUAL, "main",
     "direct IR, SCC stack + wrappers"),
    ("swift IR (mutual locals 4)", "swift", SWIFT_MUTUAL_LOCALS, "main",
     "direct IR, SCC stack, live locals"),
    ("cfrt_lisp_vm (2 words)", "lisp", LISP_MIN, "main", "LOWERED, a literal"),
    ("cfrt_lisp_vm (fact 5)", "lisp", LISP_FACT, "main", "LOWERED, recursion"),
    ("cfrt_lisp_vm (fib 8)", "lisp", LISP_FIB, "main", "LOWERED, the largest base program"),
    ("cfrt_lisp_vm_capture (two adders)", "lisp", LISP_CLOSURE, "main",
     "LOWERED, tagged values + environments"),
]


def run(command, **kwargs):
    return subprocess.run(command, capture_output=True, text=True, **kwargs)


def synthesize(verilog, top, workdir, tag):
    yosys = shutil.which("yosys")
    if not yosys:
        sys.exit("rt-area: yosys is not installed")
    netlist = os.path.join(workdir, tag + ".json")
    result = run([yosys, "-q", "-p",
                  f"read_verilog {verilog}; synth_ice40 -top {top} -json {netlist}"])
    if result.returncode != 0:
        sys.exit(f"rt-area: yosys failed for {tag}:\n{result.stderr[-1500:]}")
    modules = json.load(open(netlist)).get("modules", {})
    cells = modules.get(top, {}).get("cells", {})
    kinds = {}
    for cell in cells.values():
        kinds[cell["type"]] = kinds.get(cell["type"], 0) + 1
    bram = sum(n for t, n in kinds.items() if t.startswith("SB_RAM"))
    return kinds.get("SB_LUT4", 0), bram


def synthesize_xc6s(verilog, top, workdir, tag):
    """Spartan-6 (XC6SLX9 / Mimas V2) LUT and block-RAM count."""
    yosys = shutil.which("yosys")
    if not yosys:
        sys.exit("rt-area: yosys is not installed")
    netlist = os.path.join(workdir, tag + "_xc6s.json")
    result = run([yosys, "-q", "-p",
                  f"read_verilog {verilog}; synth_xilinx -family xc6s -flatten "
                  f"-top {top} -json {netlist}"], timeout=1800)
    if result.returncode != 0:
        sys.exit(f"rt-area: yosys xc6s failed for {tag}:\n{result.stderr[-1500:]}")
    modules = json.load(open(netlist)).get("modules", {})
    cells = modules.get(top, {}).get("cells", {})
    kinds = {}
    for cell in cells.values():
        kinds[cell["type"]] = kinds.get(cell["type"], 0) + 1
    luts = sum(n for t, n in kinds.items() if re.fullmatch(r"LUT[1-6]", t))
    bram = sum(n for t, n in kinds.items() if t.startswith("RAMB"))
    # Small memories (the 64-entry local array and the tiny channel) map to
    # distributed RAM32M on Spartan-6 rather than a block RAMB; report them
    # separately so "RAMB 0" is not read as "no inferred memory".
    lutram = sum(n for t, n in kinds.items()
                 if t.startswith("RAM") and not t.startswith("RAMB"))
    return luts, bram, lutram


def main():
    if not os.path.exists(CFABRIC):
        sys.exit(f"rt-area: missing {CFABRIC}; run make first")
    rows = []
    with tempfile.TemporaryDirectory() as tmp:
        for index, (name, language, source, top, note) in enumerate(CASES):
            suffix = ".lisp" if language == "lisp" else ".swift" if language == "swift" else ".c"
            source_path = os.path.join(tmp, f"case{index}{suffix}")
            verilog = os.path.join(tmp, f"case{index}.v")
            with open(source_path, "w") as handle:
                handle.write(source)
            env = os.environ.copy()
            # The VM rows measure the interpreter's price; the IR path would
            # take these programs away from it.
            if name.startswith("cfrt_lisp_vm"):
                env["CF_LISP_VM"] = "1"
            compiled = run([CFABRIC, "--verilog", "-o", verilog, source_path],
                           timeout=1200, env=env)
            if compiled.returncode != 0:
                sys.exit(f"rt-area: cfabric failed for {name}:\n{compiled.stderr}")
            luts, bram = synthesize(verilog, top, tmp, f"case{index}")
            lx9_luts, lx9_bram, lx9_lutram = synthesize_xc6s(
                verilog, top, tmp, f"case{index}")
            rows.append((name, note, luts, bram, lx9_luts, lx9_bram, lx9_lutram))

    empty = rows[0][2]
    empty_lx9 = rows[0][4]
    print(f"Yosys {run(['yosys', '-V']).stdout.strip().splitlines()[0]}")
    print("| capability | kind | iCE40 LUTs | iCE40 BRAM | LX9 LUTs | LX9 RAMB | LX9 LUTRAM | LX9 over empty |")
    print("| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: |")
    for name, note, luts, bram, lx9_luts, lx9_bram, lx9_lutram in rows:
        over = "n/a" if name.startswith("cfrt_fifo") else f"{lx9_luts - empty_lx9:+d}"
        print(f"| `{name}` | {note} | {luts} | {bram} | {lx9_luts} | {lx9_bram} | {lx9_lutram} | {over} |")
    print(f"\nXC6SLX9 (Mimas V2): 5,720 slice LUTs, 11,440 FFs, 32 x 18Kb block RAM; "
          f"page reference samples are ~30-80 LUTs (LED, debouncer, UART).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
