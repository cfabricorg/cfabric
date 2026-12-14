#!/usr/bin/env python3
"""JVM differential suite: `cfabric --jvm` vs `clang -O2` on tests/programs.

Every program is compiled twice:

  * with clang, the reference oracle (stdout + exit code),
  * with `cfabric --jvm` and run on a real JVM with CF_JVM_PLAIN_MAIN=1, so the
    generated `main` behaves like a C main (no `result=` wrapper).

Programs the JVM target cannot lower yet are reported as UNSUPPORTED with the
compiler's diagnostic, and counted by reason.  That list *is* the remaining M5
work: libc, stack frames, indirect calls, varargs, atomics, SIMD.

    python3 tests/jvm_diff.py            # summary + failures
    python3 tests/jvm_diff.py -v         # also list every supported program
    python3 tests/jvm_diff.py --split=64 # emit every method through the
                                         # splitter at a tiny budget, so the
                                         # state trampoline runs on the whole
                                         # corpus and not only on >64 KiB
                                         # methods
"""
import glob
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
CF = os.path.join(ROOT, "cfabric")
PROG_DIR = os.path.join(ROOT, "tests", "programs")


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


def run(cmd, env=None, timeout=30):
    e = dict(os.environ)
    if env:
        e.update(env)
    try:
        return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout, env=e)
    except subprocess.TimeoutExpired:
        return subprocess.CompletedProcess(cmd, 124, "", "timeout")


def main():
    if not os.path.exists(CF):
        print("cfabric binary not found; run `make` first")
        return 1
    jdk = find_jdk()
    if not jdk:
        print("SKIP: no JDK found (set JAVA_HOME or install OpenJDK)")
        return 77
    java = os.path.join(jdk, "java")
    verbose = "-v" in sys.argv[1:]
    split = None
    for arg in sys.argv[1:]:
        if arg.startswith("--split="):
            split = arg.split("=", 1)[1]
    emit_env = {"CF_JVM_PLAIN_MAIN": "1"}
    if split:
        emit_env["CF_JVM_FORCE_SPLIT"] = split

    programs = sorted(glob.glob(os.path.join(PROG_DIR, "*.c")))
    td = tempfile.mkdtemp(prefix="cf-jvm-diff-")
    passed, failed, skipped, unsupported = [], [], [], {}
    try:
        for path in programs:
            name = os.path.basename(path)
            ref = os.path.join(td, name + ".ref")
            cc = run(["clang", "-O2", "-std=c99", path, "-lm", "-o", ref])
            if cc.returncode != 0:
                skipped.append((name, "clang: " + cc.stderr.strip().splitlines()[0]))
                continue
            ref_run = run([ref])

            outdir = os.path.join(td, name + ".cls")
            os.makedirs(outdir, exist_ok=True)
            emit = run([CF, "--jvm", "-o", os.path.join(outdir, "CFProgram.class"), path],
                       env=emit_env)
            if emit.returncode != 0:
                text = (emit.stderr or emit.stdout).strip().splitlines()
                reason = text[0] if text else "emit failed"
                # Group by the actual unsupported feature.
                m = re.search(r"unsupported (?:op|external function) '?([A-Za-z0-9_]+)'?", reason)
                key = m.group(1) if m else reason[:70]
                unsupported.setdefault(key, []).append(name)
                continue

            jvm_run = run([java, "-cp", outdir, "CFProgram"])
            if jvm_run.returncode == ref_run.returncode and jvm_run.stdout == ref_run.stdout:
                passed.append(name)
                if verbose:
                    print("  [PASS] " + name)
            else:
                failed.append((name, ref_run, jvm_run))

        print()
        total = len(programs)
        print("JVM differential suite: %d/%d programs match clang"
              % (len(passed), total))
        if unsupported:
            print("\nunsupported (%d):" % sum(len(v) for v in unsupported.values()))
            for key in sorted(unsupported, key=lambda k: (-len(unsupported[k]), k)):
                names = unsupported[key]
                print("  %-28s %d  %s" % (key, len(names),
                                          " ".join(n.split("_")[0] for n in names)))
        if skipped:
            print("\nskipped (%d):" % len(skipped))
            for name, why in skipped:
                print("  %-32s %s" % (name, why))
        if failed:
            print("\nfailures (%d):" % len(failed))
            for name, ref_run, jvm_run in failed:
                print("  %s" % name)
                print("    clang rc=%d stdout=%r" % (ref_run.returncode, ref_run.stdout[:160]))
                print("    jvm   rc=%d stdout=%r" % (jvm_run.returncode, jvm_run.stdout[:160]))
                err = (jvm_run.stderr or "").strip().splitlines()
                if err:
                    print("    jvm stderr: %s" % err[0][:160])
    finally:
        shutil.rmtree(td, ignore_errors=True)

    return 0 if not failed else 1


if __name__ == "__main__":
    sys.exit(main())
