/* Clifford stabilizer simulator: a separate native CORE runtime.
 *
 * A handle owns n stabilizing generators in binary symplectic form (Aaronson-
 * Gottesman tableau): each generator is (x, z, r) representing
 * (-1)^r times the Hermitian Pauli with X bits in x and Z bits in z
 * (x_q = z_q = 1 is Y). Gates apply P -> U P U^dagger; Z/X/Y-basis
 * measurements sample and update the generators. Up to 64 qubits, polynomial
 * time in n (independent of 2^n).
 *
 * 1-qubit codes (cfrt_st_gate1): 0 H, 1 X, 2 Y, 3 Z, 4 S, 5 SDG
 * 2-qubit codes (cfrt_st_gate2): 0 CX, 1 CZ, 2 SWAP, 3 CY
 * measure basis: 0 Z, 1 X, 2 Y
 */

#define ST_MAX_QUBITS 64

typedef struct StRow {
    uint64_t x;
    uint64_t z;
    uint8_t r;
} StRow;

typedef struct CfStState {
    long long n;
    StRow *row;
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

static int st_popc(uint64_t v) {
    int c = 0;
    while (v) { v &= v - 1; c++; }
    return c;
}

static int st_ctz(uint64_t v) {
    int c = 0;
    while (!(v & 1ULL)) { v >>= 1; c++; }
    return c;
}

void *cfrt_st_alloc(long long n) {
    CfStState *s;
    long long i;
    if (n < 1 || n > ST_MAX_QUBITS) return 0;
    s = (CfStState *)malloc(sizeof(CfStState));
    if (!s) return 0;
    s->n = n;
    s->row = (StRow *)malloc((size_t)n * sizeof(StRow));
    if (!s->row) { free(s); return 0; }
    for (i = 0; i < n; i++) {
        s->row[i].x = 0;
        s->row[i].z = 1ULL << i;
        s->row[i].r = 0;
    }
    return s;
}

void cfrt_st_free(void *h) {
    CfStState *s = (CfStState *)h;
    if (!s) return;
    free(s->row);
    free(s);
}

/* Multiply two commuting stabilizer rows: a <- a * b. Each row encodes the
 * Hermitian Pauli (-1)^r * i^{x.z} X^x Z^z. Collecting the phase of the
 * product gives a real sign for commuting rows (r_a ^ r_b ^ sign). */
static void st_rowmul(StRow *a, const StRow *b) {
    uint64_t x1 = a->x, z1 = a->z, x2 = b->x, z2 = b->z;
    uint64_t xn = x1 ^ x2, zn = z1 ^ z2;
    int A = st_popc(x1 & z1), B = st_popc(x2 & z2), nw = st_popc(xn & zn);
    int D = st_popc(z1 & x2);
    int E = A + B - nw;          /* power of i from the i^{x.z} factors */
    int sign = ((E & 3) == 2 ? 1 : 0) ^ (D & 1);
    a->r = (uint8_t)(a->r ^ b->r ^ sign);
    a->x = xn;
    a->z = zn;
}

static void st_h(CfStState *s, int q) {
    uint64_t bit = 1ULL << q;
    long long i;
    for (i = 0; i < s->n; i++) {
        StRow *r = &s->row[i];
        int xb = (r->x & bit) != 0, zb = (r->z & bit) != 0;
        if (xb && zb) r->r ^= 1;
        if (xb != zb) { r->x ^= bit; r->z ^= bit; }
    }
}

static void st_s(CfStState *s, int q) {
    uint64_t bit = 1ULL << q;
    long long i;
    for (i = 0; i < s->n; i++) {
        StRow *r = &s->row[i];
        if ((r->x & bit) && (r->z & bit)) r->r ^= 1;
        if (r->x & bit) r->z ^= bit;
    }
}

static void st_sdg(CfStState *s, int q) {
    st_s(s, q);
    st_s(s, q);
    st_s(s, q);
}

static void st_pauli(CfStState *s, int q, int code) {
    uint64_t bit = 1ULL << q;
    long long i;
    for (i = 0; i < s->n; i++) {
        StRow *r = &s->row[i];
        int xb = (r->x & bit) != 0, zb = (r->z & bit) != 0;
        if (code == 1) { if (zb) r->r ^= 1; }          /* X: anticommutes with Z,Y */
        else if (code == 2) { if (xb != zb) r->r ^= 1; } /* Y: with X,Z */
        else { if (xb) r->r ^= 1; }                    /* Z: with X,Y */
    }
}

static void st_cx(CfStState *s, int c, int t) {
    uint64_t cb = 1ULL << c, tb = 1ULL << t;
    long long i;
    for (i = 0; i < s->n; i++) {
        StRow *r = &s->row[i];
        int xc = (r->x & cb) != 0, zt = (r->z & tb) != 0;
        int xt = (r->x & tb) != 0, zc = (r->z & cb) != 0;
        if (xc && zt && (xt ^ zc ^ 1)) r->r ^= 1;
        if (xc) r->x ^= tb;
        if (zt) r->z ^= cb;
    }
}

void cfrt_st_gate1(void *h, long long q, long long code) {
    CfStState *s = (CfStState *)h;
    if (!s || q < 0 || q >= s->n) return;
    switch (code) {
    case 0: st_h(s, (int)q); break;
    case 1: case 2: case 3: st_pauli(s, (int)q, (int)code); break;
    case 4: st_s(s, (int)q); break;
    case 5: st_sdg(s, (int)q); break;
    default: break;
    }
}

void cfrt_st_gate2(void *h, long long q0, long long q1, long long code) {
    CfStState *s = (CfStState *)h;
    if (!s || q0 < 0 || q0 >= s->n || q1 < 0 || q1 >= s->n || q0 == q1) return;
    if (code == 0) {
        st_cx(s, (int)q0, (int)q1);
    } else if (code == 1) {          /* CZ = H(t) CX H(t) */
        st_h(s, (int)q1);
        st_cx(s, (int)q0, (int)q1);
        st_h(s, (int)q1);
    } else if (code == 2) {          /* SWAP = CX(a,b) CX(b,a) CX(a,b) */
        st_cx(s, (int)q0, (int)q1);
        st_cx(s, (int)q1, (int)q0);
        st_cx(s, (int)q0, (int)q1);
    } else if (code == 3) {          /* CY = S(t) CX Sdg(t) */
        st_sdg(s, (int)q1);
        st_cx(s, (int)q0, (int)q1);
        st_s(s, (int)q1);
    }
}

/* Deterministic Z_q outcome: solve Z_q as a product of stabilizer rows and
 * read the accumulated sign. Only called when no row has x on q. */
static int st_deterministic(CfStState *s, int q) {
    StRow basis[128];
    int used[128];
    uint64_t bit = 1ULL << q;
    int i, b;
    for (b = 0; b < 128; b++) used[b] = 0;
    for (i = 0; i < (int)s->n; i++) {
        StRow v = s->row[i];
        while (v.x || v.z) {
            int p = v.x ? st_ctz(v.x) : 64 + st_ctz(v.z);
            if (!used[p]) { used[p] = 1; basis[p] = v; break; }
            st_rowmul(&v, &basis[p]);
        }
    }
    {
        StRow cur;
        cur.x = 0; cur.z = bit; cur.r = 0;
        while (cur.x || cur.z) {
            int p = cur.x ? st_ctz(cur.x) : 64 + st_ctz(cur.z);
            if (!used[p]) return 0;    /* not reachable for a valid tableau */
            st_rowmul(&cur, &basis[p]);
        }
        return (int)cur.r;
    }
}

static int st_measure_z(CfStState *s, int q) {
    uint64_t bit = 1ULL << q;
    long long i;
    int p = -1, outcome;
    for (i = 0; i < s->n; i++)
        if (s->row[i].x & bit) { p = (int)i; break; }
    if (p < 0) return st_deterministic(s, q);
    outcome = (int)(st_rand64() & 1ULL);
    for (i = 0; i < s->n; i++)
        if (i != p && (s->row[i].x & bit)) st_rowmul(&s->row[i], &s->row[p]);
    s->row[p].x = 0;
    s->row[p].z = bit;
    s->row[p].r = (uint8_t)outcome;
    return outcome;
}

long long cfrt_st_measure(void *h, long long q, long long basis) {
    CfStState *s = (CfStState *)h;
    int out;
    if (!s || q < 0 || q >= s->n) return -1;
    if (basis == 0) {
        out = st_measure_z(s, (int)q);
    } else if (basis == 1) {          /* X basis: H, measure Z, H */
        st_h(s, (int)q);
        out = st_measure_z(s, (int)q);
        st_h(s, (int)q);
    } else if (basis == 2) {          /* Y basis: Sdg, H, measure Z, H, S */
        st_sdg(s, (int)q);
        st_h(s, (int)q);
        out = st_measure_z(s, (int)q);
        st_h(s, (int)q);
        st_s(s, (int)q);
    } else {
        return -1;
    }
    return (long long)out;
}

double cfrt_st_prob(void *h, long long q) {
    CfStState *s = (CfStState *)h;
    uint64_t bit;
    long long i;
    if (!s || q < 0 || q >= s->n) return 0.0;
    bit = 1ULL << q;
    for (i = 0; i < s->n; i++)
        if (s->row[i].x & bit) return 0.5;
    return (double)st_deterministic(s, (int)q);
}
