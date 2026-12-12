/* ============================================================================
 * RT1.C — Eric Graham's 1987 Juggler raytracer, ported so a 2026 JIT can run it.
 *
 * Original:  Copyright 1987 Eric Graham
 *            "Permission is granted to copy and modify this file, provided
 *             that this notice is retained."
 * Source:    https://github.com/AlphaPixel/Eric-Graham-1987-Juggler-Raytracer-1.0
 *            (Raytracer_1987_Graham_Source_Code/rt1.c)
 *
 * The algorithm, constants and loop structure below are Graham's. The edits are
 * mechanical and deliberately few:
 *
 *   1. K&R function definitions -> ANSI prototypes; implicit `int` -> explicit.
 *   2. struct tags renamed rt_* and functions prefixed rt_*, so this file can be
 *      concatenated with tigr into a single translation unit (see tigr_host.h).
 *   3. function-local `static` tables (minglint, zenith, f1/f2) hoisted to file
 *      scope, which is where the compiler would put them anyway.
 *   4. sphere / lamp / shadow / reflection scans call rt_nearest() and
 *      rt_hit_any() (bvh.c) instead of looping the whole sphere array. These
 *      return exactly what the loops returned; `JUGGLER_BRUTE` selects the
 *      plain loops and the two modes are asserted bit-identical by the tests.
 *   5. mirror recursion is bounded by RT_MAX_DEPTH. The published code has no
 *      limit, which is an infinite-regress hazard between two mirrors.
 *
 * One correction, called out because it is the only change to the maths:
 *
 *   The published reflect() ends with  y[k] = xv*v[k] / (xn*n[k])  — a
 *   division by the normal's components. Any axis-aligned normal has n[k]==0
 *   and the result is +/-inf/NaN for most sphere normals besides. The comment
 *   above the function says what it is meant to compute ("law of reflection"),
 *   and its own decomposition gives v = n(x.n) - x, so the intended expression
 *   is  y = xv*v - xn*n  ==  x - 2(x.n)n. That is what ships here; the 1987
 *   reference frame is the test (tests/integration/test_juggler.py).
 * ========================================================================== */
#ifndef GRAHAM_RT1_C
#define GRAHAM_RT1_C

#include <math.h>

#define RT_BIG   1.0e10
#define RT_SMALL 1.0e-3
#define RT_DULL    0
#define RT_BRIGHT  1
#define RT_MIRROR  2

#ifndef RT_MAX_DEPTH
#define RT_MAX_DEPTH 32
#endif

struct rt_lamp {
    double pos[3];      /* position of lamp */
    double color[3];    /* color of lamp */
    double radius;      /* size of lamp */
};

struct rt_sphere {
    double pos[3];      /* position of sphere */
    double color[3];    /* color of sphere */
    double radius;      /* size of sphere */
    int type;           /* RT_DULL, RT_BRIGHT or RT_MIRROR */
};

struct rt_patch {       /* a small bit of something visible */
    double pos[3];      /* position */
    double normal[3];   /* direction 90 degrees to surface */
    double color[3];    /* color of patch */
};

struct rt_world {       /* everything in the universe, except observer */
    int numsp;          /* number of spheres */
    struct rt_sphere *sp;
    int numlmp;         /* number of lamps */
    struct rt_lamp *lmp;
    struct rt_patch horizon[2];   /* alternate squares on the ground */
    double illum[3];    /* background diffuse illumination */
    double skyhor[3];   /* sky color at horizon */
    double skyzen[3];   /* sky color overhead */
};

struct rt_observer {
    double obspos[3];   /* his position */
    double viewdir[3];  /* direction he is looking */
    double uhat[3];     /* left to right in view plane */
    double vhat[3];     /* down to up in view plane */
    double fl, px, py;  /* focal length and pixel sizes */
    int nx, ny;         /* number of pixels */
};

/* ---- state that was function-local `static` in 1987 ---- */
static double rt_zenith[3] = { 0.0, 0.0, 1.0 };
static double rt_f1 = 1.5;
static double rt_f2 = 0.4;
static double rt_minglint = 0.95;

static int rt_depth = 0;        /* current mirror recursion depth */
static int rt_depth_max = 0;    /* high-water mark, reported by the CLI */

/* ---- prototypes (K&R had none) ---- */
static void rt_vecsub(double *a, double *b, double *c);
static void rt_vecprod(double *a, double *b, double *c);
static int  rt_veczero(double *v);
static double rt_dot(double *a, double *b);
static void rt_colorcpy(double *a, double *b);
static void rt_veccopy(double *a, double *b);
static void rt_genline(double *l, double *a, double *b);
static void rt_point(double *pos, double t, double *line);
static int  rt_intsplin_p(double *t, double *line, double *spos, double srad);
static int  rt_intsplin(double *t, double *line, struct rt_sphere *sp);
static int  rt_intsplin_lamp(double *t, double *line, struct rt_lamp *lp);
static int  rt_inthor(double *t, double *line);
static void rt_setnorm(struct rt_patch *p, struct rt_sphere *s);
static int  rt_gingham(double *pos);
static void rt_reflect(double *y, double *n, double *x);
static void rt_skybrite(double *brite, double *line, struct rt_world *w);
static int  rt_glint(double *brite, struct rt_patch *p, struct rt_world *w,
                     struct rt_sphere *spc, double *incident);
static void rt_mirror(double *brite, struct rt_patch *p, struct rt_world *w,
                      double *incident);
static void rt_pixbrite(double *brite, struct rt_patch *p, struct rt_world *w,
                        struct rt_sphere *spc);
static void rt_raytrace(double *brite, double *line, struct rt_world *w);
static void rt_pixline(double *line, struct rt_observer *o, int i, int j);

/* ---- acceleration, implemented in bvh.c ---- */
static int rt_nearest(struct rt_world *w, double *line, struct rt_sphere *skip,
                      double *tmin, struct rt_sphere **spout);
static int rt_hit_any(struct rt_world *w, double *line, struct rt_sphere *skip);

/* ========================================================================== */

static void rt_vecsub(double *a, double *b, double *c) {
    int k;
    for (k = 0; k < 3; ++k) a[k] = b[k] - c[k];
}

static void rt_vecprod(double *a, double *b, double *c) {
    a[0] = b[1] * c[2] - b[2] * c[1];
    a[1] = b[2] * c[0] - b[0] * c[2];
    a[2] = b[0] * c[1] - b[1] * c[0];
}

static int rt_veczero(double *v) {
    if (v[0] != 0.0) return 0;
    if (v[1] != 0.0) return 0;
    if (v[2] != 0.0) return 0;
    return 1;
}

static double rt_dot(double *a, double *b) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static void rt_colorcpy(double *a, double *b) {
    int k;
    for (k = 0; k < 3; ++k) a[k] = b[k];
}

static void rt_veccopy(double *a, double *b) {
    int k;
    for (k = 0; k < 3; ++k) a[k] = b[k];
}

/* generate the equation of a line through the two points a and b */
static void rt_genline(double *l, double *a, double *b) {
    int k;
    for (k = 0; k < 3; ++k) { *l++ = a[k]; *l++ = b[k] - a[k]; }
}

/* calculate position of a point on the line with parameter t */
static void rt_point(double *pos, double t, double *line) {
    int k;
    double a;
    for (k = 0; k < 3; ++k) {
        a = *line++;
        pos[k] = a + (*line++) * t;
    }
}

/* intersection of sphere and line: t is where on the line the sphere is hit.
 * Factored out of intsplin() so the lamp scan (which the 1987 code performed by
 * passing a struct lamp* to a function typed struct sphere*) stays typesafe;
 * the two structs share pos[] and radius at identical offsets. */
static int rt_intsplin_p(double *t, double *line, double *spos, double srad) {
    double a, b, c, d, p, q, tt;
    int k;
    a = b = 0.0;
    c = srad; c = -c * c;
    for (k = 0; k < 3; ++k) {
        p = (*line++) - spos[k];
        q = *line++;
        a = q * q + a;
        tt = q * p;
        b = tt + tt + b;
        c = p * p + c;
    }                       /* a,b,c are coefficients of the quadratic for t */
    d = b * b - 4.0 * a * c;
    if (d <= 0) return 0;   /* line misses sphere */
    d = sqrt(d);
    *t = -(b + d) / (a + a);
    if (*t < RT_SMALL) *t = (d - b) / (a + a);
    return *t > RT_SMALL;   /* is the sphere in front of us? */
}

static int rt_intsplin(double *t, double *line, struct rt_sphere *sp) {
    return rt_intsplin_p(t, line, sp->pos, sp->radius);
}

static int rt_intsplin_lamp(double *t, double *line, struct rt_lamp *lp) {
    return rt_intsplin_p(t, line, lp->pos, lp->radius);
}

/* intersection of line with ground (the plane z = 0) */
static int rt_inthor(double *t, double *line) {
    if (line[5] == 0.0) return 0;
    *t = -line[4] / line[5];
    return *t > RT_SMALL;
}

/* normal (radial) direction of sphere */
static void rt_setnorm(struct rt_patch *p, struct rt_sphere *s) {
    double a;
    int k;
    rt_vecsub(p->normal, p->pos, s->pos);
    a = 1.0 / s->radius;
    for (k = 0; k < 3; ++k) p->normal[k] = p->normal[k] * a;
}

/* are we on 'black' or 'white' tile? tiles are 3 units wide */
static int rt_gingham(double *pos) {
    double x, y;
    int kx, ky;
    kx = ky = 0; x = pos[0]; y = pos[1];
    if (x < 0) { x = -x; ++kx; }
    if (y < 0.0) { y = -y; ++ky; }
    return ((((int)x) + kx) / 3 + (((int)y) + ky) / 3) % 2;
}

/* law of reflection, n is unit normal, x is incoming ray, y is outgoing ray */
static void rt_reflect(double *y, double *n, double *x) {
    double u[3], v[3], vv, xn, xv;
    int k;
    rt_vecprod(u, x, n);        /* normal to the plane of n and y */
    if (rt_veczero(u)) {        /* bounce right back */
        y[0] = -x[0]; y[1] = -x[1]; y[2] = -x[2];
        return;
    }
    rt_vecprod(v, u, n);        /* u, v and n are orthogonal */
    vv = rt_dot(v, v);
    xv = rt_dot(x, v) / vv;
    xn = rt_dot(x, n);
    for (k = 0; k < 3; ++k) y[k] = xv * v[k] - xn * n[k];
}

/* calculate sky color: blend from the zenith to the horizon */
static void rt_skybrite(double *brite, double *line, struct rt_world *w) {
    double sin2, cos2;
    int k;
    sin2 = line[5] * line[5];
    sin2 /= (line[1] * line[1] + line[3] * line[3] + sin2);
    cos2 = 1.0 - sin2;
    for (k = 0; k < 3; ++k)
        brite[k] = cos2 * w->skyhor[k] + sin2 * w->skyzen[k];
}

/* are we looking at a highlight? */
static int rt_glint(double *brite, struct rt_patch *p, struct rt_world *w,
                    struct rt_sphere *spc, double *incident) {
    int k, l, firstlite;
    double line[6], t, r, lp[3], *pp, *ll, cosi;
    double incvec[3], refvec[3], ref2;
    firstlite = 1;
    for (l = 0; l < w->numlmp; ++l) {
        ll = w->lmp[l].pos; pp = p->pos;
        rt_vecsub(lp, ll, pp);
        cosi = rt_dot(lp, p->normal);
        if (cosi <= 0.0) continue;      /* not with this lamp! */
        rt_genline(line, pp, ll);
        if (rt_hit_any(w, line, spc)) continue;
        if (firstlite) {
            incvec[0] = incident[1];
            incvec[1] = incident[3];
            incvec[2] = incident[5];
            rt_reflect(refvec, p->normal, incvec);
            ref2 = rt_dot(refvec, refvec);
            firstlite = 0;
        }
        r = rt_dot(lp, lp);             /* kept from the original */
        t = rt_dot(lp, refvec);
        t *= t / (rt_dot(lp, lp) * ref2);
        (void)r;
        if (t > rt_minglint) {          /* it's a highlight */
            for (k = 0; k < 3; ++k) brite[k] = 1.0;
            return 1;
        }
    }
    return 0;
}

/* bounce ray off mirror */
static void rt_mirror(double *brite, struct rt_patch *p, struct rt_world *w,
                      double *incident) {
    int k;
    double line[6], incvec[3], refvec[3], t;
    incvec[0] = incident[1];
    incvec[1] = incident[3];
    incvec[2] = incident[5];
    t = rt_dot(p->normal, incvec);
    if (t >= 0) {                       /* inside a sphere, it's dark */
        for (k = 0; k < 3; ++k) brite[k] = 0.0;
        return;
    }
    if (rt_depth >= RT_MAX_DEPTH) {     /* the 1987 code recursed without limit */
        for (k = 0; k < 3; ++k) brite[k] = 0.0;
        return;
    }
    rt_reflect(refvec, p->normal, incvec);
    line[0] = p->pos[0];
    line[2] = p->pos[1];
    line[4] = p->pos[2];
    line[1] = refvec[0];
    line[3] = refvec[1];
    line[5] = refvec[2];
    rt_raytrace(brite, line, w);        /* recursion saves the day */
    for (k = 0; k < 3; ++k) brite[k] = brite[k] * p->color[k];
}

/* how bright is the patch? */
static void rt_pixbrite(double *brite, struct rt_patch *p, struct rt_world *w,
                        struct rt_sphere *spc) {
    int k, l;
    double line[6], t, r, lp[3], *pp, *ll, cosi, diffuse;
    diffuse = (rt_dot(rt_zenith, p->normal) + rt_f1) * rt_f2;
    for (k = 0; k < 3; ++k) brite[k] = diffuse * w->illum[k] * p->color[k];
    for (l = 0; l < w->numlmp; ++l) {
        ll = w->lmp[l].pos; pp = p->pos;
        rt_vecsub(lp, ll, pp);
        cosi = rt_dot(lp, p->normal);
        if (cosi <= 0.0) continue;
        rt_genline(line, pp, ll);
        if (rt_hit_any(w, line, spc)) continue;
        r = sqrt(rt_dot(lp, lp));
        cosi = cosi / (r * r * r);
        for (k = 0; k < 3; ++k)
            brite[k] = brite[k] + cosi * p->color[k] * w->lmp[l].color[k];
    }
}

/* do the raytracing */
static void rt_raytrace(double *brite, double *line, struct rt_world *w) {
    double t, tmin, pos[3];
    int k;
    struct rt_patch ptch;
    struct rt_sphere *spnear;
    struct rt_lamp *lmpnear;

    tmin = RT_BIG;
    spnear = 0;                         /* can we see some spheres */
    rt_nearest(w, line, 0, &tmin, &spnear);

    lmpnear = 0;                        /* are we looking at a lamp */
    for (k = 0; k < w->numlmp; ++k) {
        if (rt_intsplin_lamp(&t, line, w->lmp + k)) {
            if (t < tmin) { tmin = t; lmpnear = w->lmp + k; }
        }
    }

    if (lmpnear) {                      /* we see a lamp */
        for (k = 0; k < 3; ++k)
            brite[k] = lmpnear->color[k] / (lmpnear->radius * lmpnear->radius);
        return;
    }
    if (rt_inthor(&t, line)) {          /* do we see the ground? */
        if (t < tmin) {
            rt_point(pos, t, line);
            k = rt_gingham(pos);        /* cheap vinyl */
            rt_veccopy(w->horizon[k].pos, pos);
            rt_pixbrite(brite, &w->horizon[k], w, 0);
            return;
        }
    }
    if (spnear) {                       /* we see a sphere */
        rt_point(ptch.pos, tmin, line);
        rt_setnorm(&ptch, spnear);
        rt_colorcpy(ptch.color, spnear->color);
        switch (spnear->type) {         /* treat the surface type */
        case RT_BRIGHT:                 /* is it a highlight? */
            if (rt_glint(brite, &ptch, w, spnear, line)) return;
            rt_pixbrite(brite, &ptch, w, spnear);
            return;
        case RT_DULL:
            rt_pixbrite(brite, &ptch, w, spnear);
            return;
        case RT_MIRROR:
            rt_depth++;
            if (rt_depth > rt_depth_max) rt_depth_max = rt_depth;
            rt_mirror(brite, &ptch, w, line);
            rt_depth--;
            return;
        }
        return;
    }
    rt_skybrite(brite, line, w);        /* nothing else, must be sky */
}

/* calculate ray for pixel i,j */
static void rt_pixline(double *line, struct rt_observer *o, int i, int j) {
    double x, y, tp[3];
    int k;
    y = (0.5 * o->ny - j) * o->py;
    x = (i - 0.5 * o->nx) * o->px;
    for (k = 0; k < 3; ++k)
        tp[k] = o->viewdir[k] * o->fl + y * o->vhat[k]
              + x * o->uhat[k] + o->obspos[k];
    rt_genline(line, o->obspos, tp);
}

#endif /* GRAHAM_RT1_C */
