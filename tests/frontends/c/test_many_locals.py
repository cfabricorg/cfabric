#!/usr/bin/env python3
"""Many scalar variables and many switch cases in one function: capacity and
correctness.

CFabric gives every scalar local its own Flip-Flop slot and `num_locals` is
**monotonic for the whole function** -- it is not restored when a block closes,
because PnR assigns physical registers per slot *after* all functions have been
synthesised, so one slot index must mean one variable for the function's whole
lifetime.  The consequence is that the per-function budget is consumed
cumulatively over the function's blocks, no matter how they nest.

That is a real C shape: an interpreter or dispatcher declares a few locals in
every `case` of a big switch, so a 60-case switch with three locals per case
needs 180 slots even though only a handful are live at once.

Three programs pin it, each printing a checksum so that a bad slot shows up as a
**wrong number** rather than a failed compile:

  * 300 scalars in one function, all live at once;
  * a 150-case switch with three locals per case (~450 slots) -- the dispatcher
    shape, and enough cases to catch the old 128-entry case table;
  * a 600-case switch with no locals, exercising dispatch past the former
    512-case limit.

The old per-slot metadata was `uint8_t` (bank slot, spill index); past 256 slots
those would wrap, which is why they are `uint16_t` now.

clang builds the same generated source as the oracle.
"""

import os
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CF = os.path.join(ROOT, "cfabric")
CF_X64 = os.path.join(ROOT, "cfabric-x64")

N_LOCALS = 300
N_CASES = 150
N_WIDE_CASES = 600


def many_locals_source():
    out = ["#include <stdio.h>", "int main(void) {"]
    for i in range(N_LOCALS):
        out.append("    long v%d = %d;" % (i, i * 3 + 1))
    out.append("    long total = 0;")
    for i in range(N_LOCALS):
        out.append("    total += v%d;" % i)
    out.append('    printf("%ld\\n", total);')
    out.append("    return 0;")
    out.append("}")
    return "\n".join(out) + "\n"


def switch_source():
    out = ["#include <stdio.h>",
           "static long dispatch(int op, long x) {",
           "    long acc = 0;",
           "    switch (op) {"]
    for c in range(N_CASES):
        out += ["    case %d: {" % c,
                "        long a = x + %d;" % (c * 7 + 1),
                "        long b = a * %d;" % (c % 5 + 2),
                "        long r = a + b;",
                "        acc += r;",
                "        break;",
                "    }"]
    out += ["    default: acc = -1; break;",
            "    }",
            "    return acc;",
            "}",
            "int main(void) {",
            "    long sum = 0;",
            "    for (int i = 0; i < %d; i++) sum += dispatch(i, i + 1);" % N_CASES,
            '    printf("%ld\\n", sum);',
            "    return 0;",
            "}"]
    return "\n".join(out) + "\n"


def wide_switch_source():
    out = ["#include <stdio.h>", "static int run(int op) {", "    int acc = 0;",
           "    switch (op) {"]
    for c in range(N_WIDE_CASES):
        out.append("    case %d: acc += %d; break;" % (c, c))
    out += ["    default: acc = -1; break;", "    }", "    return acc;", "}",
            "int main(void) {", "    int sum = 0;",
            "    for (int i = 0; i < %d; i++) sum += run(i);" % N_WIDE_CASES,
            '    printf("%d\\n", sum);', "    return 0;", "}"]
    return "\n".join(out) + "\n"


def run(cmd, cwd):
    return subprocess.run(cmd, capture_output=True, text=True, cwd=cwd, timeout=300)


def main():
    print("\n=== Many locals / many cases per function ===")
    fails = 0
    clang = "clang"
    with tempfile.TemporaryDirectory() as td:
        for name, src in (("many_locals", many_locals_source()),
                          ("switch_dispatch", switch_source()),
                          ("wide_switch", wide_switch_source())):
            path = os.path.join(td, name + ".c")
            open(path, "w").write(src)

            ref = os.path.join(td, name + "_ref")
            r = run([clang, "-O1", "-o", ref, path], td)
            if r.returncode != 0:
                print("  [FAIL] %s: clang rejected the generated source: %s"
                      % (name, (r.stderr or "").strip()[:200]))
                fails += 1
                continue
            want = run([ref], td).stdout.strip()

            for label, binary in (("arm64", CF), ("x64", CF_X64)):
                if not os.path.exists(binary):
                    print("  [SKIP] %s (%s): %s not built" % (name, label, binary))
                    continue
                r = run([binary, path], td)
                got = r.stdout.strip()
                if r.returncode != 0 or got != want:
                    print("  [FAIL] %s (%s): rc=%d got=%r want=%r err=%r"
                          % (name, label, r.returncode, got, want,
                             (r.stderr or "").strip()[:200]))
                    fails += 1
                else:
                    print("  [PASS] %s (%s): %s" % (name, label, got))

    # Local variables still have a fixed per-function limit.
    with tempfile.TemporaryDirectory() as td:
        count = 16385  # One past MAX_LOCALS (16384) in cfabric_ir.h
        out = ["int main(void) {"]
        for i in range(count):
            out.append("    long w%d = %d;" % (i, i))
        out.append("    long t = 0;")
        for i in range(count):
            out.append("    t += w%d;" % i)
        out += ["    return t;", "}"]
        path = os.path.join(td, "too_many_locals.c")
        open(path, "w").write("\n".join(out) + "\n")
        r = run([CF, path], td)
        err = (r.stderr + r.stdout).strip()
        needle = "too many local variables"
        if r.returncode == 0 or needle not in err:
            print("  [FAIL] too_many_locals: expected a clear diagnostic containing %r, got rc=%d %r"
                  % (needle, r.returncode, err[:160]))
            fails += 1
        else:
            print("  [PASS] too_many_locals: %s" % err.splitlines()[0][:90])

    if fails:
        print("many-locals: %d failure(s)" % fails)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
