/* Portable console formatting on top of hal_putc(). No libc, no varargs. */
#ifndef CF_MK_CORE_CONSOLE_C
#define CF_MK_CORE_CONSOLE_C

#include <stdint.h>

void con_putc(char c) {
    hal_putc(c);
}

void con_puts(const char *s) {
    while (*s) con_putc(*s++);
}

void con_put_hex64(uint64_t v) {
    static const char digits[16] = "0123456789abcdef";
    con_putc('0');
    con_putc('x');
    int shift = 60;
    int started = 0;
    while (shift >= 0) {
        uint32_t nib = (uint32_t)((v >> shift) & 0xF);
        if (nib != 0 || started || shift == 0) {
            con_putc(digits[nib]);
            started = 1;
        }
        shift -= 4;
    }
}

void con_put_dec64(uint64_t v) {
    char buf[24];
    int n = 0;
    if (v == 0) {
        con_putc('0');
        return;
    }
    while (v > 0) {
        buf[n++] = (char)('0' + (int)(v % 10));
        v /= 10;
    }
    while (n > 0) con_putc(buf[--n]);
}

#endif
