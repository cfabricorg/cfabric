/* Quantum statevector simulator: a small native CORE runtime.
 *
 * A handle owns 2^n complex amplitudes stored as interleaved (re, im) doubles.
 * The basis index is little-endian: qubit q is bit q of the index, |0...0> is
 * amp[0]. Gates apply in place; measurement samples the marginal of one qubit
 * and renormalizes the surviving amplitudes. Up to 24 qubits (256 MB).
 *
 * Gate codes (cfrt_q_gate1):
 *   0 H   1 X   2 Y   3 Z   4 S   5 T
 *   6 Rx(theta)  7 Ry(theta)  8 Rz(theta)  9 P(theta)
 * Gate codes (cfrt_q_gate2, q0 = control where meaningful, q1 = target):
 *   0 CX   1 CZ   2 CY   3 SWAP   4 CRz(theta)   5 CP(theta)
 * Gate codes (cfrt_q_gate3):
 *   0 CCX (Toffoli: q0,q1 control, q2 target)   1 CSWAP (q0 control)
 */

#define CFQ_MAX_QUBITS 24

typedef struct CfQState {
    long long n;
    double *amp;    /* 2 * (1 << n) doubles: re, im, re, im, ... */
} CfQState;

static uint64_t cfq_rng = 0x9e3779b97f4a7c15ULL;

static uint64_t cfq_rand64(void) {
    uint64_t x = cfq_rng;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    cfq_rng = x;
    return x * 2685821657736338717ULL;
}

static double cfq_rand01(void) {
    return (double)(cfq_rand64() >> 11) * (1.0 / 9007199254740992.0);
}

void cfrt_q_seed(uint64_t seed) {
    cfq_rng = seed ? seed : 0x9e3779b97f4a7c15ULL;
}

void *cfrt_q_alloc(long long n) {
    CfQState *s;
    long long count;
    if (n < 1 || n > CFQ_MAX_QUBITS) return 0;
    s = (CfQState *)malloc(sizeof(CfQState));
    if (!s) return 0;
    count = 1LL << n;
    s->amp = (double *)malloc((size_t)(count * 2) * sizeof(double));
    if (!s->amp) { free(s); return 0; }
    memset(s->amp, 0, (size_t)(count * 2) * sizeof(double));
    s->amp[0] = 1.0;
    s->n = n;
    return s;
}

void cfrt_q_free(void *h) {
    CfQState *s = (CfQState *)h;
    if (!s) return;
    free(s->amp);
    free(s);
}

static void cfq_mul(double *p, double br, double bi) {
    double ar = p[0], ai = p[1];
    p[0] = ar * br - ai * bi;
    p[1] = ar * bi + ai * br;
}

static void cfq_swap(double *v, long long i, long long j) {
    double tr = v[2 * i], ti = v[2 * i + 1];
    v[2 * i]     = v[2 * j];
    v[2 * i + 1] = v[2 * j + 1];
    v[2 * j]     = tr;
    v[2 * j + 1] = ti;
}

static void cfq_neg(double *v, long long i) {
    v[2 * i]     = -v[2 * i];
    v[2 * i + 1] = -v[2 * i + 1];
}

static void cfq_y_pair(double *v, long long i0, long long i1) {
    /* Y: |0> -> i|1>, |1> -> -i|0> */
    double xr = v[2 * i0], xi = v[2 * i0 + 1];
    double yr = v[2 * i1], yi = v[2 * i1 + 1];
    v[2 * i0]     = yi;
    v[2 * i0 + 1] = -yr;
    v[2 * i1]     = -xi;
    v[2 * i1 + 1] = xr;
}

/* Apply the 2x2 complex matrix [[r00+i*i00, r01+i*i01], [r10+i*i10, r11+i*i11]]
 * to the pair (|0>, |1>) of qubit q. */
static void cfq_apply1(double *v, long long N, int q,
                       double r00, double i00, double r01, double i01,
                       double r10, double i10, double r11, double i11) {
    long long step = 1LL << q;
    long long base, j;
    for (base = 0; base < N; base += step << 1) {
        for (j = 0; j < step; j++) {
            long long i0 = base + j;
            long long i1 = i0 + step;
            double xr = v[2 * i0], xi = v[2 * i0 + 1];
            double yr = v[2 * i1], yi = v[2 * i1 + 1];
            v[2 * i0]     = (r00 * xr - i00 * xi) + (r01 * yr - i01 * yi);
            v[2 * i0 + 1] = (r00 * xi + i00 * xr) + (r01 * yi + i01 * yr);
            v[2 * i1]     = (r10 * xr - i10 * xi) + (r11 * yr - i11 * yi);
            v[2 * i1 + 1] = (r10 * xi + i10 * xr) + (r11 * yi + i11 * yr);
        }
    }
}

void cfrt_q_gate1(void *h, long long q, long long code, double theta) {
    CfQState *s = (CfQState *)h;
    double *v;
    long long N;
    double c, sn, t;
    if (!s || q < 0 || q >= s->n) return;
    v = s->amp;
    N = 1LL << s->n;
    t = 0.70710678118654752440;
    switch (code) {
    case 0:  cfq_apply1(v, N, (int)q, t, 0, t, 0, t, 0, -t, 0); break;
    case 1:  cfq_apply1(v, N, (int)q, 0, 0, 1, 0, 1, 0, 0, 0); break;
    case 2:  cfq_apply1(v, N, (int)q, 0, 0, 0, -1, 0, 1, 0, 0); break;
    case 3:  cfq_apply1(v, N, (int)q, 1, 0, 0, 0, 0, 0, -1, 0); break;
    case 4:  cfq_apply1(v, N, (int)q, 1, 0, 0, 0, 0, 0, 0, 1); break;
    case 5:  cfq_apply1(v, N, (int)q, 1, 0, 0, 0, 0, 0, t, t); break;
    case 6:  /* Rx(theta) */
        c = cos(theta * 0.5); sn = sin(theta * 0.5);
        cfq_apply1(v, N, (int)q, c, 0, 0, -sn, 0, -sn, c, 0); break;
    case 7:  /* Ry(theta) */
        c = cos(theta * 0.5); sn = sin(theta * 0.5);
        cfq_apply1(v, N, (int)q, c, 0, -sn, 0, sn, 0, c, 0); break;
    case 8:  /* Rz(theta) */
        c = cos(theta * 0.5); sn = sin(theta * 0.5);
        cfq_apply1(v, N, (int)q, c, -sn, 0, 0, 0, 0, c, sn); break;
    case 9:  /* P(theta) */
        c = cos(theta); sn = sin(theta);
        cfq_apply1(v, N, (int)q, 1, 0, 0, 0, 0, 0, c, sn); break;
    default: break;
    }
}

void cfrt_q_gate2(void *h, long long q0, long long q1, long long code, double theta) {
    CfQState *s = (CfQState *)h;
    double *v;
    long long N, b0, b1, i;
    if (!s || q0 < 0 || q0 >= s->n || q1 < 0 || q1 >= s->n || q0 == q1) return;
    v = s->amp;
    N = 1LL << s->n;
    b0 = 1LL << q0;
    b1 = 1LL << q1;
    if (code == 0) {              /* CX: control q0, target q1 */
        for (i = 0; i < N; i++)
            if ((i & b0) && !(i & b1)) cfq_swap(v, i, i | b1);
    } else if (code == 1) {       /* CZ */
        for (i = 0; i < N; i++)
            if ((i & b0) && (i & b1)) cfq_neg(v, i);
    } else if (code == 2) {       /* CY: control q0, target q1 */
        for (i = 0; i < N; i++)
            if ((i & b0) && !(i & b1)) cfq_y_pair(v, i, i | b1);
    } else if (code == 3) {       /* SWAP */
        for (i = 0; i < N; i++)
            if (!(i & b0) && (i & b1)) cfq_swap(v, i, i ^ b0 ^ b1);
    } else if (code == 4) {       /* CRz(theta): control q0, target q1 */
        double c = cos(theta * 0.5), sn = sin(theta * 0.5);
        for (i = 0; i < N; i++) {
            if ((i & b0) && !(i & b1)) {
                long long j = i | b1;
                cfq_mul(v + 2 * i, c, -sn);
                cfq_mul(v + 2 * j, c, sn);
            }
        }
    } else if (code == 5) {       /* CP(theta): phase on |11> */
        double c = cos(theta), sn = sin(theta);
        for (i = 0; i < N; i++)
            if ((i & b0) && (i & b1)) cfq_mul(v + 2 * i, c, sn);
    }
}

void cfrt_q_gate3(void *h, long long q0, long long q1, long long q2, long long code) {
    CfQState *s = (CfQState *)h;
    double *v;
    long long N, b0, b1, b2, i;
    if (!s || q0 < 0 || q0 >= s->n || q1 < 0 || q1 >= s->n ||
        q2 < 0 || q2 >= s->n) return;
    if (q0 == q1 || q0 == q2 || q1 == q2) return;
    v = s->amp;
    N = 1LL << s->n;
    b0 = 1LL << q0;
    b1 = 1LL << q1;
    b2 = 1LL << q2;
    if (code == 0) {              /* CCX: controls q0, q1; target q2 */
        for (i = 0; i < N; i++)
            if ((i & b0) && (i & b1) && !(i & b2)) cfq_swap(v, i, i | b2);
    } else if (code == 1) {       /* CSWAP: control q0, swap q1 and q2 */
        for (i = 0; i < N; i++)
            if ((i & b0) && !(i & b1) && (i & b2)) cfq_swap(v, i, i ^ b1 ^ b2);
    }
}

double cfrt_q_re(void *h, long long i) {
    CfQState *s = (CfQState *)h;
    if (!s || i < 0 || i >= (1LL << s->n)) return 0.0;
    return s->amp[2 * i];
}

double cfrt_q_im(void *h, long long i) {
    CfQState *s = (CfQState *)h;
    if (!s || i < 0 || i >= (1LL << s->n)) return 0.0;
    return s->amp[2 * i + 1];
}

double cfrt_q_prob(void *h, long long q) {
    CfQState *s = (CfQState *)h;
    double *v;
    long long N, step, base, j;
    double p = 0.0;
    if (!s || q < 0 || q >= s->n) return 0.0;
    v = s->amp;
    N = 1LL << s->n;
    step = 1LL << q;
    for (base = 0; base < N; base += step << 1) {
        for (j = 0; j < step; j++) {
            long long i1 = base + step + j;
            p += v[2 * i1] * v[2 * i1] + v[2 * i1 + 1] * v[2 * i1 + 1];
        }
    }
    if (p < 0.0) p = 0.0;
    if (p > 1.0) p = 1.0;
    return p;
}

long long cfrt_q_measure(void *h, long long q) {
    CfQState *s = (CfQState *)h;
    double *v;
    long long N, step, base, j, outcome;
    double p1, pout, inv, r;
    if (!s || q < 0 || q >= s->n) return 0;
    p1 = cfrt_q_prob(h, q);
    r = cfq_rand01();
    outcome = (r < p1) ? 1 : 0;
    if (outcome) {
        pout = p1;
        if (pout <= 0.0) { outcome = 0; pout = 1.0 - p1; }
    } else {
        pout = 1.0 - p1;
        if (pout <= 0.0) { outcome = 1; pout = p1; }
    }
    if (pout <= 0.0) return outcome;
    inv = 1.0 / sqrt(pout);
    v = s->amp;
    N = 1LL << s->n;
    step = 1LL << q;
    for (base = 0; base < N; base += step << 1) {
        for (j = 0; j < step; j++) {
            long long i0 = base + j;
            long long i1 = i0 + step;
            if (outcome) {
                v[2 * i0] = 0.0; v[2 * i0 + 1] = 0.0;
                v[2 * i1] *= inv; v[2 * i1 + 1] *= inv;
            } else {
                v[2 * i0] *= inv; v[2 * i0 + 1] *= inv;
                v[2 * i1] = 0.0; v[2 * i1 + 1] = 0.0;
            }
        }
    }
    return outcome;
}

void cfrt_q_reset(void *h, long long q) {
    if (cfrt_q_measure(h, q)) cfrt_q_gate1(h, q, 1, 0.0);
}
