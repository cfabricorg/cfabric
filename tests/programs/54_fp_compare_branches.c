/* Ordered vs unordered floating-point comparisons, used as branches and as
 * values.  NaN must keep every ordered comparison false and every negated
 * ordered comparison true, including the fused compare-and-branch paths. */
#include <stdio.h>

typedef union { unsigned long long u; double d; } D;
typedef union { unsigned int u; float f; } F;

static volatile double gd[6];
static volatile float gf[6];

static int d_b_lt(double a, double b) { if (a < b) return 1; return 0; }
static int d_b_le(double a, double b) { if (a <= b) return 1; return 0; }
static int d_b_gt(double a, double b) { if (a > b) return 1; return 0; }
static int d_b_ge(double a, double b) { if (a >= b) return 1; return 0; }
static int d_b_eq(double a, double b) { if (a == b) return 1; return 0; }
static int d_b_ne(double a, double b) { if (a != b) return 1; return 0; }
static int d_v_lt(double a, double b) { return a < b; }
static int d_v_le(double a, double b) { return a <= b; }
static int d_v_gt(double a, double b) { return a > b; }
static int d_v_ge(double a, double b) { return a >= b; }
static int d_v_eq(double a, double b) { return a == b; }
static int d_v_ne(double a, double b) { return a != b; }

static int f_b_lt(float a, float b) { if (a < b) return 1; return 0; }
static int f_b_le(float a, float b) { if (a <= b) return 1; return 0; }
static int f_b_gt(float a, float b) { if (a > b) return 1; return 0; }
static int f_b_ge(float a, float b) { if (a >= b) return 1; return 0; }

int main(void) {
    D d;
    d.u = 0x7ff8000000000000ULL; gd[0] = d.d; /* quiet NaN */
    d.u = 0xfff0000000000000ULL; gd[1] = d.d; /* -inf */
    gd[2] = -1.0; gd[3] = 0.0; gd[4] = 1.0;
    d.u = 0x7ff0000000000000ULL; gd[5] = d.d; /* +inf */

    F f;
    f.u = 0x7fc00000u; gf[0] = f.f;
    f.u = 0xff800000u; gf[1] = f.f;
    gf[2] = -1.0f; gf[3] = 0.0f; gf[4] = 1.0f; gf[5] = 0.0f;

    unsigned long long h = 0;
    for (int i = 0; i < 6; i++) {
        for (int j = 0; j < 6; j++) {
            double a = gd[i], b = gd[j];
            int bits = d_b_lt(a,b) | (d_b_le(a,b) << 1) | (d_b_gt(a,b) << 2) |
                       (d_b_ge(a,b) << 3) | (d_b_eq(a,b) << 4) | (d_b_ne(a,b) << 5);
            int vals = d_v_lt(a,b) | (d_v_le(a,b) << 1) | (d_v_gt(a,b) << 2) |
                       (d_v_ge(a,b) << 3) | (d_v_eq(a,b) << 4) | (d_v_ne(a,b) << 5);
            h = h * 131ULL + (unsigned)bits;
            h = h * 131ULL + (unsigned)vals;
        }
    }
    for (int i = 0; i < 6; i++) {
        for (int j = 0; j < 6; j++) {
            float a = gf[i], b = gf[j];
            int bits = f_b_lt(a,b) | (f_b_le(a,b) << 1) | (f_b_gt(a,b) << 2) |
                       (f_b_ge(a,b) << 3);
            h = h * 131ULL + (unsigned)bits;
        }
    }
    printf("fp_compare=%llu\n", h);
    return 0;
}
