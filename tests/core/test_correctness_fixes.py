#!/usr/bin/env python3
"""Regression tests for the correctness fixes (silent-miscompile class).

Two shapes of test:

  * differential -- the program is legal C, clang is the oracle, and both
    compilers must produce byte-identical output.  These guard against the
    fixes having broken something that used to work.
  * negative     -- the program is invalid or over a hard compiler limit, and
    CFabric must REJECT it with a specific diagnostic instead of compiling it
    into something that corrupts memory or miscompiles at run time.

Covered here:
  C1  128-bit liveness bitsets vs MAX_LOCALS=512  (>=128 flip-flops)
  C2  argument-count validation on direct / extern / indirect calls
  C3  global array & designator initializer bounds
  C4  local 2-D / struct-row initializer bounds
  C5  sizeof(expr) rollback of s_var_wire / consts / labels / locals
  C6  cf_type_size() uint32 wrap, and the data-arena add that used to wrap
  C7  self-tail-call indexing param_types[16] with nargs up to 64
  C8  pnames[16] written before the "too many parameters" guard
  C9  32-deep break/continue stack with no bounds check
  C10 #error / unknown directives silently ignored, #if stack overflow
  LN  diagnostic line numbers after #include
  P1  Duff-device switches, nested case-in-if, param-vs-typedef scoping
  P2  pure-call reuse: same-statement CSE only, never across stores/arms;
      pure asm-goto calls CSE'd by condition tracking (object level)
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CF = os.path.join(ROOT, "cfabric")
CF_X64 = os.path.join(ROOT, "cfabric-x64")


# These object checks inspect x86-64 ELF even on Mach-O hosts.
def elf_tool(name):
    if sys.platform == "darwin":
        for prefix in ("/opt/homebrew", "/usr/local"):
            tool = shutil.which(os.path.join(prefix, "opt", "llvm", "bin", "llvm-" + name))
            if tool:
                return tool
        return shutil.which("llvm-" + name) or shutil.which("g" + name)
    return shutil.which(name)


NM = elf_tool("nm")
OBJDUMP = elf_tool("objdump")
READELF = elf_tool("readelf")


def run(cmd, cwd=None, timeout=300):
    return subprocess.run(cmd, capture_output=True, text=True, cwd=cwd, timeout=timeout)


def oracle(path, td, tag):
    """Compile+run with clang; return stdout, or None if clang rejects it."""
    ref = os.path.join(td, "ref_" + tag)
    r = run(["clang", "-O1", "-std=c99", path, "-o", ref])
    if r.returncode != 0:
        return None
    return run([ref], td).stdout


# --------------------------------------------------------------------------
# Legal programs: must match clang exactly.
# --------------------------------------------------------------------------
def differential_cases():
    out = {}

    out["scalar_popcount"] = r"""
        #include <stdio.h>
        static int bits(unsigned long long x) { return __builtin_popcountll(x); }
        int main(void) {
            unsigned long long x = 1;
            int total = bits(0) + bits(~0ULL);
            for (int i = 0; i < 1000; i++) {
                total += bits(x);
                x = x*1234567891234567ULL+13;
            }
            printf("%d", total);
            return 0;
        }
    """

    out["count_byte_vectors"] = r"""
        #include <stdio.h>
        static int count16(unsigned char *p, int x) {
        #if defined(__CFABRIC__) && (defined(__aarch64__) || defined(__x86_64__))
            return __builtin_cf_count_byte16(p, x);
        #else
            int hits = 0;
            for (int i = 0; i < 16; i++) hits += p[i] == (unsigned char)x;
            return hits;
        #endif
        }
        static int count(unsigned char *p, int x) {
        #if defined(__CFABRIC__) && (defined(__aarch64__) || defined(__x86_64__))
            return __builtin_cf_count_byte64(p, x);
        #else
            int hits = 0;
            for (int i = 0; i < 64; i++) hits += p[i] == (unsigned char)x;
            return hits;
        #endif
        }
        int main(void) {
            unsigned char buf[65] = {0};
            for (int i = 0; i <= 64; i++) {
                printf("%d/%d ", count(buf+1, 0), count(buf+1, -1));
                printf("%d/%d ", count16(buf+49, 0), count16(buf+49, -1));
                if (i < 64) buf[1+(i*19)%64] = 255;
            }
            return 0;
        }
    """

    out["pair_candidate_bits"] = r"""
        #include <stdio.h>
        #include <stdint.h>
        int main(void) {
            unsigned char p[66] = {0}, q[67] = {0};
            for (int i = 0; i < 64; i++) {
                int j = (i * 19) % 64;
                p[j+1] = i % 2 ? 'R' : 'r';
                q[j+2] = i % 3 ? '[' : '{';
                uint64_t exact = 0, folded = 0;
        #if defined(__CFABRIC__) && defined(__aarch64__)
                exact = __builtin_cf_pair_mask64(p+1, q+2, 'r', '[');
                folded = __builtin_cf_pair_mask64(p+1, q+2, 'R', '[', 223, 255);
        #else
                for (int k = 0; k < 64; k++) {
                    if (q[k+2] != '[') continue;
                    if (p[k+1] == 'r') exact |= 1ULL << k;
                    if ((p[k+1] & 223) == 'R') folded |= 1ULL << k;
                }
        #endif
                printf("%llu %llu\n", (unsigned long long)exact, (unsigned long long)folded);
            }
            return 0;
        }
    """

    out["loop_pair_broadcasts"] = r"""
        #include <stdio.h>
        static int first64(const unsigned char *p) {
        #if defined(__CFABRIC__) && (defined(__aarch64__) || defined(__x86_64__))
            return __builtin_cf_first_pair64(p, p+1, 255, 0);
        #else
            for (int i = 0; i < 64; i++)
                if (p[i] == 255 && !p[i+1]) return i;
            return 64;
        #endif
        }
        static int scan(const unsigned char *p, int n, int a, int b, int c, int d) {
            int i = 0;
        #if defined(__CFABRIC__) && (defined(__aarch64__) || defined(__x86_64__))
            while (i + 65 <= n) {
                int j = __builtin_cf_first_pair64(p+i, p+i+1, a, b, c, d, 255, 0, 'x', 'y');
                if (j < 64) return i+j;
                i += 64;
            }
        #endif
            for (; i + 17 <= n; i += 16) {
        #if defined(__CFABRIC__) && (defined(__aarch64__) || defined(__x86_64__))
                int j = __builtin_cf_first_pair16(p+i, p+i+1, a, b, c, d, 255, 0, 'x', 'y');
                if (j < 16) return i+j;
        #else
                for (int j = i; j < i+16; j++) {
                    int x = p[j], y = p[j+1];
                    if ((x == (unsigned char)a && y == (unsigned char)b) ||
                        (x == c && y == d) || (x == 255 && !y) ||
                        (x == 'x' && y == 'y')) return j;
                }
        #endif
            }
            return -1;
        }
        int main(void) {
            unsigned char buf[129] = {0};
            printf("%d ", first64(buf));
            for (int i = 63; i >= 0; i--) {
                buf[i] = 255;
                printf("%d ", first64(buf));
                buf[i] = 0;
            }
            buf[2] = buf[22] = buf[60] = 255;
            printf("%d ", first64(buf));
            buf[2] = buf[22] = buf[60] = 0;
            int keys[8] = {1, 2, 3, 4, 255, 0, 'x', 'y'};
            printf("%d ", scan(buf, 129, 1, 2, 3, 4));
            for (int i = 0; i < 128; i++) {
                int k = (i / 8) % 4;
                buf[i] = keys[2*k];
                buf[i+1] = keys[2*k+1];
                printf("%d ", scan(buf, 129, 257, -254, 3, 4));
                buf[i] = buf[i+1] = 0;
            }
            return 0;
        }
    """

    out["byte_pair_lanes"] = r"""
        #include <stdio.h>
        static int first(unsigned char *p, unsigned char *q, int x, int y) {
        #if defined(__CFABRIC__) && (defined(__aarch64__) || defined(__x86_64__))
            return __builtin_cf_first_pair16(p, q, x, y, 'a', 'b', 'c', 'd', 255, 0);
        #else
            for (int i = 0; i < 16; i++)
                if ((p[i] == (unsigned char)x && q[i] == (unsigned char)y) ||
                    (p[i] == 'a' && q[i] == 'b') || (p[i] == 'c' && q[i] == 'd') ||
                    (p[i] == 255 && !q[i])) return i;
            return 16;
        #endif
        }
        int main(void) {
            unsigned char data[20] = {0};
            unsigned char *p = data+1, *q = data+4;
            printf("%d ", first(p, q, 1, 2));
            for (int i = 15; i >= 0; i--) {
                p[i] = 255;
                q[i] = 0;
                printf("%d ", first(p, q, 1, 2));
            }
            p[0] = 'a'; q[0] = 'd';
            p[1] = 'c'; q[1] = 'd';
            p[2] = 'a'; q[2] = 'b';
            printf("%d %d\n", first(p, q, 1, 2), first(p, q, 353, 100));
            return 0;
        }
    """

    # Exercise the range sum and its fallbacks. An empty loop must not
    # touch p, and a visible counter keeps its starting value on that path.
    out["integer_range_updates"] = r"""
        #include <stdio.h>
        typedef unsigned long long U;
        #define N __attribute__((noinline))
        struct Pair { int pad, x; volatile int side; };
        N U column(const struct Pair *p, int start, int end) {
            U s = 7;
            int i;
            for (i = start; i < end; i++) s += p->x;
            return s + (U)i * 17;
        }
        N U series(int start, int end) {
            U s = 3;
            for (int i = start; end > i; ++i) { s -= i; }
            return s;
        }
        N U wide(U start, U end) {
            U s = 17;
            for (U i = start; i < end; i += 1) s += i;
            return s;
        }
        N unsigned repeated(unsigned s, unsigned n, unsigned amount) {
            for (unsigned i = 0; i < n; i++) s -= amount;
            return s;
        }
        N U product(int n, unsigned x, unsigned y) {
            U s = 7;
            for (int i = 0; i < n; i++) s += x * y;
            return s;
        }
        N U dependent(int n, U x) {
            U s = 1;
            for (int i = 0; i < n; i++) s -= x ^ i;
            for (int i = 0; i < n; i++) s += x + s;
            return s;
        }
        N int counted(int n) {
            int s = 0;
            for (int i = 2; i < n; i++) s += 11;
            return s;
        }
        N int changing(int n) {
            int s = 1;
            for (int i = 0; i < n; i++) s += s;
            return s;
        }
        N int alias(int n) {
            int s = 1;
            int *p = &s;
            for (int i = 0; i < n; i++) s += *p;
            return s;
        }
        N int observed(int n, struct Pair *p) {
            int s = 0;
            for (int i = 0; i < n; i++) s += p->side;
            return s;
        }
        N double ordered(int n, double v) {
            double s = 0;
            for (int i = 0; i < n; i++) s += v;
            return s;
        }
        int main(void) {
            struct Pair p = {1, -3, 5};
            printf("%llu %llu %llu\n", column(&p, -7, 12), column(0, 5, 5), column(0, 7, 5));
            printf("%llu %llu %llu %llu\n", series(-10, 5), series(8, 8), series(4, 17), series(-5, 7));
            printf("%llu %llu %u\n", wide(~0ULL - 16, ~0ULL), wide(2, 15), repeated(7, 11, 0xfffffff1U));
            printf("%llu %llu %llu\n", product(9, 0xffffffffU, 3), product(-2, 3, 5), dependent(6, 3));
            printf("%d %d %d %d %d\n", counted(10), changing(7), alias(7), observed(5, &p), ordered(10, 0.1) < 1.0);
            return 0;
        }
    """

    # A select whose condition is not the live compare tests it itself, so the
    # flags of an earlier compare are gone by the time that one is selected on.
    out["select_clobbers_flags"] = r"""
        #include <stdio.h>
        #define N __attribute__((noinline))
        N long A(long r, long x, long y) { return r == 2 ? 9 : (x & y) ? 5 : 6; }
        N long B(long r, long x, long y) { return r < 2 ? y : x ? 5 : 6; }
        N long C(long r, long x, long y) { long c = r > 1; long t = x ? y : 3; return y + c + t; }
        N long D(long r, long x, long y) { int c = r > 1; long t = (x ^ y) ? y : 3; return (c ? t : x) + (c ? 7 : 8); }
        N long E(long r, long x, long y) { int c = r != 1; long t = (x & 4) ? y : r; return t + !c; }
        int main(void) { for (long r = 0; r < 4; r++) for (long x = 0; x < 6; x++) for (long y = 0; y < 3; y++) printf("%ld %ld %ld %ld %ld\n", A(r,x,y), B(r,x,y), C(r,x,y), D(r,x,y), E(r,x,y)); return 0; }
    """

    # Integer min/max reductions run on vectors; similar loops must not, and
    # constant stores are reordered to pair up.
    out["minmax_reductions"] = r"""
        #include <stdio.h>
        #define MAX(a,b) ((a) > (b) ? (a) : (b))
        #define MIN(a,b) (((a) < (b)) ? (a) : (b))
        static int f0(const int *a, int s, int n) { int m = a[0]; for (int i = s; i < n; i++) if (a[i] > m) m = a[i]; return m; }
        static int f1(const int *a, int s, int n) { int m = a[0]; for (int i = s; i < n; i++) { if (m >= a[i]) { m = a[i]; } } return m; }
        static int f2(const int *a, int s, int n) { int m = a[0]; for (int i = s; i < n; i++) m = MAX(m, a[i]); return m; }
        static int f3(const int *a, int s, int n) { int m = a[0]; for (int i = s; i < n; i++) m = MIN(a[i], m); return m; }
        static int f4(const int *a, int s, int n) { int m = a[0]; for (int i = s; i < n; i++) m = a[i] < m ? m : a[i]; return m; }
        static int f5(const int *a, int s, int n) { int m = a[0]; for (int i = s; i < n; i++) m = (m <= a[i]) ? m : a[i]; return m; }
        /* look-alikes that are not reductions of this kind */
        static int g0(const int *a, int s, int n) { int m = a[0]; for (int i = s; i < n; i++) m = a[i] > (m ? a[i] : m); return m; }
        static int g1(const int *a, int s, int n) { int m = a[0]; for (int i = s; i < n; i++) if (a[i] > m) m = a[0]; return m; }
        static int g2(const int *a, int s, int n) { int m = a[0]; for (int i = s; i < n; i++) m = a[i] > m ? a[i] : a[i]; return m; }
        static unsigned g3(const unsigned *a, int s, int n) { unsigned m = a[0]; for (int i = s; i < n; i++) if (a[i] > m) m = a[i]; return m; }
        static long g4(const int *a, int s, int n) { long m = a[0]; for (int i = s; i < n; i++) if (a[i] > m) m = a[i]; return m; }
        static double g5(const double *a, int s, int n) { double m = a[0]; for (int i = s; i < n; i++) if (a[i] > m) m = a[i]; return m; }
        static int g6(const int *a, int s, int n) { int m = a[0], c = 0; for (int i = s; i < n; i++) if (a[i] > m) { m = a[i]; c++; } return m ^ c; }
        static int g7(const int *a, int s, int n) { int m = a[0], at = 0; for (int i = s; i < n; i++) if (a[i] > m) { m = a[i]; at = i; } return m ^ at; }
        static int g8(const int *a, int s, int n) { int m = a[0]; for (int i = s; i < n; i++) if (a[i] > m) m = a[i]; else m ^= 1; return m; }
        static int g[70];
        static int glob(void) { int m = 5; for (int i = 0; i < 70; i++) m = MIN(m, g[i]); return m; }
        struct P { double a, b, c, d; long e, f, g; int h, i, j; float x, y, z; };
        static void __attribute__((noinline)) init(struct P *p, struct P *q) {
            p->a = 1.0; p->b = 2.5; p->c = -3.0; p->d = 4.75; p->e = 5; p->f = 6; p->g = -7; p->h = 8; p->i = 9; p->j = 10; p->x = 1.5f; p->y = 2.5f; p->z = 3.5f;
            q->b = 9.0; q->a = 8.0; q->f = 0; q->e = 77; q->e = 78; q->h = 3; q->i = 3; q->j = 0x7fffffff; q->g = 0x123456789abcL;
        }
        int main(void) {
            static int a[64]; static double d[64]; unsigned x = 2463534242u; unsigned long h = 1469598103934665603ul;
            for (int r = 0; r < 40; r++) {
                for (int i = 0; i < 64; i++) {
                    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
                    a[i] = (r & 3) == 0 ? (int)x : (r & 3) == 1 ? (int)(x % 9) - 4 : (r & 3) == 2 ? (int)(x | 0x80000000u) : (x & 1 ? 2147483647 : -2147483647 - 1);
                    d[i] = (double)a[i] / 3; if ((x & 31) == 0) d[i] = 0.0 / 0.0;
                }
                for (int i = 0; i < 70; i++) g[i] = a[i & 63] >> 3;
                for (int n = 0; n <= 40; n++) for (int s = 0; s < 6; s++) {
        #define H(v) h = (h ^ (unsigned long)(v)) * 1099511628211ul
                    H(f0(a, s, n)); H(f1(a, s, n)); H(f2(a, s, n)); H(f3(a, s, n)); H(f4(a, s, n)); H(f5(a, s, n));
                    H(g0(a, s, n)); H(g1(a, s, n)); H(g2(a, s, n)); H(g3((unsigned *)a, s, n)); H(g4(a, s, n)); H(g6(a, s, n)); H(g7(a, s, n)); H(g8(a, s, n));
                    double v = g5(d, s, n); H(v == v ? (long)v : 12345);
                }
                H(glob());
                if (r % 10 == 9) printf("%d %lx\n", r, h);
            }
            struct P p = {0}, q = {0}; init(&p, &q); init(&q, &q);
            printf("%g %g %g %g %ld %ld %ld %d %d %d %g %g %g\n", p.a, p.b, p.c, p.d, p.e, p.f, p.g, p.h, p.i, p.j, p.x, p.y, p.z);
            printf("%g %g %g %g %ld %ld %ld %d %d %d %g %g %g\n", q.a, q.b, q.c, q.d, q.e, q.f, q.g, q.h, q.i, q.j, q.x, q.y, q.z);
            return 0;
        }
    """

    # Short string compares and copies become word-sized integer operations:
    # check every length, every differing byte, and strings that end exactly
    # at an unmapped page.
    lits = ["", "a", "GET", "null", "false", "string", "private", "continue", "interface",
            "constructor", "Content-Length", "fifteen_letters"]
    checks = "\n".join(
        f"""static void t{i}(const char *s) {{
            int r = 0;
            r |= (strcmp(s, "{t}") == 0) << 0; r |= (!strcmp("{t}", s)) << 1;
            if (strcmp(s, "{t}")) r |= 4;
            r |= (strncmp(s, "{t}", {len(t)}) == 0) << 3; r |= (strncmp(s, "{t}", {len(t) + 3}) != 0) << 4;
            r |= (strncmp(s, "{t}", 2) == 0 && s) << 5; r |= (strcmp(s, "{t}") < 0) << 6;
            int w = 0;
            w |= (cmp(s, "{t}") == 0) << 0; w |= (cmp(s, "{t}") == 0) << 1; w |= (cmp(s, "{t}") != 0) << 2;
            w |= (ncmp(s, "{t}", {len(t)}) == 0) << 3; w |= (ncmp(s, "{t}", {len(t) + 3}) != 0) << 4;
            w |= (ncmp(s, "{t}", 2) == 0) << 5; w |= (cmp(s, "{t}") < 0) << 6;
            total += r + 1; if (r != w) {{ bad++; printf("str {i} '%s' %d %d\\n", s, r, w); }}
        }}""" for i, t in enumerate(lits))
    mem = "\n".join(
        f"""static void m{n}(unsigned char *p, unsigned char *q) {{
            for (int i = 0; i < {n}; i++) p[i] = q[i] = (unsigned char)(i * 37 + 200);
            if (memcmp(p, q, {n}) != 0) bad++;
            for (int i = 0; i < {n}; i++) {{ q[i] ^= 128; if (!memcmp(p, q, {n})) bad++; q[i] ^= 128; }}
            unsigned char d[{n} + 2]; d[0] = d[{n} + 1] = 77;
            if (memcpy(d + 1, p, {n}) != d + 1 || mcmp(d + 1, p, {n}) || d[0] != 77 || d[{n} + 1] != 77) bad++;
            total++;
        }}""" for n in range(1, 34))
    out["short_string_words"] = (r"""
        #include <stdio.h>
        #include <string.h>
        #include <stdint.h>
        #include <unistd.h>
        #include <sys/mman.h>
        static int (*volatile cmp)(const char *, const char *) = strcmp;
        static int (*volatile ncmp)(const char *, const char *, size_t) = strncmp;
        static int (*volatile mcmp)(const void *, const void *, size_t) = memcmp;
        static int bad; static long total;
        """ + checks + "\n" + mem + r"""
        static uint64_t bits(double d) { uint64_t u; memcpy(&u, &d, sizeof u); return u; }
        static double back(uint64_t u) { double d; memcpy(&d, &u, sizeof d); return d; }
        static uint32_t fbits(float d) { uint32_t u; memcpy(&u, &d, sizeof u); return u; }
        struct P { char tag[4]; int n; };
        static int tag(struct P *p) { memcpy(p->tag, "LIST", 4); p->n = 7; return memcmp(p->tag, "LIST", 4) == 0; }
        int main(void) {
            long page = sysconf(_SC_PAGESIZE);
            char *base = mmap(0, page * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
            if (mprotect(base + page, page, PROT_NONE)) return 1;
            const char *lits[] = { LITS };
            for (int l = 0; l < COUNT; l++) {
                size_t n = strlen(lits[l]);
                /* The literal, each prefix, each changed byte and a longer string. */
                for (int gap = 0; gap < 20; gap++)
                    for (size_t cut = 0; cut <= n + 1; cut++)
                        for (int kind = 0; kind < 2; kind++) {
                            memset(base + page - 64, 'x', 64);
                            size_t used = cut > n ? n + 2 : cut < n && !kind ? cut + 1 : n + 1;
                            char *s = base + page - gap - used;
                            for (size_t i = 0; i + 1 < used; i++) s[i] = i < n ? lits[l][i] : 'q';
                            s[used - 1] = 0;
                            if (cut < n && kind) s[cut] = '~';
                            CALLS
                        }
            }
            unsigned char *hi = (unsigned char *)base + page;
            static unsigned char other[64];
            MEMS
            struct P p;
            printf("%d %ld %llx %g %x %d\n", bad, total, (unsigned long long)bits(-2.5), back(bits(1.75)), fbits(1.5f), tag(&p));
            return 0;
        }
        """.replace("LITS", ", ".join(f'"{t}"' for t in lits)).replace("COUNT", str(len(lits)))
           .replace("CALLS", " ".join(f"t{i}(s);" for i in range(len(lits))))
           .replace("MEMS", " ".join(f"m{n}(hi - {n}, other);" for n in range(1, 34))))

    # Three times this runtime stride wraps to 2 in a 64-bit register.
    # A one-iteration loop must never enter the four-way unrolled body.
    out["wide_unroll_stride"] = r"""
        #include <stdio.h>
        static long visits(long n, long step) {
            long count = 0;
            for (long i = 0; i < n; i += step) count += 1;
            return count;
        }
        static void fill(unsigned char *p, long n, long step) {
            for (long i = 0; i < n; i += step) p[i] = 3;
        }
        int main(void) {
            unsigned char buf[10] = {0};
            long step = 6148914691236517206L;
            fill(buf, 7, step);
            printf("%ld %ld %ld %d %d\n", visits(0, step), visits(7, step),
                   visits(19, 3), buf[0], buf[2]);
            return 0;
        }
    """

    # Row offsets participate in both the overlap guard and the scalar tail.
    # A forward overlap at distance 1 must see the preceding iteration's store.
    out["indexed_axpy"] = r"""
        #include <stdio.h>
        static void update(float *y, long dst, float a, const float *x, long src, long n) {
            for (long i = 0; i < n; ++i) y[(dst + i)] += (a * x[(src + i)]);
        }
        static void update64(double *y, long dst, double a, const double *x, long src, long n) {
            for (long i = 2; i < n; ++i) y[i + dst] += a * x[i + src];
        }
        int main(void) {
            float f[80];
            double d[80];
            for (int delta = -9; delta <= 9; ++delta) {
                for (int n = 0; n <= 33; ++n) {
                    for (int i = 0; i < 80; ++i) f[i] = d[i] = i + 1;
                    /* An empty range must stay empty after subtracting the chunk width. */
                    update(f, 18 + delta, 1, f, 18, -9223372036854775807L);
                    update(f, 18 + delta, 1, f, 18, n);
                    update64(d + 4, 14 + delta, 1, d, 18, n);
                    for (int i = 0; i < 80; ++i)
                        printf("%d %d\n", (int)f[i], (int)d[i]);
                }
            }
            return 0;
        }
    """

    # All source rows need overlap guards. Include a short scalar tail,
    # nonzero initial induction variable, and a different grouping that
    # must round before adding the old destination.
    out["chained_axpy"] = r"""
        #include <stdio.h>
        static void four(float *y, float *u, float *v, float *w, float *x, long n) {
            float a = 0.5f, b = -0.25f, c = 0.25f, d = -0.125f;
            for (long i = 1; i < n; i++)
                y[i] = (((y[i] + a*u[i]) + b*v[i]) + c*w[i]) + d*x[i];
        }
        static void two(double *y, double *x, long at, long n) {
            double a = 1, b = -0.5;
            for (long i = 0; i < n; i++)
                y[at+i] = y[i+at] + a*x[i] + b*x[i+2];
        }
        static void grouped(float *y, float *x, float *z, long n) {
            float a = 1, b = 1;
            for (long i = 0; i < n; i++) y[i] = y[i] + (a*x[i] + b*z[i]);
        }
        int main(void) {
            float f[96], g[96], z[96];
            double d[96];
            for (int k = 0; k < 5; k++) for (int n = 0; n <= 23; n++) {
                for (int i = 0; i < 96; i++) {
                    f[i] = d[i] = (i % 23) - 7;
                    g[i] = 16777216;
                    z[i] = 1;
                }
                four(f+8, k==0 ? f+7 : f+50, k==1 ? f+6 : f+51,
                     k==2 ? f+5 : f+52, k==3 ? f+4 : f+53, n);
                two(d,d,k,n);
                for (int i = 0; i < 33; i++) printf("%d %d\n", (int)(f[i]*256), (int)(d[i]*256));
                for (int i = 0; i < 96; i++) f[i] = -16777216;
                grouped(f,g,z,n);
                for (int i = 0; i < n; i++) if (f[i] != 0) return 1;
            }
            return 0;
        }
    """

    out["indexed_scale"] = r"""
        #include <stdio.h>
        static void scale(float *y, long dst, float k, const float *x, long src, long n) {
            for (long i = 0; i < n; ++i) y[dst+i] = (x[src+i] * k);
        }
        static void scale64(double *y, const double *x, double k, int n) {
            for (int i = 2; i < n; ++i) y[i] = k * x[i];
        }
        int main(void) {
            float f[80];
            double d[80];
            for (int delta = -9; delta <= 9; ++delta) {
                for (int n = 0; n <= 33; ++n) {
                    for (int i = 0; i < 80; ++i) f[i] = d[i] = i + 1;
                    scale(f, 18 + delta, -1, f, 18, n);
                    scale64(d + 18 + delta, d + 18, -0.5, n);
                    for (int i = 0; i < 80; ++i)
                        printf("%d %d\n", (int)f[i], (int)(d[i] * 16));
                }
            }
            return 0;
        }
    """

    # Scalar broadcast add/sub must stay vectorized with alias guards and
    # exact scalar tails, including the reversed scalar-minus-array form.
    out["broadcast_ops"] = r"""
        #include <stdio.h>
        static void addk(float *y, const float *x, float k, int n) {
            for (int i = 0; i < n; i++) y[i] = x[i] + k;
        }
        static void subk(double *y, const double *x, double k, int n) {
            for (int i = 0; i < n; i++) y[i] = x[i] - k;
        }
        static void revsub(float *y, const float *x, float k, int n) {
            for (int i = 0; i < n; i++) y[i] = k - x[i];
        }
        static void lits(float *y, const float *x, int n) {
            for (int i = 0; i < n; i++) y[i] = x[i] * 2.0f;
            for (int i = 0; i < n; i++) y[i] = x[i] + 1.0f;
        }
        static void fma_scalar(float *y, const float *x, float a, float b, int n) {
            for (int i = 0; i < n; i++) y[i] = x[i] * a + b;
        }
        static void fma_lit(double *y, const double *x, int n) {
            for (int i = 0; i < n; i++) y[i] = x[i] * 1.5 - 0.25;
        }
        static void residual_right(float *y, const float *x, float a, int n) {
            for (int i = 0; i < n; i++) y[i] = x[i] * a + y[i];
        }
        static void pair_scale(float *y, const float *x, const float *z, float a, int n) {
            for (int i = 0; i < n; i++) y[i] = (x[i] + z[i]) * a;
        }
        static void two_scale_assign(float *y, const float *x, const float *z, float a, float b, int n) {
            for (int i = 0; i < n; i++) y[i] = x[i] * a - z[i] * b;
        }
        static void negate(float *y, const float *x, int n) {
            for (int i = 0; i < n; i++) y[i] = -x[i];
        }
        static void negate64(double *y, const double *x, int n) {
            for (int i = 0; i < n; i++) y[i] = -x[i];
        }
        static void compound(float *y, float a, int n) {
            for (int i = 0; i < n; i++) y[i] += a;
            for (int i = 0; i < n; i++) y[i] -= 1.0f;
            for (int i = 0; i < n; i++) y[i] *= 0.5f;
        }
        static void linmix(float *y, const float *x, const float *z, float a, int n) {
            for (int i = 0; i < n; i++) y[i] = x[i] * a + z[i];
            for (int i = 0; i < n; i++) y[i] = z[i] - x[i] * a;
        }
        static void ints(int32_t *y, const int32_t *x, int32_t k, int n) {
            for (int i = 0; i < n; i++) y[i] = x[i] + k;
            for (int i = 0; i < n; i++) y[i] *= k;
        }
        static void fills(float *y, double *d, int n) {
            for (int i = 0; i < n; i++) y[i] = ((float)(2.0));
            for (int i = 0; i < n; i++) d[i] = 0.0;
        }
        static void prodmix(float *y, const float *x, const float *z, float b, int n) {
            for (int i = 0; i < n; i++) y[i] = x[i] * x[i] + b;
            for (int i = 0; i < n; i++) y[i] = z[i] - x[i] * z[i];
        }
        int main(void) {
            float f[70], g[70];
            double d[70], e[70];
            for (int delta = -5; delta <= 5; delta++) {
                for (int n = 0; n <= 37; n++) {
                    for (int i = 0; i < 70; i++) {
                        f[i] = (float)(i % 17 - 8) * 0.25f;
                        d[i] = (double)(i % 13 - 6) * 0.125;
                        g[i] = 0.0f;
                        e[i] = 0.0;
                    }
                    addk(g + 12 + delta, f + 12, 1.5f, n);
                    subk(e + 12 + delta, d + 12, -0.75, n);
                    revsub(g + 10, f + 10, 2.0f, n);
                    lits(g + 20, f + 20, n);
                    fma_scalar(g + 20, f + 20, 0.5f, -0.25f, n);
                    fma_lit(e + 20, d + 20, n);
                    residual_right(g + 20, f + 20, 0.5f, n);
                    residual_right(g + 20, f + 20, 0.5f, n);
                    pair_scale(g + 20, f + 20, f + 20, 0.5f, n);
                    two_scale_assign(g + 20, f + 20, f + 20, 0.5f, 0.25f, n);
                    negate(g + 20, f + 20, n);
                    negate64(e + 20, d + 20, n);
                    compound(g + 20, 1.5f, n);
                    linmix(g + 20, f + 20, f + 10, 0.5f, n);
                    {
                        int32_t iv[40];
                        for (int i = 0; i < 40; i++) iv[i] = i - 17;
                        ints(iv + 4, iv, 3, n % 32);
                        printf("ints %d %d\n", iv[4], iv[20]);
                    }
                    fills(g + 10, e + 10, n % 30);
                    prodmix(g + 15, f + 15, f + 5, 0.25f, n % 25);
                    for (int i = 0; i < 50; i++)
                        printf("%d %d\n", (int)(g[i] * 256), (int)(e[i] * 256));
                }
            }
            return 0;
        }
    """

    # unsigned and size_t counters reach the SIMD templates; mixed-sign and
    # mixed-width comparisons must keep their C meaning.
    out["unsigned_simd_counters"] = r"""
        #include <stdio.h>
        #include <stddef.h>
        #include <stdint.h>
        static uint8_t b[300], c[300];
        static int v[300], w[300];
        static double d[300], e[300];
        static uint64_t sum8(const uint8_t *p, size_t n) { uint64_t s = 0; for (size_t i = 0; i < n; i++) s += p[i]; return s; }
        static int sum32(const int *p, unsigned n) { int s = 0; for (unsigned i = 0; i < n; i++) s += p[i]; return s; }
        static void copy(uint8_t *a, const uint8_t *p, size_t n) { for (size_t i = 0; i < n; i++) a[i] = p[i]; }
        static void fill(int *p, unsigned from, unsigned n, int x) { for (unsigned i = from; i < n; i++) p[i] = x; }
        static void axpy(double *y, const double *x, double k, size_t n) { for (size_t i = 0; i < n; i++) y[i] += k * x[i]; }
        static void add(int *p, const int *q, size_t n) { size_t i; for (i = 0; i < n; i++) p[i] += q[i]; p[0] += (int)i; }
        static int mixed(const int *p, int from, unsigned n) { int s = 0; for (int i = from; i < n; i++) s += p[i]; return s; }
        static int narrow(const int *p, unsigned n) { int s = 0; for (unsigned i = 0; i < 37u; i++) s += p[i]; return s + (int)n; }
        static unsigned hash(const void *p, size_t n) {
            const uint8_t *q = p; unsigned h = 2166136261u;
            for (size_t i = 0; i < n; i++) h = (h ^ q[i]) * 16777619u;
            return h;
        }
        int main(void) {
            for (unsigned n = 0; n < 140; n += n < 70 ? 1 : 13) {
                for (int i = 0; i < 300; i++) {
                    b[i] = (uint8_t)(i * 7); c[i] = (uint8_t)i; v[i] = i * 77777; w[i] = -i; d[i] = i; e[i] = i * 0.5;
                }
                uint64_t s = sum8(b + 1, n);
                int t = sum32(v + 1, n);
                copy(c + 3, b, n); copy(b + 5, b, n);
                fill(w, 2, n, 9); axpy(d, e, 3.0, n); add(v, w, n);
                printf("%u %llu %d %u %u %u %u %u %d %d\n", n, (unsigned long long)s, t, hash(c, 300), hash(b, 300),
                       hash(w, sizeof w), hash(d, sizeof d), hash(v, sizeof v), mixed(v, -1, n), narrow(w, n));
            }
            return 0;
        }
    """

    # Accumulator recursion on 32-bit types: wraparound, garbage in the high
    # half of incoming registers, both call orders and each folded operator.
    out["int_accumulator_recursion"] = r"""
        #include <stdio.h>
        #include <stdint.h>
        static int fib(int n) { if (n <= 1) return n; return fib(n - 1) + fib(n - 2); }
        static int bif(int n) { if (n <= 1) return n; return bif(n - 2) + bif(n - 1); }
        static unsigned ufib(unsigned n) { if (n < 2u) return n + 0xfffffff0u; return ufib(n - 1) + ufib(n - 2); }
        static int fact(int n) { if (n <= 1) return 1; return n * fact(n - 1); }
        static unsigned ufact(unsigned n) { if (n <= 1) return 1; return n * ufact(n - 1); }
        static int bits(int n) { if (n <= 0) return -5; return (n << 27) ^ bits(n - 3); }
        static unsigned ors(unsigned n, int k) { if (!n) return (unsigned)k; return (n << 20) | ors(n - 1, k); }
        static unsigned down(unsigned n) { if (n > 0xfffffff0u) return 7u; return n + down(n - 1); }
        static int pair(int a, int b) { if (a >= b) return a; return pair(a + 1, b) + pair(a + 2, b); }
        static int64_t high;
        int (*volatile call)(int) = fib;
        int main(void) {
            high = 0x500000014LL;
            for (int i = -2; i < 24; i++)
                printf("%d %d %u %d %u %d %u %u %d\n", fib(i), bif(i), i < 0 ? 0u : ufib((unsigned)i),
                       i < 13 ? fact(i) : 0, i < 0 ? 0u : ufact((unsigned)i), bits(i),
                       i < 0 ? 0u : ors((unsigned)i, i), i < 0 ? 0u : down((unsigned)i), pair(i, 20));
            long long wide = (long long)ufib(20u) + fib((int)high) + call((int)high);
            printf("%lld %lld\n", wide, (long long)bits(9));
            return 0;
        }
    """

    # A masked blit counted with `!=` takes the SIMD path; widths, reversed
    # steps, overlap and an inexact constant `!=` bound must all stay exact.
    out["masked_blit_not_equal_bound"] = r"""
        #include <stdio.h>
        #include <stdint.h>
        static uint8_t src[80], dst[80];
        static void blit(uint8_t *d, uint8_t *s, int w, int ds, int ss) {
            for (int x = 0; x != w; ++x) { *d = *s ? *s : *d; s += ss; d += ds; }
        }
        static void fill(uint8_t *d, uint8_t *s, int w, int ds, int ss, uint8_t c) {
            for (int x = 0; x != w; ++x) { *d = *s ? c : *d; s += ss; d += ds; }
        }
        static void reset(void) {
            for (int i = 0; i < 80; i++) { src[i] = (uint8_t)(i % 3 ? i : 0); dst[i] = (uint8_t)(200 - i); }
        }
        static unsigned hash(void) {
            unsigned h = 2166136261u;
            for (int i = 0; i < 80; i++) h = (h ^ dst[i] ^ (src[i] * 7u)) * 16777619u;
            return h;
        }
        int main(void) {
            for (int w = 0; w <= 70; w++) {
                unsigned h[5];
                reset(); blit(dst + 1, src + 2, w, 1, 1); h[0] = hash();
                reset(); blit(dst + 1, src + 72, w, 1, -1); h[1] = hash();
                reset(); fill(dst + 3, src, w, 1, 1, 9); h[2] = hash();
                reset(); blit(src + 5, src, w, 1, 1); h[3] = hash();
                reset(); blit(src, src + 5, w, 1, 1); h[4] = hash();
                printf("%d %u %u %u %u %u\n", w, h[0], h[1], h[2], h[3], h[4]);
            }
            int trips = 0;
            for (int i = 0; i != 7; i += 2) { if (++trips == 20) break; }
            printf("%d\n", trips);
            return 0;
        }
    """

    # Vectorized byte sums used 32-bit lanes for 64-bit totals, and match
    # counts (accumulated as 255 per hit) wrapped after 16.8M hits.
    out["byte_sum_beyond_32_bits"] = r"""
        #include <stdio.h>
        #include <stdlib.h>
        #include <string.h>
        #include <stdint.h>
        static int64_t wide(const uint8_t *p, int64_t n) {
            int64_t s = 0; for (int64_t i = 0; i < n; i++) s += p[i]; return s;
        }
        static uint32_t narrow(const uint8_t *p, int64_t n) {
            uint32_t s = 0; for (int64_t i = 0; i < n; i++) s += p[i]; return s;
        }
        static void scan(const uint8_t *p, int64_t n, uint64_t *sum, int *hits) {
            uint64_t s = 0; int h = 0;
            for (int64_t i = 0; i < n; i++) { s += p[i]; h += (p[i] == 255); }
            *sum = s; *hits = h;
        }
        int main(void) {
            int64_t sizes[] = {0, 31, 33, 1000001, 9000000, 20000003};
            for (int k = 0; k < 6; k++) {
                int64_t n = sizes[k];
                uint8_t *p = malloc((size_t)n + 1);
                memset(p, 255, (size_t)n);
                if (n > 40) p[37] = 3;
                uint64_t sum; int hits;
                scan(p, n, &sum, &hits);
                uint64_t low = narrow(p, n);
                printf("%lld %lld %llu %llu %d\n", (long long)n, (long long)wide(p, n),
                       (unsigned long long)low, (unsigned long long)sum, hits);
                free(p);
            }
            return 0;
        }
    """

    out["tentative_global_address_initializer"] = r"""
        #include <stdio.h>
        int value;
        int *pointer = &value;
        int values[2];
        int *element = &values[1];
        int value = 7;
        int values[2] = {11, 13};
        int main(void) {
            printf("%d %d %d %d\n", pointer == &value, *pointer,
                   element == &values[1], *element);
            return 0;
        }
    """

    out["extern_global_address_initializer"] = r"""
        #include <stdio.h>
        extern int value;
        static int *pointer = &value;
        int value = 7;

        typedef int (*Handler)(void);
        static int handler(void) { return 29; }
        extern Handler handlers[2];
        static Handler *selected = &handlers[1];
        Handler handlers[2] = {0, handler};

        int main(void) {
            printf("%d %d %d\n", pointer == &value, *pointer, (*selected)());
            return 0;
        }
    """

    out["inline_assembly_barrier"] = r"""
        #include <stdio.h>
        static int input(int *n) { return (*n)++; }
        int main(int argc, char **argv) {
            int n = 3;
            __asm__ volatile ("" :: "r"(input(&n)), "r"(argv) : "memory");
            if (argc > 2) {
        #ifdef __aarch64__
                __asm__ __volatile__ ("brk #45");
        #elif defined(__x86_64__)
                __asm__ ("int3");
        #endif
            }
            printf("%d\n", n);
            return 0;
        }
    """

    out["postfix_qualifiers"] = """
        #include <stdio.h>
        typedef struct Value { int n; } Value;
        typedef Value const *volatile ValuePtr;
        enum Count { COUNT = 7 };
        int read_value(struct Value const *v) { return v->n; }
        int main(void) {
            Value value = { COUNT };
            ValuePtr p = &value;
            enum Count const count = COUNT;
            int (*volatile read)(Value const *) = read_value;
            printf("%d %d\\n", read(p), count);
            return 0;
        }
    """

    nlocals = 24
    locals_decl = "; ".join(f"int n{i} = {i}" for i in range(nlocals))
    locals_sum = " + ".join(f"n{i}" for i in range(nlocals))
    out["indexed_local_shadowing"] = f"""
        #include <stdio.h>
        int main(void) {{
            {locals_decl};
            int value = 5, result = 0;
            {{
                int value = 11;
                {{
                    int value = 13;
                    result += value;
                }}
                result += value;
            }}
            {{
                int value = 17;
                result += value;
            }}
            printf("%d %d %d\\n", result, value, {locals_sum});
            return 0;
        }}
    """

    out["call_and_subscript_assignment"] = r"""
        #include <stdio.h>
        typedef struct { int value; } Entry;
        static Entry table[2];
        static Entry *entries(int *calls) { ++*calls; return table; }
        static int add_one(int n) { return n + 1; }
        int main(void) {
            int calls = 0, index = 0;
            entries(&calls)[index = 1].value += add_one(add_one(3));
            int numbers[2] = {4, 5};
            int *cursor = numbers;
            cursor++[0] += 2;
            int result = entries(&calls)[index].value;
            printf("%d %d %d %d %d\n", result, index, numbers[0], cursor[0], add_one(calls));
            return 0;
        }
    """
    out["variadic_macros"] = """
        #include <stdio.h>
        #define VALUE 13
        #define PRINT(...) printf(__VA_ARGS__)
        #define FORWARD(fmt, ...) PRINT(fmt, __VA_ARGS__)
        #define OPTIONAL(fmt, ...) printf(fmt, ## __VA_ARGS__)
        #define STRINGIFY(...) #__VA_ARGS__
        #define SELECT(a,b,c,d,e,f,g,h,i,j,k,l,m,n,o,p,q,r,...) r
        #define ALIAS OPTIONAL
        #define PICK(first, ...) first
        #define INDIRECT() PICK(ALIAS, PRINT)
        int main(void) {
            FORWARD("%d %d %d\\n", VALUE, (1, 2), 3);
            OPTIONAL("empty\\n");
            OPTIONAL("%d\\n", VALUE);
            PRINT("%s\\n", STRINGIFY(a, b));
            PRINT("%s\\n", STRINGIFY());
            PRINT("%d\\n", SELECT(0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,17,0));
            ALIAS("alias\\n");
            INDIRECT()("%d\\n", VALUE);
            return 0;
        }
    """

    out["macro_numeric_tokens"] = """
        #include <stdio.h>
        #define L (100 + 1)
        #define e2 23
        #define HEX(abc, f) (0xabc + .5f + abc + f)
        #if 4L != 4
        #error a numeric suffix was expanded in a directive
        #endif
        int main(void) {
            printf("%ld %d %d\\n", 1L << 31, (int)1e2, (int)HEX(1, 2));
            return 0;
        }
    """

    out["preprocessor_defined_tokens"] = r"""
        #include <stdio.h>
        #define undefined 7
        #define pre_defined 3
        #define defined_name 9
        #define ALIAS absent
        #if undefined != 7 || pre_defined != 3 || defined_name != 9
        #error defined inside an identifier must not be rewritten
        #endif
        #if !defined ALIAS || defined(absent) || !defined (undefined)
        #error defined tests the original macro name
        #endif
        int main(void) { printf("%d\n", undefined + pre_defined + defined_name); return 0; }
    """

    out["preprocessor_integer_conditions"] = r"""
        #include <stdio.h>
        #if -1 < 1U || (1 ? -1 : 0U) < 0 || (0 ? 1U : -1) < 0
        #error unsigned comparison or conditional conversion failed
        #endif
        #if (~0ULL >> 63) != 1 || (0xFFFFFFFFFFFFFFFF >> 63) != 1 || (-1 >> 1U) != -1
        #error shift signedness must come from the left operand
        #endif
        #if ((0ULL - 1) / 3) != 0x5555555555555555ULL || (-7 / 3) != -2 || (-7 % 3) != -1
        #error integer division or remainder is incorrect
        #endif
        #if 0 && (1 / 0)
        #error && failed to short-circuit
        #elif (1 || (1 / 0)) && (1 ? 1 : (1 / 0)) && '\x64' == 'd' && ((0U || 1U) - 2) < 0
        #define CONDITION_RESULT 42
        #else
        #error conditional evaluation failed
        #endif
        int main(void) { printf("%d\n", CONDITION_RESULT); return 0; }
    """

    out["count_leading_zeros"] = """
        int main(void) {
            for (int i = 0; i < 32; i++) {
                volatile unsigned int value = 1U << i;
                if (__builtin_clz(value) != 31 - i) return 1;
            }
            for (int i = 0; i < 64; i++) {
                volatile unsigned long long value = 1ULL << i;
                if (__builtin_clzll(value) != 63 - i ||
                    __builtin_clzl((unsigned long)value) != 63 - i) return 2;
            }
            return 0;
        }
    """

    out["hexadecimal_floating_literals"] = """
        #define p63 9
        static double high = 0x1p63;
        static float fraction = 0X.Ap-3F;
        static long double wide = 0x1.8P+1L;
        int main(void) {
            return high != 9223372036854775808.0 || fraction != 0.078125f ||
                   wide != 3.0L || 0x20e5 != 8421 || 0x1.ep+2 != 7.5;
        }
    """

    out["dynamic_stack_allocations"] = """
        #if defined(__aarch64__)
        #include <alloca.h>
        #include <stdarg.h>
        #include <stdint.h>
        static long sum(long a, long b, long c, long d, long e, long f, long g,
                        long h, long i, long j, long k, long l) {
            return a + b + c + d + e + f + g + h + i + j + k + l;
        }
        static long probe(size_t n, ...) {
            char fixed[1024];
            volatile unsigned char *p = alloca(n);
            volatile unsigned char *q = alloca(n + 11);
            if (p == q || (((uintptr_t)p | (uintptr_t)q) & 15)) return -1;
            fixed[1023] = p[0] = 4;
            p[n - 1] = 5;
            q[0] = 6;
            q[n + 10] = 7;
            va_list ap;
            va_start(ap, n);
            long value = va_arg(ap, long);
            va_end(ap);
            long (*volatile call)(long, long, long, long, long, long, long, long, long, long, long, long) = sum;
            return call(1,2,3,4,5,6,7,8,9,10,11,value) + fixed[1023] + p[0] + p[n-1] + q[0] + q[n+10];
        }
        static int recurse(int n, int *previous) {
            if (previous && *previous != n + 1) return 1;
            int *local = alloca(sizeof(*local) + n);
            *local = n;
            if (n) return recurse(n - 1, local);
            return local == previous;
        }
        int main(void) { return probe(511, 12L) != 104 || probe(8191, 13L) != 105 || recurse(6, 0); }
        #else
        int main(void) { return 0; }
        #endif
    """

    out["goto_inside_counted_loop"] = """
        int main(void) {
            int sum = 0, i = 1;
            goto entry;
            for (i = 0; i < 3; i++) {
                sum += 10;
            entry:
                sum += i;
            }
            return sum != 13;
        }
    """

    out["switch_labels_inside_counted_loops"] = """
        static int case_entry(int selector) {
            int sum = 0, i = 1;
            switch (selector) {
            case 0:
                for (i = 0; i < 4; i++) {
                    sum++;
                case 1:
                    sum += 2;
                }
            }
            return sum;
        }
        static int default_entry(int selector) {
            int sum = 0, i = 1;
            switch (selector) {
            case 0:
                for (i = 0; i < 8; i++) {
                    sum++;
                default:
                    sum += 2;
                }
            }
            return sum;
        }
        int main(void) {
            return case_entry(0) != 12 || case_entry(1) != 8 ||
                   default_entry(0) != 24 || default_entry(1) != 20;
        }
    """

    out["switch_case_ranges"] = """
        #include <stdio.h>
        static int signed_range(int x) {
            switch (x) { case -4 ... 6: return 1; case 7: return 2; default: return 0; }
        }
        static int unsigned_range(unsigned long x) {
            switch (x) {
            case 0x7fffffffffffffffUL ... 0x8000000000000001UL: return 3;
            default: return 0;
            }
        }
        int main(void) {
            for (int i = -5; i <= 8; ++i) printf("%d", signed_range(i));
            for (unsigned long i = 0x7ffffffffffffffeUL; i < 0x8000000000000003UL; ++i)
                printf("%d", unsigned_range(i));
            return 0;
        }
    """

    out["macro_token_boundaries"] = """
        #include <stdio.h>
        #define ERR_UND -1
        #define NEGATE(x) -x
        #define PLUS() +
        #define ID() a
        #define PASTE(l, r) l ## r
        static int table[2] = {[-ERR_UND] = 4};
        int main(void) {
            int a = 2, b = 3;
            int sum = ID()PLUS()+b;
            PASTE(-, -)a;
            printf("%d %d %d %d\\n", table[1], NEGATE(-5), sum, a);
            return 0;
        }
    """

    out["empty_token_paste_operands"] = """
        #define DECL(a) int a ## run(void);
        #define TRIPLE(a, b, c) a ## b ## c
        #define SEPARATE(a, b) +a ## b
        DECL()
        static int any_name(void) { return 4; }
        int run(void) { return TRIPLE(any, , _name)() + TRIPLE(, , any_name)(); }
        int main(void) { return run() != 8 || SEPARATE(, +) 5 != 5; }
    """

    out["multiline_macro_comments"] = """
        #include <stdio.h>
        #define PACK(declaration) declaration __attribute__((packed))
        PACK(
        struct Record {
            char byte; // Keep collecting the outer invocation.
            PACK(struct { char tag; // This comment is in a nested invocation.
                          int value; }) fields;
        });
        int main(void) {
            struct Record record = {0, {0, 17}};
            printf("%zu %d\\n", sizeof(record), record.fields.value);
            return 0;
        }
    """

    enum_names = ",\n".join(f"ITEM_{i}" for i in range(70000))
    out["large_enum_table"] = (
        "enum {\n" + enum_names + "\n};\n"
        "enum { SUMMARY = ITEM_3 + ITEM_65537 + ITEM_69999 };\n"
        "int main(void) { return ITEM_69999 != 69999 || SUMMARY != 135539; }\n"
    )

    out["large_inline_caller"] = (
        "static int next(int n) { return n + 1; }\n"
        "int wide(int *value) {\n" + "    *value = next(*value);\n" * 4800 +
        "    return *value;\n}\n"
        "int main(void) { int value = 5; return wide(&value) != 4805; }\n"
    )

    out["integer_format_macros"] = """
        #include <inttypes.h>
        #include <stdio.h>
        int main(void) {
            printf("%" PRIu8 " %" PRId16 " %" PRIx32 " %" PRIu64 " %" PRIXPTR "\\n",
                   (uint8_t)255, (int16_t)-32768, UINT32_C(0xff012345), UINT64_C(0x100000000), (uintptr_t)255);
            return 0;
        }
    """

    out["braced_string_initializers"] = """
        #include <stdio.h>
        static char global[] = { "one" "two", };
        struct Name { char text[8]; };
        static struct Name name = { .text = { "three" } };
        int main(void) {
            char local[] = { "four" };
            struct Name nested = { { "five" } };
            printf("%zu %zu %s %s %s %s %s\\n", sizeof(global), sizeof(local), global,
                   name.text, local, nested.text, (char[]){"six"});
            return 0;
        }
    """

    cases = "\n".join(f"case {i}: return {i + 1};" for i in range(750))
    out["large_nested_switch_labels"] = (
        "int large(int n) { switch (n) {\n" + cases +
        "\ndefault: return -1; } }\n"
        "int nested(unsigned n) { switch (n) {\n"
        "case 1: switch (n) { case 1: return 5; default: return 6; }\n"
        "case 2: if (n > 4) { case 3: return 7; } else { default: return 9; }\n"
        "case -1: return 11; } }\n"
        "int main(void) { return large(749) != 750 || large(750) != -1 || nested(1) != 5 ||\n"
        "    nested(2) != 9 || nested(3) != 7 || nested(100) != 9 || nested(~0u) != 11; }\n"
    )

    out["static_record_literals"] = """
        #include <stdio.h>
        typedef struct { int value; const char *name; } Record;
        #define RECORD(n, s) (Record){.value = (n), .name = (s)}
        static Record file[] = { RECORD(1, "one"), RECORD(2, "two") };
        static struct { Record nested[2]; } grouped = { { RECORD(3, "three"), RECORD(4, "four") } };
        int main(void) {
            static const Record local = RECORD(5, "five");
            printf("%d %s %d %s %d %s\\n", file[1].value, file[1].name,
                   grouped.nested[1].value, grouped.nested[1].name, local.value, local.name);
            return 0;
        }
    """

    out["nested_array_dimensions"] = """
        #include <stdio.h>
        typedef int Row[4];
        typedef Row Plane[3];
        static Plane global[2] = { [1][2][3] = 57 };
        struct Cube { int data[2][3][4]; };
        static int get(int data[][3][4]) { return data[1][2][3]; }
        int main(void) {
            struct Cube cube = { .data[1][2][3] = 91 };
            int (*ptr)[2][3][4] = &cube.data;
            int (**indirect)[2][3][4] = &ptr;
            printf("%zu %zu %d %d %d\\n", sizeof(global), sizeof(**indirect), get(global),
                   get(cube.data), (**indirect)[1][2][3]);
            return 0;
        }
    """

    out["directives_in_multiline_calls"] = """
        #include <stdio.h>
        #define OPEN (
        int main(void) {
            int value = OPEN 17 + 5);
            printf("value "
        #ifdef OPEN
                   "is %d\\n",
        #else
                   "was %d\\n",
        #endif
                   value);
            return 0;
        }
    """

    out["grouped_cast_with_postfix_operand"] = """
        typedef struct { int size; } Item;
        typedef struct { void *data; } Handle;
        #define ITEM(handle) ((Item *) (handle)->data)
        int main(void) {
            Item item = { 19 };
            Handle handle = { &item };
            Handle *p = &handle;
            if ((ITEM(p)->size) != 19) return 1;
            (ITEM(p)->size) = 37;
            int *field = &(*(&p))->data == &p->data ? &((Item *)p->data)->size : 0;
            return !field || *field != 37;
        }
    """

    chain = "".join(f"#define VALUE_{i} (VALUE_{i - 1} + 1)\n" for i in range(1, 50))
    out["macro_argument_prescan"] = "#define VALUE_0 3\n" + chain + """
        #include <stdio.h>
        #define TARGET ARM
        #define TARGET_ARM 45
        #define CAT(a, b) a ## b
        #define NAME(arch) CAT(TARGET_, arch)
        #define PLUS_ONE(x) ((x) + 1)
        #define STRING(x) #x
        #define SELF SELF
        int main(void) {
            int SELF = 13;
            printf("%d %d %d %d %s\\n", NAME(TARGET), VALUE_49,
                   PLUS_ONE(PLUS_ONE(1)), SELF, STRING(TARGET));
            return 0;
        }
    """

    out["quoted_line_splices"] = r'''
        #include <stdio.h>
        #define TEXT "alpha\
beta"
        int main(void) {
            int symbol = '\
Z';
            printf("prefix\
suffix %s %c\n", TEXT, symbol);
            return 0;
        }
    '''

    out["multiline_comment_in_definition"] = r'''
        #define BELOW(x) ((x) /* Continue the directive after
                                   this block comment. */ \
                          < (12 + 5))
        int main(void) { return !BELOW(16) || BELOW(17); }
    '''

    out["macro_call_after_newline"] = """
        #define ADD(x, y) ((x) + (y))
        #define SELECT ADD
        int main(void) {
            return SELECT

                   (22, 7) != 29;
        }
    """

    out["source_line_macro"] = """
        #include <stdio.h>
        #define LOCATION() __LINE__
        #if !defined(__LINE__) || __LINE__ < 2
        #error missing source line
        #endif
        int main(void) {
            int first = LOCATION();
            printf("%d %d %d\\n", first, LOCATION(), __LINE__);
            return 0;
        }
    """

    out["gnu_statement_expression"] = """
        #include <stdio.h>
        #define COMPUTE(x) ({ int temporary = (x); if (temporary > 2) temporary += 9; temporary * 2; })
        int main(void) {
            int temporary = 7;
            int input = 3;
            int result = COMPUTE(input++) + COMPUTE(2);
            (void)({ int unused = ++temporary; });
            printf("%d %d %d\\n", result, temporary, input);
            return 0;
        }
    """

    strings = ",\n".join(f'"{i:02d}{"x" * 4000}"' for i in range(40))
    out["large_string_pool"] = (
        "static const char *table[] = {\n" + strings + "\n};\n"
        "int main(void) { return table[0][0] != '0' || table[39][0] != '3' ||\n"
        "    table[39][1] != '9' || table[39][4001] != 'x' || table[39][4002] != 0; }\n"
    )

    out["static_subobject_addresses"] = """
        #include <stddef.h>
        typedef struct { char pad; int values[4]; } Row;
        static Row rows[2] = { [1].values[3] = 67 };
        static int *element = (int *)&(rows[1].values[3]);
        static const char *name = ("filled");
        static Row *end = rows + sizeof(rows) / sizeof(rows[0]);
        static int *last = (rows[1].values + 4) - 1;
        static char *field = ((char *) &rows[1]) + offsetof(Row, values[3]);
        static const char *suffix = "filled" + 1;
        static const char *choice = (sizeof(int) == 4 ? "correct" + 1 : "wrong");
        static const char *empty = 1 ? (const char *)0 : "wrong";
        int main(void) {
            return element != &rows[1].values[3] || *element != 67 || name[0] != 'f' ||
                   end - rows != 2 || last != element || field != (char *)element || suffix[0] != 'i' ||
                   choice[0] != 'o' || empty != 0 ||
                   (char *)element - (char *)rows != sizeof(Row) + offsetof(Row, values[3]);
        }
    """

    out["flexible_array"] = """
        #include <stdio.h>
        #include <stdlib.h>
        typedef struct Entry {
            char tag;
            struct Entry *forward[];
        } Entry;
        struct Matrix { char tag; int values[][2]; };
        int main(void) {
            Entry a = { 'x' };
            Entry *b = malloc(sizeof(Entry) + 2 * sizeof(Entry *));
            b->forward[1] = &a;
            struct Matrix *m = malloc(sizeof(struct Matrix) + 2 * sizeof(int));
            m->values[0][1] = 123;
            printf("%lu %lu %c %d\\n", (unsigned long)sizeof(*b),
                   (unsigned long)sizeof(*m), b->forward[1]->tag, m->values[0][1]);
            free(m);
            free(b);
            return 0;
        }
    """

    out["compound_literals"] = """
        #include <stdio.h>
        typedef struct Point { long x, y; } Point;
        static Point *origin = &(Point){ .y = 7 };
        static int *file_arrays[] = { (int[]){3, 5}, (int[2]){11, 13} };
        static Point make_point(long n) { return (Point){ n, n + 1 }; }
        int main(void) {
            Point p = make_point(20);
            int *a = (int[]){ [2] = 9, (1, 4) };
            int *i = &(int){ 12 };
            int k = 1;
            size_t n = sizeof (int[]){ k++, k + 1 };
            printf("%ld %ld %ld %d %d %d %d %d %zu\\n",
                   p.x, (Point){ p.y, 0 }.x, origin->y, file_arrays[0][1] + file_arrays[1][0],
                   a[0], a[2], a[3], *i + k, n);
            return 0;
        }
    """

    out["declaration_attributes"] = """
        #include <stdio.h>
        #include <stdint.h>
        #define PACKED(decl) decl __attribute__((__packed__))
        PACKED(typedef struct { char tag; unsigned long value; }) Record;
        struct __attribute__((aligned(16))) Aligned { char tag; int value; };
        struct Field { char tag; int value __attribute__((packed)); };
        struct AlignedMembers { char tag; char __attribute__((aligned(8))) left[2], right; };
        typedef __attribute__((aligned(1))) unsigned int U32;
        static char global_pad[3];
        static char global __attribute__((aligned(16))) = 17;
        static int f(int n, int spare __attribute__((unused))) __attribute__((unused));
        static inline __attribute__((unused)) int f(int n, int spare) { return n + 1; }
        int main(void) {
            Record r = { .tag = 'x', .value = 0x1234 };
            struct Aligned a = { 'y', 3 };
            struct Field field = { 'z', 11 };
            struct AlignedMembers members;
            U32 spare[3] __attribute__((__unused__));
            char lead[3] = { 't' };
            __attribute__((aligned(16))) char aligned[3] = { 'x' };
            __attribute__((aligned(16))) static const char group[3] = { 's' };
            global_pad[2] = lead[0];
            printf("%zu/%td %zu/%zu %zu/%td %zu %lu %d %d\\n",
                   sizeof(r), (char *)&r.value - (char *)&r, sizeof(a), (size_t)((uintptr_t)&a % 16),
                   sizeof(field), (char *)&field.value - (char *)&field, _Alignof(U32),
                   r.value, a.value, f(field.value, 0));
            printf("%zu %zu %zu %d\\n", (size_t)((uintptr_t)&global % 16),
                   (size_t)((uintptr_t)aligned % 16), (size_t)((uintptr_t)group % 16),
                   global_pad[2] + aligned[0] + group[0] + global);
            printf("%zu %td %td\\n", sizeof(members), members.left - (char *)&members,
                   &members.right - (char *)&members);
            return 0;
        }
    """

    out["bit_fields"] = """
        #include <stdio.h>
        struct Bits { char pre; unsigned : 3; _Bool yes : 1; signed n : 5;
                      unsigned : 0; unsigned u : 6; char post; };
        struct __attribute__((packed)) Wide { unsigned a : 3; unsigned long b : 64; char c; };
        union Word { unsigned bit : 3; unsigned raw; };
        static struct Bits g = { .pre = 'g', .yes = 7, .n = -13, .u = 22, .post = 'h' };
        static struct Wide large = { 7, 0xabcdef0123456789UL, 'A' };
        int main(void) {
            struct Bits x = { 'x', 1, -3, 10, 'y' };
            int n = ++x.n;
            x.u += 7;
            x.yes = 4;
            large.b ^= 0x1000000000000001UL;
            union Word w = { .raw = 0xff };
            int changed = (w.bit = x.u);
            printf("%zu/%zu %td %d %d %d %c %d\\n", sizeof(x), _Alignof(struct Bits),
                   (char *)&x.post - (char *)&x, x.yes, n, x.u, x.post, changed);
            printf("%d %d %u %u %zu %u %lx %c\\n",
                   g.yes, g.n, g.u, w.raw, sizeof(large), large.a, large.b, large.c);
            return 0;
        }
    """

    out["gnu_dispatch"] = """
        #include <stdio.h>
        static int run(int n) {
            static const void *const targets[] = {
                [0 ... 7] = &&common, [2 ... 4] = &&twice, [3] = &&thrice
            };
            const int bias = n + 4;
            int total = 0;
            void *entry = &&dispatch;
            goto *entry;
        common:
            total += bias;
            goto dispatch;
        twice:
            total += 2 * bias;
            goto dispatch;
        thrice:
            total += 3 * bias;
        dispatch:
            if (n >= 0) goto *targets[n--];
            return total + sizeof &&dispatch;
        }
        static int table[] = { [1 ... 5] = 9, [3] = 0, [6] = 17 };
        int main(void) {
            int a[] = { [2 ... 5] = 7, 11 };
            int rows[3][2] = { [1 ... 2] = {13, 17} };
            printf("%d %d %d %d %d %d %d\\n", run(7), a[0], a[2] + a[5], a[6],
                   rows[1][0] + rows[2][1], table[3], table[6]);
            return 0;
        }
    """

    out["stdint_constants"] = """
        #include <stdint.h>
        #include <stdio.h>
        #if UINT32_C(0x80000000) != 2147483648
        #error fixed-width literal failed preprocessing
        #endif
        #if !defined(UINTPTR_MAX) || INTPTR_MAX < INT64_MAX || INTPTR_MIN > INT64_MIN
        #error incorrect pointer-width limits on this target
        #endif
        static int8_t c[] = { INT8_C(-1), INT8_C(127) };
        int main(void) {
            printf("%zu %zu %zu %lx %d\\n", sizeof(INT8_C(1)), sizeof(UINT32_C(0xffffffff)),
                   sizeof(INT64_C(1)), (unsigned long)UINT64_C(0xfedcba9876543210), c[0] + c[1]);
            return 0;
        }
    """

    out["assert_and_function_name"] = """
        #include <assert.h>
        #include <stdio.h>
        static int checked(void) {
            int n = 0;
            assert(++n == 1);
            printf("%s %zu %d\\n", __FUNCTION__, sizeof(__func__), n);
            return n;
        }
        #define NDEBUG
        #include <assert.h>
        int main(void) {
            int n = checked();
            assert(++n == 2);
            printf("%s %d\\n", __func__, n);
            return 0;
        }
    """

    out["function_typedefs"] = """
        #include <stdio.h>
        typedef int (Binary)(int, int), Other(int, int), Pair[2];
        static Binary plus;
        static int (plus)(int, int);
        static int plus(int a, int b) { return a + b; }
        static int apply(Binary (first), Other *((second))) {
            return first(2, 3) + second(5, 7);
        }
        int main(void) {
            Binary *fn = plus;
            Pair data = { 10, 15 };
            printf("%d %d\\n", apply(fn, plus), plus(data[0], data[1]));
            return 0;
        }
    """

    out["aggregate_brace_elision"] = r"""
        #include <stdio.h>
        struct Entry { char name[4]; int id; };
        static struct Entry items[] = { "ab", 7, "cd", 9 };
        static int grid[][2] = { 1, 2, 3 };
        int main(void) {
            int local[][2] = { 4, 5, 6 };
            struct Entry original = { "hi", 11 };
            struct Entry copied[] = { original, "lo", 13 };
            struct { long reference[3]; int extra; } empty = { 0 };
            printf("%zu %s %d %d %d %zu %d %zu %s %d %ld\n",
                   sizeof(items), items[1].name, items[1].id, grid[1][0], grid[1][1],
                   sizeof(local), local[1][0], sizeof(copied), copied[0].name, copied[1].id,
                   empty.reference[2]);
            return 0;
        }
    """

    out["nested_initializer_designators"] = r"""
        #include <stdio.h>
        struct Cell { int first, second; };
        struct Grid {
            union { struct Cell cells[3]; int raw[6]; } data;
            int tail;
        };
        static struct Grid global = { .data.cells[2].first = 11, 12, 13 };
        int main(void) {
            struct Grid stack[] = {
                [1].data.cells[2].first = 21, 22, 23,
                { .data.cells[1].second = 31, .tail = 33 }
            };
            printf("%d %d %d %d %d %d %zu %d %d\n", global.data.cells[2].first,
                   global.data.cells[2].second, global.tail,
                   stack[1].data.cells[2].first, stack[1].data.cells[2].second, stack[1].tail,
                   sizeof(stack) / sizeof(stack[0]), stack[2].data.cells[1].second, stack[2].tail);
            return 0;
        }
    """

    out["anonymous_members"] = """
        #include <stdio.h>
        typedef struct Entry {
            char lead;
            union {
                unsigned long number;
                struct { unsigned bits : 5; unsigned short high; };
            };
            char tail;
        } Entry;
        static Entry saved = { .lead = 'g', .bits = 5, .high = 310, .tail = 'h' };
        int main(void) {
            Entry a = { 'x', { 42 }, 'y' };
            Entry b = { .bits = 7, .high = 200, .tail = 'z' };
            Entry *p = &a;
            p->number += 1;
            ++b.high;
            printf("%zu/%zu %td %lu %u %u %u %u %c\\n",
                   sizeof(a), _Alignof(Entry), (char *)&a.high - (char *)&a,
                   p->number, b.bits, b.high, saved.bits, saved.high, saved.tail);
            return 0;
        }
    """

    out["large_header_prototypes"] = "\n".join(
        [f"int slot{i}(int);" for i in range(1400)] +
        ["int (*dispatch)(int) = slot1399;",
         "int slot1399(int n) { return n + 4; }",
         "int main(void) { return dispatch(38) != 42; }"])

    out["large_records"] = "\n".join(
        [f"struct Type{i} {{ int field; }};" for i in range(300)] +
        ["struct Wide {", *(f"  int member{i};" for i in range(150)), "};",
         "struct Wide data = { .member149 = 9 };",
         "int main(void) { struct Type299 last = {33};",
         "return last.field + data.member149 != 42 || sizeof(data) != 600; }"])

    out["cast_addresses_in_initializers"] = """
        #include <stdio.h>
        static int values[] = {7, 8, 9};
        static void *middle = (void *)&values[1];
        static const int *const first = (const int *)(void *)values;
        static const char *text = (const char *)"abc";
        static int *zero = (int *)0;
        int main(void) {
            printf("%d %d %c %d\\n", *(int *)middle, *first, text[1], zero == 0);
            return 0;
        }
    """

    out["offsetof_designators"] = """
        #include <stddef.h>
        #include <stdio.h>
        struct Entry { char lead; unsigned short n; };
        struct Table { int tag; union { struct Entry entry[2]; char raw[8]; }; };
        enum { Offset = offsetof(struct Table, entry[1].n) };
        static size_t stored = offsetof(struct Table, raw[3]);
        int main(void) {
            printf("%d %zu %zu\\n", Offset, stored, offsetof(struct Table, entry));
            return 0;
        }
    """

    out["many_function_signatures"] = "\n".join(
        ["#include <stdio.h>"]
        + [f"struct Record{i} {{ int value; }}; typedef int (*Callback{i})(struct Record{i} *);"
           for i in range(300)]
        + ["int read(struct Record299 *record) { return record->value; }",
           "int main(void) { struct Record299 record = {42}; Callback299 fn = read;",
           'printf("%d\\n", fn(&record)); return 0; }'])

    out["many_function_definitions"] = "\n".join(
        ["#include <stdio.h>"]
        + [f"static inline int value{i}(void) {{ return {i}; }}" for i in range(1100)]
        + ['int main(void) { printf("%d\\n", value0() + value1099()); return 0; }'])

    out["zero_prefixed_octal_escape"] = r"""
        #include <stdio.h>
        int main(void) {
            unsigned char bytes[] = "\0012\000\0377";
            printf("%d %d %d %d %d %d %zu\n", '\0', '\001', '\077', bytes[0],
                   bytes[2], bytes[3], sizeof(bytes));
            return 0;
        }
    """

    out["pointer_to_function_pointer"] = r"""
        #include <stdio.h>
        typedef int (*Callback)(int);
        int inc(int n) { return n + 1; }
        int dec(int n) { return n - 1; }
        int main(void) {
            Callback callback = inc;
            Callback *slot = &callback;
            Callback loaded = *slot;
            printf("%d %d\n", loaded(41), (*slot)(8));
            (*slot) = dec;
            printf("%d %d\n", (*slot)(8), loaded(8));
            return 0;
        }
    """

    out["compiler_type_macros_and_bool_typedef"] = r"""
        #include <stdio.h>
        typedef __SIZE_TYPE__ Size;
        typedef __PTRDIFF_TYPE__ Difference;
        typedef __UINTPTR_TYPE__ Address;
        typedef __INTPTR_TYPE__ SignedAddress;
        typedef _Bool bool;
        struct Flags { ; bool on; ; };
        int main(void) {
            struct Flags flags = {23};
            printf("%zu %zu %d %d %d\n", sizeof(Size), sizeof(Address),
                   (Difference)-1 < 0, (SignedAddress)-1 < 0, flags.on);
            return 0;
        }
    """

    out["escaped_backtick"] = r"""
        #include <stdio.h>
        int main(void) {
            printf("%d %d\n", '\`', "\`"[0]);
            return 0;
        }
    """

    out["universal_string_escapes"] = r"""
        #include <stdio.h>
        #define GLYPH "\u25EF"
        int main(void) {
            char bytes[] = GLYPH "\u00A2" "\U0001F600";
            puts(bytes);
            printf("%zu\n", sizeof(bytes));
            return 0;
        }
    """

    out["sizeof_constant_operands"] = r"""
        #include <stdio.h>
        static unsigned short numbers[] = {7, 8, 9};
        extern long returns_long(void);
        enum { count = sizeof numbers / sizeof((numbers)[0]) };
        static int packed_bytes = sizeof(returns_long()) + sizeof("a" "bc");
        int main(void) {
            printf("%d %d %zu %zu\n", count, packed_bytes, sizeof(("abc")), sizeof "abc"[0]);
            return 0;
        }
    """

    out["constant_conditional_precedence"] = r"""
        #include <stdio.h>
        typedef char size_check[(sizeof(long) >= sizeof(int)) ? 1 : -1];
        enum {
            precedence = 1 | 2 & 4 ^ 8,
            logic = (0 || 9 && 2) ? 2 * 4 + 1 : 7,
            unsigned_compare = -1 < 1u,
            nested = 0 ? 2 : 1 ? 3 : 4
        };
        static unsigned word = (1 ? -1 : 0u) >> 30;
        int main(void) {
            printf("%zu %d %d %d %d %u\n", sizeof(size_check), precedence,
                   logic, unsigned_compare, nested, word);
            return 0;
        }
    """

    out["classify_floating_values"] = r"""
        #include <math.h>
        #include <stdio.h>
        static float special[] = { INFINITY, -INFINITY, NAN };
        int main(void) {
            volatile double zero = 0.0;
            double values[] = { -1.0 / zero, zero / zero, 3.0 };
            int i = 0;
            int inf = !!isinf(values[i++]);
            printf("%d %d %d %d %d %d\n", inf, !!isnan(values[1]),
                   !!isnan(values[0]), !!isinf(values[1]), !!isinf((float)values[2]), i);
            printf("%d %d %d\n", !!signbit(values[0]), !!signbit(-0.0f), !!signbit(zero));
            printf("%d %d %d %zu\n", !!isinf(special[0]), !!signbit(special[1]),
                   !!isnan(special[2]), sizeof(NAN));
            return 0;
        }
    """

    out["parameter_hides_typedef"] = r"""
        #include <stdio.h>
        typedef char buffer[32];
        static int f(int *buffer) {
            buffer++;
            return (buffer && *buffer) ? *buffer : 0;
        }
        int main(void) {
            int values[] = {41, 42};
            printf("%d %zu\n", f(values), sizeof(buffer));
            return 0;
        }
    """

    out["assignment_in_grouped_ternary"] = r"""
        #include <stdio.h>
        static int value = 1;
        static int *pointer(void) { return &value; }
        int main(void) {
            int result = value ? (*(&value) = value + 1, *(&value) < 6) : 7;
            (*pointer()) = value + 2;
            printf("%d %d\n", result, value);
            return 0;
        }
    """

    out["nested_lvalues"] = """
        #include <stdio.h>
        int main(void) {
            int a[] = {4, 7};
            int *p = a;
            int first = (*(p))++;
            int second = (((*p)))++;
            int *q = &((a[1]));
            (*(int *)((void *)q))++;
            --*(q);
            printf("%d %d %d %d %zu\\n", first, second, *p, *q, sizeof((*p + 1)));
            return 0;
        }
    """

    # C1: >128 simultaneously-live flip-flops in a loop.  The liveness bitsets
    # were only 128 bits wide while MAX_LOCALS is 512, so slot >=128 indexed
    # one word past the end and corrupted the neighbouring basic block.
    n = 200
    lines = ["#include <stdio.h>", "int main(void) {", "  volatile int sink = 0;"]
    for i in range(n):
        lines.append("  int v%d = %d;" % (i, i))
    lines.append("  for (int r = 0; r < 5; r++) {")
    for i in range(n):
        lines.append("    v%d = v%d * 2 + r;" % (i, i))
    lines.append("  }")
    for i in range(n):
        lines.append("    sink += v%d;" % i)
    lines.append('  printf("%d\\n", sink); return 0; }')
    out["flipflops_200"] = "\n".join(lines)

    # C5: sizeof's operand used to be rolled back only at node_count, leaving
    # s_var_wire[] pointing at a node id the next emit_node() reused.
    out["sizeof_side_effect"] = (
        "#include <stdio.h>\n"
        "int main(void){ int a[4]; int i = 0;\n"
        '  printf("%u %d\\n", (unsigned)sizeof(a[i++]), i);\n'
        "  char c[8]; int j = 0;\n"
        '  printf("%u %d\\n", (unsigned)sizeof(c[j++]), j);\n'
        "  int k = 5;\n"
        '  printf("%u %d\\n", (unsigned)sizeof(*&k), k);\n'
        '  printf("%u %u %d\\n", (unsigned)sizeof(k++ << (2 + 3)), (unsigned)sizeof((a)), k);\n'
        "  return 0; }")

    # C7: a variadic self-tail-call passes more than 16 arguments.
    out["vartail_24"] = (
        "#include <stdio.h>\n"
        "static int depth;\n"
        "int walk(const char *fmt, ...) {\n"
        "    depth++;\n"
        "    if (depth > 3) { printf(fmt, 1,2,3,4,5,6,7,8,9,10,11,12,"
        "13,14,15,16,17,18,19,20,21,22,23,24); return depth; }\n"
        "    return walk(fmt, 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,"
        "17,18,19,20,21,22,23,24);\n"
        "}\n"
        'int main(void){ depth = 0; printf("r=%d\\n", walk("x")); return 0; }')

    # C7: a self-tail-call whose arguments spill past the register file used to
    # crash (SIGBUS) on every backend, because OP_CORE_TAIL lowers to a bare `b`
    # and never releases the outgoing stack area OP_ARG reserved.  The tail
    # optimization now declines these, so this must simply produce clang's answer.
    out["tail_12_args"] = (
        "#include <stdio.h>\n"
        "static int d;\n"
        "int f(int a,int b,int c,int e,int g,int h,int i,int j,int k,int l,int m,int n) {\n"
        "    d++;\n"
        "    if (d > 3) return a+b+c+e+g+h+i+j+k+l+m+n;\n"
        "    return f(a,b,c,e,g,h,i,j,k,l,m,n);\n"
        "}\n"
        'int main(void){ d=0; printf("%d\\n", f(1,2,3,4,5,6,7,8,9,10,11,12)); return 0; }')

    # ...and the same shape without the tail optimization (control case).
    out["rec_12_args"] = (
        "#include <stdio.h>\n"
        "static int d;\n"
        "int f(int a,int b,int c,int e,int g,int h,int i,int j,int k,int l,int m,int n) {\n"
        "    d++;\n"
        "    if (d > 3) return a+b+c+e+g+h+i+j+k+l+m+n;\n"
        "    return f(a,b,c,e,g,h,i,j,k,l,m,n) + 0;\n"
        "}\n"
        'int main(void){ d=0; printf("%d\\n", f(1,2,3,4,5,6,7,8,9,10,11,12)); return 0; }')

    # C9: deep-but-legal nesting must still compile and run.
    for d in (8, 20, 30):
        s = ["#include <stdio.h>", "int main(void){ volatile int x=0;"]
        for i in range(d):
            s.append("  " * i + "for (int i%d=0;i%d<1;i%d++) {" % (i, i, i))
        s.append("  " * d + "x++;")
        for i in range(d - 1, -1, -1):
            s.append("  " * i + "}")
        s.append('  printf("%d\\n", x); return 0;}')
        out["nest_%d" % d] = "\n".join(s)

    # Legal array initializers must keep working after C3/C4.
    out["legal_inits"] = (
        "#include <stdio.h>\n"
        "int g[3] = {1,2,3};\n"
        "int m[2][3] = {{1,2,3},{4,5,6}};\n"
        "int u[] = {7,8,9,10};\n"
        "int d[4] = {[0]=11,[3]=14};\n"
        "struct P { int a, b; } sp = {5,6};\n"
        "int main(void){\n"
        '  printf("%d %d %d %d\\n", g[2], m[1][0], u[3], d[3]);\n'
        '  int lm[2][3] = {{1,2,3},{4,5,6}};\n'
        '  int ld[4] = {[0]=11,[3]=14};\n'
        '  printf("%d %d %d %d\\n", lm[1][0], lm[0][2], ld[0], ld[3]);\n'
        '  printf("%d %d\\n", sp.a, sp.b);\n'
        "  return 0; }")

    out["lseek_wide_offset"] = """
        #include <fcntl.h>
        #include <stdio.h>
        #include <unistd.h>
        int main(void) {
            int fd = open("lseek.tmp", O_CREAT | O_TRUNC | O_RDWR, 0600);
            if (fd < 0) return 1;
            off_t offset = 0x100000007LL;
            off_t position = lseek(fd, offset, SEEK_SET);
            off_t current = lseek(fd, 0, SEEK_CUR);
            close(fd);
            unlink("lseek.tmp");
            return position != offset || current != offset;
        }
    """

    out["alignof_types"] = """
        #include <stdalign.h>
        #include <stdio.h>
        typedef __attribute__((aligned(1))) unsigned short Unaligned;
        struct Slot { char tag; long data; };
        enum { SlotAlign = __alignof(struct Slot), SmallAlign = _Alignof(Unaligned) };
        int slots[alignof(void *)];
        static int value = __alignof__(int);
        int main(void) {
            printf("%d %d %zu %d %zu\\n", SlotAlign, SmallAlign, sizeof(slots),
                   value, alignof(struct Slot));
            return 0;
        }
    """

    out["aligned_typedef"] = """
        #include <stdint.h>
        #include <stdio.h>
        #define R_ALIGNED(x) __attribute__((aligned(x)))
        typedef R_ALIGNED(1) uint16_t uut16;
        typedef uint32_t uut32 R_ALIGNED(1);
        struct Record { char tag; uut16 words[4]; uut32 tail; };
        struct Pointer { char tag; uut16 *ptr; };
        static struct Record record = {0, {1, 2, 3, 0x3456}, 0x789abcde};
        int main(void) {
            printf("%zu %zu %u %u\\n", sizeof(record), sizeof(struct Pointer),
                   (unsigned)record.words[3], (unsigned)record.tail);
            return 0;
        }
    """

    # C2: a legal unspecified-parameter list (`int f()`) must still accept args.
    out["empty_param_list"] = (
        "#include <stdio.h>\n"
        "int add();\n"
        "int main(void){ printf(\"%d\\n\", add(1,2)); return 0; }\n"
        "int add(int a, int b){ return a + b; }")

    # C2: variadic callees take any number of args at or above the fixed count.
    out["legal_variadic"] = (
        "#include <stdio.h>\n"
        "int main(void){ printf(\"%d %d %d\\n\", 1, 2, 3); return 0; }")

    # strlen of a literal is folded; strlen of a variable must not be.
    out["strlen_literal_fold"] = (
        "#include <stdio.h>\n#include <string.h>\n"
        "int main(void){ const char *s = \"world!\"; "
        "printf(\"%d %d %d\\n\", (int)strlen(\"hello\"), (int)strlen(s), (int)strlen(\"\")); "
        "return 0; }")

    # Duff's device: case labels inside the loop body must survive flop
    # constant propagation (meet over predecessors is fragile there).
    out["duff_switch_loop"] = r"""
        #include <stdio.h>
        static int case_entry(int selector) {
            int sum = 0, i = 1;
            switch (selector) {
            case 0:
                for (i = 0; i < 4; i++) {
                    sum++;
                case 1:
                    sum += 2;
                }
            }
            return sum;
        }
        int main(void) { printf("%d %d\n", case_entry(0), case_entry(1)); return 0; }
    """

    # Nested switch with a case inside an if arm (kernel signal-frame shape).
    out["nested_switch_case_in_if"] = r"""
        #include <stdio.h>
        int nested(unsigned n) { switch (n) {
        case 1: switch (n) { case 1: return 5; default: return 6; }
        case 2: if (n > 4) { case 3: return 7; } else { default: return 9; }
        case -1: return 11; } }
        int main(void) { printf("%d %d %d %d %d\n", nested(1), nested(2), nested(3), nested(100), nested(~0u)); return 0; }
    """

    # A parameter name hides a typedef only inside the parameter's scope.
    out["param_hides_typedef"] = r"""
        #include <stdio.h>
        typedef char buffer[32];
        static int f(int *buffer) {
            buffer++;
            return (buffer && *buffer) ? *buffer : 0;
        }
        int main(void) {
            int values[] = {41, 42};
            printf("%d %zu\n", f(values), sizeof(buffer));
            return 0;
        }
    """

    # Pure-call reuse must never capture a value from the wrong ternary arm.
    out["pure_ternary_arms"] = r"""
        #include <stdio.h>
        static int state = 3;
        static __attribute__((always_inline,pure)) int get_state(void) { return state; }
        __attribute__((noinline)) int pick(int c) {
            return c ? get_state() : get_state();
        }
        int main(void) {
            printf("%d %d\n", pick(1), pick(0));
            state = 0;
            printf("%d %d\n", pick(1), pick(0));
            state = 9;
            printf("%d %d\n", pick(0), pick(1));
            return 0;
        }
    """

    # A store between statements invalidates any pure-call reuse.
    out["pure_state_change"] = r"""
        #include <stdio.h>
        static int state = 1;
        static __attribute__((always_inline,pure)) int get_state(void) { return state; }
        int main(void) {
            int c = 0;
            int x = c ? get_state() : get_state();
            printf("x=%d\n", x);
            state = 0;
            x = c ? get_state() : get_state();
            printf("x=%d\n", x);
            c = 1;
            x = c ? get_state() : get_state();
            printf("x=%d\n", x);
            state = 7;
            x = c ? get_state() : get_state();
            printf("x=%d\n", x);
            return 0;
        }
    """

    # A struct-by-value argument to a synth-inlined callee is an address
    # wire internally; binding it must copy the object, not store the
    # address.  Covered for a named local, a dereferenced pointer, and
    # a struct param forwarded to another by-value helper (the kernel
    # pgtable walk shape: p4d_pgtable(*p4d) -> p4d_val(p) / mask(p)).
    out["struct_by_value_inline"] = r"""
        #include <stdio.h>
        typedef union { unsigned long v; } entry_t;
        static inline unsigned long val(entry_t p) { return p.v; }
        static inline unsigned long maskf(entry_t p) {
            return (val(p) & 0x80UL) ? 0xfffffffffffff000UL : 0x0000fffffffff000UL;
        }
        static inline unsigned long pgtable(entry_t p) { return val(p) & maskf(p); }
        static unsigned long table[512];
        int main(void) {
            entry_t named; named.v = 0x12345087UL;
            printf("%lx %lx %lx\n", pgtable(named), val(named), maskf(named));
            table[511] = 0xabcdef000087UL;
            entry_t *ptr = &((entry_t *)table)[511];
            printf("%lx %lx\n", pgtable(*ptr), pgtable(*(&((entry_t *)table)[511])));
            return 0;
        }
    """

    # An asm-goto-only target block has no IR branch pointing at it (the
    # reference lives in an asm-section reloc), so unreachable pruning must
    # seed it as a root or the arm vanishes and the asm jumps to offset 0.
    out["asm_goto_label_arms"] = r"""
        #include <stdio.h>
        __attribute__((noinline)) int wrap(int v) {
            __asm__ goto("test %[x], %[x]\n\t"
                     "jz %l[no]\n\t"
                     "jmp %l[yes]\n\t"
                     : : [x] "r" (v) : : yes, no);
        yes:
            return 111;
        no:
            return 222;
        }
        __attribute__((noinline)) int wrap1(int v) {
            __asm__ goto("test %[x], %[x]\n\tjz %l[no]\n\t"
                     : : [x] "r" (v) : : no);
            return 333;
        no:
            return 444;
        }
        int main(void) {
            printf("%d %d %d %d\n", wrap(1), wrap(0), wrap1(5), wrap1(0));
            return 0;
        }
    """

    # Same, but with the asm-goto inside an always_inline helper whose
    # arms return values to the caller: flop-const propagation must see
    # the asm-goto edges or it folds the merge to the fallthrough arm's
    # constant and both paths behave identically.
    out["asm_goto_inline_arms"] = r"""
        #include <stdio.h>
        static unsigned char cap;
        static inline __attribute__((always_inline)) int has_it(void) {
            __asm__ goto("testb %[bitnum], %a[cap]\n\t"
                         "jnz %l[t_yes]\n\t"
                         "jmp %l[t_no]\n\t"
                         : : [bitnum] "i" (0x40), [cap] "i" (&cap) : : t_yes, t_no);
        t_yes:
            return 1;
        t_no:
            return 0;
        }
        __attribute__((noinline)) int sync_like(void) {
            if (has_it()) return 10;
            return 20;
        }
        int main(void) {
            cap = 0x40; printf("%d ", sync_like());
            cap = 0x00; printf("%d ", sync_like());
            cap = 0x80; printf("%d\n", sync_like());
            return 0;
        }
    """

    # Flop constant propagation must evaluate an FFLOP_RD wire at its
    # definition point, not against the slot state at a later consuming
    # write in the same block: `chg_nr = chg_idx; chg_idx = 0;` followed by
    # a loop bounded by chg_nr folded the bound to the *new* 0.
    out["flop_read_snapshot"] = r"""
        #include <stdio.h>
        static int arr[8] = {3,0,5,2,0,7,1,4};
        static int dummy[16];
        static __attribute__((noinline)) void extsort(int *a, int n) { (void)a; (void)n; }
        __attribute__((noinline)) int upd(int n) {
          unsigned int chg_idx = 0;
          for (unsigned int i = 0; i < (unsigned)n; i++) {
            if (arr[i]) { dummy[chg_idx] = i; chg_idx++; dummy[chg_idx] = i * 10; chg_idx++; }
          }
          unsigned int chg_nr = chg_idx;
          extsort(dummy, chg_nr);
          int sum = 0;
          for (chg_idx = 0; chg_idx < chg_nr; chg_idx++) {
            int cur = dummy[chg_idx];
            (void)cur;
            for (int k = 0; k < (int)(chg_idx % 3); k++) sum += dummy[k];
            sum += (int)chg_idx;
          }
          return sum + (int)chg_nr;
        }
        int main(void) { printf("%d\n", upd(8)); return 0; }
    """

    # __builtin_constant_p of a ternary whose condition is constant and
    # whose selected arm is constant must itself fold (the cpu_has shape:
    # `__builtin_constant_p(bit) && REQUIRED_MASK_BIT_SET(bit) ? 1 :
    # test_cpu_cap(...)`), even though the unselected arm calls a function.
    out["builtin_constant_p_fold"] = r"""
        #include <stdio.h>
        static int calls;
        static int slow(int x) { calls++; return x; }
        int main(void) {
            int v = __builtin_constant_p(
                (__builtin_constant_p(0) &&
                 (((0 >> 5) == 0) && (1UL << (0 & 31) & 0x7008169UL)) ? 1 : slow(0)))
                ? 111 : slow(0);
            printf("%d %d\n", v, calls);
            return 0;
        }
    """

    # %a[cap] on a register-valued "i" operand must dereference the
    # staged address register (GCC substitutes the address textually,
    # yielding a memory operand); encoding it as the register itself
    # tested the low byte of the address instead of the capability byte.
    out["asm_goto_percent_a"] = r"""
        #include <stdio.h>
        static unsigned char cap;
        __attribute__((noinline)) int wrap(void) {
            __asm__ goto("testb %[bitnum], %a[cap]\n\t"
                         "jnz %l[yes]\n\t"
                         "jmp %l[no]\n\t"
                         : : [bitnum] "i" (0x40), [cap] "i" (&cap) : : yes, no);
        yes:
            return 111;
        no:
            return 222;
        }
        int main(void) {
            cap = 0x40; printf("%d ", wrap());
            cap = 0x00; printf("%d ", wrap());
            cap = 0x80; printf("%d\n", wrap());
            return 0;
        }
    """
    # CONST - 0 must keep CONST: the synth identity fold for OP_SUB with a
    # zero RHS returned the RHS wire when the LHS was also constant
    # (`16384 - 0` folded to 0), which dropped THREAD_SIZE from
    # task_pt_regs() and put every thread stack one allocation low.
    out["const_sub_zero"] = r"""
        #include <stdio.h>
        static unsigned long f1(unsigned long x) { x += 16384 - 0; return x; }
        static unsigned long f2(unsigned long x) { return x + (5 - 0); }
        static unsigned long f3(unsigned long x) { unsigned long y = 977 - 0; return x + y; }
        static long f4(long x) { x -= 0 - 977; return x; }
        static unsigned long f5(unsigned long x) { x += 0 - 0; return x; }
        int main(void) {
            printf("%lu %lu %lu %ld %lu", f1(1UL), f2(2UL), f3(3UL), f4(4L), f5(5UL));
            return 0;
        }
    """

    # Branching ternary: the false arm must be coerced to the COMMON type,
    # not the true arm's type.  With a 32-bit true arm (memory-load based
    # IA32_PAGE_OFFSET shape) and a 64-bit false arm, the false arm was
    # truncated to 32 bits (DEFAULT_MAP_WINDOW lost its high bits, which
    # put the exec stack at 0xfffff000 instead of 0x7ffffffff000).
    out["ternary_common_type"] = r"""
        #include <stdio.h>
        struct task { unsigned int flags; unsigned int personality; };
        static struct task cur;
        static int testf(int bit) { return (cur.flags >> bit) & 1; }
        #define TASK_SIZE_LOW (testf(29) ? ((cur.personality & 0x08000000) ? 0xc0000000 : 0xFFFFe000) : ((1UL << 47) - 4096UL))
        int main(void) {
            cur.flags = 0; cur.personality = 0;
            printf("%lu ", TASK_SIZE_LOW);
            cur.flags = (1u << 29);
            printf("%lu ", TASK_SIZE_LOW);
            cur.personality = 0x08000000;
            printf("%lu", TASK_SIZE_LOW);
            return 0;
        }
    """


    # __transparent_union__ parameters are passed as the member value
    # (SysV), not by reference: the callee must not dereference the
    # incoming register as a copy.  release_pages_arg is the kernel's
    # transparent union; dereferencing it indexed the page array from
    # its first element's value.
    out["transparent_union_param"] = r"""
        #include <stdio.h>
        typedef union { int **pages; int *raw; } iarg __attribute__((__transparent_union__));
        static int total(iarg a, int n) {
            int s = 0;
            for (int i = 0; i < n; i++) s += *a.pages[i];
            return s;
        }
        int main(void) {
            int x = 10, y = 20, z = 30;
            int *arr[3] = {&x, &y, &z};
            iarg u = { .pages = arr };
            printf("%d %d", total(arr, 3), total(u, 2));
            return 0;
        }
    """

    # __cleanup__ on a for-init variable (the scoped_guard shape) must run
    # on loop fallthrough exit, not only on return: device_links_check_
    # suppliers leaked fwnode_link_lock on the fallthrough path and the
    # second probe deadlocked.
    out["for_cleanup_fallthrough"] = r"""
        #include <stdio.h>
        static int depth;
        static void myunlock(int **p) { (void)p; depth--; }
        static int *acquire(void) { depth++; return (int *)1; }
        static int test_loop(int early) {
            for (int *g __attribute__((cleanup(myunlock))) = acquire(); g; ) {
                if (early) return depth;
                break;
            }
            return depth;
        }
        int main(void) {
            int a = test_loop(0);
            int b = test_loop(1);
            printf("%d %d %d", a, b, depth);
            return 0;
        }
    """
    # sizeof(*array) on an array of function pointers is sizeof(the function
    # pointer), not 1: dereferencing the decayed pointer-to-function-pointer
    # must not be mistaken for dereferencing a function pointer designator.
    out["sizeof_array_of_fnptr"] = r"""
        #include <stdio.h>
        typedef int (*Task)(int);
        static int inc(int x) { return x + 1; }
        static int dec(int x) { return x - 1; }
        int main(void) {
            Task tasks[] = { inc, dec };
            printf("%zu %zu %zu %zu", sizeof(tasks), sizeof(*tasks),
                   sizeof(tasks[0]), sizeof(tasks) / sizeof(*tasks));
            return 0;
        }
    """
    return out


# --------------------------------------------------------------------------
# Invalid programs: must be rejected with the right diagnostic.
# --------------------------------------------------------------------------
def negative_cases():
    """name -> (source, substring the diagnostic must contain)"""
    out = {}
    out["unsupported_inline_assembly"] = (
        'int main(void) { __asm__("arbitrary instruction"); return 0; }',
        "unsupported inline assembly")

    # C2: too few / too many arguments against a real prototype.
    out["arity_too_few"] = (
        "int add(int a, int b){ return a+b; }\n"
        "int main(void){ return add(1); }\n",
        "expects 2 argument(s), got 1")
    out["arity_too_many"] = (
        "int add(int a, int b){ return a+b; }\n"
        "int main(void){ return add(1,2,3); }\n",
        "expects 2 argument(s), got 3")
    out["arity_extern"] = (
        "void *memset(void *, int, unsigned long);\n"
        "int main(void){ memset(0, 1); return 0; }\n",
        "expects 3 argument(s), got 2")
    out["arity_indirect"] = (
        "int f(int a, int b){ return a+b; }\n"
        "int main(void){ int (*fp)(int,int) = f; return fp(1); }\n",
        "indirect call")
    out["arity_variadic_low"] = (
        "int printf(const char *, ...);\n"
        "int main(void){ printf(); return 0; }\n",
        "at least 1 argument")

    # C3: global array / designator initializers that run past the object.
    out["glob_excess"] = ("int g[2] = {1,2,3};\nint main(void){return 0;}\n",
                          "excess elements in array initializer")
    out["glob_designator"] = ("int g[2] = {[100] = 1};\nint main(void){return 0;}\n",
                              "excess elements in array initializer")
    out["glob_neg_designator"] = ("int g[2] = {[-1] = 1};\nint main(void){return 0;}\n",
                                  "negative array designator")
    out["nested_out_of_bounds_designator"] = (
        "struct { int a[2]; } g = { .a[2] = 5 }; int main(void) { return 0; }",
        "excess elements in array initializer")

    # C4: local 2-D row initializers that run past the outer array.
    out["local_row_excess"] = (
        "int main(void){ int a[2][3] = {{1},{2},{3}}; return a[1][0]; }\n",
        "excess elements in array initializer")
    out["local_struct_row_excess"] = (
        "typedef struct { int a, b; } P;\n"
        "int main(void){ P p[2] = {{1,2},{3,4},{5,6}}; return p[0].a; }\n",
        "excess elements in array initializer")

    # C6: an array whose byte size wraps uint32_t.
    out["type_too_large"] = ("int big[0x40000000];\nint main(void){return 0;}\n",
                             "type is too large")

    # C8: reject a parameter list that exceeds the argument index range.
    params = ", ".join("int p%d" % i for i in range(128))
    out["too_many_params"] = (
        "int f(%s){ return p0; }\nint main(void){ return 0; }\n" % params,
        "too many parameters")

    # C9: a 33rd nested loop overruns the break/continue stack.
    def nest(d):
        s = ["int main(void){ volatile int x=0;"]
        for i in range(d):
            s.append("  " * i + "for (int i%d=0;i%d<1;i%d++) {" % (i, i, i))
        s.append("  " * d + "x++;")
        for i in range(d - 1, -1, -1):
            s.append("  " * i + "}")
        s.append("return x;}")
        return "\n".join(s) + "\n"
    out["nest_33"] = (nest(33), "nested loops/switches exceed 32")
    out["nest_40"] = (nest(40), "nested loops/switches exceed 32")

    # C10: directives that used to be silently swallowed.
    out["hash_error"] = (
        "#include <stdio.h>\n#error this build must fail\nint main(void){return 0;}\n",
        "#error this build must fail")
    out["hash_error_dead"] = (
        "#if 0\n#error should not fire\n#endif\nint main(void){return 0;}\n",
        None)  # must COMPILE: a #error in a dead branch stays dead
    out["unknown_directive"] = (
        "#frobnicate 1\nint main(void){return 0;}\n",
        "unknown preprocessing directive '#frobnicate'")
    out["include_no_form"] = (
        '#include SOMETHING\nint main(void){return 0;}\n',
        "#include expects")
    deep_if = "#if 1\n" * 300 + "#endif\n" * 300 + "int main(void){return 0;}\n"
    out["deep_if"] = (deep_if, "nested #if exceeds")

    # ...but the directives we deliberately ignore must keep working.
    out["pragma_once_ok"] = (
        "#pragma once\n#line 5\n#warning whatever\n"
        "int main(void){return 0;}\n",
        None)
    out["null_directive_ok"] = ("#\nint main(void){return 0;}\n", None)

    # Zero-malloc mode: an expansion beyond the static scratch slice is a clear
    # diagnostic, not a heap allocation. --grow-buffers accepts the same input.
    out["macro_expansion_overflow"] = (
        "#define REPEAT(x) " + "x " * 17 + "\n"
        'const char *s = REPEAT("' + "a" * 3000 + '");\n'
        "int main(void){return 0;}\n",
        "static capacity")
    return out


# --------------------------------------------------------------------------
# Diagnostic line numbers (LN)
# --------------------------------------------------------------------------
def line_number_cases():
    """(name, source, expected 1-based line of the BADTOKEN)"""
    open("/tmp/cf_hdr.h", "w").write("int a;\nint b;\n")
    open("/tmp/cf_hdr2.h", "w").write("int c;\n#include \"/tmp/cf_hdr.h\"\nint d;\n")
    return [
        ("plain", ["int main(void){ return BADTOKEN; }"]),
        ("stdio", ["#include <stdio.h>", "int main(void){ return BADTOKEN; }"]),
        ("blank", ["#include <stdio.h>", "",
                   "int main(void){ return BADTOKEN; }"]),
        ("local_hdr", ['#include "/tmp/cf_hdr.h"',
                       "int main(void){ return BADTOKEN; }"]),
        ("two_hdrs", ['#include "/tmp/cf_hdr.h"', '#include "/tmp/cf_hdr.h"',
                      "int main(void){ return BADTOKEN; }"]),
        ("nested_hdr", ['#include "/tmp/cf_hdr2.h"',
                        "int main(void){ return BADTOKEN; }"]),
        ("multiline_macro", ["#define F(a,b) \\", "  ((a)+(b))",
                             "int main(void){ return F(1,BADTOKEN); }"]),
        ("dead_region", ["#include <stdio.h>", "#if 0", "int d1;", "#endif",
                         "int main(void){ return BADTOKEN; }"]),
        ("block_comment", ["#include <stdio.h>", "/* a", "b", "c */",
                           "int main(void){ return BADTOKEN; }"]),
        ("defines", ["#include <stdio.h>", "#define A 1", "#define B 2", "",
                     "int main(void){ return BADTOKEN; }"]),
    ]


# --------------------------------------------------------------------------
# --overflow-checks: signed overflow must trap (SIGTRAP), defined arithmetic
# (unsigned wrap, in-range results) must not.
# --------------------------------------------------------------------------
def overflow_cases():
    """(name, source, traps) -- traps means the process must die on SIGTRAP."""
    def binop(ty, a, b, op):
        return ("#include <stdio.h>\n"
                "int main(void) {\n"
                "    volatile %s x = %s, y = %s;\n"
                "    %s r = x %s y;\n"
                "    printf(\"%%lld\\n\", (long long)r);\n"
                "    return 0;\n"
                "}\n" % (ty, a, b, ty, op))

    def neg(ty, a):
        return ("#include <stdio.h>\n"
                "int main(void) {\n"
                "    volatile %s x = %s;\n"
                "    %s r = -x;\n"
                "    printf(\"%%lld\\n\", (long long)r);\n"
                "    return 0;\n"
                "}\n" % (ty, a, ty))

    def wide_shift(op, count_type, count, want):
        return (f"int main(void) {{ volatile unsigned x = 8; "
                f"volatile {count_type} n = {count}; "
                f"return ({op}) != {want}; }}\n")

    def incdec(ty, a, expr):
        return ("#include <stdio.h>\n"
                "int main(void) {\n"
                "    volatile %s x = %s;\n"
                "    %s;\n"
                "    printf(\"%%lld\\n\", (long long)x);\n"
                "    return 0;\n"
                "}\n" % (ty, a, expr))

    return [
        ("i32_add_max", binop("int", "2147483647", "1", "+"), True),
        ("i32_add_ok",  binop("int", "2147483646", "1", "+"), False),
        ("i32_sub_min", binop("int", "-2147483647 - 1", "1", "-"), True),
        ("i32_mul_max", binop("int", "2147483647", "2", "*"), True),
        ("i32_mul_ok",  binop("int", "-100000", "3", "*"), False),
        ("i32_neg_min", neg("int", "-2147483647 - 1"), True),
        ("i32_neg_ok",  neg("int", "2147483647"), False),
        ("i32_div_min_neg1", binop("int", "-2147483647 - 1", "-1", "/"), True),
        ("i32_mod_min_neg1", binop("int", "-2147483647 - 1", "-1", "%"), True),
        ("i32_div_ok",  binop("int", "-2147483648", "2", "/"), False),
        ("i64_div_min_neg1", binop("long long", "-9223372036854775807LL - 1", "-1", "/"), True),
        ("i64_mod_min_neg1", binop("long long", "-9223372036854775807LL - 1", "-1", "%"), True),
        ("i32_div_zero", binop("int", "1", "0", "/"), True),
        ("i32_mod_zero", binop("int", "1", "0", "%"), True),
        ("u32_div_zero", binop("unsigned", "1u", "0u", "/"), True),
        ("i32_shl_32",  binop("int", "1", "32", "<<"), True),
        ("i32_shl_31",  binop("int", "1", "31", "<<"), True),
        ("i32_shl_negative_lhs", binop("int", "-1", "1", "<<"), True),
        ("i32_shl_30_ok", binop("int", "1", "30", "<<"), False),
        ("i32_shl_large_lhs", binop("int", "1073741824", "2", "<<"), True),
        ("i32_shl_neg", binop("int", "1", "-1", "<<"), True),
        ("i64_shl_64",  binop("long long", "1LL", "64", "<<"), True),
        ("i64_shl_63",  binop("long long", "1LL", "63", "<<"), True),
        ("i64_shl_wrapped_zero", binop("long long", "4611686018427387904LL", "2", "<<"), True),
        ("i64_shl_zero_ok", binop("long long", "0", "63", "<<"), False),
        ("i64_shl_max_ok", binop("long long", "9223372036854775807LL", "0", "<<"), False),
        ("i32_shleq_negative", incdec("int", "-1", "x <<= 1"), True),
        ("i32_shr_negative_ok", binop("int", "-8", "1", ">>"), False),
        ("u32_shr_32",  binop("unsigned", "8u", "32u", ">>"), True),
        ("u32_shl_wide", wide_shift("x << n", "unsigned long long", "4294967296ULL", 8), True),
        ("u32_shr_wide_neg", wide_shift("x >> n", "long long", "-4294967296LL", 8), True),
        ("u32_shleq_wide", wide_shift("x <<= n", "unsigned long long", "4294967297ULL", 16), True),
        ("u32_shreq_wide_ok", wide_shift("x >>= n", "long long", "1LL", 4), False),
        ("i64_add_max", binop("long long", "9223372036854775807LL", "1", "+"), True),
        ("i64_sub_min", binop("long long", "-9223372036854775807LL - 1", "1", "-"), True),
        ("i64_mul_max", binop("long long", "9223372036854775807LL", "2", "*"), True),
        ("i64_mul_ok",  binop("long long", "1000000000LL", "1000000000LL", "*"), False),
        ("i64_neg_min", neg("long long", "-9223372036854775807LL - 1"), True),
        ("i32_postinc_max", incdec("int", "2147483647", "x++"), True),
        ("i32_preinc_max",  incdec("int", "2147483647", "++x"), True),
        ("i32_predec_min",  incdec("int", "-2147483647 - 1", "--x"), True),
        ("i32_preinc_ok",   incdec("int", "41", "++x"), False),
        ("i8_postinc_narrow", incdec("signed char", "127", "x++"), True),
        ("signed_cast_wide", "int main(void) { volatile long long x = 2147483648LL; return (int)x; }", True),
        ("signed_cast_lower", "int main(void) { volatile int x = -129; return (signed char)x; }", True),
        ("signed_cast_ok", "int main(void) { volatile int x = -128; return (signed char)x != -128; }", False),
        ("signed_init_wide", "int main(void) { volatile int x = 128; signed char y = x; return y; }", True),
        ("signed_store", "int main(void) { volatile int x = 128; volatile signed char y; y = x; return y; }", True),
        ("signed_field_store",
         "int main(void) { volatile int x = 4; struct { signed int n:3; } v; v.n = x; return v.n; }", True),
        ("signed_unsigned64",
         "int main(void) { volatile unsigned long long x = 9223372036854775808ULL; long long y = x; return y; }", True),
        ("signed_arg",
         "int check(short n) { return n; } int main(void) { volatile int x = 32768; return check(x); }", True),
        ("signed_return",
         "short narrow(int n) { return n; } int main(void) { volatile int x = -32769; return narrow(x); }", True),
        ("skipped_signed_checks", """
            enum { value = 0 && ((-1 << 1) || (int)2147483648LL || 1 / 0) };
            int main(void) {
                volatile int take = 0, x = -1;
                volatile long long y = 2147483648LL;
                return value || (take && ((x << 1) || (int)y));
            }""", False),
        ("unsigned_conversion_ok",
         "int main(void) { volatile int x = -1; unsigned char y = x; return y != 255; }", False),
        # unsigned wraps by definition: never a trap
        ("u32_shl_top_ok", wide_shift("x << n", "unsigned", "31u", 0), False),
        ("u32_add_wrap", binop("unsigned", "4294967295u", "1u", "+"), False),
        ("u64_add_wrap", binop("unsigned long long", "18446744073709551615ULL", "1ULL", "+"), False),
    ]


def memory_access_cases():
    return (
        ("volatile_global", "volatile int value; int main(void) { int x = value; (void)value; return x + value; }",
         ["MEM_LD", "MEM_LD", "MEM_LD"]),
        ("volatile_local", "int main(void) { volatile int value = 1; value = 3; return value - 3; }",
         ["MEM_ST", "MEM_ST", "MEM_LD"]),
        ("volatile_pointer_layers", """
            typedef volatile int Element;
            static int value;
            int main(void) {
                Element *volatile p = &value;
                Element *volatile *pp = &p;
                (void)(*(*pp));
                (void)&(*p);
                return 0;
            }
        """, ["MEM_ST", "MEM_LD", "MEM_LD", "MEM_LD"]),
        ("volatile_qualified_member", """
            struct Pair { int x, y; };
            volatile struct Pair pair;
            int main(void) { pair.x = 2; (void)pair.x; (void)pair.y; return 0; }
        """, ["MEM_ST", "MEM_LD", "MEM_LD"]),
        ("volatile_conditional", """
            volatile int value;
            int main(int argc, char **argv) { return argc == 1 ? 0 : value; }
        """, ["BRZ", "MEM_LD"]),
        ("barrier_load_elimination", """
            int value;
            int main(void) {
                int before = value;
                __asm__ volatile("" ::: "memory");
                return before + value;
            }
        """, ["MEM_LD", "COMPILER_BARRIER", "MEM_LD"]),
        ("barrier_store_forwarding", """
            int value;
            int main(void) {
                value = 7;
                __asm__ volatile("" ::: "memory");
                return value;
            }
        """, ["MEM_ST", "COMPILER_BARRIER", "MEM_LD"]),
        ("barrier_loop_store_forwarding", """
            int values[32];
            int main(int argc, char **argv) {
                int count = argc & 31;
                for (int i = 1; i < count; i++) {
                    __asm__ volatile("" ::: "memory");
                    values[i] = values[i - 1] + 1;
                }
                return 0;
            }
        """, ["COMPILER_BARRIER", "MEM_LD", "MEM_ST"]),
    )


def main():
    print("\n=== Correctness-fix regressions ===")
    if not os.path.exists(CF):
        print("  [SKIP] cfabric not built")
        return 0
    if not (READELF and NM and OBJDUMP):
        print("  [FAIL] ELF object checks require readelf, nm and objdump (install LLVM on macOS)")
        return 1

    have_clang = shutil.which("clang") is not None
    fails = 0
    checked = 0
    with tempfile.TemporaryDirectory() as td:
        # Compile these separately so the inlined wrapper must load both
        # external pointers. The second load can reuse a multiply operand
        # before the unsigned argument conversion in the first call.
        with open(os.path.join(td, "width.c"), "w") as f:
            f.write("""
                extern void *first, *second;
                extern int submit(void *, unsigned);
                static int both(void *a, int x, void *b, int y) {
                    if (submit(a, x)) return 1;
                    return submit(b, y);
                }
                int grid(int n, int count) {
                    return both(first, n*4*count, second, n*32);
                }
            """)
        with open(os.path.join(td, "driver.c"), "w") as f:
            f.write("""
                void *first = "a", *second = "b";
                int submit(void *p, unsigned n) {
                    return n != (p == first ? 156 : 96);
                }
                int grid(int, int);
                int main(void) { return grid(3, 13); }
            """)
        checked += 1
        link_cmd = (["cc", "-o", "width", "driver.c", "width.o"]
                    if sys.platform == "darwin" else
                    [CF, "--link", "-o", "width", "driver.c", "width.o"])
        for cmd in ([CF, "-c", "-o", "width.o", "width.c"],
                    link_cmd,
                    [os.path.join(td, "width")]):
            got = run(cmd, cwd=td)
            if got.returncode:
                print("  [FAIL] delayed unsigned multiply", cmd, got.returncode, got.stderr[:160])
                fails += 1
                break

        for name, source, expected in memory_access_cases():
            got = run([CF, "--emit-only", "--netlist", "-e", source], cwd=td)
            pat = (r"\bw\d+\s+(MEM_LD|MEM_ST|BRZ|BR_CMP|MUX|VLOAD|VSTORE|COMPILER_BARRIER)\b"
                   if "BRZ" in expected else
                   r"\bw\d+\s+(MEM_LD|MEM_ST|BRZ|MUX|VLOAD|VSTORE|COMPILER_BARRIER)\b")
            ops = re.findall(pat, got.stderr)
            if "BRZ" in expected:
                ops = ["BRZ" if op == "BR_CMP" else op for op in ops]
            checked += 1
            if got.returncode != 0 or ops != expected:
                print("  [FAIL] %s: expected %r, got %r (rc=%d)"
                      % (name, expected, ops, got.returncode))
                fails += 1

        # --- pure asm-goto calls (object level) ---
        # Both forms keep the trap reference, matching GCC -O2: the first
        # evaluation synth-inlines the asm, the second stays a call, and
        # no sound CSE equates them.  (An earlier expectation of elimination
        # here rested on asm-goto arms being pruned as unreachable.)
        if NM:
            pure_hdr = r"""
                static unsigned char cap_byte;
                static __attribute__((always_inline, pure)) int use_it(void) {
                    __asm__ goto ("testb $1, %[b]\n\tjnz %l[yes]\n\tjmp %l[no]"
                                  : : [b] "m" (cap_byte) : : yes, no);
                yes: return 1;
                no: return 0;
                }
                extern void convert_from_faked(void);
                static __attribute__((always_inline)) int save_like(void) {
                    if (use_it()) { convert_from_faked(); return 1; }
                    return 0;
                }
            """
            pure_cases = (
                ("pure_elim", pure_hdr + r"""
                    int main(void) {
                        int ia32 = 0;
                        int r = 0;
                        if ((ia32 || !use_it()) && !save_like()) r = 1;
                        return r;
                    }
                """, True),
                ("pure_live", pure_hdr + r"""
                    int main(void) {
                        int r = 0;
                        if (use_it() && !save_like()) r = 1;
                        return r;
                    }
                """, True),
            )
            for name, src, want_ref in pure_cases:
                path = os.path.join(td, name + ".c")
                obj = os.path.join(td, name + ".o")
                open(path, "w").write(src)
                got = run([CF, "--target=x86_64-linux", "-c", path, "-o", obj], cwd=td)
                checked += 1
                if got.returncode != 0:
                    print("  [FAIL] %s: rc=%d err=%r"
                          % (name, got.returncode,
                             (got.stderr or got.stdout).strip()[:160]))
                    fails += 1
                    continue
                nmout = run([NM, obj], cwd=td).stdout
                has_ref = re.search(r"\bU\s+convert_from_faked\b", nmout) is not None
                if has_ref != want_ref:
                    print("  [FAIL] %s: convert_from_faked reference=%s want=%s"
                          % (name, has_ref, want_ref))
                    fails += 1

        # --- inline-asm immediate and extend encodings (object level) ---
        # A 64-bit "i" immediate that does not fit imm32 must use movabs
        # (the runtime_const_ptr placeholder layout the fixup section
        # arithmetic assumes); plain movzx/movsx forms must encode with
        # the destination register's size, and movsxb must not be eaten
        # by the string-op matcher (it emitted `movsw`).
        if OBJDUMP:
            asm_cases = (
                ("movabs_imm64", r"""
                    unsigned long f(void) {
                        unsigned long r;
                        __asm__ volatile("mov %1,%0\n1:" : "=r"(r)
                                         : "i"((unsigned long)0x0123456789abcdefULL));
                        return r;
                    }
                """, "ef cd ab 89 67 45 23 01"),
                ("movsxb_dest16", r"""
                    void f(void) {
                        __asm__ volatile("movsxb (%%rax), %%dx" ::: "memory");
                    }
                """, "66 0f be"),
                ("movzx_plain", r"""
                    void f(void) {
                        __asm__ volatile("movzx %%al, %%si" ::: "memory");
                    }
                """, "66 0f b6"),
            )
            for name, src, wanthex in asm_cases:
                path = os.path.join(td, name + ".c")
                obj = os.path.join(td, name + ".o")
                open(path, "w").write(src)
                got = run([CF, "--target=x86_64-linux", "-c", path, "-o", obj], cwd=td)
                checked += 1
                if got.returncode != 0:
                    print("  [FAIL] %s: rc=%d err=%r"
                          % (name, got.returncode,
                             (got.stderr or got.stdout).strip()[:160]))
                    fails += 1
                    continue
                dis = run([OBJDUMP, "-d", obj], cwd=td).stdout
                hexbytes = " ".join(re.findall(r":\s+((?:[0-9a-f]{2} )+[0-9a-f]{2})\s", dis))
                if wanthex not in hexbytes:
                    print("  [FAIL] %s: encoding %s not found in %r"
                          % (name, wanthex, hexbytes[:120]))
                    fails += 1

        # --- COUNT_ARGS() with an empty pack must be 0 (GCC semantics;
        # clang counts the empty pack as 1, so this cannot be a
        # differential case).  The preprocessor used to collect a phantom
        # empty argument for () invocations of pure-pack macros, so the
        # pack never looked empty, the `, ##X` comma was never elided,
        # and COUNT_ARGS() returned 1 -- which made every 2-arg strscpy()
        # in the kernel expand to the 3-arg form with size 0
        # (console_setup never copied "ttyS" into its buffer, so the
        # serial console was never enabled).
        cnt_src = r"""
            #include <stdio.h>
            #define __COUNT_ARGS(_0, _1, _2, _3, _4, _5, _6, _7, _8, _9, _10, _11, _12, _13, _14, _15, _n, X...) _n
            #define COUNT_ARGS(X...) __COUNT_ARGS(, ##X, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0)
            int main(void) {
                printf("%lu %lu %lu %lu", COUNT_ARGS(), COUNT_ARGS(9),
                       COUNT_ARGS(9, 8), COUNT_ARGS(9, 8, 7));
                return 0;
            }
        """
        cnt_path = os.path.join(td, "count_args.c")
        open(cnt_path, "w").write(cnt_src)
        got = run([CF, cnt_path], cwd=td)
        checked += 1
        if got.returncode != 0 or got.stdout != "0 1 2 3":
            print("  [FAIL] count_args_empty_pack: got=%r rc=%d err=%r"
                  % (got.stdout[:80], got.returncode,
                     (got.stderr or "").strip()[:160]))
            fails += 1

        # --- zero-size globals must keep unique arena offsets ---
        # Several zero-size globals at one offset make the object writer's
        # offset search misattribute a reference to a custom-section
        # neighbour, emitting .text relocations against the discarded
        # .discard.addressable section (a hard link error in vmlinux).
        if OBJDUMP:
            src = r"""
                typedef unsigned long uintptr_t;
                struct Empty { };
                static struct Empty e1;
                static struct Empty e2;
                __attribute__((noinline)) void sink(void *p) { }
                static void * __attribute__((used, section(".discard.addressable")))
                    __addressable_sink = (void *)(uintptr_t)&sink;
                int g(void) { sink(&e1); sink(&e2); return 0; }
            """
            path = os.path.join(td, "zglob.c")
            obj = os.path.join(td, "zglob.o")
            open(path, "w").write(src)
            got = run([CF, "--target=x86_64-linux", "-c", path, "-o", obj], cwd=td)
            checked += 1
            if got.returncode != 0:
                print("  [FAIL] zglob: rc=%d err=%r"
                      % (got.returncode,
                         (got.stderr or got.stdout).strip()[:160]))
                fails += 1
            else:
                dis = run([OBJDUMP, "-dr", obj], cwd=td).stdout
                bad = len(re.findall(r"R_X86_64_PC32\s+\.discard\.addressable", dis))
                if bad:
                    print("  [FAIL] zglob: %d .text references to "
                          ".discard.addressable" % bad)
                    fails += 1

        # --- cross-section numeric-label branch addend ---
        # `jmp 6f` where label 6 is defined in a .pushsection side section
        # (the kernel ALTERNATIVE_TERNARY/_static_cpu_has shape) must emit
        # a PC32 reloc with addend label_off-4; emitting label_off landed
        # 4 bytes into the aux stub at boot (#UD in sync_core).
        if READELF:
            src = r"""
                static unsigned char capbyte;
                __attribute__((used)) int f(void) {
                    asm goto("jmp 6f\n\t"
                             ".pushsection .altinstr_aux,\"ax\"\n\t"
                             "6:\n\t"
                             " testb %[bitnum], %a[cap]\n\t"
                             " jnz %l[yes]\n\t"
                             " jmp %l[no]\n\t"
                             ".popsection\n\t"
                             : : [bitnum] "i" (0x40), [cap] "i" (&capbyte)
                             : : yes, no);
                yes: return 1;
                no: return 0;
                }
            """
            path = os.path.join(td, "aux6.c")
            obj = os.path.join(td, "aux6.o")
            open(path, "w").write(src)
            got = run([CF, "--target=x86_64-linux", "-c", path, "-o", obj], cwd=td)
            checked += 1
            if got.returncode != 0:
                print("  [FAIL] aux6: rc=%d err=%r"
                      % (got.returncode,
                         (got.stderr or got.stdout).strip()[:160]))
                fails += 1
            else:
                rel = run([READELF, "-r", obj], cwd=td).stdout
                m = re.search(r"R_X86_64_PC32\s+\S+\s+\.altinstr_aux\s+([+-])\s+(\d+)",
                              rel)
                addend = (int(m.group(2)) if m.group(1) == "+" else -int(m.group(2))) \
                    if m else None
                if addend != -4:
                    print("  [FAIL] aux6: .altinstr_aux PC32 addend=%r want=-4"
                          % (addend,))
                    fails += 1

        # --- $1f numeric-label immediates and iretq encoding ---
        # `pushq $1f` must push the address of label 1 (imm32 + ABS32
        # reloc), not the literal 1; `iretq` must carry REX.W (48 cf).
        if OBJDUMP:
            src = r"""
                __attribute__((used)) void do_iret(void) {
                    unsigned int tmp;
                    __asm__ volatile (
                        "mov %%ss, %0\n\t"
                        "pushq %q0\n\t"
                        "pushq %%rsp\n\t"
                        "addq $8, (%%rsp)\n\t"
                        "pushfq\n\t"
                        "mov %%cs, %0\n\t"
                        "pushq %q0\n\t"
                        "pushq $1f\n\t"
                        "iretq\n\t"
                        "1:\n"
                        : "=r" (tmp) : : "cc", "memory");
                }
            """
            path = os.path.join(td, "push1f.c")
            obj = os.path.join(td, "push1f.o")
            open(path, "w").write(src)
            got = run([CF, "--target=x86_64-linux", "-c", path, "-o", obj], cwd=td)
            checked += 1
            if got.returncode != 0:
                print("  [FAIL] push1f: rc=%d err=%r"
                      % (got.returncode,
                         (got.stderr or got.stdout).strip()[:160]))
                fails += 1
            else:
                dis = run([OBJDUMP, "-dr", obj], cwd=td).stdout
                ok_push = re.search(r"pushq?\s+\$0x0\s*\n\s*\d+:\s+R_X86_64_32S?\s+\.text\+0x[0-9a-f]+", dis) is not None
                ok_iret = re.search(r"\b48 cf\b.*\biretq\b", dis) is not None
                if not (ok_push and ok_iret):
                    print("  [FAIL] push1f: push_abs32=%s iretq_rexw=%s"
                          % (ok_push, ok_iret))
                    fails += 1

        # --- asm branch to an external symbol: PC32 addend must be -4 ---
        # An inline-asm `call extfunc` (the ALTERNATIVE popcnt shape) emits
        # a PC32 reloc against the external symbol; without the -4 the
        # linked call lands 4 bytes into the callee (__sw_hweight64).
        if READELF:
            src = r"""
                extern unsigned long extfunc(unsigned long);
                __attribute__((used)) unsigned long f(unsigned long w) {
                    unsigned long out;
                    __asm__ volatile ("call extfunc" : "=a" (out) : "D" (w) : "rcx", "r11", "memory");
                    return out;
                }
            """
            path = os.path.join(td, "asmext.c")
            obj = os.path.join(td, "asmext.o")
            open(path, "w").write(src)
            got = run([CF, "--target=x86_64-linux", "-c", path, "-o", obj], cwd=td)
            checked += 1
            if got.returncode != 0:
                print("  [FAIL] asmext: rc=%d err=%r"
                      % (got.returncode,
                         (got.stderr or got.stdout).strip()[:160]))
                fails += 1
            else:
                rel = run([READELF, "-r", obj], cwd=td).stdout
                mm = re.search(r"R_X86_64_PC32\s+\S+\s+extfunc\s+-\s*(\d+)", rel)
                if not mm or int(mm.group(1)) != 4:
                    print("  [FAIL] asmext: extfunc PC32 addend=%r want=-4"
                          % (mm.group(0) if mm else None,))
                    fails += 1

        # --- %c[func] in asm: direct call, not register-indirect ---
        # GCC substitutes the symbol for a symbolic "i" operand printed
        # with %c, so `call %c[fn]` is a direct call.  cfabric staged the
        # address in RAX and encoded `call *%rax`; in run_on_irqstack the
        # template calls irq_enter_rcu first, clobbering RAX, so the kernel
        # jumped through irq_enter_rcu's leftover return value instead of
        # __common_interrupt (RIP=&memblock_memory garbage).
        if READELF:
            src = r"""
                extern void extfunc(void);
                extern void clobber(void);
                __attribute__((used)) void g(void) {
                    __asm__ volatile ("call clobber\n\tcall %c[fn]"
                                      :: [fn] "i" (extfunc)
                                      : "rax", "rcx", "rdx", "rsi", "rdi",
                                        "r8", "r9", "r10", "r11", "memory");
                }
            """
            path = os.path.join(td, "callc.c")
            obj = os.path.join(td, "callc.o")
            open(path, "w").write(src)
            got = run([CF, "--target=x86_64-linux", "-c", path, "-o", obj], cwd=td)
            checked += 1
            if got.returncode != 0:
                print("  [FAIL] callc: rc=%d err=%r"
                      % (got.returncode,
                         (got.stderr or got.stdout).strip()[:160]))
                fails += 1
            else:
                dis = run([OBJDUMP, "-d", obj], cwd=td).stdout if OBJDUMP else ""
                rel = run([READELF, "-r", obj], cwd=td).stdout
                mm = re.search(r"R_X86_64_PC32\s+\S+\s+extfunc\s+-\s*(\d+)", rel)
                ind = re.search(r"callq?\s+\*%r(a|b|c|d)", dis)
                # extfunc must be called directly (PC32 -4) and never via a register
                if not mm or int(mm.group(1)) != 4 or ind:
                    print("  [FAIL] callc: pc32=%r indirect=%r want direct -4 only"
                          % (mm.group(0) if mm else None,
                             ind.group(0) if ind else None))
                    fails += 1

        # --- __cleanup__: guard unlocks must run on every exit path ---
        # The attribute was parsed and dropped, so guard(mutex) locks were
        # never released (kernel deadlocked in ioapic_mutex at setup).
        for cname, csrc, cwant in [
            (
                "cleanup_attr",
                r"""
                    #include <stdio.h>
                    static int depth;
                    struct G { int *state; };
                    static void dec(int *p) { (void)p; depth--; }
                    static inline void decg(struct G *g) { if (g->state) *(g->state) -= 100; depth--; }
                    __attribute__((noinline)) int f(int x) {
                        struct G g __attribute__((cleanup(decg))) = { &x };
                        depth++;
                        if (x) return 1;
                        return 2;
                    }
                    int main(void) {
                        { int v __attribute__((cleanup(dec))) = 0; (void)v; depth++; }
                        printf("after-block=%d\n", depth);
                        int r1 = f(5);
                        printf("r1=%d depth=%d\n", r1, depth);
                        int r2 = f(0);
                        printf("r2=%d depth=%d\n", r2, depth);
                        return 0;
                    }
                """,
                "after-block=0\nr1=1 depth=0\nr2=2 depth=0\n",
            ),
        ]:
            path = os.path.join(td, cname + ".c")
            open(path, "w").write(csrc)
            got = run([CF, path], cwd=td)
            checked += 1
            if got.returncode != 0 or got.stdout != cwant:
                print("  [FAIL] %s: rc=%d out=%r want=%r err=%r"
                      % (cname, got.returncode, got.stdout, cwant,
                         (got.stderr or "")[:160]))
                fails += 1

        # --- symbolic "m" operands: RIP-relative in object code ---
        # A "m" operand over a global used to be staged into a register
        # (%rax) -- fine in place, but wrong inside copied replacement
        # sections (.altinstr_replacement), where the staged register is
        # garbage (alt_reloc_selftest's lea called into .data).  Object
        # output must encode disp32(%rip) with a PC32 reloc instead.
        if READELF and OBJDUMP:
            src = r"""
                static int cell;
                __attribute__((used)) void g(void) {
                    __asm__ volatile ("movl $42, %[out]" : [out] "=m" (cell) : : "memory");
                }
            """
            path = os.path.join(td, "symm.c")
            obj = os.path.join(td, "symm.o")
            open(path, "w").write(src)
            got = run([CF, "--target=x86_64-linux", "-c", path, "-o", obj], cwd=td)
            checked += 1
            dis = run([OBJDUMP, "-d", obj], cwd=td).stdout if got.returncode == 0 else ""
            rel = run([READELF, "-r", obj], cwd=td).stdout if got.returncode == 0 else ""
            if got.returncode != 0 or "(%rip)" not in dis or "cell" not in rel:
                print("  [FAIL] symm: rc=%d riprel=%s cellreloc=%s err=%r"
                      % (got.returncode, "(%rip)" in dis, "cell" in rel,
                         (got.stderr or "")[:160]))
                fails += 1

        # --- _Generic controlling expression: full speculative rollback ---
        # synth_generic_lv synthesizes the controlling expression to learn
        # its type and then rewinds node_count.  Rewinding only the nodes
        # left s_var_wire[] pointing at a discarded FFLOP_RD id, which the
        # next emit_node reused -- after a branch (cache invalidated, so a
        # fresh RD was cached), the selected association's re-read of the
        # controlling variable yielded an unrelated CONST 0 node.  In the
        # kernel this folded slab_folio(slab) to NULL inside
        # __folio_set_slab (page_type load/store through address 0x30).
        for gname, gsrc, gwant in [
            (
                "generic_after_branch",
                r"""
                    #include <stdio.h>
                    struct A { unsigned long x; unsigned int t; };
                    struct B { unsigned long x; unsigned int t; };
                    #define toB(f) (_Generic((f), const struct A *: (const struct B *)f, struct A *: (struct B *)f))
                    static struct B buf;
                    static struct A *geta(void) { return (struct A *)&buf; }
                    __attribute__((noinline)) unsigned int f(void) {
                        struct A *a = geta();
                        if (!a) return 0;
                        struct B *b = toB(a);
                        b->t = 0xf5000000u;
                        return a->t;
                    }
                    int main(void) { printf("%lx\n", (unsigned long)f()); return 0; }
                """,
                "f5000000\n",
            ),
            (
                "generic_set_slab",
                r"""
                    #include <stdio.h>
                    struct folio { unsigned long f0; unsigned long c; char pad[16]; unsigned long fr; unsigned long ctr; unsigned int page_type; unsigned int x; };
                    struct slab { unsigned long f0; unsigned long c; char pad[16]; unsigned long fr; unsigned long ctr; unsigned int page_type; unsigned int x; };
                    #define folio_slab(f) (_Generic((f), const struct folio *: (const struct slab *)f, struct folio *: (struct slab *)f))
                    static __attribute__((always_inline)) inline int folio_test_slab(const struct folio *folio) { return (folio->page_type >> 24) == 0xf5; }
                    static __attribute__((always_inline)) inline void __folio_set_slab(struct folio *folio) {
                        if (folio_test_slab(folio)) return;
                        folio->page_type = (unsigned int)0xf5 << 24;
                    }
                    extern struct folio *alloc_a(unsigned long f, unsigned int o);
                    static struct folio buf;
                    struct folio *alloc_a(unsigned long f, unsigned int o) { (void)f; (void)o; return &buf; }
                    static __attribute__((always_inline)) inline struct slab *alloc_slab_page(unsigned long flags, unsigned int order) {
                        struct folio *folio = alloc_a(flags, order);
                        if (!folio) return 0;
                        struct slab *slab = folio_slab(folio);
                        __folio_set_slab(folio);
                        if (folio->c & 2) slab->ctr |= 1;
                        return slab;
                    }
                    __attribute__((noinline)) struct slab *f(void) {
                        struct slab *slab = alloc_slab_page(0xcc0, 0);
                        if (!slab) { slab = alloc_slab_page(0xcc0, 0); if (!slab) return 0; }
                        slab->ctr = 5;
                        return slab;
                    }
                    int main(void) { struct slab *s = f(); printf("%lx %lu\n", (unsigned long)s->page_type, s->ctr); return 0; }
                """,
                "f5000000 5\n",
            ),
        ]:
            path = os.path.join(td, gname + ".c")
            open(path, "w").write(gsrc)
            got = run([CF, path], cwd=td)
            checked += 1
            if got.returncode != 0 or got.stdout != gwant:
                print("  [FAIL] %s: rc=%d out=%r want=%r err=%r"
                      % (gname, got.returncode, got.stdout, gwant,
                         (got.stderr or "")[:160]))
                fails += 1

        # --- __aligned(N) for N > 255 must not truncate to 0 ---
        # parse_alignment_spec stored the value through a (uint8_t) cast,
        # so __aligned(256) silently became alignment 0: struct
        # pool_workqueue (trailing __aligned(1 << WORK_STRUCT_PWQ_SHIFT))
        # got sizeof 288 instead of 512, slab objects were not 256-aligned,
        # and the kernel died at init_pwq's BUG_ON(pwq & 0xff).
        for aname, asrc, awant in [
            (
                "aligned256_struct",
                r"""
                    #include <stdio.h>
                    #include <stdint.h>
                    struct S { char a; char b; } __attribute__((aligned(256)));
                    struct T { char a; } __attribute__((aligned(1 << 8)));
                    struct U { long x; } __attribute__((aligned(64)));
                    static struct S arr[2];
                    int main(void) {
                        printf("%zu %zu %zu %zu\n", sizeof(struct S), _Alignof(struct S),
                               sizeof(struct T), sizeof(struct U));
                        printf("%ld %ld\n", (long)((char *)&arr[1] - (char *)&arr[0]),
                               (long)((uintptr_t)&arr[0] & 255));
                        return 0;
                    }
                """,
                "256 256 256 64\n256 0\n",
            ),
        ]:
            path = os.path.join(td, aname + ".c")
            open(path, "w").write(asrc)
            got = run([CF, path], cwd=td)
            checked += 1
            if got.returncode != 0 or got.stdout != awant:
                print("  [FAIL] %s: rc=%d out=%r want=%r err=%r"
                      % (aname, got.returncode, got.stdout, awant,
                         (got.stderr or "")[:160]))
                fails += 1

        # --- prel32 fs-asm fixups and numeric-label addends ---
        if READELF:
            prel_src = r"""
                __attribute__((used)) int foo(void) { return 1; }
                __asm__(".section \".initcall4.init\",\"a\"\n"
                        "\t.globl entry1\n"
                        "entry1:\n"
                        "\t.long foo - .\n"
                        "\t.quad foo - .\n");
            """
            path = os.path.join(td, "prel.c")
            obj = os.path.join(td, "prel.o")
            open(path, "w").write(prel_src)
            got = run([CF, "--target=x86_64-linux", "-c", path, "-o", obj], cwd=td)
            checked += 1
            if got.returncode != 0:
                print("  [FAIL] prel32: rc=%d err=%r"
                      % (got.returncode,
                         (got.stderr or got.stdout).strip()[:160]))
                fails += 1
            else:
                rel = run([READELF, "-rW", obj], cwd=td).stdout
                sec = rel[rel.find(".rela.initcall4.init"):]
                sec = sec[:sec.find("\n\n")] if "\n\n" in sec else sec
                if "R_X86_64_PC32" not in sec or "R_X86_64_PC64" not in sec \
                        or re.search(r"R_X86_64_(?:32|64)\b", sec):
                    print("  [FAIL] prel32: wrong reloc types in %r" % sec[:200])
                    fails += 1

            numlbl_src = r"""
                static __attribute__((always_inline)) int alt_test(int x) {
                    __asm__ volatile ("661:\n\tadd $1, %0\n\t662:\n"
                        ".pushsection .altinstructions,\"a\"\n"
                        "\t.quad 661b\n"
                        "\t.quad 663f\n"
                        "\t.word 0\n"
                        "\t.byte 2\n"
                        "\t.popsection\n"
                        ".pushsection .altinstr_aux,\"ax\"\n"
                        "663: sub $1, %0\n"
                        "\t.popsection\n"
                        : "+r"(x));
                    return x;
                }
                int g(int x) { return alt_test(x); }
            """
            path = os.path.join(td, "numlbl.c")
            obj = os.path.join(td, "numlbl.o")
            open(path, "w").write(numlbl_src)
            got = run([CF, "--target=x86_64-linux", "-c", path, "-o", obj], cwd=td)
            checked += 1
            if got.returncode != 0:
                print("  [FAIL] numlbl: rc=%d err=%r"
                      % (got.returncode,
                         (got.stderr or got.stdout).strip()[:160]))
                fails += 1
            else:
                rel = run([READELF, "-rW", obj], cwd=td).stdout
                sec = rel[rel.find(".rela.altinstructions"):]
                sec = sec[:sec.find("\n\n")] if "\n\n" in sec else sec
                wild = [a for a in re.findall(r"\+\s*([0-9a-f]+)\s*$", sec, re.M)
                        if int(a, 16) >= 0x10000]
                if wild or "R_X86_64_64" not in sec:
                    print("  [FAIL] numlbl: bad addends %r in %r" % (wild, sec[:200]))
                    fails += 1

            # Address-taken extern function: placeholder cores must
            # resolve to a plain undefined symbol, not a .text-relative
            # reference with a UINT32_MAX-derived addend.
            src = r"""
                extern int ext_fn(int);
                int (*fp)(int) = ext_fn;
                int addr_of(void) { return ext_fn == fp; }
            """
            path = os.path.join(td, "extaddr.c")
            obj = os.path.join(td, "extaddr.o")
            open(path, "w").write(src)
            got = run([CF, "--target=x86_64-linux", "-c", path, "-o", obj], cwd=td)
            checked += 1
            if got.returncode != 0:
                print("  [FAIL] extaddr: rc=%d err=%r"
                      % (got.returncode,
                         (got.stderr or got.stdout).strip()[:160]))
                fails += 1
            else:
                rel = run([READELF, "-rW", obj], cwd=td).stdout
                if "ext_fn" not in rel or re.search(r"\.text \+ ffffff[0-9a-f]{2}\b", rel):
                    print("  [FAIL] extaddr: bad relocs in %r" % rel[:200])
                    fails += 1

            # Calls to/from custom-section cores must not use jit_buf
            # direct displacements (section copies change relative
            # offsets); symbol-minus-constant must fold to an absolute
            # relocatable immediate (early-boot load_delta computation).
            src = r"""
                extern char _text[];
                __attribute__((section(".head.text"), noinline)) int head_fn(int x) { return x + 1; }
                __attribute__((noinline)) int plain_fn(int x) { return x + 2; }
                __attribute__((section(".head.text"))) int caller_head(int x) { return plain_fn(x) + head_fn(x); }
                int caller_plain(int x) { return head_fn(x) + plain_fn(x); }
                unsigned long delta(void) { return (unsigned long)(_text - 0xffffffff80000000UL); }
            """
            path = os.path.join(td, "custcall.c")
            obj = os.path.join(td, "custcall.o")
            open(path, "w").write(src)
            got = run([CF, "--target=x86_64-linux", "-c", path, "-o", obj], cwd=td)
            checked += 1
            if got.returncode != 0:
                print("  [FAIL] custcall: rc=%d err=%r"
                      % (got.returncode,
                         (got.stderr or got.stdout).strip()[:160]))
                fails += 1
            else:
                rel = run([READELF, "-rW", obj], cwd=td).stdout
                dis = run([OBJDUMP, "-dr", obj], cwd=td).stdout
                if "R_X86_64_64" not in rel or "_text + 80000000" not in rel \
                        or len(re.findall(r"\bcallq?\s+\*%r11\b", dis)) < 2 \
                        or re.search(r"\bcallq?\s+(?:0x)?0+ <head_fn>", dis):
                    print("  [FAIL] custcall: bad relocs/disasm in %r" % rel[:200])
                    fails += 1

            # Address-taken static inline: the TU-local body must survive
            # the synth-inlined prune (CORE_ADDR is a reference too).
            src = r"""
                static inline int inl_fn(int x) { return x + 1; }
                int (*fp)(int) = inl_fn;
                int call_it(int x) { return inl_fn(x) + fp(x); }
            """
            path = os.path.join(td, "inladdr.c")
            obj = os.path.join(td, "inladdr.o")
            open(path, "w").write(src)
            got = run([CF, "--target=x86_64-linux", "-c", path, "-o", obj], cwd=td)
            checked += 1
            if got.returncode != 0:
                print("  [FAIL] inladdr: rc=%d err=%r"
                      % (got.returncode,
                         (got.stderr or got.stdout).strip()[:160]))
                fails += 1
            else:
                nmout = run([NM, obj], cwd=td).stdout
                if not re.search(r"\bt\s+inl_fn\b", nmout) \
                        or re.search(r"\bU\s+inl_fn\b", nmout):
                    print("  [FAIL] inladdr: local body missing in %r" % nmout[:200])
                    fails += 1

        # Weak empty definition: a call to it must survive as a
        # symbolic call so a strong definition in another TU wins
        # at link time (the kernel's __weak trap_init stub in
        # init/main.c must not swallow the real trap_init).
        src = r"""
            __attribute__((weak)) void hook(void) { }
            int call_hook(void) { hook(); return 1; }
        """
        path = os.path.join(td, "weakhook.c")
        obj = os.path.join(td, "weakhook.o")
        open(path, "w").write(src)
        got = run([CF, "--target=x86_64-linux", "-c", path, "-o", obj], cwd=td)
        checked += 1
        if got.returncode != 0:
            print("  [FAIL] weakhook: rc=%d err=%r"
                  % (got.returncode,
                     (got.stderr or got.stdout).strip()[:160]))
            fails += 1
        else:
            rel = run([READELF, "-rW", obj], cwd=td).stdout
            nmout = run([NM, obj], cwd=td).stdout
            dis = run([OBJDUMP, "-d", obj], cwd=td).stdout
            m = re.search(r"<call_hook>:(.*?)(?=\n\n|\Z)", dis, re.S)
            body = m.group(1) if m else ""
            if not re.search(r"\bW\s+hook\b", nmout) or "hook" not in rel \
                    or "call" not in body:
                print("  [FAIL] weakhook: call eliminated? nm=%r rel=%r body=%r"
                      % (nmout[:120], rel[:160], body[:160]))
                fails += 1

        # __aligned(4096) on a global must survive into the ELF section
        # alignment (was truncated through uint8_t to 0, making the
        # vDSO raw_data image land unaligned in vmlinux).
        src = r"""
            __attribute__((section(".data..ro_after_init"), aligned(4096)))
            unsigned char big[4096] = {1};
            unsigned char probe(void) { return big[0]; }
        """
        path = os.path.join(td, "align4096.c")
        obj = os.path.join(td, "align4096.o")
        open(path, "w").write(src)
        got = run([CF, "--target=x86_64-linux", "-c", path, "-o", obj], cwd=td)
        checked += 1
        if got.returncode != 0:
            print("  [FAIL] align4096: rc=%d err=%r"
                  % (got.returncode,
                     (got.stderr or got.stdout).strip()[:160]))
            fails += 1
        else:
            sec = run([READELF, "-SW", obj], cwd=td).stdout
            m = re.search(r"\.data\.\.ro_after_init .*?(\d+)\s*$", sec, re.M)
            if not m or int(m.group(1)) != 4096:
                print("  [FAIL] align4096: section alignment lost in %r" % sec[:300])
                fails += 1

        # --- differential ---
        for name, src in sorted(differential_cases().items()):
            path = os.path.join(td, name + ".c")
            open(path, "w").write(src)
            if have_clang:
                want = oracle(path, td, name)
                if want is None:
                    print("  [SKIP] %s: oracle rejected the source" % name)
                    continue
            else:
                want = None
            variants = [("arm64", [CF, path]), ("x64", [CF_X64, path])]
            if name in ("indexed_axpy", "chained_axpy", "indexed_scale", "broadcast_ops"):
                op = "VMUL" if name == "indexed_scale" else "VADD" if name == "broadcast_ops" else "VFMA"
                for arch in ("arm64", "x64"):
                    got = run([CF, "--arch=" + arch, "--emit-only", "--netlist", path], cwd=td)
                    checked += 1
                    if got.returncode or op not in got.stderr:
                        print("  [FAIL] %s [%s]: expected %s" % (name, arch, op))
                        fails += 1
            if name in ("indexed_axpy", "chained_axpy", "indexed_scale", "broadcast_ops", "count_byte_vectors", "loop_pair_broadcasts", "byte_pair_lanes", "scalar_popcount"):
                variants += [(label + " scalar", [argv[0], "--no-simd", path]) for label, argv in variants]
                for arch in ("arm64", "x64"):
                    got = run([CF, "--arch=" + arch, "--no-simd", "--emit-only", "--netlist", path], cwd=td)
                    checked += 1
                    if got.returncode or re.search(r"\bw\d+\s+V(?!A_BASE)\w+", got.stderr):
                        print("  [FAIL] %s [%s]: expected scalar code, rc=%d" % (name, arch, got.returncode))
                        fails += 1
            for label, argv in variants:
                if not os.path.exists(argv[0]):
                    continue
                got = run(argv, cwd=td)
                checked += 1
                if got.returncode != 0:
                    print("  [FAIL] %s [%s]: rc=%d err=%r"
                          % (name, label, got.returncode,
                             (got.stderr or got.stdout).strip()[:160]))
                    fails += 1
                elif want is not None and got.stdout != want:
                    print("  [FAIL] %s [%s]: got=%r want=%r"
                          % (name, label, got.stdout[:80], want[:80]))
                    fails += 1

        # --- negative ---
        for name, (src, expect) in sorted(negative_cases().items()):
            path = os.path.join(td, name + ".c")
            open(path, "w").write(src)
            got = run([CF, path], cwd=td)
            checked += 1
            out = (got.stdout + got.stderr)
            if expect is None:
                # must compile cleanly
                if got.returncode != 0:
                    print("  [FAIL] %s: expected success, got rc=%d %r"
                          % (name, got.returncode, out.strip()[:160]))
                    fails += 1
            else:
                if got.returncode == 0:
                    print("  [FAIL] %s: expected rejection, but it compiled"
                          % name)
                    fails += 1
                elif expect not in out:
                    print("  [FAIL] %s: diagnostic %r does not contain %r"
                          % (name, out.strip()[:160], expect))
                    fails += 1

        # --- diagnostic line numbers ---
        for name, lines in line_number_cases():
            src = "\n".join(lines) + "\n"
            path = os.path.join(td, "ln_" + name + ".c")
            open(path, "w").write(src)
            want = next(i + 1 for i, l in enumerate(lines) if "BADTOKEN" in l)
            got = run([CF, path], cwd=td)
            checked += 1
            m = re.search(r"line (\d+)", got.stdout + got.stderr)
            if not m:
                print("  [FAIL] ln_%s: no line number in %r"
                      % (name, (got.stdout + got.stderr).strip()[:160]))
                fails += 1
            elif int(m.group(1)) != want:
                print("  [FAIL] ln_%s: reported line %s, expected %d"
                      % (name, m.group(1), want))
                fails += 1

        # --- --overflow-checks ---
        first_src = None
        for name, src, traps in overflow_cases():
            path = os.path.join(td, "ov_" + name + ".c")
            open(path, "w").write(src)
            if first_src is None:
                first_src = path
            for label, base in (("arm64", CF), ("x64", CF_X64)):
                if not os.path.exists(base):
                    continue
                got = run([base, "--overflow-checks", path], cwd=td)
                checked += 1
                if traps and got.returncode != -5:
                    print("  [FAIL] ov_%s [%s]: expected SIGTRAP, rc=%d %r"
                          % (name, label, got.returncode,
                             (got.stderr or got.stdout).strip()[:120]))
                    fails += 1
                elif not traps and got.returncode != 0:
                    print("  [FAIL] ov_%s [%s]: expected success, rc=%d %r"
                          % (name, label, got.returncode,
                             (got.stderr or got.stdout).strip()[:120]))
                    fails += 1
        # Without the flag an overflowing add still wraps, as before.
        if first_src is not None:
            got = run([CF, first_src], cwd=td)
            checked += 1
            if got.returncode != 0:
                print("  [FAIL] overflow check changed default semantics: rc=%d"
                      % got.returncode)
                fails += 1
        wasm = os.path.join(td, "ov.wasm")
        got = run([CF, "--wasm", "--overflow-checks", "-o", wasm, "-e",
                   "int shift(int value, int count) { return value << count; }"
                   "int narrow(int value) { return (signed char)value; }"], cwd=td)
        checked += 1
        if got.returncode != 0:
            print("  [FAIL] wasm overflow-check compile: rc=%d %r"
                  % (got.returncode, (got.stderr or got.stdout).strip()[:120]))
            fails += 1
        elif shutil.which("node"):
            got = run(["node", "-e", """
                const bytes = require('fs').readFileSync(process.argv[1]);
                const {shift, narrow} = new WebAssembly.Instance(new WebAssembly.Module(bytes), {}).exports;
                const traps = fn => {
                    try { fn(); } catch (error) { return error instanceof WebAssembly.RuntimeError; }
                    return false;
                };
                if (shift(1n, 30n) !== 1073741824n || narrow(-128n) !== -128n ||
                    !traps(() => shift(-1n, 1n)) || !traps(() => shift(1n, 31n)) ||
                    !traps(() => narrow(128n))) process.exit(1);
            """, wasm], cwd=td)
            checked += 1
            if got.returncode != 0:
                print("  [FAIL] wasm overflow-check runtime: rc=%d %r" % (got.returncode, got.stderr))
                fails += 1
        for source, diagnostic in (
            ("enum { value = 1u << 4294967296ULL };", "shift count out of range"),
            ("enum { value = -1 << 1 };", "signed left shift out of range"),
            ("enum { value = 1 << 31 };", "signed left shift out of range"),
            ("long long value = 1LL << 63;", "signed left shift out of range"),
            ("int value = 2147483647 + 1;", "signed integer overflow"),
            ("int value = (-2147483647 - 1) / -1;", "signed integer overflow"),
            ("unsigned value = 1u % 0u;", "division by zero"),
            ("enum { value = (signed char)128 };", "integer conversion out of range"),
            ("signed char value = 128;", "integer conversion out of range"),
            ("struct { signed int n:3; } value = {4};", "integer conversion out of range"),
            ("int shift(int value) { return value << 1.5; }", "shift requires integer operands"),
        ):
            got = run([CF, "--overflow-checks", "--emit-only", "-e",
                       source + " int main(void) { return 0; }"], cwd=td)
            checked += 1
            if got.returncode != 1 or diagnostic not in got.stderr:
                print("  [FAIL] invalid constant %r: rc=%d %r" % (source, got.returncode, got.stderr))
                fails += 1
        for extra, source in (
            (["--lang=vala"], "int main () { return 0; }"),
            (["--lang=vala", "--checked-views"], "int main () { return 0; }"),
            (["--checked"], "long long checked(void) { return 0; }"),
        ):
            got = run([CF, "--overflow-checks", "--emit-only", *extra, "-e", source], cwd=td)
            checked += 1
            if got.returncode != 1 or "requires the ordinary C frontend" not in got.stderr:
                print("  [FAIL] unsupported overflow-check mode %r: rc=%d %r" % (extra, got.returncode, got.stderr))
                fails += 1

    if fails:
        print("  %d correctness-fix failure(s) (%d checks)" % (fails, checked))
        return 1
    print("  [PASS] all correctness-fix regressions (%d checks)" % checked)
    return 0


if __name__ == "__main__":
    sys.exit(main())
