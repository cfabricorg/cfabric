#include "cf_cuda.h"

// Convert row-major 16-bit weights for --gpu-tensor-cores=packed.
// One thread per padded output word. Each 16x16 tile has two 16x8
// planes, so a warp reads each matrix fragment in one contiguous stripe.
#ifdef PACK_CANDIDATES
// Keep ids for translating projected columns back to original token IDs.
void pack_candidates(const unsigned short *src, unsigned short *dst, unsigned rows, unsigned k,
                     const unsigned *ids, unsigned source_rows) {
#else
void pack_mma(const unsigned short *src, unsigned short *dst, unsigned rows, unsigned k) {
#endif
    unsigned long long i=__cf_tid();
    unsigned tiles=k/16+(k%16!=0);
    if (!tiles) return;
    unsigned long long tile=i/256;
    unsigned long long row=tile/tiles*16+(i/8)%16;
    if (row/16>=rows/16+(rows%16!=0)) return;
    unsigned long long col=tile%tiles*16+(i/128)%2*8+i%8;
#ifdef PACK_CANDIDATES
    row = row < rows ? ids[row] : source_rows;
    rows = source_rows;
#endif
    dst[i]=(row<rows && col<k) ? src[row*k+col] : 0;
}
