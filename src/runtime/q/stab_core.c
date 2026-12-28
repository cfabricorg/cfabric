/* Clifford stabilizer simulator: a separate native CORE runtime.
 *
 * A handle owns n stabilizing generators in binary symplectic form (Aaronson-
 * Gottesman tableau): each generator is (x, z, r) representing
 * (-1)^r times the Hermitian Pauli with X bits in x and Z bits in z
 * (x_q = z_q = 1 is Y; sign rules use P = i^{x.z} X^x Z^z). Bitvectors are
 * multi-word up to 1024 qubits; time is polynomial in n.
 *
 * 1-qubit codes (cfrt_st_gate1): 0 H, 1 X, 2 Y, 3 Z, 4 S, 5 SDG
 * 2-qubit codes (cfrt_st_gate2): 0 CX, 1 CZ, 2 SWAP, 3 CY
 * measure basis: 0 Z, 1 X, 2 Y
 */

#define ST_MAX_QUBITS 1024
#define ST_WMAX ((ST_MAX_QUBITS + 63) / 64)

typedef struct CfStState {
    long long n;
    long long W;
    uint64_t *x;        /* n rows of W words */
    uint64_t *z;
    uint8_t *r;         /* n sign bits */
    uint64_t *bx;       /* elimination scratch: 2n rows of W words */
    uint64_t *bz;
    uint8_t *br;
    uint8_t *bused;
} CfStState;

static uint64_t st_rng = 0x9e3779b97f4a7c15ULL;

static uint64_t st_rand64(void) {
    uint64_t x = st_rng;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    st_rng = x;
    return x * 2685821657736338717ULL;
}

void cfrt_st_seed(uint64_t seed) {
    st_rng = seed ? seed : 0x9e3779b97f4a7c15ULL;
}

static int st_popc64(uint64_t v) {
    int c = 0;
    while (v) { v &= v - 1; c++; }
    return c;
}

static int st_ctz64(uint64_t v) {
    int c = 0;
    while (!(v & 1ULL)) { v >>= 1; c++; }
    return c;
}

static int st_bit(const uint64_t *row, long long q) {
    return (int)((row[q >> 6] >> (q & 63)) & 1ULL);
}

static void st_flip(uint64_t *row, long long q) {
    row[q >> 6] ^= 1ULL << (q & 63);
}

void *cfrt_st_alloc(long long n) {
    CfStState *s;
    long long i;
    if (n < 1 || n > ST_MAX_QUBITS) return 0;
    s = (CfStState *)malloc(sizeof(CfStState));
    if (!s) return 0;
    s->n = n;
    s->W = (n + 63) / 64;
    s->x = (uint64_t *)malloc((size_t)(n * s->W) * sizeof(uint64_t));
    s->z = (uint64_t *)malloc((size_t)(n * s->W) * sizeof(uint64_t));
    s->r = (uint8_t *)malloc((size_t)n * sizeof(uint8_t));
    s->bx = (uint64_t *)malloc((size_t)(2 * n * s->W) * sizeof(uint64_t));
    s->bz = (uint64_t *)malloc((size_t)(2 * n * s->W) * sizeof(uint64_t));
    s->br = (uint8_t *)malloc((size_t)(2 * n) * sizeof(uint8_t));
    s->bused = (uint8_t *)malloc((size_t)(2 * n) * sizeof(uint8_t));
    if (!s->x || !s->z || !s->r || !s->bx || !s->bz || !s->br || !s->bused) {
        free(s->x); free(s->z); free(s->r);
        free(s->bx); free(s->bz); free(s->br); free(s->bused);
        free(s);
        return 0;
    }
    for (i = 0; i < n * s->W; i++) { s->x[i] = 0; s->z[i] = 0; }
    for (i = 0; i < n; i++) {
        s->z[i * s->W + (i >> 6)] = 1ULL << (i & 63);
        s->r[i] = 0;
    }
    return s;
}

void cfrt_st_free(void *h) {
    CfStState *s = (CfStState *)h;
    if (!s) return;
    free(s->x); free(s->z); free(s->r);
    free(s->bx); free(s->bz); free(s->br); free(s->bused);
    free(s);
}

void *cfrt_st_clone(void *h) {
    CfStState *s = (CfStState *)h;
    CfStState *c;
    long long i;
    if (!s) return 0;
    c = (CfStState *)cfrt_st_alloc(s->n);
    if (!c) return 0;
    for (i = 0; i < s->n * s->W; i++) { c->x[i] = s->x[i]; c->z[i] = s->z[i]; }
    for (i = 0; i < s->n; i++) c->r[i] = s->r[i];
    return c;
}

/* a <- a * b for commuting stabilizer rows; words point at row arrays. */
static void st_rowmul(uint64_t *ax, uint64_t *az, uint8_t *ar,
                      const uint64_t *bx, const uint64_t *bz, uint8_t br, long long W) {
    int A = 0, B = 0, D = 0, nw = 0, E, sign;
    long long w;
    for (w = 0; w < W; w++) {
        A += st_popc64(ax[w] & az[w]);
        B += st_popc64(bx[w] & bz[w]);
        D += st_popc64(az[w] & bx[w]);
        nw += st_popc64((ax[w] ^ bx[w]) & (az[w] ^ bz[w]));
    }
    E = A + B - nw;
    sign = ((E & 3) == 2 ? 1 : 0) ^ (D & 1);
    *ar = (uint8_t)(*ar ^ br ^ sign);
    for (w = 0; w < W; w++) { ax[w] ^= bx[w]; az[w] ^= bz[w]; }
}

static void st_h(CfStState *s, long long q) {
    long long i;
    for (i = 0; i < s->n; i++) {
        uint64_t *rx = s->x + i * s->W, *rz = s->z + i * s->W;
        int xb = st_bit(rx, q), zb = st_bit(rz, q);
        if (xb && zb) s->r[i] ^= 1;
        if (xb != zb) { st_flip(rx, q); st_flip(rz, q); }
    }
}

static void st_s(CfStState *s, long long q) {
    long long i;
    for (i = 0; i < s->n; i++) {
        uint64_t *rx = s->x + i * s->W, *rz = s->z + i * s->W;
        int xb = st_bit(rx, q), zb = st_bit(rz, q);
        if (xb && zb) s->r[i] ^= 1;
        if (xb) st_flip(rz, q);
    }
}

static void st_sdg(CfStState *s, long long q) {
    st_s(s, q);
    st_s(s, q);
    st_s(s, q);
}

static void st_pauli(CfStState *s, long long q, int code) {
    long long i;
    for (i = 0; i < s->n; i++) {
        uint64_t *rx = s->x + i * s->W, *rz = s->z + i * s->W;
        int xb = st_bit(rx, q), zb = st_bit(rz, q);
        if (code == 1) { if (zb) s->r[i] ^= 1; }
        else if (code == 2) { if (xb != zb) s->r[i] ^= 1; }
        else { if (xb) s->r[i] ^= 1; }
    }
}

static void st_cx(CfStState *s, long long c, long long t) {
    long long i;
    for (i = 0; i < s->n; i++) {
        uint64_t *rx = s->x + i * s->W, *rz = s->z + i * s->W;
        int xc = st_bit(rx, c), zt = st_bit(rz, t);
        int xt = st_bit(rx, t), zc = st_bit(rz, c);
        if (xc && zt && (xt ^ zc ^ 1)) s->r[i] ^= 1;
        if (xc) st_flip(rx, t);
        if (zt) st_flip(rz, c);
    }
}

void cfrt_st_gate1(void *h, long long q, long long code) {
    CfStState *s = (CfStState *)h;
    if (!s || q < 0 || q >= s->n) return;
    switch (code) {
    case 0: st_h(s, q); break;
    case 1: case 2: case 3: st_pauli(s, q, (int)code); break;
    case 4: st_s(s, q); break;
    case 5: st_sdg(s, q); break;
    default: break;
    }
}

void cfrt_st_gate2(void *h, long long q0, long long q1, long long code) {
    CfStState *s = (CfStState *)h;
    if (!s || q0 < 0 || q0 >= s->n || q1 < 0 || q1 >= s->n || q0 == q1) return;
    if (code == 0) {
        st_cx(s, q0, q1);
    } else if (code == 1) {          /* CZ = H(t) CX H(t) */
        st_h(s, q1); st_cx(s, q0, q1); st_h(s, q1);
    } else if (code == 2) {          /* SWAP = CX(a,b) CX(b,a) CX(a,b) */
        st_cx(s, q0, q1); st_cx(s, q1, q0); st_cx(s, q0, q1);
    } else if (code == 3) {          /* CY = S(t) CX Sdg(t) */
        st_sdg(s, q1); st_cx(s, q0, q1); st_s(s, q1);
    }
}

/* Lowest set bit of (vx, vz): x-bit index if any, else n + z-bit index. */
static int st_pivot(const uint64_t *vx, const uint64_t *vz, long long n, long long W) {
    long long w;
    int b;
    for (w = 0; w < W; w++)
        if (vx[w]) { b = st_ctz64(vx[w]); return (int)(w * 64 + b); }
    for (w = 0; w < W; w++)
        if (vz[w]) { b = st_ctz64(vz[w]); return (int)(n + w * 64 + b); }
    return -1;
}

/* Insert all stabilizer rows into the scratch linear basis, then reduce the
 * target vector (tx,tz) and return its sign bit if it is in the group, or -1
 * when it is not. Caller must clear bused first (done here). */
static int st_solve(CfStState *s, const uint64_t *tx, const uint64_t *tz) {
    long long i, w, n = s->n, W = s->W;
    uint64_t vx[ST_WMAX], vz[ST_WMAX];
    uint8_t vr;
    int p, in_group;
    for (i = 0; i < 2 * n; i++) s->bused[i] = 0;
    for (i = 0; i < n; i++) {
        for (w = 0; w < W; w++) {
            vx[w] = s->x[i * W + w];
            vz[w] = s->z[i * W + w];
        }
        vr = s->r[i];
        for (;;) {
            p = st_pivot(vx, vz, n, W);
            if (p < 0) break;
            if (!s->bused[p]) {
                s->bused[p] = 1;
                for (w = 0; w < W; w++) {
                    s->bx[p * W + w] = vx[w];
                    s->bz[p * W + w] = vz[w];
                }
                s->br[p] = vr;
                break;
            }
            st_rowmul(vx, vz, &vr, s->bx + p * W, s->bz + p * W, s->br[p], W);
        }
    }
    for (w = 0; w < W; w++) { vx[w] = tx[w]; vz[w] = tz[w]; }
    vr = 0;
    in_group = 1;
    for (;;) {
        p = st_pivot(vx, vz, n, W);
        if (p < 0) break;
        if (!s->bused[p]) { in_group = 0; break; }
        st_rowmul(vx, vz, &vr, s->bx + p * W, s->bz + p * W, s->br[p], W);
    }
    return in_group ? (int)vr : -1;
}

static int st_deterministic(CfStState *s, long long q) {
    uint64_t tx[ST_WMAX], tz[ST_WMAX];
    long long w;
    int r;
    for (w = 0; w < s->W; w++) { tx[w] = 0; tz[w] = 0; }
    tz[q >> 6] = 1ULL << (q & 63);
    r = st_solve(s, tx, tz);
    return r < 0 ? 0 : r;
}

static int st_measure_z(CfStState *s, long long q) {
    long long i, w, n = s->n, W = s->W;
    long long p = -1;
    int outcome;
    for (i = 0; i < n; i++)
        if (st_bit(s->x + i * W, q)) { p = i; break; }
    if (p < 0) return st_deterministic(s, q);
    outcome = (int)(st_rand64() & 1ULL);
    for (i = 0; i < n; i++) {
        if (i != p && st_bit(s->x + i * W, q))
            st_rowmul(s->x + i * W, s->z + i * W, &s->r[i],
                      s->x + p * W, s->z + p * W, s->r[p], W);
    }
    for (w = 0; w < W; w++) {
        s->x[p * W + w] = 0;
        s->z[p * W + w] = 0;
    }
    s->z[p * W + (q >> 6)] = 1ULL << (q & 63);
    s->r[p] = (uint8_t)outcome;
    return outcome;
}

long long cfrt_st_measure(void *h, long long q, long long basis) {
    CfStState *s = (CfStState *)h;
    int out;
    if (!s || q < 0 || q >= s->n) return -1;
    if (basis == 0) {
        out = st_measure_z(s, q);
    } else if (basis == 1) {
        st_h(s, q);
        out = st_measure_z(s, q);
        st_h(s, q);
    } else if (basis == 2) {
        st_sdg(s, q);
        st_h(s, q);
        out = st_measure_z(s, q);
        st_h(s, q);
        st_s(s, q);
    } else {
        return -1;
    }
    return (long long)out;
}

void cfrt_st_reset(void *h, long long q) {
    CfStState *s = (CfStState *)h;
    if (!s || q < 0 || q >= s->n) return;
    if (st_measure_z(s, q)) st_pauli(s, q, 1);
}

/* Sample qubits selected by mask (bits 0..62) without modifying the state. */
long long cfrt_st_sample(void *h, long long mask) {
    CfStState *s = (CfStState *)h;
    CfStState *c;
    long long out = 0, q;
    if (!s) return 0;
    c = (CfStState *)cfrt_st_clone(h);
    if (!c) return 0;
    for (q = 0; q < s->n && q < 63; q++)
        if (mask & (1LL << q))
            if (st_measure_z(c, q)) out |= 1LL << q;
    cfrt_st_free(c);
    return out;
}

double cfrt_st_prob(void *h, long long q) {
    CfStState *s = (CfStState *)h;
    long long i;
    if (!s || q < 0 || q >= s->n) return 0.0;
    for (i = 0; i < s->n; i++)
        if (st_bit(s->x + i * s->W, q)) return 0.5;
    return (double)st_deterministic(s, q);
}

/* Expectation of the Pauli <xmask,zmask> (qubits 0..63): +1, -1 or 0. */
long long cfrt_st_expect(void *h, uint64_t xmask, uint64_t zmask) {
    CfStState *s = (CfStState *)h;
    uint64_t tx[ST_WMAX], tz[ST_WMAX];
    long long w;
    int r;
    if (!s) return 0;
    for (w = 0; w < s->W; w++) { tx[w] = 0; tz[w] = 0; }
    if (s->W > 1) {
        /* Pauli masks cover qubits 0..63 only; rows on higher qubits remain in
         * the elimination, but a target confined to the low word can only be
         * in the group if the higher words cancel. */
    }
    tx[0] = xmask;
    tz[0] = zmask;
    r = st_solve(s, tx, tz);
    if (r < 0) return 0;
    return r == 0 ? 1 : -1;
}
