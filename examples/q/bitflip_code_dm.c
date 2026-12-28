/* Exact density-matrix version of the 3-qubit repetition code.
 *
 * Same circuit and bit-flip channel as bitflip_code.c, but the mixed state is
 * propagated exactly (cfrt_dm_*), so the raw and logical error probabilities
 * match 1-(1-p)^3 and 3p^2-2p^3 without sampling noise.
 */
#include <stdio.h>

int main(void) {
    const double p = 0.05;
    void *dm = cfrt_dm_alloc(3);
    int i;
    double raw_any = 0.0, logical = 0.0;

    cfrt_dm_gate1(dm, 0, 1, 0.0);         /* X: logical |1> */
    cfrt_dm_gate2(dm, 0, 1, 0, 0.0);      /* CX encode -> |111> */
    cfrt_dm_gate2(dm, 0, 2, 0, 0.0);
    cfrt_dm_bitflip(dm, 0, p);
    cfrt_dm_bitflip(dm, 1, p);
    cfrt_dm_bitflip(dm, 2, p);

    for (i = 0; i < 8; i++) {
        int ones = (i & 1) + ((i >> 1) & 1) + ((i >> 2) & 1);
        double prob = cfrt_dm_prob_index(dm, i);
        if (ones < 3) raw_any += prob;
        if (ones < 2) logical += prob;
    }
    printf("exact density matrix, bit-flip p = %.3f\n", p);
    printf("raw error probability     = %.6f (ideal %.6f)\n",
           raw_any, 1.0 - (1.0 - p) * (1.0 - p) * (1.0 - p));
    printf("logical error probability = %.6f (ideal %.6f)\n",
           logical, 3.0 * p * p - 2.0 * p * p * p);
    printf("purity after channels     = %.6f\n", cfrt_dm_purity(dm));
    cfrt_dm_free(dm);
    return 0;
}
