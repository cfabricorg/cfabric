// aholyc prelude: compiled before user code. Declares the runtime API.
#define TRUE 1
#define FALSE 0
#define NULL 0
#define ON 1
#define OFF 0
#define Bool U8
#define I8_MIN (-0x7F-1)
#define I8_MAX 0x7F
#define I16_MIN (-0x7FFF-1)
#define I16_MAX 0x7FFF
#define I32_MIN (-0x7FFFFFFF-1)
#define I32_MAX 0x7FFFFFFF
#define I64_MIN (-0x7FFFFFFFFFFFFFFF-1)
#define I64_MAX 0x7FFFFFFFFFFFFFFF
#define U8_MAX 0xFF
#define U16_MAX 0xFFFF
#define U32_MAX 0xFFFFFFFF
#define U64_MAX 0xFFFFFFFFFFFFFFFF

// Functions are lowered on demand, including when a #exe block is the caller.
extern U8 *__hc_rip();
_extern exit U0 Exit(I32 code=0);
_extern malloc U8 *__hc_malloc(I64 n);
_extern free U0 __hc_free(U8 *p);
_extern memcpy U8 *MemCpy(U8 *dst,U8 *src,I64 n);
_extern memset U8 *MemSet(U8 *dst,I32 c,I64 n);
_extern memcmp I32 MemCmp(U8 *a,U8 *b,I64 n);
_extern memchr U8 *MemChr(U8 *a,I32 c,I64 n);
_extern strlen I64 StrLen(U8 *s);
_extern strcpy U8 *StrCpy(U8 *dst,U8 *s);
_extern strcat U8 *StrCat(U8 *dst,U8 *s);
_extern strcmp I32 StrCmp(U8 *a,U8 *b);
_extern strncmp I32 StrNCmp(U8 *a,U8 *b,I64 n);
_extern getchar I32 GetChar();
_extern putchar I32 __hc_putc(I32 ch);
_extern printf I32 __hc_printf(U8 *fmt,...);
_extern snprintf I32 __hc_snprintf(U8 *dst,I64 n,U8 *fmt,...);

U8 *MAlloc(I64 size) {
    if (size < 0) size = 0;
    if (size > I64_MAX - 16) Exit(1);
    U8 *p = __hc_malloc(size + 16);
    if (!p) Exit(1);
    *p(I64 *) = size;
    return p + 16;
}
I64 MSize(U8 *p) {
    if (!p) return 0;
    return *(p - 16)(I64 *);
}
U8 *CAlloc(I64 size) {
    U8 *p = MAlloc(size);
    return MemSet(p, 0, MSize(p));
}
U0 Free(U8 *p) { if (p) __hc_free(p - 16); }

U8 *StrNew(U8 *s) {
    if (!s) s = "";
    return StrCpy(MAlloc(StrLen(s) + 1), s);
}
U8 *MemMem(U8 *s, I64 n, U8 *needle, I64 len) {
    if (len < 0 || len > n) return NULL;
    while (n-- >= len) {
        if (!MemCmp(s, needle, len)) return s;
        s++;
    }
    return NULL;
}

U0 PutChars(U64 ch) {
    while (ch) {
        __hc_putc(ch & 255);
        ch >>= 8;
    }
}
U0 PutS(U8 *s) { if (s) __hc_printf("%s", s); }

// HolyC arguments are 64-bit slots. Rebuild each conversion with the
// right native width and reinterpret floating slots before the C call.
// A null destination measures the output for MStrPrint and StreamPrint.
I64 __hc_format(U8 *dst, I64 capacity, U8 *fmt, I64 count, I64 *args) {
    U8 spec[32], c, *out, *s;
    I64 n = 0, i, v, k, room;
    while (fmt && *fmt) {
        c = *fmt++;
        if (c != '%' || *fmt == '%') {
            if (c == '%') fmt++;
            if (dst && n < capacity - 1) dst[n] = c;
            n++;
        } else {
            spec[0] = '%';
            i = 1;
            while (*fmt == '-' || *fmt == '+' || *fmt == ' ' || *fmt == '.' || '0' <= *fmt <= '9') {
                if (i < 25) spec[i++] = *fmt;
                fmt++;
            }
            // Both %d and the hosted %ld / %lld spellings use a 64-bit slot.
            if (*fmt == 'l') {
                fmt++;
                if (*fmt == 'l') fmt++;
            }
            if (!*fmt) break;
            c = *fmt++;
            v = 0;
            if (count > 0) { v = *args++; count--; }
            out = NULL;
            room = 0;
            if (dst && n < capacity) { out = dst + n; room = capacity - n; }
            if (c == 'c') {
                k = 0;
                while (v && (v & 255)) {
                    if (k + 1 < room) out[k] = v;
                    k++;
                    v = v(U64) >> 8;
                }
            } else if (c == 'p' || c == 'P') {
                k = __hc_snprintf(out, room, "%016llX", v);
            } else if (c == 'd' || c == 'i' || c == 'u' || c == 'x' || c == 'X' || c == 'o') {
                spec[i++] = 'l'; spec[i++] = 'l'; spec[i++] = c; spec[i] = 0;
                k = __hc_snprintf(out, room, spec, v);
            } else if (c == 's') {
                spec[i++] = c; spec[i] = 0;
                s = v;
                if (!s) s = "(null)";
                k = __hc_snprintf(out, room, spec, s);
            } else if (c == 'f' || c == 'e' || c == 'g') {
                spec[i++] = c; spec[i] = 0;
                k = __hc_snprintf(out, room, spec, v(F64));
            } else {
                if (room > 1) out[0] = '%';
                if (room > 2) out[1] = c;
                k = 2;
            }
            if (k > 0) n += k;
        }
    }
    if (dst && n < capacity) dst[n] = 0;
    return n;
}
U8 *StrPrintJoin(U8 *dst, U8 *fmt, I64 count, I64 *args) {
    I64 prefix = 0, size = __hc_format(NULL, 0, fmt, count, args) + 1;
    if (dst) prefix = StrLen(dst);
    U8 *p = MAlloc(prefix + size);
    if (dst) MemCpy(p, dst, prefix);
    __hc_format(p + prefix, size, fmt, count, args);
    Free(dst);
    return p;
}
U8 *MStrPrint(U8 *fmt, ...) { return StrPrintJoin(NULL, fmt, argc, argv); }
U8 *StrPrint(U8 *dst, U8 *fmt, ...) {
    __hc_format(dst, I32_MAX, fmt, argc, argv);
    return dst;
}
U0 Print(U8 *fmt, ...) {
    U8 *s = StrPrintJoin(NULL, fmt, argc, argv);
    PutS(s);
    Free(s);
}
U0 StreamPrint(U8 *fmt, ...);

_extern sqrt F64 Sqrt(F64 x);
_extern sin F64 Sin(F64 x);
_extern cos F64 Cos(F64 x);
_extern tan F64 Tan(F64 x);
_extern asin F64 ASin(F64 x);
_extern acos F64 ACos(F64 x);
_extern atan F64 ATan(F64 x);
_extern exp F64 Exp(F64 x);
_extern log F64 Ln(F64 x);
_extern log10 F64 Log10(F64 x);
_extern log2 F64 Log2(F64 x);
_extern ceil F64 Ceil(F64 x);
_extern floor F64 Floor(F64 x);
_extern fabs F64 Abs(F64 x);
_extern llround I64 Round(F64 x);
I64 AbsI64(I64 x) { if (x < 0) return -x; return x; }
I64 ToI64(F64 x) { return x; }
F64 ToF64(I64 x) { return x; }
I64 ToBool(I64 x) { return x != 0; }
I64 MinI64(I64 a,I64 b) { if (a < b) return a; return b; }
I64 MaxI64(I64 a,I64 b) { if (a > b) return a; return b; }
I64 Bsf(U64 v) {
    I64 i = 0;
    if (!v) return -1;
    while (!(v & 1)) { v >>= 1; i++; }
    return i;
}
I64 Bsr(U64 v) {
    I64 i = -1;
    while (v) { v >>= 1; i++; }
    return i;
}
I64 BCnt(U64 v) {
    I64 i = 0;
    while (v) { v &= v - 1; i++; }
    return i;
}
Bool Bt(U8 *p, I64 bit) { return (p[bit >> 3] >> (bit & 7)) & 1; }
Bool BEqu(U8 *p, I64 bit, Bool val) {
    Bool old = Bt(p, bit);
    if (old != !!val) p[bit >> 3] ^= 1 << (bit & 7);
    return old;
}
Bool Bts(U8 *p, I64 bit) { return BEqu(p, bit, TRUE); }
Bool Btr(U8 *p, I64 bit) { return BEqu(p, bit, FALSE); }
Bool Btc(U8 *p, I64 bit) { return BEqu(p, bit, !Bt(p, bit)); }

extern U8 __hc_atomic_or(U8 *p, U8 mask);
extern U8 __hc_atomic_and(U8 *p, U8 mask);
extern U8 __hc_atomic_xor(U8 *p, U8 mask);
Bool LBts(U8 *p, I64 bit) {
    U8 mask = 1 << (bit & 7);
    return !!(__hc_atomic_or(p + (bit >> 3), mask) & mask);
}
Bool LBtr(U8 *p, I64 bit) {
    U8 mask = 1 << (bit & 7);
    return !!(__hc_atomic_and(p + (bit >> 3), ~mask) & mask);
}
Bool LBtc(U8 *p, I64 bit) {
    U8 mask = 1 << (bit & 7);
    return !!(__hc_atomic_xor(p + (bit >> 3), mask) & mask);
}
Bool LBEqu(U8 *p, I64 bit, Bool val) {
    if (val) return LBts(p, bit);
    return LBtr(p, bit);
}

// A compilation unit has one task. The caller tests the pending flag after
// calls that can throw. Entering a catch clears it while the handler runs.
class CTask { I64 except_ch; I64 catch_except; };
CTask __hc_task;
#define Fs (&__hc_task)
Bool __hc_pending;
U0 throw(I64 ch=0) {
    Fs->except_ch = ch;
    Fs->catch_except = FALSE;
    __hc_pending = TRUE;
}
Bool __hc_rethrow() {
    __hc_pending = !Fs->catch_except;
    return __hc_pending;
}
U8 *__hc_exception_text() {
    U64 ch = Fs->except_ch;
    if (!ch) return MStrPrint("0x0");
    while (ch & 255) {
        if ((ch & 255) < 32 || (ch & 255) >= 127) return MStrPrint("0x%X", Fs->except_ch);
        ch >>= 8;
    }
    return MStrPrint("%c", Fs->except_ch);
}
U0 PutExcept(Bool catch_it=TRUE) {
    U8 *name = __hc_exception_text();
    "Except:%s\n", name;
    Free(name);
    Fs->catch_except = catch_it;
}
_extern write I64 __hc_write(I32 fd, U8 *buf, I64 size);
I64 __hc_uncaught() {
    U8 *name = __hc_exception_text();
    U8 *msg = MStrPrint("Unhandled Exception '%s'\n", name);
    __hc_write(2, msg, StrLen(msg));
    Free(name);
    Free(msg);
    return 1;
}
