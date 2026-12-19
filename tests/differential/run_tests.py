#!/usr/bin/env python3
"""Differential test suite: CFabric (ARM64, x86-64, Wasm and LLVM) vs clang -O2.

    python3 tests/differential/run_tests.py          # native targets only
    python3 tests/differential/run_tests.py --wasm   # also compile+run every program as wasm
    python3 tests/differential/run_tests.py --llvm   # LLVM IR through Clang only
"""
import glob
import os
import platform
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
PROG_DIR = os.path.join(ROOT, "tests", "programs")

# These cases exercise features that the RV64 and Wasm emitters lack.
HOSTED_ONLY_PROGRAMS = {
    "36_indirect_dispatch.c": "computed goto requires hosted ARM64 or x86-64",
    "42_atomics.c": "integer and pointer atomics require ARM64 or x86-64",
    "43_varargs.c": "va_list requires ARM64 or x86-64",
    "44_alloca.c": "alloca requires ARM64 or x86-64",
    "53_vla.c": "variable-length arrays use the dynamic stack, ARM64 or x86-64 only",
    "45_long_double.c": "variadic long double requires ARM64 or x86-64",
}


def run_cmd(cmd, cwd=ROOT):
    return subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=30)


def parse_jobs(argv):
    """--jobs N / --jobs=N / CF_TEST_JOBS, capped at 8.

    Each program is an independent clang build plus two process runs, so the
    pool is I/O and CPU mixed; more than 8 workers only adds contention to the
    oracle builds without shortening the wall clock.
    """
    jobs = None
    for i, a in enumerate(argv):
        if a == "--jobs" and i + 1 < len(argv):
            jobs = int(argv[i + 1])
        elif a.startswith("--jobs="):
            jobs = int(a.split("=", 1)[1])
    if jobs is None and os.environ.get("CF_TEST_JOBS"):
        jobs = int(os.environ["CF_TEST_JOBS"])
    if jobs is None:
        jobs = min(8, os.cpu_count() or 4)
    return max(1, jobs)


def run_pool(fn, items, workers):
    if workers <= 1:
        return [fn(x) for x in items]
    with ThreadPoolExecutor(max_workers=workers) as pool:
        return list(pool.map(fn, items))


def test_arch(arch_label, cfabric_cmd, clang_arch_flags, jobs, *, target):
    programs = sorted(glob.glob(os.path.join(PROG_DIR, "*.c")))
    assert programs, "No test programs found!"
    print(f"\n=== Differential Suite [{arch_label}] ({len(programs)} programs) ===")

    td = tempfile.mkdtemp()

    def one(path):
        name = os.path.basename(path)
        if target == "rv64" and name in HOSTED_ONLY_PROGRAMS:
            return ("SKIP", name, HOSTED_ONLY_PROGRAMS[name])
        ref_bin = os.path.join(td, name + ".ref")
        cc_cmd = ["clang", "-O2", "-std=c99"] + clang_arch_flags + [path, "-lm", "-o", ref_bin]
        cc = run_cmd(cc_cmd)
        if cc.returncode != 0:
            # The oracle rejected the source: not a CFabric result either way,
            # so it must not be counted as a failure (it used to be).
            return ("SKIP", name, f"clang failed: {cc.stderr.strip()}")
        ref_run = run_cmd([ref_bin])
        if target == "llvm":
            module = os.path.join(td, name + ".ll")
            exe = os.path.join(td, name + ".exe")
            build = run_cmd(cfabric_cmd + ["--arch=llvm", path, "-o", module])
            if build.returncode:
                return ("FAIL", name, f"LLVM IR generation: {build.stderr.strip()}")
            link = run_cmd(["clang", "-O2", module, "-lm", "-o", exe])
            if link.returncode:
                return ("FAIL", name, f"Clang on LLVM IR: {link.stderr.strip()}")
            cf_run = run_cmd([exe])
        else:
            cf_run = run_cmd(cfabric_cmd + [path])
        if cf_run.returncode == ref_run.returncode and cf_run.stdout == ref_run.stdout:
            return ("PASS", name, "")
        return ("FAIL", name,
                f"    ref rc={ref_run.returncode} out={ref_run.stdout!r}\n"
                f"    cf  rc={cf_run.returncode} out={cf_run.stdout!r} err={cf_run.stderr!r}")

    try:
        results = run_pool(one, programs, jobs)
    finally:
        shutil.rmtree(td, ignore_errors=True)

    passed = failed = skipped = 0
    for status, name, detail in results:
        if status == "PASS":
            print(f"  [PASS] {name}")
            passed += 1
        elif status == "SKIP":
            print(f"  [SKIP] {name}: {detail}")
            skipped += 1
        else:
            print(f"  [FAIL] {name}")
            print(detail)
            failed += 1

    tail = f", {skipped} skipped" if skipped else ""
    print(f"[{arch_label}] {passed}/{passed + failed} passed{tail}.")
    return failed == 0


def test_wasm(jobs):
    """Compile the supported differential programs to wasm and diff against clang.

    The reference is the native clang binary (same source, same C semantics);
    CFabric's module runs in Node with bench/wasm_host.js providing printf,
    malloc, qsort and friends.
    """
    programs = sorted(glob.glob(os.path.join(PROG_DIR, "*.c")))
    assert programs, "No test programs found!"
    node = shutil.which("node")
    cf = os.path.join(ROOT, "cfabric")
    if not node:
        print("[WASM] SKIP: node not found")
        return True
    if not os.path.exists(cf):
        print("[WASM] SKIP: cfabric not built")
        return True
    validate = shutil.which("wasm-validate")
    runner = os.path.join(ROOT, "bench", "wasm_run_program.js")
    print(f"\n=== Differential Suite [Wasm] ({len(programs)} programs) ===")

    td = tempfile.mkdtemp()

    def one(path):
        name = os.path.basename(path)
        if name in HOSTED_ONLY_PROGRAMS:
            return ("SKIP", name, HOSTED_ONLY_PROGRAMS[name])
        ref_bin = os.path.join(td, name + ".ref")
        cc = run_cmd(["clang", "-O2", "-std=c99", path, "-lm", "-o", ref_bin])
        if cc.returncode != 0:
            return ("SKIP", name, f"clang failed: {cc.stderr.strip()}")
        ref = run_cmd([ref_bin])

        wasm = os.path.join(td, name + ".wasm")
        build = run_cmd([cf, "--wasm", "-o", wasm, path])
        if build.returncode != 0:
            return ("FAIL", name, f"wasm build: {build.stderr.strip()[:200]}")
        if validate:
            v = run_cmd([validate, wasm])
            if v.returncode != 0:
                return ("FAIL", name, f"wasm-validate: {v.stderr.strip()[:200]}")
        got = run_cmd([node, runner, wasm])
        if got.returncode == ref.returncode and got.stdout == ref.stdout:
            return ("PASS", name, "")
        return ("FAIL", name,
                f"    ref rc={ref.returncode} out={ref.stdout!r}\n"
                f"    wasm rc={got.returncode} out={got.stdout!r} err={got.stderr!r}")

    try:
        results = run_pool(one, programs, jobs)
    finally:
        shutil.rmtree(td, ignore_errors=True)

    passed = failed = skipped = 0
    for status, name, detail in results:
        if status == "PASS":
            print(f"  [PASS] {name}")
            passed += 1
        elif status == "SKIP":
            print(f"  [SKIP] {name}: {detail}")
            skipped += 1
        else:
            print(f"  [FAIL] {name}")
            print(detail)
            failed += 1
    tail = f", {skipped} skipped" if skipped else ""
    print(f"[Wasm] {passed}/{passed + failed} passed{tail}.")
    return failed == 0


def main():
    ok = True
    host_arch = platform.machine()
    cf_native = os.path.join(ROOT, "cfabric")
    jobs = parse_jobs(sys.argv[1:])

    # Without an oracle there is no differential test to run.  Calling clang
    # unguarded raised FileNotFoundError and aborted the whole suite; a missing
    # toolchain is a skip, not a crash.
    if not shutil.which("clang"):
        print("[SKIP] clang not found on PATH; the differential suite needs it "
              "as the oracle.")
        sys.exit(0)

    if "--llvm" in sys.argv[1:]:
        sys.exit(0 if test_arch("LLVM", [cf_native], [], jobs, target="llvm") else 1)

    if host_arch in ("arm64", "aarch64"):
        ok &= test_arch("ARM64", [cf_native], [], jobs, target="arm64")
        cf_x64 = os.path.join(ROOT, "cfabric-x64")
        if os.path.exists(cf_x64):
            ok &= test_arch("x86-64", [cf_x64], ["-arch", "x86_64"], jobs, target="x64")
    else:
        ok &= test_arch("x86-64", [cf_native], [], jobs, target="x64")

    if "--wasm" in sys.argv[1:]:
        ok &= test_wasm(jobs)

    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
