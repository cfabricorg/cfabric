#include <cstdio>
#include <cstdint>
#include <iostream>

static int mandel_iter(int64_t cx, int64_t cy, int max_iter) {
    int64_t zx = 0, zy = 0;
    for (int i = 0; i < max_iter; i++) {
        int64_t zx2 = (zx * zx) >> 10;
        int64_t zy2 = (zy * zy) >> 10;
        if (zx2 + zy2 > 4096) return i;
        int64_t nzy = ((zx * zy) >> 9) + cy;
        zx = zx2 - zy2 + cx;
        zy = nzy;
    }
    return max_iter;
}

int main() {
    int64_t total = 0;
    for (int py = 0; py < 80; py++) {
        int64_t cy = -1280 + py * 32;
        for (int px = 0; px < 120; px++) {
            int64_t cx = -2304 + px * 28;
            total += mandel_iter(cx, cy, 64);
        }
    }
    std::cout << "mandel=" << total << std::endl;
    return 0;
}
