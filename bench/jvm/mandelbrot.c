/* JVM benchmark corpus — Mandelbrot escape-time with binary64 arithmetic.
 *
 * Returns a 31-bit checksum over the pixels so the result fits in an `int`
 * return and can be compared exactly between the JVM and the native JIT
 * (the C source is deterministic integer/double arithmetic; the MSL backend
 * already relies on the same property). */
#ifdef CF_NATIVE_MAIN
#include "native_timer.h"
#endif

#define W 512
#define H 512
#define ITERS 200

static unsigned char img[W * H];

long mandelbrot(int w, int h, int iters) {
    for (int y = 0; y < h; y++) {
        double ci = (double)y / (double)h * 2.0 - 1.0;
        for (int x = 0; x < w; x++) {
            double cr = (double)x / (double)w * 3.0 - 2.0;
            double zr = 0.0, zi = 0.0;
            int i = 0;
            while (i < iters && zr * zr + zi * zi < 4.0) {
                double t = zr * zr - zi * zi + cr;
                zi = 2.0 * zr * zi + ci;
                zr = t;
                i++;
            }
            img[y * w + x] = (unsigned char)(i * 255 / iters);
        }
    }
    unsigned long hsh = 2166136261UL;
    for (int k = 0; k < w * h; k++) {
        hsh = (hsh ^ img[k]) * 16777619UL;
        hsh &= 0x7FFFFFFFUL;
    }
    return (long)hsh;
}

long bench(long n) { (void)n; return mandelbrot(W, H, ITERS); }

#ifdef CF_NATIVE_MAIN
CF_TIMED_MAIN(bench((long)(argc - 1 + cf_zero)), 1, 5)
#else
int main(void) { return (int)bench(0); }
#endif
