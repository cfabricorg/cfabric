#!/usr/bin/env python3
"""End-to-end s390x image test: CFabric vs. the host C compiler.

Each program is built twice - natively for the reference output, and with
`cfabric --arch=s390x` - then the s390x ELF image runs under the small
interpreter in tests/s390x_sim.py.  This exercises the emitter, framing,
calling convention, literal pool and syscall shims without needing a
qemu-s390x user-mode build (macOS has none).

    python3 tests/test_s390x_image.py
"""
import os
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CFABRIC = os.path.join(ROOT, "cfabric")
SIM = os.path.join(ROOT, "tests", "s390x_sim.py")

PROGRAMS = {
    "stack_args": r"""
        long weighted(long a, long b, long c, long d, long e, long f, long g) {
            return a + 2*e + 3*f + 4*g;
        }
        int main(int argc, char **argv) {
            /* Keep this call indirect and its arguments live across alloca. */
            long (*volatile fp)(long,long,long,long,long,long,long) = weighted;
            volatile char fixed[40000];
            char *p = __builtin_alloca(argc * 256);
            fixed[39999] = argc;
            p[0] = 11;
            p[160] = 22;
            long n = fp(argc, 2, 3, 4, 5, 6, 7);
            return n + p[0] + p[160] + fixed[39999];
        }
    """,
    "character_io": r"""
        extern int putchar(int);
        extern int getchar(void);
        int main(void) {
            if (putchar(256 + 'A') != 'A') return 11;
            if (getchar() != 'a') return 12;
            if (getchar() != 'b') return 13;
            if (getchar() != -1) return 14;
            return 42;
        }
    """,
    "arith": r"""
        extern int putchar(int);
        int main(void) {
            long a = 1234567890123L, b = 97;
            unsigned long u = 0xdeadbeefcafe1234UL;
            long r = a / b + a % b - (long)(u >> 7) + (long)(u & 0xffff);
            r += (long)__builtin_popcountl(u);
            r += (long)__builtin_clzl(u) + (long)__builtin_ctzl(u);
            putchar('A' + (int)(r & 7));
            return (int)(r & 0xff);
        }
    """,
    "calls": r"""
        extern int putchar(int);
        long many(long a, long b, long c, long d, long e, long f, long g) {
            return a + 2*b + 3*c + 4*d + 5*e + 6*f + 7*g;
        }
        long fact(long n) { return n <= 1 ? 1 : n * fact(n - 1); }
        int main(void) {
            long s = many(1,2,3,4,5,6,7) + fact(10);
            putchar('0' + (int)(s % 10));
            return (int)(s & 0xff);
        }
    """,
    "control": r"""
        extern int putchar(int);
        static int dense(int x) {
            switch (x) {
            case 0: return 3; case 1: return 5; case 2: return 7; case 3: return 11;
            case 4: return 13; case 5: return 17; case 6: return 19; case 7: return 23;
            case 8: return 29; case 9: return 31; default: return 37;
            }
        }
        int main(void) {
            int s = 0, i;
            for (i = 0; i < 12; i++) s += dense(i);
            for (i = 0; i < 20; i++) if (i & 1) s += i * 3; else s -= i;
            putchar('a' + (s & 3));
            return s & 0xff;
        }
    """,
    "memory": r"""
        extern int putchar(int);
        struct B { unsigned a:3; unsigned b:5; unsigned c:8; unsigned d:16; };
        union U { unsigned long x; unsigned char b[8]; };
        int main(void) {
            struct B bf; bf.a = 5; bf.b = 17; bf.c = 200; bf.d = 40000;
            union U u; u.x = 0x0102030405060708UL;
            char src[16] = "abcdefghijklmno", dst[16];
            for (int i = 0; i < 16; i++) dst[i] = src[i];
            int s = (int)bf.a + (int)bf.b + (int)bf.c + (int)bf.d;
            s += u.b[0] + u.b[7] + dst[0] + dst[14];
            putchar('0' + s % 10);
            return s & 0xff;
        }
    """,
    "bulk": r"""
        extern int putchar(int);
        struct Big { unsigned char b[300]; };
        int main(void) {
            struct Big a, c;
            for (int i = 0; i < 300; i++) a.b[i] = (unsigned char)(i ^ 0x55);
            c = a;
            int s = 0;
            for (int i = 0; i < 300; i++) s += c.b[i];
            putchar('0' + s % 10);
            return s & 0xff;
        }
    """,
    "atomic_widths": r"""
        int main(void) {
            unsigned char b[4] = {23, 254, 10, 34};
            unsigned char expected = 0;
            if (__atomic_fetch_add(b + 1, 5, 5) != 254) return 1;
            if (__atomic_compare_exchange_n(b + 1, &expected, 6, 0, 5, 5)) return 2;
            if (expected != 3) return 3;
            if (!__atomic_compare_exchange_n(b + 1, &expected, 6, 0, 5, 5)) return 4;
            if (b[0] != 23 || b[1] != 6 || b[2] != 10 || b[3] != 34) return 5;
            unsigned short half[2] = {0x1234, 0x9876};
            if (__atomic_fetch_xor(half + 1, 0xabcd, 5) != 0x9876) return 6;
            if (half[0] != 0x1234 || half[1] != 0x33bb) return 7;
            unsigned word = 0xf0000000;
            if (__atomic_exchange_n(&word, 5, 5) != 0xf0000000) return 8;
            unsigned long wide = 0x100000001UL;
            if (__atomic_fetch_sub(&wide, word, 5) != 0x100000001UL) return 9;
            return __atomic_load_n(&wide, 5) == 0xfffffffcUL ? 42 : 10;
        }
    """,
    "mixed_varargs": r"""
        #include <stdarg.h>
        static int get(int n, ...) {
            va_list ap, copy;
            va_start(ap, n);
            va_copy(copy, ap);
            union { double d; unsigned long u; } v;
            for (int i = 0; i < n; i++) {
                v.d = va_arg(ap, double);
                if (va_arg(ap, int) != i) return 1;
            }
            union { double d; unsigned long u; } head;
            head.d = va_arg(copy, double);
            int first = head.u >> 56;
            va_end(copy);
            va_end(ap);
            return first + (v.u >> 56);
        }
        int main(void) { return get(5, 1., 0, 2., 1, 3., 2, 4., 3, 5., 4); }
    """,
    "variadic": r"""
        #include <stdarg.h>
        extern int putchar(int);
        static int sumv(int n, ...) {
            va_list ap; va_start(ap, n);
            int s = 0;
            while (n--) s += va_arg(ap, int);
            va_end(ap);
            return s;
        }
        int main(void) {
            int s = sumv(6, 1, 2, 3, 4, 5, 7) + sumv(2, 40, 2);
            putchar('A' + (s & 7));
            return s & 0xff;
        }
    """,
    # Keep inputs live through optimization. With no extra arguments argc is 1.
    "division": r"""
        int main(int argc, char **argv) {
            long n = -1234567890123L * argc, d = argc + 96;
            unsigned long u = 0xdeadbeefcafe1234UL * argc;
            if (n / d != n / 97 || n % d != n % 97) return 1;
            if (n / -d != -n / 97 || n % -d != n % 97) return 2;
            if (u / d != 0xdeadbeefcafe1234UL / 97UL ||
                u % d != 0xdeadbeefcafe1234UL % 97UL) return 3;
            return 42;
        }
    """,
    "bit_counts": r"""
        int main(int argc, char **argv) {
            unsigned long x = 0x0080ff0000000000UL * argc;
            return __builtin_clzl(x) + 2 * __builtin_ctzl(x)
                 + __builtin_popcountl(x) + __builtin_ctzl(x | 1);
        }
    """,
    "branch_immediates": r"""
        int main(int argc, char **argv) {
            if (argc >= 61440) return 11;
            if (argc * 32768 != 32768) return 12;
            long n = (int)(0x80000000U + argc);
            if (n >= 0 || n + 2147483648L != argc) return 13;
            return 42;
        }
    """,
    "large_offset": r"""
        volatile struct Big { int first; char pad[1048572]; int last; } b;
        int main(int argc, char **argv) {
            b.first = argc;
            b.last = argc + 42;
            return b.last - b.first;
        }
    """,
}


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def main():
    if not os.path.exists(CFABRIC):
        raise SystemExit("build cfabric first (make)")
    failures = 0
    with tempfile.TemporaryDirectory() as td:
        for name, src in PROGRAMS.items():
            csrc = os.path.join(td, name + ".c")
            with open(csrc, "w") as f:
                f.write(src)
            native = os.path.join(td, name + ".native")
            image = os.path.join(td, name + ".s390x")
            r = run([os.environ.get("CC", "cc"), csrc, "-o", native])
            if r.returncode != 0:
                print(f"FAIL {name}: host build failed\n{r.stderr}")
                failures += 1
                continue
            r = run([CFABRIC, "--arch=s390x", csrc, "-o", image])
            if r.returncode != 0:
                print(f"FAIL {name}: cfabric failed\n{r.stderr}")
                failures += 1
                continue
            stdin = "ab" if name == "character_io" else ""
            want = run([native], input=stdin)
            got = run([sys.executable, SIM, image], input=stdin)
            # A simulator error also exits with status 1, a valid guest result.
            if got.stderr or (want.returncode, want.stdout) != (got.returncode, got.stdout):
                print(f"FAIL {name}:")
                print(f"  native: rc={want.returncode} out={want.stdout!r}")
                print(f"  s390x:  rc={got.returncode} out={got.stdout!r}")
                if got.stderr:
                    print(f"  sim:    {got.stderr.strip()}")
                failures += 1
            else:
                print(f"ok: {name} (rc={want.returncode}, out={want.stdout!r})")
    if failures:
        raise SystemExit(f"{failures} s390x image test(s) failed")


if __name__ == "__main__":
    main()
