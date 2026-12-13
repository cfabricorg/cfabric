#!/usr/bin/env python3
"""JVM classfile target test.

Compiles every `tests/jvm/*.c` program with `cfabric --jvm`, checks the
classfile structurally with `javap`, runs it on a real JVM, and compares the
printed result with the native JIT's.  Skips (77) when no JDK is installed.

The programs are deliberately tiny and self-contained: the JVM backend has no
libc shim yet, so any external call is rejected with a diagnostic instead.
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
    with tempfile.TemporaryDirectory() as td:
        for name in sources:
            src = os.path.join(SRCDIR, name)
            outdir = os.path.join(td, name[:-2])
            os.makedirs(outdir)
            cls = os.path.join(outdir, "CFProgram.class")

            r = run([CF, "--jvm", "-o", cls, src])
            if r.returncode != 0:
                print("FAIL %-24s emit: %s" % (name, (r.stderr or r.stdout).strip()))
                failures += 1
                continue

            r = run([javap, "-p", "-cp", outdir, "CFProgram"])
            if r.returncode != 0 or "f_main" not in r.stdout:
                print("FAIL %-24s javap rejection: %s" % (name, (r.stderr or r.stdout).strip()[:200]))
                failures += 1
                continue

            r = run([java, "-cp", outdir, "CFProgram"])
            text = (r.stdout or "") + (r.stderr or "")
            m = re.search(r"result=(-?\d+)", text)
            if not m:
                print("FAIL %-24s run: %s" % (name, text.strip()[:200]))
                failures += 1
                continue
            jvm_value = int(m.group(1))

            r = run([CF, "-DCF_NATIVE_MAIN", "-o", os.path.join(outdir, "native"), src])
            if r.returncode != 0:
                print("FAIL %-24s native build: %s" % (name, (r.stderr or r.stdout).strip()))
                failures += 1
                continue
            r = run([os.path.join(outdir, "native")])
            native_value = int(r.stdout.strip().split()[0])
            if native_value != jvm_value:
                print("FAIL %-24s mismatch: jvm=%d native=%d" % (name, jvm_value, native_value))
                failures += 1
                continue

            print("ok   %-24s result=%d" % (name, jvm_value))

        # Diagnostics: a program with an external call must fail cleanly.
        bad = os.path.join(td, "extern.c")
        with open(bad, "w") as fh:
            fh.write("#include <stdio.h>\nint main(void){ printf(\"x\\n\"); return 0; }\n")
        r = run([CF, "--jvm", "-o", os.path.join(td, "bad.class"), bad])
        if r.returncode == 0 or "EXTERN_CALL" not in (r.stderr or r.stdout):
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
