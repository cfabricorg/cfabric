#include "cf_cuda_route.h"

void route_top8(const float *scores, unsigned *ids, float *weights, unsigned *keep,
                unsigned rows, unsigned count, unsigned percent) {
    cf_cuda_route_top8(scores, ids, weights, keep, rows, count, percent);
}
