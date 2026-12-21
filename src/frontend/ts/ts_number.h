#ifndef CF_TS_NUMBER_H
#define CF_TS_NUMBER_H

/* Included as a header by ts.c; the generator drops these lines and the CORE
 * prelude supplies the same two declarations itself. */
#include <stdio.h>
#include <stdlib.h>

/* The ECMAScript number formatter, in one place with two hosts: the compiler
 * folds constant string conversions with it (src/frontend/ts/ts.c), and the
 * generated CORE prelude embeds this text so the same digits appear at run
 * time. It has no library behind it -- no ryu: shortest round-trip digits come
 * from raising printf precision until strtod returns the same double. */

static size_t cf_ts_format_number(double number, char *text) {
    char buffer[40];
    char shortest[32];
    int precision, exp = 0, whole, size = 0, i, mantissa = 0, last;
    int negative_exp = 0;
    const char *src;
    const char *end;
    const char *exponent;
    const char *digits;
    char *out = text;
    size_t length;
    if (number != number) {
        text[0] = 'N'; text[1] = 'a'; text[2] = 'N';
        return 3;
    }
    if (number > 1.7976931348623158e308) {
        text[0] = 'I'; text[1] = 'n'; text[2] = 'f'; text[3] = 'i';
        text[4] = 'n'; text[5] = 'i'; text[6] = 't'; text[7] = 'y';
        return 8;
    }
    if (number < -1.7976931348623158e308) {
        text[0] = '-'; text[1] = 'I'; text[2] = 'n'; text[3] = 'f';
        text[4] = 'i'; text[5] = 'n'; text[6] = 'i'; text[7] = 't';
        text[8] = 'y';
        return 9;
    }
    if (number == 0) { text[0] = '0'; return 1; }
    /* Exact safe integers dominate loop counters and JSON ids; format them
     * without entering printf/dtoa. Larger integers fall through to the
     * round-trip search below because ECMAScript switches spelling at 1e21. */
    if (number >= -9007199254740991.0 && number <= 9007199254740991.0) {
        long long integer = (long long)number;
        if ((double)integer == number) {
            unsigned long long magnitude = integer < 0
                ? (unsigned long long)(-integer) : (unsigned long long)integer;
            char digits[24];
            int count = 0;
            if (integer < 0) *out++ = '-';
            do {
                digits[count++] = (char)('0' + magnitude % 10);
                magnitude /= 10;
            } while (magnitude);
            while (count) *out++ = digits[--count];
            return (size_t)(out - text);
        }
    }
    /* Prices, ratios and other short decimals: find the fewest decimals whose
     * quotient is this double.  The division of two exact values is correctly
     * rounded, so it is what parsing the text returns, and no other decimal of
     * up to 15 digits is as short.  Smaller magnitudes use exponents. */
    {
        double magnitude = number < 0 ? -number : number, scale = 1;
        int decimals;
        for (decimals = 1; magnitude >= 1e-6 && decimals <= 9; decimals++) {
            unsigned long long units, power;
            scale *= 10;
            if (magnitude * scale >= 999999999999999.0) break;
            units = (unsigned long long)(magnitude * scale + 0.5);
            if ((double)units / scale != magnitude) continue;
            if (number < 0) *out++ = '-';
            for (power = (unsigned long long)scale; units / power >= 10; ) power *= 10;
            for (; power; power /= 10) {
                *out++ = (char)('0' + units / power % 10);
                /* The point follows the unit that weighs 10^decimals. */
                if ((double)power == scale) *out++ = '.';
            }
            return (size_t)(out - text);
        }
    }
    /* Shortest round-trip digits, without a dedicated float printer: raise
     * the precision until the decimal text parses back to the same double.
     * Up to 15 digits always survive in a normal number, so for those the
     * shorter attempts could only find the same digits without the zeros. */
    precision = number > -2.2250738585072014e-308 && number < 2.2250738585072014e-308 ? 0 : 14;
    for (; precision < 17; precision++) {
        snprintf(buffer, sizeof buffer, "%.*e", precision, number);
        if (strtod(buffer, 0) == number) break;
    }
    src = buffer;
    while (*src && *src != 'e') {
        if (mantissa < 24) shortest[mantissa++] = *src;
        src++;
    }
    last = mantissa;
    while (last > 1 && shortest[last - 1] == '0') last--;
    if (last > 1 && shortest[last - 1] == '.') last--;
    for (i = 0; i < last; i++) shortest[size + i] = shortest[i];
    size = last;
    shortest[size++] = 'E';
    if (*src == 'e') src++;
    if (*src == '+') src++;
    if (*src == '-') { negative_exp = 1; src++; }
    while (src[0] == '0' && src[1] != 0) src++;
    while (*src) shortest[size++] = *src++;
    shortest[size] = 0;
    end = shortest + size;
    exponent = 0;
    for (src = shortest; src < end; src++)
        if (*src == 'E') { exponent = src; break; }
    if (!exponent) {
        for (i = 0; i < size; i++) text[i] = shortest[i];
        return (size_t)size;
    }
    for (src = exponent + 1; src < end; src++) exp = 10 * exp + (*src - '0');
    if (negative_exp) exp = -exp;
    digits = shortest;
    if (*digits == '-') *out++ = *digits++;
    if (exp < -6 || exp >= 21) {
        length = (size_t)(exponent - digits);
        for (i = 0; i < (int)length; i++) out[i] = digits[i];
        out += length;
        *out++ = 'e';
        *out++ = negative_exp ? '-' : '+';
        length = (size_t)(end - (exponent + 1));
        for (i = 0; i < (int)length; i++) out[i] = exponent[1 + i];
        return (size_t)(out - text) + length;
    }
    whole = exp + 1;
    if (whole <= 0) {
        *out++ = '0';
        *out++ = '.';
        while (whole < 0) { *out++ = '0'; whole++; }
    }
    for (; digits < exponent; digits++) {
        if (*digits == '.') continue;
        *out++ = *digits;
        if (exp >= 0 && --whole == 0 && digits + 1 < exponent) *out++ = '.';
    }
    while (whole > 0) { *out++ = '0'; whole--; }
    return (size_t)(out - text);
}

#endif
