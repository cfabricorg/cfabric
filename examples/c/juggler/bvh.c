/* ============================================================================
 * BVH.C — the only thing 1987 did not have: an acceleration structure.
 *
 * Graham's renderer tested every ray against every sphere. robot.dat has 79 of
 * them, and at 320x200 that is ~70 ms/frame on an M1 — a slideshow. A bounding
 * volume hierarchy over the same spheres makes it realtime without touching the
 * intersection routine, because a node is only skipped when no ray that survives
 * the slab test could possibly hit a sphere inside it.
 *
 * Correctness is not asserted here, it is tested: `JUGGLER_BRUTE` in the CLI and
 * the test suite compile the plain loops instead, and both modes must produce a
 * bit-identical framebuffer hash (tests/integration/test_juggler.py).
 *
 * The build is deterministic: median split on the widest axis of the centroid
 * bounds, ties broken by index, so the same scene always yields the same tree.
 * ========================================================================== */
#ifndef JUGGLER_BVH_C
#define JUGGLER_BVH_C

#define RT_BVH_MAX_SPHERES 512
#define RT_BVH_MAX_NODES   (2 * RT_BVH_MAX_SPHERES + 8)
#define RT_BVH_LEAF        4
#define RT_BVH_PAD         1.0e-6

struct rt_bvh_node {
    double bmin[3], bmax[3];
    int left;               /* left child, or -1 for a leaf */
    int right;
    int first;              /* leaf: start in rt_bvh_order */
    int count;              /* leaf: sphere count */
};

static struct rt_bvh_node rt_bvh_nodes[RT_BVH_MAX_NODES];
static int rt_bvh_order[RT_BVH_MAX_SPHERES];
static double rt_bvh_key[RT_BVH_MAX_SPHERES];
static int rt_bvh_nodes_used;
static int rt_bvh_valid;
static int rt_bvh_enabled = 1;

/* ---- deterministic index sort (quicksort, median pivot, no libc qsort) ---- */
static void rt_bvh_sort(int *a, int lo, int hi) {
    while (lo < hi) {
        double pivot = rt_bvh_key[a[(lo + hi) >> 1]];
        int i = lo, j = hi;
        while (i <= j) {
            while (rt_bvh_key[a[i]] < pivot) i++;
            while (rt_bvh_key[a[j]] > pivot) j--;
            if (i <= j) {
                int tmp = a[i]; a[i] = a[j]; a[j] = tmp;
                i++; j--;
            }
        }
        if (j - lo < hi - i) { rt_bvh_sort(a, lo, j); lo = i; }
        else                 { rt_bvh_sort(a, i, hi); hi = j; }
    }
}

static void rt_bvh_centroids(struct rt_sphere *sp, int n) {
    int i;
    for (i = 0; i < n; i++) {
        rt_bvh_order[i] = i;
        rt_bvh_key[i] = sp[i].pos[0];   /* overwritten per axis before sorting */
    }
}

static void rt_bvh_bounds(struct rt_sphere *sp, int first, int count,
                          double *bmin, double *bmax) {
    int i, k;
    for (k = 0; k < 3; k++) { bmin[k] = RT_BIG; bmax[k] = -RT_BIG; }
    for (i = first; i < first + count; i++) {
        struct rt_sphere *s = &sp[rt_bvh_order[i]];
        for (k = 0; k < 3; k++) {
            double lo = s->pos[k] - s->radius - RT_BVH_PAD;
            double hi = s->pos[k] + s->radius + RT_BVH_PAD;
            if (lo < bmin[k]) bmin[k] = lo;
            if (hi > bmax[k]) bmax[k] = hi;
        }
    }
}

static int rt_bvh_build_node(struct rt_sphere *sp, int first, int count) {
    int node = rt_bvh_nodes_used++;
    struct rt_bvh_node *n = &rt_bvh_nodes[node];
    int axis, mid, i;

    rt_bvh_bounds(sp, first, count, n->bmin, n->bmax);
    n->first = first;
    n->count = count;
    n->left = n->right = -1;

    if (count <= RT_BVH_LEAF) return node;

    /* widest centroid extent picks the split axis */
    {
        double cmin[3], cmax[3], best = -1.0;
        int k;
        for (k = 0; k < 3; k++) { cmin[k] = RT_BIG; cmax[k] = -RT_BIG; }
        for (i = first; i < first + count; i++) {
            struct rt_sphere *s = &sp[rt_bvh_order[i]];
            for (k = 0; k < 3; k++) {
                if (s->pos[k] < cmin[k]) cmin[k] = s->pos[k];
                if (s->pos[k] > cmax[k]) cmax[k] = s->pos[k];
            }
        }
        axis = 0;
        for (k = 0; k < 3; k++) {
            if (cmax[k] - cmin[k] > best) { best = cmax[k] - cmin[k]; axis = k; }
        }
    }

    for (i = first; i < first + count; i++)
        rt_bvh_key[rt_bvh_order[i]] = sp[rt_bvh_order[i]].pos[axis];
    rt_bvh_sort(rt_bvh_order, first, first + count - 1);

    mid = count >> 1;
    n = &rt_bvh_nodes[node];            /* re-read: build may have moved nothing, but be safe */
    n->left  = rt_bvh_build_node(sp, first, mid);
    n->right = rt_bvh_build_node(sp, first + mid, count - mid);
    return node;
}

/* Build over `n` spheres. Called once per frame when the balls move. */
static void rt_accel_build(struct rt_sphere *sp, int n) {
    if (n <= 0 || n > RT_BVH_MAX_SPHERES) { rt_bvh_valid = 0; return; }
    rt_bvh_nodes_used = 0;
    rt_bvh_centroids(sp, n);
    rt_bvh_build_node(sp, 0, n);
    rt_bvh_valid = 1;
}

/* Conservative ray/box test: returns 0 only if the ray certainly misses. */
static int rt_bvh_box_hit(double *bmin, double *bmax, double *line, double tmax) {
    double t0 = 0.0;
    int k;
    for (k = 0; k < 3; k++) {
        double o = line[2 * k];
        double d = line[2 * k + 1];
        if (d > -1.0e-12 && d < 1.0e-12) {
            if (o < bmin[k] || o > bmax[k]) return 0;
        } else {
            double inv = 1.0 / d;
            double ta = (bmin[k] - o) * inv;
            double tb = (bmax[k] - o) * inv;
            if (ta > tb) { double tmp = ta; ta = tb; tb = tmp; }
            if (ta > t0) t0 = ta;
            if (tb < tmax) tmax = tb;
            if (t0 > tmax) return 0;
        }
    }
    return 1;
}

static void rt_bvh_nearest(int node, double *line, struct rt_sphere *sp,
                           struct rt_sphere *skip, double *tmin,
                           struct rt_sphere **best) {
    struct rt_bvh_node *n = &rt_bvh_nodes[node];
    int i;

    if (!rt_bvh_box_hit(n->bmin, n->bmax, line, *tmin)) return;

    if (n->left < 0) {
        for (i = n->first; i < n->first + n->count; i++) {
            struct rt_sphere *s = &sp[rt_bvh_order[i]];
            double t;
            if (s == skip) continue;
            if (rt_intsplin(&t, line, s)) {
                /* `<` keeps the first sphere on a tie, exactly like the loop
                 * the 1987 code ran in ascending index order */
                if (t < *tmin || (t == *tmin && *best && s < *best)) {
                    *tmin = t;
                    *best = s;
                }
            }
        }
        return;
    }

    /* visit the nearer child first: it tightens *tmin for the other one */
    {
        struct rt_bvh_node *l = &rt_bvh_nodes[n->left];
        struct rt_bvh_node *r = &rt_bvh_nodes[n->right];
        double dl = 0.0, dr = 0.0;
        int k;
        for (k = 0; k < 3; k++) {
            double c;
            c = 0.5 * (l->bmin[k] + l->bmax[k]) - line[2 * k];
            dl += c * c;
            c = 0.5 * (r->bmin[k] + r->bmax[k]) - line[2 * k];
            dr += c * c;
        }
        if (dl <= dr) {
            rt_bvh_nearest(n->left, line, sp, skip, tmin, best);
            rt_bvh_nearest(n->right, line, sp, skip, tmin, best);
        } else {
            rt_bvh_nearest(n->right, line, sp, skip, tmin, best);
            rt_bvh_nearest(n->left, line, sp, skip, tmin, best);
        }
    }
}

static int rt_bvh_any(int node, double *line, struct rt_sphere *sp,
                      struct rt_sphere *skip) {
    struct rt_bvh_node *n = &rt_bvh_nodes[node];
    int i;
    if (!rt_bvh_box_hit(n->bmin, n->bmax, line, RT_BIG)) return 0;
    if (n->left < 0) {
        for (i = n->first; i < n->first + n->count; i++) {
            struct rt_sphere *s = &sp[rt_bvh_order[i]];
            double t;
            if (s == skip) continue;
            if (rt_intsplin(&t, line, s)) return 1;
        }
        return 0;
    }
    if (rt_bvh_any(n->left, line, sp, skip)) return 1;
    return rt_bvh_any(n->right, line, sp, skip);
}

/* Nearest sphere hit by `line`, improving *tmin. Same contract as the loop:
 * spheres are considered in ascending index order, first one wins a tie. */
static int rt_nearest(struct rt_world *w, double *line, struct rt_sphere *skip,
                      double *tmin, struct rt_sphere **spout) {
    int k;
    int found = 0;

    if (!rt_bvh_enabled || !rt_bvh_valid) {
        for (k = 0; k < w->numsp; ++k) {
            struct rt_sphere *s = w->sp + k;
            double t;
            if (s == skip) continue;
            if (rt_intsplin(&t, line, s)) {
                if (t < *tmin) { *tmin = t; *spout = s; found = 1; }
            }
        }
        return found;
    }
    {
        double before = *tmin;
        rt_bvh_nearest(0, line, w->sp, skip, tmin, spout);
        found = (*tmin < before);
    }
    return found;
}

/* Is any sphere (other than `skip`) hit by `line`? Used for shadow rays. */
static int rt_hit_any(struct rt_world *w, double *line, struct rt_sphere *skip) {
    int k;
    if (!rt_bvh_enabled || !rt_bvh_valid) {
        for (k = 0; k < w->numsp; ++k) {
            struct rt_sphere *s = w->sp + k;
            double t;
            if (s == skip) continue;
            if (rt_intsplin(&t, line, s)) return 1;
        }
        return 0;
    }
    return rt_bvh_any(0, line, w->sp, skip);
}

#endif /* JUGGLER_BVH_C */
