/* ARM32 backend differential probe.
 *
 * Compiled twice: natively by the host compiler (libc putchar) and by
 * CFabric for ARM32 (putchar -> PL011 UART under QEMU).  The two outputs
 * must match byte for byte.  Kept to the integer C subset the ARM32
 * backend supports so far. */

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
    print_int(mem_ops());
    print_hex(cmps(3, 5));
    print_hex(cmps(5, 3));
    print_hex(cmps(-1, 1));
    return 0;
}
