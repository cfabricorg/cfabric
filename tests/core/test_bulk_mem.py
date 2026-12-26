#!/usr/bin/env python3
"""Bulk-memory lowering regressions (native paths only).

emit_struct_copy()/emit_zero_stack_bytes() emit one OP_MEM_BLOCK node above a
64-byte threshold on ARM64/x86-64/RISC-V; the wasm, Verilog and GPU emitters
keep the per-element form.  These cases pin the two behaviours the block form
changed:

  B1  a zeroed local beyond the per-TU node budget must compile
      (int a[140000] = {0} used to die with "netlist node overflow")
  B2  code size must stay tiny for bulk zero/copy (used to be ~1.8 B/byte)
  B3  the result is still correct (differential vs clang)

Clang compiles all of these, so B1/B3 are differential; B2 is a size bound.
"""
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CF = os.path.join(ROOT, "cfabric")


def run(cmd, cwd=None, timeout=300):
    return subprocess.run(cmd, capture_output=True, text=True, cwd=cwd, timeout=timeout)


BIG_ZERO_SRC = r"""
#include <stdio.h>
int main(void) {
    static const int n = 140000;
    int big[140000] = {0};
    big[139999] = n;
    long s = 0;
    for (int i = 0; i < 140000; i += 139999) s += big[i] / n;
    printf("big=%ld\n", s);
    return 0;
}
"""

BIG_COPY_SRC = r"""
#include <stdio.h>
#include <string.h>
struct Wide { long v[6000]; };
int main(void) {
    struct Wide x, y;
    memset(&x, 0, sizeof x);
    x.v[5999] = 42;
    y = x;
    printf("copy=%ld\n", y.v[0] + y.v[5999]);
    return 0;
}
"""

BIG_CHAR_SRC = r"""
#include <stdio.h>
int main(void) {
    char b[300000] = {0};
    b[299999] = 5;
    long s = 0;
    for (int i = 0; i < 300000; i += 299999) s += b[i];
    printf("chars=%ld\n", s);
    return 0;
}
"""

# Scalar tails must stop at the exact byte count, including volatile copies.
TAIL_SRC = r"""
#include <stdio.h>
struct Bytes { unsigned char data[15]; };
struct Pair { struct Bytes first; unsigned char guard; };
int main(void) {
    struct Bytes src = {{1, 2, 3}};
    volatile struct Pair dst;
    src.data[14] = 42;
    dst.guard = 91;
    dst.first = src;
    printf("%d %d %d %d\n", dst.first.data[0], dst.first.data[13],
           dst.first.data[14], dst.guard);
    return 0;
}
"""

CASES = {
    "scalar_tail": TAIL_SRC,
    "big_zero": BIG_ZERO_SRC,
    "big_copy": BIG_COPY_SRC,
    "big_char": BIG_CHAR_SRC,
}


def main():
    print("\n=== Bulk memory lowering ===")
    if not os.path.exists(CF):
        print("  [SKIP] cfabric not built")
        return 0
    have_clang = shutil.which("clang") is not None
    fails = 0
    checked = 0
    with tempfile.TemporaryDirectory() as td:
        for name, src in sorted(CASES.items()):
            path = os.path.join(td, name + ".c")
            open(path, "w").write(src)
            want = None
            if have_clang:
                ref = os.path.join(td, "ref_" + name)
                r = run(["clang", "-O1", "-std=c99", path, "-o", ref])
                if r.returncode == 0:
                    want = run([ref], td).stdout
            got = run([CF, path], cwd=td)
            checked += 1
            if got.returncode != 0:
                print("  [FAIL] %s: rc=%d err=%r" % (name, got.returncode,
                                                     (got.stderr or got.stdout).strip()[:160]))
                fails += 1
            elif want is not None and got.stdout != want:
                print("  [FAIL] %s: got=%r want=%r" % (name, got.stdout[:80], want[:80]))
                fails += 1
            else:
                stats = run([CF, "--stats", path], cwd=td)
                code = 0
                for tok in stats.stderr.split():
                    if tok.startswith("code="):
                        code = int(tok[5:])
                if code == 0 or code > 4096:
                    print("  [FAIL] %s: code size %d B (bulk block not taken?)" % (name, code))
                    fails += 1

    if fails:
        print("  %d/%d failed" % (fails, checked))
        return 1
    print("  %d checks passed" % checked)
    return 0


if __name__ == "__main__":
    sys.exit(main())
