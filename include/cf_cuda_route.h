#ifndef CF_CUDA_ROUTE_H
#define CF_CUDA_ROUTE_H

#include "cf_cuda.h"

// One full warp per row. Only consume the first keep[row] entries out
// of each group of eight. Zero keep indicates invalid inputs.
static inline void cf_cuda_route_top8(const float *scores, unsigned *ids, float *weights, unsigned *keep,
                                      unsigned rows, unsigned count, unsigned percent) {
    unsigned row = __cf_tid()/32;
    unsigned lane = cf_cuda_lane();
    if (row >= rows) return;
    if (count < 8 || count > 256 || percent > 100) {
        if (!lane) keep[row] = 0;
        return;
    }
    const float missing = cf_cuda_uint_as_float(0xff800000u);
    const float limit = cf_cuda_uint_as_float(0x7f7fffffu);
    int bad = 0;
    // Keep eight independent registers live across all selection rounds.
#define CF_ROUTE_LOAD(v, off) float v = missing; if (lane+off < count) { \
    v = scores[(unsigned long long)row*count+lane+off]; \
    if (!(v >= -limit && v <= limit)) bad = 1; }
    CF_ROUTE_LOAD(a, 0)
    CF_ROUTE_LOAD(b, 32)
    CF_ROUTE_LOAD(c, 64)
    CF_ROUTE_LOAD(d, 96)
    CF_ROUTE_LOAD(e, 128)
    CF_ROUTE_LOAD(f, 160)
    CF_ROUTE_LOAD(g, 192)
    CF_ROUTE_LOAD(h, 224)
#undef CF_ROUTE_LOAD
    if (cf_cuda_ballot(bad)) {
        if (!lane) keep[row] = 0;
        return;
    }
    unsigned id = 0;
    float logit = 0;
    for (unsigned rank = 0; rank < 8; rank++) {
#define CF_ROUTE_HIGH(x, y) ((x) > (y) ? (x) : (y))
        float ab = CF_ROUTE_HIGH(a, b), cd = CF_ROUTE_HIGH(c, d), ef = CF_ROUTE_HIGH(e, f), gh = CF_ROUTE_HIGH(g, h);
        float lo = CF_ROUTE_HIGH(ab, cd), hi = CF_ROUTE_HIGH(ef, gh);
        float best = cf_cuda_warp_max(CF_ROUTE_HIGH(lo, hi));
        unsigned pos = a == best ? lane : b == best ? lane+32 :
                       c == best ? lane+64 : d == best ? lane+96 :
                       e == best ? lane+128 : f == best ? lane+160 :
                       g == best ? lane+192 : h == best ? lane+224 : 0xffffffffu;
        unsigned winner = cf_cuda_warp_min_u32(pos);
        if (lane == rank) {
            id = winner;
            logit = best;
        }
#define CF_ROUTE_REMOVE(v, off) if (lane+off == winner) v = missing;
        CF_ROUTE_REMOVE(a, 0)
        CF_ROUTE_REMOVE(b, 32)
        CF_ROUTE_REMOVE(c, 64)
        CF_ROUTE_REMOVE(d, 96)
        CF_ROUTE_REMOVE(e, 128)
        CF_ROUTE_REMOVE(f, 160)
        CF_ROUTE_REMOVE(g, 192)
        CF_ROUTE_REMOVE(h, 224)
    }
#undef CF_ROUTE_HIGH
#undef CF_ROUTE_REMOVE
    float peak = cf_cuda_shuffle_index(logit, 0);
    float mass = lane < 8 ? cf_cuda_exp2((logit-peak)*1.44269504f) : 0;
    float sum = cf_cuda_warp_sum(mass);
    unsigned n = 8;
    if (percent && percent < 100) {
        float four = cf_cuda_warp_sum(lane < 4 ? mass : 0);
        float six = cf_cuda_warp_sum(lane < 6 ? mass : 0);
        float need = sum*percent;
        if (four*100 >= need) { n = 4; sum = four; }
        else if (six*100 >= need) { n = 6; sum = six; }
    }
    if (!lane) keep[row] = n;
    if (lane < n) {
        unsigned long long i = (unsigned long long)row*8+lane;
        ids[i] = id;
        weights[i] = mass/sum;
    }
}

#endif
