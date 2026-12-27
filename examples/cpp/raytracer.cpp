/* 320x200 Reflective 3D Raytracer (IEEE-754 f64), C++ port of
 * examples/c/raytracer.c with identical scene and arithmetic.
 * Matches PyFabric's 3-sphere + checkered floor + shadows + 1-bounce
 * reflections scene; prints an image checksum for regression diffing.
 */
#include <cstdio>
#include <cstdint>
#include <cmath>
#include <vector>

struct Sphere {
    double cx, cy, cz, r;
    double cr, cg, cb, refl;
};

static Sphere g_spheres[3];

static double clamp01(double v) {
    if (v < 0.0) return 0.0;
    if (v > 1.0) return 1.0;
    return v;
}

static bool trace_hit(double ox, double oy, double oz,
                      double dx, double dy, double dz,
                      double *out_t, int *out_id) {
    double best_t = 1e9;
    int best_id = -1;

    /* Checkered floor plane y = -1.0 */
    if (dy < -1e-6) {
        double tf = (-1.0 - oy) / dy;
        if (tf > 1e-4 && tf < best_t) {
            best_t = tf;
            best_id = 100;
        }
    }

    for (int i = 0; i < 3; i++) {
        double rx = ox - g_spheres[i].cx;
        double ry = oy - g_spheres[i].cy;
        double rz = oz - g_spheres[i].cz;
        double b  = rx * dx + ry * dy + rz * dz;
        double c  = rx * rx + ry * ry + rz * rz - g_spheres[i].r * g_spheres[i].r;
        double disc = b * b - c;
        if (disc > 0.0) {
            double t = -b - std::sqrt(disc);
            if (t > 1e-4 && t < best_t) {
                best_t = t;
                best_id = i;
            }
        }
    }
    *out_t  = best_t;
    *out_id = best_id;
    return best_id >= 0;
}

static void shade(double ox, double oy, double oz,
                  double dx, double dy, double dz,
                  int depth, double *rr, double *rg, double *rb) {
    double t = 0.0;
    int id = -1;
    if (!trace_hit(ox, oy, oz, dx, dy, dz, &t, &id)) {
        double k = clamp01(0.5 * (dy + 1.0));
        *rr = (1.0 - k) * 0.90 + k * 0.35;
        *rg = (1.0 - k) * 0.95 + k * 0.55;
        *rb = (1.0 - k) * 1.00 + k * 0.95;
        return;
    }

    double hx = ox + dx * t;
    double hy = oy + dy * t;
    double hz = oz + dz * t;
    double nx = 0.0, ny = 0.0, nz = 0.0;
    double br = 0.0, bg = 0.0, bb = 0.0, refl = 0.0;

    if (id == 100) {
        nx = 0.0; ny = 1.0; nz = 0.0;
        int chk = ((int)std::floor(hx) + (int)std::floor(hz)) & 1;
        if (chk) { br = 0.85; bg = 0.85; bb = 0.85; }
        else     { br = 0.15; bg = 0.15; bb = 0.18; }
        refl = 0.25;
    } else {
        double invr = 1.0 / g_spheres[id].r;
        nx = (hx - g_spheres[id].cx) * invr;
        ny = (hy - g_spheres[id].cy) * invr;
        nz = (hz - g_spheres[id].cz) * invr;
        br = g_spheres[id].cr;
        bg = g_spheres[id].cg;
        bb = g_spheres[id].cb;
        refl = g_spheres[id].refl;
    }

    /* Directional light */
    double lx = -0.577350269, ly = 0.577350269, lz = -0.577350269;
    double st = 0.0;
    int sid = -1;
    bool in_shadow = trace_hit(hx + nx * 1e-4, hy + ny * 1e-4, hz + nz * 1e-4,
                               lx, ly, lz, &st, &sid);

    double diff = clamp01(nx * lx + ny * ly + nz * lz);
    double spec = 0.0;
    if (!in_shadow && diff > 0.0) {
        double vx = -dx, vy = -dy, vz = -dz;
        double hvx = lx + vx, hvy = ly + vy, hvz = lz + vz;
        double hlen = std::sqrt(hvx * hvx + hvy * hvy + hvz * hvz);
        double ndh = clamp01((nx * hvx + ny * hvy + nz * hvz) / hlen);
        double p2 = ndh * ndh;
        double p4 = p2 * p2;
        double p8 = p4 * p4;
        double p16 = p8 * p8;
        spec = p16 * p16 * 0.6;
    }
    if (in_shadow) diff = 0.0;

    double amb = 0.14;
    double lr = br * (amb + 0.86 * diff) + spec;
    double lg = bg * (amb + 0.86 * diff) + spec;
    double lb = bb * (amb + 0.86 * diff) + spec;

    if (depth > 0 && refl > 0.0) {
        double dn = dx * nx + dy * ny + dz * nz;
        double rx = dx - 2.0 * dn * nx;
        double ry = dy - 2.0 * dn * ny;
        double rz = dz - 2.0 * dn * nz;
        double fr = 0.0, fg = 0.0, fb = 0.0;
        shade(hx + nx * 1e-4, hy + ny * 1e-4, hz + nz * 1e-4,
              rx, ry, rz, depth - 1, &fr, &fg, &fb);
        double k = 1.0 - refl;
        lr = lr * k + fr * refl;
        lg = lg * k + fg * refl;
        lb = lb * k + fb * refl;
    }

    *rr = clamp01(lr);
    *rg = clamp01(lg);
    *rb = clamp01(lb);
}

int main() {
    g_spheres[0].cx =  0.0; g_spheres[0].cy =  0.0; g_spheres[0].cz = 4.0; g_spheres[0].r = 1.0;
    g_spheres[0].cr = 0.90; g_spheres[0].cg = 0.22; g_spheres[0].cb = 0.20; g_spheres[0].refl = 0.35;
    g_spheres[1].cx = -1.9; g_spheres[1].cy = -0.2; g_spheres[1].cz = 4.6; g_spheres[1].r = 0.8;
    g_spheres[1].cr = 0.20; g_spheres[1].cg = 0.78; g_spheres[1].cb = 0.35; g_spheres[1].refl = 0.30;
    g_spheres[2].cx =  1.8; g_spheres[2].cy = -0.3; g_spheres[2].cz = 3.5; g_spheres[2].r = 0.7;
    g_spheres[2].cr = 0.25; g_spheres[2].cg = 0.45; g_spheres[2].cb = 0.92; g_spheres[2].refl = 0.45;

    const int W = 320, H = 200;
    std::vector<uint8_t> img((size_t)(W * H * 3));
    uint64_t checksum = 0;

    for (int y = 0; y < H; y++) {
        double v = (0.5 - ((double)y + 0.5) / (double)H) * 1.1;
        for (int x = 0; x < W; x++) {
            double u = (((double)x + 0.5) / (double)W - 0.5) * 1.76;
            double len = std::sqrt(u * u + v * v + 1.0);
            double dx = u / len, dy = v / len, dz = 1.0 / len;
            double r = 0.0, g = 0.0, b = 0.0;
            shade(0.0, 0.2, 0.0, dx, dy, dz, 1, &r, &g, &b);
            uint8_t ir = (uint8_t)(r * 255.0);
            uint8_t ig = (uint8_t)(g * 255.0);
            uint8_t ib = (uint8_t)(b * 255.0);
            int idx = (y * W + x) * 3;
            img[idx] = ir; img[idx + 1] = ig; img[idx + 2] = ib;
            checksum += (uint64_t)ir + (uint64_t)ig + (uint64_t)ib;
        }
    }

    std::printf("raytracer 320x200 checksum=%llu\n", (unsigned long long)checksum);
    return 0;
}
