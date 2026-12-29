#!/usr/bin/env python3
"""GPU source emission, flag conflicts, and optional vendor compilation and launches."""
import glob
import os
import platform
import shutil
import subprocess
import sys
import tempfile

SUITE_DIR = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(SUITE_DIR, "..", "..", ".."))
CF = os.path.join(ROOT, "cfabric")
SRC = "int f(int a, int b){ return (a + b) * 2; } int main(void){ return f(3,4); }"
HELLO = '#include <stdio.h>\nint main(void) { printf("Hello World\\n"); }'
CUDA_FORMAT = ('#include <stdio.h>\nint main(int x) { '
               'return printf("%d %d %s %lld %.2f\\n", x, -15, "abc" + 1, -8LL, 2.5); }')


def rocm_libdir():
    """Directory containing libamdhip64, or None when ROCm is not installed."""
    cands = []
    env = os.environ.get("CF_ROCM_LIB_DIR")
    if env:
        cands.append(env)
    cands += ["/usr/lib/x86_64-linux-gnu", "/usr/lib64",
              "/opt/rocm/lib", "/opt/rocm/lib64"]
    for d in cands:
        if d and glob.glob(os.path.join(d, "libamdhip64.so*")):
            return d
    return None


def hip_live():
    return os.path.exists("/dev/kfd") and rocm_libdir() is not None


def run(args, cwd=ROOT):
    return subprocess.run(args, cwd=cwd, capture_output=True, text=True, timeout=120)


def main():
    print("\n=== GPU targets ===")
    if not os.path.exists(CF):
        print("  [SKIP] cfabric binary not built")
        return 0
    fails = 0

    # 1. PTX text
    r = run([CF, "--gpu=cuda", "-e", SRC])
    ok = (r.returncode == 0 and ".version 7.0" in r.stdout and
          ".entry cf_k_0" in r.stdout and "ret;" in r.stdout)
    print(f"  [{'PASS' if ok else 'FAIL'}] CUDA: emits PTX with .entry kernels")
    if not ok:
        print(f"         rc={r.returncode} out={r.stdout[:200]!r} err={r.stderr[:200]!r}")
        fails += 1

    cuda_available = True
    for source, output in [(HELLO, "Hello World\nresult=0\n"),
                           (CUDA_FORMAT, "-7 -15 bc -8 2.50\nresult=5\n")]:
        r = run([CF, "--gpu=cuda", "-e", source])
        ok = (r.returncode == 0 and ".global .align 8 .b8 cf_strings[" in r.stdout and
              "cvta.global.u64" in r.stdout and "call (cf_print_result), vprintf" in r.stdout)
        print(f"  [{'PASS' if ok else 'FAIL'}] CUDA emits printf for {output.splitlines()[0]!r}")
        if not ok:
            print(f"         rc={r.returncode} out={r.stdout[:200]!r} err={r.stderr[:200]!r}")
            fails += 1
            continue

        if not cuda_available:
            continue
        r = run([CF, "--gpu=cuda", "--gpu-run", "--gpu-arg=-7", "-e", source])
        if r.returncode != 0 and ("libcuda.so not available" in r.stderr or
                                  "no usable CUDA device" in r.stderr):
            print("  [SKIP] live CUDA printf (CUDA driver or device unavailable)")
            cuda_available = False
            continue
        ok = r.returncode == 0 and r.stdout == output
        print(f"  [{'PASS' if ok else 'FAIL'}] CUDA runs printf for {output.splitlines()[0]!r}")
        if not ok:
            print(f"         rc={r.returncode} out={r.stdout[:200]!r} err={r.stderr[:200]!r}")
            fails += 1

    # 2. HIP text
    r = run([CF, "--gpu=hip", "-e", SRC])
    ok = (r.returncode == 0 and "__global__ void cf_k_0" in r.stdout and
          "cf_args[255]" in r.stdout and "return;" in r.stdout)
    print(f"  [{'PASS' if ok else 'FAIL'}] HIP: emits __global__ kernels")
    if not ok:
        print(f"         rc={r.returncode} out={r.stdout[:200]!r} err={r.stderr[:200]!r}")
        fails += 1

    # 3. --gpu-dump and -o write the source to a file
    with tempfile.TemporaryDirectory() as td:
        path = os.path.join(td, "kernel.ptx")
        r = run([CF, "--gpu=cuda", "--gpu-dump=" + path, "-e", SRC])
        ok = r.returncode == 0 and os.path.exists(path) and ".entry" in open(path).read()
        print(f"  [{'PASS' if ok else 'FAIL'}] --gpu-dump writes the source file")
        if not ok:
            print(f"         rc={r.returncode} err={r.stderr.strip()[:200]}")
            fails += 1

    # 4. Unsupported ops are diagnosed, never silently dropped
    r = run([CF, "--gpu=cuda", "-e", "extern long unknown(long); long f(long x){return unknown(x);}"])
    ok = r.returncode != 0 and "no device equivalent" in r.stderr
    print(f"  [{'PASS' if ok else 'FAIL'}] unsupported ops produce a clear diagnostic")
    if not ok:
        print(f"         rc={r.returncode} err={r.stderr.strip()[:200]}")
        fails += 1

    # 5. Output-mode conflicts
    for extra, why in ((["--link"], "--link"), (["--parallel"], "--parallel"),
                       (["--exe"], "--exe")):
        r = run([CF, "--gpu=cuda", *extra, "-e", SRC])
        ok = r.returncode != 0
        print(f"  [{'PASS' if ok else 'FAIL'}] GPU target rejects {why}")
        if not ok:
            fails += 1

    # 5b. Metal/MSL emission, offline compilation, and a live kernel run
    r = run([CF, "--gpu=metal", "-e", SRC])
    ok = (r.returncode == 0 and "#include <metal_stdlib>" in r.stdout and
          "kernel void cf_k_0" in r.stdout and "[[thread_position_in_grid]]" in r.stdout)
    print(f"  [{'PASS' if ok else 'FAIL'}] Metal: emits MSL kernels")
    if not ok:
        print(f"         rc={r.returncode} out={r.stdout[:200]!r} err={r.stderr[:200]!r}")
        fails += 1

    normal = run([CF, "--gpu=metal", "-e",
                  "float f(float *p, float v) { *p = *p + v; return *p; }"])
    volatile = run([CF, "--gpu=metal", "-e",
                    "float f(volatile float *p, float v) { *p = *p + v; return *p; }"])
    ok = (normal.returncode == 0 and "cf_load<float>" in normal.stdout and
          "*(CF_DEVICE float *)" in normal.stdout and
          "cf_load_at<float>" not in normal.stdout and
          volatile.returncode == 0 and "cf_load_at<float>" in volatile.stdout and
          "*(CF_DEVICE volatile float *)" in volatile.stdout)
    print(f"  [{'PASS' if ok else 'FAIL'}] Metal keeps ordinary loads non-volatile and preserves volatile")
    if not ok:
        print(f"         normal={normal.stderr[:200]!r} volatile={volatile.stderr[:200]!r}")
        fails += 1

    literal = run([CF, "--gpu=metal", "-e", HELLO])
    formatted = run([CF, "--gpu=metal", "-e",
                     '#include <stdio.h>\nint main(void) { return printf("%d", 42); }'])
    ok = (literal.returncode == 0 and "cf_printf(cf_stdout," in literal.stdout and
          formatted.returncode == 0 and "cf_printf(cf_stdout," in formatted.stdout)
    print(f"  [{'PASS' if ok else 'FAIL'}] Metal emits literal and formatted printf")
    if not ok:
        print(f"         literal: {literal.stderr[:200]!r} formatted: {formatted.stderr[:200]!r}")
        fails += 1

    if shutil.which("xcrun") and r.returncode == 0:
        with tempfile.TemporaryDirectory() as td:
            metal = os.path.join(td, "kernel.metal")
            air = os.path.join(td, "kernel.air")
            libout = os.path.join(td, "kernel.metallib")
            with open(metal, "w") as f:
                f.write(r.stdout)
            c = subprocess.run(["xcrun", "metal", "-c", metal, "-o", air],
                               cwd=ROOT, capture_output=True, text=True, timeout=120)
            if c.returncode != 0 and "missing Metal Toolchain" in c.stderr:
                print("  [SKIP] offline MSL compilation (Xcode Metal Toolchain unavailable)")
            else:
                if c.returncode == 0:
                    c = subprocess.run(["xcrun", "metallib", air, "-o", libout],
                                       cwd=ROOT, capture_output=True, text=True, timeout=120)
                ok = c.returncode == 0
                print(f"  [{'PASS' if ok else 'FAIL'}] emitted MSL compiles with xcrun metal/metallib")
                if not ok:
                    print(f"         {c.stderr.strip()[:200]}")
                    fails += 1

            probe = os.path.join(SUITE_DIR, "metal_launch_probe.c")
            exe = os.path.join(td, "probe")
            cc = subprocess.run(["cc", "-std=c99", "-I" + os.path.join(ROOT, "include"),
                                 probe, "-L" + ROOT, "-lcfabric", "-o", exe],
                                cwd=ROOT, capture_output=True, text=True)
            if cc.returncode == 0:
                env = dict(os.environ)
                env["DYLD_LIBRARY_PATH"] = ROOT
                got = subprocess.run([exe, metal], cwd=ROOT, capture_output=True,
                                     text=True, env=env, timeout=120)
                ok = got.returncode == 0 and got.stdout.startswith("0 14 ")
                print(f"  [{'PASS' if ok else 'FAIL'}] live Metal kernel returns 14 (3+4)*2")
                if not ok:
                    print(f"         rc={got.returncode} out={got.stdout[:200]!r} err={got.stderr[:200]!r}")
                    fails += 1
            else:
                print("  [SKIP] Metal launcher probe could not be compiled")
                print(f"         {cc.stderr.strip()[:200]}")

        prints = ('#include <stdio.h>\nint main(int x) { if (x != 3) printf("unexpected"); '
                  'printf("Hello "); return printf("100%%\\n"); }')
        formats = ('#include <stdio.h>\nstatic const char *fmt = "%s:%+05d/%#x %.*s%%\\n"; '
                   'int k(int x) { return printf(fmt, "val", x + 4, 42u, 2, "metal"); }')
        decimals = ('#include <stdio.h>\nstatic volatile double value = 1.25; '
                    'int k(void) { int n = 0; double d = value; '
                    'int count = printf("%+.2f %.2e %.4g %a %g%n\\n", d, d, d, d, 0x1p-1074, &n); '
                    'return count > 0 && n == count - 1; }')
        for source, output in [(HELLO, "Hello World\nresult=0\n"),
                               (prints, "Hello 100%\nresult=5\n"),
                               (formats, "val:+0007/0x2a me%\nresult=19\n"),
                               (decimals, "+1.25 1.25e+00 1.25 0x1.4p+0 4.94066e-324\nresult=1\n")]:
            got = run([CF, "--gpu=metal", "--gpu-run", "--gpu-arg=3", "-e", source])
            ok = got.returncode == 0 and got.stdout == output
            print(f"  [{'PASS' if ok else 'FAIL'}] --gpu-run prints {output.splitlines()[0]!r}")
            if not ok:
                print(f"         rc={got.returncode} out={got.stdout[:200]!r} err={got.stderr[:200]!r}")
                fails += 1

        signed = run([CF, "--gpu=metal", "--gpu-run", "--gpu-arg=-7", "--gpu-arg=3", "-e",
                      "int k(int x, int y) { return x < y && x / y == -2 && x % y == -1; }"])
        ok = signed.returncode == 0 and signed.stdout == "result=1\n"
        print(f"  [{'PASS' if ok else 'FAIL'}] Metal signed comparison and division agree with C")
        if not ok:
            print(f"         out={signed.stdout[:200]!r} err={signed.stderr[:200]!r}")
            fails += 1

        bits = run([CF, "--gpu=metal", "--gpu-run", "--gpu-arg=-16", "--gpu-arg=2", "-e",
                    "int k(int x, int n) { return (x >> n) == -4 && (x >> 2) == -4 && "
                    "((unsigned)x >> n) == 1073741820u && __builtin_clz((unsigned)n) == 30; }"])
        ok = bits.returncode == 0 and bits.stdout == "result=1\n"
        print(f"  [{'PASS' if ok else 'FAIL'}] Metal handles variable right shifts and leading zeros")
        if not ok:
            print(f"         out={bits.stdout[:200]!r} err={bits.stderr[:200]!r}")
            fails += 1

        initial = run([CF, "--gpu=metal", "--gpu-run", "-e",
                       "static int a[3] = { 7, 0, 5 }; static int *p = &a[2]; static int z; "
                       "int k(void) { return a[0] + a[1] + *p + z; }"])
        ok = initial.returncode == 0 and initial.stdout == "result=12\n"
        print(f"  [{'PASS' if ok else 'FAIL'}] Metal initializes CLI globals and relocates pointers")
        if not ok:
            print(f"         out={initial.stdout[:200]!r} err={initial.stderr[:200]!r}")
            fails += 1

        for body in ["sum += i;", "{ a[i] = i; sum += a[i]; }"]:
            source = ("static int a[8]; int k(void) { int sum = 0; "
                      f"for (int i = 0; i < 8; i++) {body} return sum; }}")
            reduction = run([CF, "--gpu=metal", "--gpu-run", "--gpu-auto-loop", "--gpu-threads=8", "-e", source])
            ok = reduction.returncode == 0 and reduction.stdout == "result=28\n"
            print(f"  [{'PASS' if ok else 'FAIL'}] Metal keeps reduction serial for {body!r}")
            if not ok:
                print(f"         out={reduction.stdout[:200]!r} err={reduction.stderr[:200]!r}")
                fails += 1

        atomic = run([CF, "--gpu=metal", "--gpu-run", "-e",
                      "static int g; int k(void) { int expected = 0; __atomic_store_n(&g, 9, 0); "
                      "int a = __atomic_fetch_add(&g, 2, 0); "
                      "int b = __atomic_compare_exchange_n(&g, &expected, 19, 0, 0, 0); "
                      "int c = __atomic_compare_exchange_n(&g, &expected, 19, 0, 0, 0); "
                      "return a == 9 && b == 0 && c == 1 && expected == 11 && __atomic_load_n(&g, 0) == 19; }"])
        ok = atomic.returncode == 0 and atomic.stdout == "result=1\n"
        print(f"  [{'PASS' if ok else 'FAIL'}] Metal runs relaxed atomic operations")
        if not ok:
            print(f"         out={atomic.stdout[:200]!r} err={atomic.stderr[:200]!r}")
            fails += 1

        if int(platform.mac_ver()[0].split(".")[0] or 0) >= 27:
            ordered = run([CF, "--gpu=metal", "--gpu-run", "-e",
                           "static int g; int k(void) { int expected = 8; __atomic_store_n(&g, 6, 3); "
                           "__atomic_thread_fence(5); int a = __atomic_fetch_add(&g, 2, 4); "
                           "int b = __atomic_compare_exchange_n(&g, &expected, 9, 0, 5, 2); "
                           "return a == 6 && b && __atomic_load_n(&g, 2) == 9; }"])
            ok = ordered.returncode == 0 and ordered.stdout == "result=1\n"
            print(f"  [{'PASS' if ok else 'FAIL'}] Metal runs ordered atomics and device fences")
            if not ok:
                print(f"         out={ordered.stdout[:200]!r} err={ordered.stderr[:300]!r}")
                fails += 1

        strings = run([CF, "--gpu=metal", "--gpu-run", "--gpu-arg=1", "-e",
                       '#include <stdio.h>\nstatic const char *s = "hello"; '
                       'int k(int i) { char local[] = "metal"; puts(s + i); puts(local + i); return s[i]; }'])
        ok = strings.returncode == 0 and strings.stdout == "ello\netal\nresult=101\n"
        print(f"  [{'PASS' if ok else 'FAIL'}] Metal puts reads through literal and local string pointers")
        if not ok:
            print(f"         out={strings.stdout[:200]!r} err={strings.stderr[:200]!r}")
            fails += 1

        math = run([CF, "--gpu=metal", "--gpu-run", "--gpu-arg=1", "-e",
                    '#include <math.h>\nint k(int x) { return (int)(100.0f * sinf(x)) + (int)powf(x + 1, 3); }'])
        ok = math.returncode == 0 and math.stdout == "result=92\n"
        print(f"  [{'PASS' if ok else 'FAIL'}] Metal runs single-precision libm calls")
        if not ok:
            print(f"         out={math.stdout[:200]!r} err={math.stderr[:200]!r}")
            fails += 1

        fp64 = run([CF, "--gpu=metal", "--gpu-run", "--gpu-arg=1", "-e",
                    '#include <math.h>\nstatic volatile double a = 16777217.0, b = 2.0, tiny = 0x1p-1074; '
                    'static volatile double p = 0x1.0000000000001p0, q = 0x1.ffffffffffffep-1; '
                    'int k(int n) { double t = (a + (double)n - 16777216.0) * b; '
                    'return t / b == 2.0 && sqrt(t) == 2.0 && tiny + tiny == 0x1p-1073 '
                    '&& (int)(-t) == -4 && (float)(t * 0.125) == 0.5f && fma(p, q, -1.0) == -0x1p-104; }'])
        ok = fp64.returncode == 0 and fp64.stdout == "result=1\n"
        print(f"  [{'PASS' if ok else 'FAIL'}] Metal preserves double precision and subnormals")
        if not ok:
            print(f"         out={fp64.stdout[:200]!r} err={fp64.stderr[:200]!r}")
            fails += 1
    else:
        print("  [SKIP] Metal toolchain (xcrun) not available")

    # 5b-hip. HIP source shape, offline hiprtc compilation, live launches
    r = run([CF, "--gpu=hip", "-e", SRC])
    heap_emit = run([CF, "--gpu=hip", "--gpu-kernel=prime_sieve",
                     os.path.join(ROOT, "tests", "programs", "12_prime_sieve.c")])
    ok = (r.returncode == 0 and
          "__global__ void cf_k_0" in r.stdout and
          "cf_tid = (uint64_t)blockIdx.x * blockDim.x + threadIdx.x" in r.stdout and
          "#include <stdint.h>" not in r.stdout and
          "typedef unsigned long long uint64_t" in r.stdout and
          heap_emit.returncode == 0 and "atomicAdd" in heap_emit.stdout)
    print(f"  [{'PASS' if ok else 'FAIL'}] HIP: emits structured-C kernels with cf_tid/atomics")
    if not ok:
        print(f"         rc={r.returncode} out={r.stdout[:200]!r} err={r.stderr[:200]!r}")
        fails += 1

    libdir = rocm_libdir()
    if libdir and shutil.which("cc"):
        with tempfile.TemporaryDirectory() as td:
            cexe = os.path.join(td, "hiprtc_compile")
            cc = subprocess.run(["cc", "-O2", os.path.join(SUITE_DIR, "hiprtc_compile.c"),
                                 "-ldl", "-o", cexe], capture_output=True, text=True)
            kernels = [
                (["-e", SRC], "scalar"),
                (["--gpu-kernel=gcd_tail", os.path.join(ROOT, "tests", "programs",
                                                       "05_functions_recursion_tco.c")], "calls"),
                (["--gpu-kernel=dot_i32", os.path.join(ROOT, "tests", "programs",
                                                      "15_simd_autovec.c")], "simd"),
                (["--gpu-kernel=dot_f64", os.path.join(ROOT, "tests", "programs",
                                                      "08_floats_f32_f64_fma.c")], "fp64"),
                (["--gpu-kernel=prime_sieve", os.path.join(ROOT, "tests", "programs",
                                                          "12_prime_sieve.c")], "heap"),
            ]
            env = dict(os.environ)
            env["CF_ROCM_LIB_DIR"] = libdir
            arch = env.get("CF_HIP_ARCH", "gfx900")
            allok = cc.returncode == 0
            detail = cc.stderr[:200]
            for extra, name in kernels:
                path = os.path.join(td, name + ".hip")
                e = run([CF, "--gpu=hip", "-o", path, *extra])
                if e.returncode != 0:
                    allok = False
                    detail = f"{name}: emit {e.stderr[:120]}"
                    break
                got = subprocess.run([cexe, path, arch], capture_output=True, text=True,
                                     env=env, timeout=300)
                if got.returncode != 0 or not got.stdout.startswith("OK code="):
                    allok = False
                    detail = f"{name}: {got.stderr[-300:]}"
                    break
            print(f"  [{'PASS' if allok else 'FAIL'}] emitted HIP compiles with real hiprtc")
            if not allok:
                print(f"         {detail}")
                fails += 1

    if hip_live():
        with tempfile.TemporaryDirectory() as td:
            hip = os.path.join(td, "kernel.hip")
            e = run([CF, "--gpu=hip", "-o", hip, "-e", SRC])
            exe = os.path.join(td, "probe")
            cc = subprocess.run(["cc", "-std=c99", "-I" + os.path.join(ROOT, "include"),
                                 os.path.join(SUITE_DIR, "hip_launch_probe.c"),
                                 "-L" + ROOT, "-lcfabric", "-o", exe],
                                cwd=ROOT, capture_output=True, text=True)
            env = dict(os.environ)
            env["LD_LIBRARY_PATH"] = ROOT
            if e.returncode == 0 and cc.returncode == 0:
                got = subprocess.run([exe, hip], cwd=ROOT, capture_output=True,
                                     text=True, env=env, timeout=300)
                ok = got.returncode == 0 and got.stdout.startswith("0 14 ")
                print(f"  [{'PASS' if ok else 'FAIL'}] live HIP kernel returns 14 (3+4)*2")
                if not ok:
                    print(f"         rc={got.returncode} out={got.stdout[:200]!r} err={got.stderr[:200]!r}")
                    fails += 1
            else:
                print("  [SKIP] HIP launcher probe could not be compiled")
                print(f"         {cc.stderr.strip()[:200]}")

        # Extended parity on real hardware: auto-loop, recursion/SIMD/FP64,
        # device heap, per-thread stack frames, batch and persistent kernels.
        with tempfile.TemporaryDirectory() as td:
            env = dict(os.environ)
            env["LD_LIBRARY_PATH"] = ROOT
            env["CF_GPU_TARGET"] = "hip"

            def build(probe, name, extra=()):
                exe = os.path.join(td, name)
                c = subprocess.run(["cc", "-std=c99", "-I" + os.path.join(ROOT, "include"),
                                    *extra, probe, "-L" + ROOT, "-lcfabric", "-o", exe],
                                   cwd=ROOT, capture_output=True, text=True)
                return exe if c.returncode == 0 else None

            auto = build(os.path.join(SUITE_DIR, "gpu_autoloop_probe.c"), "auto")
            heap = build(os.path.join(SUITE_DIR, "gpu_heap_probe.c"), "heap")
            unified = build(os.path.join(SUITE_DIR, "unified_probe.c"), "unified",
                            ("-D_POSIX_C_SOURCE=200809L",))
            batch = build(os.path.join(ROOT, "bench", "gpu_batch.c"), "batch",
                          ("-D_POSIX_C_SOURCE=200809L",))
            pers = build(os.path.join(ROOT, "bench", "gpu_persistent_probe.c"), "pers")

            def emit(extra, name):
                path = os.path.join(td, name + ".hip")
                r = run([CF, "--gpu=hip", "-o", path, *extra])
                return path if r.returncode == 0 else None

            loop_src = os.path.join(td, "loop.c")
            with open(loop_src, "w") as f:
                f.write("static int a[8]; int k(void){ for(int i=0;i<8;i++) "
                        "a[i]=i*2+3; return a[7]; }\n")
            loop_hip = emit(["--gpu-auto-loop", loop_src], "loop")
            if auto and loop_hip:
                got = subprocess.run([auto, loop_hip], cwd=ROOT, capture_output=True,
                                     text=True, env=env, timeout=300)
                ok = got.returncode == 0 and got.stdout.startswith("0 17 ")
                print(f"  [{'PASS' if ok else 'FAIL'}] HIP auto-loop maps a for loop to threads")
                if not ok:
                    print(f"         out={got.stdout[:160]!r} err={got.stderr[:160]!r}")
                    fails += 1
            else:
                print("  [SKIP] HIP auto-loop probe could not be built")

            if unified:
                cases = [
                    ("05_functions_recursion_tco.c", "gcd_tail", 0, ["48", "18"], "6"),
                    ("14_core_bricks_opt.c", "fib", 0, ["15"], "610"),
                    ("13_c99_unions_goto_fnptr_macros.c", "apply_op", 16, [], "12"),
                    ("15_simd_autovec.c", "dot_i32", 17, [], "69"),
                    ("08_floats_f32_f64_fma.c", "dot_f64", 8, [], "15"),
                    ("26_struct_ternary.c", "use20", 5, [], "5315"),
                ]
                for srcname, kern, sc, extra, expected in cases:
                    real = os.path.join(ROOT, "tests", "programs", srcname)
                    path = emit(["--gpu-kernel=" + kern, real], kern)
                    if not path:
                        print(f"  [FAIL] HIP {kern}: emission failed")
                        fails += 1
                        continue
                    got = subprocess.run([unified, real, path, kern, "gpu", str(sc), *extra],
                                         cwd=ROOT, capture_output=True, text=True,
                                         env=env, timeout=300)
                    ok = got.returncode == 0 and got.stdout.strip() == expected
                    print(f"  [{'PASS' if ok else 'FAIL'}] HIP {kern} -> {expected}")
                    if not ok:
                        print(f"         out={got.stdout[:160]!r} err={got.stderr[:160]!r}")
                        fails += 1
            else:
                print("  [SKIP] HIP unified probe could not be built")

            if heap:
                for kern, arg, expected in (("prime_sieve", "100", "0 25"),
                                            ("checksum_chain", "16", "0 1222")):
                    srcname = ("12_prime_sieve.c" if kern == "prime_sieve"
                               else "25_large_stack_frame.c")
                    real = os.path.join(ROOT, "tests", "programs", srcname)
                    path = emit(["--gpu-kernel=" + kern, real], kern)
                    if not path:
                        continue
                    got = subprocess.run([heap, path, arg], cwd=ROOT, capture_output=True,
                                         text=True, env=env, timeout=300)
                    ok = got.returncode == 0 and got.stdout.startswith(expected + " ")
                    print(f"  [{'PASS' if ok else 'FAIL'}] HIP {kern}({arg}) -> {expected.split()[1]}")
                    if not ok:
                        print(f"         out={got.stdout[:160]!r} err={got.stderr[:160]!r}")
                        fails += 1

            if batch:
                vec = emit(["--gpu-kernel=k",
                            os.path.join(ROOT, "examples", "c", "gpu", "vector_update.c")], "vec")
                if vec:
                    got = subprocess.run([batch, vec], cwd=ROOT, capture_output=True,
                                         text=True, env=env, timeout=300)
                    ok = got.returncode == 0 and "rc=0" in got.stdout
                    print(f"  [{'PASS' if ok else 'FAIL'}] HIP resident buffers and batch launch succeed")
                    if not ok:
                        print(f"         out={got.stdout[:160]!r} err={got.stderr[:160]!r}")
                        fails += 1

            if pers:
                path = emit(["--gpu-persistent-dump", "-e", SRC], "pers")
                if path:
                    got = subprocess.run([pers, path], cwd=ROOT, capture_output=True,
                                         text=True, env=env, timeout=300)
                    ok = got.returncode == 0 and "result=14" in got.stdout
                    print(f"  [{'PASS' if ok else 'FAIL'}] HIP persistent kernel returns 14")
                    if not ok:
                        print(f"         out={got.stdout[:160]!r} err={got.stderr[:160]!r}")
                        fails += 1
    else:
        print("  [SKIP] HIP live launch (no /dev/kfd or ROCm library)")

    # 5c. A supported array loop emits, compiles offline and runs from the CLI
    loop = ("static int a[8];\n"
            "int k(void){ for (int i=0;i<8;i++) a[i]=a[i]*3+1; return a[7]; }\n")
    r = run([CF, "--gpu=metal", "-e", loop, "--gpu-dump=/dev/null"])
    ok = r.returncode == 0 and "MEM_LD" not in r.stderr
    print(f"  [{'PASS' if ok else 'FAIL'}] Metal: array loop with typed loads emits")
    if not ok:
        print(f"         rc={r.returncode} err={r.stderr.strip()[:200]}")
        fails += 1
    if shutil.which("xcrun"):
        with tempfile.TemporaryDirectory() as td:
            src = os.path.join(td, "loop.c")
            with open(src, "w") as f:
                f.write(loop)
            r = run([CF, "--gpu=metal", "--gpu-run", src])
            ok = r.returncode == 0 and "result=1" in r.stdout
            print(f"  [{'PASS' if ok else 'FAIL'}] --gpu-run executes the kernel (a[7] -> 1)")
            if not ok:
                print(f"         rc={r.returncode} out={r.stdout[:200]!r} err={r.stderr[:200]!r}")
                fails += 1

    # 5d. FP correctness: the Mandelbrot PPM must be byte-identical on GPU
    example = os.path.join(ROOT, "examples", "c", "gpu", "mandelbrot.c")
    ppmsrc = os.path.join(ROOT, "examples", "c", "gpu", "gpu_ppm.c")
    if shutil.which("xcrun") and os.path.exists(example) and os.path.exists(ppmsrc):
        with tempfile.TemporaryDirectory() as td:
            cpu_ppm = os.path.join(td, "cpu.ppm")
            gpu_ppm = os.path.join(td, "gpu.ppm")
            msl = os.path.join(td, "m.metal")
            # CPU run writes mandelbrot.ppm in cwd; copy it out of the way.
            cpu_run = run([CF, example], cwd=td)
            produced = os.path.join(td, "mandelbrot.ppm")
            if cpu_run.returncode == 0 and os.path.exists(produced):
                os.replace(produced, cpu_ppm)
            emit = run([CF, "--gpu=metal", example, "-o", msl])
            exe = os.path.join(td, "gpu_ppm")
            cc = subprocess.run(["cc", "-std=c99", "-I" + os.path.join(ROOT, "include"),
                                 ppmsrc, "-L" + ROOT, "-lcfabric", "-o", exe],
                                cwd=ROOT, capture_output=True, text=True)
            if cc.returncode == 0:
                env = dict(os.environ)
                env["DYLD_LIBRARY_PATH"] = ROOT
                got = subprocess.run([exe, msl, "256", "256", gpu_ppm], cwd=ROOT,
                                     capture_output=True, text=True, env=env, timeout=120)
                ok = (emit.returncode == 0 and got.returncode == 0 and
                      os.path.exists(cpu_ppm) and os.path.exists(gpu_ppm) and
                      open(cpu_ppm, "rb").read() == open(gpu_ppm, "rb").read())
                print(f"  [{'PASS' if ok else 'FAIL'}] GPU Mandelbrot PPM is byte-identical to CPU")
                if not ok:
                    print(f"         emit={emit.stderr[:100]!r} gpu={got.stderr[:100]!r}")
                    fails += 1
            else:
                print("  [SKIP] PPM harness could not be compiled")

    # 5e. Resident buffers and batched submission
    batchsrc = os.path.join(ROOT, "bench", "gpu_batch.c")
    if shutil.which("xcrun") and os.path.exists(batchsrc):
        with tempfile.TemporaryDirectory() as td:
            msl = os.path.join(td, "k.metal")
            e = run([CF, "--gpu=metal", os.path.join(ROOT, "examples", "c", "gpu", "vector_update.c"),
                     "-o", msl])
            exe = os.path.join(td, "batch")
            cc = subprocess.run(["cc", "-std=c99", "-I" + os.path.join(ROOT, "include"),
                                 batchsrc, "-L" + ROOT, "-lcfabric", "-o", exe],
                                cwd=ROOT, capture_output=True, text=True)
            if e.returncode == 0 and cc.returncode == 0:
                env = dict(os.environ)
                env["DYLD_LIBRARY_PATH"] = ROOT
                got = subprocess.run([exe, msl], cwd=ROOT, capture_output=True,
                                     text=True, env=env, timeout=300)
                ok = got.returncode == 0 and "rc=0" in got.stdout
                print(f"  [{'PASS' if ok else 'FAIL'}] resident buffers and batch launch succeed")
                if not ok:
                    print(f"         out={got.stdout[:200]!r} err={got.stderr[:200]!r}")
                    fails += 1

                batch_print = ('#include <stdio.h>\n#include <stdlib.h>\n'
                               'int k(int a) { if (a == 5 && __cf_tid() == 0) printf("batch message\\n"); '
                               'return a; }')
                e = run([CF, "--gpu=metal", "-o", msl, "-e", batch_print])
                if e.returncode == 0:
                    got = subprocess.run([exe, msl], cwd=ROOT, capture_output=True,
                                         text=True, env=env, timeout=300)
                else:
                    got = e
                # The harness launches argument 5 once individually and once in the batch.
                ok = got.returncode == 0 and got.stdout.splitlines().count("batch message") == 2
                print(f"  [{'PASS' if ok else 'FAIL'}] literal printf works in batched Metal kernels")
                if not ok:
                    print(f"         out={got.stdout[:200]!r} err={got.stderr[:200]!r}")
                    fails += 1
            else:
                print("  [SKIP] batch harness could not be compiled")

    # 5g. Automatic counted-loop -> per-thread mapping
    if shutil.which("xcrun"):
        with tempfile.TemporaryDirectory() as td:
            plain = os.path.join(td, "loop.c")
            msl = os.path.join(td, "loop.metal")
            with open(plain, "w") as f:
                f.write("static int a[8];\n"
                        "int k(void){ for (int i = 0; i < 8; i++) a[i] = i * 2 + 3; "
                        "return a[7]; }\n")
            e = run([CF, "--gpu=metal", "--gpu-auto-loop", plain, "-o", msl])
            cc = subprocess.run(["cc", "-std=c99", "-I" + os.path.join(ROOT, "include"),
                                 os.path.join(SUITE_DIR, "gpu_autoloop_probe.c"),
                                 "-L" + ROOT, "-lcfabric", "-o", os.path.join(td, "probe")],
                                cwd=ROOT, capture_output=True, text=True)
            if e.returncode == 0 and cc.returncode == 0:
                env = dict(os.environ); env["DYLD_LIBRARY_PATH"] = ROOT
                got = subprocess.run([os.path.join(td, "probe"), msl], cwd=ROOT,
                                     capture_output=True, text=True, env=env, timeout=120)
                ok = got.returncode == 0 and got.stdout.startswith("0 17 ")
                print(f"  [{'PASS' if ok else 'FAIL'}] --gpu-auto-loop maps a plain for loop to threads")
                if not ok:
                    print(f"         rc={got.returncode} out={got.stdout[:200]!r} err={got.stderr[:200]!r}")
                    fails += 1
            else:
                print("  [SKIP] auto-loop probe could not be compiled")

    # 5h. Extended auto-loop patterns: <= bounds and strided increments
    if shutil.which("xcrun"):
        patterns = [("i = 0; i <= 7; i++", "a[i] = i + 1", 7, 8),
                    ("i = 0; i < 8; i += 2", "a[i] = i * 2", 6, 12)]
        with tempfile.TemporaryDirectory() as td:
            probe = os.path.join(SUITE_DIR, "gpu_autoloop_index.c")
            exe = os.path.join(td, "idx")
            cc = subprocess.run(["cc", "-std=c99", "-I" + os.path.join(ROOT, "include"),
                                 probe, "-L" + ROOT, "-lcfabric", "-o", exe],
                                cwd=ROOT, capture_output=True, text=True)
            for cond, body, idx, expect in patterns:
                src = os.path.join(td, "p.c")
                msl = os.path.join(td, "p.metal")
                with open(src, "w") as f:
                    f.write("static int a[8];\nint k(void){ for (int %s) %s; return a[7]; }\n"
                            % (cond, body))
                e = run([CF, "--gpu=metal", "--gpu-auto-loop", src, "-o", msl])
                if e.returncode or cc.returncode: continue
                env = dict(os.environ); env["DYLD_LIBRARY_PATH"] = ROOT
                got = subprocess.run([exe, msl, "8", str(idx)], cwd=ROOT,
                                     capture_output=True, text=True, env=env, timeout=120)
                ok = got.returncode == 0 and ("value=%d" % expect) in got.stdout
                print(f"  [{'PASS' if ok else 'FAIL'}] auto-loop pattern '{cond}' -> {expect}")
                if not ok:
                    print(f"         out={got.stdout[:200]!r} err={got.stderr[:200]!r}")
                    fails += 1

    # 5i. Nested counted loops flatten into one thread index
    if shutil.which("xcrun"):
        with tempfile.TemporaryDirectory() as td:
            src = os.path.join(td, "nested.c")
            msl = os.path.join(td, "nested.metal")
            with open(src, "w") as f:
                f.write("#define W 8\n#define H 4\nstatic int img[32];\n"
                        "int k(void){ for (int y=0;y<H;y++){ for (int x=0;x<W;x++)"
                        "{ img[y*W+x]=y*W+x; } } return img[31]; }\n")
            e = run([CF, "--gpu=metal", "--gpu-auto-loop", src, "-o", msl])
            probe = os.path.join(SUITE_DIR, "gpu_autoloop_2d.c")
            exe = os.path.join(td, "probe2d")
            cc = subprocess.run(["cc", "-std=c99", "-I" + os.path.join(ROOT, "include"),
                                 probe, "-L" + ROOT, "-lcfabric", "-o", exe],
                                cwd=ROOT, capture_output=True, text=True)
            if e.returncode == 0 and cc.returncode == 0:
                env = dict(os.environ); env["DYLD_LIBRARY_PATH"] = ROOT
                got = subprocess.run([exe, msl], cwd=ROOT, capture_output=True,
                                     text=True, env=env, timeout=120)
                ok = got.returncode == 0 and "value=31" in got.stdout
                print(f"  [{'PASS' if ok else 'FAIL'}] nested loops flatten to GPU threads")
                if not ok:
                    print(f"         out={got.stdout[:200]!r} err={got.stderr[:200]!r}")
                    fails += 1
            else:
                print("  [SKIP] 2D auto-loop probe could not be compiled")

    # 5j. Kernel filter: emit one kernel from a source with a host main()
    if shutil.which("xcrun"):
        with tempfile.TemporaryDirectory() as td:
            src = os.path.join(td, "withmain.c")
            msl = os.path.join(td, "k.metal")
            with open(src, "w") as f:
                f.write("#include <stdio.h>\nstatic int a[8];\n"
                        "int k(void){ for(int i=0;i<8;i++) a[i]=i*2+3; return a[7]; }\n"
                        "int main(void){ printf(\"%d\\n\", k()); return 0; }\n")
            e = run([CF, "--gpu=metal", "--gpu-auto-loop", "--gpu-kernel=k",
                     src, "-o", msl])
            exe = os.path.join(td, "probe")
            cc = subprocess.run(["cc", "-std=c99", "-I" + os.path.join(ROOT, "include"),
                                 os.path.join(SUITE_DIR, "gpu_autoloop_probe.c"),
                                 "-L" + ROOT, "-lcfabric", "-o", exe],
                                cwd=ROOT, capture_output=True, text=True)
            if e.returncode == 0 and cc.returncode == 0:
                env = dict(os.environ); env["DYLD_LIBRARY_PATH"] = ROOT
                got = subprocess.run([exe, msl], cwd=ROOT, capture_output=True,
                                     text=True, env=env, timeout=120)
                ok = got.returncode == 0 and got.stdout.startswith("0 17 ")
                print(f"  [{'PASS' if ok else 'FAIL'}] --gpu-kernel selects one kernel from a host program")
                if not ok:
                    print(f"         out={got.stdout[:200]!r} err={got.stderr[:200]!r}")
                    fails += 1
            else:
                print("  [SKIP] kernel-filter probe could not be compiled")

    # 5k. A real tests/programs kernel function runs on the device
    real = os.path.join(ROOT, "tests", "programs", "03_dsp_fusion.c")
    probe = os.path.join(SUITE_DIR, "gpu_multiarg_probe.c")
    if shutil.which("xcrun") and os.path.exists(real) and os.path.exists(probe):
        with tempfile.TemporaryDirectory() as td:
            msl = os.path.join(td, "poly.metal")
            e = run([CF, "--gpu=metal", "--gpu-kernel=poly_mac", real, "-o", msl])
            exe = os.path.join(td, "probe")
            cc = subprocess.run(["cc", "-std=c99", "-I" + os.path.join(ROOT, "include"),
                                 probe, "-L" + ROOT, "-lcfabric", "-o", exe],
                                cwd=ROOT, capture_output=True, text=True)
            if e.returncode == 0 and cc.returncode == 0:
                env = dict(os.environ); env["DYLD_LIBRARY_PATH"] = ROOT
                got = subprocess.run([exe, msl], cwd=ROOT, capture_output=True,
                                     text=True, env=env, timeout=120)
                ok = got.returncode == 0 and got.stdout.startswith("0 52 ")
                print(f"  [{'PASS' if ok else 'FAIL'}] real poly_mac kernel returns 52 on GPU")
                if not ok:
                    print(f"         out={got.stdout[:200]!r} err={got.stderr[:200]!r}")
                    fails += 1
            else:
                print("  [SKIP] multi-arg probe could not be compiled")

    # 5l. A filtered kernel that is not core 0 still launches as cf_k_0
    real = os.path.join(ROOT, "tests", "programs", "02_mux_and_ternary.c")
    probe = os.path.join(SUITE_DIR, "gpu_generic_probe.c")
    if shutil.which("xcrun") and os.path.exists(real) and os.path.exists(probe):
        with tempfile.TemporaryDirectory() as td:
            msl = os.path.join(td, "c.metal")
            e = run([CF, "--gpu=metal", "--gpu-kernel=classify", real, "-o", msl])
            exe = os.path.join(td, "probe")
            cc = subprocess.run(["cc", "-std=c99", "-I" + os.path.join(ROOT, "include"),
                                 probe, "-L" + ROOT, "-lcfabric", "-o", exe],
                                cwd=ROOT, capture_output=True, text=True)
            if e.returncode == 0 and cc.returncode == 0:
                env = dict(os.environ); env["DYLD_LIBRARY_PATH"] = ROOT
                got = subprocess.run([exe, msl, "2"], cwd=ROOT, capture_output=True,
                                     text=True, env=env, timeout=120)
                ok = got.returncode == 0 and got.stdout.startswith("0 25 ")
                print(f"  [{'PASS' if ok else 'FAIL'}] filtered non-zero core launches correctly")
                if not ok:
                    print(f"         out={got.stdout[:200]!r} err={got.stderr[:200]!r}")
                    fails += 1
            else:
                print("  [SKIP] generic probe could not be compiled")

    # 5m. Device malloc/free via a static heap in the globals buffer
    real = os.path.join(ROOT, "tests", "programs", "12_prime_sieve.c")
    probe = os.path.join(SUITE_DIR, "gpu_heap_probe.c")
    if shutil.which("xcrun") and os.path.exists(real) and os.path.exists(probe):
        with tempfile.TemporaryDirectory() as td:
            msl = os.path.join(td, "ps.metal")
            e = run([CF, "--gpu=metal", "--gpu-kernel=prime_sieve", real, "-o", msl])
            exe = os.path.join(td, "probe")
            cc = subprocess.run(["cc", "-std=c99", "-I" + os.path.join(ROOT, "include"),
                                 probe, "-L" + ROOT, "-lcfabric", "-o", exe],
                                cwd=ROOT, capture_output=True, text=True)
            if e.returncode == 0 and cc.returncode == 0:
                env = dict(os.environ); env["DYLD_LIBRARY_PATH"] = ROOT
                got = subprocess.run([exe, msl, "100"], cwd=ROOT, capture_output=True,
                                     text=True, env=env, timeout=120)
                ok = got.returncode == 0 and got.stdout.startswith("0 25 ")
                print(f"  [{'PASS' if ok else 'FAIL'}] device malloc: prime_sieve(100) -> 25")
                if not ok:
                    print(f"         out={got.stdout[:200]!r} err={got.stderr[:200]!r}")
                    fails += 1
            else:
                print("  [SKIP] device-heap probe could not be compiled")

    # 5n. Per-thread private stack frames in the device globals buffer
    real = os.path.join(ROOT, "tests", "programs", "25_large_stack_frame.c")
    probe = os.path.join(SUITE_DIR, "gpu_heap_probe.c")
    if shutil.which("xcrun") and os.path.exists(real) and os.path.exists(probe):
        with tempfile.TemporaryDirectory() as td:
            msl = os.path.join(td, "cs.metal")
            e = run([CF, "--gpu=metal", "--gpu-kernel=checksum_chain", real, "-o", msl])
            exe = os.path.join(td, "probe")
            cc = subprocess.run(["cc", "-std=c99", "-I" + os.path.join(ROOT, "include"),
                                 probe, "-L" + ROOT, "-lcfabric", "-o", exe],
                                cwd=ROOT, capture_output=True, text=True)
            if e.returncode == 0 and cc.returncode == 0:
                env = dict(os.environ); env["DYLD_LIBRARY_PATH"] = ROOT
                got = subprocess.run([exe, msl, "16"], cwd=ROOT, capture_output=True,
                                     text=True, env=env, timeout=120)
                ok = got.returncode == 0 and got.stdout.startswith("0 1222 ")
                print(f"  [{'PASS' if ok else 'FAIL'}] per-thread stack frame: checksum_chain(16) -> 1222")
                if not ok:
                    print(f"         out={got.stdout[:200]!r} err={got.stderr[:200]!r}")
                    fails += 1
            else:
                print("  [SKIP] stack-frame probe could not be compiled")

    # 5o. Scalar FP64 lowered to FP32 for Metal
    real = os.path.join(ROOT, "tests", "programs", "03_dsp_fusion.c")
    probe = os.path.join(SUITE_DIR, "gpu_generic_probe.c")
    if shutil.which("xcrun") and os.path.exists(real) and os.path.exists(probe):
        with tempfile.TemporaryDirectory() as td:
            msl = os.path.join(td, "fp.metal")
            e = run([CF, "--gpu=metal", "--gpu-kernel=fp_mac", real, "-o", msl])
            exe = os.path.join(td, "probe")
            cc = subprocess.run(["cc", "-std=c99", "-I" + os.path.join(ROOT, "include"),
                                 probe, "-L" + ROOT, "-lcfabric", "-o", exe],
                                cwd=ROOT, capture_output=True, text=True)
            if e.returncode == 0 and cc.returncode == 0:
                env = dict(os.environ); env["DYLD_LIBRARY_PATH"] = ROOT
                got = subprocess.run([exe, msl, "2", "3", "4", "5"], cwd=ROOT,
                                     capture_output=True, text=True, env=env, timeout=120)
                ok = got.returncode == 0 and got.stdout.startswith("0 22 ")
                print(f"  [{'PASS' if ok else 'FAIL'}] software FP64: fp_mac -> 22")
                if not ok:
                    print(f"         out={got.stdout[:200]!r} err={got.stderr[:200]!r}")
                    fails += 1
            else:
                print("  [SKIP] FP probe could not be compiled")

    # 5p. Unified CPU/GPU scenarios: recursion, indirect calls, SIMD, FP64 memory
    up = os.path.join(SUITE_DIR, "unified_probe.c")
    cases = [
        ("05_functions_recursion_tco.c", "gcd_tail", 0, ["48", "18"], "6"),
        ("14_core_bricks_opt.c", "fib", 0, ["15"], "610"),
        ("13_c99_unions_goto_fnptr_macros.c", "apply_op", 16, [], "12"),
        ("15_simd_autovec.c", "dot_i32", 17, [], "69"),
        ("08_floats_f32_f64_fma.c", "dot_f64", 8, [], "15"),
        ("26_struct_ternary.c", "use20", 5, [], "5315"),
    ]
    if shutil.which("xcrun") and os.path.exists(up):
        exe = os.path.join(tempfile.gettempdir(), "cf_unified_probe")
        cc = subprocess.run(["cc", "-std=c99", "-I" + os.path.join(ROOT, "include"),
                             up, "-L" + ROOT, "-lcfabric", "-o", exe],
                            cwd=ROOT, capture_output=True, text=True)
        if cc.returncode == 0:
            env = dict(os.environ); env["DYLD_LIBRARY_PATH"] = ROOT
            for src, kern, sc, extra, expected in cases:
                real = os.path.join(ROOT, "tests", "programs", src)
                with tempfile.TemporaryDirectory() as td:
                    msl = os.path.join(td, "k.metal")
                    e = run([CF, "--gpu=metal", "--gpu-kernel=" + kern, real, "-o", msl])
                    if e.returncode != 0:
                        print(f"  [FAIL] {kern}: MSL emission failed")
                        fails += 1
                        continue
                    got = subprocess.run([exe, real, msl, kern, "gpu", str(sc)] + extra,
                                         cwd=ROOT, capture_output=True, text=True,
                                         env=env, timeout=120)
                    ok = got.returncode == 0 and got.stdout.strip() == expected
                    print(f"  [{'PASS' if ok else 'FAIL'}] {kern} -> {expected}")
                    if not ok:
                        print(f"         out={got.stdout[:200]!r} err={got.stderr[:200]!r}")
                        fails += 1
        else:
            print("  [SKIP] unified probe could not be compiled")

    # 6. Launcher fails cleanly without vendor drivers
    fixture = os.path.join(SUITE_DIR, "gpu_launch_probe.c")
    if os.path.exists(fixture):
        lib = "libcfabric.dylib" if sys.platform == "darwin" else "libcfabric.so"
        with tempfile.TemporaryDirectory() as td:
            exe = os.path.join(td, "probe")
            cc = subprocess.run(["cc", "-std=c99", "-I" + os.path.join(ROOT, "include"),
                                 fixture, "-L" + ROOT, "-l" + (lib.split(".")[0][3:]),
                                 "-o", exe], cwd=ROOT, capture_output=True, text=True)
            if cc.returncode == 0:
                env = dict(os.environ)
                env["DYLD_LIBRARY_PATH"] = ROOT
                env["LD_LIBRARY_PATH"] = ROOT
                r = subprocess.run([exe], cwd=ROOT, capture_output=True, text=True,
                                   env=env, timeout=60)
                ok = r.returncode == 0 and "cf_gpu_launch rc=-1" in r.stdout
                print(f"  [{'PASS' if ok else 'FAIL'}] missing driver yields rc=-1 with a diagnostic")
                if not ok:
                    print(f"         rc={r.returncode} out={r.stdout[:200]!r} err={r.stderr[:200]!r}")
                    fails += 1
            else:
                print("  [SKIP] launcher probe could not be compiled")

    # 7. Chapel projection kernels run, verify and time on Metal
    if sys.platform == "darwin" and platform.machine() in ("arm64", "aarch64") and shutil.which("xcrun"):
        script = os.path.join(ROOT, "bench", "chapel_metal.py")
        r = subprocess.run([sys.executable, script, "--quick", "--reps", "3"],
                           cwd=ROOT, capture_output=True, text=True, timeout=600)
        rows = [line for line in r.stdout.splitlines() if line.strip().endswith(" ok")]
        ok = r.returncode == 0 and len(rows) >= 8
        print(f"  [{'PASS' if ok else 'FAIL'}] Chapel projection kernels verify on Metal ({len(rows)} configs)")
        if not ok:
            print(f"         rc={r.returncode} out={r.stdout[-300:]!r} err={r.stderr[-300:]!r}")
            fails += 1
    else:
        print("  [SKIP] Chapel Metal benchmark (needs Apple Silicon and xcrun)")

    if fails:
        print(f"\n{fails} GPU target test(s) FAILED")
        return 1
    print("  all GPU target tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
