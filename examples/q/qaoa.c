/* QAOA p=1 for Max-Cut on a triangle, using the statevector amplitudes for
 * exact expectation values. The classical host sweeps (gamma, beta) on a
 * 32x32 grid; each circuit is three qubits, so the whole search is instant.
 *
 * Triangle Max-Cut has classical maximum 2 (any two vertices on one side).
 */
#include <stdio.h>

static const double PI = 3.14159265358979323846;
static const int EDGES[3][2] = {{0, 1}, {1, 2}, {0, 2}};

static double expected_cut(void *q) {
    double e = 0.0;
    long long k;
    for (k = 0; k < 8; k++) {
        double re = cfrt_q_re(q, k), im = cfrt_q_im(q, k);
        double p = re * re + im * im;
        int b0 = (int)(k & 1), b1 = (int)((k >> 1) & 1), b2 = (int)((k >> 2) & 1);
        e += p * ((b0 != b1) + (b1 != b2) + (b0 != b2));
    }
    return e;
}

static void qaoa_circuit(void *q, double gamma, double beta) {
    int i, e;
    for (i = 0; i < 3; i++) cfrt_q_gate1(q, i, 0, 0.0);   /* H^3 */
    for (e = 0; e < 3; e++) {
        int a = EDGES[e][0], b = EDGES[e][1];
        /* exp(-i gamma Z_a Z_b) = CX(a,b) Rz(2*gamma)_b CX(a,b) */
        cfrt_q_gate2(q, a, b, 0, 0.0);
        cfrt_q_gate1(q, b, 8, 2.0 * gamma);
        cfrt_q_gate2(q, a, b, 0, 0.0);
    }
    for (i = 0; i < 3; i++) cfrt_q_gate1(q, i, 6, 2.0 * beta); /* Rx(2*beta) */
}

int main(void) {
    int ig, ib;
    double best = -1.0, best_g = 0.0, best_b = 0.0;
    for (ig = 0; ig < 32; ig++) {
        double gamma = (PI / 2.0) * (double)ig / 31.0;
        for (ib = 0; ib < 32; ib++) {
            double beta = (PI / 2.0) * (double)ib / 31.0;
            void *q = cfrt_q_alloc(3);
            double v;
            qaoa_circuit(q, gamma, beta);
            v = expected_cut(q);
            if (v > best) { best = v; best_g = gamma; best_b = beta; }
            cfrt_q_free(q);
        }
    }
    printf("triangle MaxCut, p=1 QAOA over a 32x32 grid\n");
    printf("best <cut> = %.6f (classical max 2)\n", best);
    printf("gamma = %.6f beta = %.6f\n", best_g, best_b);
    return 0;
}
