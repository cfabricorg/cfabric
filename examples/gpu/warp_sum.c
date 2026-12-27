#include "cf_cuda.h"

/* Launch two blocks of 64 threads. Each warp sums its global IDs plus one.
 * Thread zero returns the sum from the second warp of block zero. */
int warp_sum(void) {
    float *scratch = cf_cuda_shared();
    unsigned lane = cf_cuda_thread();
    scratch[lane] = cf_cuda_warp_sum((float)(__cf_tid() + 1));
    cf_cuda_barrier();
    return (int)scratch[63];
}
