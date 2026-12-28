/* CHSH Bell inequality on the cfrt_q_* statevector runtime.
 *
 * Each shot prepares |Phi+>, rotates both qubits by the chosen measurement
 * angle, and measures. The classical host repeats this in a tight native loop.
 * Local hidden variables bound |S| <= 2; quantum mechanics reaches 2*sqrt(2).
 */
#include <stdio.h>

static double correlation(double theta_a, double theta_b, int shots,
                          unsigned long long seed) {
    int i, sum = 0;
    cfrt_q_seed(seed);
    for (i = 0; i < shots; i++) {
        void *q = cfrt_q_alloc(2);
        int ma, mb;
        cfrt_q_gate1(q, 0, 0, 0.0);       /* H(a) */
        cfrt_q_gate2(q, 0, 1, 0, 0.0);    /* CX(a, b) */
        cfrt_q_gate1(q, 0, 7, -theta_a);  /* Ry(-theta_a) on a */
        cfrt_q_gate1(q, 1, 7, -theta_b);  /* Ry(-theta_b) on b */
        ma = cfrt_q_measure(q, 0);
        mb = cfrt_q_measure(q, 1);
        sum += (ma == mb) ? 1 : -1;
        cfrt_q_free(q);
    }
    return (double)sum / (double)shots;
}

int main(void) {
    const int shots = 2000;
    const double A = 0.0, Ap = 1.5707963267948966;
    const double B = 0.7853981633974483, Bp = -0.7853981633974483;
    double EAB = correlation(A, B, shots, 1);
    double EABp = correlation(A, Bp, shots, 2);
    double EApB = correlation(Ap, B, shots, 3);
    double EApBp = correlation(Ap, Bp, shots, 4);
    double S = EAB + EABp + EApB - EApBp;

    printf("shots     = %d\n", shots);
    printf("E(A,B)    = %+.4f\n", EAB);
    printf("E(A,B')   = %+.4f\n", EABp);
    printf("E(A',B)   = %+.4f\n", EApB);
    printf("E(A',B')  = %+.4f\n", EApBp);
    printf("S         = %+.4f\n", S);
    printf("2*sqrt(2) = %+.4f\n", 2.8284271247461903);
    return 0;
}
