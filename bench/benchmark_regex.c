/* cc -O3 bench/benchmark_regex.c -o /tmp/cf-re && /tmp/cf-re
 * Boolean search on the common subset, excluding one-time compilation. */
#include <stdio.h>
#include <time.h>
#include "../src/frontend/re_dfa.h"
#include "../src/runtime/re/re_core.c"

static int search(const CfReDfa *d, const unsigned char *p) {
    unsigned state = d->initial;
    while (*p && state) {
        if (!d->end && state >= 128) return 1;
        state = d->next[(state & 127) * d->width + d->classes[*p++]];
    }
    return state >= 128;
}

int main(void) {
    /* The prefix filter must preserve offsets, overlaps and nullable tails. */
    if (cfrt_re_search("aab", "aaaab") != 2 ||
        cfrt_re_search("id=\\d+", "id=x id=12") != 5 ||
        cfrt_re_search("abc?", "zzab") != 2 ||
        cfrt_re_search("a*", "zzz") != 0 ||
        cfrt_re_search("xy{0,2}$", "x") != 0 ||
        cfrt_re_search("abc$", "abcd") != -1) return 1;
    const char *patterns[] = {"^[a-z]+=[0-9]+$", "id=\\d+", "(error|warning):", "^x.*z$"};
    const char *texts[] = {"id=42", "error: file", "x", "warning: id=1234", "z",
                           "name=1234567", "xxxyz", "log: nothing to report"};
    for (unsigned i = 0; i < sizeof(patterns)/sizeof(*patterns); i++) {
        const char *pattern = patterns[i];
        CfReDfa d;
        const char *err = cf_re_compile(&d, pattern, strlen(pattern), false);
        if (err) { puts(err); return 1; }
        for (int j = 0; j < 8; j++)
            if (search(&d, (const unsigned char *)texts[j]) != (cfrt_re_search(pattern, texts[j]) >= 0))
                return 1;
        cf_re_expand(&d);
        for (int j = 0; j < 8; j++) {
            const unsigned char *p = (const unsigned char *)texts[j];
            if (cf_re_test_span(&d, p, p + strlen(texts[j]), false) !=
                (cfrt_re_search(pattern, texts[j]) >= 0)) return 1;
        }
        int a = 0, b = 0;
        clock_t start = clock();
        for (int j = 0; j < 1000000; j++) a += cfrt_re_search(pattern, texts[j & 7]) >= 0;
        clock_t mid = clock();
        for (int j = 0; j < 1000000; j++) b += search(&d, (const unsigned char *)texts[j & 7]);
        clock_t end = clock();
        if (a != b) return 1;
        printf("%-20s runtime %.2f ms  DFA %.2f ms  hits %d\n", pattern,
               (mid-start)*1000.0/CLOCKS_PER_SEC, (end-mid)*1000.0/CLOCKS_PER_SEC, a);
    }
    return 0;
}
