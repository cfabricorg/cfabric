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
 *   6 CH   7 CRy(theta)   8 CRx(theta)
 * Gate codes (cfrt_q_gate3):
 *   0 CCX (Toffoli: q0,q1 control, q2 target)   1 CSWAP (q0 control)
 * cfrt_q_u3 applies the full 2x2 U3(theta, phi, lambda) matrix in one pass.
 * cfrt_q_cgate(h, mask, target, code, theta) applies a 1-qubit gate code to
 * target when every qubit bit set in mask is 1; cfrt_q_phase_mask(h, mask,
 * theta) multiplies by e^{i theta} the amplitudes where all mask bits are 1.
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

static void cfq_apply_pair(double *v, long long i0, long long i1,
                           double r00, double i00, double r01, double i01,
                           double r10, double i10, double r11, double i11) {
    double xr = v[2 * i0], xi = v[2 * i0 + 1];
    double yr = v[2 * i1], yi = v[2 * i1 + 1];
    v[2 * i0]     = (r00 * xr - i00 * xi) + (r01 * yr - i01 * yi);
    v[2 * i0 + 1] = (r00 * xi + i00 * xr) + (r01 * yi + i01 * yr);
    v[2 * i1]     = (r10 * xr - i10 * xi) + (r11 * yr - i11 * yi);
    v[2 * i1 + 1] = (r10 * xi + i10 * xr) + (r11 * yi + i11 * yr);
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
            cfq_apply_pair(v, i0, i0 + step,
                           r00, i00, r01, i01, r10, i10, r11, i11);
        }
    }
}

/* Scatter the bits of j into the positions other than p<q (two qubits) or
 * p<q<r (three qubits), leaving those positions zero. Lets 2q/3q gates visit
 * only the 2^(n-2) / 2^(n-3) amplitudes they actually touch instead of scanning
 * the whole statevector. */
static long long cfq_deposit2(long long j, int p, int q) {
    long long low  = j & ((1LL << p) - 1);
    long long mid  = (j >> p) & ((1LL << (q - p - 1)) - 1);
    long long high = j >> (q - 1);
    return low | (mid << (p + 1)) | (high << (q + 1));
}

static long long cfq_deposit3(long long j, int p, int q, int r) {
    long long low = j & ((1LL << p) - 1);
    long long a = (j >> p) & ((1LL << (q - p - 1)) - 1);
    long long b = (j >> (q - 1)) & ((1LL << (r - q - 1)) - 1);
    long long c = j >> (r - 2);
    return low | (a << (p + 1)) | (b << (q + 1)) | (c << (r + 1));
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

/* Fill m[0..7] with the 2x2 matrix of 1-qubit gate code:
 * 0 H, 1 X, 2 Y, 3 Z, 4 S, 5 T, 6 Rx, 7 Ry, 8 Rz, 9 P(theta). */
static void cfq_matrix(int code, double theta, double m[8]) {
    double c, sn, t = 0.70710678118654752440;
    m[0] = 1; m[1] = 0; m[2] = 0; m[3] = 0;
    m[4] = 0; m[5] = 0; m[6] = 1; m[7] = 0;
    switch (code) {
    case 0: m[0] = t;  m[2] = t;  m[4] = t;  m[6] = -t; break;
    case 1: m[0] = 0;  m[2] = 1;  m[4] = 1;  m[6] = 0;  break;
    case 2: m[0] = 0;  m[3] = -1; m[5] = 1;  m[6] = 0;  break;
    case 3: m[6] = -1; break;
    case 4: m[7] = 1;  break;
    case 5: m[6] = t;  m[7] = t;  break;
    case 6:
        c = cos(theta * 0.5); sn = sin(theta * 0.5);
        m[0] = c; m[3] = -sn; m[5] = -sn; m[6] = c; break;
    case 7:
        c = cos(theta * 0.5); sn = sin(theta * 0.5);
        m[0] = c; m[2] = -sn; m[4] = sn; m[6] = c; break;
    case 8:
        c = cos(theta * 0.5); sn = sin(theta * 0.5);
        m[0] = c; m[1] = -sn; m[6] = c; m[7] = sn; break;
    case 9:
        c = cos(theta); sn = sin(theta);
        m[6] = c; m[7] = sn; break;
    default: break;
    }
}

void cfrt_q_u3(void *h, long long q, double theta, double phi, double lam) {
    CfQState *s = (CfQState *)h;
    double c, sn, cph, sph, cpl, spl;
    if (!s || q < 0 || q >= s->n) return;
    c = cos(theta * 0.5);
    sn = sin(theta * 0.5);
    cph = cos(phi);
    sph = sin(phi);
    cpl = cos(phi + lam);
    spl = sin(phi + lam);
    cfq_apply1(s->amp, 1LL << s->n, (int)q,
               c, 0.0,
               -sn * cos(lam), -sn * sin(lam),
               sn * cph, sn * sph,
               c * cpl, c * spl);
}

void cfrt_q_gate2(void *h, long long q0, long long q1, long long code, double theta) {
    CfQState *s = (CfQState *)h;
    double *v;
    long long N, b0, b1, j, count;
    int p0, p1;
    if (!s || q0 < 0 || q0 >= s->n || q1 < 0 || q1 >= s->n || q0 == q1) return;
    v = s->amp;
    N = 1LL << s->n;
    b0 = 1LL << q0;
    b1 = 1LL << q1;
    p0 = q0 < q1 ? (int)q0 : (int)q1;
    p1 = q0 < q1 ? (int)q1 : (int)q0;
    count = N >> 2;
    if (code == 4) {              /* CRz(theta): control q0, target q1 */
        double c = cos(theta * 0.5), sn = sin(theta * 0.5);
        for (j = 0; j < count; j++) {
            long long i00 = cfq_deposit2(j, p0, p1);
            long long i10 = i00 | b0;   /* control on, target 0 */
            long long i11 = i00 | b0 | b1;
            cfq_mul(v + 2 * i10, c, -sn);
            cfq_mul(v + 2 * i11, c, sn);
        }
        return;
    }
    if (code == 5) {              /* CP(theta): phase on |11> */
        double c = cos(theta), sn = sin(theta);
        for (j = 0; j < count; j++) {
            long long i11 = cfq_deposit2(j, p0, p1) | b0 | b1;
            cfq_mul(v + 2 * i11, c, sn);
        }
        return;
    }
    if (code == 6) {              /* CH: control q0, target q1 */
        double t = 0.70710678118654752440;
        for (j = 0; j < count; j++) {
            long long i00 = cfq_deposit2(j, p0, p1);
            cfq_apply_pair(v, i00 | b0, i00 | b0 | b1, t, 0, t, 0, t, 0, -t, 0);
        }
        return;
    }
    if (code == 7 || code == 8) { /* CRy(theta) / CRx(theta) */
        double c = cos(theta * 0.5), sn = sin(theta * 0.5);
        for (j = 0; j < count; j++) {
            long long i00 = cfq_deposit2(j, p0, p1);
            long long i10 = i00 | b0;
            long long i11 = i00 | b0 | b1;
            if (code == 7)
                cfq_apply_pair(v, i10, i11, c, 0, -sn, 0, sn, 0, c, 0);
            else
                cfq_apply_pair(v, i10, i11, c, 0, 0, -sn, 0, -sn, c, 0);
        }
        return;
    }
    for (j = 0; j < count; j++) {
        long long i00 = cfq_deposit2(j, p0, p1);
        long long i01 = i00 | b1;
        long long i10 = i00 | b0;
        long long i11 = i00 | b0 | b1;
        if (code == 0)            /* CX: control q0, target q1 */
            cfq_swap(v, i10, i11);
        else if (code == 1)       /* CZ */
            cfq_neg(v, i11);
        else if (code == 2)       /* CY: control q0, target q1 */
            cfq_y_pair(v, i10, i11);
        else if (code == 3)       /* SWAP */
            cfq_swap(v, i01, i10);
    }
}

void cfrt_q_gate3(void *h, long long q0, long long q1, long long q2, long long code) {
    CfQState *s = (CfQState *)h;
    double *v;
    long long N, b0, b1, b2, j, count;
    int p0, p1, p2, tmp;
    if (!s || q0 < 0 || q0 >= s->n || q1 < 0 || q1 >= s->n ||
        q2 < 0 || q2 >= s->n) return;
    if (q0 == q1 || q0 == q2 || q1 == q2) return;
    v = s->amp;
    N = 1LL << s->n;
    b0 = 1LL << q0;
    b1 = 1LL << q1;
    b2 = 1LL << q2;
    p0 = (int)q0; p1 = (int)q1; p2 = (int)q2;
    if (p0 > p1) { tmp = p0; p0 = p1; p1 = tmp; }
    if (p1 > p2) { tmp = p1; p1 = p2; p2 = tmp; }
    if (p0 > p1) { tmp = p0; p0 = p1; p1 = tmp; }
    count = N >> 3;
    for (j = 0; j < count; j++) {
        long long i000 = cfq_deposit3(j, p0, p1, p2);
        if (code == 0) {          /* CCX: controls q0, q1; target q2 */
            long long a = i000 | b0 | b1;
            cfq_swap(v, a, a | b2);
        } else if (code == 1) {   /* CSWAP: control q0, swap q1 and q2 */
            long long a = i000 | b0 | b2;
            cfq_swap(v, a, a ^ b1 ^ b2);
        }
    }
}

static int cfq_popc(long long v) {
    int c = 0;
    while (v) { v &= v - 1; c++; }
    return c;
}

void cfrt_q_cgate(void *h, long long mask, long long q, long long code, double theta) {
    CfQState *s = (CfQState *)h;
    double m[8], *v;
    long long N, bit, i, j;
    int pc, c1 = -1, c2 = -1;
    if (!s || q < 0 || q >= s->n) return;
    bit = 1LL << q;
    if (mask & bit) return;
    v = s->amp;
    N = 1LL << s->n;
    cfq_matrix((int)code, theta, m);
    pc = cfq_popc(mask);
    for (i = 0; i < s->n && (c1 < 0 || c2 < 0); i++) {
        if (mask & (1LL << i)) {
            if (c1 < 0) c1 = (int)i;
            else if (c2 < 0) c2 = (int)i;
        }
    }
    if (pc == 1) {
        /* one control + target: visit only the N/4 pairs where control=1 */
        int p0 = c1 < (int)q ? c1 : (int)q;
        int p1 = c1 < (int)q ? (int)q : c1;
        long long count = N >> 2;
        for (j = 0; j < count; j++) {
            long long base = cfq_deposit2(j, p0, p1) | (1LL << c1);
            cfq_apply_pair(v, base, base | bit, m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7]);
        }
        return;
    }
    if (pc == 2) {
        /* two controls + target: only N/8 base states */
        int pos[3], a, b;
        long long count = N >> 3;
        pos[0] = c1; pos[1] = c2; pos[2] = (int)q;
        for (a = 0; a < 2; a++)
            for (b = a + 1; b < 3; b++)
                if (pos[a] > pos[b]) { int t = pos[a]; pos[a] = pos[b]; pos[b] = t; }
        for (j = 0; j < count; j++) {
            long long base = cfq_deposit3(j, pos[0], pos[1], pos[2]) | mask;
            cfq_apply_pair(v, base, base | bit, m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7]);
        }
        return;
    }
    if (pc == 0) {
        long long step = bit, base, k;
        for (base = 0; base < N; base += step << 1)
            for (k = 0; k < step; k++)
                cfq_apply_pair(v, base + k, base + k + step,
                               m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7]);
        return;
    }
    for (i = 0; i < N; i++) {
        if ((i & bit) == 0 && (i & mask) == mask)
            cfq_apply_pair(v, i, i | bit, m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7]);
    }
}

void cfrt_q_phase_mask(void *h, long long mask, double theta) {
    CfQState *s = (CfQState *)h;
    long long N, i, j;
    double c, sn;
    int pc;
    if (!s) return;
    N = 1LL << s->n;
    c = cos(theta);
    sn = sin(theta);
    pc = cfq_popc(mask);
    if (pc == 0) {
        for (i = 0; i < N; i++) cfq_mul(s->amp + 2 * i, c, sn);
        return;
    }
    if (pc == 1) {
        int p = 0;
        long long bit;
        while (!(mask & (1LL << p))) p++;
        bit = 1LL << p;
        for (i = 0; i < N; i += bit << 1)
            for (j = 0; j < bit; j++)
                cfq_mul(s->amp + 2 * (i + bit + j), c, sn);
        return;
    }
    if (pc == 2) {
        int p0 = -1, p1 = -1;
        long long count;
        for (p0 = 0; p0 < s->n; p0++) if (mask & (1LL << p0)) break;
        for (p1 = p0 + 1; p1 < s->n; p1++) if (mask & (1LL << p1)) break;
        count = N >> 2;
        for (j = 0; j < count; j++) {
            long long idx = cfq_deposit2(j, p0, p1) | mask;
            cfq_mul(s->amp + 2 * idx, c, sn);
        }
        return;
    }
    for (i = 0; i < N; i++)
        if ((i & mask) == mask) cfq_mul(s->amp + 2 * i, c, sn);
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

/* Sample every qubit selected by mask in one call: the returned word has bit q
 * set when qubit q was measured as 1 (bits outside mask are zero). Qubits in
 * mask are collapsed and renormalized, equivalent to sequential measure. */
long long cfrt_q_sample(void *h, long long mask) {
    CfQState *s = (CfQState *)h;
    long long out = 0, q;
    if (!s) return 0;
    for (q = 0; q < s->n; q++)
        if (mask & (1LL << q))
            if (cfrt_q_measure(h, q)) out |= 1LL << q;
    return out;
}

/* Stochastic (trajectory) noise channels. Each call samples the channel once
 * with the runtime PRNG; run many shots to estimate noisy expectation values.
 * These are statevector channels, not a density matrix. */
void cfrt_q_bitflip(void *h, long long q, double p) {
    CfQState *s = (CfQState *)h;
    if (!s || q < 0 || q >= s->n) return;
    if (cfq_rand01() < p) cfrt_q_gate1(h, q, 1, 0.0);
}

void cfrt_q_phaseflip(void *h, long long q, double p) {
    CfQState *s = (CfQState *)h;
    if (!s || q < 0 || q >= s->n) return;
    if (cfq_rand01() < p) cfrt_q_gate1(h, q, 3, 0.0);
}

void cfrt_q_depolarize(void *h, long long q, double p) {
    CfQState *s = (CfQState *)h;
    double c;
    if (!s || q < 0 || q >= s->n) return;
    if (cfq_rand01() >= p) return;
    c = cfq_rand01() * 3.0;
    if (c < 1.0) cfrt_q_gate1(h, q, 1, 0.0);        /* X */
    else if (c < 2.0) cfrt_q_gate1(h, q, 2, 0.0);   /* Y */
    else cfrt_q_gate1(h, q, 3, 0.0);                /* Z */
}
