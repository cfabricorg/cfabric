/* Differential test for Brick #5: 128-bit SIMD IR (NEON & SSE2/SSE4.1) Auto-Vectorizer
 * Exercises V1 (fill), V2 (copy + overlap guard), V3 (in-place |=, +=, *=),
 * V4 (SAXPY f32/f64), V5 (sum & dot i32/i64/f32/f64) with odd lengths + global arrays.
 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>

static int64_t G_A[131];
static int64_t G_B[131];

static int32_t dot_i32(const int32_t *a, const int32_t *b, int n) {
    int32_t s = 0;
    for (int i = 0; i < n; i++) s += a[i] * b[i];
    return s;
}

static double dot_f64(const double *a, const double *b, int n) {
    double s = 0.0;
    for (int i = 0; i < n; i++) s += a[i] * b[i];
    return s;
}

static float saxpy_f32(float a, const float *x, float *y, int n) {
    for (int i = 0; i < n; i++) y[i] += a * x[i];
    float s = 0.0f;
    for (int i = 0; i < n; i++) s += y[i];
    return s;
}

static double saxpy_f64(double a, const double *x, double *y, int n) {
    for (int i = 0; i < n; i++) y[i] += a * x[i];
    double s = 0.0;
    for (int i = 0; i < n; i++) s += y[i];
    return s;
}

static void copy_overlap_test(int32_t *buf, int n) {
    /* Overlapping forward copy: dst = buf + 2, src = buf -> alias guard must preserve exact scalar semantics! */
    int32_t *dst = buf + 2;
    int32_t *src = buf;
    for (int i = 0; i < n; i++) dst[i] = src[i];
}

/* V7: two-term fused-multiply-add updates, the shape of a velocity/position
 * integrator.  Both spellings (`x*s1 + y*s2` and `(x +/- y)*s`) and both step
 * widths are exercised: runtime bounds take the 32-byte step, constant bounds
 * of 3 take a single 16-byte vector plus the exact scalar remainder. */
static void v7_fma2(double *d, const double *x, const double *y, int n) {
    double s1 = 0.5, s2 = -0.25;
    for (int i = 0; i < n; i++) d[i] += x[i] * s1 + y[i] * s2;
    for (int i = 0; i < n; i++) d[i] += x[i] * s1 - y[i] * s1;
}

static void v7_fma1(double *d, const double *x, const double *y, int n) {
    double s = 0.125;
    for (int i = 0; i < n; i++) d[i] += (x[i] + y[i]) * s;
    for (int i = 0; i < n; i++) d[i] += (x[i] - y[i]) * s;
}

/* Constant trip counts 3 and 5: one 16-byte vector iteration plus a 1- and
 * 3-element scalar tail respectively. */
static void v7_short3(double *d, const double *x, const double *y) {
    double s1 = 0.5, s2 = 0.25;
    for (int i = 0; i < 3; i++) d[i] += x[i] * s1 + y[i] * s2;
    for (int i = 0; i < 3; i++) d[i] += (x[i] + y[i]) * s1;
}

static void v7_short5(double *d, const double *x, const double *y) {
    double s = 0.75;
    for (int i = 0; i < 5; i++) d[i] += (x[i] - y[i]) * s;
    for (int i = 0; i < 5; i++) d[i] += x[i] * s + y[i] * s;
}

/* Same shapes on float (VEC_F32x4) and with a global destination. */
static void v7_f32(float *d, const float *x, const float *y, int n) {
    float s = 0.5f;
    for (int i = 0; i < n; i++) d[i] += x[i] * s + y[i] * s;
    for (int i = 0; i < n; i++) d[i] += (x[i] - y[i]) * s;
}

/* V1 with a float literal: `arr[i] = 0.0` must reach the fill template. */
static void v1_f64_zero(double *d, int n) {
    for (int i = 0; i < n; i++) d[i] = 0.0;
    for (int i = 0; i < 3; i++) d[i] = 1.5;
}

/* V9: combined byte scan -- the sum and the hit count share one loaded
 * vector (sum widens with OP_VPADAL, hits widen an all-ones mask). */
static void v9_byte_scan(const uint8_t *a, int n, int64_t *out_sum, int64_t *out_hits) {
    int64_t s = 0, h = 0;
    for (int i = 0; i < n; i++) { s += a[i]; h += (a[i] == 42); }
    *out_sum = s; *out_hits = h;
}

int main(void) {
    /* V1: byte & global int64 fills */
    uint8_t bytes[137];
    for (int i = 0; i < 137; i++) bytes[i] = 7;
    int64_t bsum = 0;
    for (int i = 0; i < 137; i++) bsum += bytes[i];

    for (int i = 0; i < 131; i++) G_A[i] = 0x105;
    for (int i = 0; i < 131; i++) G_B[i] = G_A[i];
    for (int i = 0; i < 131; i++) G_A[i] = 0x20A;
    for (int i = 0; i < 131; i++) G_B[i] |= G_A[i];
    int64_t gsum = 0;
    for (int i = 0; i < 131; i++) gsum += G_B[i];

    /* V2/V3/V5: int32 copy, +=, *=, dot, overlap safety */
    int32_t ia[103], ib[103], ic[103];
    for (int i = 0; i < 103; i++) { ia[i] = i * 3 - 50; ib[i] = (i & 7) - 3; }
    for (int i = 0; i < 103; i++) ic[i] = ia[i];
    for (int i = 0; i < 103; i++) ic[i] += ib[i];
    for (int i = 0; i < 103; i++) ic[i] *= ib[i];
    int32_t isum = 0;
    for (int i = 0; i < 103; i++) isum += ic[i];
    int32_t idot = dot_i32(ia, ib, 103);

    int32_t ov[40];
    for (int i = 0; i < 40; i++) ov[i] = i + 1;
    copy_overlap_test(ov, 36);
    int32_t ov_chk = ov[0] + ov[1] + ov[10] + ov[25] + ov[37];

    /* V4/V5: f32 & f64 SAXPY & dot */
    float fx[67], fy[67];
    double dx[67], dy[67];
    for (int i = 0; i < 67; i++) {
        fx[i] = (float)(i - 30) * 0.25f;
        fy[i] = (float)(i & 15) * 0.5f;
        dx[i] = (double)(i - 30) * 0.125;
        dy[i] = (double)(i & 15) * 0.25;
    }
    float  sf32 = saxpy_f32(1.5f, fx, fy, 67);
    double sf64 = saxpy_f64(2.25, dx, dy, 67);
    double df64 = dot_f64(dx, dy, 67);

    /* V7: vector + exact scalar remainder on odd, even and very short trips */
    double ad[70], ax[70], ay[70];
    float  fd[70], fx2[70], fy2[70];
    for (int i = 0; i < 70; i++) {
        ad[i] = (double)(i - 35) * 0.375;
        ax[i] = (double)(i & 7) * 0.5 - 1.0;
        ay[i] = (double)(i & 3) * 0.25 + 0.5;
        fd[i] = (float)i * 0.125f;
        fx2[i] = (float)(i & 5) * 0.5f;
        fy2[i] = (float)(i & 3) * 0.25f;
    }
    v7_fma2(ad, ax, ay, 67);          /* runtime bound, 32B step */
    v7_fma1(ad, ax, ay, 65);
    v7_f32(fd, fx2, fy2, 63);
    v1_f64_zero(ad, 17);              /* float-literal fill */
    v7_short3(ad, ax, ay);            /* constant bound 3  -> 1 vector + 1 tail */
    v7_short5(ad, ax, ay);            /* constant bound 5  -> 2 vectors + 1 tail */
    double v7sum = 0.0;
    float  v7sumf = 0.0f;
    for (int i = 0; i < 67; i++) v7sum += ad[i] * (double)(i + 1);
    for (int i = 0; i < 63; i++) v7sumf += fd[i] * (float)(i + 1);

    /* V9: combined byte scan on the host ISA */
    uint8_t scan[257];
    for (int i = 0; i < 257; i++) scan[i] = (uint8_t)(i * 17 + 3);
    int64_t scan_sum, scan_hits;
    v9_byte_scan(scan, 257, &scan_sum, &scan_hits);

    printf("bsum=%lld gsum=%lld isum=%d idot=%d ov=%d sf32=%.3f sf64=%.4f df64=%.4f v7=%.5f v7f=%.4f scan=%lld:%lld\n",
           (long long)bsum, (long long)gsum, isum, idot, ov_chk, (double)sf32, sf64, df64,
           v7sum, (double)v7sumf, (long long)scan_sum, (long long)scan_hits);
    return 0;
}
