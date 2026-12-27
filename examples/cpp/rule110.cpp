#include <cstdio>

/*
 * Rule 110: 1D Turing-complete elementary cellular automaton.
 * Prints 32 generations of a 64-cell tape starting from a single 1 bit.
 *
 *   C++ port of examples/c/rule110.c (algorithm and output identical).
 *   ./cfabric examples/cpp/rule110.cpp
 */

#define WIDTH 64
#define GENS  32

static unsigned char cells[WIDTH];
static unsigned char next[WIDTH];

int main() {
    int i, g;

    for (i = 0; i < WIDTH; i++) {
        cells[i] = 0;
    }
    cells[WIDTH - 2] = 1;

    for (g = 0; g < GENS; g++) {
        for (i = 0; i < WIDTH; i++) {
#ifndef __VERILOG__
            std::putchar(cells[i] ? '#' : '.');
#endif
        }
#ifndef __VERILOG__
        std::putchar('\n');
#endif

        for (i = 0; i < WIDTH; i++) {
            int l = (i > 0) ? cells[i - 1] : 0;
            int c = cells[i];
            int r = (i + 1 < WIDTH) ? cells[i + 1] : 0;
            int pattern = (l << 2) | (c << 1) | r;
            next[i] = (110 >> pattern) & 1;
        }
        for (i = 0; i < WIDTH; i++) {
            cells[i] = next[i];
        }
    }

    return 0;
}
