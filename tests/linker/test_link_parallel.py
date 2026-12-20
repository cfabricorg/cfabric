#!/usr/bin/env python3
"""Parallel --link: identical behaviour, ordered imports, and safe fallbacks.

`--jobs N` compiles translation units in forked workers that write into fixed
slices of a MAP_SHARED slab and data arena.  The parent then imports their
symbols and relocations in command-line order and runs the ordinary finalizer,
so a linked program must behave exactly like the sequential one -- including
when a worker cannot honour a slice and the parent has to fall back.

Every case here compares against the sequential binary and, where it is valid
C, against clang.  The fallback cases are deliberate: an oversized data slice
and a TU with more relocations than one shared result slot can hold must still
produce a working program, not a diagnostic.
"""
import os
import platform
import re
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CF = os.path.join(ROOT, "cfabric")


def run(args, cwd=None, timeout=180, env=None):
    e = dict(os.environ)
    if env:
        e.update(env)
    return subprocess.run(args, cwd=cwd, capture_output=True, text=True,
                          timeout=timeout, env=e)


def tu_source(i, n):
    fwd = ""
    use_next = ""
    if i + 1 < n:
        fwd = "int tu_func_%d(int x);\n" % (i + 1)
        use_next = "s += tu_func_%d(x + %d);" % (i + 1, i)
    return fwd + """
int gv_%d = %d;
const char *s_%d = "tu-%d";
static int helper(void) { return %d; }
int tu_func_%d(int x) {
    int s = helper();
    for (int k = 0; k < 9; k++) s += (x * k + %d) %% 7;
    %s
    return s + gv_%d;
}
""" % (i, i * 3 + 1, i, i, i, i, i, use_next, i)


def main_source(n):
    calls = " + ".join("tu_func_%d(1)" % i for i in range(n))
    gsum = " + ".join("gv_%d" % i for i in range(n))
    strs = ", ".join("s_%d" % i for i in range(n))
    decls = "".join("extern int tu_func_%d(int);\nextern int gv_%d;\nextern const char *s_%d;\n" % (i, i, i)
                    for i in range(n))
    fmt = "%d" + " %s" * n
    return (decls + "#include <stdio.h>\n"
            "int main(void) {\n"
            "    int v = %s + %s;\n"
            '    printf("%s\\n", v, %s);\n'
            "    return 0;\n}\n" % (calls, gsum, fmt, strs))


def stats_code(stderr):
    m = re.search(r"code=(\d+) B", stderr)
    return int(m.group(1)) if m else None


def main():
    if platform.machine() not in ("arm64", "aarch64", "x86_64", "amd64"):
        print("link_parallel: SKIP (--link requires an ARM64 or x86-64 host)")
        return 0
    if not os.path.exists(CF):
        print("link_parallel: build the compiler first (make)")
        return 2

    fails = 0
    n = 12
    with tempfile.TemporaryDirectory() as td:
        files = []
        for i in range(n):
            p = os.path.join(td, "p%02d.c" % i)
            open(p, "w").write(tu_source(i, n))
            files.append(p)
        mp = os.path.join(td, "main.c")
        open(mp, "w").write(main_source(n))
        all_tus = files + [mp]

        # clang is the independent oracle for the same source.
        ref = os.path.join(td, "ref")
        cc = run(["clang", "-O1", "-w", "-o", ref] + all_tus)
        want = None
        if cc.returncode == 0:
            want = run([ref]).stdout

        def link(jobs, extra=()):
            args = [CF, "--link"] + all_tus + ["--jobs", str(jobs), "--stats"] + list(extra)
            return run(args, cwd=td)

        serial = link(1)
        if serial.returncode != 0:
            print("  [FAIL] sequential link failed: %s" % serial.stderr.strip()[:200])
            fails += 1
        par = [link(j) for j in (2, 4, 8)]
        for j, r in zip((2, 4, 8), par):
            if r.returncode != 0:
                print("  [FAIL] --jobs %d failed: %s" % (j, r.stderr.strip()[:200]))
                fails += 1
                continue
            if want is not None and r.stdout != want:
                print("  [FAIL] --jobs %d output differs from clang: %r vs %r"
                      % (j, r.stdout, want))
                fails += 1
            elif r.stdout != serial.stdout:
                print("  [FAIL] --jobs %d output differs from --jobs 1" % j)
                fails += 1
        if fails == 0:
            print("  [PASS] --jobs 2/4/8 produce the serial program's output")

        # The parallel path must actually have run, and report used bytes rather
        # than the slice-end addresses.
        trace = run([CF, "--link"] + all_tus + ["--jobs", "4", "--stats"],
                    cwd=td, env={"CF_LINK_TRACE": "1"})
        if "[par] linked" not in trace.stderr:
            print("  [FAIL] --jobs 4 did not use the parallel linker: %s"
                  % trace.stderr.strip().replace("\n", " | ")[:300])
            fails += 1
        else:
            code = stats_code(trace.stderr)
            if code is None or code > 1 << 20:
                print("  [FAIL] reported code size looks like a slice end: %r" % code)
                fails += 1
            else:
                print("  [PASS] parallel path used and reports used code bytes (%d B)" % code)

        # Repeatability: three parallel runs, one output.
        outs = {link(4).stdout for _ in range(3)}
        if len(outs) != 1:
            print("  [FAIL] parallel link is not deterministic: %r" % outs)
            fails += 1
        else:
            print("  [PASS] repeated parallel links agree")

        # Data-slice overflow (>256 KB of globals in one TU) must fall back to
        # the sequential path and still run correctly.
        big = os.path.join(td, "big.c")
        open(big, "w").write("char padding[300000];\n"
                             "int big_val(void) { padding[0] = 4; return padding[0] + 1; }\n")
        mb = os.path.join(td, "mainbig.c")
        open(mb, "w").write("#include <stdio.h>\nint big_val(void);\n"
                            "int main(void){printf(\"%d\\n\", big_val());return 0;}\n")
        big_tus = [big] + all_tus
        big_serial = run([CF, "--link"] + big_tus + ["--jobs", "1"], cwd=td)
        r = run([CF, "--link"] + big_tus + ["--jobs", "4"], cwd=td,
                env={"CF_LINK_TRACE": "1"})
        if r.returncode != 0 or r.stdout != big_serial.stdout:
            print("  [FAIL] oversized data slice: rc=%d out=%r err=%r"
                  % (r.returncode, r.stdout, r.stderr.strip()[-300:]))
            fails += 1
        elif "[par] fallback" not in r.stderr:
            print("  [FAIL] oversized data slice did not fall back: %s"
                  % r.stderr.strip()[-300:])
            fails += 1
        else:
            print("  [PASS] data-slice overflow falls back and runs")

        # Relocation-slot overflow: 600 extern call sites in one TU, more than
        # one result slot records.  Must fall back and produce the output.
        many = os.path.join(td, "many.c")
        lines = ["#include <stdio.h>", "int many(void) {"]
        lines += ['    printf("%d\\n", %d);' % (k, k) for k in range(600)]
        lines += ["    return 0;", "}"]
        open(many, "w").write("\n".join(lines) + "\n")
        mm = os.path.join(td, "mainmany.c")
        open(mm, "w").write("int many(void);\nint main(void){return many();}\n")
        many_tus = [many] + all_tus
        many_serial = run([CF, "--link"] + many_tus + ["--jobs", "1"], cwd=td)
        r = run([CF, "--link"] + many_tus + ["--jobs", "4"], cwd=td,
                env={"CF_LINK_TRACE": "1"})
        if r.returncode != 0 or r.stdout != many_serial.stdout:
            print("  [FAIL] relocation overflow: rc=%d lines=%d err=%r"
                  % (r.returncode, len(r.stdout.split()), r.stderr.strip()[-300:]))
            fails += 1
        elif "[par] fallback" not in r.stderr:
            print("  [FAIL] relocation overflow did not fall back: %s"
                  % r.stderr.strip()[-300:])
            fails += 1
        else:
            print("  [PASS] relocation-slot overflow falls back and runs")

        # Function pointers stored in a global table in another TU.  The table
        # is initialised through OP_CORE_ADDR, so a worker that emits it before
        # the defining TU has been imported must record a relocation, not bake
        # a placeholder address.
        fa = os.path.join(td, "fa.c")
        open(fa, "w").write("int fa(void) { return 11; }\n"
                            "int fb(void) { return 22; }\n")
        mfa = os.path.join(td, "mainfa.c")
        open(mfa, "w").write("#include <stdio.h>\n"
                             "int fa(void); int fb(void);\n"
                             "int (*tbl[2])(void) = { fa, fb };\n"
                             "int main(void) { printf(\"%d %d\\n\", tbl[0](), tbl[1]()); return 0; }\n")
        fa_tus = [fa] + all_tus[:-1] + [mfa]
        fa_serial = run([CF, "--link"] + fa_tus + ["--jobs", "1"], cwd=td)
        r = run([CF, "--link"] + fa_tus + ["--jobs", "4"], cwd=td,
                env={"CF_LINK_TRACE": "1"})
        if (r.returncode != 0 or r.stdout != fa_serial.stdout
                or r.stdout.strip() != "11 22" or "[par] linked" not in r.stderr):
            print("  [FAIL] cross-TU function-pointer table: rc=%d out=%r err=%r"
                  % (r.returncode, r.stdout, r.stderr.strip()[-300:]))
            fails += 1
        else:
            print("  [PASS] cross-TU function-pointer table")

        # Both object references and their initializers must survive import
        # when the definition is in another worker or a later TU.
        tls_def = os.path.join(td, "tls_def.c")
        tls_use = os.path.join(td, "tls_use.c")
        open(tls_def, "w").write("__thread int t = 9; int *slot(void) { return &t; }\n")
        open(tls_use, "w").write("""
#include <pthread.h>
extern __thread int t;
extern __thread int errno;
int *slot(void);
static void *worker(void *creator_errno) {
    if (creator_errno == &errno || &t != slot() || t != 9) return (void *)1;
    ++t;
    return *slot() == 10 ? 0 : (void *)1;
}
int main(void) {
    pthread_t th;
    void *result;
    *slot() = 17;
    if (slot() != &t || t != 17) return 1;
    if (pthread_create(&th, 0, worker, &errno) || pthread_join(th, &result)) return 2;
    return result || t != 17;
}
""")
        for jobs, order in ((1, [tls_def, tls_use]), (1, [tls_use, tls_def]), (2, [tls_use, tls_def])):
            r = run([CF, "--jobs", str(jobs), "--link"] + order + files, cwd=td,
                    env={"CF_LINK_TRACE": "1"})
            if r.returncode or (jobs > 1 and "[par] linked" not in r.stderr):
                print(f"  [FAIL] cross-TU TLS --jobs {jobs}: {r.returncode} {r.stderr[-300:]}")
                fails += 1
                break
        else:
            print("  [PASS] serial and parallel cross-TU TLS and host errno")

        # Heavy files at multiples of four used to pile up on worker zero.
        # Similar long names also check that the parent receives full symbols
        # and deferred relocations when inputs are compiled out of order.
        uneven = []
        prefix = "long_symbol_" + "x" * 64
        heavy = (0, 4, 8, 12)
        for i in range(16):
            path = os.path.join(td, f'skew{i}.c')
            with open(path, 'w') as f:
                if i in heavy:
                    f.write("/*" + "x" * 8000 + "*/\n")
                f.write(f'int {prefix}{i}(void){{return {i};}}\n')
            uneven.append(path)
        driver = os.path.join(td, 'skew_main.c')
        with open(driver, 'w') as f:
            for i in range(16):
                f.write(f'int {prefix}{i}(void);\n')
            f.write('int main(void){return (' + '+'.join(f'{prefix}{i}()' for i in range(16))
                    + ') != 120;}\n')
        for order in (uneven, sorted(uneven, key=os.path.getsize, reverse=True)):
            r = run([CF, '--link', *order, driver, '--jobs=4'], cwd=td,
                    env={'CF_LINK_TRACE': '1'})
            assigned = {int(i): int(w) for w, i in re.findall(r'\[w(\d+)\] tu (\d+) [0-9.]+ ms', r.stderr)}
            owners = {assigned.get(order.index(uneven[i])) for i in heavy}
            if r.returncode or '[par] linked' not in r.stderr or owners != set(range(4)):
                print(f'  [FAIL] heavy TU distribution: {owners} {r.stderr[-300:]}')
                fails += 1
                break
        else:
            print('  [PASS] heavy TUs distributed evenly in both input orders')

        # Input order, not scheduling order, controls duplicate diagnostics.
        first, last = uneven[1], uneven[0]
        with open(first, 'a') as f:
            f.write('int duplicate(void){return 1;}\n')
        with open(last, 'a') as f:
            f.write('int duplicate(void){return 2;}\n')
        r = run([CF, '--link', first, *uneven[2:], last, driver, '--jobs=4'], cwd=td)
        if not r.returncode or f"{first} and {last}" not in r.stderr:
            print(f'  [FAIL] duplicate diagnostic order: {r.stderr[-300:]}')
            fails += 1
        else:
            print('  [PASS] duplicate diagnostic follows input order')

        # A genuinely broken TU must still be diagnosed (the parallel worker's
        # output is suppressed; the sequential retry must report it).
        bad = os.path.join(td, "bad.c")
        open(bad, "w").write("int broken( { return 1; }\n")
        r = run([CF, "--link", bad, mp, "--jobs", "4"], cwd=td)
        if r.returncode == 0 or not r.stderr.strip():
            print("  [FAIL] a broken TU was not diagnosed: rc=%d err=%r"
                  % (r.returncode, r.stderr.strip()[:200]))
            fails += 1
        else:
            print("  [PASS] a broken TU is diagnosed through the fallback")

        # --jobs is a --link knob.
        r = run([CF, "--jobs", "4", mp])
        if r.returncode == 0 or "--jobs requires --link" not in r.stderr:
            print("  [FAIL] --jobs without --link was accepted: rc=%d err=%r"
                  % (r.returncode, r.stderr.strip()[:200]))
            fails += 1
        else:
            print("  [PASS] --jobs without --link is rejected")

    if fails:
        print("link_parallel: %d failure(s)" % fails)
        return 1
    print("all parallel-link tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
