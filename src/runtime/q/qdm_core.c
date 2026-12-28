/* Quantum density-matrix simulator: a separate native CORE runtime.
 *
 * A handle owns a 2^n x 2^n complex density matrix stored row-major as
 * interleaved (re, im) doubles. Gates apply rho -> U rho U^dagger on the
 * 1-qubit or 2-qubit subspace; noise channels blend Pauli-conjugated copies,
 * giving exact mixed-state probabilities without shot noise. Up to 10 qubits
 * (16 MB state; channel temporaries add up to 48 MB).
 *
 * 1-qubit gate codes (cfrt_dm_gate1):
 *   0 H, 1 X, 2 Y, 3 Z, 4 S, 5 T, 6 Rx, 7 Ry, 8 Rz, 9 P(theta)
 * 2-qubit gate codes (cfrt_dm_gate2, q0 = control where meaningful):
 *   0 CX, 1 CZ, 2 CY, 3 SWAP, 4 CRz, 5 CP, 6 CH, 7 CRy, 8 CRx
 */

#define QDM_MAX_QUBITS 10

typedef struct CfDmState {
    long long n;
    long long dim;
    double *rho;    /* 2 * dim * dim doubles */
} CfDmState;

void *cfrt_dm_alloc(long long n) {
    CfDmState *s;
    long long d;
    if (n < 1 || n > QDM_MAX_QUBITS) return 0;
    s = (CfDmState *)malloc(sizeof(CfDmState));
    if (!s) return 0;
    d = 1LL << n;
    s->rho = (double *)malloc((size_t)(2 * d * d) * sizeof(double));
    if (!s->rho) { free(s); return 0; }
    memset(s->rho, 0, (size_t)(2 * d * d) * sizeof(double));
    s->rho[0] = 1.0;
    s->n = n;
    s->dim = d;
    return s;
}

void cfrt_dm_free(void *h) {
    CfDmState *s = (CfDmState *)h;
    if (!s) return;
    free(s->rho);
    free(s);
}

static void dm_cmul(double ar, double ai, double br, double bi, double *rr, double *ri) {
    *rr = ar * br - ai * bi;
    *ri = ar * bi + ai * br;
}

static void dm_matrix1(int code, double theta, double m[8]) {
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

/* rho -> U rho U^dagger for a 1-qubit matrix m on qubit q, in place. */
static void dm_apply1_buf(double *r, long long D, int q, const double m[8]) {
    long long bit = 1LL << q, base, a, i, j;
    double m00r = m[0], m00i = m[1], m01r = m[2], m01i = m[3];
    double m10r = m[4], m10i = m[5], m11r = m[6], m11i = m[7];
    /* left multiply: pairs of rows */
    for (base = 0; base < D; base += bit << 1) {
        for (a = 0; a < bit; a++) {
            long long i0 = base + a, i1 = i0 + bit;
            for (j = 0; j < D; j++) {
                double *p0 = r + 2 * (i0 * D + j);
                double *p1 = r + 2 * (i1 * D + j);
                double xr = p0[0], xi = p0[1], yr = p1[0], yi = p1[1];
                double t0r, t0i, t1r, t1i;
                dm_cmul(m00r, m00i, xr, xi, &t0r, &t0i);
                dm_cmul(m01r, m01i, yr, yi, &t1r, &t1i);
                p0[0] = t0r + t1r; p0[1] = t0i + t1i;
                dm_cmul(m10r, m10i, xr, xi, &t0r, &t0i);
                dm_cmul(m11r, m11i, yr, yi, &t1r, &t1i);
                p1[0] = t0r + t1r; p1[1] = t0i + t1i;
            }
        }
    }
    /* right multiply by U^dagger: pairs of columns */
    for (base = 0; base < D; base += bit << 1) {
        for (a = 0; a < bit; a++) {
            long long c0 = base + a, c1 = c0 + bit;
            for (i = 0; i < D; i++) {
                double *p0 = r + 2 * (i * D + c0);
                double *p1 = r + 2 * (i * D + c1);
                double xr = p0[0], xi = p0[1], yr = p1[0], yi = p1[1];
                double t0r, t0i, t1r, t1i;
                dm_cmul(xr, xi, m00r, -m00i, &t0r, &t0i);
                dm_cmul(yr, yi, m01r, -m01i, &t1r, &t1i);
                p0[0] = t0r + t1r; p0[1] = t0i + t1i;
                dm_cmul(xr, xi, m10r, -m10i, &t0r, &t0i);
                dm_cmul(yr, yi, m11r, -m11i, &t1r, &t1i);
                p1[0] = t0r + t1r; p1[1] = t0i + t1i;
            }
        }
    }
}

void cfrt_dm_gate1(void *h, long long q, long long code, double theta) {
    CfDmState *s = (CfDmState *)h;
    double m[8];
    if (!s || q < 0 || q >= s->n) return;
    dm_matrix1((int)code, theta, m);
    dm_apply1_buf(s->rho, s->dim, (int)q, m);
}

void cfrt_dm_u3(void *h, long long q, double theta, double phi, double lam) {
    CfDmState *s = (CfDmState *)h;
    double m[8], c, sn, cph, sph, cpl, spl;
    if (!s || q < 0 || q >= s->n) return;
    c = cos(theta * 0.5); sn = sin(theta * 0.5);
    cph = cos(phi); sph = sin(phi);
    cpl = cos(phi + lam); spl = sin(phi + lam);
    m[0] = c; m[1] = 0;
    m[2] = -sn * cos(lam); m[3] = -sn * sin(lam);
    m[4] = sn * cph; m[5] = sn * sph;
    m[6] = c * cpl; m[7] = c * spl;
    dm_apply1_buf(s->rho, s->dim, (int)q, m);
}

static void dm_matrix2(int code, double theta, double m[32]) {
    int i;
    double c, sn, t = 0.70710678118654752440;
    for (i = 0; i < 32; i++) m[i] = 0.0;
#define DM_SET(a, b, re, im) do { m[((a) * 4 + (b)) * 2] = (re); m[((a) * 4 + (b)) * 2 + 1] = (im); } while (0)
    DM_SET(0, 0, 1, 0); DM_SET(1, 1, 1, 0); DM_SET(2, 2, 1, 0); DM_SET(3, 3, 1, 0);
    switch (code) {
    case 0: /* CX: swap 1 <-> 3 */
        DM_SET(1, 1, 0, 0); DM_SET(3, 3, 0, 0);
        DM_SET(1, 3, 1, 0); DM_SET(3, 1, 1, 0); break;
    case 1: /* CZ */
        DM_SET(3, 3, -1, 0); break;
    case 2: /* CY */
        DM_SET(1, 1, 0, 0); DM_SET(3, 3, 0, 0);
        DM_SET(3, 1, 0, 1); DM_SET(1, 3, 0, -1); break;
    case 3: /* SWAP: swap 1 <-> 2 */
        DM_SET(1, 1, 0, 0); DM_SET(2, 2, 0, 0);
        DM_SET(1, 2, 1, 0); DM_SET(2, 1, 1, 0); break;
    case 4: /* CRz */
        c = cos(theta * 0.5); sn = sin(theta * 0.5);
        DM_SET(1, 1, c, -sn); DM_SET(3, 3, c, sn); break;
    case 5: /* CP */
        c = cos(theta); sn = sin(theta);
        DM_SET(3, 3, c, sn); break;
    case 6: /* CH */
        DM_SET(1, 1, t, 0); DM_SET(3, 3, -t, 0);
        DM_SET(1, 3, t, 0); DM_SET(3, 1, t, 0); break;
    case 7: /* CRy */
        c = cos(theta * 0.5); sn = sin(theta * 0.5);
        DM_SET(1, 1, c, 0); DM_SET(3, 3, c, 0);
        DM_SET(1, 3, -sn, 0); DM_SET(3, 1, sn, 0); break;
    case 8: /* CRx */
        c = cos(theta * 0.5); sn = sin(theta * 0.5);
        DM_SET(1, 1, c, 0); DM_SET(3, 3, c, 0);
        DM_SET(1, 3, 0, -sn); DM_SET(3, 1, 0, -sn); break;
    default: break;
    }
#undef DM_SET
}

static long long dm_deposit2(long long j, int p, int q) {
    long long low = j & ((1LL << p) - 1);
    long long mid = (j >> p) & ((1LL << (q - p - 1)) - 1);
    long long high = j >> (q - 1);
    return low | (mid << (p + 1)) | (high << (q + 1));
}

void cfrt_dm_gate2(void *h, long long q0, long long q1, long long code, double theta) {
    CfDmState *s = (CfDmState *)h;
    double m[32], olr[4], oli[4], nlr[4], nli[4];
    long long D, b0, b1, groups, j, k, a, b, c;
    int p0, p1;
    if (!s || q0 < 0 || q0 >= s->n || q1 < 0 || q1 >= s->n || q0 == q1) return;
    if (code < 0 || code > 8) return;
    dm_matrix2((int)code, theta, m);
    D = s->dim;
    b0 = 1LL << q0; b1 = 1LL << q1;
    p0 = (int)(q0 < q1 ? q0 : q1);
    p1 = (int)(q0 < q1 ? q1 : q0);
    groups = D >> 2;
    /* left multiply: M on rows */
    for (c = 0; c < D; c++) {
        for (j = 0; j < groups; j++) {
            long long base = dm_deposit2(j, p0, p1);
            long long idx[4];
            idx[0] = base; idx[1] = base | b0; idx[2] = base | b1; idx[3] = base | b0 | b1;
            for (k = 0; k < 4; k++) {
                olr[k] = s->rho[2 * (idx[k] * D + c)];
                oli[k] = s->rho[2 * (idx[k] * D + c) + 1];
            }
            for (a = 0; a < 4; a++) {
                double sr = 0.0, si = 0.0;
                for (b = 0; b < 4; b++) {
                    double tr, ti;
                    dm_cmul(m[(a * 4 + b) * 2], m[(a * 4 + b) * 2 + 1],
                            olr[b], oli[b], &tr, &ti);
                    sr += tr; si += ti;
                }
                nlr[a] = sr; nli[a] = si;
            }
            for (a = 0; a < 4; a++) {
                s->rho[2 * (idx[a] * D + c)] = nlr[a];
                s->rho[2 * (idx[a] * D + c) + 1] = nli[a];
            }
        }
    }
    /* right multiply: rho U^dagger on columns */
    for (c = 0; c < D; c++) {
        for (j = 0; j < groups; j++) {
            long long base = dm_deposit2(j, p0, p1);
            long long idx[4];
            idx[0] = base; idx[1] = base | b0; idx[2] = base | b1; idx[3] = base | b0 | b1;
            for (a = 0; a < 4; a++) {
                olr[a] = s->rho[2 * (c * D + idx[a])];
                oli[a] = s->rho[2 * (c * D + idx[a]) + 1];
            }
            for (b = 0; b < 4; b++) {
                double sr = 0.0, si = 0.0;
                for (a = 0; a < 4; a++) {
                    double tr, ti;
                    dm_cmul(olr[a], oli[a],
                            m[(b * 4 + a) * 2], -m[(b * 4 + a) * 2 + 1], &tr, &ti);
                    sr += tr; si += ti;
                }
                nlr[b] = sr; nli[b] = si;
            }
            for (a = 0; a < 4; a++) {
                s->rho[2 * (c * D + idx[a])] = nlr[a];
                s->rho[2 * (c * D + idx[a]) + 1] = nli[a];
            }
        }
    }
}

static double *dm_copy(const CfDmState *s) {
    size_t nbytes = (size_t)(2 * s->dim * s->dim) * sizeof(double);
    double *t = (double *)malloc(nbytes);
    if (t) memcpy(t, s->rho, nbytes);
    return t;
}

static void dm_blend1(CfDmState *s, const double m[8], long long q, double p) {
    size_t count = (size_t)(2 * s->dim * s->dim);
    double *t;
    size_t k;
    if (p <= 0.0) return;
    if (p > 1.0) p = 1.0;
    t = dm_copy(s);
    if (!t) return;
    dm_apply1_buf(t, s->dim, (int)q, m);
    for (k = 0; k < count; k++)
        s->rho[k] = (1.0 - p) * s->rho[k] + p * t[k];
    free(t);
}

void cfrt_dm_bitflip(void *h, long long q, double p) {
    static const double X[8] = {0, 0, 1, 0, 1, 0, 0, 0};
    CfDmState *s = (CfDmState *)h;
    if (!s || q < 0 || q >= s->n) return;
    dm_blend1(s, X, q, p);
}

void cfrt_dm_phaseflip(void *h, long long q, double p) {
    static const double Z[8] = {1, 0, 0, 0, 0, 0, -1, 0};
    CfDmState *s = (CfDmState *)h;
    if (!s || q < 0 || q >= s->n) return;
    dm_blend1(s, Z, q, p);
}

void cfrt_dm_depolarize(void *h, long long q, double p) {
    static const double P[3][8] = {
        {0, 0, 1, 0, 1, 0, 0, 0},     /* X */
        {0, 0, 0, -1, 0, 1, 0, 0},    /* Y */
        {1, 0, 0, 0, 0, 0, -1, 0},    /* Z */
    };
    CfDmState *s = (CfDmState *)h;
    size_t count, k;
    double *work, *acc;
    int i;
    if (!s || q < 0 || q >= s->n) return;
    if (p <= 0.0) return;
    if (p > 1.0) p = 1.0;
    count = (size_t)(2 * s->dim * s->dim);
    work = dm_copy(s);
    acc = (double *)malloc(count * sizeof(double));
    if (!work || !acc) { free(work); free(acc); return; }
    for (k = 0; k < count; k++) acc[k] = 0.0;
    for (i = 0; i < 3; i++) {
        memcpy(work, s->rho, count * sizeof(double));
        dm_apply1_buf(work, s->dim, (int)q, P[i]);
        for (k = 0; k < count; k++) acc[k] += work[k];
    }
    for (k = 0; k < count; k++)
        s->rho[k] = (1.0 - p) * s->rho[k] + (p / 3.0) * acc[k];
    free(work);
    free(acc);
}

double cfrt_dm_prob(void *h, long long q) {
    CfDmState *s = (CfDmState *)h;
    long long D, i, bit;
    double p = 0.0;
    if (!s || q < 0 || q >= s->n) return 0.0;
    D = s->dim;
    bit = 1LL << q;
    for (i = 0; i < D; i++)
        if (i & bit) p += s->rho[2 * (i * D + i)];
    if (p < 0.0) p = 0.0;
    if (p > 1.0) p = 1.0;
    return p;
}

double cfrt_dm_prob_index(void *h, long long i) {
    CfDmState *s = (CfDmState *)h;
    if (!s || i < 0 || i >= s->dim) return 0.0;
    return s->rho[2 * (i * s->dim + i)];
}

double cfrt_dm_purity(void *h) {
    CfDmState *s = (CfDmState *)h;
    long long k, count;
    double p = 0.0;
    if (!s) return 0.0;
    count = 2 * s->dim * s->dim;
    for (k = 0; k < count; k++) p += s->rho[k] * s->rho[k];
    return p;
}
