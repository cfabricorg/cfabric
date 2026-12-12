#!/usr/bin/env python3
"""Switch dispatch lowering regressions.

The decision tree in synth_switch only applies to pairwise-disjoint case
intervals; everything else must fall back to the linear compare chain with
first-match-in-source-order semantics.  Clang rejects duplicate and
overlapping case constants outright (they are constraint violations), so the
fallback paths cannot be differential-tested against it -- they get hardcoded
oracles here.  The >4096-case rewind path and the empty-switch / no-default
shapes ARE legal C and run against the clang oracle.

  S1  duplicate identical singletons -> earliest label wins (tree path)
  S2  overlapping range vs singleton -> first match wins (linear fallback)
  S3  5000 singletons -> rewind + linear chain (CF_SWITCH_MAX_TREE_CASES)
  S4  empty switch and no-default fallthrough (differential)
"""
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CF = os.path.join(ROOT, "cfabric")
CF_X64 = os.path.join(ROOT, "cfabric-x64")


def run(cmd, cwd=None, timeout=300):
    return subprocess.run(cmd, capture_output=True, text=True, cwd=cwd, timeout=timeout)


def oracle(path, td, tag):
    ref = os.path.join(td, "ref_" + tag)
    r = run(["clang", "-O1", "-std=c99", path, "-o", ref])
    if r.returncode != 0:
        return None
    return run([ref], td).stdout


DUPLICATE_SRC = r"""
#include <stdio.h>
static int f(int x) {
    switch (x) {
    case 2: return 20;
    case 2: return 22;      /* duplicate constant: earliest wins */
    case 4: return 40;
    default: return 0;
    }
}
static int g(int x) {
    switch (x) {
    case 2: return 20;
    case 2: return 22;
    case 2: return 24;
    default: return 0;
    }
}
int main(void) {
    for (int i = 0; i < 5; i++) printf("dup %d -> %d\n", i, f(i));
    for (int i = 1; i < 4; i++) printf("triple %d -> %d\n", i, g(i));
    return 0;
}
"""

OVERLAP_SRC = r"""
#include <stdio.h>
static int f(int x) {
    switch (x) {
    case 3: return 30;
    case 2 ... 5: return 25;   /* overlaps 3: first match wins */
    case 9: return 90;
    default: return 0;
    }
}
static int g(int x) {
    switch (x) {
    case 0 ... 4: return 1;
    case 3 ... 7: return 2;
    case 5 ... 9: return 3;
    default: return 0;
    }
}
int main(void) {
    for (int i = 0; i < 10; i++) printf("ov %d -> %d\n", i, f(i));
    for (int i = 0; i < 10; i++) printf("ovr %d -> %d\n", i, g(i));
    return 0;
}
"""

# 5000 singletons: exercises the case_overflow rewind to the linear chain.
LARGE_LINES = ["#include <stdio.h>",
               "static long f(int x) {",
               "    long s = 0;",
               "    switch (x) {"]
for i in range(5000):
    LARGE_LINES.append("    case %d: s += %d; break;" % (i, i % 97))
LARGE_LINES += ["    default: s -= 1; break;",
                "    }",
                "    return s;",
                "}",
                "int main(void) {",
                "    long s = 0;",
                "    for (int i = -2; i < 5002; i++) s += f(i);",
                "    printf(\"large %ld\\n\", s);",
                "    return 0;",
                "}"]
LARGE_SRC = "\n".join(LARGE_LINES) + "\n"

LEGAL_SRC = r"""
#include <stdio.h>
int main(void) {
    int x = 2, y = 0;
    switch (x) { }            /* empty: no cases at all */
    switch (x) { y = 1; }     /* no case matches, no default */
    switch (x) { case 2: y = 5; break; case 3: y = 6; break; }
    switch (x) { case 9: y = 7; break; }
    printf("legal %d\n", y);
    return 0;
}
"""

CF_ONLY = {
    "duplicate_singletons": (DUPLICATE_SRC, "".join(
        "dup %d -> %d\n" % (i, {0: 0, 1: 0, 2: 20, 3: 0, 4: 40}[i]) for i in range(5)) +
        "".join("triple %d -> %d\n" % (i, {1: 0, 2: 20, 3: 0}[i]) for i in (1, 2, 3))),
    "overlapping_ranges": (OVERLAP_SRC, "".join(
        "ov %d -> %d\n" % (i, {0: 0, 1: 0, 2: 25, 3: 30, 4: 25, 5: 25, 6: 0, 7: 0, 8: 0, 9: 90}[i])
        for i in range(10)) + "".join(
        "ovr %d -> %d\n" % (i, {0: 1, 1: 1, 2: 1, 3: 1, 4: 1, 5: 2, 6: 2, 7: 2, 8: 3, 9: 3}[i])
        for i in range(10))),
}

DIFFERENTIAL = {
    "large_switch_rewind": LARGE_SRC,
    "empty_and_fallthrough": LEGAL_SRC,
}


def main():
    print("\n=== Switch dispatch lowering ===")
    if not os.path.exists(CF):
        print("  [SKIP] cfabric not built")
        return 0
    have_clang = shutil.which("clang") is not None
    fails = 0
    checked = 0
    with tempfile.TemporaryDirectory() as td:
        for name, (src, want) in sorted(CF_ONLY.items()):
            path = os.path.join(td, name + ".c")
            open(path, "w").write(src)
            for label, argv in (("arm64", [CF, path]), ("x64", [CF_X64, path])):
                if not os.path.exists(argv[0]):
                    continue
                got = run(argv, cwd=td)
                checked += 1
                if got.returncode != 0:
                    print("  [FAIL] %s [%s]: rc=%d err=%r" % (name, label, got.returncode,
                                                              (got.stderr or got.stdout).strip()[:160]))
                    fails += 1
                elif got.stdout != want:
                    print("  [FAIL] %s [%s]: got=%r want=%r" % (name, label,
                                                                got.stdout[:120], want[:120]))
                    fails += 1

        for name, src in sorted(DIFFERENTIAL.items()):
            path = os.path.join(td, name + ".c")
            open(path, "w").write(src)
            if have_clang:
                want = oracle(path, td, name)
                if want is None:
                    print("  [SKIP] %s: oracle rejected the source" % name)
                    continue
            else:
                want = None
            for label, argv in (("arm64", [CF, path]), ("x64", [CF_X64, path])):
                if not os.path.exists(argv[0]):
                    continue
                got = run(argv, cwd=td)
                checked += 1
                if got.returncode != 0:
                    print("  [FAIL] %s [%s]: rc=%d err=%r" % (name, label, got.returncode,
                                                              (got.stderr or got.stdout).strip()[:160]))
                    fails += 1
                elif want is not None and got.stdout != want:
                    print("  [FAIL] %s [%s]: got=%r want=%r" % (name, label,
                                                                got.stdout[:120], want[:120]))
                    fails += 1

    if fails:
        print("  %d/%d failed" % (fails, checked))
        return 1
    print("  %d checks passed" % checked)
    return 0


if __name__ == "__main__":
    sys.exit(main())
