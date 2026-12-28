/* Milestone 2 (rv64): user-mode tasks with Sv39 per-task page tables,
 * ecall syscalls and fault isolation. Included after sched.c and ktest.c. */
#ifndef CF_MK_CORE_M2_USER_C
#define CF_MK_CORE_M2_USER_C

#ifdef CF_MK_HAS_USER

#include <stdint.h>

#define M2_POOL_SIZE 24576u
static uint8_t g_m2_pool[M2_POOL_SIZE];
static uintptr_t g_m2_pool_base;
static uintptr_t g_m2_pool_end;
static uintptr_t g_m2_alloc;
static uint32_t g_m2_writes;
static uint32_t g_m2_chars;
static uint32_t g_m2_exits;
static uintptr_t g_m2_sp_hello;
static uintptr_t g_m2_sp_fault;
static uintptr_t g_m2_sp_after;

static void m2_zero(uint8_t *p, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) p[i] = 0;
}

static void m2_pool_reset(void) {
    uintptr_t raw = (uintptr_t)&g_m2_pool[0];
    g_m2_pool_base = (raw + 4095u) & ~(uintptr_t)4095u;
    g_m2_pool_end = raw + M2_POOL_SIZE;
    g_m2_alloc = g_m2_pool_base;
    m2_zero(&g_m2_pool[0], M2_POOL_SIZE);
}

static uintptr_t m2_alloc_page(void) {
    uintptr_t p = g_m2_alloc;
    if (p + 4096u > g_m2_pool_end) hal_exit(1);
    g_m2_alloc = p + 4096u;
    return p;
}

#if defined(CF_MK_ARCH_RV64)
/* Sv39: 3-level, 4 KiB pages. */
static void m2_map(uintptr_t root, uintptr_t va, uintptr_t pa, uint64_t flags) {
    uint64_t *tbl = (uint64_t *)root;
    for (int level = 2; level >= 0; level--) {
        uint32_t shift = (uint32_t)(12 + level * 9);
        uint32_t idx = (uint32_t)((va >> shift) & 0x1FFu);
        if (level == 0) {
            tbl[idx] = (((uint64_t)(pa >> 12)) << 10) | flags | 1ULL;
        } else if (tbl[idx] & 1ULL) {
            tbl = (uint64_t *)((((tbl[idx] >> 10) & 0xFFFFFFFFFFULL)) << 12);
        } else {
            uint64_t *nt = (uint64_t *)m2_alloc_page();
            tbl[idx] = (((uint64_t)((uintptr_t)nt >> 12)) << 10) | 1ULL;
            tbl = nt;
        }
    }
}
static uintptr_t m2_build_user_table(uintptr_t fn, uintptr_t *out_sp) {
    m2_pool_reset();
    uintptr_t root = m2_alloc_page();
    uintptr_t stack = m2_alloc_page();
    uintptr_t code = fn & ~(uintptr_t)4095u;
    const uint64_t ucode = 1ULL | 2ULL | 8ULL | 16ULL | 64ULL | 128ULL;  /* V R X U A D */
    const uint64_t udata = 1ULL | 2ULL | 4ULL | 16ULL | 64ULL | 128ULL;  /* V R W U A D */
    m2_map(root, code, code, ucode);
    m2_map(root, code + 4096u, code + 4096u, ucode);
    m2_map(root, stack, stack, udata);
    *out_sp = stack + 4096u;
    return root;
}
static uintptr_t m2_satp(uintptr_t root) {
    return (8ULL << 60) | (root >> 12); /* Sv39, ASID 0 */
}
#else
/* Sv32: 2-level, 4 KiB pages. */
static void m2_map(uintptr_t root, uintptr_t va, uintptr_t pa, uint32_t flags) {
    uint32_t *l1 = (uint32_t *)root;
    uint32_t vpn1 = (uint32_t)((va >> 22) & 0x3FFu);
    uint32_t vpn0 = (uint32_t)((va >> 12) & 0x3FFu);
    uint32_t *l0;
    if (l1[vpn1] & 1u) {
        l0 = (uint32_t *)((l1[vpn1] >> 10) << 12);
    } else {
        l0 = (uint32_t *)m2_alloc_page();
        l1[vpn1] = ((((uint32_t)(uintptr_t)l0) >> 12) << 10) | 1u;
    }
    l0[vpn0] = ((((uint32_t)pa >> 12) & 0xFFFFFu) << 10) | flags | 1u;
}
static uintptr_t m2_build_user_table(uintptr_t fn, uintptr_t *out_sp) {
    m2_pool_reset();
    uintptr_t root = m2_alloc_page();
    uintptr_t stack = m2_alloc_page();
    uintptr_t code = fn & ~(uintptr_t)4095u;
    const uint32_t ucode = 1u | 2u | 8u | 16u | 64u | 128u;  /* V R X U A D */
    const uint32_t udata = 1u | 2u | 4u | 16u | 64u | 128u;  /* V R W U A D */
    m2_map(root, code, code, ucode);
    m2_map(root, code + 4096u, code + 4096u, ucode);
    m2_map(root, stack, stack, udata);
    *out_sp = stack + 4096u;
    return root;
}
static uintptr_t m2_satp(uintptr_t root) {
    return 0x80000000u | (root >> 12); /* Sv32, ASID 0 */
}
#endif

/* ---- user-mode code (runs in U-mode, identity mapped) ---- */

static void __attribute__((noinline)) m2_user_hello(void) {
    /* Long enough to take timer preemptions while executing in U-mode. */
    volatile uint32_t spin = 0;
    for (uint32_t i = 0; i < 1000000u; i++) spin += i;
    karch_syscall(1, (uintptr_t)'U'); /* sys_write */
    karch_syscall(2, 0);              /* sys_exit */
    for (;;) { }
}

static void __attribute__((noinline)) m2_user_fault(void) {
    karch_syscall(1, (uintptr_t)'F');
    volatile uint32_t *bad = (volatile uint32_t *)(uintptr_t)0x40000000u; /* unmapped */
    *bad = 0x1234u;
    karch_syscall(2, 0);
    for (;;) { }
}

static void __attribute__((noinline)) m2_user_after(void) {
    karch_syscall(1, (uintptr_t)'V');
    karch_syscall(2, 0);
    for (;;) { }
}

/* M-mode task entries: drop to U-mode with the task's table already in satp. */
static void m2_enter_hello(void) {
    karch_enter_user((uintptr_t)&m2_user_hello, g_m2_sp_hello);
}
static void m2_enter_fault(void) {
    karch_enter_user((uintptr_t)&m2_user_fault, g_m2_sp_fault);
}
static void m2_enter_after(void) {
    karch_enter_user((uintptr_t)&m2_user_after, g_m2_sp_after);
}

/* ecall handler called from mk_trap_handler with the saved U-mode frame. */
void mk_syscall_dispatch(cf_trap_frame *tf) {
    uintptr_t nr = tf->x[13];   /* a3 */
    uintptr_t arg = tf->x[10];  /* a0 */
    if (nr == 1u) {
        g_m2_chars = (g_m2_chars << 8) | (arg & 0xFFu);
        g_m2_writes++;
        tf->x[10] = 0;
        tf->mepc += 4u;
        return;
    }
    if (nr == 2u) {
        g_m2_exits++;
        sched_exit_current_from_trap(); /* never returns */
        return;
    }
    tf->x[10] = (uintptr_t)-1;
    tf->mepc += 4u;
}

static void m2_user_tests(void) {
    uintptr_t sp = 0;
    uintptr_t root;
    int id;

    /* 1. user task enters U-mode, makes ecall syscalls and exits cleanly */
    root = m2_build_user_table((uintptr_t)&m2_user_hello, &sp);
    g_m2_sp_hello = sp;
    g_m2_writes = g_m2_chars = g_m2_exits = 0;
    sched_init();
    sched_prepare_satp(m2_satp(root));
    id = sched_spawn(m2_enter_hello);
    while (!sched_task_done(id)) sched_yield();
    uint32_t ok = (g_m2_writes == 1u && (g_m2_chars & 0xFFu) == 'U' && g_m2_exits == 1u) ? 1u : 0u;
    ktest_u64("user_syscall", (uint64_t)ok, 1ULL);

    /* 2. user task touches an unmapped page: killed, kernel survives */
    root = m2_build_user_table((uintptr_t)&m2_user_fault, &sp);
    g_m2_sp_fault = sp;
    g_m2_writes = g_m2_chars = g_m2_exits = 0;
    g_user_faults = 0;
    sched_init();
    sched_prepare_satp(m2_satp(root));
    id = sched_spawn(m2_enter_fault);
    while (!sched_task_done(id)) sched_yield();
    uint32_t fk = (g_user_faults == 1u && g_m2_writes == 1u &&
                   (g_m2_chars & 0xFFu) == 'F' && g_m2_exits == 0u) ? 1u : 0u;
    ktest_u64("user_fault_killed", (uint64_t)fk, 1ULL);

    /* 3. a fresh user task with its own address space runs after the fault */
    root = m2_build_user_table((uintptr_t)&m2_user_after, &sp);
    g_m2_sp_after = sp;
    g_m2_writes = g_m2_chars = g_m2_exits = 0;
    sched_init();
    sched_prepare_satp(m2_satp(root));
    id = sched_spawn(m2_enter_after);
    while (!sched_task_done(id)) sched_yield();
    uint32_t ak = (g_m2_writes == 1u && (g_m2_chars & 0xFFu) == 'V' && g_m2_exits == 1u) ? 1u : 0u;
    ktest_u64("user_after_fault", (uint64_t)ak, 1ULL);
}

#endif /* CF_MK_HAS_USER */
#endif
