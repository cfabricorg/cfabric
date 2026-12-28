/* 32-qubit GHZ state in the Clifford stabilizer backend.
 *
 * A statevector needs 2^32 amplitudes for this circuit; the stabilizer
 * runtime tracks 32 Clifford generators instead and answers probabilities
 * and measurements in polynomial time.
 */
#include <stdio.h>

int main(void) {
    const int n = 32;
    void *st = cfrt_st_alloc(n);
    int i, first;

    cfrt_st_seed(7);
    cfrt_st_gate1(st, 0, 0);              /* H on qubit 0 */
    for (i = 0; i + 1 < n; i++)
        cfrt_st_gate2(st, i, i + 1, 0);   /* CX chain */
    printf("P(qubit 0 = 1) = %.2f, P(qubit 31 = 1) = %.2f\n",
           cfrt_st_prob(st, 0), cfrt_st_prob(st, n - 1));

    first = (int)cfrt_st_measure(st, 0, 0);
    for (i = 1; i < n; i++) {
        if ((int)cfrt_st_measure(st, i, 0) != first) {
            printf("mismatch at qubit %d\n", i);
            cfrt_st_free(st);
            return 1;
        }
    }
    printf("all 32 measurements agree: %d\n", first);
    cfrt_st_free(st);
    return 0;
}
