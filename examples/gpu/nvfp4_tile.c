#include "cf_cuda.h"

// One warp computes 16 output channels for eight input rows. K is a
// multiple of 16. The scale of each consecutive 16 weights is E4M3.
// Launch ceil(rows/16) warps with a whole number of warps per block.
void nvfp4_tile(const float *x, const unsigned char *weights,
                const unsigned char *scales, float *y, unsigned rows, unsigned k) {
    unsigned lane=cf_cuda_lane(), group=lane/4, pair=lane%4;
    unsigned long long tile=(__cf_tid()/32)*16;
    if (tile>=rows || k%16 || cf_cuda_block_size()%32) return;
    // Keep every lane active for MMA. Borrow the first valid channel of
    // this tile for each absent channel and discard its output.
    unsigned long long row=tile+group;
    unsigned long long lo_base=(row<rows ? row : tile)*k;
    unsigned long long hi_base=(row+8<rows ? row+8 : tile)*k;
    cf_cuda_mma_zero();
    for (unsigned i=0; i<k; i+=16) {
        const unsigned char *a=weights+(lo_base+i)/2+pair;
        const unsigned char *b=weights+(hi_base+i)/2+pair;
        unsigned long long lo=cf_cuda_scaled_e2m1x4(a[0]|(a[4]<<8),scales[(lo_base+i)/16]);
        unsigned long long hi=cf_cuda_scaled_e2m1x4(b[0]|(b[4]<<8),scales[(hi_base+i)/16]);
        unsigned long long a01=(lo&0xffffffffULL)|(hi<<32);
        unsigned long long a23=(lo>>32)|(hi&0xffffffff00000000ULL);
        const float *p=x+(unsigned long long)group*k+i+2*pair;
        unsigned long long b01=cf_cuda_pack_f16(p[0],p[1]) |
                               ((unsigned long long)cf_cuda_pack_f16(p[8],p[9])<<32);
        cf_cuda_mma_accum_f16(a01,a23,b01);
    }
    if (row<rows) {
        float *out=y+row+pair*2ULL*rows;
        out[0]=cf_cuda_mma_read(0);
        out[rows]=cf_cuda_mma_read(1);
        if (row+8<rows) {
            out[8]=cf_cuda_mma_read(2);
            out[rows+8ULL]=cf_cuda_mma_read(3);
        }
    }
}
