/* Minimal freestanding C runtime for the 32-bit bare-metal targets.
 *
 * The 32-bit backends implement putchar() but no libc, and most cannot
 * compile variadic function definitions, so printf() is expanded by the C
 * frontend into a call to __cf_printf8() (see c_synth_expr.inc).  This file
 * provides that entry point plus the handful of libc functions the
 * tests/programs corpus uses, including vsnprintf() over a real va_list
 * (ARM32 defines variadic functions).  It is prepended to the program under
 * test by tests/coverage/target_matrix.py; the host reference build keeps
 * real libc.
 */

int putchar(int c);

/* ---- string / memory ----------------------------------------------------- */

unsigned strlen(const char *s) {
    unsigned n = 0;
    while (s[n]) n++;
    return n;
}

int strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

int strncmp(const char *a, const char *b, unsigned n) {
    while (n && *a && *a == *b) { a++; b++; n--; }
    if (!n) return 0;
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

char *strcpy(char *d, const char *s) {
    char *r = d;
    while ((*d++ = *s++) != 0) {}
    return r;
}

char *strchr(const char *s, int c) {
    for (;; s++) {
        if (*s == (char)c) return (char *)s;
        if (!*s) return 0;
    }
}

void *memcpy(void *d, const void *s, unsigned n) {
    unsigned char *dp = d;
    const unsigned char *sp = s;
    while (n--) *dp++ = *sp++;
    return d;
}

void *memmove(void *d, const void *s, unsigned n) {
    unsigned char *dp = d;
    const unsigned char *sp = s;
    if (dp < sp) while (n--) *dp++ = *sp++;
    else { dp += n; sp += n; while (n--) *--dp = *--sp; }
    return d;
}

void *memset(void *d, int c, unsigned n) {
    unsigned char *dp = d;
    while (n--) *dp++ = (unsigned char)c;
    return d;
}

int memcmp(const void *a, const void *b, unsigned n) {
    const unsigned char *x = a, *y = b;
    while (n--) { if (*x != *y) return (int)*x - (int)*y; x++; y++; }
    return 0;
}

/* ---- heap ---------------------------------------------------------------- */

static unsigned char cf_heap[1u << 20];
static unsigned cf_heap_used;

void *malloc(unsigned n) {
    unsigned char *p;
    n = (n + 7u) & ~7u;
    if (cf_heap_used + n > sizeof(cf_heap)) return 0;
    p = cf_heap + cf_heap_used;
    cf_heap_used += n;
    return p;
}

void *calloc(unsigned count, unsigned size) {
    unsigned n = count * size;
    void *p = malloc(n);
    if (p) memset(p, 0, n);
    return p;
}

void *realloc(void *old, unsigned n) {
    void *p = malloc(n);
    if (p && old) memcpy(p, old, n);
    return p;
}

void free(void *p) { (void)p; }

char *getenv(const char *name) {
    /* No real environment in bare-metal; PATH is the one variable the
     * coverage programs expect to exist. */
    if (strcmp(name, "PATH") == 0) return "/";
    return 0;
}

/* ---- integer helpers ----------------------------------------------------- */

int abs(int v) { return v < 0 ? -v : v; }
long labs(long v) { return v < 0 ? -v : v; }

int atoi(const char *s) {
    int neg = 0, v = 0;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '-') { neg = 1; s++; } else if (*s == '+') s++;
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return neg ? -v : v;
}

long atol(const char *s) { return atoi(s); }

static int digit_val(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'z') return c - 'a' + 10;
    if (c >= 'A' && c <= 'Z') return c - 'A' + 10;
    return 99;
}

long strtol(const char *s, char **end, int base) {
    unsigned v = 0;
    int neg = 0, any = 0;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '-') { neg = 1; s++; } else if (*s == '+') s++;
    if ((base == 0 || base == 16) && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { s += 2; base = 16; }
    else if (base == 0 && s[0] == '0') { base = 8; }
    else if (base == 0) base = 10;
    for (;; s++) {
        int d = digit_val(*s);
        if (d >= base) break;
        v = v * (unsigned)base + (unsigned)d;
        any = 1;
    }
    if (end) *end = (char *)(any ? s : s);
    return neg ? -(long)v : (long)v;
}

unsigned long strtoul(const char *s, char **end, int base) { return (unsigned long)strtol(s, end, base); }

unsigned long long strtoull(const char *s, char **end, int base) {
    unsigned long long v = 0;
    int any = 0;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '+') s++;
    if ((base == 0 || base == 16) && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { s += 2; base = 16; }
    else if (base == 0 && s[0] == '0') { base = 8; }
    else if (base == 0) base = 10;
    for (;; s++) {
        int d = digit_val(*s);
        if (d >= base) break;
        v = v * (unsigned long long)base + (unsigned long long)d;
        any = 1;
    }
    if (end) *end = (char *)s;
    (void)any;
    return v;
}

long long strtoll(const char *s, char **end, int base) {
    int neg = 0;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '-') { neg = 1; s++; } else if (*s == '+') s++;
    unsigned long long v = strtoull(s, end, base);
    return neg ? -(long long)v : (long long)v;
}

long long atoll(const char *s) { return strtoll(s, 0, 10); }

double strtod(const char *s, char **end) {
    double v = 0.0, frac = 0.1;
    int neg = 0, exp = 0, eneg = 0;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '-') { neg = 1; s++; } else if (*s == '+') s++;
    while (*s >= '0' && *s <= '9') v = v * 10.0 + (double)(*s++ - '0');
    if (*s == '.') {
        s++;
        while (*s >= '0' && *s <= '9') { v += (double)(*s++ - '0') * frac; frac *= 0.1; }
    }
    if (*s == 'e' || *s == 'E') {
        s++;
        if (*s == '-') { eneg = 1; s++; } else if (*s == '+') s++;
        while (*s >= '0' && *s <= '9') exp = exp * 10 + (*s++ - '0');
        while (exp-- > 0) { if (eneg) v /= 10.0; else v *= 10.0; }
    }
    if (end) *end = (char *)s;
    return neg ? -v : v;
}

void *memchr(const void *p, int c, unsigned n) {
    const unsigned char *s = p;
    while (n--) { if (*s == (unsigned char)c) return (void *)s; s++; }
    return 0;
}

unsigned strcspn(const char *s, const char *reject) {
    unsigned n = 0;
    while (s[n]) {
        const char *r = reject;
        while (*r && *r != s[n]) r++;
        if (*r) break;
        n++;
    }
    return n;
}

unsigned strspn(const char *s, const char *accept) {
    unsigned n = 0;
    while (s[n]) {
        const char *a = accept;
        while (*a && *a != s[n]) a++;
        if (!*a) break;
        n++;
    }
    return n;
}

char *strpbrk(const char *s, const char *accept) {
    while (*s) {
        const char *a = accept;
        while (*a && *a != *s) a++;
        if (*a) return (char *)s;
        s++;
    }
    return 0;
}

char *strncat(char *d, const char *s, unsigned n) {
    char *r = d;
    while (*d) d++;
    while (n-- && *s) *d++ = *s++;
    *d = 0;
    return r;
}

int puts(const char *s) {
    while (*s) putchar(*s++);
    putchar('\n');
    return 0;
}

/* Taylor series after range reduction; enough for the coverage programs and
 * for sin^2 + cos^2 to round to 1.000000 in six decimals. */
static double cf_sin(double x) {
    const double twopi = 6.28318530717958647692;
    const double pi = 3.14159265358979323846;
    while (x > pi) x -= twopi;
    while (x < -pi) x += twopi;
    double x2 = x * x, term = x, sum = x;
    for (int k = 1; k < 14; k++) { term *= -x2 / (double)((2 * k) * (2 * k + 1)); sum += term; }
    return sum;
}
static double cf_cos(double x) {
    const double twopi = 6.28318530717958647692;
    const double pi = 3.14159265358979323846;
    while (x > pi) x -= twopi;
    while (x < -pi) x += twopi;
    double x2 = x * x, term = 1.0, sum = 1.0;
    for (int k = 1; k < 14; k++) { term *= -x2 / (double)((2 * k - 1) * (2 * k)); sum += term; }
    return sum;
}
double sin(double x) { return cf_sin(x); }
double cos(double x) { return cf_cos(x); }

void qsort(void *base, unsigned n, unsigned size, int (*cmp)(const void *, const void *)) {
    unsigned char *b = base;
    unsigned i, j;
    for (i = 1; i < n; i++) {
        for (j = i; j > 0 && cmp(b + (j - 1) * size, b + j * size) > 0; j--) {
            unsigned k;
            for (k = 0; k < size; k++) {
                unsigned char t = b[(j - 1) * size + k];
                b[(j - 1) * size + k] = b[j * size + k];
                b[j * size + k] = t;
            }
        }
    }
}

/* ---- printf -------------------------------------------------------------- */

/* Formatter output sink: the console for printf, or a caller buffer for
 * snprintf.  The length counts every character even past the buffer end. */
static char *cf_out_buf;
static unsigned cf_out_cap, cf_out_len;
static void cf_putc(int c) {
    if (!cf_out_buf) { putchar(c); return; }
    if (cf_out_len + 1 < cf_out_cap) cf_out_buf[cf_out_len] = (char)c;
    cf_out_len++;
}

static int cf_put_pad(int c, int n) {
    int k = 0;
    while (k < n) { cf_putc(c); k++; }
    return k < 0 ? 0 : n;
}

static int cf_utoa(unsigned v, unsigned base, int upper, char *out) {
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char tmp[16];
    int n = 0, i;
    if (v == 0) tmp[n++] = '0';
    while (v) { tmp[n++] = digits[v % base]; v /= base; }
    for (i = 0; i < n; i++) out[i] = tmp[n - 1 - i];
    return n;
}

/* Lay out one already-converted field with flags, width and precision. */
static int cf_emit_field(const char *body, int n, int neg, int upper, int alt,
                         int plus, int space, int width, int zero, int left, int prec) {
    int zeros, prefix, sign, total, pad, written = 0, i;
    char sch = neg ? '-' : plus ? '+' : space ? ' ' : 0;
    zeros = prec > n ? prec - n : 0;
    prefix = (alt && upper >= 0 && body[0] != '0') ? 2 : 0;
    sign = sch ? 1 : 0;
    total = sign + prefix + zeros + n;
    pad = width > total ? width - total : 0;
    if (left) {
        if (sign) { cf_putc(sch); written++; }
        if (prefix) { cf_putc('0'); cf_putc(upper ? 'X' : 'x'); written += 2; }
        written += cf_put_pad('0', zeros);
        for (i = 0; i < n; i++) { cf_putc(body[i]); written++; }
        written += cf_put_pad(' ', pad);
    } else if (zero) {
        if (sign) { cf_putc(sch); written++; }
        if (prefix) { cf_putc('0'); cf_putc(upper ? 'X' : 'x'); written += 2; }
        written += cf_put_pad('0', pad + zeros);
        for (i = 0; i < n; i++) { cf_putc(body[i]); written++; }
    } else {
        written += cf_put_pad(' ', pad);
        if (sign) { cf_putc(sch); written++; }
        if (prefix) { cf_putc('0'); cf_putc(upper ? 'X' : 'x'); written += 2; }
        written += cf_put_pad('0', zeros);
        for (i = 0; i < n; i++) { cf_putc(body[i]); written++; }
    }
    return written;
}

/* One 32-bit integer conversion. */
static int cf_fmt_num(unsigned mag, int neg, unsigned base, int upper, int alt,
                      int plus, int space, int width, int zero, int left, int prec) {
    char body[16];
    int n = cf_utoa(mag, base, upper, body);
    if (prec == 0 && mag == 0) n = 0;
    return cf_emit_field(body, n, neg, alt ? upper : -1, alt, plus, space, width, zero, left, prec);
}

/* 64-bit value as (hi, lo) split: decimal by repeated division of the pair,
 * hex digit by digit.  No 64-bit division is needed. */
static int cf_u64_body(unsigned hi, unsigned lo, unsigned base, int upper, char *out) {
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char tmp[24];
    int n = 0, i;
    if (hi == 0 && lo == 0) tmp[n++] = '0';
    while (hi || lo) {
        if (base == 16) {
            tmp[n++] = digits[lo & 15u];
            lo = (lo >> 4) | (hi << 28);
            hi >>= 4;
        } else {
            unsigned qhi = hi / 10u, rem = hi % 10u, q = 0;
            int bit;
            for (bit = 31; bit >= 0; bit--) {
                rem = (rem << 1) | ((lo >> bit) & 1u);
                if (rem >= 10u) { rem -= 10u; q |= 1u << bit; }
            }
            tmp[n++] = (char)('0' + rem);
            hi = qhi; lo = q;
        }
    }
    for (i = 0; i < n; i++) out[i] = tmp[n - 1 - i];
    return n;
}

static int cf_fmt_num64(unsigned long long x, int neg, unsigned base, int upper,
                        int alt, int plus, int space, int width, int zero, int left, int prec) {
    char body[24];
    unsigned mag_hi, mag_lo;
    unsigned long long mag = neg ? 0ULL - x : x;
    int n;
    mag_hi = (unsigned)(mag >> 32);
    mag_lo = (unsigned)mag;
    n = cf_u64_body(mag_hi, mag_lo, base, upper, body);
    if (prec == 0 && mag == 0) n = 0;
    return cf_emit_field(body, n, neg, alt ? upper : -1, alt, plus, space, width, zero, left, prec);
}

static int cf_fmt_str(const char *s, int width, int left, int prec);

/* Truncation toward zero for a non-negative double.  Some 32-bit backends
 * convert with the FPU's default rounding mode (round to nearest), so correct
 * the result instead of relying on (int)x truncating. */
static int cf_trunc_pos(double x) {
    int r = (int)x;
    int adj = (double)r > x;
    return r - adj;
}

/* Fixed-point %f for values below 2^32.  The two words arrive in memory
 * order, so the union reassembles exactly the bit pattern the caller stored. */
static int cf_fmt_f(double v, int prec, int plus, int space, int width, int zero, int left) {
    char body[40];
    char sign = 0;
    int n = 0, i, pad, written = 0;
    int ip, fp, scale = 1;
    {
        int nan = v != v;
        if (nan) {
            const char *nan_s = "nan";
            return cf_fmt_str(nan_s, width, left, -1);
        }
    }
    {
        /* Conditional assignment to a double lowers to a float MUX, which
         * MIPS32/OR1K/PPC32 do not implement yet: take the magnitude by
         * multiplying with +/-1 instead. */
        int neg = v < 0.0;
        v = v * (double)(1 - 2 * neg);
        if (neg) sign = '-';
        else if (plus) sign = '+';
        else if (space) sign = ' ';
    }
    if (prec < 0) prec = 6;
    if (prec > 9) prec = 9;
    /* Signed conversions only: FTOU is not reliable on every 32-bit target. */
    ip = cf_trunc_pos(v);
    v = v - (double)ip;
    for (i = 0; i < prec; i++) scale *= 10;
    {
        /* Round half to even, like the hosted printf: adding 0.5 rounds an
         * exact tie away from zero (177.28125 -> 177.2813 vs the host's
         * 177.2812). */
        double scaled = v * (double)scale;
        double frac;
        fp = cf_trunc_pos(scaled);
        frac = scaled - (double)fp;
        if (frac > 0.5 || (frac == 0.5 && (fp & 1))) fp++;
    }
    if (fp >= scale) { fp -= scale; ip += 1; }
    {
        char tmp[12];
        int m = 0, x = ip;
        if (x == 0) tmp[m++] = '0';
        while (x) { tmp[m++] = (char)('0' + x % 10); x /= 10; }
        while (m) body[n++] = tmp[--m];
    }
    if (prec > 0) {
        char tmp[12];
        int m = 0, x = fp;
        body[n++] = '.';
        for (i = 0; i < prec; i++) { tmp[m++] = (char)('0' + x % 10); x /= 10; }
        while (m) body[n++] = tmp[--m];
    }
    pad = width > n + (sign ? 1 : 0) ? width - n - (sign ? 1 : 0) : 0;
    if (left) {
        if (sign) { cf_putc(sign); written++; }
        for (i = 0; i < n; i++) { cf_putc(body[i]); written++; }
        written += cf_put_pad(' ', pad);
    } else if (zero) {
        if (sign) { cf_putc(sign); written++; }
        written += cf_put_pad('0', pad);
        for (i = 0; i < n; i++) { cf_putc(body[i]); written++; }
    } else {
        written += cf_put_pad(' ', pad);
        if (sign) { cf_putc(sign); written++; }
        for (i = 0; i < n; i++) { cf_putc(body[i]); written++; }
    }
    return written;
}

static int cf_fmt_str(const char *s, int width, int left, int prec) {
    int n, pad, i, written = 0;
    if (!s) s = "(null)";
    n = (int)strlen(s);
    if (prec >= 0 && prec < n) n = prec;
    pad = width > n ? width - n : 0;
    if (!left) written += cf_put_pad(' ', pad);
    for (i = 0; i < n; i++) { cf_putc(s[i]); written++; }
    if (left) written += cf_put_pad(' ', pad);
    return written;
}

static int cf_vprintf_core(const char *fmt, const unsigned *args, int align_pairs) {
    const unsigned *ap = args;
    int written = 0, longs = 0;
    const char *p = fmt;
    while (*p) {
        int left = 0, plus = 0, space = 0, alt = 0, zero = 0, width = 0, prec = -1;
        unsigned v;
        char conv;
        if (*p != '%') { cf_putc(*p++); written++; continue; }
        p++;
        if (*p == '%') { cf_putc('%'); p++; written++; continue; }
        for (;; p++) {
            if (*p == '-') left = 1;
            else if (*p == '+') plus = 1;
            else if (*p == ' ') space = 1;
            else if (*p == '#') alt = 1;
            else if (*p == '0') zero = 1;
            else break;
        }
        while (*p >= '0' && *p <= '9') { width = width * 10 + (*p - '0'); p++; }
        if (*p == '.') {
            p++; prec = 0;
            while (*p >= '0' && *p <= '9') { prec = prec * 10 + (*p - '0'); p++; }
        }
        longs = 0;
        while (*p == 'l' || *p == 'h' || *p == 'z' || *p == 't' || *p == 'j') {
            if (*p == 'l') longs++;
            p++;
        }
        conv = *p;
        if (conv) p++;
        /* A double or 64-bit value occupies an aligned pair: in a real
         * va_list the cursor may need a pad word first. */
        if (align_pairs && (conv == 'f' || conv == 'F' ||
                            (longs >= 2 && (conv == 'd' || conv == 'i' || conv == 'u' ||
                                            conv == 'x' || conv == 'X'))))
            while ((unsigned long)ap & 4u) ap++;
        v = *ap++;
        switch (conv) {
        case 'd': case 'i': {
            int sv = (int)v;
            if (longs >= 2) {
                unsigned long long x;
                if (align_pairs) { memcpy(&x, ap - 1, 8); ap++; }
                else x = *(unsigned long long *)(unsigned long)v;
                written += cf_fmt_num64(x, (int)(x >> 63) ? 1 : 0, 10, 0, 0, plus, space,
                                        width, zero && !left && prec < 0, left, prec);
            } else {
                unsigned mag = sv < 0 ? 0u - v : v;
                written += cf_fmt_num(mag, sv < 0, 10, 0, 0, plus, space, width,
                                      zero && !left && prec < 0, left, prec);
            }
            break;
        }
        case 'u':
            if (longs >= 2) {
                unsigned long long x;
                if (align_pairs) { memcpy(&x, ap - 1, 8); ap++; }
                else x = *(unsigned long long *)(unsigned long)v;
                written += cf_fmt_num64(x, 0, 10, 0, 0, plus, space, width,
                                        zero && !left && prec < 0, left, prec);
            } else {
                written += cf_fmt_num(v, 0, 10, 0, 0, plus, space, width,
                                      zero && !left && prec < 0, left, prec);
            }
            break;
        case 'x':
        case 'X':
            if (longs >= 2) {
                unsigned long long x;
                if (align_pairs) { memcpy(&x, ap - 1, 8); ap++; }
                else x = *(unsigned long long *)(unsigned long)v;
                written += cf_fmt_num64(x, 0, 16, conv == 'X', alt, 0, 0, width,
                                        zero && !left && prec < 0, left, prec);
            } else {
                written += cf_fmt_num(v, 0, 16, conv == 'X', alt, 0, 0, width,
                                      zero && !left && prec < 0, left, prec);
            }
            break;
        case 'o':
            written += cf_fmt_num(v, 0, 8, 0, alt, 0, 0, width,
                                  zero && !left && prec < 0, left, prec);
            break;
        case 'f': case 'F': {
            /* The two words arrive in memory order; reassemble the double
             * through memcpy so the word accesses cannot be forwarded. */
            unsigned pair[2];
            double d;
            pair[0] = v;
            pair[1] = *ap++;
            memcpy(&d, pair, 8);
            written += cf_fmt_f(d, prec, plus, space, width,
                                zero && !left, left);
            break;
        }
        case 'c': {
            int pad = width > 1 ? width - 1 : 0;
            if (!left) written += cf_put_pad(' ', pad);
            cf_putc((int)(v & 0xFFu)); written++;
            if (left) written += cf_put_pad(' ', pad);
            break;
        }
        case 's':
            written += cf_fmt_str((const char *)v, width, left, prec);
            break;
        case 'p':
            cf_putc('0'); cf_putc('x'); written += 2;
            written += cf_fmt_num(v, 0, 16, 0, 0, 0, 0, 0, 0, 1, -1);
            break;
        default:
            break;
        }
    }
    return written;
}

int __cf_printf8(const char *fmt, unsigned a0, unsigned a1, unsigned a2, unsigned a3,
                 unsigned a4, unsigned a5, unsigned a6, unsigned a7) {
    unsigned args[8];
    args[0] = a0; args[1] = a1; args[2] = a2; args[3] = a3;
    args[4] = a4; args[5] = a5; args[6] = a6; args[7] = a7;
    return cf_vprintf_core(fmt, args, 0);
}

int __cf_printf16(const char *fmt, unsigned a0, unsigned a1, unsigned a2, unsigned a3,
                  unsigned a4, unsigned a5, unsigned a6, unsigned a7, unsigned a8,
                  unsigned a9, unsigned a10, unsigned a11, unsigned a12, unsigned a13,
                  unsigned a14, unsigned a15) {
    unsigned args[16];
    args[0] = a0; args[1] = a1; args[2] = a2; args[3] = a3;
    args[4] = a4; args[5] = a5; args[6] = a6; args[7] = a7;
    args[8] = a8; args[9] = a9; args[10] = a10; args[11] = a11;
    args[12] = a12; args[13] = a13; args[14] = a14; args[15] = a15;
    return cf_vprintf_core(fmt, args, 0);
}

static int cf_snprintf_buf(char *buf, unsigned cap, const char *fmt,
                           const unsigned *args, int align_pairs) {
    cf_out_buf = buf;
    cf_out_cap = cap;
    cf_out_len = 0;
    cf_vprintf_core(fmt, args, align_pairs);
    if (cap) buf[cf_out_len < cap ? cf_out_len : cap - 1] = 0;
    cf_out_buf = 0;
    return (int)cf_out_len;
}

/* vsnprintf: the va_list is a plain pointer into the saved argument area on
 * these targets, so it is walked like the flat word arrays above, except
 * that doubles and 64-bit values sit at an aligned pair. */
int vsnprintf(char *buf, unsigned cap, const char *fmt, char *ap) {
    return cf_snprintf_buf(buf, cap, fmt, (const unsigned *)ap, 1);
}

int __cf_snprintf8(char *buf, unsigned cap, const char *fmt,
                   unsigned a0, unsigned a1, unsigned a2, unsigned a3,
                   unsigned a4, unsigned a5, unsigned a6, unsigned a7) {
    unsigned args[8];
    args[0] = a0; args[1] = a1; args[2] = a2; args[3] = a3;
    args[4] = a4; args[5] = a5; args[6] = a6; args[7] = a7;
    return cf_snprintf_buf(buf, cap, fmt, args, 0);
}

int __cf_snprintf16(char *buf, unsigned cap, const char *fmt,
                    unsigned a0, unsigned a1, unsigned a2, unsigned a3,
                    unsigned a4, unsigned a5, unsigned a6, unsigned a7,
                    unsigned a8, unsigned a9, unsigned a10, unsigned a11,
                    unsigned a12, unsigned a13, unsigned a14, unsigned a15) {
    unsigned args[16];
    args[0] = a0; args[1] = a1; args[2] = a2; args[3] = a3;
    args[4] = a4; args[5] = a5; args[6] = a6; args[7] = a7;
    args[8] = a8; args[9] = a9; args[10] = a10; args[11] = a11;
    args[12] = a12; args[13] = a13; args[14] = a14; args[15] = a15;
    return cf_snprintf_buf(buf, cap, fmt, args, 0);
}
