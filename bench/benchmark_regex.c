/* cc -O3 bench/benchmark_regex.c -o /tmp/cf-re && /tmp/cf-re
 * Compare the CORE search, compact CORE test and expanded bounded scanner
 * on their common subset. Construction times exclude the search loops. */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "../src/frontend/re_dfa_pack.h"
#include "../src/runtime/re/re_core.c"

static double ms(clock_t start, clock_t end) {
    return (end - start) * 1000.0 / CLOCKS_PER_SEC;
}

static int measure(const char *pattern, const char *workload, const char *texts[8]) {
    const unsigned char *p[8], *end[8];
    int expected[8];
    for (unsigned i = 0; i < 8; i++) {
        p[i] = (const unsigned char *)texts[i];
        end[i] = p[i] + strlen(texts[i]);
        expected[i] = cfrt_re_search(pattern, texts[i]) >= 0;
    }

    CfReDfa d;
    size_t len = strlen(pattern);
    clock_t start = clock();
    for (unsigned i = 0; i < 1000; i++) {
        const char *err = cf_re_compile(&d, pattern, len, false);
        if (err) { puts(err); return 1; }
    }
    double build_us = ms(start, clock()); /* 1000 builds in ms = us per build */
    size_t compact_bytes = cf_re_packed_size(&d);
    uint8_t *table = malloc(compact_bytes);
    if (!table) return 1;
    cf_re_pack(table, &d);
    cf_re_expand(&d);
    for (unsigned i = 0; i < 8; i++) {
        if ((int)cfrt_re_test(table, p[i], pattern, pattern) != expected[i] ||
            cf_re_test_span(&d, p[i], end[i], false) != expected[i]) {
            fprintf(stderr, "mismatch for /%s/ on %s input %u\n", pattern, workload, i);
            free(table);
            return 1;
        }
    }

    int runtime = 0, compact = 0, expanded = 0;
    start = clock();
    for (unsigned j = 0; j < 1000000; j++)
        runtime += cfrt_re_search(pattern, texts[j & 7]) >= 0;
    clock_t mid = clock();
    for (unsigned j = 0; j < 1000000; j++)
        compact += cfrt_re_test(table, p[j & 7], pattern, pattern);
    clock_t after = clock();
    for (unsigned j = 0; j < 1000000; j++)
        expanded += cf_re_test_span(&d, p[j & 7], end[j & 7], false);
    clock_t stop = clock();
    free(table);
    if (runtime != compact || compact != expanded) return 1;
    printf("%-20s %-7s build %.2f us  runtime %.2f ms  compact %.2f ms (%zu B)"
           "  expanded %.2f ms (%u B)  hits %d\n",
           pattern, workload, build_us, ms(start, mid), ms(mid, after), compact_bytes,
           ms(after, stop), d.count * d.width, runtime);
    return 0;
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
    for (unsigned i = 0; i < sizeof(patterns)/sizeof(*patterns); i++)
        if (measure(patterns[i], "mixed", texts)) return 1;

    const char *dense[] = {"id=0", "id=42", "id=2 id=3", "id=4", "id=123456",
                          "xid=9", "id=x id=1", "id=88"};
    const char *sparse[] = {"source file, no match here", "a long line without the necessary prefix",
                           "node table, already processed", "no records found", "search completed",
                           "ready to start", "logging enabled at startup", "last record: id=42"};
    return measure("id=\\d+", "dense", dense) || measure("id=\\d+", "sparse", sparse);
}
