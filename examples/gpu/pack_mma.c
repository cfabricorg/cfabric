#include "cf_cuda.h"

// Convert row-major 16-bit weights for --gpu-tensor-cores=packed.
// One thread per group of eight output words. Each 16x16 tile has two 16x8
// planes, so a warp reads each matrix fragment in one contiguous stripe.
#ifdef PACK_CANDIDATES
// Keep ids for translating projected columns back to original token IDs.
void pack_candidates(const unsigned short *src, unsigned short *dst, unsigned rows, unsigned k,
                     const unsigned *ids, unsigned source_rows) {
#else
void pack_mma(const unsigned short *src, unsigned short *dst, unsigned rows, unsigned k) {
#endif
    unsigned long long index = __cf_tid();
    unsigned tiles = k/16+(k%16!=0);
    if (!tiles) return;
    unsigned long long tile = index/32;
    unsigned long long band = tile/tiles;
    if (band >= rows/16+(rows%16!=0)) return;
    unsigned row = band*16+index%16;
    unsigned col = (tile-band*tiles)*16+(index/16)%2*8;
#ifdef PACK_CANDIDATES
    row = row < rows ? ids[row] : source_rows;
    rows = source_rows;
#endif
    dst += index*8;
    if (row < rows && col < k) {
        src += (unsigned long long)row*k+col;
        if (k-col >= 8 && !(((unsigned long long)src | (unsigned long long)dst) & 7)) {
            const unsigned long long *in = (const unsigned long long *)src;
            unsigned long long *out = (unsigned long long *)dst;
            unsigned long long a = in[0], b = in[1];
            out[0] = a;
            out[1] = b;
            return;
        }
    }
    for (unsigned j = 0; j < 8; j++)
        dst[j] = row < rows && col+j < k ? src[j] : 0;
}
