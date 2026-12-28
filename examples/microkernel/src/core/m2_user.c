/* Milestone 2: user-mode tasks with per-task page tables, syscalls and
 * fault isolation. rv64 = Sv39, rv32 = Sv32, arm32 = short descriptors.
 * Included after sched.c and ktest.c. */
#ifndef CF_MK_CORE_M2_USER_C
#define CF_MK_CORE_M2_USER_C

#ifdef CF_MK_HAS_USER

#include <stdint.h>

#ifndef CF_MK_USER_LEVEL
#define CF_MK_USER_LEVEL 5
#endif
#ifndef MK_TICKS_PER_SEC
#define MK_TICKS_PER_SEC 100u
#endif

#if defined(CF_MK_ARCH_ARM32)
#define M2_POOL_SIZE 196608u
#elif defined(CF_MK_ARCH_X64)
#define M2_POOL_SIZE 131072u
#elif defined(CF_MK_ARCH_ARM64)
#define M2_POOL_SIZE 262144u
#else
#define M2_POOL_SIZE 98304u
#endif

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
static uintptr_t g_m2_sp_sender;
static uintptr_t g_m2_sp_receiver;
static uintptr_t g_m2_sp_badptr;
static uintptr_t g_m2_sp_caprecv;
static uintptr_t g_m2_sp_capsend;
static uintptr_t g_m2_sp_yielder;
static uintptr_t g_m2_sp_sleeper;
static uintptr_t g_m2_sp_heaprw;
static uintptr_t g_m2_sp_heaprecv;
static uintptr_t g_m2_sp_heapsend;
static uintptr_t g_m2_sp_heapa;
static uintptr_t g_m2_sp_heapb;
static uint32_t g_m2_want_heap;
static uintptr_t g_m2_last_heap;
static mk_endpoint g_m2_eps[4];

typedef struct {
    uintptr_t ep;
    uintptr_t val;
} m2_ipc_msg;

static void m2_zero(uint8_t *p, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) p[i] = 0;
}

static void m2_pool_reset(void) {
    uintptr_t raw = (uintptr_t)&g_m2_pool[0];
#if defined(CF_MK_ARCH_ARM32)
    g_m2_pool_base = (raw + 16383u) & ~(uintptr_t)16383u;
#else
    g_m2_pool_base = (raw + 4095u) & ~(uintptr_t)4095u;
#endif
    g_m2_pool_end = raw + M2_POOL_SIZE;
    g_m2_alloc = g_m2_pool_base;
    g_m2_want_heap = 0;
    g_m2_last_heap = 0;
    m2_zero(&g_m2_pool[0], M2_POOL_SIZE);
}

static uintptr_t m2_alloc_aligned(uint32_t align, uint32_t size) {
    uintptr_t p = (g_m2_alloc + align - 1u) & ~(uintptr_t)(align - 1u);
    if (p + size > g_m2_pool_end) hal_exit(1);
    g_m2_alloc = p + size;
    return p;
}

#if defined(CF_MK_ARCH_RV64)
/* Sv39: 3-level, 4 KiB pages. */
static uintptr_t m2_alloc_page(void) { return m2_alloc_aligned(4096u, 4096u); }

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
    uint32_t heap_pages = g_m2_want_heap;
    g_m2_want_heap = 0;
    uintptr_t root = m2_alloc_page();
    uintptr_t stack = m2_alloc_page();
    uintptr_t heap = 0;
    if (heap_pages) heap = m2_alloc_aligned(4096u, 4096u * heap_pages);
    uintptr_t code = fn & ~(uintptr_t)4095u;
    const uint64_t ucode = 1ULL | 2ULL | 8ULL | 16ULL | 64ULL | 128ULL;  /* V R X U A D */
    const uint64_t udata = 1ULL | 2ULL | 4ULL | 16ULL | 64ULL | 128ULL;  /* V R W U A D */
    m2_map(root, code, code, ucode);
    m2_map(root, code + 4096u, code + 4096u, ucode);
    m2_map(root, stack, stack, udata);
    for (uint32_t i = 0; i < heap_pages; i++) {
        uintptr_t p = heap + (uintptr_t)i * 4096u;
        m2_map(root, p, p, udata);
    }
    g_m2_last_heap = heap;
    *out_sp = stack + 4096u;
    return root;
}
static uintptr_t m2_satp(uintptr_t root) {
    return (8ULL << 60) | (root >> 12); /* Sv39, ASID 0 */
}
static void m2_mmu_init(void) { }

static int m2_user_ok(uintptr_t addr, uint32_t len, int write) {
    if (len == 0) return 1;
    if (addr + len < addr) return 0;
    uintptr_t root = (uintptr_t)((g_current->satp & ((1ULL << 44) - 1ULL)) << 12);
    uintptr_t end = addr + len;
    while (addr < end) {
        uint64_t *t = (uint64_t *)root;
        for (int level = 2; level >= 0; level--) {
            uint32_t idx = (uint32_t)((addr >> (uint32_t)(12 + level * 9)) & 0x1FFu);
            uint64_t e = t[idx];
            if (!(e & 1ULL)) return 0;
            if (level == 0) {
                if (!(e & 16ULL)) return 0;   /* U */
                if (!(e & 2ULL)) return 0;    /* R */
                if (write && !(e & 4ULL)) return 0; /* W */
            } else {
                t = (uint64_t *)(((e >> 10) & 0xFFFFFFFFFFULL) << 12);
            }
        }
        addr = (addr & ~(uintptr_t)4095u) + 4096u;
    }
    return 1;
}

#elif defined(CF_MK_ARCH_RV32)
/* Sv32: 2-level, 4 KiB pages. */
static uintptr_t m2_alloc_page(void) { return m2_alloc_aligned(4096u, 4096u); }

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
    uint32_t heap_pages = g_m2_want_heap;
    g_m2_want_heap = 0;
    uintptr_t root = m2_alloc_page();
    uintptr_t stack = m2_alloc_page();
    uintptr_t heap = 0;
    if (heap_pages) heap = m2_alloc_aligned(4096u, 4096u * heap_pages);
    uintptr_t code = fn & ~(uintptr_t)4095u;
    const uint32_t ucode = 1u | 2u | 8u | 16u | 64u | 128u;  /* V R X U A D */
    const uint32_t udata = 1u | 2u | 4u | 16u | 64u | 128u;  /* V R W U A D */
    m2_map(root, code, code, ucode);
    m2_map(root, code + 4096u, code + 4096u, ucode);
    m2_map(root, stack, stack, udata);
    for (uint32_t i = 0; i < heap_pages; i++) {
        uintptr_t p = heap + (uintptr_t)i * 4096u;
        m2_map(root, p, p, udata);
    }
    g_m2_last_heap = heap;
    *out_sp = stack + 4096u;
    return root;
}
static uintptr_t m2_satp(uintptr_t root) {
    return 0x80000000u | (root >> 12); /* Sv32, ASID 0 */
}
static void m2_mmu_init(void) { }

static int m2_user_ok(uintptr_t addr, uint32_t len, int write) {
    if (len == 0) return 1;
    if (addr + len < addr) return 0;
    uintptr_t root = (uintptr_t)((g_current->satp & 0x3FFFFFu) << 12);
    uintptr_t end = addr + len;
    while (addr < end) {
        uint32_t *l1 = (uint32_t *)root;
        uint32_t e1 = l1[(addr >> 22) & 0x3FFu];
        if (!(e1 & 1u)) return 0;
        uint32_t *l0 = (uint32_t *)((e1 >> 10) << 12);
        uint32_t e0 = l0[(addr >> 12) & 0x3FFu];
        if (!(e0 & 1u) || !(e0 & 16u)) return 0; /* V, U */
        if (!(e0 & 2u)) return 0;                /* R */
        if (write && !(e0 & 4u)) return 0;       /* W */
        addr = (addr & ~(uintptr_t)4095u) + 4096u;
    }
    return 1;
}

#elif defined(CF_MK_ARCH_X64)
/* x86-64 4-level page tables: identity map 0..8 MiB with 4 KiB pages in
 * the first 2 MiB and 4-6 MiB regions so user code/stack pages can be
 * marked U=1 while the rest stays supervisor-only. */
uintptr_t g_kernel_ttbr;
static uint8_t g_m2_ktable[28672];

static void m2_x64_fill(uint64_t *pml4, uint64_t *pdpt, uint64_t *pd,
                        uint64_t *pt0, uint64_t *pt2,
                        uintptr_t fn, uintptr_t usp,
                        uintptr_t heap, uint32_t heap_pages) {
    m2_zero((uint8_t *)pml4, 4096u);
    m2_zero((uint8_t *)pdpt, 4096u);
    m2_zero((uint8_t *)pd, 4096u);
    m2_zero((uint8_t *)pt0, 4096u);
    m2_zero((uint8_t *)pt2, 4096u);
    pml4[0] = ((uint64_t)(uintptr_t)pdpt) | 0x7ULL; /* P RW US */
    pdpt[0] = ((uint64_t)(uintptr_t)pd) | 0x7ULL;
    pd[0] = ((uint64_t)(uintptr_t)pt0) | 0x7ULL;
    pd[1] = 0x200000ULL | 0x83ULL; /* 2-4 MiB huge, supervisor */
    pd[2] = ((uint64_t)(uintptr_t)pt2) | 0x7ULL;
    pd[3] = 0x600000ULL | 0x83ULL; /* 6-8 MiB huge (boot stack) */
    for (uint32_t i = 0; i < 512u; i++) {
        pt0[i] = (uint64_t)(i * 4096u) | 0x3ULL;             /* P RW */
        pt2[i] = (uint64_t)(0x400000u + i * 4096u) | 0x3ULL; /* P RW */
    }
    if (fn) {
        uintptr_t code = fn & ~(uintptr_t)4095u;
        uint32_t ci = (uint32_t)((code >> 12) & 511u);
        pt0[ci] = ((uint64_t)code & ~0xFFFULL) | 0x7ULL; /* user RX */
        if (ci + 1u < 512u)
            pt0[ci + 1u] = ((uint64_t)(code + 4096u) & ~0xFFFULL) | 0x7ULL;
        uintptr_t spage = usp - 4096u;
        uint32_t si = (uint32_t)((spage - 0x400000u) >> 12);
        pt2[si] = ((uint64_t)spage & ~0xFFFULL) | 0x7ULL; /* user RW */
    }
    for (uint32_t i = 0; i < heap_pages; i++) {
        uintptr_t hp = heap + (uintptr_t)i * 4096u;
        if (hp < 0x200000u)
            pt0[hp >> 12] = ((uint64_t)hp & ~0xFFFULL) | 0x7ULL;
        else if (hp >= 0x400000u && hp < 0x600000u)
            pt2[(hp - 0x400000u) >> 12] = ((uint64_t)hp & ~0xFFFULL) | 0x7ULL;
    }
}

static uintptr_t m2_build_user_table(uintptr_t fn, uintptr_t *out_sp) {
    uint32_t heap_pages = g_m2_want_heap;
    g_m2_want_heap = 0;
    uintptr_t pml4 = m2_alloc_aligned(4096u, 4096u);
    uintptr_t pdpt = m2_alloc_aligned(4096u, 4096u);
    uintptr_t pd   = m2_alloc_aligned(4096u, 4096u);
    uintptr_t pt0  = m2_alloc_aligned(4096u, 4096u);
    uintptr_t pt2  = m2_alloc_aligned(4096u, 4096u);
    uintptr_t stack = m2_alloc_aligned(4096u, 4096u);
    uintptr_t heap = 0;
    if (heap_pages) heap = m2_alloc_aligned(4096u, 4096u * heap_pages);
    g_m2_last_heap = heap;
    *out_sp = stack + 4096u;
    m2_x64_fill((uint64_t *)pml4, (uint64_t *)pdpt, (uint64_t *)pd, (uint64_t *)pt0,
                (uint64_t *)pt2, fn, stack + 4096u, heap, heap_pages);
    return pml4;
}
static uintptr_t m2_satp(uintptr_t root) { return root; } /* CR3 */

static void m2_mmu_init(void) {
    uintptr_t raw = (uintptr_t)&g_m2_ktable[0];
    uintptr_t pml4 = (raw + 4095u) & ~(uintptr_t)4095u;
    uintptr_t pdpt = pml4 + 4096u;
    uintptr_t pd   = pml4 + 8192u;
    uintptr_t pt0  = pml4 + 12288u;
    uintptr_t pt2  = pml4 + 16384u;
    m2_x64_fill((uint64_t *)pml4, (uint64_t *)pdpt, (uint64_t *)pd, (uint64_t *)pt0,
                (uint64_t *)pt2, 0, 0, 0, 0);
    g_kernel_ttbr = pml4;
    hal_mmu_init(pml4);
}

static int m2_user_ok(uintptr_t addr, uint32_t len, int write) {
    if (len == 0) return 1;
    if (addr + len < addr) return 0;
    uint64_t *pml4 = (uint64_t *)g_current->satp;
    uintptr_t end = addr + len;
    const uint64_t mask = 0x000FFFFFFFFFF000ULL;
    while (addr < end) {
        uint64_t e = pml4[(addr >> 39) & 511u];
        if (!(e & 1ULL) || !(e & 4ULL)) return 0;
        if (write && !(e & 2ULL)) return 0;
        uint64_t *pdpt = (uint64_t *)(e & mask);
        e = pdpt[(addr >> 30) & 511u];
        if (!(e & 1ULL) || !(e & 4ULL)) return 0;
        if (write && !(e & 2ULL)) return 0;
        if (!(e & 0x80ULL)) { /* not a 1 GiB page */
            uint64_t *pd = (uint64_t *)(e & mask);
            e = pd[(addr >> 21) & 511u];
            if (!(e & 1ULL) || !(e & 4ULL)) return 0;
            if (write && !(e & 2ULL)) return 0;
            if (!(e & 0x80ULL)) { /* not a 2 MiB page */
                uint64_t *pt = (uint64_t *)(e & mask);
                e = pt[(addr >> 12) & 511u];
                if (!(e & 1ULL) || !(e & 4ULL)) return 0;
                if (write && !(e & 2ULL)) return 0;
            }
        }
        addr = (addr & ~(uintptr_t)4095u) + 4096u;
    }
    return 1;
}
#elif defined(CF_MK_ARCH_ARM64)
/* AArch64 4 KiB granule, 39-bit VA, 3-level identity-mapped page tables. */
uintptr_t g_kernel_ttbr;
static uint8_t g_m2_ktable[24576];

#define A64_ATTR_NORMAL (1ULL << 2)   /* AttrIndx 1 (normal WB) */
#define A64_SH_INNER    (3ULL << 8)
#define A64_AF          (1ULL << 10)
#define A64_AP_USER     (1ULL << 6)   /* AP[1]=1: EL0 access, AP[2]=0: RW */
#define A64_AP_RO       (1ULL << 7)   /* AP[2]=1: read-only */
#define A64_NG          (1ULL << 11)
#define A64_PXN         (1ULL << 53)  /* privileged execute-never */
#define A64_UXN         (1ULL << 54)  /* unprivileged execute-never */
#define A64_TABLE_DESC(pa) ((((uint64_t)(uintptr_t)(pa)) & 0x0000FFFFFFFFF000ULL) | 3ULL)
#define A64_BLOCK_DESC(pa, fl) ((((uint64_t)(uintptr_t)(pa)) & 0x0000FFFFFFE00000ULL) | (fl) | 1ULL)
#define A64_PAGE_DESC(pa, fl) ((((uint64_t)(uintptr_t)(pa)) & 0x0000FFFFFFFFF000ULL) | (fl) | 3ULL)

static void m2_arm64_fill(uint64_t *l1, uint64_t *l2lo, uint64_t *l2hi,
                          uint64_t *l3code, uint64_t *l3glob,
                          uintptr_t fn, uintptr_t usp,
                          uintptr_t heap, uint32_t heap_pages) {
    m2_zero((uint8_t *)l1, 4096u);
    m2_zero((uint8_t *)l2lo, 4096u);
    m2_zero((uint8_t *)l2hi, 4096u);
    m2_zero((uint8_t *)l3code, 4096u);
    m2_zero((uint8_t *)l3glob, 4096u);
    l1[0] = A64_TABLE_DESC(l2lo);
    l1[1] = A64_TABLE_DESC(l2hi);
    const uint64_t dev = A64_AF | A64_PXN | A64_UXN;
    l2lo[64] = A64_BLOCK_DESC(0x08000000u, dev); /* GICv2 */
    l2lo[72] = A64_BLOCK_DESC(0x09000000u, dev); /* PL011 */
    l2hi[0] = A64_TABLE_DESC(l3code);            /* 0x40000000-0x40200000 */
    const uint64_t norm = A64_ATTR_NORMAL | A64_SH_INNER | A64_AF;
    l2hi[7] = A64_BLOCK_DESC(0x40E00000u, norm | A64_PXN | A64_UXN); /* string meta 0x40F00000 */
    l2hi[8] = A64_TABLE_DESC(l3glob);            /* 0x41000000-0x41200000 */
    for (uint32_t k = 9u; k <= 12u; k++)
        l2hi[k] = A64_BLOCK_DESC(0x40000000u + (uintptr_t)k * 0x200000u,
                                 norm | A64_PXN | A64_UXN);
    for (uint32_t i = 0; i < 512u; i++) {
        uintptr_t pa_code = 0x40000000u + (uintptr_t)i * 4096u;
        l3code[i] = A64_PAGE_DESC(pa_code, norm | A64_UXN);
        uintptr_t pa_glob = 0x41000000u + (uintptr_t)i * 4096u;
        /* Globals include the vector table, so keep this range EL1-executable. */
        l3glob[i] = A64_PAGE_DESC(pa_glob, norm);
    }
    if (fn) {
        uintptr_t code = fn & ~(uintptr_t)4095u;
        /* User code pages are executed at EL0 (UXN clear) but stay EL1-only
         * for data so the entry wrapper sharing the page can run. */
        uint64_t ucode = norm | A64_NG;
        uint32_t ci = (uint32_t)((code - 0x40000000u) >> 12);
        l3code[ci] = A64_PAGE_DESC(code, ucode);
        l3code[ci + 1u] = A64_PAGE_DESC(code + 4096u, ucode);
    }
    if (usp) {
        uintptr_t spage = usp - 4096u;
        uint64_t udata = norm | A64_AP_USER | A64_NG | A64_PXN | A64_UXN;
        uint32_t si = (uint32_t)((spage - 0x41000000u) >> 12);
        if (si < 512u) l3glob[si] = A64_PAGE_DESC(spage, udata);
    }
    for (uint32_t i = 0; i < heap_pages; i++) {
        uintptr_t hp = heap + (uintptr_t)i * 4096u;
        uint64_t udata = norm | A64_AP_USER | A64_NG | A64_PXN | A64_UXN;
        uint32_t hi = (uint32_t)((hp - 0x41000000u) >> 12);
        if (hi < 512u) l3glob[hi] = A64_PAGE_DESC(hp, udata);
    }
}

static uintptr_t m2_build_user_table(uintptr_t fn, uintptr_t *out_sp) {
    uint32_t heap_pages = g_m2_want_heap;
    g_m2_want_heap = 0;
    uint64_t *l1 = (uint64_t *)m2_alloc_aligned(4096u, 4096u);
    uint64_t *l2lo = (uint64_t *)m2_alloc_aligned(4096u, 4096u);
    uint64_t *l2hi = (uint64_t *)m2_alloc_aligned(4096u, 4096u);
    uint64_t *l3code = (uint64_t *)m2_alloc_aligned(4096u, 4096u);
    uint64_t *l3glob = (uint64_t *)m2_alloc_aligned(4096u, 4096u);
    uintptr_t stack = m2_alloc_aligned(4096u, 4096u);
    uintptr_t heap = 0;
    if (heap_pages) heap = m2_alloc_aligned(4096u, 4096u * heap_pages);
    g_m2_last_heap = heap;
    *out_sp = stack + 4096u;
    m2_arm64_fill(l1, l2lo, l2hi, l3code, l3glob,
                  fn, stack + 4096u, heap, heap_pages);
    return (uintptr_t)l1;
}
static uintptr_t m2_satp(uintptr_t root) { return root; } /* TTBR0 */

static void m2_mmu_init(void) {
    uintptr_t raw = (uintptr_t)&g_m2_ktable[0];
    uintptr_t base = (raw + 4095u) & ~(uintptr_t)4095u;
    uint64_t *l1 = (uint64_t *)base;
    uint64_t *l2lo = (uint64_t *)(base + 4096u);
    uint64_t *l2hi = (uint64_t *)(base + 8192u);
    uint64_t *l3code = (uint64_t *)(base + 12288u);
    uint64_t *l3glob = (uint64_t *)(base + 16384u);
    m2_arm64_fill(l1, l2lo, l2hi, l3code, l3glob, 0, 0, 0, 0);
    g_kernel_ttbr = base;
    hal_mmu_init(base);
}

static int m2_user_ok(uintptr_t addr, uint32_t len, int write) {
    if (len == 0) return 1;
    if (addr + len < addr) return 0;
    uintptr_t root = g_current->satp;
    uintptr_t end = addr + len;
    while (addr < end) {
        uint64_t *l1 = (uint64_t *)root;
        uint64_t e1 = l1[(addr >> 30) & 0x1FFu];
        if ((e1 & 3ULL) != 3ULL) return 0;
        uint64_t *l2 = (uint64_t *)(uintptr_t)(e1 & 0x0000FFFFFFFFF000ULL);
        uint64_t e2 = l2[(addr >> 21) & 0x1FFu];
        if ((e2 & 3ULL) == 1ULL) {
            if (!(e2 & A64_AP_USER)) return 0;
            if (write && (e2 & A64_AP_RO)) return 0;
        } else if ((e2 & 3ULL) == 3ULL) {
            uint64_t *l3 = (uint64_t *)(uintptr_t)(e2 & 0x0000FFFFFFFFF000ULL);
            uint64_t e3 = l3[(addr >> 12) & 0x1FFu];
            if ((e3 & 3ULL) != 3ULL) return 0;
            if (!(e3 & A64_AP_USER)) return 0;
            if (write && (e3 & A64_AP_RO)) return 0;
        } else {
            return 0;
        }
        addr = (addr & ~(uintptr_t)4095u) + 4096u;
    }
    return 1;
}
#else
/* ARM32 short-descriptor tables: 16 KiB L1, 1 KiB L2, 4 KiB pages.
 * Kernel memory is identity-mapped supervisor-only; user tasks add their
 * code page(s) and stack page with AP=11 (user RW). */
uintptr_t g_kernel_ttbr;
static uint8_t g_m2_ktable[34816];

static void m2_arm32_fill(uint32_t *l1, uint32_t *l2, uintptr_t fn, uintptr_t usp,
                          uintptr_t heap, uint32_t heap_pages) {
    m2_zero((uint8_t *)l1, 16384u);
    m2_zero((uint8_t *)l2, 1024u);
    l1[0x400] = ((uint32_t)(uintptr_t)l2 & 0xFFFFFC00u) | 1u; /* coarse table */
    for (uint32_t i = 0; i < 256u; i++) {
        uintptr_t pa = 0x40000000u + i * 4096u;
        l2[i] = ((uint32_t)pa & 0xFFFFF000u) | 0x1Eu; /* small page, AP=01 sup, C/B */
    }
    /* Sections: GIC, UART, main kernel stack. */
    l1[0x080] = 0x08000000u | 0x406u; /* GIC device */
    l1[0x090] = 0x09000000u | 0x406u; /* PL011 UART */
    l1[0x480] = 0x48000000u | 0x40Eu; /* boot stack section */
    l1[0x47F] = 0x47F00000u | 0x40Eu; /* boot stack grows down from 0x48000000 */
    if (fn) {
        uintptr_t code = fn & ~(uintptr_t)4095u;
        uint32_t ci = (uint32_t)((code - 0x40000000u) >> 12);
        l2[ci] = ((uint32_t)code & 0xFFFFF000u) | 0x3Eu; /* user RX */
        l2[ci + 1u] = ((uint32_t)(code + 4096u) & 0xFFFFF000u) | 0x3Eu;
        uintptr_t spage = usp - 4096u;
        uint32_t si = (uint32_t)((spage - 0x40000000u) >> 12);
        l2[si] = ((uint32_t)spage & 0xFFFFF000u) | 0x3Fu; /* user RW, XN */
    }
    for (uint32_t i = 0; i < heap_pages; i++) {
        uintptr_t hp = heap + (uintptr_t)i * 4096u;
        uint32_t hi = (uint32_t)((hp - 0x40000000u) >> 12);
        l2[hi] = ((uint32_t)hp & 0xFFFFF000u) | 0x3Fu; /* user RW, XN */
    }
}

static uintptr_t m2_build_user_table(uintptr_t fn, uintptr_t *out_sp) {
    uint32_t heap_pages = g_m2_want_heap;
    g_m2_want_heap = 0;
    uintptr_t root = m2_alloc_aligned(16384u, 16384u);
    uint32_t *l2 = (uint32_t *)m2_alloc_aligned(1024u, 1024u);
    uintptr_t stack = m2_alloc_aligned(4096u, 4096u);
    uintptr_t heap = 0;
    if (heap_pages) heap = m2_alloc_aligned(4096u, 4096u * heap_pages);
    g_m2_last_heap = heap;
    *out_sp = stack + 4096u;
    m2_arm32_fill((uint32_t *)root, l2, fn, stack + 4096u, heap, heap_pages);
    return root;
}
static uintptr_t m2_satp(uintptr_t root) { return root; } /* TTBR0 */

static void m2_mmu_init(void) {
    uintptr_t raw = (uintptr_t)&g_m2_ktable[0];
    uintptr_t root = (raw + 16383u) & ~(uintptr_t)16383u;
    uint32_t *l2 = (uint32_t *)(root + 16384u);
    m2_arm32_fill((uint32_t *)root, l2, 0, 0, 0, 0);
    g_kernel_ttbr = root;
    hal_mmu_init(root);
}

static int m2_user_ok(uintptr_t addr, uint32_t len, int write) {
    if (len == 0) return 1;
    if (addr + len < addr) return 0;
    uint32_t *l1 = (uint32_t *)g_current->satp;
    uintptr_t end = addr + len;
    while (addr < end) {
        uint32_t e1 = l1[(addr >> 20) & 0xFFFu];
        uint32_t type = e1 & 3u;
        if (type == 1u) {
            uint32_t *l2 = (uint32_t *)(e1 & 0xFFFFFC00u);
            uint32_t d = l2[(addr >> 12) & 0xFFu];
            if (!(d & 2u)) return 0;              /* small page */
            uint32_t ap = (d >> 4) & 3u;
            if (ap != 3u) return 0;               /* user RW only */
            if (write && !(ap & 1u)) return 0;
        } else if (type == 2u) {
            uint32_t ap = (e1 >> 10) & 3u;
            if (ap != 3u) return 0;
            if (write && !(ap & 1u)) return 0;
        } else {
            return 0;
        }
        addr = (addr & ~(uintptr_t)4095u) + 4096u;
    }
    return 1;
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
#if defined(CF_MK_ARCH_X64)
    __builtin_trap(); /* UD2 from ring 3 (no error code) */
#else
    volatile uint32_t *bad = (volatile uint32_t *)(uintptr_t)0x40000000u; /* unmapped/denied */
    *bad = 0x1234u;
#endif
    karch_syscall(2, 0);
    for (;;) { }
}

static void __attribute__((noinline)) m2_user_after(void) {
    karch_syscall(1, (uintptr_t)'V');
    karch_syscall(2, 0);
    for (;;) { }
}

/* Kernel-mode task entries: drop to user mode with the task's table active. */
static void m2_enter_hello(void) {
    karch_enter_user((uintptr_t)&m2_user_hello, g_m2_sp_hello);
}
static void m2_enter_fault(void) {
    karch_enter_user((uintptr_t)&m2_user_fault, g_m2_sp_fault);
}
static void m2_enter_after(void) {
    karch_enter_user((uintptr_t)&m2_user_after, g_m2_sp_after);
}

static void __attribute__((noinline)) m2_user_sender(void) {
    m2_ipc_msg msg;
    for (uintptr_t i = 1; i <= 20u; i++) {
        msg.ep = 0;
        msg.val = i;
        karch_syscall(3, (uintptr_t)&msg);
    }
    karch_syscall(2, 0);
    for (;;) { }
}

static void __attribute__((noinline)) m2_user_receiver(void) {
    m2_ipc_msg msg;
    uintptr_t sum = 0;
    for (uintptr_t i = 0; i < 20u; i++) {
        msg.ep = 0;
        karch_syscall(4, (uintptr_t)&msg);
        sum += msg.val;
    }
    msg.ep = 1;
    msg.val = sum;
    karch_syscall(3, (uintptr_t)&msg);
    karch_syscall(2, 0);
    for (;;) { }
}

static void __attribute__((noinline)) m2_user_badptr(void) {
    uintptr_t r1 = karch_syscall(3, (uintptr_t)0x40000000u);
    uintptr_t r2 = karch_syscall(4, (uintptr_t)0x40000000u);
    if (r1 == (uintptr_t)-1 && r2 == (uintptr_t)-1)
        karch_syscall(1, (uintptr_t)'B');
    karch_syscall(2, 0);
    for (;;) { }
}

static void m2_enter_sender(void) {
    karch_enter_user((uintptr_t)&m2_user_sender, g_m2_sp_sender);
}
static void m2_enter_receiver(void) {
    karch_enter_user((uintptr_t)&m2_user_receiver, g_m2_sp_receiver);
}
static void m2_enter_badptr(void) {
    karch_enter_user((uintptr_t)&m2_user_badptr, g_m2_sp_badptr);
}

/* ---- M4 user tasks: capabilities, yield, sleep ---- */

static void __attribute__((noinline)) m2_user_caprecv(void) {
    m2_ipc_msg msg;
    msg.ep = 0;
    msg.val = 0;
    uintptr_t r1 = karch_syscall(3, (uintptr_t)&msg); /* denied send ep0 */
    uintptr_t r2 = karch_syscall(4, (uintptr_t)&msg); /* denied recv ep0 */
    if (r1 == (uintptr_t)-1 && r2 == (uintptr_t)-1) {
        msg.ep = 1; /* allowed capability */
        uintptr_t r3 = karch_syscall(4, (uintptr_t)&msg);
        if (r3 == 0 && msg.val == 77u)
            karch_syscall(1, (uintptr_t)'C');
    }
    karch_syscall(2, 0);
    for (;;) { }
}

static void __attribute__((noinline)) m2_user_capsend(void) {
    m2_ipc_msg msg;
    msg.ep = 1;
    msg.val = 77;
    karch_syscall(3, (uintptr_t)&msg);
    karch_syscall(2, 0);
    for (;;) { }
}

static void __attribute__((noinline)) m2_user_yielder(void) {
    uintptr_t ok = 1;
    for (uintptr_t i = 0; i < 3u; i++) {
        if (karch_syscall(5, 0) != 0) ok = 0;
    }
    if (ok) karch_syscall(1, (uintptr_t)'Y');
    karch_syscall(2, 0);
    for (;;) { }
}

static void __attribute__((noinline)) m2_user_sleeper(void) {
    uintptr_t t0 = karch_syscall(7, 0);
    uintptr_t r = karch_syscall(6, 30); /* 30 ms ~= 3 ticks at 100 Hz */
    uintptr_t t1 = karch_syscall(7, 0);
    if (r == 0 && t1 >= t0 + 3u)
        karch_syscall(1, (uintptr_t)'S');
    karch_syscall(2, 0);
    for (;;) { }
}

static void m2_enter_caprecv(void) {
    karch_enter_user((uintptr_t)&m2_user_caprecv, g_m2_sp_caprecv);
}
static void m2_enter_capsend(void) {
    karch_enter_user((uintptr_t)&m2_user_capsend, g_m2_sp_capsend);
}
static void m2_enter_yielder(void) {
    karch_enter_user((uintptr_t)&m2_user_yielder, g_m2_sp_yielder);
}
static void m2_enter_sleeper(void) {
    karch_enter_user((uintptr_t)&m2_user_sleeper, g_m2_sp_sleeper);
}

/* ---- M5 user tasks: multi-page heaps ---- */

static void __attribute__((noinline)) m2_user_heaprw(void) {
    uintptr_t base = karch_syscall(8, 0);
    uintptr_t pages = karch_syscall(9, 0);
    if (base != 0 && pages >= 3u) {
        volatile uintptr_t *h0 = (volatile uintptr_t *)base;
        volatile uintptr_t *h1 = (volatile uintptr_t *)(base + 4096u);
        volatile uintptr_t *h2 = (volatile uintptr_t *)(base + 8192u);
        if (h0[0] == 0 && h1[0] == 0 && h2[0] == 0) {
            h0[0] = (uintptr_t)0x1111u;
            h1[0] = (uintptr_t)0x2222u;
            h2[0] = (uintptr_t)0x3333u;
            if (h0[0] == (uintptr_t)0x1111u && h1[0] == (uintptr_t)0x2222u &&
                h2[0] == (uintptr_t)0x3333u)
                karch_syscall(1, (uintptr_t)'P');
        }
    }
    karch_syscall(2, 0);
    for (;;) { }
}

static void __attribute__((noinline)) m2_user_heaprecv(void) {
    uintptr_t base = karch_syscall(8, 0);
    if (base != 0) {
        m2_ipc_msg *msg = (m2_ipc_msg *)(base + 4096u);
        msg->ep = 0;
        msg->val = 0;
        uintptr_t bad = karch_syscall(4, base + 3u * 4096u); /* past heap */
        msg->ep = 1;
        uintptr_t r = karch_syscall(4, (uintptr_t)msg);
        if (bad == (uintptr_t)-1 && r == 0 && msg->val == 99u)
            karch_syscall(1, (uintptr_t)'H');
    }
    karch_syscall(2, 0);
    for (;;) { }
}

static void __attribute__((noinline)) m2_user_heapsend(void) {
    m2_ipc_msg msg;
    msg.ep = 1;
    msg.val = 99;
    karch_syscall(3, (uintptr_t)&msg);
    karch_syscall(2, 0);
    for (;;) { }
}

static void __attribute__((noinline)) m2_user_heapa(void) {
    uintptr_t base = karch_syscall(8, 0);
    if (base != 0) ((volatile uintptr_t *)base)[0] = (uintptr_t)0x1234u;
    karch_syscall(2, 0);
    for (;;) { }
}

static void __attribute__((noinline)) m2_user_heapb(void) {
    uintptr_t base = karch_syscall(8, 0);
    if (base != 0) ((volatile uintptr_t *)base)[0] = (uintptr_t)0x5678u;
    karch_syscall(2, 0);
    for (;;) { }
}

static void m2_enter_heaprw(void) {
    karch_enter_user((uintptr_t)&m2_user_heaprw, g_m2_sp_heaprw);
}
static void m2_enter_heaprecv(void) {
    karch_enter_user((uintptr_t)&m2_user_heaprecv, g_m2_sp_heaprecv);
}
static void m2_enter_heapsend(void) {
    karch_enter_user((uintptr_t)&m2_user_heapsend, g_m2_sp_heapsend);
}
static void m2_enter_heapa(void) {
    karch_enter_user((uintptr_t)&m2_user_heapa, g_m2_sp_heapa);
}
static void m2_enter_heapb(void) {
    karch_enter_user((uintptr_t)&m2_user_heapb, g_m2_sp_heapb);
}

/* syscall handler called from the arch trap dispatcher. */
void mk_syscall_dispatch(cf_trap_frame *tf) {
#if defined(CF_MK_ARCH_ARM32)
    uintptr_t nr = tf->r[3];
    uintptr_t arg = tf->r[0];
#elif defined(CF_MK_ARCH_X64)
    uintptr_t nr = tf->r[0];    /* rax */
    uintptr_t arg = tf->r[3];   /* rdx */
#elif defined(CF_MK_ARCH_ARM64)
    uintptr_t nr = tf->x[8];    /* x8 */
    uintptr_t arg = tf->x[0];   /* x0 */
#else
    uintptr_t nr = tf->x[13];   /* a3 */
    uintptr_t arg = tf->x[10];  /* a0 */
#endif
    if (nr == 1u) {
        g_m2_chars = (g_m2_chars << 8) | (arg & 0xFFu);
        g_m2_writes++;
#if defined(CF_MK_ARCH_ARM32) || defined(CF_MK_ARCH_X64)
        tf->r[0] = 0;
#elif defined(CF_MK_ARCH_ARM64)
        tf->x[0] = 0;
#else
        tf->x[10] = 0;
        tf->mepc += 4u;
#endif
        return;
    }
    if (nr == 2u) {
        g_m2_exits++;
        sched_exit_current_from_trap(); /* never returns */
        return;
    }
#if defined(CF_MK_ARCH_ARM32) || defined(CF_MK_ARCH_X64)
#define M2_SYSCALL_RETURN(v) do { tf->r[0] = (uintptr_t)(v); return; } while (0)
#elif defined(CF_MK_ARCH_ARM64)
#define M2_SYSCALL_RETURN(v) do { tf->x[0] = (uintptr_t)(v); return; } while (0)
#else
#define M2_SYSCALL_RETURN(v) do { tf->x[10] = (uintptr_t)(v); tf->mepc += 4u; return; } while (0)
#endif
    if (nr == 3u) { /* sys_ipc_send(msg*) */
        const uint32_t mlen = (uint32_t)(2u * sizeof(uintptr_t));
        if (!m2_user_ok(arg, mlen, 0)) M2_SYSCALL_RETURN(-1);
        uintptr_t ep = ((volatile uintptr_t *)arg)[0];
        uintptr_t val = ((volatile uintptr_t *)arg)[1];
        if (ep >= 4u || !(g_current->cap_mask & (1u << ep))) M2_SYSCALL_RETURN(-1);
        ep_send(&g_m2_eps[ep], val);
        M2_SYSCALL_RETURN(0);
    }
    if (nr == 4u) { /* sys_ipc_recv(msg*) */
        const uint32_t mlen = (uint32_t)(2u * sizeof(uintptr_t));
        if (!m2_user_ok(arg, mlen, 1)) M2_SYSCALL_RETURN(-1);
        uintptr_t ep = ((volatile uintptr_t *)arg)[0];
        if (ep >= 4u || !(g_current->cap_mask & (1u << ep))) M2_SYSCALL_RETURN(-1);
        uintptr_t val = ep_recv(&g_m2_eps[ep]);
        ((volatile uintptr_t *)arg)[1] = val;
        M2_SYSCALL_RETURN(0);
    }
    if (nr == 5u) { /* sys_yield() */
        sched_yield();
        M2_SYSCALL_RETURN(0);
    }
    if (nr == 6u) { /* sys_sleep(ms) */
        if (arg == 0) {
            sched_yield();
            M2_SYSCALL_RETURN(0);
        }
        uint32_t ticks = (uint32_t)(((uint64_t)arg * (uint64_t)MK_TICKS_PER_SEC + 999u) / 1000u);
        if (ticks == 0) ticks = 1;
        g_current->wake_tick = g_tick_count + ticks;
        g_current->state = MK_SLEEPING;
        sched_switch_locked();
        M2_SYSCALL_RETURN(0);
    }
    if (nr == 7u) { /* sys_ticks() */
        M2_SYSCALL_RETURN(g_tick_count);
    }
    if (nr == 8u) { /* sys_heap() */
        M2_SYSCALL_RETURN(g_current->heap_base);
    }
    if (nr == 9u) { /* sys_heap_pages() */
        M2_SYSCALL_RETURN(g_current->heap_pages);
    }
    M2_SYSCALL_RETURN(-1);
#undef M2_SYSCALL_RETURN
}

static void m2_user_tests(void) {
    uintptr_t sp = 0;
    uintptr_t root;
    int id;

    m2_mmu_init();

    /* 1. user task enters U-mode, makes syscalls and exits cleanly */
    m2_pool_reset();
    root = m2_build_user_table((uintptr_t)&m2_user_hello, &sp);
    g_m2_sp_hello = sp;
    g_m2_writes = g_m2_chars = g_m2_exits = 0;
    sched_init();
    sched_prepare_satp(m2_satp(root));
    id = sched_spawn(m2_enter_hello);
    while (!sched_task_done(id)) sched_yield();
    uint32_t ok = (g_m2_writes == 1u && (g_m2_chars & 0xFFu) == 'U' && g_m2_exits == 1u) ? 1u : 0u;
    ktest_u64("user_syscall", (uint64_t)ok, 1ULL);

    /* 2. user task touches a denied page: killed, kernel survives */
    m2_pool_reset();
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
    m2_pool_reset();
    root = m2_build_user_table((uintptr_t)&m2_user_after, &sp);
    g_m2_sp_after = sp;
    g_m2_writes = g_m2_chars = g_m2_exits = 0;
    sched_init();
    sched_prepare_satp(m2_satp(root));
    id = sched_spawn(m2_enter_after);
    while (!sched_task_done(id)) sched_yield();
    uint32_t ak = (g_m2_writes == 1u && (g_m2_chars & 0xFFu) == 'V' && g_m2_exits == 1u) ? 1u : 0u;
    ktest_u64("user_after_fault", (uint64_t)ak, 1ULL);

#if CF_MK_USER_LEVEL >= 3
    /* M3: two concurrent user tasks communicate through kernel endpoints,
     * with user pointers validated copy-in/copy-out. */
    for (uint32_t i = 0; i < 4u; i++) ep_init(&g_m2_eps[i]);
    g_m2_writes = g_m2_chars = g_m2_exits = 0;
    m2_pool_reset();
    uintptr_t sp_s = 0, sp_r = 0;
    uintptr_t root_s = m2_build_user_table((uintptr_t)&m2_user_sender, &sp_s);
    g_m2_sp_sender = sp_s;
    uintptr_t root_r = m2_build_user_table((uintptr_t)&m2_user_receiver, &sp_r);
    g_m2_sp_receiver = sp_r;
    sched_init();
    sched_prepare_satp(m2_satp(root_s));
    int id_s = sched_spawn(m2_enter_sender);
    sched_prepare_satp(m2_satp(root_r));
    int id_r = sched_spawn(m2_enter_receiver);
    uintptr_t sum = ep_recv(&g_m2_eps[1]);
    while (!sched_task_done(id_s) || !sched_task_done(id_r)) sched_yield();
    ktest_u64("user_ipc_sum", (uint64_t)sum, 210ULL);
    ktest_u64("user_ipc_exits", (uint64_t)(g_m2_exits == 2u ? 1u : 0u), 1ULL);

    /* M3: invalid user pointers are rejected by syscall validation */
    g_m2_writes = g_m2_chars = g_m2_exits = 0;
    m2_pool_reset();
    root = m2_build_user_table((uintptr_t)&m2_user_badptr, &sp);
    g_m2_sp_badptr = sp;
    sched_init();
    sched_prepare_satp(m2_satp(root));
    id = sched_spawn(m2_enter_badptr);
    while (!sched_task_done(id)) sched_yield();
    ktest_u64("user_badptr_rejected",
              (uint64_t)((g_m2_chars & 0xFFu) == 'B' && g_m2_exits == 1u ? 1u : 0u), 1ULL);
#endif /* CF_MK_USER_LEVEL >= 3 */

#if CF_MK_USER_LEVEL >= 4
    /* M4: per-task endpoint capability mask (only handle 1 granted). */
    for (uint32_t i = 0; i < 4u; i++) ep_init(&g_m2_eps[i]);
    g_m2_writes = g_m2_chars = g_m2_exits = 0;
    m2_pool_reset();
    uintptr_t sp_cr = 0, sp_cs = 0;
    uintptr_t root_cr = m2_build_user_table((uintptr_t)&m2_user_caprecv, &sp_cr);
    g_m2_sp_caprecv = sp_cr;
    uintptr_t root_cs = m2_build_user_table((uintptr_t)&m2_user_capsend, &sp_cs);
    g_m2_sp_capsend = sp_cs;
    sched_init();
    sched_prepare_satp(m2_satp(root_cr));
    sched_prepare_caps(0x2u);
    int id_cr = sched_spawn(m2_enter_caprecv);
    sched_prepare_satp(m2_satp(root_cs));
    int id_cs = sched_spawn(m2_enter_capsend);
    while (!sched_task_done(id_cr) || !sched_task_done(id_cs)) sched_yield();
    ktest_u64("user_caps_enforced",
              (uint64_t)((g_m2_chars & 0xFFu) == 'C' && g_m2_writes == 1u &&
                         g_m2_exits == 2u ? 1u : 0u), 1ULL);

    /* M4: cooperative yield syscall returns to user mode cleanly. */
    g_m2_writes = g_m2_chars = g_m2_exits = 0;
    m2_pool_reset();
    root = m2_build_user_table((uintptr_t)&m2_user_yielder, &sp);
    g_m2_sp_yielder = sp;
    sched_init();
    sched_prepare_satp(m2_satp(root));
    id = sched_spawn(m2_enter_yielder);
    while (!sched_task_done(id)) sched_yield();
    ktest_u64("user_yield_ok",
              (uint64_t)((g_m2_chars & 0xFFu) == 'Y' && g_m2_exits == 1u ? 1u : 0u), 1ULL);

    /* M4: timer sleep blocks the task until its deadline ticks elapse. */
    g_m2_writes = g_m2_chars = g_m2_exits = 0;
    m2_pool_reset();
    root = m2_build_user_table((uintptr_t)&m2_user_sleeper, &sp);
    g_m2_sp_sleeper = sp;
    sched_init();
    sched_prepare_satp(m2_satp(root));
    uint32_t tick0 = g_tick_count;
    id = sched_spawn(m2_enter_sleeper);
    while (!sched_task_done(id)) sched_yield();
    uint32_t elapsed = g_tick_count - tick0;
    ktest_u64("user_sleep_wake",
              (uint64_t)((g_m2_chars & 0xFFu) == 'S' && g_m2_exits == 1u &&
                         elapsed >= 3u ? 1u : 0u), 1ULL);
#endif /* CF_MK_USER_LEVEL >= 4 */

#if CF_MK_USER_LEVEL >= 5
    /* M5: multi-page user heap readable/writable and zero-initialized. */
    g_m2_writes = g_m2_chars = g_m2_exits = 0;
    m2_pool_reset();
    g_m2_want_heap = 3u;
    root = m2_build_user_table((uintptr_t)&m2_user_heaprw, &sp);
    uintptr_t heap_rw = g_m2_last_heap;
    g_m2_sp_heaprw = sp;
    sched_init();
    sched_prepare_satp(m2_satp(root));
    sched_prepare_heap(heap_rw, 3u);
    id = sched_spawn(m2_enter_heaprw);
    while (!sched_task_done(id)) sched_yield();
    uint32_t heap_ok = heap_rw != 0 && g_m2_exits == 1u &&
                       (g_m2_chars & 0xFFu) == 'P' &&
                       ((volatile uintptr_t *)heap_rw)[0] == (uintptr_t)0x1111u &&
                       ((volatile uintptr_t *)(heap_rw + 4096u))[0] == (uintptr_t)0x2222u &&
                       ((volatile uintptr_t *)(heap_rw + 8192u))[0] == (uintptr_t)0x3333u;
    ktest_u64("user_heap_pages", (uint64_t)(heap_ok ? 1u : 0u), 1ULL);

    /* M5: heap pointer accepted by IPC copy-out; one past heap rejected. */
    for (uint32_t i = 0; i < 4u; i++) ep_init(&g_m2_eps[i]);
    g_m2_writes = g_m2_chars = g_m2_exits = 0;
    m2_pool_reset();
    g_m2_want_heap = 3u;
    uintptr_t sp_hr = 0, sp_hs = 0;
    uintptr_t root_hr = m2_build_user_table((uintptr_t)&m2_user_heaprecv, &sp_hr);
    uintptr_t heap_hr = g_m2_last_heap;
    g_m2_sp_heaprecv = sp_hr;
    uintptr_t root_hs = m2_build_user_table((uintptr_t)&m2_user_heapsend, &sp_hs);
    g_m2_sp_heapsend = sp_hs;
    sched_init();
    sched_prepare_satp(m2_satp(root_hr));
    sched_prepare_heap(heap_hr, 3u);
    int id_hr = sched_spawn(m2_enter_heaprecv);
    sched_prepare_satp(m2_satp(root_hs));
    int id_hs = sched_spawn(m2_enter_heapsend);
    while (!sched_task_done(id_hr) || !sched_task_done(id_hs)) sched_yield();
    ktest_u64("user_heap_ipc",
              (uint64_t)((g_m2_chars & 0xFFu) == 'H' && g_m2_exits == 2u ? 1u : 0u), 1ULL);

    /* M5: two tasks' heaps are distinct physical pages. */
    g_m2_writes = g_m2_chars = g_m2_exits = 0;
    m2_pool_reset();
    g_m2_want_heap = 3u;
    uintptr_t sp_a = 0, sp_b = 0;
    uintptr_t root_a = m2_build_user_table((uintptr_t)&m2_user_heapa, &sp_a);
    uintptr_t heap_a = g_m2_last_heap;
    g_m2_sp_heapa = sp_a;
    g_m2_want_heap = 3u;
    uintptr_t root_b = m2_build_user_table((uintptr_t)&m2_user_heapb, &sp_b);
    uintptr_t heap_b = g_m2_last_heap;
    g_m2_sp_heapb = sp_b;
    sched_init();
    sched_prepare_satp(m2_satp(root_a));
    sched_prepare_heap(heap_a, 3u);
    int id_a = sched_spawn(m2_enter_heapa);
    sched_prepare_satp(m2_satp(root_b));
    sched_prepare_heap(heap_b, 3u);
    int id_b = sched_spawn(m2_enter_heapb);
    while (!sched_task_done(id_a) || !sched_task_done(id_b)) sched_yield();
    uint32_t iso_ok = heap_a != 0 && heap_b != 0 && heap_a != heap_b &&
                      ((volatile uintptr_t *)heap_a)[0] == (uintptr_t)0x1234u &&
                      ((volatile uintptr_t *)heap_b)[0] == (uintptr_t)0x5678u &&
                      g_m2_exits == 2u;
    ktest_u64("user_heap_isolation", (uint64_t)(iso_ok ? 1u : 0u), 1ULL);
#endif /* CF_MK_USER_LEVEL >= 5 */
}

#endif /* CF_MK_HAS_USER */
#endif
