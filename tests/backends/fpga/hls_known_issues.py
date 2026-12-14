#!/usr/bin/env python3
"""Characterization tests for `--verilog` divergences that exist in plain C.

These are not capability tests. Each case is a program whose native and RTL
results disagree today, written so that the disagreement survives without the
capability layer. They are kept because the shape of the bug is only visible
from a minimal reproducer, and because a case that starts passing means a fix
landed and the case must be promoted to a real test.

A documented divergence reports KNOWN and does not fail the run. A case that
*unexpectedly* matches exits non-zero, so the fix cannot land silently.

    python3 tests/backends/fpga/hls_known_issues.py
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")

# (name, source, documented?) — documented cases are expected to differ.
CASES = [
    (
        "two_loops_through_memory",
        # Push 1..5 into a memory array through a helper, then drain it. Native
        # 15. In RTL the count in a[0] and the data diverge: the netlist holds
        # both a Flip-Flop copy and a memory copy of a[0] (FFLOP_RD slot 2 next
        # to MEM_LD/MEM_ST at offset 0), and the two go out of step once the
        # loop body is split across states.
        """
#include <stdio.h>
static void push(unsigned *a, unsigned v) { a[a[0] + 1] = v; a[0] = a[0] + 1; }
int main(void) {
    unsigned a[16];
    unsigned i, s = 0;
    a[0] = 0;
    for (i = 0; i < 5; i++) push(a, i + 1);
    for (i = 0; i < 5; i++) { s = s + a[a[0]]; a[0] = a[0] - 1; }
    printf("%u\\n", s);
    return 0;
}
""",
        True,
    ),
    (
        "ring_push_then_drain",
        # The same failure through the synthesized ring: a push loop followed by
        # a pop loop. Each loop alone is correct.
        """
#include <stdio.h>
int main(void) {
    unsigned ring[16];
    unsigned i, sum = 0;
    cfrt_ring_init(ring, 5);
    for (i = 0; i < 5; i++) cfrt_ring_push(ring, i + 1);
    while (cfrt_ring_count(ring) != 0) sum = sum + cfrt_ring_pop(ring);
    printf("%u\\n", sum);
    return 0;
}
""",
        True,
    ),
    (
        "chained_crc_calls",
        # A chained call whose argument is a variable: the second inlined body
        # reads the original c instead of the first call's result.
        """
#include <stdio.h>
int main(void) {
    unsigned c = 0;
    c = cfrt_crc32(c, 0x61u);
    c = cfrt_crc32(c, 0x62u);
    c = cfrt_crc32(c, 0x63u);
    printf("%u\\n", c);
    return 0;
}
""",
        True,
    ),
]


def run_native(src, tmp, name):
    path = os.path.join(tmp, name + ".c")
    with open(path, "w") as f:
        f.write(src)
    r = subprocess.run([CFABRIC, path], capture_output=True, text=True)
    if r.returncode != 0:
        raise AssertionError(f"{name}: cfabric failed: {r.stderr}")
    return r.stdout.strip()


def run_rtl(src, tmp, name):
    if not shutil.which("verilator"):
        return None
    c_path = os.path.join(tmp, name + ".c")
    v_path = os.path.join(tmp, name + ".v")
    with open(c_path, "w") as f:
        f.write(src)
    r = subprocess.run([CFABRIC, "--verilog", "--tb", "-o", v_path, c_path],
                       capture_output=True, text=True)
    if r.returncode != 0:
        raise AssertionError(f"{name}: cfabric --verilog failed: {r.stderr}")
    obj = os.path.join(tmp, "obj_" + name)
    sim = subprocess.run(
        ["verilator", "--binary", "-Wno-lint", "-Wno-MULTITOP",
         "--top-module", "tb_main", "--Mdir", obj, "-o", "sim_" + name, v_path],
        capture_output=True, text=True,
    )
    if sim.returncode != 0:
        raise AssertionError(f"{name}: verilator failed:\n{sim.stderr[-1500:]}")
    out = subprocess.run([os.path.join(obj, "sim_" + name)], capture_output=True, text=True)
    vals = re.findall(r"PRINTF=(-?\d+)", out.stdout)
    return vals[0] if vals else ""


def main():
    if not os.path.exists(CFABRIC):
        sys.exit(f"missing {CFABRIC}; run make first")
    unexpected = 0
    known = 0
    with tempfile.TemporaryDirectory() as tmp:
        for name, src, documented in CASES:
            native = run_native(src, tmp, name)
            rtl = run_rtl(src, tmp, name)
            if rtl is None:
                print(f"SKIP  {name:<28} verilator not installed")
                continue
            if rtl == native:
                if documented:
                    unexpected += 1
                    print(f"XPASS {name:<28} native={native} rtl={rtl}  "
                          f"-> promote this case to a real test")
                else:
                    print(f"PASS  {name:<28} {native}")
            elif documented:
                known += 1
                print(f"KNOWN {name:<28} native={native} rtl={rtl}")
            else:
                unexpected += 1
                print(f"FAIL  {name:<28} native={native} rtl={rtl}")
    print(f"{known} documented divergence(s), {unexpected} unexpected")
    if unexpected:
        sys.exit("a documented HLS divergence changed; update tests and docs")
    return 0


if __name__ == "__main__":
    sys.exit(main())
