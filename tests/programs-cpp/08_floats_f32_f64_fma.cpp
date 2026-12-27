#include <cstdio>
#include <cmath>

static double dot_f64(const double *a, const double *b, int n) {
    double s = 0.0;
    for (int i = 0; i < n; i++) {
        s = a[i] * b[i] + s;
    }
    return s;
}

static float dot_f32(const float *a, const float *b, int n) {
    float s = 0.0f;
    for (int i = 0; i < n; i++) {
        s = a[i] * b[i] + s;
    }
    return s;
}

int main() {
    double a[8], b[8];
    float  fa[8], fb[8];
    for (int i = 0; i < 8; i++) {
        a[i] = (double)(i + 1) * 0.5;
        b[i] = (double)(8 - i) * 0.25;
        fa[i] = (float)a[i];
        fb[i] = (float)b[i];
    }
    double d64 = dot_f64(a, b, 8);
    float  d32 = dot_f32(fa, fb, 8);
    double fl  = std::floor(-3.2) + std::floor(4.9) + std::fabs(-7.5) + std::sqrt(81.0);
    double tr  = std::sin(0.5) * std::sin(0.5) + std::cos(0.5) * std::cos(0.5);
    std::printf("%.4f %.4f %.2f %.6f\n", d64, (double)d32, fl, tr);
    return 0;
}
