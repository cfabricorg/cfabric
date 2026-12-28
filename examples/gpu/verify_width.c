#include "cf_cuda.h"

// One warp per request. Each half warp handles 16 corrected draft logits.
// Slots must be valid and distinct. Pass all seven proposals per request.
// The selected width includes one mandatory target token.
void verify_width(const float *scores, const int *ids, const int *tokens,
                  const int *slots, const float *temps, int *widths,
                  int rows, int cached, float greedy, float sampled, float cost) {
    int row = __cf_tid()/32;
    if (row >= rows) return;
    int slot = slots[row];
    float temp = temps[slot];
    float threshold = temp > 0 ? sampled : greedy;
    if (temp <= 0) temp = 1;
    unsigned lane = cf_cuda_lane();
    float survival = 1, expected = 1, best = 0.01f;
    int width = 1;
    for (int pair = 0; pair < 7; pair += 2) {
        int step = pair + (lane >> 4);
        // Keep the last half warp active for synchronized shuffles.
        if (step == 7) step = 6;
        int offset = step*16 + (lane & 15);
        float score = scores[row*112+offset];
        float peak = score;
        for (int mask = 8; mask; mask >>= 1) {
            float other = cf_cuda_shuffle_xor(peak, mask);
            if (other > peak) peak = other;
        }
        float mass = cf_cuda_exp2(((score-peak)/temp)*1.44269504f);
        int match = 0;
        if (cached && ids[slot*112+offset] == tokens[row*7+step]) match = 1;
        float hit = match ? mass : 0;
        unsigned found = cf_cuda_ballot(match);
        for (int mask = 8; mask; mask >>= 1) {
            mass += cf_cuda_shuffle_xor(mass, mask);
            hit += cf_cuda_shuffle_xor(hit, mask);
        }
        if (!(found & (0xffffu << (lane & 16)))) hit = 1;
        float p = hit/mass;
        for (int half = 0; half < 2 && pair+half < 7; half++) {
            survival *= cf_cuda_shuffle_index(p, half*16);
            if (cost > 0) {
                expected += survival;
                float rate = expected/(100.0f + (pair+half+1)*cost);
                if (rate > best) { best = rate; width = pair+half+2; }
            } else if (survival >= threshold) width = pair+half+2;
        }
    }
    if (!lane) widths[slot] = width;
}
