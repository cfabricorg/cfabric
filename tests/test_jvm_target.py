#!/usr/bin/env python3
"""JVM classfile target test.

Compiles every `tests/jvm/*.c` program with `cfabric --jvm`, checks the
classfile structurally with `javap`, runs it on a real JVM, and compares the
printed result with the native JIT's.  Skips (77) when no JDK is installed.

Also exercises the two M4 features that do not show up in a small program:

  * the same programs are re-emitted with `CF_JVM_FORCE_SPLIT=256`, so the
    method splitter and its state-array trampoline run on every construct in
    the corpus, not only on >64 KiB monsters;
  * a generated function whose monolithic bytecode is >64 KiB is compiled
    without any env var, which forces the automatic split path.

The programs are deliberately tiny and self-contained: each one is compared
with the native JIT's result for the same source, so the test does not depend
on the libc shim's behaviour.
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CF = os.path.join(ROOT, "cfabric")
SRCDIR = os.path.join(ROOT, "tests", "jvm")

# A core with a computed goto or an address-taken-local frame cannot be split
# (the label set / frame base does not travel through the state arrays), so the
# force-split pass leaves it monolithic.
NO_SPLIT = {"alloca.c", "qsort.c"}


def find_jdk():
    candidates = []
    if os.environ.get("JAVA_HOME"):
        candidates.append(os.path.join(os.environ["JAVA_HOME"], "bin"))
    candidates += [
        "/opt/homebrew/opt/openjdk/bin",
        "/usr/local/opt/openjdk/bin",
        "/usr/lib/jvm/default-java/bin",
    ]
    for path in candidates:
        if os.path.exists(os.path.join(path, "java")):
            return path
    java = shutil.which("java")
    return os.path.dirname(java) if java else None


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, cwd=ROOT, **kw)


def skip(msg):
    print("SKIP: " + msg)
    sys.exit(77)


def parse_result(text):
    """The program's result: the `result=` marker if the output did not
    interleave with it, else the last line that is a bare integer."""
    m = re.search(r"result=(-?\d+)", text)
    if m:
        return int(m.group(1))
    nums = re.findall(r"^(-?\d+)\s*$", text, re.M)
    if nums:
        return int(nums[-1])
    raise ValueError("no result in output: %r" % text.strip()[:200])


def main():
    if not os.path.exists(CF):
        print("cfabric binary not found; run `make` first")
        sys.exit(1)
    jdk = find_jdk()
    if not jdk:
        skip("no JDK found (set JAVA_HOME or install OpenJDK)")
    java = os.path.join(jdk, "java")
    javap = os.path.join(jdk, "javap")

    sources = sorted(f for f in os.listdir(SRCDIR) if f.endswith(".c"))
    if not sources:
        print("no tests/jvm sources found")
        sys.exit(1)

    failures = 0

    def native_value(src, outdir):
        os.makedirs(outdir, exist_ok=True)
        out = os.path.join(outdir, "native")
        # A file that needs a feature the host targets do not implement says
        # `ORACLE: clang` in its header and is checked against clang instead.
        text = open(src).read()
        if "ORACLE: clang" in text:
            cmd = ["clang", "-O2", "-std=c99", "-DCF_NATIVE_MAIN", "-o", out, src]
        else:
            cmd = [CF, "-DCF_NATIVE_MAIN", "-o", out, src]
        r = run(cmd)
        if r.returncode != 0:
            raise RuntimeError("native build: %s" % (r.stderr or r.stdout).strip())
        r = run([out])
        return parse_result(r.stdout)

    def emit_and_run(src, outdir, env=None):
        os.makedirs(outdir, exist_ok=True)
        cls = os.path.join(outdir, "CFProgram.class")
        e = dict(os.environ)
        if env:
            e.update(env)
        r = run([CF, "--jvm", "-o", cls, src], env=e)
        if r.returncode != 0:
            raise RuntimeError("emit: %s" % (r.stderr or r.stdout).strip())
        r = run([javap, "-p", "-cp", outdir, "CFProgram"])
        if r.returncode != 0 or "f_main" not in r.stdout:
            raise RuntimeError("javap rejection: %s" % (r.stderr or r.stdout).strip()[:200])
        methods = r.stdout
        r = run([java, "-cp", outdir, "CFProgram"])
        text = (r.stdout or "") + (r.stderr or "")
        try:
            value = parse_result(text)
        except ValueError:
            raise RuntimeError("run: %s" % text.strip()[:200])
        return value, methods

    with tempfile.TemporaryDirectory() as td:
        for name in sources:
            src = os.path.join(SRCDIR, name)
            outdir = os.path.join(td, name[:-2])
            try:
                native = native_value(src, outdir)
                jvm_value, _ = emit_and_run(src, outdir)
            except RuntimeError as exc:
                print("FAIL %-24s %s" % (name, exc))
                failures += 1
                continue
            if native != jvm_value:
                print("FAIL %-24s mismatch: jvm=%d native=%d" % (name, jvm_value, native))
                failures += 1
                continue
            print("ok   %-24s result=%d" % (name, jvm_value))

            # The same program through the splitter at a deliberately tiny
            # budget: every block becomes a part, so the state trampoline runs.
            try:
                split_value, methods = emit_and_run(src, outdir + "-split",
                                                    {"CF_JVM_FORCE_SPLIT": "64"})
            except RuntimeError as exc:
                print("FAIL %-24s split: %s" % (name, exc))
                failures += 1
                continue
            if split_value != native:
                print("FAIL %-24s split mismatch: jvm=%d native=%d" % (name, split_value, native))
                failures += 1
                continue
            if name not in NO_SPLIT and "_p0" not in methods:
                print("FAIL %-24s split: no part method emitted" % name)
                failures += 1
                continue
            print("ok   %-24s split result=%d" % (name, split_value))

        # A generated function whose bytecode is well over the 64 KiB limit.
        big = os.path.join(td, "big.c")
        with open(big, "w") as fh:
            fh.write("long big(long x) {\n    long a = x;\n")
            for i in range(4200):
                fh.write("    a = (a * 3 + %d) ^ (a >> 5);\n" % (i % 97 + 1))
                if i % 37 == 0:
                    fh.write("    if (a & 1) a += %d; else a -= %d;\n"
                             % (i % 13 + 1, i % 7 + 1))
            fh.write("    return a;\n}\n"
                     "long run(void) { return big(1234567) & 0x7FFFFFFF; }\n"
                     "#ifdef CF_NATIVE_MAIN\n"
                     "#include <stdio.h>\n"
                     "int main(void) { printf(\"%lld\\n\", (long long)run()); return 0; }\n"
                     "#else\n"
                     "int main(void) { return (int)run(); }\n"
                     "#endif\n")
        try:
            bigdir = os.path.join(td, "big")
            native = native_value(big, bigdir)
            # Clear an inherited force-split budget: this case is about the
            # automatic (>64 KiB) path.
            value, methods = emit_and_run(big, bigdir, {"CF_JVM_FORCE_SPLIT": ""})
            if value != native:
                raise RuntimeError("mismatch: jvm=%d native=%d" % (value, native))
            if "_p1" not in methods:
                raise RuntimeError("no split parts in a >64 KiB method")
        except RuntimeError as exc:
            print("FAIL %-24s %s" % ("generated >64KiB", exc))
            failures += 1
        else:
            print("ok   %-24s result=%d (automatic split)" % ("generated >64KiB", value))

        # The same size with an address-taken local: the frame base has to
        # travel through the splitter's state arrays.
        bigfc = os.path.join(td, "bigf.c")
        with open(bigfc, "w") as fh:
            fh.write("long bigf(long x) {\n    long slot[2];\n"
                     "    slot[0] = x;\n    long a = x;\n    long *p = &slot[1];\n")
            for i in range(2400):
                fh.write("    a = (a * 3 + %d) ^ (a >> 5);\n" % (i % 89 + 1))
                if i % 3 == 0:
                    fh.write("    *p = a; a += slot[0] + *p;\n")
                if i % 37 == 0:
                    fh.write("    if (a & 1) a += %d; else a -= %d;\n"
                             % (i % 11 + 1, i % 5 + 1))
            fh.write("    return a;\n}\n"
                     "long run(void) { return bigf(7654321) & 0x7FFFFFFF; }\n"
                     "#ifdef CF_NATIVE_MAIN\n"
                     "#include <stdio.h>\n"
                     "int main(void) { printf(\"%lld\\n\", (long long)run()); return 0; }\n"
                     "#else\n"
                     "int main(void) { return (int)run(); }\n"
                     "#endif\n")
        try:
            bfdir = os.path.join(td, "bigf")
            native = native_value(bigfc, bfdir)
            value, methods = emit_and_run(bigfc, bfdir, {"CF_JVM_FORCE_SPLIT": ""})
            if value != native:
                raise RuntimeError("mismatch: jvm=%d native=%d" % (value, native))
            if "_p1" not in methods:
                raise RuntimeError("no split parts in a framed >64 KiB method")
        except RuntimeError as exc:
            print("FAIL %-24s %s" % ("generated framed >64KiB", exc))
            failures += 1
        else:
            print("ok   %-24s result=%d (framed split)" % ("generated framed >64KiB", value))

        # A computed goto whose function is well over the 64 KiB limit: the
        # splitter has to carry the label set through the part dispatcher.
        bigg = os.path.join(td, "biggoto.c")
        with open(bigg, "w") as fh:
            fh.write("long biggoto(long x) {\n    long a = x;\n    void *tab[64];\n")
            for i in range(64):
                fh.write("    tab[%d] = &&L%d;\n" % (i, i))
            fh.write("    goto *tab[a & 63];\n")
            for i in range(64):
                fh.write("L%d:\n" % i)
                for j in range(70):
                    fh.write("    a = (a * 3 + %d) ^ (a >> 5);\n" % ((i + j) % 97 + 1))
                    if j % 9 == 0:
                        fh.write("    if (a & 1) a += %d; else a -= %d;\n"
                                 % ((i + j) % 11 + 1, (i + j) % 7 + 1))
            fh.write("    return a;\n}\n"
                     "long run(void) { return biggoto(1234567) & 0x7FFFFFFF; }\n"
                     "#ifdef CF_NATIVE_MAIN\n"
                     "#include <stdio.h>\n"
                     "int main(void) { printf(\"%lld\\n\", (long long)run()); return 0; }\n"
                     "#else\n"
                     "int main(void) { return (int)run(); }\n"
                     "#endif\n")
        try:
            bgdir = os.path.join(td, "biggoto")
            native = native_value(bigg, bgdir)
            value, methods = emit_and_run(bigg, bgdir, {"CF_JVM_FORCE_SPLIT": ""})
            if value != native:
                raise RuntimeError("mismatch: jvm=%d native=%d" % (value, native))
            if "_p1" not in methods:
                raise RuntimeError("no split parts in a >64 KiB computed-goto method")
        except RuntimeError as exc:
            print("FAIL %-24s %s" % ("generated >64KiB goto", exc))
            failures += 1
        else:
            print("ok   %-24s result=%d (automatic split)" % ("generated >64KiB goto", value))

        # Diagnostics: a program with an external call the shim does not cover
        # must fail cleanly.
        bad = os.path.join(td, "extern.c")
        with open(bad, "w") as fh:
            fh.write("#include <stdio.h>\n"
                     "int main(void){ return fopen(\"x\", \"r\") != 0; }\n")
        r = run([CF, "--jvm", "-o", os.path.join(td, "bad.class"), bad])
        if r.returncode == 0 or "unsupported external function" not in (r.stderr or r.stdout):
            print("FAIL extern-call diagnostic: %s" % (r.stderr or r.stdout).strip()[:200])
            failures += 1
        else:
            print("ok   extern-call diagnostic")

    if failures:
        print("%d JVM test(s) failed" % failures)
        sys.exit(1)
    print("all JVM target tests passed")


if __name__ == "__main__":
    main()
