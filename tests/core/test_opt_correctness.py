#!/usr/bin/env python3
"""
Milestone 7: Compiler Optimization & Correctness A/B Regression Suite.
Compiles and runs representative kernels at both -O0 and -O2, verifying
identical observable behavior (stdout + exit code) across the optimization passes,
and measures -O0 vs -O2 runtime performance on a compute-heavy workload.
"""
import os
import subprocess
import sys
import tempfile
import time

CFABRIC = os.path.abspath("./cfabric")

TESTS = {
    "invariant_mask_and_extension": r"""
#include <stdio.h>
long filter(long *a, long len, long flags) {
    long total = 0;
    for (long i = 0; i < len; i++)
        total += (a[i] ^ (flags & 7)) + (signed char)flags + (unsigned short)i;
    return total;
}
int main(void) {
    long a[] = {7, 42, 4, 3, 5, 6, 8};
    printf("%ld %ld %ld\n", filter(a, 0, 0), filter(a, 7, -2), filter(a, 5, 253));
    return 0;
}
""",
    "known_bits": r"""
#include <stdio.h>
int probe(unsigned long x) {
    unsigned long y = 5 | x;
    if (y == 0) return 99;
    if (!(y & 4)) return 98;
    return (y != 0) + (y & 5) + (y & 3) + (y == 5) + (y > 5);
}
int main(void) {
    printf("%d %d %d\n", probe(0), probe(2), probe(~0UL));
    return 0;
}
""",
    "inlined_immediates": r"""
#include <stdio.h>
static unsigned long long pack(unsigned long long x) { return ((x + 5) << 3) | 3; }
static long long unpack(long long x) { return (x >> 3) - 5; }
static unsigned long long high(unsigned long long x) { return (x >> 40) & 255; }
int main(void) {
    printf("%llu %lld %llu\n", pack(37), unpack(-13), high(0x8123456789abcdefULL));
    return 0;
}
""",
    "1_constant_folding": r"""
#include <stdio.h>
int main(void) {
    int a = (10 + 20) * 3 - 40 / 5;
    unsigned int u = 0xFFFFFFFFu >> 4;
    int s = (-16) >> 2;
    printf("%d %u %d\n", a, u, s);
    return 0;
}
""",
    "2_cse": r"""
#include <stdio.h>
int compute(int x, int y) {
    int a = (x * 3 + y) * (x * 3 + y);
    int b = (x * 3 + y) + a;
    return a + b;
}
int main(void) {
    printf("%d\n", compute(7, 11));
    return 0;
}
""",
    "3_dce": r"""
#include <stdio.h>
int main(void) {
    int x = 42;
    int dead1 = x * 99 + 123;
    int dead2 = dead1 ^ 0x5555;
    if (0) {
        printf("UNREACHABLE %d\n", dead2);
    }
    printf("ALIVE %d\n", x + 8);
    return 0;
}
""",
    "4_licm": r"""
#include <stdio.h>
int main(void) {
    int a = 7, b = 13, sum = 0;
    for (int i = 0; i < 100; i++) {
        int inv = (a * b) + (a ^ b);
        sum += inv + i;
    }
    printf("%d\n", sum);
    return 0;
}
""",
    "5_load_store_forwarding": r"""
#include <stdio.h>
int main(void) {
    int x = 10;
    int y = 20;
    x = x + y;
    y = x * 2;
    printf("%d %d\n", x, y);
    return 0;
}
""",
    "6_alias_analysis": r"""
#include <stdio.h>
int g_val = 5;
int alias_test(int *p, int *q) {
    *p = 10;
    *q = 20;
    return *p + *q;
}
int main(void) {
    int a = 1, b = 2;
    int r1 = alias_test(&a, &b);
    int r2 = alias_test(&a, &a);
    printf("%d %d %d\n", r1, r2, g_val);
    return 0;
}
""",
    "7_function_inlining": r"""
#include <stdio.h>
static int sq(int x) { return x * x; }
static int add3(int a, int b, int c) { return sq(a) + sq(b) + c; }
int main(void) {
    printf("%d\n", add3(3, 4, 5));
    return 0;
}
""",
    "8_tail_recursion": r"""
#include <stdio.h>
int sum_tail(int n, int acc) {
    if (n <= 0) return acc;
    return sum_tail(n - 1, acc + n);
}
int main(void) {
    printf("%d\n", sum_tail(100, 0));
    return 0;
}
""",
    "9_10_regalloc_and_spills": r"""
#include <stdio.h>
int many_live(int x) {
    int v0=x+1, v1=x+2, v2=x+3, v3=x+4, v4=x+5, v5=x+6, v6=x+7, v7=x+8;
    int v8=x+9, v9=x+10, v10=x+11, v11=x+12, v12=x+13, v13=x+14, v14=x+15, v15=x+16;
    printf("mid=%d\n", v0 + v15);
    return v0+v1+v2+v3+v4+v5+v6+v7+v8+v9+v10+v11+v12+v13+v14+v15;
}
int main(void) {
    printf("sum=%d\n", many_live(10));
    return 0;
}
""",
    "11_instruction_selection_dsp": r"""
#include <stdio.h>
int main(void) {
    int acc = 0;
    for (int i = 1; i <= 10; i++) {
        acc = acc + i * 3;
    }
    int msub = 100 - 7 * 9;
    printf("%d %d\n", acc, msub);
    return 0;
}
""",
    "12_recursive_inline": r"""
#include <stdio.h>
static double walk(double depth, double value) {
    if (depth <= 0) return value * value;
    return walk(depth - 1, value + 1) + walk(depth - 1, value - 1);
}
int main(void) {
    printf("%.0f %.0f %.0f\n", walk(0,3), walk(1,2), walk(8,1));
    return 0;
}
""",
    "13_fp_guard_and_licm": r"""
#include <stdio.h>
static long kernel(double x, long a, long b, long mask) {
    long sum = 0;
    for (long i = 0; i < 1000; i++) {
        if (x < 2.0 && x >= 0.0) sum += (a ^ b) * (i & mask);
    }
    return sum;
}
int main(void) {
    volatile double zero = 0.0;
    printf("%ld %ld %ld\n", kernel(zero/zero, 3, 5, 7),
           kernel(1.0, 3, 5, 7), kernel(-1.0, 3, 5, 7));
    return 0;
}
""",
    "14_f64_pairs": r"""
#include <stdio.h>
void scale(double *a, double k) {
    a[0] *= k; a[1] *= k;
    a[2] = k - a[2]; a[3] = k - a[3];
}
void shared(double *a, double *b) {
    a[0] += 1; b[1] = a[0] + b[1];
}
int main(void) {
    double a[4] = {1,2,3,4};
    scale(a, 2);
    shared(a,a);
    printf("%.0f %.0f %.0f %.0f\n", a[0], a[1], a[2], a[3]);
    return 0;
}
""",
    "15_double_counter_sum": r"""
#include <stdio.h>
static void sum(int i, int stop, double seed) {
    for (; i < stop; ++i) seed += i;
    printf("%d %.17g\n", i, seed);
}
int main(void) {
    sum(2, 9, 3); sum(8, 2, 1); sum(-7, 4, 0); sum(0, 10, 0.1);
    sum(0, 10, 9007199254740992.0); sum(134217726, 134217729, 0);
    return 0;
}
""",
}

BENCHMARK_CODE = r"""
#include <stdio.h>
int main(void) {
    int sum = 0;
    int a = 13, b = 29;
    for (int outer = 0; outer < 200; outer++) {
        for (int i = 0; i < 50000; i++) {
            int inv = (a * b) + (a ^ b);
            sum += (i & 255) + inv;
        }
    }
    printf("%d\n", sum);
    return 0;
}
"""

def compile_and_run(src_path, bin_path, opt_flag):
    res = subprocess.run(
        [CFABRIC, "--exe", opt_flag, src_path, "-o", bin_path],
        capture_output=True, text=True, timeout=30
    )
    if res.returncode != 0:
        raise RuntimeError(f"Compile failed ({opt_flag}):\n{res.stderr}")
    t0 = time.perf_counter()
    run = subprocess.run([bin_path], capture_output=True, text=True, timeout=30)
    dt = time.perf_counter() - t0
    return run.returncode, run.stdout, dt

def main():
    with tempfile.TemporaryDirectory() as tmp:
        for name, code in TESTS.items():
            src = os.path.join(tmp, f"{name}.c")
            b0 = os.path.join(tmp, f"{name}_O0")
            b2 = os.path.join(tmp, f"{name}_O2")
            with open(src, "w") as f:
                f.write(code)
            rc0, out0, _ = compile_and_run(src, b0, "-O0")
            rc2, out2, _ = compile_and_run(src, b2, "-O2")
            if rc0 != rc2 or out0 != out2:
                print(f"[FAIL] {name}: -O0 ({rc0}, {out0!r}) != -O2 ({rc2}, {out2!r})")
                sys.exit(1)
            print(f"[PASS] {name}: -O0 == -O2 ({out2.strip()})")

        # Earlier rewrites fill the 16-bit node arena. The last function
        # still has room in its own dead slots for a preheader.
        src = os.path.join(tmp, "licm_pressure.c")
        with open(src, "w") as f:
            for i in range(450):
                f.write(f"""
__attribute__((noinline)) int filter{i}(int *a, int m, int n) {{
    int unused1 = n + 1, unused2 = m + 1;
    int sum = 0;
    for (int j = 0; j < n; j++) sum += a[j] ^ (m & 255);
    return sum;
}}
""")
            f.write("int main(void) { int a[] = {1,2,3,4}; return filter449(a,2,4) != 10; }\n")
        report = subprocess.run([CFABRIC, "--arch=arm64", "--netlist", "--emit-only", src],
                                capture_output=True, text=True, timeout=30, check=True).stderr
        body = report.split("IP Core: filter449 ", 1)[1].split("=== IP Core:", 1)[0]
        assert body.index("AND_IMM") < body.index("LABEL"), "mask remained inside loop"
        rc, _, _ = compile_and_run(src, os.path.join(tmp, "pressure"), "-g")
        assert rc == 0, "incorrect result after in-place loop optimization"
        print("[PASS] LICM under node pressure")

        # Performance comparison on representative loop/LICM/DSP workload
        bsrc = os.path.join(tmp, "bench.c")
        bb0 = os.path.join(tmp, "bench_O0")
        bb2 = os.path.join(tmp, "bench_O2")
        with open(bsrc, "w") as f:
            f.write(BENCHMARK_CODE)
        rc0, out0, t0 = compile_and_run(bsrc, bb0, "-O0")
        rc2, out2, t2 = compile_and_run(bsrc, bb2, "-O2")
        assert rc0 == rc2 and out0 == out2, "Benchmark -O0 vs -O2 mismatch!"
        speedup = t0 / t2 if t2 > 0 else 0.0
        print(f"[BENCH] -O0: {t0*1000:.1f} ms | -O2: {t2*1000:.1f} ms | speedup: {speedup:.2f}x | out={out2.strip()}")
    print("PASS: all Milestone 7 optimization & correctness A/B tests passed")

if __name__ == "__main__":
    main()
