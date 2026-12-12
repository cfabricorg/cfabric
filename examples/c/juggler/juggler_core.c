/* ============================================================================
 * JUGGLER_CORE.C — scene state, the juggling simulation, and the pixel pump.
 *
 * Shared by the headless CLI (juggler_cli.c, used by the tests and benchmarks)
 * and the tigr cart (juggler_cart.c, used by the Cocoa/SDL window). Keeping the
 * render loop in one place is what makes the two agree bit for bit.
 *
 * All three balls run one closed circuit, one after the other:
 *
 *   right hand -- low direct pass --> left hand -- high arc over the head --> ...
 *
 * The two legs are different curves (0.7 s low across the front, 1.7 s over the
 * head), and the balls are staggered by a third of the 2.4 s lap, which strings
 * them evenly around the loop: at any instant one ball is crossing low, one is
 * climbing from the left hand and one is near the top of the arc. Every ball is
 * at a different phase of the same lap, so no two can ever meet.
 *
 * A ball in a hand is not parked: the hand traces a small ellipse (lift + sweep)
 * on every beat and the ball follows it. Flight is integrated under gravity at
 * 240 Hz, and the release velocity is solved so the ball meets the receiving
 * hand at the scheduled arrival.
 *
 * Layout notes: the xyz tables are real 2-D arrays (`m[i][j]`, row pointers
 * for handoff — see tests/frontends/c/test_2d_arrays.py). Only jug_arm_rest stays flat,
 * because its natural shape [2][JUG_ARM_MAX][3] needs three dimensions.
 * ========================================================================== */
#ifndef JUGGLER_CORE_C
#define JUGGLER_CORE_C

#define JUG_W 320
#define JUG_H 200
#define JUG_MAX_SPHERES 512
#define JUG_MAX_LAMPS   8
#define JUG_PI          3.14159265358979323846

/* ---- simulation constants (scene units, seconds) ---- */
/* One closed circuit in two legs:
 *   A -> low direct pass (T_LOW,  across the front of the figure) -> B
 *   B -> high arc        (T_HIGH, over the head)                   -> A
 *
 * Under gravity the shape of a throw is fixed by its flight time (height
 * g*T^2/8), so the two legs of the loop are two different curves simply
 * because T_HIGH != T_LOW. The high leg rises 3.1 units above the hand and
 * clears the head (top z 6.6); the low leg rises only ~0.5 and crosses in
 * front of the chest and chin, both hands being ~1 unit in front of the body.
 *
 * A ball's lap is T_LOW + T_HIGH, and three balls staggered by a third of it
 * string the loop, so a hand acts every cycle/3. Because every ball is at a
 * different phase of the same lap, two balls can never meet. */
#define JUG_T_LOW    0.70    /* right -> left: the direct pass */
#define JUG_T_HIGH   1.70    /* left -> right: over the head */
#define JUG_CYCLE    (JUG_T_LOW + JUG_T_HIGH)
#define JUG_SLOT     (JUG_CYCLE / 3.0)   /* one hand acts per slot */
#define JUG_ARM_PER  JUG_SLOT
#define JUG_APEX     3.10    /* rise of the high leg; gravity follows */
#define JUG_G        (8.0 * JUG_APEX / (JUG_T_HIGH * JUG_T_HIGH))
#define JUG_SUBSTEPS 4       /* 240 Hz integration for a 60 Hz frame */
#define JUG_DT       (1.0 / (60.0 * JUG_SUBSTEPS))

#define JUG_ARM_MAX    64
#define JUG_ARM_LIFT   0.30   /* radians of swing about x: up/down */
#define JUG_ARM_SWEEP  0.12   /* radians about z: forward/back, 90 deg out of phase */
#define JUG_BODY_AMP   0.26   /* how far the body rises (knee travels half) */
#define JUG_BODY_PER   1.00
#define JUG_BALL_LIFT  0.18   /* ball height above the hand centre */

static struct rt_sphere   jug_spheres[JUG_MAX_SPHERES];
static struct rt_lamp     jug_lamps[JUG_MAX_LAMPS];
static struct rt_world    jug_world;
static struct rt_observer jug_obs;

static int    jug_balls;
static int    jug_ball_index[4];
static double jug_ball_home[4][3];          /* CFabric 2-D arrays */

/* Rest pose of every sphere, so the bob and the arm swing are recomputed from
 * scratch each frame instead of accumulating. */
static double jug_rest[JUG_MAX_SPHERES][3];
static int    jug_leg_first[4];
static int    jug_leg_count[4];
static int    jug_leg_n;
static double jug_leg_hip = 2.9;

static int    jug_arm_n;
static int    jug_arm_first[2];
static int    jug_arm_count[2];
static int    jug_arm_hand[2];          /* hand (0 = right, 1 = left) of each arm */
static int    jug_hand_arm[2];
static double jug_arm_shoulder[2][3];
static double jug_arm_rest[2 * JUG_ARM_MAX * 3];   /* flat: the natural shape
                               * [2][JUG_ARM_MAX][3] needs three dimensions */
static double jug_arm_sign[2];
static double jug_hand_rest[2][3];

/* ---- ball state ---- */
static double jug_bp[4][3];
static double jug_bv[4][3];
static int    jug_bhand[4];     /* hand the ball will next contact */
static double jug_bevt[4];      /* time of the ball's next event */
static double jug_t;

static int jug_ready = 0;
static int jug_stage = 1;
static double jug_stage_alt = 10.0;      /* added to robot.dat's altitude, degrees */
static double jug_stage_focal = 23.0;
static double jug_stage_z = -2.2;    /* camera height offset, scene units */
static int    jug_orbit = 1;         /* slowly circle the juggler */
static double jug_orbit_rate = 5.0;  /* degrees per second (~72 s per turn) */
static double jug_orbit_swing = 0.0; /* >0: swing +-this many degrees instead
                                      * of a full revolution */
static double jug_orbit_radius = 11.8;
static int    jug_orbit_ready = 0;

static void jug_sim_step(double dt);

/* Rotate about x (lift), then about z (sweep). The pivot is the shoulder. */
static void jug_rotate_arm(const double *pivot, const double *src,
                           double tx, double ty, double *out) {
    double c1 = cos(tx), s1 = sin(tx);
    double c2 = cos(ty), s2 = sin(ty);
    double x = src[0] - pivot[0];
    double y = src[1] - pivot[1];
    double z = src[2] - pivot[2];
    double y1 = y * c1 - z * s1;
    double z1 = y * s1 + z * c1;
    double x2 = x * c2 - y1 * s2;
    double y2 = x * s2 + y1 * c2;
    out[0] = pivot[0] + x2;
    out[1] = pivot[1] + y2;
    out[2] = pivot[2] + z1;
}

/* Hand angles at time t: the lift peaks on the throw beat, the sweep is a
 * quarter period behind, so the hand traces an ellipse and anything it holds
 * keeps moving instead of hanging still. */
static void jug_hand_angles(int h, double t, double *tx, double *ty) {
    /* hand 0 throws at t = 0, 1 slot, 2 slots...; hand 1 at T_LOW, +slot, ... */
    double u = (t - (h == 0 ? 0.0 : JUG_T_LOW)) / JUG_ARM_PER;
    u -= floor(u);
    *tx = jug_arm_sign[jug_hand_arm[h]] * JUG_ARM_LIFT * (0.5 + 0.5 * cos(2.0 * JUG_PI * u));
    *ty = JUG_ARM_SWEEP * sin(2.0 * JUG_PI * u);
}

static double jug_body_z(double t) {
    double u = t / JUG_BODY_PER;
    u -= floor(u);
    return JUG_BODY_AMP * 0.5 * (1.0 + cos(2.0 * JUG_PI * u));
}

/* Our contribution to a 1987 classic: the camera walks around the juggler. The
 * orbited camera looks at the chest, so the figure stays centred while the
 * checkerboard and the reflections sweep past. */
static void jug_update_camera(void) {
    double th, R = jug_orbit_radius;
    if (!jug_stage) return;
    if (!jug_orbit) return;
    /* Full revolution by default (unchanged math); a swing value oscillates
     * around the classic three-quarter view instead, so the pattern reads
     * clearly at all times. */
    double base = atan2(-4.0, -10.0);
    if (jug_orbit_swing > 0.0)
        th = base + (jug_orbit_swing *
                     sin((jug_orbit_rate * JUG_PI / 180.0) * jug_t)) * JUG_PI / 180.0;
    else
        th = base + (jug_orbit_rate * JUG_PI / 180.0) * jug_t;
    rt_camera_lookat(&jug_obs,
                     R * cos(th), R * sin(th), 4.0 - 0.7,
                     0.0, 0.0, 4.0);
    jug_orbit_ready = 1;
}

static void jug_hand_pos(int h, double t, double *out) {
    int a = jug_hand_arm[h];
    double tx, ty;
    jug_hand_angles(h, t, &tx, &ty);
    jug_rotate_arm(jug_arm_shoulder[a], jug_hand_rest[h], tx, ty, out);
    out[2] += JUG_BALL_LIFT + jug_body_z(t);
}

static void jug_arm_pose(int a, double tx, double ty) {
    int i;
    if (a < 0 || a >= jug_arm_n) return;
    for (i = 0; i < jug_arm_count[a]; i++) {
        int si = jug_arm_first[a] + i;
        jug_rotate_arm(jug_arm_shoulder[a],
                       &jug_arm_rest[(a * JUG_ARM_MAX + i) * 3],
                       tx, ty, jug_world.sp[si].pos);
    }
}

static int jug_init(const char *dat) {
    int i, k;
    if (!rt_scene_load(dat, &jug_world, &jug_obs, JUG_W, JUG_H,
                       jug_spheres, JUG_MAX_SPHERES,
                       jug_lamps, JUG_MAX_LAMPS))
        return 0;

    if (jug_stage) rt_camera_stage(&jug_obs, jug_stage_alt, jug_stage_focal, jug_stage_z);

    jug_balls = 0;
    for (i = 0; i < jug_world.numsp && jug_balls < 4; i++) {
        if (jug_world.sp[i].type == RT_MIRROR) {
            jug_ball_index[jug_balls] = i;
            for (k = 0; k < 3; k++) jug_ball_home[jug_balls][k] = jug_world.sp[i].pos[k];
            jug_balls++;
        }
    }

    for (i = 0; i < jug_world.numsp; i++) {
        int k;
        for (k = 0; k < 3; k++) jug_rest[i][k] = jug_world.sp[i].pos[k];
    }

    /* Legs: objects that start near the hips and reach the floor. */
    jug_leg_n = 0;
    jug_leg_hip = 0.0;
    for (i = 0; i < rt_scene_objects() && jug_leg_n < 4; i++) {
        int first = rt_scene_obj_first(i);
        int n = rt_scene_obj_count(i);
        struct rt_sphere *s0 = &jug_world.sp[first];
        struct rt_sphere *sl = &jug_world.sp[first + n - 1];
        if (n < 3) continue;
        if (s0->pos[2] > 1.5 && s0->pos[2] < 4.5 && sl->pos[2] < 0.6) {
            jug_leg_first[jug_leg_n] = first;
            jug_leg_count[jug_leg_n] = n;
            jug_leg_n++;
            if (s0->pos[2] > jug_leg_hip) jug_leg_hip = s0->pos[2];
        }
    }

    /* Arms: objects that start at shoulder height and end in a small hand. */
    jug_arm_n = 0;
    for (i = 0; i < rt_scene_objects() && jug_arm_n < 2; i++) {
        int first = rt_scene_obj_first(i);
        int n = rt_scene_obj_count(i);
        struct rt_sphere *s0, *sl;
        int b, k;
        if (n < 3 || n > JUG_ARM_MAX) continue;
        s0 = &jug_world.sp[first];
        sl = &jug_world.sp[first + n - 1];
        if (!(s0->pos[2] > 5.0 && sl->pos[2] > 3.5 && sl->radius < 0.15)) continue;
        b = jug_arm_n;
        jug_arm_first[b] = first;
        jug_arm_count[b] = n;
        jug_arm_hand[b] = (sl->pos[1] < 0.0) ? 0 : 1;   /* screen right is -y */
        jug_hand_arm[jug_arm_hand[b]] = b;
        for (k = 0; k < 3; k++) jug_arm_shoulder[b][k] = s0->pos[k];
        jug_arm_sign[b] = (sl->pos[1] > s0->pos[1]) ? 1.0 : -1.0;
        for (k = 0; k < n; k++) {
            int j;
            for (j = 0; j < 3; j++)
                jug_arm_rest[(b * JUG_ARM_MAX + k) * 3 + j] = jug_world.sp[first + k].pos[j];
        }
        jug_arm_n++;
    }
    if (jug_arm_n < 2) return 1;

    for (i = 0; i < jug_arm_n; i++) {
        int h = jug_arm_hand[i];
        int last = jug_arm_first[i] + jug_arm_count[i] - 1;
        int k;
        for (k = 0; k < 3; k++) jug_hand_rest[h][k] = jug_world.sp[last].pos[k];
        jug_arm_pose(i, 0.0, 0.0);
    }

    /* Ball b is thrown from the right hand at b*slot; from then on it alternates
     * legs and hands. The warm-up lets the pattern settle. */
    jug_t = 0.0;
    for (i = 0; i < jug_balls; i++) {
        jug_bhand[i] = 0;
        jug_bevt[i] = (double)i * JUG_SLOT;
        jug_hand_pos(0, jug_bevt[i], jug_bp[i]);      /* row decays to double* */
        jug_bv[i][0] = jug_bv[i][1] = jug_bv[i][2] = 0.0;
    }
    for (i = 0; i < (int)(3.0 / JUG_DT); i++) jug_sim_step(JUG_DT);
    jug_update_camera();

    jug_ready = 1;
    return 1;
}

static void jug_pose_reset(void) {
    int i, k;
    for (i = 0; i < jug_world.numsp; i++)
        for (k = 0; k < 3; k++) jug_world.sp[i].pos[k] = jug_rest[i][k];
    jug_t = 0.0;
    jug_orbit_ready = 0;
    jug_update_camera();
}

/* First slot strictly after t with index congruent to b mod 3. */
static void jug_sim_step(double dt) {
    int b, k;

    jug_t += dt;

    /* Every contact is a catch-and-throw: the ball arrives, the hand is where it
     * should be, and it leaves again on the other leg. */
    for (b = 0; b < jug_balls; b++) {
        double p0[3], pt[3], T;
        int from, to;
        if (jug_bevt[b] > jug_t) continue;

        from = jug_bhand[b];
        to = 1 - from;
        T = (from == 0) ? JUG_T_LOW : JUG_T_HIGH;

        jug_hand_pos(from, jug_t, p0);
        jug_hand_pos(to, jug_t + T, pt);
        for (k = 0; k < 3; k++) {
            jug_bp[b][k] = p0[k];
            jug_bv[b][k] = (pt[k] - p0[k]) / T;
        }
        jug_bv[b][2] += 0.5 * JUG_G * T;
        jug_bevt[b] = jug_t + T;
        jug_bhand[b] = to;
    }

    for (b = 0; b < jug_balls; b++) {
        jug_bv[b][2] -= JUG_G * dt;
        for (k = 0; k < 3; k++)
            jug_bp[b][k] += jug_bv[b][k] * dt;
    }
}

static void jug_animate(void) {
    double dz;
    int b, i, k;

    if (jug_balls <= 0 || jug_arm_n < 2) return;
    for (i = 0; i < JUG_SUBSTEPS; i++) jug_sim_step(JUG_DT);

    jug_update_camera();
    dz = jug_body_z(jug_t);

    /* Upper body: rest pose lifted by the bob. Legs stay put. */
    for (i = 0; i < jug_world.numsp; i++) {
        if (jug_world.sp[i].type == RT_MIRROR) continue;
        for (k = 0; k < 3; k++) jug_world.sp[i].pos[k] = jug_rest[i][k];
        jug_world.sp[i].pos[2] += dz;
    }
    /* Legs: the hip rides the bob and the foot stays planted, so the knee rises
     * and falls by half of it. A linear taper down the chain is exactly that. */
    for (b = 0; b < jug_leg_n; b++) {
        for (i = jug_leg_first[b]; i < jug_leg_first[b] + jug_leg_count[b]; i++) {
            double z = jug_rest[i][2];
            double tpar;
            if (jug_leg_hip > 1e-6) tpar = (jug_leg_hip - z) / jug_leg_hip;
            else tpar = 1.0;
            if (tpar < 0.0) tpar = 0.0;
            if (tpar > 1.0) tpar = 1.0;
            /* cubic taper: the knee rises almost with the hip, the foot stays */
            jug_world.sp[i].pos[2] = z + dz * (1.0 - tpar * tpar * tpar);
        }
    }

    for (b = 0; b < jug_arm_n; b++) {
        double tx, ty;
        jug_hand_angles(jug_arm_hand[b], jug_t, &tx, &ty);
        jug_arm_pose(b, tx, ty);
        for (i = jug_arm_first[b]; i < jug_arm_first[b] + jug_arm_count[b]; i++)
            jug_world.sp[i].pos[2] += dz;
    }

    for (b = 0; b < jug_balls; b++)
        for (k = 0; k < 3; k++)
            jug_world.sp[jug_ball_index[b]].pos[k] = jug_bp[b][k];
}

/* Linear brightness -> 8-bit. */
static int jug_tone(double v, int ham, int x, int y) {
    if (!(v == v)) v = 0.0;
    if (v < 0.0) v = 0.0;
    if (ham) {
        double d = ((y & 1) ? 0.75 : 0.25) + ((x & 1) ? 0.5 : 0.0);
        int q = (int)(v * 16.0 + 0.5 + (d - 0.75));
        if (q < 0) q = 0;
        if (q > 15) q = 15;
        return q * 17;
    }
    if (v > 1.0) v = 1.0;
    return (int)(v * 255.0 + 0.5);
}

static void jug_render(unsigned char *rgb, int ham) {
    double line[6], brite[3];
    int i, j, k;
    for (j = 0; j < JUG_H; j++) {
        for (i = 0; i < JUG_W; i++) {
            rt_pixline(line, &jug_obs, i, j);
            rt_raytrace(brite, line, &jug_world);
            for (k = 0; k < 3; k++)
                rgb[((j * JUG_W + i) * 3) + k] = (unsigned char)jug_tone(brite[k], ham, i, j);
        }
    }
}

static void jug_frame(unsigned f, int animate, int ham, unsigned char *rgb) {
    (void)f;                    /* the simulation owns the clock */
    if (animate) {
        jug_animate();
        rt_accel_build(jug_world.sp, jug_world.numsp);
    } else {
        jug_pose_reset();
        rt_accel_build(jug_world.sp, jug_world.numsp);
    }
    jug_render(rgb, ham);
}

static unsigned long long jug_hash(const unsigned char *rgb, int n) {
    unsigned long long h = 0xcbf29ce484222325ULL;
    int i;
    for (i = 0; i < n; i++) {
        h ^= (unsigned long long)rgb[i];
        h *= 0x100000001b3ULL;
    }
    return h;
}

#endif /* JUGGLER_CORE_C */
