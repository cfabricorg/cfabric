/* Host reference driver for the RV64 differential suite.
 * Build: clang -O2 -std=c99 -o rv64_diff_host tests/backends/rv64/rv64_host_main.c -lm
 * Must print byte-identical output to the bare-metal RV64 kernel.
 */
#include <stdio.h>
#include <stdint.h>
#include "rv64_bodies.h"

int main(void) {
    for (int i = 0; i < RV64_N_TESTS; i++) {
        printf("t%02d 0x%016llx\n", i, (unsigned long long)rv64_tests[i]());
    }
    printf("DONE\n");
    return 0;
}
