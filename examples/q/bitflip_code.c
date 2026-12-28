/* 3-qubit repetition code under stochastic bit-flip noise.
 *
 * Each shot encodes a logical |1> into three physical qubits, applies an
 * independent bit-flip channel with probability p to each, then samples all
 * three at once with cfrt_q_sample. The raw "any qubit flipped" rate is
 * 1-(1-p)^3; majority voting lowers the logical error rate to 3p^2-2p^3.
 */
#include <stdio.h>

int main(void) {
    const int shots = 5000;
    const double p = 0.05;
    const int error_bits = 3;
    int i, raw_errors = 0, logical_errors = 0;

    cfrt_q_seed(2026);
    for (i = 0; i < shots; i++) {
        void *q = cfrt_q_alloc(3);
        int bits, ones;
        cfrt_q_gate1(q, 0, 1, 0.0);         /* logical |1> on the first qubit */
        cfrt_q_gate2(q, 0, 1, 0, 0.0);      /* encode -> |111> */
        cfrt_q_gate2(q, 0, 2, 0, 0.0);
        cfrt_q_bitflip(q, 0, p);
        cfrt_q_bitflip(q, 1, p);
        cfrt_q_bitflip(q, 2, p);
        bits = (int)cfrt_q_sample(q, (1LL << error_bits) - 1);
        ones = (bits & 1) + ((bits >> 1) & 1) + ((bits >> 2) & 1);
        if (ones < 3) raw_errors++;          /* any of the three flipped */
        if (ones < 2) logical_errors++;      /* majority says 0: logical error */
        cfrt_q_free(q);
    }
    printf("shots = %d, bit-flip p = %.3f\n", shots, p);
    printf("raw error rate      = %.4f (ideal %.4f)\n",
           (double)raw_errors / shots, 1.0 - (1.0 - p) * (1.0 - p) * (1.0 - p));
    printf("logical error rate  = %.4f (ideal %.4f)\n",
           (double)logical_errors / shots, 3.0 * p * p - 2.0 * p * p * p);
    return 0;
}
