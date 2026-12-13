/* qsort: the comparator is a core id, so the shim dispatches each comparison
 * back into the program.  Signed ints, strings, a struct and edge counts. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { long key; long tag; } Pair;

static int cmp_int(const void *a, const void *b) {
    int x = *(const int *)a, y = *(const int *)b;
    return (x > y) - (x < y);
}

static int cmp_str(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static int cmp_pair(const void *a, const void *b) {
    const Pair *x = (const Pair *)a, *y = (const Pair *)b;
    /* qsort is not stable, so break ties to keep the expected order defined
     * (the heapsort would otherwise be free to swap equal keys). */
    if (x->key != y->key) return (x->key > y->key) - (x->key < y->key);
    return (x->tag > y->tag) - (x->tag < y->tag);
}

static int g_nums[12];
static const char *g_words[6] = { "pear", "apple", "fig", "banana", "cherry", "date" };
static Pair g_pairs[5];

long run(void) {
    long acc = 0;
    static const int seed[12] = { 9, -3, 7, 0, 100, -7, 19, 42, -1, 5, 3, -20 };
    for (int i = 0; i < 12; i++) g_nums[i] = seed[i];
    qsort(g_nums, 12, sizeof(int), cmp_int);
    for (int i = 0; i < 12; i++) acc = acc * 31 + g_nums[i];

    qsort(g_words, 6, sizeof(char *), cmp_str);
    for (int i = 0; i < 6; i++) acc = acc * 31 + (long)g_words[i][0] + (long)strlen(g_words[i]);

    /* A brace-initialised local struct array: its element stores must reach the
     * shadow heap even though SROA sees the field reads. */
    Pair local[4] = { {7, 0}, {-4, 1}, {7, 2}, {0, 3} };
    qsort(local, 4, sizeof(Pair), cmp_pair);
    for (int i = 0; i < 4; i++) acc = acc * 31 + local[i].key * 10 + local[i].tag;

    for (int i = 0; i < 5; i++) { g_pairs[i].key = (5 - i) * 3 - 4; g_pairs[i].tag = i; }
    qsort(g_pairs, 5, sizeof(Pair), cmp_pair);
    for (int i = 0; i < 5; i++) acc = acc * 31 + g_pairs[i].key * 10 + g_pairs[i].tag;

    qsort(g_nums, 0, sizeof(int), cmp_int);
    qsort(g_nums, 1, sizeof(int), cmp_int);
    return acc & 0x7FFFFFFF;
}

#ifdef CF_NATIVE_MAIN
#include <stdio.h>
int main(void) { printf("%lld\n", (long long)run()); return 0; }
#else
int main(void) { return (int)run(); }
#endif
