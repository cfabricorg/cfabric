#!/usr/bin/env python3
"""Separate compilation: link several translation units into one program.

Covers the cases where a linker is not just "concatenate the code":

  * a call to a function defined in a *later* TU (forward reference) and to one
    defined earlier (resolved eagerly) must behave identically
  * a global variable defined in one TU and `extern`-declared in another
  * a string constant owned by the defining TU (the compiler's own string pool
    is reset per TU, so literals must be copied into the shared arena)
  * a function pointer stored in a table in one TU and called through another
  * `static` isolation: two TUs may each define `static int counter` and
    `static int helper(void)` with different values, and neither may bind to
    the other's symbol
  * a missing symbol must be reported as an undefined symbol, not a crash

The last check is deliberately the negative case: a linker that silently binds
two same-named statics, or that accepts an undefined symbol, is worse than no
linker.
"""
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CF = os.path.join(ROOT, "cfabric")

A = r"""
#include <stdio.h>
int shared_counter = 41;
const char *greeting = "hello from A";
int add(int a, int b) { return a * 10 + b; }
static int hidden(void) { return 100; }
int a_entry(void) { return hidden() + 1; }

/* TU-local static objects: these must NOT be visible to B even though B
 * declares its own identically named statics. */
static int counter = 7;
static int helper(void) { return 70; }
int a_local(void) { return counter + helper(); }

struct ops { int (*fn)(int, int); };
struct ops table = { add };
struct ops *get_ops(void) { return &table; }
"""

B = r"""
#include <stdio.h>
extern int shared_counter;
extern const char *greeting;
int add(int, int);
int a_entry(void);
int a_local(void);
struct ops { int (*fn)(int, int); };
extern struct ops *get_ops(void);

/* same names, different values: a link error or wrong binding here is the
 * classic "static leaked into the global namespace" bug */
static int counter = 3;
static int helper(void) { return 30; }

int main(void) {
    printf("%s\n", greeting);
    printf("%d %d %d %d\n", add(2, 3), shared_counter, a_entry(), a_local());
    printf("%d %d\n", get_ops()->fn(4, 5), counter + helper());
    return 0;
}
"""

# Block-scope `extern` declarations are references, not local definitions.
# Doom's `RunTic` has `extern boolean advancedemo;` and an uninitialised local
# there made the demo loop restart every tic.
EXTERN_A = r"""
int counter = 7;
int forward[2] = { 10, 20 };
int bump(void) {
    extern int counter;
    extern int forward[2];
    counter += forward[1] + forward[0];
    return counter;
}
"""

EXTERN_B = r"""
#include <stdio.h>
extern int counter;
int bump(void);
int main(void) { printf("%d ", bump()); printf("%d\n", counter); return 0; }
"""

UNDEF = r"""
extern int nobody_defines_this(int);
int main(void) { return nobody_defines_this(1); }
"""

# Taking the *address* of a function defined in another TU.  The frontend
# emitted a fixup for the local declaration's core slot, so in link mode every
# one of them patched to the code base of the defining TU (all calls ran the
# first function).  Doom stores R_DrawColumn/R_DrawFuzzColumn in `colfunc`.
FNADDR_A = r"""
int f1(void) { return 1; }
int f2(void) { return 2; }
int f3(void) { return 3; }
"""

FNADDR_B = r"""
#include <stdio.h>
int f1(void);
int f2(void);
int f3(void);
int (*g1)(void) = f1;              /* global init through the same path */
int main(void) {
    int (*p)(void) = f1;
    int (*q)(void) = f2;
    int (*r)(void) = &f3;
    printf("%d%d%d %d%d%d %d %d\n", p(), q(), r(), g1(), q(), r(),
           p != q, q != r);
    return 0;
}
"""

# Doom's renderer calls through `colfunc`, an extern *variable* of function
# pointer type.  Emitting that as a direct call to the symbol `colfunc` used to
# resolve to the variable's data address in link mode and jump into .data.
FPTR_A = r"""
#include <stdio.h>
void (*colfunc)(void);
static void impl(void) { printf("impl\n"); }
void set_impl(void) { colfunc = impl; }
"""

FPTR_B = r"""
extern void (*colfunc)(void);
void set_impl(void);
int main(void) {
    set_impl();
    colfunc();          /* indirect: must load the pointer, then call */
    return 0;
}
"""


# The synthesizer's name tables (enum constants, globals, struct tags, typedefs)
# are searched through a hash index that is built lazily on lookup and must be
# cleared when the next translation unit starts.  An earlier version inferred
# the reset from a shrunken count, so a table that grew past the size the
# previous TU left behind *before its next lookup* kept the old chains and
# resolved names against another TU's slots.  Enum bodies and global definitions
# do not look a name up, which makes these two TUs take exactly that path -- and
# both of them define `RESET_A0`, with different values, so a stale hit is a
# wrong number rather than just a missing symbol.
RESET_A = r"""
enum { RESET_A0 = 2, RESET_A1 = 3 };
int ra_global0 = 5;
int ra_global1 = 7;
int ra_total(void) { return RESET_A0 + RESET_A1 + ra_global0 + ra_global1; }
"""

RESET_B = r"""
#include <stdio.h>
enum {
    RESET_B0 = 100, RESET_B1 = 101, RESET_B2 = 102, RESET_B3 = 103,
    RESET_B4 = 104, RESET_B5 = 105, RESET_B6 = 106, RESET_B7 = 107,
    RESET_B8 = 108, RESET_B9 = 109, RESET_B10 = 110, RESET_B11 = 111
};
/* Same name as the first TU's, different value: only the local one is right. */
enum { RESET_A0 = 40 };
int rb_global0 = 11;
int rb_global1 = 13;
int rb_global2 = 17;
int rb_global3 = 19;
int rb_global4 = 23;
int rb_global5 = 29;
int ra_total(void);
int main(void) {
    int sum = RESET_B0 + RESET_B11 + RESET_A0 + RESET_B5;
    printf("%d %d %d\n", sum, ra_total(),
           rb_global0 + rb_global1 + rb_global2 + rb_global3 + rb_global4 + rb_global5);
    return 0;
}
"""


# The link symbol table is searched through a hash index that is built lazily as
# each TU publishes its symbols, while references from earlier TUs are still being
# emitted and patched.  This pair keeps 160 symbols live across TUs -- more than
# one bucket chain -- and every one of them is defined *and* used, so a missed
# entry is a wrong sum or a link error rather than a quietly slower run.
WIDE_GLOBALS = 120
WIDE_FUNCS = 40

WIDE_A = "\n".join(
    ["int wide_g%03d = %d;" % (i, i * 3 + 1) for i in range(WIDE_GLOBALS)]
    + ["int wide_f%03d(void) { return %d; }" % (i, i * 7 + 2) for i in range(WIDE_FUNCS)]
)

WIDE_B = "\n".join(
    ["#include <stdio.h>"]
    + ["extern int wide_g%03d;" % i for i in range(WIDE_GLOBALS)]
    + ["int wide_f%03d(void);" % i for i in range(WIDE_FUNCS)]
    + ["int main(void) {", "    int sum = 0;"]
    + ["    sum += wide_g%03d;" % i for i in range(WIDE_GLOBALS)]
    + ["    sum += wide_f%03d();" % i for i in range(WIDE_FUNCS)]
    + ['    printf("%d\\n", sum);', "    return 0;", "}"]
)


# Returning aggregates by value across a TU boundary.  The ABI result register
# (x0 on ARM64, a0 on RV64) is also used as scratch by the block-copy lowering,
# so a large struct return used to copy through its own address: the loaded
# payload overwrote the address and the next iteration read through it.  The
# sizes cross both the register-return limit (16 B) and the MEM_BLOCK unrolled
# (<= 64 B) / register-loop (> 64 B) split.
STRUCT_DEFS = r"""
typedef struct { int v[4]; } S16;
typedef struct { int v[16]; } S64;
typedef struct { int v[25]; } S100;
typedef struct { const char *name; int key; struct { int a, b, c, d, e, f; } holes[10]; } S248;
"""

STRUCT_A = STRUCT_DEFS + r"""
S16 make16(void) { S16 s; for (int i = 0; i < 4; i++) s.v[i] = i + 10; return s; }
S64 make64(void) { S64 s; for (int i = 0; i < 16; i++) s.v[i] = i + 20; return s; }
S100 make100(void) { S100 s; for (int i = 0; i < 25; i++) s.v[i] = i + 30; return s; }
S248 make248(void) {
    S248 s; s.name = "struct248"; s.key = 7;
    for (int i = 0; i < 10; i++) {
        s.holes[i].a = i; s.holes[i].b = i + 1; s.holes[i].c = i + 2;
        s.holes[i].d = i + 3; s.holes[i].e = i + 4; s.holes[i].f = i + 5;
    }
    return s;
}
"""

STRUCT_B = STRUCT_DEFS + r"""
#include <stdio.h>
S16 make16(void); S64 make64(void); S100 make100(void); S248 make248(void);
int main(void) {
    S16 a = make16();
    S64 b = make64();
    S100 c = make100();
    S248 d = make248();
    /* A call result consumed directly (no named temporary) takes the same path. */
    int direct = make64().v[15];
    printf("%d %d | %d %d | %d %d | %s %d %d %d | %d\n",
           a.v[0], a.v[3], b.v[0], b.v[15], c.v[0], c.v[24],
           d.name, d.key, d.holes[0].e, d.holes[9].f, direct);
    return 0;
}
"""


# The preprocessor caches the text of included files and revalidates it with
# stat(), because Doom's 82 TUs read the same ~40 headers 3,608 times.  A header
# rewritten between two compiles in the *same process* must still be re-read;
# if the cache served the old text the compiler would silently build stale code.
CACHE_MAIN = r"""
#include "cache_inc.h"
#include <stdio.h>
int main(void) { printf("%d\n", CACHE_VALUE); return 0; }
"""

CACHE_HOST = r"""
#include <stdio.h>
#include "cfabric.h"
static int run_once(void) {
    const char *paths[] = { "cache_main.c" };
    if (cf_link_files(paths, 1, NULL, 0, NULL, 0, 0) != 0) {
        fprintf(stderr, "link failed: %s\n", cf_last_error());
        return 1;
    }
    int (*entry)(int, char **) = (int (*)(int, char **))cf_link_entry();
    char *argv[] = { (char *)"prog", NULL };
    return entry(1, argv);
}
int main(void) {
    if (run_once() != 0) return 1;
    /* Same byte length, different value: only the mtime can reveal the edit. */
    FILE *f = fopen("cache_inc.h", "w");
    if (!f) return 1;
    fputs("#define CACHE_VALUE 2\n", f);
    fclose(f);
    return run_once();
}
"""


def run(args, timeout=180, cwd=None):
    return subprocess.run(args, capture_output=True, text=True, timeout=timeout, cwd=cwd)


def main():
    machine = os.uname().machine
    print(f"\n=== Separate compilation / link ({machine}) ===")
    if machine not in ("arm64", "aarch64", "x86_64", "amd64"):
        print("  skipped: link mode requires an ARM64 or x86-64 host")
        return 0
    clang = shutil.which("clang") or shutil.which("cc")
    fails = 0

    with tempfile.TemporaryDirectory() as td:
        a = os.path.join(td, "a.c")
        b = os.path.join(td, "b.c")
        open(a, "w").write(A)
        open(b, "w").write(B)

        ref = os.path.join(td, "ref")
        if run([clang, "-w", "-o", ref, a, b]).returncode != 0:
            print("  [FAIL] clang could not build the reference")
            return 1
        want = run([ref]).stdout

        # Both link orders must produce the same program: the first puts every
        # cross-TU reference on the relocation path, the second resolves them
        # eagerly while emitting.
        for order in ((a, b), (b, a)):
            r = run([CF, "--link"] + list(order))
            label = "forward" if order[0] == b else "eager"
            if r.returncode != 0:
                print("  [FAIL] %-7s link failed: %s" % (label, (r.stderr or r.stdout).strip()[:300]))
                fails += 1
            elif r.stdout != want:
                print("  [FAIL] %-7s output differs from clang" % label)
                print("    cfabric: %r" % r.stdout)
                print("    clang:   %r" % want)
                fails += 1
            else:
                print("  [PASS] %-7s refs: output matches clang" % label)

        # Calling through an extern function-pointer variable (both link orders).
        fa = os.path.join(td, "fa.c")
        fb = os.path.join(td, "fb.c")
        open(fa, "w").write(FPTR_A)
        open(fb, "w").write(FPTR_B)
        for order in ((fa, fb), (fb, fa)):
            r = run([CF, "--link"] + list(order))
            if r.returncode != 0 or r.stdout.strip() != "impl":
                print("  [FAIL] extern function pointer: rc=%d out=%r err=%r"
                      % (r.returncode, r.stdout.strip(), (r.stderr or "").strip()[:200]))
                fails += 1
                break
        else:
            print("  [PASS] call through an extern function-pointer variable")

        # Address of an extern function: each pointer must keep its own
        # identity and call the right TU's body (both link orders).
        na = os.path.join(td, "na.c")
        nb = os.path.join(td, "nb.c")
        open(na, "w").write(FNADDR_A)
        open(nb, "w").write(FNADDR_B)
        for order in ((na, nb), (nb, na)):
            r = run([CF, "--link"] + list(order))
            if r.returncode != 0 or r.stdout.strip() != "123 123 1 1":
                print("  [FAIL] address of an extern function: rc=%d out=%r err=%r"
                      % (r.returncode, r.stdout.strip(), (r.stderr or "").strip()[:200]))
                fails += 1
                break
        else:
            print("  [PASS] addresses of extern functions are distinct and correct")

        # Aggregates returned by value across a TU boundary, at every size class.
        sa = os.path.join(td, "sa.c")
        sb = os.path.join(td, "sb.c")
        open(sa, "w").write(STRUCT_A)
        open(sb, "w").write(STRUCT_B)
        sref = os.path.join(td, "sref")
        sc = run([clang, "-w", "-o", sref, sa, sb])
        if sc.returncode != 0:
            print("  [FAIL] clang could not build the struct-return reference: %s"
                  % (sc.stderr or "").strip()[:200])
            fails += 1
        else:
            swant = run([sref]).stdout
            for order in ((sa, sb), (sb, sa)):
                r = run([CF, "--link"] + list(order))
                label = "A then B" if order[0] == sa else "B then A"
                if r.returncode != 0 or r.stdout != swant:
                    print("  [FAIL] aggregate returns by value (%s): rc=%d out=%r want=%r err=%r"
                          % (label, r.returncode, r.stdout.strip(), swant.strip(),
                             (r.stderr or "").strip()[:200]))
                    fails += 1
                    break
            else:
                print("  [PASS] aggregates of 16/64/100/248 bytes return correctly across TUs")

        # Block-scope extern objects (scalar and array) must alias the real ones.
        ea = os.path.join(td, "ea.c")
        eb = os.path.join(td, "eb.c")
        open(ea, "w").write(EXTERN_A)
        open(eb, "w").write(EXTERN_B)
        r = run([CF, "--link", ea, eb])
        if r.returncode != 0 or r.stdout.strip() != "37 37":
            print("  [FAIL] block-scope extern object: rc=%d out=%r err=%r"
                  % (r.returncode, r.stdout.strip(), (r.stderr or "").strip()[:200]))
            fails += 1
        else:
            print("  [PASS] block-scope extern objects alias the real ones")

        # The second TU declares more enum constants and globals than the first,
        # so its symbol tables grow past the size the first TU left behind before
        # their first lookup.  Both link orders must agree with clang.
        za = os.path.join(td, "za.c")
        zb = os.path.join(td, "zb.c")
        open(za, "w").write(RESET_A)
        open(zb, "w").write(RESET_B)
        zref = os.path.join(td, "zref")
        zc = run([clang, "-w", "-o", zref, za, zb])
        if zc.returncode != 0:
            print("  [FAIL] clang could not build the symbol-table reference: %s"
                  % (zc.stderr or "").strip()[:200])
            fails += 1
        else:
            zwant = run([zref]).stdout
            for order in ((za, zb), (zb, za)):
                r = run([CF, "--link"] + list(order))
                label = "A then B" if order[0] == za else "B then A"
                if r.returncode != 0 or r.stdout != zwant:
                    print("  [FAIL] symbol tables reset between TUs (%s): rc=%d out=%r err=%r"
                          % (label, r.returncode, r.stdout.strip(),
                             (r.stderr or "").strip()[:200]))
                    fails += 1
                    break
            else:
                print("  [PASS] symbol tables are reset between translation units")

        # Many symbols resolved through the link index: 120 globals and 40
        # functions, every one of them referenced from the other TU.
        wa = os.path.join(td, "wide_a.c")
        wb = os.path.join(td, "wide_b.c")
        open(wa, "w").write(WIDE_A)
        open(wb, "w").write(WIDE_B)
        wref = os.path.join(td, "wideref")
        wc = run([clang, "-w", "-o", wref, wa, wb])
        if wc.returncode != 0:
            print("  [FAIL] clang could not build the wide-symbol reference: %s"
                  % (wc.stderr or "").strip()[:200])
            fails += 1
        else:
            wwant = run([wref]).stdout
            for order in ((wa, wb), (wb, wa)):
                r = run([CF, "--link"] + list(order))
                label = "A then B" if order[0] == wa else "B then A"
                if r.returncode != 0 or r.stdout != wwant:
                    print("  [FAIL] 160 cross-TU symbols (%s): rc=%d out=%r err=%r"
                          % (label, r.returncode, r.stdout.strip(),
                             (r.stderr or "").strip()[:200]))
                    fails += 1
                    break
            else:
                print("  [PASS] 160 symbols resolve across TUs in both link orders")

        # A header rewritten between two compiles of the same process must be
        # re-read: the include cache is keyed on (path, mtime, size).
        cm = os.path.join(td, "cache_main.c")
        ci = os.path.join(td, "cache_inc.h")
        ch = os.path.join(td, "cache_host.c")
        open(cm, "w").write(CACHE_MAIN)
        open(ci, "w").write("#define CACHE_VALUE 1\n")
        open(ch, "w").write(CACHE_HOST)
        chbin = os.path.join(td, "cache_host")
        r = run([clang, "-O1", "-I" + os.path.join(ROOT, "include"), "-o", chbin, ch,
                 "-L" + ROOT, "-lcfabric", "-Wl,-rpath," + ROOT])
        if r.returncode != 0:
            print("  [FAIL] include-cache host build failed: %s"
                  % (r.stderr or "").strip()[:200])
            fails += 1
        else:
            r = run([chbin], timeout=180, cwd=td)
            if r.returncode != 0 or r.stdout.split() != ["1", "2"]:
                print("  [FAIL] rewritten header not re-read: rc=%d out=%r err=%r"
                      % (r.returncode, r.stdout.strip(), (r.stderr or "").strip()[:200]))
                fails += 1
            else:
                print("  [PASS] a header rewritten between compiles is re-read")

        # The library face of the linker: a clang-built host links two TUs at
        # run time with cf_link_files() and calls the resulting main().
        la = os.path.join(td, "liba.c")
        lb = os.path.join(td, "libb.c")
        lh = os.path.join(td, "libhost.c")
        open(la, "w").write("int twice(int x) { return x * 2; }\n")
        open(lb, "w").write(
            "#include <stdio.h>\n"
            "int twice(int);\n"
            "int main(void) { printf(\"%d\\n\", twice(21)); return 0; }\n")
        open(lh, "w").write(
            "#include <stdio.h>\n"
            "#include \"cfabric.h\"\n"
            "int main(void) {\n"
            "    const char *paths[] = { \"liba.c\", \"libb.c\" };\n"
            "    if (cf_link_files(paths, 2, NULL, 0, NULL, 0, 0) != 0) {\n"
            "        fprintf(stderr, \"%s\\n\", cf_last_error()); return 1;\n"
            "    }\n"
            "    int (*entry)(int, char **) = (int (*)(int, char **))cf_link_entry();\n"
            "    char *argv[] = { (char *)\"prog\", NULL };\n"
            "    return entry(1, argv);\n"
            "}\n")
        hostbin = os.path.join(td, "libhost")
        r = run([clang, "-O1", "-I" + os.path.join(ROOT, "include"),
                 "-o", hostbin, lh,
                 "-L" + ROOT, "-lcfabric", "-Wl,-rpath," + ROOT])
        if r.returncode != 0:
            print("  [FAIL] libcfabric link API: host build failed: %s"
                  % (r.stderr or "").strip()[:200])
            fails += 1
        else:
            r = run([hostbin], timeout=180, cwd=td)
            if r.returncode != 0 or r.stdout.strip() != "42":
                print("  [FAIL] libcfabric link API: rc=%d out=%r err=%r"
                      % (r.returncode, r.stdout.strip(), (r.stderr or "").strip()[:200]))
                fails += 1
            else:
                print("  [PASS] cf_link_files() links and runs at run time")

        # An undefined symbol must be diagnosed, not executed.
        u = os.path.join(td, "u.c")
        open(u, "w").write(UNDEF)
        r = run([CF, "--link", u, "--emit-only"])
        if r.returncode == 0 or "nobody_defines_this" not in (r.stderr + r.stdout):
            print("  [FAIL] undefined symbol was not reported")
            fails += 1
        else:
            print("  [PASS] undefined symbols are reported with their name")

    if fails:
        print("link: %d failure(s)" % fails)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
