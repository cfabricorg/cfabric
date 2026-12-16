/* ============================================================================
 * CFabric — Bare-Metal RISC-V 64-bit M-Mode ELF64 Writer (--bare-metal --arch=rv64)
 * Produces a minimal ELF64 (EM_RISCV) kernel bootable directly under:
 *   qemu-system-riscv64 -M virt -bios none -nographic -kernel out.elf
 * Memory map (QEMU virt DRAM @ 0x80000000):
 *   0x80000000 : 128-byte M-mode boot stub (park secondary harts, enable FPU
 *                mstatus.FS=Dirty, set sp=0x81000000, zero .bss globals,
 *                call init_core + kmain/main, SiFive Test Finisher poweroff)
 *   0x80000080 : Compiled RV64IMAFD machine code + literal pool
 *   0x80180000 : String literal pool (BM_RV64_STR_BASE)
 *   0x80200000 : Zero-initialized global/static data arena (BM_RV64_DATA_BASE)
 * ============================================================================ */
#include "cfabric_ir.h"
#include "util.h"

#include <stdio.h>
#include <string.h>

typedef struct {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} Elf64Ehdr;

typedef struct {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} Elf64Phdr;

static inline void put32c(uint8_t *b, uint32_t *p, uint32_t w, uint32_t cap) {
    if (*p + 4u > cap) {
        cf_die(0, "RV64 boot-image prologue overflow at offset %u of %u bytes", *p, cap);
    }
    memcpy(b + *p, &w, 4);
    *p += 4;
}

static inline void put32(uint8_t *b, uint32_t *p, uint32_t w) {
    memcpy(b + *p, &w, 4);
    *p += 4;
}

static inline uint32_t rv_j(int32_t off, uint32_t rd) {
    uint32_t u = (uint32_t)off;
    return (((u >> 20) & 1u) << 31) | (((u >> 1) & 0x3FFu) << 21) |
           (((u >> 11) & 1u) << 20) | (((u >> 12) & 0xFFu) << 12) | (rd << 7) | 0x6Fu;
}

static inline uint32_t rv_lui(uint32_t rd, uint32_t imm20) {
    return ((imm20 & 0xFFFFFu) << 12) | (rd << 7) | 0x37u;
}

static inline uint32_t rv_addi(uint32_t rd, uint32_t r1, int32_t imm) {
    return (((uint32_t)imm & 0xFFFu) << 20) | (r1 << 15) | (rd << 7) | 0x13u;
}


/* --- extra instruction encoders (SMP dispatcher) --- */
static inline uint32_t rv_sd(uint32_t rs2, uint32_t rs1, int32_t off) {
    uint32_t u = (uint32_t)off;
    return (((u >> 5) & 0x7Fu) << 25) | (rs2 << 20) | (rs1 << 15) | (3u << 12) |
           ((u & 0x1Fu) << 7) | 0x23u;
}
static inline uint32_t rv_ld(uint32_t rd, uint32_t rs1, int32_t off) {
    return (((uint32_t)off & 0xFFFu) << 20) | (rs1 << 15) | (3u << 12) | (rd << 7) | 0x03u;
}
static inline uint32_t rv_amoadd_w(uint32_t rd, uint32_t rs2, uint32_t rs1) {
    return (rs2 << 20) | (rs1 << 15) | (2u << 12) | (rd << 7) | 0x2Fu; /* funct5=0 AMOADD */
}
static inline uint32_t rv_b(uint32_t f3, uint32_t rs1, uint32_t rs2, int32_t off) {
    uint32_t u = (uint32_t)off;
    return (((u >> 12) & 1u) << 31) | (((u >> 5) & 0x3Fu) << 25) | (rs2 << 20) |
           (rs1 << 15) | (f3 << 12) | (((u >> 1) & 0xFu) << 8) |
           (((u >> 11) & 1u) << 7) | 0x63u;
}
static inline uint32_t rv_jalr(uint32_t rd, uint32_t rs1, int32_t off) {
    return (((uint32_t)off & 0xFFFu) << 20) | (rs1 << 15) | (rd << 7) | 0x67u;
}
static inline uint32_t rv_csrr(uint32_t rd, uint32_t csr) {
    return (csr << 20) | (2u << 12) | (rd << 7) | 0x73u;
}

/* Materialise an address in the 0x80000000 window. `lui rd, 0x80000` would
 * sign-extend to 0xffffffff80000000 (bit 31 set), so build it as
 * (0x800 << 12) << 12: the intermediate is positive, the shift is on 64 bits. */
static void rv_emit_win_addr(uint8_t *out, uint32_t *p, uint32_t rd,
                             uint64_t addr, uint32_t extra_low) {
    uint32_t hi  = (uint32_t)((addr >> 20) & 0xFFFu);   /* 0x800 for 0x80000000 */
    uint32_t low = (uint32_t)(addr & 0xFFFu) + extra_low;
    put32(out, p, rv_lui(rd, hi));                      /* rd = hi << 12 (positive) */
    put32(out, p, (8u << 20) | (rd << 15) | (1u << 12) | (rd << 7) | 0x13u); /* slli rd,rd,8 */
    if (low) put32(out, p, rv_addi(rd, rd, (int32_t)low));
}

/* RV64 register numbers */
#define X_ZERO 0u
#define X_RA   1u
#define X_SP   2u
#define X_T0   5u
#define X_T1   6u
#define X_T2   7u
#define X_S0   8u
#define X_S1   9u
#define X_A0  10u
#define X_A1  11u
#define X_A2  12u
#define X_T3  28u
#define X_T4  29u
#define X_T5  30u
#define X_S2  18u

/* Sync-block field offsets (base = BM_RV64_SYNC) */
#define SY_BOOT_READY 0x00
#define SY_GO         0x08
#define SY_NEXT_CHUNK 0x10
#define SY_CHUNKS_DONE 0x18
#define SY_JOB_FN     0x20
#define SY_JOB_NCHUNKS 0x28
#define SY_JOB_CTX    0x30
#define SY_HARTS      0x40   /* 8 bytes: byte h set once hart h takes a chunk */

/* Emit the SMP dispatcher into `out` (offset 0 == cf_run_parallel entry).
 * Returns the byte offset of the secondary-hart entry within `out`.
 *
 *   .dispatch(fn, nchunks, ctx)      <- hart 0 calls this per parallel region
 *   .hart                            <- secondary-hart entry (never returns)
 *   .worker                          <- shared: drain the chunk counter
 */
static uint32_t rv64_emit_dispatcher(uint8_t *out, uint32_t cap) {
    uint32_t p = 0;
    uint32_t jal1, jal2, bge_off, beqz_off, jback;
    uint32_t worker, hart_top, hart_ent, wdone;

    /* ---------------- .dispatch: publish the job and release the harts ---- */
    rv_emit_win_addr(out, &p, X_S1, BM_RV64_SYNC, 0);
    put32c(out, &p, rv_addi(X_S2, X_ZERO, 0), cap);             /* s2 = hartid (boot) */
    put32c(out, &p, rv_sd(X_A0, X_S1, SY_JOB_FN), cap);
    put32c(out, &p, rv_sd(X_A1, X_S1, SY_JOB_NCHUNKS), cap);
    put32c(out, &p, rv_sd(X_A2, X_S1, SY_JOB_CTX), cap);
    put32c(out, &p, rv_sd(X_ZERO, X_S1, SY_NEXT_CHUNK), cap);
    put32c(out, &p, rv_sd(X_ZERO, X_S1, SY_CHUNKS_DONE), cap);
    put32c(out, &p, rv_addi(X_T1, X_ZERO, 1), cap);
    put32c(out, &p, rv_sd(X_T1, X_S1, SY_GO), cap);
    put32c(out, &p, 0x0FF0000Fu, cap);                          /* fence */
    jal1 = p;
    put32c(out, &p, rv_j(0, X_RA), cap);                        /* jal ra, .worker */

    uint32_t drain = p;
    put32c(out, &p, rv_ld(X_T2, X_S1, SY_CHUNKS_DONE), cap);
    put32c(out, &p, rv_ld(X_T3, X_S1, SY_JOB_NCHUNKS), cap);
    put32c(out, &p, rv_b(4, X_T2, X_T3, (int32_t)drain - (int32_t)p), cap); /* blt */
    put32c(out, &p, rv_sd(X_ZERO, X_S1, SY_GO), cap);
    put32c(out, &p, 0x0FF0000Fu, cap);                          /* fence */
    put32c(out, &p, rv_jalr(X_ZERO, X_RA, 0), cap);             /* ret */

    /* ---------------- .hart: secondary-hart entry ------------------------- */
    hart_ent = p;
    rv_emit_win_addr(out, &p, X_S1, BM_RV64_SYNC, 0);
    put32c(out, &p, rv_csrr(X_S2, 0xF14u), cap);                /* s2 = mhartid */
    hart_top = p;
    put32c(out, &p, rv_ld(X_T1, X_S1, SY_GO), cap);
    beqz_off = p;
    put32c(out, &p, rv_b(0, X_T1, X_ZERO, 0), cap);             /* beqz t1, .idle */
    jal2 = p;
    put32c(out, &p, rv_j(0, X_RA), cap);                        /* jal ra, .worker */
    jback = p;
    put32c(out, &p, rv_j(0, X_ZERO), cap);                      /* j .hart_top */
    uint32_t idle = p;
    put32c(out, &p, 0x10500073u, cap);                          /* wfi */
    put32c(out, &p, rv_j((int32_t)hart_top - (int32_t)p, X_ZERO), cap);

    /* ---------------- .worker: drain chunks ------------------------------- */
    worker = p;
    put32c(out, &p, rv_addi(X_S0, X_RA, 0), cap);               /* s0 = ra */
    uint32_t wloop = p;
    put32c(out, &p, rv_addi(X_T4, X_ZERO, 1), cap);
    put32c(out, &p, rv_addi(X_T5, X_S1, SY_NEXT_CHUNK), cap);
    put32c(out, &p, rv_amoadd_w(X_T3, X_T4, X_T5), cap);        /* t3 = next++ */
    put32c(out, &p, rv_ld(X_T2, X_S1, SY_JOB_NCHUNKS), cap);
    bge_off = p;
    put32c(out, &p, rv_b(5, X_T3, X_T2, 0), cap);               /* bge t3, t2, .wdone */
    /* participation mask: sync->harts[hartid] = 1 (distinct bytes, no atomic) */
    put32c(out, &p, rv_addi(X_T5, X_S1, SY_HARTS), cap);
    put32c(out, &p, (X_S2 << 20) | (X_T5 << 15) | (X_T5 << 7) | 0x33u, cap); /* add t5,t5,s2 */
    put32c(out, &p, rv_addi(X_T4, X_ZERO, 1), cap);
    put32c(out, &p, (X_T4 << 20) | (X_T5 << 15) | (0u << 12) | 0x23u, cap);  /* sb t4,0(t5) */
    put32c(out, &p, rv_addi(X_A0, X_T3, 0), cap);               /* a0 = chunk */
    put32c(out, &p, rv_ld(X_A1, X_S1, SY_JOB_NCHUNKS), cap);
    put32c(out, &p, rv_ld(X_A2, X_S1, SY_JOB_CTX), cap);
    put32c(out, &p, rv_ld(X_T0, X_S1, SY_JOB_FN), cap);
    put32c(out, &p, rv_jalr(X_RA, X_T0, 0), cap);               /* fn(chunk, n, ctx) */
    put32c(out, &p, rv_addi(X_T4, X_ZERO, 1), cap);
    put32c(out, &p, rv_addi(X_T5, X_S1, SY_CHUNKS_DONE), cap);
    put32c(out, &p, rv_amoadd_w(X_ZERO, X_T4, X_T5), cap);      /* done++ */
    put32c(out, &p, rv_j((int32_t)wloop - (int32_t)p, X_ZERO), cap);
    wdone = p;
    put32c(out, &p, rv_addi(X_RA, X_S0, 0), cap);               /* ra = s0 */
    put32c(out, &p, rv_jalr(X_ZERO, X_RA, 0), cap);             /* ret */

    /* ---------------- patch ------------------------------- */
    { uint32_t j = rv_j((int32_t)worker   - (int32_t)jal1, X_RA);
      memcpy(out + jal1, &j, 4); }
    { uint32_t j = rv_j((int32_t)worker   - (int32_t)jal2, X_RA);
      memcpy(out + jal2, &j, 4); }
    { uint32_t b = rv_b(0, X_T1, X_ZERO, (int32_t)idle   - (int32_t)beqz_off);
      memcpy(out + beqz_off, &b, 4); }
    { uint32_t b = rv_b(5, X_T3, X_T2,   (int32_t)wdone  - (int32_t)bge_off);
      memcpy(out + bge_off, &b, 4); }
    (void)jback; (void)hart_ent;

    if (p > cap) cf_die(0, "RV64 SMP dispatcher overflow (%u > %u bytes)", p, cap);
    return hart_ent;
}

void cf_bm_rv64_write_elf(const char *out_path, const uint8_t *code, uint32_t code_len,
                          uint32_t entry_off, uint32_t init_off, bool has_init,
                          const uint8_t *str_pool, uint32_t str_len, uint32_t data_used) {
    /* ------------------------------------------------------------------
     * Fixed image prologue at 0x80000000:
     *   0x000..0x100  M-mode boot stub (hart 0 boots, harts 1..7 become workers)
     *   0x100..0x200  SMP dispatcher (cf_run_parallel entry at its start)
     *   0x200..0x280  handshake block (BOOT_READY/GO/CHUNKS_DONE/job)
     *   0x280..       compiled code + literal pool
     * ------------------------------------------------------------------ */
    uint8_t disp[512];
    memset(disp, 0, sizeof(disp));
    uint32_t hart_off = rv64_emit_dispatcher(disp, sizeof(disp));

    /* Handshake block, zero-initialised: BOOT_READY must be 0 at reset. */
    uint8_t sync_blk[128];
    memset(sync_blk, 0, sizeof(sync_blk));

    uint8_t stub[512];
    memset(stub, 0, sizeof(stub));
    uint32_t p = 0;

    /* Patch helpers: remember the instruction offset and fill it in later. */
    #define PATCH_J(off, target, rd) do {                                   \
        int32_t _rel = (int32_t)(target) - (int32_t)(off);                   \
        uint32_t _j = rv_j(_rel, (rd));                                      \
        memcpy(stub + (off), &_j, 4);                                        \
    } while (0)
    #define PATCH_B(off, target, f3, rs1, rs2) do {                          \
        int32_t _rel = (int32_t)(target) - (int32_t)(off);                   \
        uint32_t _b = rv_b((f3), (rs1), (rs2), _rel);                        \
        memcpy(stub + (off), &_b, 4);                                        \
    } while (0)

    /* 1. hart 0 -> .main ; every other hart -> worker boot */
    put32c(stub, &p, rv_csrr(X_T0, 0xF14u), sizeof(stub));               /* csrr t0, mhartid */
    uint32_t b_beq_main = p;
    put32c(stub, &p, rv_b(0, X_T0, X_ZERO, 0), sizeof(stub));            /* beqz t0, .main */

    /* 2. Secondary harts: give each one a 1 MB stack below the boot hart's. */
    put32c(stub, &p, rv_addi(X_T2, X_ZERO, BM_RV64_MAX_HARTS), sizeof(stub));
    uint32_t b_park = p;
    put32c(stub, &p, rv_b(7, X_T0, X_T2, 0), sizeof(stub));              /* bgeu hart, 8, .park */
    put32c(stub, &p, rv_lui(X_T1, 6u), sizeof(stub));                    /* lui t1, 0x6 */
    put32c(stub, &p, (0x300u << 20) | (X_T1 << 15) | (2u << 12) | 0x73u, sizeof(stub)); /* csrs mstatus */
    put32c(stub, &p, (20u << 20) | (X_T0 << 15) | (1u << 12) | (X_T1 << 7) | 0x13u, sizeof(stub)); /* slli t1, hart, 20 */
    put32c(stub, &p, rv_lui(X_SP, 0x00810u), sizeof(stub));
    put32c(stub, &p, (8u << 20) | (X_SP << 15) | (1u << 12) | (X_SP << 7) | 0x13u, sizeof(stub));  /* slli sp, sp, 8 */
    put32c(stub, &p, (0x20u << 25) | (X_T1 << 20) | (X_SP << 15) |
                    (0u << 12) | (X_SP << 7) | 0x33u, sizeof(stub));    /* sub sp, sp, t1 */
    rv_emit_win_addr(stub, &p, X_S1, BM_RV64_SYNC, 0);
    uint32_t wait_ld = p;
    put32c(stub, &p, rv_ld(X_T2, X_S1, SY_BOOT_READY), sizeof(stub));
    uint32_t b_wait = p;
    put32c(stub, &p, rv_b(0, X_T2, X_ZERO, 0), sizeof(stub));            /* beqz t2, .wait */
    PATCH_B(b_wait, wait_ld, 0, X_T2, X_ZERO);
    rv_emit_win_addr(stub, &p, X_T0, BM_RV64_DISPATCH, hart_off);
    put32c(stub, &p, rv_jalr(X_ZERO, X_T0, 0), sizeof(stub));            /* never returns */

    /* 3. Boot hart: enable FPU, take the top stack, zero the data arena. */
    uint32_t main_lbl = p;
    PATCH_B(b_beq_main, main_lbl, 0, X_T0, X_ZERO);
    put32c(stub, &p, rv_lui(X_T1, 6u), sizeof(stub));
    put32c(stub, &p, (0x300u << 20) | (X_T1 << 15) | (2u << 12) | 0x73u, sizeof(stub)); /* csrs mstatus */
    put32c(stub, &p, rv_lui(X_SP, 0x00810u), sizeof(stub));
    put32c(stub, &p, (8u << 20) | (X_SP << 15) | (1u << 12) | (X_SP << 7) | 0x13u, sizeof(stub));

    if (data_used > 0) {
        uint32_t dsz = (data_used + 7u) & ~7u;
        put32c(stub, &p, rv_lui(X_T0, 0x00802u), sizeof(stub));
        put32c(stub, &p, (8u << 20) | (X_T0 << 15) | (1u << 12) | (X_T0 << 7) | 0x13u, sizeof(stub));
        if (dsz <= 2047u) {
            put32c(stub, &p, rv_addi(X_T1, X_T0, (int32_t)dsz), sizeof(stub));
        } else {
            int32_t lo12 = ((int32_t)dsz << 20) >> 20;
            uint32_t hi20 = (uint32_t)((int32_t)dsz - lo12) >> 12;
            put32c(stub, &p, rv_lui(X_T1, hi20), sizeof(stub));
            if (lo12 != 0) put32c(stub, &p, rv_addi(X_T1, X_T1, lo12), sizeof(stub));
            put32c(stub, &p, (X_T1 << 20) | (X_T0 << 15) | (X_T1 << 7) | 0x33u, sizeof(stub));
        }
        uint32_t zloop = p;
        put32c(stub, &p, rv_sd(X_ZERO, X_T0, 0), sizeof(stub));
        put32c(stub, &p, rv_addi(X_T0, X_T0, 8), sizeof(stub));
        uint32_t zbr = p;
        put32c(stub, &p, rv_b(6, X_T0, X_T1, 0), sizeof(stub));          /* bltu t0, t1, .zloop */
        PATCH_B(zbr, zloop, 6, X_T0, X_T1);
    }

    /* 4. Publish the handshake block, then release the workers. */
    rv_emit_win_addr(stub, &p, X_S1, BM_RV64_SYNC, 0);
    put32c(stub, &p, rv_addi(X_T0, X_ZERO, 1), sizeof(stub));
    put32c(stub, &p, rv_sd(X_T0, X_S1, SY_BOOT_READY), sizeof(stub));
    put32c(stub, &p, 0x0FF0000Fu, sizeof(stub));                         /* fence */

    /* 5. Optional global initializer, then main. */
    if (has_init) {
        uint32_t call = p;
        put32c(stub, &p, rv_j(0, X_RA), sizeof(stub));
        PATCH_J(call, (uint32_t)(512u + 512u + 128u + init_off), X_RA);
    }
    {
        uint32_t call = p;
        put32c(stub, &p, rv_j(0, X_RA), sizeof(stub));
        PATCH_J(call, (uint32_t)(512u + 512u + 128u + entry_off), X_RA);
    }

    /* 6. Park every hart that comes back: only the finish poweroff is shared. */
    put32c(stub, &p, rv_lui(X_T0, 0x100u), sizeof(stub));
    put32c(stub, &p, rv_lui(X_T1, 5u), sizeof(stub));
    put32c(stub, &p, rv_addi(X_T1, X_T1, 0x555), sizeof(stub));
    put32c(stub, &p, (X_T1 << 20) | (X_T0 << 15) | (2u << 12) | 0x23u, sizeof(stub));

    uint32_t park = p;
    PATCH_B(b_park, park, 7, X_T0, X_T2);
    put32c(stub, &p, 0x10500073u, sizeof(stub));                         /* wfi */
    {
        int32_t rel = (int32_t)park - (int32_t)p;
        put32c(stub, &p, rv_j(rel, X_ZERO), sizeof(stub));
    }
    #undef PATCH_J
    #undef PATCH_B

    if (p > sizeof(stub)) {
        cf_die(0, "RV64 boot stub overflows its %u-byte slot (%u bytes used)",
               (unsigned)sizeof(stub), p);
    }

    const uint32_t prefix_len = 512u + 512u + 128u;       /* stub + dispatcher + sync */

    /* Memory-map guards: the RV64 bare-metal image is a fixed layout. Workers
     * take 1 MB stacks below the boot hart's, so the data arena must stay clear
     * of them. */
    uint64_t stack_low = BM_RV64_STACK_TOP - (uint64_t)BM_RV64_MAX_HARTS * 0x100000ULL;
    if (BM_RV64_STR_BASE - BM_RV64_BASE < (uint64_t)prefix_len + code_len) {
        cf_die(0, "RV64 code+literal pool (%u B) overruns the string pool at 0x%llx",
               (unsigned)(prefix_len + code_len), (unsigned long long)BM_RV64_STR_BASE);
    }
    if (str_len > BM_RV64_DATA_BASE - BM_RV64_STR_BASE) {
        cf_die(0, "RV64 string pool (%u B) overruns the data arena at 0x%llx", str_len,
               (unsigned long long)BM_RV64_DATA_BASE);
    }
    if ((uint64_t)data_used > stack_low - BM_RV64_DATA_BASE) {
        cf_die(0, "RV64 global data arena (%u B) overruns the worker stack region at 0x%llx",
               data_used, (unsigned long long)stack_low);
    }

    /* Assemble 2-segment ELF64 (EM_RISCV) file */
    uint32_t seg0_off = 0x1000u;
    uint32_t seg0_sz  = 512u + 512u + 128u + code_len;  /* stub + dispatcher + sync + code */
    uint32_t seg0_end = seg0_off + seg0_sz;
    uint32_t seg1_off = (seg0_end + 15u) & ~15u;
    uint32_t seg1_sz  = (str_len > 0) ? str_len : 1u;

    Elf64Ehdr eh;
    memset(&eh, 0, sizeof(eh));
    eh.e_ident[0] = 0x7F; eh.e_ident[1] = 'E'; eh.e_ident[2] = 'L'; eh.e_ident[3] = 'F';
    eh.e_ident[4] = 2;    /* ELFCLASS64 */
    eh.e_ident[5] = 1;    /* ELFDATA2LSB */
    eh.e_ident[6] = 1;    /* EV_CURRENT */
    eh.e_type      = 2;   /* ET_EXEC */
    eh.e_machine   = 243; /* EM_RISCV */
    eh.e_version   = 1;
    eh.e_entry     = 0x80000000ULL;
    eh.e_phoff     = sizeof(Elf64Ehdr);
    eh.e_flags     = 0x00000004u; /* EF_RISCV_FLOAT_ABI_DOUBLE */
    if (g_cf.cli_flags & CLI_DENSITY)
        eh.e_flags |= 0x00000001u; /* EF_RISCV_RVC */
    eh.e_ehsize    = sizeof(Elf64Ehdr);
    eh.e_phentsize = sizeof(Elf64Phdr);
    eh.e_phnum     = 2;

    Elf64Phdr ph[2];
    memset(ph, 0, sizeof(ph));
    /* PT_LOAD[0]: Boot stub + RV64 code + literal pool @ 0x80000000 */
    ph[0].p_type   = 1;
    ph[0].p_flags  = 7; /* RWX */
    ph[0].p_offset = seg0_off;
    ph[0].p_vaddr  = 0x80000000ULL;
    ph[0].p_paddr  = 0x80000000ULL;
    ph[0].p_filesz = seg0_sz;
    ph[0].p_memsz  = seg0_sz;
    ph[0].p_align  = 0x1000ULL;

    /* PT_LOAD[1]: String pool @ 0x80180000 (BM_RV64_STR_BASE) */
    ph[1].p_type   = 1;
    ph[1].p_flags  = 4; /* R */
    ph[1].p_offset = seg1_off;
    ph[1].p_vaddr  = 0x80180000ULL;
    ph[1].p_paddr  = 0x80180000ULL;
    ph[1].p_filesz = seg1_sz;
    ph[1].p_memsz  = seg1_sz;
    ph[1].p_align  = 0x1000ULL;

    FILE *fp = fopen(out_path, "wb");
    if (!fp) cf_die(0, "cannot open output file '%s'", out_path);

    fwrite(&eh, 1, sizeof(eh), fp);
    fwrite(ph, 1, sizeof(ph), fp);

    cf_write_zeros(fp, seg0_off - sizeof(eh) - sizeof(ph));

    fwrite(stub, 1, sizeof(stub), fp);
    fwrite(disp, 1, sizeof(disp), fp);
    fwrite(sync_blk, 1, sizeof(sync_blk), fp);
    if (CF_DEBUG) cf_debug_image(fp, BM_RV64_CODE_BASE);
    fwrite(code, 1, code_len, fp);
    if (seg0_end < seg1_off) cf_write_zeros(fp, seg1_off - seg0_end);
    if (str_len > 0) fwrite(str_pool, 1, str_len, fp);
    else             cf_write_zeros(fp, 1);

    fclose(fp);
}
