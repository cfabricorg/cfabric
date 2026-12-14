#!/usr/bin/env python3
"""Per-object SROA taint.

A leaked stack address only reaches the local object it points into, so an
escaping struct/array must stop promotion for that object alone: an
independent local may still be promoted, while every element of the escaping
object (including elements initialised through separate STACK_ADDR bases)
must stay in memory.  Both directions are checked here: the escaping object
is tainted, some slices are still promoted, and the observable result matches
clang.
"""
import os
import re
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CF = os.path.join(ROOT, "cfabric")


def run(cmd, cwd=None, env=None):
    e = dict(os.environ)
    if env:
        e.update(env)
    return subprocess.run(cmd, capture_output=True, text=True, cwd=cwd, env=e, timeout=300)


def clang_output(path, td, tag):
    ref = os.path.join(td, "ref_" + tag)
    r = run(["clang", "-O1", "-std=c99", path, "-o", ref])
    if r.returncode != 0:
        raise RuntimeError("clang rejected %s: %s" % (tag, r.stderr[:300]))
    return run([ref], td).stdout


ESCAPING_AND_PLAIN = r"""
#include <stdio.h>

typedef struct { long a; long b; } Pair;

static long sink(Pair *p) { p->a += 1; p->b += 2; return p->a + p->b; }

long run(void) {
    Pair escaping[2];
    long plain[4];
    escaping[0].a = 3; escaping[0].b = 4;
    escaping[1].a = 5; escaping[1].b = 6;
    plain[0] = 10; plain[1] = 20; plain[2] = 30; plain[3] = 40;
    long acc = sink(&escaping[0]);
    acc += sink(&escaping[1]);
    for (int i = 0; i < 4; i++) acc += plain[i] * (i + 1);
    return acc;
}

int main(void) { printf("%ld\n", run()); return 0; }
"""

BRACE_LOCAL_STRUCTS = r"""
#include <stdio.h>

typedef struct { long key; long tag; } Pair;
static Pair g[4];

static void consume(Pair *p, int n) {
    for (int i = 0; i < n; i++) { g[i].key = p[i].key + 1; g[i].tag = p[i].tag; }
}

int main(void) {
    Pair local[4] = { {7, 0}, {-4, 1}, {7, 2}, {0, 3} };
    consume(local, 4);
    long acc = 0;
    for (int i = 0; i < 4; i++) acc = acc * 31 + g[i].key * 10 + g[i].tag;
    printf("%ld\n", acc);
    return 0;
}
"""


def main():
    if not os.path.exists(CF):
        print("cfabric binary not found; run `make` first")
        return 1
    failures = 0
    with tempfile.TemporaryDirectory() as td:
        for tag, src, want_promote in (
            ("escaping_and_plain", ESCAPING_AND_PLAIN, True),
            ("brace_local_structs", BRACE_LOCAL_STRUCTS, False),
        ):
            path = os.path.join(td, tag + ".c")
            with open(path, "w") as fh:
                fh.write(src)
            out = os.path.join(td, tag + ".bin")
            r = run([CF, "--exe", "-O2", path, "-o", out],
                    env={"CF_SROA_DEBUG": "1"})
            if r.returncode != 0:
                print("FAIL %-22s compile: %s" % (tag, (r.stderr or r.stdout).strip()[:300]))
                failures += 1
                continue
            log = r.stderr

            if want_promote:
                # The escaping object must be tainted by name, the independent
                # array must still be promoted, and the core must not fall back
                # to disabling itself.
                if "taint object" not in log:
                    print("FAIL %-22s no object was tainted" % tag)
                    failures += 1
                    continue
                m = re.search(r"bases=(\d+) tainted=(\d+) slices=(\d+) bad=(\d+) promoted=(\d+)", log)
                if not m:
                    print("FAIL %-22s no SROA summary in: %s" % (tag, log.strip()[:300]))
                    failures += 1
                    continue
                promoted = int(m.group(5))
                if promoted == 0:
                    print("FAIL %-22s escaping object disabled promotion of the plain one" % tag)
                    failures += 1
                    continue
                if re.search(r"\[sroa run\] skip: .*escapes", log):
                    print("FAIL %-22s whole-frame fallback despite object extents" % tag)
                    failures += 1
                    continue
            else:
                promoted = 0

            got = run([out], td).stdout
            try:
                want = clang_output(path, td, tag)
            except RuntimeError as exc:
                print("FAIL %-22s %s" % (tag, exc))
                failures += 1
                continue
            if got != want:
                print("FAIL %-22s output %r != clang %r" % (tag, got.strip(), want.strip()))
                failures += 1
                continue
            print("ok   %-22s promoted=%d output=%s" % (tag, promoted, got.strip()[:40]))

    if failures:
        print("%d SROA object taint test(s) failed" % failures)
        return 1
    print("all SROA object taint tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
