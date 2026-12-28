/* Milestone 0 compiler suite: pure-C semantics, no interrupts required.
 *
 * Inputs come from volatile globals so the optimizer cannot fold whole
 * tests into constants; expected values are precomputed for the seed
 * 0x12345678. All four M0 targets (rv64, rv32, arm32, x64) are little-endian.
 */
#ifndef CF_MK_CORE_SUITE_C
#define CF_MK_CORE_SUITE_C

#include <stdint.h>

static volatile uint32_t g_seed;

static uint32_t mix_add(uint32_t x, uint32_t y) { return x + y; }
static uint32_t mix_mul(uint32_t x, uint32_t y) { return x * y; }
static uint32_t mix_xor(uint32_t x, uint32_t y) { return x ^ y; }

static uint32_t fib(uint32_t n) {
    if (n < 2) return n;
    return fib(n - 1) + fib(n - 2);
}

static uint32_t gcd(uint32_t a, uint32_t b) {
    while (b != 0) {
        uint32_t t = a % b;
        a = b;
        b = t;
    }
    return a;
}

static uint32_t static_counter(void) {
    static uint32_t c;
    return ++c;
}

/* ---- integer arithmetic ------------------------------------------------ */

static void test_add_sub(void) {
    uint32_t a = g_seed;
    uint32_t b = 0x9E3779B9u;
    uint32_t got = (a + b) ^ (a - b);
    ktest_u64("add_sub32", (uint64_t)got, 0xC3970C8EULL);
}

static void test_divmod_u32(void) {
    uint32_t a = g_seed;
    uint32_t got = ((a / 7u) << 8) | (a % 7u);
    ktest_u64("divmod_u32", (uint64_t)got, 0x99C33505ULL);
}

static void test_divmod_i32(void) {
    int32_t x = -(int32_t)(g_seed & 0xFFFFFu) - 12345;
    int32_t y = 77;
    int32_t q = x / y;
    int32_t r = x % y;
    uint32_t got = ((uint32_t)q << 16) ^ (uint32_t)r;
    ktest_u64("divmod_i32", (uint64_t)got, 0x0F0BFFEBULL);
}

static void test_shifts(void) {
    uint32_t u = g_seed;
    int32_t s = (int32_t)u;
    uint32_t got = ((u >> 5) ^ (u << 3)) + (uint32_t)(s >> 4);
    int32_t n = -123456789;
    got ^= (uint32_t)(n >> 7);
    ktest_u64("shifts32", (uint64_t)got, 0x6DA71EBFULL);
}

static void test_bitops(void) {
    uint32_t a = g_seed;
    uint32_t got = ((~a) & 0xFFFF00FFu) | ((a << 13) ^ (a >> 19));
    ktest_u64("bitops32", (uint64_t)got, 0xEFCF02C7ULL);
}

/* ---- control flow ------------------------------------------------------ */

static void test_branches(void) {
    uint32_t x = g_seed;
    uint32_t y = 0;
    uint32_t cnt = 0;
    for (uint32_t i = 0; i < 32; i++) {
        if (x & 1u) {
            y += i + 1;
            cnt++;
        } else {
            y ^= i;
        }
        x >>= 1;
    }
    uint32_t tern = (y > 100) ? (y - cnt) : (y + cnt);
    uint32_t sc = 0;
    if (cnt > 1000 && ++sc) { }
    if (cnt == 0 || ++sc) { }
    uint32_t got = (tern << 8) | sc;
    ktest_u64("branches_ternary", (uint64_t)got, 0x9001ULL);
}

static void test_loops(void) {
    uint32_t sum = 0;
    for (uint32_t i = 1; i <= 500; i++) {
        if (i % 3u) continue;
        if (i % 7u == 0) continue;
        sum += i;
    }
    int32_t n = 100;
    uint32_t steps = 0;
    do {
        n -= 7;
        steps++;
    } while (n > 0);
    uint32_t k = 0;
    while (k < 10) {
        k++;
        if (k == 4) break;
    }
    ktest_u64("loops_sum", (uint64_t)sum, 35787ULL);
    ktest_u64("loops_steps", (uint64_t)steps, 15ULL);
    ktest_u64("loops_break", (uint64_t)k, 4ULL);
}

static void test_switch_dense(void) {
    uint32_t total = 0;
    for (uint32_t k = 0; k < 8; k++) {
        uint32_t sw = ((k * 5u + 3u) ^ (g_seed & 3u)) & 7u;
        switch (sw) {
        case 0: total += 11; break;
        case 1: total += 23; break;
        case 2: total += 37; break;
        case 3: total += 41; break;
        case 4: total += 53; break;
        case 5: total += 67; break;
        case 6: total += 79; break;
        default: total += 83; break;
        }
    }
    ktest_u64("switch_dense", (uint64_t)total, 394ULL);
}

static void test_switch_sparse(void) {
    uint32_t vals[5];
    vals[0] = 3;
    vals[1] = 17;
    vals[2] = 1000;
    vals[3] = 65535;
    vals[4] = g_seed & 0xFFFu;
    uint32_t total = 0;
    for (uint32_t i = 0; i < 5; i++) {
        switch (vals[i]) {
        case 3: total += 1; break;
        case 17: total += 2; break;
        case 1000: total += 3; break;
        case 65535: total += 4; break;
        default: total += 5; break;
        }
    }
    ktest_u64("switch_sparse", (uint64_t)total, 15ULL);
}

static void test_recursion(void) {
    uint64_t got = (uint64_t)fib(15) * (uint64_t)gcd(1071, 462);
    ktest_u64("recursion_fib_gcd", got, 12810ULL);
}

static void test_goto(void) {
    uint32_t sum = 0;
    uint32_t i = 1;
again:
    sum += i * i;
    i++;
    if (i != 21) goto again;
    ktest_u64("goto_loop", (uint64_t)sum, 2870ULL);
}

static void test_static_local(void) {
    uint32_t sum = 0;
    for (uint32_t i = 0; i < 5; i++) sum += static_counter();
    ktest_u64("static_local", (uint64_t)sum, 15ULL);
}

/* ---- aggregates and pointers ------------------------------------------- */

struct inner {
    uint16_t lo;
    uint16_t hi;
};

struct rec {
    uint8_t a;
    uint32_t b;
    int16_t c[3];
    uint32_t d;
};

static void test_struct_copy(void) {
    struct rec s;
    s.a = 7;
    s.b = 0x11223344u;
    s.c[0] = 300;
    s.c[1] = 900;
    s.c[2] = 12000;
    s.d = 0x55667788u;
    struct rec t = s;
    t.b ^= 0xFFFFu;
    t.c[1] += 100;
    uint32_t total = (uint32_t)t.a * 3u + t.b + (uint32_t)t.c[0] +
                     (uint32_t)t.c[1] + (uint32_t)t.c[2] + t.d;
    ktest_u64("struct_copy", (uint64_t)total, 0x6689784CULL);
}

static void test_union_overlay(void) {
    union {
        uint32_t u;
        struct inner p;
    } x;
    x.u = g_seed;
    uint32_t got = ((uint32_t)x.p.lo << 16) | (uint32_t)x.p.hi;
    ktest_u64("union_overlay_le", (uint64_t)got, 0x56781234ULL);
}

static void test_array_2d(void) {
    uint32_t m[4][4];
    uint32_t sum = 0;
    for (uint32_t i = 0; i < 4; i++) {
        for (uint32_t j = 0; j < 4; j++) {
            m[i][j] = i * 3u + j * 5u + i * j;
            sum += m[i][j] * (i + 1u);
        }
    }
    ktest_u64("array_2d", (uint64_t)sum, 660ULL);
}

static void test_fnptr(void) {
    uint32_t (*fns[3])(uint32_t, uint32_t);
    fns[0] = mix_add;
    fns[1] = mix_mul;
    fns[2] = mix_xor;
    uint32_t a = g_seed;
    uint32_t total = 0;
    for (uint32_t i = 0; i < 3; i++) total += fns[i](a, i + 1u);
    ktest_u64("function_pointer", (uint64_t)total, 0x48D159E4ULL);
}

static void test_ptr_walk(void) {
    uint32_t arr[6];
    uint32_t a = g_seed;
    for (uint32_t i = 0; i < 6; i++) arr[i] = a + i;
    uint32_t acc = 0;
    uint32_t *p = arr;
    while (p < arr + 6) {
        acc = acc * 31u + *p;
        p++;
    }
    ktest_u64("ptr_walk", (uint64_t)acc, 0x6C383903ULL);
}

static void test_string_literal(void) {
    const char *s = "microkernel";
    uint32_t len = 0;
    while (s[len]) len++;
    uint32_t sum = 0;
    for (uint32_t i = 0; i < len; i++) sum += (uint32_t)(unsigned char)s[i] * (i + 1u);
    ktest_u64("string_lit_len", (uint64_t)len, 11ULL);
    ktest_u64("string_lit_sum", (uint64_t)sum, 0x1BA4ULL);
}

/* ---- 64-bit and width conversions -------------------------------------- */

static void test_u64_ops(void) {
    uint64_t a64 = ((uint64_t)g_seed << 32) | 0x89ABCDEFULL;
    uint64_t m = 0x9E3779B97F4A7C15ULL;
    uint64_t got = (((a64 * m) >> 17) + (a64 / 1000003ULL)) ^ (a64 % 1000003ULL);
    ktest_u64("u64_mul_div_shift", got, 0x0BC5905DB50FULL);
}

static void test_i64_ops(void) {
    int64_t x = -(int64_t)(g_seed & 0xFFFFFFu) - 7000000000LL;
    int64_t y = 987654321LL;
    int64_t q = x / y;
    int64_t r = x % y;
    uint64_t got = ((uint64_t)q * 1000003ULL) ^ (uint64_t)r;
    ktest_u64("i64_div_mod", got, 0x05303074ULL);
}

static void test_width_conv(void) {
    uint32_t u = g_seed;
    int8_t b8 = (int8_t)u;
    uint8_t ub = (uint8_t)u;
    int16_t h16 = (int16_t)u;
    uint16_t uh = (uint16_t)u;
    uint32_t got = (uint32_t)(int32_t)b8 * 0x10001u + (uint32_t)(int32_t)h16 +
                   ((uint32_t)ub << 24) + ((uint32_t)uh << 8);
    ktest_u64("width_conversions", (uint64_t)got, 0x78CECEF0ULL);
}

/* ---- floating point ---------------------------------------------------- */

static void test_fp(void) {
    double d = 1.5 * 3.0 + 0.25;
    double e = d / 4.0 - 0.125;
    uint32_t a = (uint32_t)(e * 16.0);
    float f = 1.25f * 2.5f;
    uint32_t b = (uint32_t)(f * 8.0f);
    ktest_u64("fp_basic", (uint64_t)((a << 8) | b), 4377ULL);
}

#ifdef CF_MK_HAS_SCHED
/* ---- milestone 1: traps, timer IRQ, preemptive scheduler, IPC ---- */

static volatile uint32_t g_t_a;
static volatile uint32_t g_t_b;
static mk_endpoint g_ep;
static volatile uint32_t g_ipc_sum;
static volatile uint32_t g_ipc_sent;

static void preempt_task_a(void) {
    for (uint32_t i = 1; i <= 3000000u; i++) g_t_a = i;
}

static void preempt_task_b(void) {
    for (uint32_t i = 1; i <= 3000000u; i++) g_t_b = i;
}

static void ipc_sender(void) {
    for (uint32_t i = 1; i <= 20u; i++) {
        ep_send(&g_ep, (uintptr_t)i);
        g_ipc_sent++;
    }
}

static void ipc_receiver(void) {
    uint32_t sum = 0;
    for (uint32_t i = 0; i < 20u; i++) sum += (uint32_t)ep_recv(&g_ep);
    g_ipc_sum = sum;
}

static void m1_tests(void) {
    hal_traps_init();
    hal_timer_init();
    hal_irq_enable();

    uint32_t f0 = mk_fault_count();
    __builtin_trap();
    ktest_u64("trap_recover", (uint64_t)(mk_fault_count() - f0), 1ULL);

    uint32_t t0 = mk_tick_count();
    uint32_t guard = 0;
    while ((uint32_t)(mk_tick_count() - t0) < 3u && guard < 200000000u) guard++;
    ktest_u64("timer_irq", (uint64_t)((uint32_t)(mk_tick_count() - t0) >= 3u && guard < 200000000u), 1ULL);

    sched_init();
    g_t_a = 0;
    g_t_b = 0;
    int ida = sched_spawn(preempt_task_a);
    int idb = sched_spawn(preempt_task_b);
    while (!sched_task_done(ida) || !sched_task_done(idb)) sched_yield();
    uint32_t pre = (g_t_a == 3000000u && g_t_b == 3000000u && mk_preempt_count() > 0) ? 1u : 0u;
    ktest_u64("preempt_tasks", (uint64_t)pre, 1ULL);

    sched_init();
    ep_init(&g_ep);
    g_ipc_sum = 0;
    g_ipc_sent = 0;
    ida = sched_spawn(ipc_sender);
    idb = sched_spawn(ipc_receiver);
    while (!sched_task_done(ida) || !sched_task_done(idb)) sched_yield();
    ktest_u64("ipc_pingpong", (uint64_t)g_ipc_sum, 210ULL);
    ktest_u64("ipc_sends", (uint64_t)g_ipc_sent, 20ULL);
}
#endif

int suite_run(void) {
    g_seed = 0x12345678u;
    test_add_sub();
    test_divmod_u32();
    test_divmod_i32();
    test_shifts();
    test_bitops();
    test_branches();
    test_loops();
    test_switch_dense();
    test_switch_sparse();
    test_recursion();
    test_goto();
    test_static_local();
    test_struct_copy();
    test_union_overlay();
    test_array_2d();
    test_fnptr();
    test_ptr_walk();
    test_string_literal();
    test_u64_ops();
    test_i64_ops();
    test_width_conv();
    test_fp();
#ifdef CF_MK_HAS_SCHED
    m1_tests();
#endif
#ifdef CF_MK_HAS_USER
    m2_user_tests();
#endif
    return ktest_summary();
}

#endif
