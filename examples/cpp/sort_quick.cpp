/* ============================================================================
 * CFabric Example: Quick Sort (In-Place Hoare Partition + Median-of-3 Pivot)
 * C++ port of examples/c/sort_quick.c (algorithm and output identical).
 * Demonstrates:
 *   1. Fast in-place O(n log n) average-case sorting on 100,000 int32 values
 *   2. Robustness across adversarial distributions (random, sorted, duplicates)
 *   3. Classic interview contrast: Quick Sort is in-place O(log n) stack but unstable
 * ============================================================================ */
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <vector>

static int32_t median3(int32_t a, int32_t b, int32_t c) {
    if (a < b) {
        if (b < c) return b;
        return (a < c) ? c : a;
    } else {
        if (a < c) return a;
        return (b < c) ? c : b;
    }
}

static void quicksort_i32(int32_t *a, int lo, int hi) {
    while (hi - lo > 16) {
        int mid = lo + ((hi - lo) >> 1);
        int32_t pivot = median3(a[lo], a[mid], a[hi - 1]);

        int i = lo - 1;
        int j = hi;
        for (;;) {
            do { i++; } while (a[i] < pivot);
            do { j--; } while (a[j] > pivot);
            if (i >= j) break;
            int32_t t = a[i];
            a[i] = a[j];
            a[j] = t;
        }

        /* Recurse on smaller half, loop on larger half -> guaranteed O(log n) stack */
        int split = j + 1;
        if (split - lo < hi - split) {
            quicksort_i32(a, lo, split);
            lo = split;
        } else {
            quicksort_i32(a, split, hi);
            hi = split;
        }
    }

    /* Insertion sort finish for small partitions (<= 16 elements) */
    for (int i = lo + 1; i < hi; i++) {
        int32_t v = a[i];
        int j = i - 1;
        while (j >= lo && a[j] > v) {
            a[j + 1] = a[j];
            j--;
        }
        a[j + 1] = v;
    }
}

static int verify_sorted(const int32_t *a, int n, uint32_t expected_xor, uint64_t *out_hash) {
    int ok = 1;
    uint32_t x = (uint32_t)a[0];
    uint64_t h = (uint64_t)(uint32_t)a[0];
    for (int i = 1; i < n; i++) {
        if (a[i - 1] > a[i]) ok = 0;
        x ^= (uint32_t)a[i];
        h = h * 31ULL + (uint64_t)(uint32_t)a[i];
    }
    *out_hash = h;
    return ok && (x == expected_xor);
}

int main() {
    int n = 100000;
    std::vector<int32_t> a(n);

    /* --- 1. Pseudo-random distribution --- */
    uint32_t rng = 0x12345678u;
    uint32_t xor_r = 0;
    for (int i = 0; i < n; i++) {
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        a[i] = (int32_t)rng;
        xor_r ^= (uint32_t)a[i];
    }
    quicksort_i32(a.data(), 0, n);
    uint64_t h_rand = 0;
    int ok_rand = verify_sorted(a.data(), n, xor_r, &h_rand);
    std::printf("Quick Sort Random     (N=%d): ok=%d min=%d max=%d hash=%llu\n",
           n, ok_rand, a[0], a[n - 1], (unsigned long long)h_rand);

    /* --- 2. Already-sorted input (adversarial for naive pivot) --- */
    uint32_t xor_s = 0;
    for (int i = 0; i < n; i++) {
        a[i] = i - 50000;
        xor_s ^= (uint32_t)a[i];
    }
    quicksort_i32(a.data(), 0, n);
    uint64_t h_sorted = 0;
    int ok_sorted = verify_sorted(a.data(), n, xor_s, &h_sorted);
    std::printf("Quick Sort Presorted  (N=%d): ok=%d hash=%llu\n",
           n, ok_sorted, (unsigned long long)h_sorted);

    /* --- 3. Heavy duplicates (16 distinct keys; adversarial for Lomuto partition) --- */
    rng = 0xCAFEBABEu;
    uint32_t xor_d = 0;
    for (int i = 0; i < n; i++) {
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        a[i] = (int32_t)(rng & 15u);
        xor_d ^= (uint32_t)a[i];
    }
    quicksort_i32(a.data(), 0, n);
    uint64_t h_dup = 0;
    int ok_dup = verify_sorted(a.data(), n, xor_d, &h_dup);
    std::printf("Quick Sort Duplicates (N=%d): ok=%d hash=%llu\n",
           n, ok_dup, (unsigned long long)h_dup);

    return 0;
}
