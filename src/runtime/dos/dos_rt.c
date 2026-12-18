/* ============================================================================
 * CFabric — freestanding MS-DOS C runtime (8086, small model)
 *
 * Compiled into the program's single translation unit when the source uses a
 * libc facility that the emitter's INT 21h primitives do not implement
 * directly.  Only the 16-bit DOS subset is used: 16-bit int/pointers, 32-bit
 * long, no floating point, no 64-bit integers.  Console byte I/O goes through
 * the compiler-recognized putchar/getchar primitives (INT 21h AH=02/01).
 *
 * The preprocessor guards are selected by src/frontend/c/c_pipeline.c so a
 * program only pays for the runtime groups it names.
 * ============================================================================ */

int putchar(int c);
int getchar(void);
void exit(int status);

int dos_open(const char *path, int mode);
int dos_creat(const char *path, int attr);
int dos_close(int fd);
int dos_read(int fd, void *buf, unsigned int count);
int dos_write(int fd, const void *buf, unsigned int count);
int dos_lseek(int fd, unsigned int offset, int origin);
int dos_unlink(const char *path);
int dos_rename(const char *oldpath, const char *newpath);

#ifdef CF_DOS_NEED_FMT
/* ------------------------------------------------------------------------- */
/* Output sink & printf family                                               */
/* ------------------------------------------------------------------------- */
struct __cf_out {
    char *buf;
    unsigned int cap;
    unsigned int len;
    int console;
    int fd;
};

static void __cf_putc(struct __cf_out *o, int c) {
    if (o->console) {
        putchar(c);
    } else if (o->fd >= 0) {
        char ch = (char)c;
        dos_write(o->fd, &ch, 1u);
    } else if (o->cap != 0u && o->len + 1u < o->cap) {
        o->buf[o->len] = (char)c;
    }
    o->len++;
}

static void __cf_puts_out(struct __cf_out *o, const char *s) {
    while (*s) __cf_putc(o, *s++);
}

static void __cf_pad(struct __cf_out *o, int c, int n) {
    while (n > 0) { __cf_putc(o, c); n--; }
}

static const char __cf_dig_lower[] = "0123456789abcdef";
static const char __cf_dig_upper[] = "0123456789ABCDEF";

/* Emit an unsigned 16-bit value in the given base with width/padding. */
static void __cf_fmt_u16(struct __cf_out *o, unsigned int v, unsigned int base,
                         int upper, int neg, int width, int zero, int left,
                         int plus, int space, int alt) {
    char tmp[18];
    int n = 0;
    const char *dig = upper ? __cf_dig_upper : __cf_dig_lower;
    if (v == 0u) tmp[n++] = '0';
    else {
        while (v) {
            tmp[n++] = dig[v % base];
            v = v / base;
        }
    }
    char sign = 0;
    if (neg) sign = '-';
    else if (plus) sign = '+';
    else if (space) sign = ' ';
    const char *pfx = "";
    if (alt && base == 16u) pfx = upper ? "0X" : "0x";
    else if (alt && base == 8u) pfx = "0";
    int plen = (sign ? 1 : 0) + (pfx[0] ? (base == 16u ? 2 : 1) : 0);
    int total = n + plen;
    int pad = width > total ? width - total : 0;
    if (!left && !zero) __cf_pad(o, ' ', pad);
    if (sign) __cf_putc(o, sign);
    if (pfx[0]) { __cf_putc(o, pfx[0]); if (pfx[1]) __cf_putc(o, pfx[1]); }
    if (!left && zero) __cf_pad(o, '0', pad);
    while (n > 0) __cf_putc(o, tmp[--n]);
    if (left) __cf_pad(o, ' ', pad);
}

/* Divide a 32-bit value (hi:lo) by 10 without 32-bit arithmetic, returning
 * the remainder and leaving the quotient in *hi:*lo.  Keeping this in 16-bit
 * limbs avoids the wide-division helper (which is ~8 KB of 8086 code). */
static unsigned int __cf_udiv10(unsigned int *hi, unsigned int *lo) {
    unsigned int dh = *hi, dl = *lo;
    unsigned int qh = 0, ql = 0, r = 0;
    int i;
    for (i = 0; i < 32; i++) {
        r = (r << 1) | (dh >> 15);
        dh = (dh << 1) | (dl >> 15);
        dl = dl << 1;
        qh = (qh << 1) | (ql >> 15);
        ql = ql << 1;
        if (r >= 10u) { r -= 10u; ql |= 1u; }
    }
    *hi = qh;
    *lo = ql;
    return r;
}

/* Emit an unsigned 32-bit value in the given base. */
static void __cf_fmt_u32(struct __cf_out *o, unsigned long v, unsigned int base,
                         int upper, int neg, int width, int zero, int left,
                         int plus, int space, int alt) {
    char tmp[34];
    int n = 0;
    const char *dig = upper ? __cf_dig_upper : __cf_dig_lower;
    unsigned int hi = (unsigned int)(v >> 16);
    unsigned int lo = (unsigned int)v;
    if (base == 16u) {
        if ((hi | lo) == 0u) tmp[n++] = '0';
        else {
            while ((hi | lo) != 0u) {
                tmp[n++] = dig[lo & 15u];
                lo = (hi << 12) | (lo >> 4);
                hi = hi >> 4;
            }
        }
    } else if (base == 8u) {
        if ((hi | lo) == 0u) tmp[n++] = '0';
        else {
            while ((hi | lo) != 0u) {
                tmp[n++] = dig[lo & 7u];
                lo = (hi << 13) | (lo >> 3);
                hi = hi >> 3;
            }
        }
    } else {
        if ((hi | lo) == 0u) tmp[n++] = '0';
        else {
            while ((hi | lo) != 0u) {
                unsigned int r = __cf_udiv10(&hi, &lo);
                tmp[n++] = dig[r];
            }
        }
    }
    char sign = 0;
    if (neg) sign = '-';
    else if (plus) sign = '+';
    else if (space) sign = ' ';
    const char *pfx = "";
    if (alt && base == 16u) pfx = upper ? "0X" : "0x";
    else if (alt && base == 8u) pfx = "0";
    int plen = (sign ? 1 : 0) + (pfx[0] ? (base == 16u ? 2 : 1) : 0);
    int total = n + plen;
    int pad = width > total ? width - total : 0;
    if (!left && !zero) __cf_pad(o, ' ', pad);
    if (sign) __cf_putc(o, sign);
    if (pfx[0]) { __cf_putc(o, pfx[0]); if (pfx[1]) __cf_putc(o, pfx[1]); }
    if (!left && zero) __cf_pad(o, '0', pad);
    while (n > 0) __cf_putc(o, tmp[--n]);
    if (left) __cf_pad(o, ' ', pad);
}

/* Print a signed exponent number beneath a mantissa/sign prefix. */
static void __cf_out_number(struct __cf_out *o, const char *buf, int len, int width,
                            int zero, int left, int signpos) {
    int pad = width > len ? width - len : 0;
    if (!left && !zero) __cf_pad(o, ' ', pad);
    if (signpos) {
        __cf_putc(o, buf[0]);
        buf++;
        len--;
    }
    if (!left && zero) __cf_pad(o, '0', pad);
    {
        int i;
        for (i = 0; i < len; i++) __cf_putc(o, buf[i]);
    }
    if (left) __cf_pad(o, ' ', pad);
}

/* Emit a double in %f format (rounding to the requested fraction digits). */
static void __cf_fmt_double(struct __cf_out *o, double v, int upper, int width,
                            int zero, int left, int plus, int space, int prec) {
    char buf[48];
    int n = 0;
    int signpos = 0;
    char sign = 0;
    int neg = v < 0.0;
    if (neg) { sign = '-'; v = -v; }
    else if (plus) sign = '+';
    else if (space) sign = ' ';
    if (v != v) {
        buf[0] = sign ? sign : 0;
        if (sign) { buf[1] = 'n'; buf[2] = 'a'; buf[3] = 'n'; n = 4; signpos = 1; }
        else { buf[0] = 'n'; buf[1] = 'a'; buf[2] = 'n'; n = 3; }
        if (upper) { int k = signpos; buf[k]--; buf[k+1]--; buf[k+2]--; }
        __cf_out_number(o, buf, n, width, zero, left, signpos);
        return;
    }
    if (v > 1.7976931348623157e+308) {
        buf[0] = sign ? sign : 0;
        if (sign) { buf[1] = 'i'; buf[2] = 'n'; buf[3] = 'f'; n = 4; signpos = 1; }
        else { buf[0] = 'i'; buf[1] = 'n'; buf[2] = 'f'; n = 3; }
        if (upper) { int k = signpos; buf[k] -= 32; buf[k+1] -= 32; buf[k+2] -= 32; }
        __cf_out_number(o, buf, n, width, zero, left, signpos);
        return;
    }
    if (prec < 0) prec = 6;
    if (prec > 12) prec = 12;
    /* Very large magnitudes fall back to exponent form to stay in range. */
    if (v >= 4294967295.0) {
        /* handled by the caller's %e path through this helper's tail */
        int exp = 0;
        while (v >= 10.0) { v /= 10.0; exp++; }
        n = 0;
        if (sign) { buf[n++] = sign; signpos = 1; }
        int d0 = (int)v;
        buf[n++] = (char)('0' + d0);
        if (prec > 0) {
            buf[n++] = '.';
            double frac = v - (double)d0;
            int i;
            for (i = 0; i < prec; i++) {
                frac *= 10.0;
                int dg = (int)frac;
                if (dg < 0) dg = 0; if (dg > 9) dg = 9;
                buf[n++] = (char)('0' + dg);
                frac -= (double)dg;
            }
        }
        buf[n++] = upper ? 'E' : 'e';
        buf[n++] = exp < 0 ? '-' : '+';
        if (exp < 0) exp = -exp;
        if (exp >= 100) { buf[n++] = (char)('0' + exp / 100); exp %= 100; }
        buf[n++] = (char)('0' + exp / 10);
        buf[n++] = (char)('0' + exp % 10);
        __cf_out_number(o, buf, n, width, zero, left, signpos);
        return;
    }
    {
        double scale = 1.0;
        int k;
        for (k = 0; k < prec; k++) scale *= 10.0;
        double rv = v + 0.5 / scale;
        unsigned long ip = (unsigned long)rv;
        double frac = rv - (double)ip;
        if (prec > 0) frac = frac < 0.0 ? 0.0 : frac;
        char idig[16];
        int ni = 0;
        unsigned int hi = (unsigned int)(ip >> 16);
        unsigned int lo = (unsigned int)ip;
        if ((hi | lo) == 0u) idig[ni++] = '0';
        while ((hi | lo) != 0u) {
            unsigned int r = __cf_udiv10(&hi, &lo);
            idig[ni++] = (char)('0' + r);
        }
        if (sign) { buf[n++] = sign; signpos = 1; }
        while (ni > 0) buf[n++] = idig[--ni];
        if (prec > 0) {
            buf[n++] = '.';
            int i;
            for (i = 0; i < prec; i++) {
                frac *= 10.0;
                int dg = (int)frac;
                if (dg < 0) dg = 0;
                if (dg > 9) dg = 9;
                buf[n++] = (char)('0' + dg);
                frac -= (double)dg;
            }
        }
        __cf_out_number(o, buf, n, width, zero, left, signpos);
    }
}

static void __cf_fmt_double_e(struct __cf_out *o, double v, int upper, int width,
                              int zero, int left, int plus, int space, int prec) {
    char buf[48];
    int n = 0, signpos = 0;
    char sign = 0;
    int neg = v < 0.0;
    if (neg) { sign = '-'; v = -v; }
    else if (plus) sign = '+';
    else if (space) sign = ' ';
    if (v != v) {
        if (sign) { buf[n++] = sign; signpos = 1; }
        buf[n++] = upper ? 'N' : 'n'; buf[n++] = upper ? 'A' : 'a'; buf[n++] = upper ? 'N' : 'n';
        __cf_out_number(o, buf, n, width, zero, left, signpos);
        return;
    }
    if (v > 1.7976931348623157e+308) {
        if (sign) { buf[n++] = sign; signpos = 1; }
        buf[n++] = upper ? 'I' : 'i'; buf[n++] = upper ? 'N' : 'n'; buf[n++] = upper ? 'F' : 'f';
        __cf_out_number(o, buf, n, width, zero, left, signpos);
        return;
    }
    if (prec < 0) prec = 6;
    if (prec > 12) prec = 12;
    int exp = 0;
    if (v != 0.0) {
        while (v >= 10.0) { v /= 10.0; exp++; }
        while (v < 1.0) { v *= 10.0; exp--; }
    }
    if (sign) { buf[n++] = sign; signpos = 1; }
    int d0 = (int)v;
    if (d0 > 9) d0 = 9;
    buf[n++] = (char)('0' + d0);
    if (prec > 0) {
        buf[n++] = '.';
        double frac = v - (double)d0;
        int i;
        for (i = 0; i < prec; i++) {
            frac *= 10.0;
            int dg = (int)frac;
            if (dg < 0) dg = 0;
            if (dg > 9) dg = 9;
            buf[n++] = (char)('0' + dg);
            frac -= (double)dg;
        }
    }
    buf[n++] = upper ? 'E' : 'e';
    buf[n++] = exp < 0 ? '-' : '+';
    if (exp < 0) exp = -exp;
    if (exp >= 100) { buf[n++] = (char)('0' + exp / 100); exp %= 100; }
    buf[n++] = (char)('0' + exp / 10);
    buf[n++] = (char)('0' + exp % 10);
    __cf_out_number(o, buf, n, width, zero, left, signpos);
}

static int __cf_vformat(struct __cf_out *o, const char *fmt, va_list ap) {
    const char *p = fmt;
    while (*p) {
        if (*p != '%') {
            __cf_putc(o, *p++);
            continue;
        }
        p++;
        if (*p == '%') { __cf_putc(o, '%'); p++; continue; }
        int left = 0, zero = 0, plus = 0, space = 0, alt = 0;
        for (;;) {
            if (*p == '-') { left = 1; p++; }
            else if (*p == '0') { zero = 1; p++; }
            else if (*p == '+') { plus = 1; p++; }
            else if (*p == ' ') { space = 1; p++; }
            else if (*p == '#') { alt = 1; p++; }
            else break;
        }
        int width = 0;
        while (*p >= '0' && *p <= '9') {
            width = width * 10 + (*p - '0');
            p++;
        }
        int prec = -1;
        if (*p == '.') {
            p++;
            prec = 0;
            while (*p >= '0' && *p <= '9') {
                prec = prec * 10 + (*p - '0');
                p++;
            }
        }
        int lng = 0, shrt = 0;
        if (*p == 'l') { lng = 1; p++; if (*p == 'l') { lng = 2; p++; } }
        else if (*p == 'h') { shrt = 1; p++; if (*p == 'h') p++; }
        char conv = *p;
        if (!conv) break;
        p++;
        if (conv == 'd' || conv == 'i') {
            if (lng >= 2) continue;
            if (lng == 1) {
                long v = va_arg(ap, long);
                int neg = v < 0l;
                unsigned long u = neg ? (unsigned long)(0ul - (unsigned long)v) : (unsigned long)v;
                __cf_fmt_u32(o, u, 10u, 0, neg, width, zero, left, plus, space, 0);
            } else {
                int v = va_arg(ap, int);
                if (shrt) v = (short)v;
                int neg = v < 0;
                unsigned int u = (unsigned int)v;
                if (neg) u = 0u - u;
                __cf_fmt_u16(o, u, 10u, 0, neg, width, zero, left, plus, space, 0);
            }
        } else if (conv == 'u' || conv == 'x' || conv == 'X' || conv == 'o') {
            if (lng >= 2) continue;
            unsigned int base = conv == 'o' ? 8u : (conv == 'u' ? 10u : 16u);
            int upper = conv == 'X';
            if (lng == 1) {
                unsigned long u = va_arg(ap, unsigned long);
                __cf_fmt_u32(o, u, base, upper, 0, width, zero, left, plus, space, alt);
            } else {
                unsigned int u = va_arg(ap, unsigned int);
                if (shrt) u &= 255u;
                __cf_fmt_u16(o, u, base, upper, 0, width, zero, left, plus, space, alt);
            }
        } else if (conv == 'c') {
            int c = va_arg(ap, int);
            int pad = width > 1 ? width - 1 : 0;
            if (!left) __cf_pad(o, ' ', pad);
            __cf_putc(o, c);
            if (left) __cf_pad(o, ' ', pad);
        } else if (conv == 's') {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            unsigned int n = 0;
            while (s[n] && (prec < 0 || (int)n < prec)) n++;
            int pad = width > (int)n ? width - (int)n : 0;
            if (!left) __cf_pad(o, ' ', pad);
            unsigned int k = 0;
            while (k < n) __cf_putc(o, s[k++]);
            if (left) __cf_pad(o, ' ', pad);
        } else if (conv == 'f' || conv == 'F') {
            double dv = va_arg(ap, double);
            __cf_fmt_double(o, dv, conv == 'F', width, zero, left, plus, space, prec);
        } else if (conv == 'e' || conv == 'E') {
            double dv = va_arg(ap, double);
            if (lng == 1) { /* %le is the same as %e for printf */ }
            __cf_fmt_double_e(o, dv, conv == 'E', width, zero, left, plus, space, prec);
        } else if (conv == 'g' || conv == 'G') {
            double dv = va_arg(ap, double);
            int p = prec < 0 ? 6 : prec;
            int use_e = 0;
            double av = dv < 0.0 ? -dv : dv;
            if (av != 0.0) {
                int ex = 0;
                while (av >= 10.0) { av /= 10.0; ex++; }
                while (av < 1.0) { av *= 10.0; ex--; }
                if (ex < -4 || ex >= p) use_e = 1;
            }
            if (use_e) __cf_fmt_double_e(o, dv, conv == 'G', width, zero, left, plus, space, p - 1);
            else __cf_fmt_double(o, dv, conv == 'G', width, zero, left, plus, space, p - 1);
        } else if (conv == 'p') {
            unsigned int u = (unsigned int)va_arg(ap, void *);
            char hex[5];
            int i;
            for (i = 0; i < 4; i++) {
                unsigned int d = (u >> (12 - i * 4)) & 15u;
                hex[i] = __cf_dig_lower[d];
            }
            hex[4] = 0;
            __cf_puts_out(o, "0x");
            __cf_puts_out(o, hex);
        } else {
            __cf_putc(o, '%');
            __cf_putc(o, conv);
        }
    }
    return (int)o->len;
}

int printf(const char *fmt, ...) {
    struct __cf_out o;
    va_list ap;
    o.buf = 0; o.cap = 0; o.len = 0; o.console = 1; o.fd = -1;
    va_start(ap, fmt);
    int n = __cf_vformat(&o, fmt, ap);
    va_end(ap);
    return n;
}

int vprintf(const char *fmt, va_list ap) {
    struct __cf_out o;
    o.buf = 0; o.cap = 0; o.len = 0; o.console = 1; o.fd = -1;
    return __cf_vformat(&o, fmt, ap);
}

int sprintf(char *dst, const char *fmt, ...) {
    struct __cf_out o;
    va_list ap;
    o.buf = dst; o.cap = 65535u; o.len = 0; o.console = 0; o.fd = -1;
    va_start(ap, fmt);
    int n = __cf_vformat(&o, fmt, ap);
    va_end(ap);
    if ((unsigned int)n < o.cap) dst[n] = 0;
    else dst[o.cap - 1u] = 0;
    return n;
}

int vsprintf(char *dst, const char *fmt, va_list ap) {
    struct __cf_out o;
    o.buf = dst; o.cap = 65535u; o.len = 0; o.console = 0; o.fd = -1;
    int n = __cf_vformat(&o, fmt, ap);
    if ((unsigned int)n < o.cap) dst[n] = 0;
    else dst[o.cap - 1u] = 0;
    return n;
}

int snprintf(char *dst, unsigned int cap, const char *fmt, ...) {
    struct __cf_out o;
    va_list ap;
    o.buf = dst; o.cap = cap; o.len = 0; o.console = 0; o.fd = -1;
    va_start(ap, fmt);
    int n = __cf_vformat(&o, fmt, ap);
    va_end(ap);
    if (cap != 0u) {
        if ((unsigned int)n < cap) dst[n] = 0;
        else dst[cap - 1u] = 0;
    }
    return n;
}

int vsnprintf(char *dst, unsigned int cap, const char *fmt, va_list ap) {
    struct __cf_out o;
    o.buf = dst; o.cap = cap; o.len = 0; o.console = 0; o.fd = -1;
    int n = __cf_vformat(&o, fmt, ap);
    if (cap != 0u) {
        if ((unsigned int)n < cap) dst[n] = 0;
        else dst[cap - 1u] = 0;
    }
    return n;
}
#endif /* CF_DOS_NEED_FMT */

#ifdef CF_DOS_NEED_PUTS
int puts(const char *s) {
    while (*s) putchar(*s++);
    putchar('\n');
    return 0;
}
#endif

#ifdef CF_DOS_NEED_FILE
/* ------------------------------------------------------------------------- */
/* stdio.h file handles (DOS INT 21h handle services)                      */
/* ------------------------------------------------------------------------- */
struct __cf_dos_file {
    int fd;
    int eof;
    int err;
};

struct __cf_dos_file __cf_stdin = { 0, 0, 0 };
struct __cf_dos_file __cf_stdout = { 1, 0, 0 };
struct __cf_dos_file __cf_stderr = { 2, 0, 0 };

static struct __cf_dos_file __cf_files[8];
static unsigned int __cf_file_used[8];

static void __cf_reset_file(struct __cf_dos_file *f, int fd) {
    f->fd = fd;
    f->eof = 0;
    f->err = 0;
}

struct __cf_dos_file *__cf_alloc_file(void) {
    int i;
    for (i = 0; i < 8; i++) {
        if (!__cf_file_used[i]) {
            __cf_file_used[i] = 1;
            return &__cf_files[i];
        }
    }
    return 0;
}

struct __cf_dos_file *fopen(const char *path, const char *mode) {
    if (!path || !mode) return 0;
    struct __cf_dos_file *f = __cf_alloc_file();
    if (!f) return 0;
    int fd = -1;
    char m = mode[0];
    if (m == 'r') {
        fd = dos_open(path, 0);
    } else if (m == 'w') {
        fd = dos_creat(path, 0);
    } else if (m == 'a') {
        fd = dos_open(path, 2);
        if (fd < 0) fd = dos_creat(path, 0);
        if (fd >= 0) dos_lseek(fd, 0u, 2);
    }
    if (fd < 0) {
        __cf_file_used[(unsigned int)(f - __cf_files)] = 0;
        return 0;
    }
    __cf_reset_file(f, fd);
    return f;
}

int fclose(struct __cf_dos_file *f) {
    if (!f) return -1;
    if (f == &__cf_stdin || f == &__cf_stdout || f == &__cf_stderr) return 0;
    int r = dos_close(f->fd);
    unsigned int i;
    for (i = 0; i < 8; i++) {
        if (&__cf_files[i] == f) __cf_file_used[i] = 0;
    }
    f->fd = -1;
    return r < 0 ? -1 : 0;
}

unsigned int fread(void *ptr, unsigned int size, unsigned int count, struct __cf_dos_file *f) {
    if (!f || !ptr || size == 0u || count == 0u) return 0u;
    if (count > 65535u / size) return 0u;
    unsigned int total = size * count;
    int n = dos_read(f->fd, ptr, total);
    if (n < 0) { f->err = 1; return 0u; }
    if ((unsigned int)n < total) f->eof = 1;
    return (unsigned int)n / size;
}

unsigned int fwrite(const void *ptr, unsigned int size, unsigned int count, struct __cf_dos_file *f) {
    if (!f || !ptr || size == 0u || count == 0u) return 0u;
    if (count > 65535u / size) return 0u;
    unsigned int total = size * count;
    int n = dos_write(f->fd, ptr, total);
    if (n < 0) { f->err = 1; return 0u; }
    return (unsigned int)n / size;
}

int fgetc(struct __cf_dos_file *f) {
    if (!f) return -1;
    unsigned char c;
    int n = dos_read(f->fd, &c, 1u);
    if (n <= 0) {
        if (n == 0) f->eof = 1;
        else f->err = 1;
        return -1;
    }
    return (int)c;
}

int fputc(int c, struct __cf_dos_file *f) {
    if (!f) return -1;
    unsigned char ch = (unsigned char)c;
    int n = dos_write(f->fd, &ch, 1u);
    if (n == 1) return c;
    f->err = 1;
    return -1;
}

char *fgets(char *s, int n, struct __cf_dos_file *f) {
    if (!s || n <= 0 || !f) return 0;
    int i = 0;
    while (i + 1 < n) {
        int c = fgetc(f);
        if (c < 0) break;
        s[i++] = (char)c;
        if (c == '\n') break;
    }
    if (i == 0) return 0;
    s[i] = 0;
    return s;
}

int fputs(const char *s, struct __cf_dos_file *f) {
    if (!f || !s) return -1;
    unsigned int n = 0;
    while (s[n]) n++;
    int w = dos_write(f->fd, s, n);
    return w < 0 ? -1 : 0;
}

int feof(struct __cf_dos_file *f) { return f ? f->eof : 0; }
int ferror(struct __cf_dos_file *f) { return f ? f->err : 0; }
void clearerr(struct __cf_dos_file *f) { if (f) { f->eof = 0; f->err = 0; } }
int fflush(struct __cf_dos_file *f) { (void)f; return 0; }

int fseek(struct __cf_dos_file *f, long offset, int whence) {
    if (!f) return -1;
    int r = dos_lseek(f->fd, (unsigned int)offset, whence);
    if (r < 0) return -1;
    f->eof = 0;
    return 0;
}

long ftell(struct __cf_dos_file *f) {
    if (!f) return -1l;
    int r = dos_lseek(f->fd, 0u, 1);
    if (r < 0) return -1l;
    return (long)r;
}

void rewind(struct __cf_dos_file *f) {
    if (!f) return;
    dos_lseek(f->fd, 0u, 0);
    f->eof = 0;
    f->err = 0;
}

int remove(const char *path) { return dos_unlink(path) < 0 ? -1 : 0; }
int rename(const char *oldpath, const char *newpath) {
    return dos_rename(oldpath, newpath) < 0 ? -1 : 0;
}

#ifdef CF_DOS_NEED_FMT
int fprintf(struct __cf_dos_file *f, const char *fmt, ...) {
    if (!f) return -1;
    struct __cf_out o;
    va_list ap;
    o.buf = 0; o.cap = 0; o.len = 0; o.console = 0; o.fd = f->fd;
    va_start(ap, fmt);
    int n = __cf_vformat(&o, fmt, ap);
    va_end(ap);
    return n;
}

int vfprintf(struct __cf_dos_file *f, const char *fmt, va_list ap) {
    if (!f) return -1;
    struct __cf_out o;
    o.buf = 0; o.cap = 0; o.len = 0; o.console = 0; o.fd = f->fd;
    return __cf_vformat(&o, fmt, ap);
}
#endif /* CF_DOS_NEED_FMT */
#endif /* CF_DOS_NEED_FILE */

#ifdef CF_DOS_NEED_STR
/* ------------------------------------------------------------------------- */
/* string.h                                                                  */
/* ------------------------------------------------------------------------- */
unsigned int strlen(const char *s) {
    unsigned int n = 0;
    while (s[n]) n++;
    return n;
}

char *strcpy(char *dst, const char *src) {
    char *r = dst;
    while ((*dst++ = *src++) != 0) { }
    return r;
}

char *strncpy(char *dst, const char *src, unsigned int n) {
    char *r = dst;
    while (n != 0u && *src) {
        *dst++ = *src++;
        n--;
    }
    while (n != 0u) {
        *dst++ = 0;
        n--;
    }
    return r;
}

char *strcat(char *dst, const char *src) {
    char *r = dst;
    while (*dst) dst++;
    while ((*dst++ = *src++) != 0) { }
    return r;
}

char *strncat(char *dst, const char *src, unsigned int n) {
    char *r = dst;
    while (*dst) dst++;
    while (n != 0u && *src) {
        *dst++ = *src++;
        n--;
    }
    *dst = 0;
    return r;
}

int strcmp(const char *a, const char *b) {
    for (;;) {
        unsigned int ca = (unsigned char)*a++;
        unsigned int cb = (unsigned char)*b++;
        if (ca != cb) return ca < cb ? -1 : 1;
        if (!ca) return 0;
    }
}

int strncmp(const char *a, const char *b, unsigned int n) {
    while (n != 0u) {
        unsigned int ca = (unsigned char)*a++;
        unsigned int cb = (unsigned char)*b++;
        if (ca != cb) return ca < cb ? -1 : 1;
        if (!ca) return 0;
        n--;
    }
    return 0;
}

char *strchr(const char *s, int c) {
    char ch = (char)c;
    for (;;) {
        if (*s == ch) return (char *)s;
        if (!*s) return 0;
        s++;
    }
}

char *strrchr(const char *s, int c) {
    char ch = (char)c;
    const char *last = 0;
    for (;;) {
        if (*s == ch) last = s;
        if (!*s) break;
        s++;
    }
    return (char *)last;
}

char *strstr(const char *hay, const char *needle) {
    unsigned int i;
    if (!*needle) return (char *)hay;
    while (*hay) {
        i = 0;
        while (needle[i] && hay[i] == needle[i]) i++;
        if (!needle[i]) return (char *)hay;
        hay++;
    }
    return 0;
}

void *memcpy(void *dst, const void *src, unsigned int n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    while (n != 0u) {
        *d++ = *s++;
        n--;
    }
    return dst;
}

void *memmove(void *dst, const void *src, unsigned int n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    if (d < s) {
        while (n != 0u) { *d++ = *s++; n--; }
    } else if (d > s) {
        d += n;
        s += n;
        while (n != 0u) { d--; s--; *d = *s; n--; }
    }
    return dst;
}

void *memset(void *dst, int c, unsigned int n) {
    unsigned char *d = (unsigned char *)dst;
    unsigned char v = (unsigned char)c;
    while (n != 0u) {
        *d++ = v;
        n--;
    }
    return dst;
}

int memcmp(const void *a, const void *b, unsigned int n) {
    const unsigned char *pa = (const unsigned char *)a;
    const unsigned char *pb = (const unsigned char *)b;
    while (n != 0u) {
        if (*pa != *pb) return *pa < *pb ? -1 : 1;
        pa++;
        pb++;
        n--;
    }
    return 0;
}

void *memchr(const void *s, int c, unsigned int n) {
    const unsigned char *p = (const unsigned char *)s;
    unsigned char v = (unsigned char)c;
    while (n != 0u) {
        if (*p == v) return (void *)p;
        p++;
        n--;
    }
    return 0;
}
#endif /* CF_DOS_NEED_STR */

#ifdef CF_DOS_NEED_CTYPE
/* ------------------------------------------------------------------------- */
/* ctype.h                                                                   */
/* ------------------------------------------------------------------------- */
int isdigit(int c) { return c >= '0' && c <= '9'; }
int islower(int c) { return c >= 'a' && c <= 'z'; }
int isupper(int c) { return c >= 'A' && c <= 'Z'; }
int isalpha(int c) { return islower(c) || isupper(c); }
int isalnum(int c) { return isalpha(c) || isdigit(c); }
int isspace(int c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }
int isblank(int c) { return c == ' ' || c == '\t'; }
int iscntrl(int c) { return (c >= 0 && c < 32) || c == 127; }
int isprint(int c) { return c >= 32 && c < 127; }
int isgraph(int c) { return c > 32 && c < 127; }
int ispunct(int c) { return isgraph(c) && !isalnum(c); }
int isxdigit(int c) { return isdigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
int tolower(int c) { return isupper(c) ? c - 'A' + 'a' : c; }
int toupper(int c) { return islower(c) ? c - 'a' + 'A' : c; }
#endif /* CF_DOS_NEED_CTYPE */

#ifdef CF_DOS_NEED_ALLOC
/* ------------------------------------------------------------------------- */
/* malloc / free                                                             */
/* ------------------------------------------------------------------------- */
struct __cf_blk {
    unsigned int size;
    struct __cf_blk *next;
};

#define CF_DOS_HEAP_WORDS 6144

static unsigned int __cf_heap[CF_DOS_HEAP_WORDS];
static struct __cf_blk *__cf_free_list;

static void __cf_heap_init(void) {
    __cf_free_list = (struct __cf_blk *)__cf_heap;
    __cf_free_list->size = CF_DOS_HEAP_WORDS * 2u;
    __cf_free_list->next = 0;
}

void *malloc(unsigned int n) {
    if (!__cf_free_list) __cf_heap_init();
    if (n == 0u) n = 2u;
    unsigned int need = (n + 1u) & ~1u;
    need += 4u;
    struct __cf_blk **pp = &__cf_free_list;
    while (*pp) {
        struct __cf_blk *b = *pp;
        if (b->size >= need) {
            if (b->size - need >= 8u) {
                struct __cf_blk *rest = (struct __cf_blk *)((unsigned char *)b + need);
                rest->size = b->size - need;
                rest->next = b->next;
                *pp = rest;
                b->size = need;
            } else {
                *pp = b->next;
            }
            b->next = 0;
            return (void *)((unsigned char *)b + 4);
        }
        pp = &b->next;
    }
    return 0;
}

void free(void *p) {
    if (!p) return;
    struct __cf_blk *b = (struct __cf_blk *)((unsigned char *)p - 4);
    struct __cf_blk **pp = &__cf_free_list;
    struct __cf_blk *prev = 0;
    while (*pp && *pp < b) {
        prev = *pp;
        pp = &prev->next;
    }
    b->next = *pp;
    *pp = b;
    if (b->next && (unsigned char *)b + b->size == (unsigned char *)b->next) {
        b->size += b->next->size;
        b->next = b->next->next;
    }
    if (prev && (unsigned char *)prev + prev->size == (unsigned char *)b) {
        prev->size += b->size;
        prev->next = b->next;
    }
}

void *calloc(unsigned int n, unsigned int size) {
    unsigned long total = (unsigned long)n * (unsigned long)size;
    if (total > 65535ul) return 0;
    unsigned int bytes = (unsigned int)total;
    void *p = malloc(bytes);
    if (p) memset(p, 0, bytes);
    return p;
}

void *realloc(void *p, unsigned int n) {
    if (!p) return malloc(n);
    if (n == 0u) { free(p); return 0; }
    struct __cf_blk *b = (struct __cf_blk *)((unsigned char *)p - 4);
    unsigned int old = b->size - 4u;
    void *q = malloc(n);
    if (!q) return 0;
    unsigned int copy = old < n ? old : n;
    memcpy(q, p, copy);
    free(p);
    return q;
}
#endif /* CF_DOS_NEED_ALLOC */

#ifdef CF_DOS_NEED_ATOI
int atoi(const char *s) {
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    int neg = 0;
    if (*s == '-') { neg = 1; s++; }
    else if (*s == '+') s++;
    unsigned int v = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10u + (unsigned int)(*s - '0');
        s++;
    }
    return neg ? -(int)v : (int)v;
}
#endif

#ifdef CF_DOS_NEED_ATOL
long labs(long x) { return x < 0l ? -x : x; }
long atol(const char *s) {
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    int neg = 0;
    if (*s == '-') { neg = 1; s++; }
    else if (*s == '+') s++;
    unsigned long v = 0ul;
    while (*s >= '0' && *s <= '9') {
        v = v * 10ul + (unsigned long)(*s - '0');
        s++;
    }
    return neg ? -(long)v : (long)v;
}
#endif

#ifdef CF_DOS_NEED_QSORT
void qsort(void *base, unsigned int nmemb, unsigned int size,
           int (*compar)(const void *, const void *)) {
    unsigned char *b = (unsigned char *)base;
    unsigned int i, j;
    if (size == 0u || nmemb < 2u || !compar) return;
    for (i = 1; i < nmemb; i++) {
        j = i;
        while (j > 0u && compar(b + (j - 1u) * size, b + j * size) > 0) {
            unsigned char *pa = b + (j - 1u) * size;
            unsigned char *pb = b + j * size;
            unsigned int k;
            for (k = 0; k < size; k++) {
                unsigned char t = pa[k];
                pa[k] = pb[k];
                pb[k] = t;
            }
            j--;
        }
    }
}
#endif

#ifdef CF_DOS_NEED_RAND
static unsigned long __cf_rand_state = 1ul;

void srand(unsigned int seed) { __cf_rand_state = seed ? (unsigned long)seed : 1ul; }

int rand(void) {
    __cf_rand_state = __cf_rand_state * 1103515245ul + 12345ul;
    return (int)((__cf_rand_state >> 16) & 0x7FFFlu);
}
#endif

#ifdef CF_DOS_NEED_ABORT
void abort(void) {
    exit(3);
    for (;;) { }
}
#endif
