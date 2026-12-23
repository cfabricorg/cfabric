#!/usr/bin/env python3
"""Differential tests for C99 _Complex support in CFabric.

Every program is compiled twice: by CFabric and by the host C compiler, and
both outputs (stdout and exit code) must agree.  Complex values are printed
through their real and imaginary parts, which keeps the comparison independent
of how a compiler happens to pass a complex argument to printf.
"""
import os
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CF = os.path.join(ROOT, "cfabric")
CC = os.environ.get("CC", "cc")

PROGRAMS = [
    ("sizeof/alignof",
     """#include <stdio.h>
int main(void) {
    printf("%d %d %d %d %d %d\\n", (int)sizeof(float _Complex), (int)_Alignof(float _Complex),
           (int)sizeof(double _Complex), (int)_Alignof(double _Complex),
           (int)sizeof(long double _Complex), (int)_Alignof(long double _Complex));
    return 0;
}"""),
    ("literals and I",
     """#include <stdio.h>
#include <complex.h>
int main(void) {
    double _Complex a = 1.0 + 2.0i, b = 3.0i, c = 4.0fi;
    printf("%g %g %g %g %g %g\\n", __real__ a, __imag__ a, __real__ b, __imag__ b,
           (double)__real__ c, (double)__imag__ c);
    return 0;
}"""),
    ("arithmetic",
     """#include <stdio.h>
int main(void) {
    double _Complex a = 1.5 + 2.5i, b = 3.5 - 4.5i;
    double _Complex p = a + b, m = a - b, q = a * b, d = a / b;
    printf("%g %g %g %g %g %g %g %g\\n", __real__ p, __imag__ p, __real__ m, __imag__ m,
           __real__ q, __imag__ q, __real__ d, __imag__ d);
    return 0;
}"""),
    ("unary and comparisons",
     """#include <stdio.h>
int main(void) {
    double _Complex z = 1.5 + 2.5i;
    printf("%g %g %g %g %d %d %d %d\\n", __real__ -z, __imag__ -z,
           __real__ ~z, __imag__ ~z, z == z, z != z, !z, !!z);
    return 0;
}"""),
    ("mixed real and integer operands",
     """#include <stdio.h>
int main(void) {
    double _Complex z = 1.0 + 2.0i;
    z = z + 1; z = 2 * z; z = z - 0.5; z = z / 2;
    printf("%g %g\\n", __real__ z, __imag__ z);
    return 0;
}"""),
    ("float/double conversions",
     """#include <stdio.h>
int main(void) {
    float _Complex f = 1.25f - 2.5fi;
    double _Complex d = f;
    float _Complex back = (float _Complex)d;
    long double _Complex l = d;
    printf("%g %g %g %g %g %g\\n", __real__ d, __imag__ d, (double)__real__ back,
           (double)__imag__ back, (double)__real__ l, (double)__imag__ l);
    return 0;
}"""),
    ("real and integer conversions",
     """#include <stdio.h>
int main(void) {
    double _Complex z = 3.75 - 2.25i;
    printf("%g %g %d %d %d\\n", (double)z, (double)(double _Complex)7,
           (int)z, (_Bool)z, (_Bool)(double _Complex)0);
    return 0;
}"""),
    ("compound assignment",
     """#include <stdio.h>
int main(void) {
    double _Complex z = 1.0 + 2.0i;
    z += 3.0; z -= 0.5; z *= 2.0 - 1.0i; z /= 1.0 + 1.0i;
    printf("%g %g\\n", __real__ z, __imag__ z);
    return 0;
}"""),
    ("real/imag lvalues",
     """#include <stdio.h>
int main(void) {
    double _Complex z = 0;
    __real__ z = 1.5;
    __imag__ z = -2.5;
    __real__ z += 1.0;
    printf("%g %g\\n", __real__ z, __imag__ z);
    return 0;
}"""),
    ("arrays, pointers and structs",
     """#include <stdio.h>
struct S { int k; double _Complex z; float _Complex f[2]; };
int main(void) {
    double _Complex a[3] = {1.0, 2.0i, 3.0 + 4.0i};
    double _Complex sum = 0;
    for (int i = 0; i < 3; i++) sum += a[i];
    struct S s;
    s.z = 2.0 + 3.0i;
    s.f[1] = 4.0f + 5.0fi;
    s.z += s.f[1];
    double _Complex *p = &a[1];
    printf("%g %g %g %g %g %g\\n", __real__ sum, __imag__ sum, __real__ s.z, __imag__ s.z,
           __real__ *p, __imag__ *p);
    return 0;
}"""),
    ("static and global initializers",
     """#include <stdio.h>
static double _Complex g = 1.5 + 2.5i;
static float _Complex gf = 1.5f + 2.5fi;
static double _Complex arr[2] = {1.0 + 2.0i, 3.0 - 4.0i};
int main(void) {
    static double _Complex s = -1.0 + 0.5i;
    printf("%g %g %g %g %g %g %g %g\\n", __real__ g, __imag__ g,
           (double)__real__ gf, (double)__imag__ gf, __real__ arr[1], __imag__ arr[1],
           __real__ s, __imag__ s);
    return 0;
}"""),
    ("ternary and _Generic",
     """#include <stdio.h>
static double _Complex id(double _Complex z) { return z; }
int main(void) {
    double _Complex t = (1 ? 1.0 + 2.0i : 3.0f + 4.0fi);
    double _Complex u = (0 ? id(5.0 + 6.0i) : id(7.0 + 8.0i));
    int g = _Generic(t, double _Complex: 1, float _Complex: 2, default: 3);
    int g2 = _Generic(1.0f + 1.0fi, double _Complex: 1, float _Complex: 2, default: 3);
    printf("%g %g %g %g %d %d\\n", __real__ t, __imag__ t, __real__ u, __imag__ u, g, g2);
    return 0;
}"""),
    ("functions taking and returning complex",
     """#include <stdio.h>
static double _Complex add(double _Complex a, double _Complex b) { return a + b; }
static float _Complex scale(float _Complex z, float k) { return z * k; }
int main(void) {
    double _Complex z = add(1.0 + 2.0i, 3.0 - 1.0i);
    float _Complex f = scale(2.0f + 1.0fi, 3.0f);
    printf("%g %g %g %g\\n", __real__ z, __imag__ z, (double)__real__ f, (double)__imag__ f);
    return 0;
}"""),
    ("complex.h helpers",
     """#include <stdio.h>
#include <complex.h>
int main(void) {
    double _Complex z = 3.0 + 4.0i;
    double _Complex c = CMPLX(1.5, -2.5);
    printf("%g %g %g %g %g %g\\n", creal(z), cimag(z), cabs(z), carg(z), creal(c), cimag(c));
    printf("%g %g %g %g\\n", creal(conj(z)), cimag(conj(z)), creal(conj(c)), cimag(conj(c)));
    return 0;
}"""),
    ("complex.h exponentials",
     """#include <stdio.h>
#include <complex.h>
int main(void) {
    double _Complex z = 0.5 + 1.25i;
    double _Complex e = cexp(z), l = clog(z), s = csqrt(z);
    printf("%.6g %.6g %.6g %.6g %.6g %.6g\\n", creal(e), cimag(e), creal(l), cimag(l),
           creal(s), cimag(s));
    return 0;
}"""),
    ("truth in control flow",
     """#include <stdio.h>
int main(void) {
    double _Complex a = 0, b = 0.0i, c = 1e-30i, d = 2.0;
    int n = 0;
    if (a) n += 1;
    if (b) n += 2;
    if (c) n += 4;
    if (d) n += 8;
    while (a) n += 16;
    printf("%d\\n", n);
    return 0;
}"""),
]


def main():
    print("\n=== _Complex: CFabric vs host cc ===")
    fails = 0
    with tempfile.TemporaryDirectory() as td:
        for i, (label, src) in enumerate(PROGRAMS):
            path = os.path.join(td, f"c{i}.c")
            with open(path, "w") as f:
                f.write(src)
            cf = subprocess.run([CF, path], capture_output=True, text=True,
                                cwd=ROOT, timeout=120)
            host = os.path.join(td, f"c{i}_host")
            build = subprocess.run([CC, "-O1", "-w", "-std=gnu11", "-x", "c", "-o", host, "-", "-lm"],
                                   input=src, capture_output=True, text=True)
            if build.returncode != 0:
                raise RuntimeError("host cc failed: " + build.stderr[:400])
            hc = subprocess.run([host], capture_output=True, text=True, timeout=120)
            ok = cf.stdout == hc.stdout and cf.returncode == hc.returncode
            print(f"  [{'PASS' if ok else 'FAIL'}] {label}")
            if not ok:
                fails += 1
                print(f"      cf:   rc={cf.returncode} out={cf.stdout.strip()!r} err={cf.stderr.strip()[:300]!r}")
                print(f"      host: rc={hc.returncode} out={hc.stdout.strip()!r}")
    if fails:
        print(f"\n{fails} complex test(s) FAILED")
        return 1
    print("  all complex programs agree with the host compiler")
    return 0


if __name__ == "__main__":
    sys.exit(main())
