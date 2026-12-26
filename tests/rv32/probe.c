/* ARM32 backend differential probe.
 *
 * Compiled twice: natively by the host compiler (libc putchar) and by
 * CFabric for ARM32 (putchar -> PL011 UART under QEMU).  The two outputs
 * must match byte for byte.  Kept to the integer C subset the ARM32
 * backend supports so far. */

#include <stdarg.h>
int putchar(int c);

static void print_hex(unsigned v) {
    int i;
    for (i = 28; i >= 0; i -= 4) {
        unsigned d = (v >> i) & 15u;
        putchar(d < 10u ? (int)('0' + d) : (int)('a' + d - 10u));
    }
    putchar('\n');
}

static void print_int(int v) {
    if (v < 0) { putchar('-'); print_hex((unsigned)(-v)); }
    else print_hex((unsigned)v);
}

/* --- arithmetic ---------------------------------------------------------- */
static unsigned arith(unsigned a, unsigned b) {
    unsigned r = a + b;
    r = r * 3u + (a ^ b);
    r = (r << 5) | (r >> 27);
    r = r - (a & 0xFFu) + (b | 0x1234u);
    return r;
}

static int sdiv_mod(int a, int b) {
    return a / b + a % b;
}

static unsigned udiv_mod(unsigned a, unsigned b) {
    return a / b + a % b;
}

static int shifts(int x, int s) {
    return (x << s) ^ (x >> s) ^ (x >> (s & 7));
}

/* --- control flow -------------------------------------------------------- */
static int fib(int n) {
    if (n < 2) return n;
    return fib(n - 1) + fib(n - 2);
}

static int classify(int x) {
    switch (x) {
    case 0: return 100;
    case 1: return 200;
    case 2: return 300;
    case 5: return 500;
    case 9: return 900;
    default: return -1;
    }
}

/* Dense range: the frontend turns this into a jump table. */
static int dense_switch(int x) {
    switch (x) {
    case 0: return 10;
    case 1: return 11;
    case 2: return 12;
    case 3: return 13;
    case 4: return 14;
    case 5: return 15;
    case 6: return 16;
    case 7: return 17;
    case 8: return 18;
    case 9: return 19;
    default: return -1;
    }
}

/* --- bit counting -------------------------------------------------------- */
static unsigned bits(unsigned v) {
    return (unsigned)__builtin_popcount(v) * 1000u
         + (unsigned)__builtin_clz(v) * 10u
         + (unsigned)__builtin_ctz(v);
}

/* --- big aggregate copies (OP_MEM_BLOCK) --------------------------------- */
typedef struct { int v[20]; } Big;

static Big make_big(int seed) {
    Big b;
    int i;
    for (i = 0; i < 20; i++) b.v[i] = seed + i;
    return b;
}

static int sum_big(Big b) {
    int i, s = 0;
    for (i = 0; i < 20; i++) s += b.v[i];
    return s;
}

/* --- alloca -------------------------------------------------------------- */
static int vla_sum(int n, int step) {
    int *a = (int *)__builtin_alloca((unsigned)n * sizeof(int));
    int i;
    for (i = 0; i < n; i++) a[i] = i * step;
    int s = 0;
    for (i = 0; i < n; i++) s += a[i];
    return s;
}

/* Six arguments: two go on the stack under AAPCS. */
static int add6(int a, int b, int c, int d, int e, int f) {
    return a + b * 2 + c * 3 + d * 4 + e * 5 + f * 6;
}

/* --- memory -------------------------------------------------------------- */
static int g_counter = 7;
static int g_arr[4] = {11, 22, 33, 44};
static signed char g_bytes[6] = {1, -2, 3, -4, 5, -6};

static int mem_ops(void) {
    int local[5];
    int i;
    int sum = 0;
    for (i = 0; i < 5; i++) local[i] = i * i - 3;
    for (i = 0; i < 5; i++) sum += local[i];
    for (i = 0; i < 4; i++) sum += g_arr[i];
    for (i = 0; i < 6; i++) sum += g_bytes[i];
    return sum + g_counter;
}

/* --- comparisons --------------------------------------------------------- */
static unsigned cmps(int a, int b) {
    unsigned r = 0;
    if (a == b) r |= 1u;
    if (a != b) r |= 2u;
    if (a < b)  r |= 4u;
    if (a <= b) r |= 8u;
    if (a > b)  r |= 16u;
    if (a >= b) r |= 32u;
    if ((unsigned)a < (unsigned)b) r |= 64u;
    if ((unsigned)a > (unsigned)b) r |= 128u;
    return r;
}

/* --- 64-bit integers ----------------------------------------------------- */
static void print_u64(unsigned long long v) {
    print_hex((unsigned)v);
    print_hex((unsigned)(v >> 32));
}

static long long add64(long long a, long long b) { return a + b; }

static unsigned long long mul64(unsigned a, unsigned b, unsigned c, unsigned d) {
    unsigned long long x = ((unsigned long long)a << 32) | b;
    unsigned long long y = ((unsigned long long)c << 32) | d;
    return x * y;
}

static long long mixargs(int a, long long b, int c, long long d, int e, long long f) {
    return a + b + c + d + e + f;
}

/* --- floating point ------------------------------------------------------ */
#ifndef CF_NO_FP
static void print_f64(double v) {
    union { double d; unsigned long long u; } x;
    x.d = v;
    print_u64(x.u);
}

static double fp_add(double a, double b) { return a + b; }
static double fp_varargs(int count, ...) {
    va_list ap;
    va_start(ap, count);
    double sum = 0;
    for (int i = 0; i < count; ++i) sum = sum * 2 + va_arg(ap, double);
    va_end(ap);
    return sum;
}
static float fp_mul32(float a, float b) { return a * b; }

static void fp_tests(void) {
    double a = 1.5, b = 2.25;
    print_f64(a + b);
    print_f64(a * b);
    print_f64(a / b);
    print_f64(a - b);
    print_f64(fp_add(a, b));
    /* Skip a1, use three register pairs and spill the last double. */
    print_f64(fp_varargs(4, a, b, 3.5f, -4.25));
    long long wide = -5000000000LL;
    print_f64((double)wide);
    print_f64((double)(float)wide);
    print_hex((unsigned)(30 / (wide + 5000000006LL)));
    print_f64((double)fp_mul32(1.5f, 2.25f));
    print_f64((double)(int)3.75);
    print_f64((double)(unsigned)3.75);
    print_f64((double)7);
    print_f64((double)(float)a);
    print_f64(a < b);
    print_f64(a > b);
    print_f64(a == b);
    print_f64(a >= b);
}
#endif /* CF_NO_FP */

static void wide_tests(void) {
    long long a = 0x123456789LL;
    unsigned long long b = 0xFEDCBA98ULL;
    int sh = 21;
    print_u64((unsigned long long)add64(a, (long long)b));
    print_u64(mul64(0xdeadbeefu, 0xfeedfaceu, 0x12345678u, 0x9abcdef0u));
    print_u64((unsigned long long)(a / 7));
    print_u64((unsigned long long)(a % 7));
    print_u64(b / 12345ULL + b % 12345ULL);
    print_u64((unsigned long long)(a << 13));
    print_u64(b >> 13);
    print_u64((unsigned long long)(a >> 13));
    print_u64((unsigned long long)(a << sh));
    print_u64(b >> sh);
    print_u64((unsigned long long)(a < (long long)b));
    print_u64((unsigned long long)((unsigned long long)a > b));
    print_u64((unsigned long long)mixargs(1, 2, 3, 4, 5, 6));
}

int main(void) {
    print_hex(arith(0x1234u, 0x5678u));
    print_hex(arith(0xFFFF0000u, 0x0000FFFFu));
    print_int(sdiv_mod(1000, 7));
    print_int(sdiv_mod(-1000, 7));
    print_int(sdiv_mod(1000, -7));
    print_hex(udiv_mod(0xDEADBEEFu, 13u));
    print_int(shifts(-12345, 3));
    print_int(fib(10));
    print_int(classify(0) + classify(2) + classify(5) + classify(9) + classify(4));
    print_int(add6(1, 2, 3, 4, 5, 6));
    print_int(dense_switch(3) + dense_switch(8) + dense_switch(42));
    print_hex(bits(0x00000001u) ^ bits(0x80000000u) ^ bits(0x00F00F00u));
    print_int(sum_big(make_big(5)));
    print_int(vla_sum(7, 3));
    wide_tests();
#ifndef CF_NO_FP
    fp_tests();
#endif
    print_int(mem_ops());
    print_hex(cmps(3, 5));
    print_hex(cmps(5, 3));
    print_hex(cmps(-1, 1));
    return 0;
}
