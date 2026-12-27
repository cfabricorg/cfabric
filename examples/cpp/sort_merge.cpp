/* ============================================================================
 * CFabric Example: Merge Sort (Top-Down O(n log n) Stable Sort)
 * C++ port of examples/c/sort_merge.c (algorithm and output identical).
 * Demonstrates:
 *   1. High-throughput Merge Sort on 100,000 pseudo-random int32 values
 *   2. Guaranteed stability verification on duplicate-key (key, orig_idx) records
 * ============================================================================ */
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <vector>

struct Record {
    int32_t key;
    int32_t orig_idx;
};

static Record g_rec[4096];
static Record g_rtmp[4096];

static void merge_i32(int32_t *a, int32_t *tmp, int lo, int mid, int hi) {
    int i = lo, j = mid, k = lo;
    while (i < mid && j < hi) {
        if (a[i] <= a[j]) tmp[k++] = a[i++];
        else              tmp[k++] = a[j++];
    }
    while (i < mid) tmp[k++] = a[i++];
    while (j < hi)  tmp[k++] = a[j++];
    for (int p = lo; p < hi; p++) a[p] = tmp[p];
}

static void mergesort_i32_rec(int32_t *a, int32_t *tmp, int lo, int hi) {
    if (hi - lo <= 16) {
        for (int i = lo + 1; i < hi; i++) {
            int32_t v = a[i];
            int j = i - 1;
            while (j >= lo && a[j] > v) {
                a[j + 1] = a[j];
                j--;
            }
            a[j + 1] = v;
        }
        return;
    }
    int mid = lo + ((hi - lo) >> 1);
    mergesort_i32_rec(a, tmp, lo, mid);
    mergesort_i32_rec(a, tmp, mid, hi);
    if (a[mid - 1] <= a[mid]) return; /* already ordered */
    merge_i32(a, tmp, lo, mid, hi);
}

static void merge_records(Record a[], Record tmp[], int lo, int mid, int hi) {
    int i = lo, j = mid, k = lo;
    while (i < mid && j < hi) {
        /* <= preserves left-before-right order for equal keys (stability!) */
        if (a[i].key <= a[j].key) {
            tmp[k].key      = a[i].key;
            tmp[k].orig_idx = a[i].orig_idx;
            k++; i++;
        } else {
            tmp[k].key      = a[j].key;
            tmp[k].orig_idx = a[j].orig_idx;
            k++; j++;
        }
    }
    while (i < mid) {
        tmp[k].key      = a[i].key;
        tmp[k].orig_idx = a[i].orig_idx;
        k++; i++;
    }
    while (j < hi) {
        tmp[k].key      = a[j].key;
        tmp[k].orig_idx = a[j].orig_idx;
        k++; j++;
    }
    for (int p = lo; p < hi; p++) {
        a[p].key      = tmp[p].key;
        a[p].orig_idx = tmp[p].orig_idx;
    }
}

static void mergesort_records(Record a[], Record tmp[], int lo, int hi) {
    if (hi - lo <= 1) return;
    int mid = lo + ((hi - lo) >> 1);
    mergesort_records(a, tmp, lo, mid);
    mergesort_records(a, tmp, mid, hi);
    merge_records(a, tmp, lo, mid, hi);
}

int main() {
    /* --- 1. Performance test: 100,000 pseudo-random int32 values --- */
    int n = 100000;
    std::vector<int32_t> a(n);
    std::vector<int32_t> tmp(n);

    uint32_t rng = 0x12345678u;
    uint32_t xor_before = 0;
    for (int i = 0; i < n; i++) {
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        int32_t v = (int32_t)rng;
        a[i] = v;
        xor_before ^= (uint32_t)v;
    }

    mergesort_i32_rec(a.data(), tmp.data(), 0, n);

    int sorted = 1;
    uint32_t xor_after = (uint32_t)a[0];
    uint64_t hash = (uint64_t)(uint32_t)a[0];
    for (int i = 1; i < n; i++) {
        if (a[i - 1] > a[i]) sorted = 0;
        xor_after ^= (uint32_t)a[i];
        hash = hash * 31ULL + (uint64_t)(uint32_t)a[i];
    }
    std::printf("Merge Sort (N=%d): sorted=%d permutation_ok=%d min=%d max=%d hash=%llu\n",
           n, sorted, (xor_before == xor_after) ? 1 : 0, a[0], a[n - 1], (unsigned long long)hash);

    /* --- 2. Stability test: 4,096 records with only 32 distinct keys --- */
    int m = 4096;
    rng = 0xDEADBEEFu;
    for (int i = 0; i < m; i++) {
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        g_rec[i].key      = (int32_t)(rng & 31u);
        g_rec[i].orig_idx = i;
    }

    mergesort_records(g_rec, g_rtmp, 0, m);

    int stable = 1;
    for (int i = 1; i < m; i++) {
        if (g_rec[i - 1].key > g_rec[i].key) stable = 0;
        if (g_rec[i - 1].key == g_rec[i].key && g_rec[i - 1].orig_idx >= g_rec[i].orig_idx) {
            stable = 0;
        }
    }
    std::printf("Merge Sort Stability (M=%d, 32 keys): stable=%d\n", m, stable);

    return 0;
}
