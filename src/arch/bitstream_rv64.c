/* ============================================================================
 * CFabric — Direct RISC-V 64-bit (RV64IMAFD / LP64D) Bitstream Generator
 * Emits raw 32-bit RISC-V instructions straight into g_cf.jit_buf:
 *   - Universal RV64GC (RV64IMAFD + Zicsr/Zifencei) — runs on all RV64 silicon
 *   - 11 callee-saved Int Flip-Flops (s1..s11) + 12 FP Flip-Flops (fs0..fs11)
 *   - Strict IEEE-754 f32 NaN-boxing & native f64/f32 FMA (fmadd/fnmsub)
 *   - PC-relative +/-2 GB constant/FP literal pool (auipc + ld/fld/flw)
 *   - Full LP64D calling convention incl. variadic FP-in-GPR FFI
 *   - Bare-metal M-mode kernel support (--bare-metal --arch=rv64)
 * ============================================================================ */
#include "cfabric_ir.h"
#include "policy.h"
#include "object.h"
#include "rv64_enc.h"

#include <stdlib.h>
#include <string.h>

/* Physical RISC-V register numbers */
#define RV_ZERO  0u
#define RV_RA    1u
#define RV_SP    2u
#define RV_T0    5u   /* Scratch 0 */
#define RV_T1    6u   /* Scratch 1 */
#define RV_T2    7u   /* Scratch 2 */
#define RV_S0    8u   /* Frame pointer (fp) */
#define RV_A0   10u   /* a0..a7 = 10..17 */
#define RV_A1   (RV_A0 + 1u)
#define RV_A2   (RV_A0 + 2u)

#define RV_FT0   0u   /* FP Scratch 0 */
#define RV_FT1   1u   /* FP Scratch 1 */
#define RV_FT2   2u   /* FP Scratch 2 */
#define RV_FA0  10u   /* fa0..fa7 = 10..17 */

/* Bare-metal QEMU virt memory map (matches bm_rv64.c) */

/* Pinned callee-saved register lists (must match pnr.c!) */
static const uint8_t RV_INT_PIN[11] = { 9, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27 };
static const uint8_t RV_FP_PIN[12]  = { 8, 9, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27 };

enum RvFixKind {
    RFIX_LBL_B13 = 0,   /* B-type conditional branch (+/-4 KB) */
    RFIX_LBL_J21,       /* J-type unconditional jump (+/-1 MB) */
    RFIX_LBL_PCREL,     /* AUIPC + ADDI -> address of local label */
    RFIX_CORE_JAL,      /* JAL ra, core->jit_offset */
    RFIX_CORE_TAIL,     /* JAL zero, core->body_offset */
    RFIX_CORE_PCREL,    /* AUIPC + ADDI -> core->jit_offset */
    RFIX_BM_DISPATCH,   /* AUIPC + ADDI -> bare-metal SMP dispatcher */
    RFIX_POOL_LD,       /* AUIPC + LD/FLD/FLW -> s_pool[target_id] */
    RFIX_POOL_I32_FLW   /* AUIPC + FLW -> s_pool[target_id] (low 32 bits) */
};

typedef struct {
    uint32_t patch_off;
    uint32_t kind;
    uint32_t target_id;
} RvFixup;

#define RV_POOL_MAX 16384
static uint32_t s_off;
/* Bytes available from g_cf.jit_buf; see the note in bitstream_arm64.c. */
static uint32_t s_end = JIT_BUF_SIZE;
static RvFixup  s_fixups[MAX_FIXUPS];
static uint32_t s_fix_cnt;
static uint32_t s_lbl_off[MAX_LABELS];
static uint64_t s_pool[RV_POOL_MAX];
static uint32_t s_pool_cnt;

/* Per-core stack frame layout */
static uint32_t s_gpr_save_base;
static uint32_t s_fp_save_base;
static uint32_t s_extra_base;
static uint32_t s_spill_base;
static uint32_t s_local_mem_base;
static uint32_t s_frame_size;
static uint32_t s_frame_reg;
static int      s_int_saved;
static int      s_fp_saved;
static uint32_t s_epi_lbl;
static bool     s_small_core;

/* Pending OP_ARG bundle buffered until call emission (allows a4..a7 in comb pool!) */
typedef struct {
    uint16_t wire;
    uint8_t  flags;
    uint8_t  aux;
    uint16_t next;
} RvPendingArg;

static RvPendingArg s_pargs[MAX_CALL_ARGS];
static int          s_parg_cnt;

/* Zbb min/max fusion: OP_MUX whose cond is a single-use OP_CMP
 * over the same two arms folds to one min/max insn (like ARM64's cmp fusion).
 * s_rv_minmax_cmp[mux] = the CMP wire; s_rv_cmp_fused[cmp] = skip emission. */
/* Zbb min/max fusion: OP_MUX whose cond is a single-use OP_CMP
 * over the same two arms folds to one min/max insn (like ARM64's cmp fusion).
 * s_rv_minmax_cmp[mux] = the CMP wire; s_rv_cmp_fused[cmp] = skip emission. */
static uint16_t s_rv_minmax_cmp[MAX_NODES];
static uint8_t  s_rv_cmp_fused[MAX_NODES];
static uint16_t s_rv_wire_uses[MAX_NODES];

static uint32_t rv_add_pool(uint64_t val) {
    for (uint32_t i = 0; i < s_pool_cnt; i++) {
        if (s_pool[i] == val) return i;
    }
    if (s_pool_cnt >= RV_POOL_MAX) cf_die(0, "RV64 literal pool overflow");
    uint32_t idx = s_pool_cnt++;
    s_pool[idx] = val;
    return idx;
}

static inline void emit32(uint32_t insn) {
    if (s_off + 4 > s_end) cf_die(0, "RV64 JIT buffer overflow");
    memcpy(g_cf.jit_buf + s_off, &insn, 4);
    s_off += 4;
}

/* --density: emit a 16-bit RVC instruction. */
static inline void emit16(uint16_t insn) {
    if (s_off + 2 > s_end) cf_die(0, "RV64 JIT buffer overflow");
    memcpy(g_cf.jit_buf + s_off, &insn, 2);
    s_off += 2;
}

static inline bool dens(void) { return (g_cf.cli_flags & CLI_DENSITY) != 0; }

static void add_fixup(uint32_t kind, uint32_t target_id) {
    if (s_fix_cnt >= MAX_FIXUPS) cf_die(0, "RV64 fixup table overflow");
    s_fixups[s_fix_cnt].patch_off = s_off;
    s_fixups[s_fix_cnt].kind      = kind;
    s_fixups[s_fix_cnt].target_id = target_id;
    s_fix_cnt++;
}

/* ============================================================================
 * RISC-V Instruction Format Encoders
 * ============================================================================ */
static inline uint32_t enc_r(uint32_t f7, uint32_t rs2, uint32_t rs1,
                             uint32_t f3, uint32_t rd, uint32_t op) {
    return (f7 << 25) | (rs2 << 20) | (rs1 << 15) | (f3 << 12) | (rd << 7) | op;
}

static inline uint32_t enc_i(int32_t imm, uint32_t rs1, uint32_t f3,
                             uint32_t rd, uint32_t op) {
    return (((uint32_t)imm & 0xFFFu) << 20) | (rs1 << 15) | (f3 << 12) | (rd << 7) | op;
}

static inline uint32_t enc_s(int32_t imm, uint32_t rs2, uint32_t rs1,
                             uint32_t f3, uint32_t op) {
    uint32_t u = (uint32_t)imm;
    return (((u >> 5) & 0x7Fu) << 25) | (rs2 << 20) | (rs1 << 15) |
           (f3 << 12) | ((u & 0x1Fu) << 7) | op;
}

static inline uint32_t enc_b(int32_t off, uint32_t rs2, uint32_t rs1, uint32_t f3) {
    uint32_t u = (uint32_t)off;
    uint32_t b12   = (u >> 12) & 1u;
    uint32_t b10_5 = (u >> 5)  & 0x3Fu;
    uint32_t b4_1  = (u >> 1)  & 0xFu;
    uint32_t b11   = (u >> 11) & 1u;
    return (b12 << 31) | (b10_5 << 25) | (rs2 << 20) | (rs1 << 15) |
           (f3 << 12) | (b4_1 << 8) | (b11 << 7) | 0x63u;
}

static inline uint32_t enc_u(uint32_t imm20, uint32_t rd, uint32_t op) {
    return ((imm20 & 0xFFFFFu) << 12) | (rd << 7) | op;
}

static inline uint32_t enc_j(int32_t off, uint32_t rd) {
    uint32_t u = (uint32_t)off;
    uint32_t j20    = (u >> 20) & 1u;
    uint32_t j10_1  = (u >> 1)  & 0x3FFu;
    uint32_t j11    = (u >> 11) & 1u;
    uint32_t j19_12 = (u >> 12) & 0xFFu;
    return (j20 << 31) | (j10_1 << 21) | (j11 << 20) | (j19_12 << 12) | (rd << 7) | 0x6Fu;
}

static inline uint32_t enc_r4(uint32_t rs3, uint32_t fmt, uint32_t rs2,
                              uint32_t rs1, uint32_t rm, uint32_t rd, uint32_t op) {
    return (rs3 << 27) | (fmt << 25) | (rs2 << 20) | (rs1 << 15) |
           (rm << 12) | (rd << 7) | op;
}

/* Shorthand emitters.  The register-register and small-immediate forms pick
 * the 16-bit RVC encoding when --density is on and the operand constraints
 * hold; otherwise the base RV64 form is emitted. */
static inline bool rvc_low(uint32_t r) { return r >= 8u && r <= 15u; }

static inline void rv_add(uint32_t rd, uint32_t r1, uint32_t r2) {
    if (dens() && rd != 0) {
        if (rd == r1 && r2 != 0) { emit16(rvc_add(rd, r2)); return; }
        if (rd == r2 && r1 != 0) { emit16(rvc_add(rd, r1)); return; }
    }
    emit32(enc_r(0x00, r2, r1, 0, rd, 0x33));
}
static inline void rv_sub(uint32_t rd, uint32_t r1, uint32_t r2) {
    if (dens() && rd == r1 && rvc_low(rd) && rvc_low(r2)) { emit16(rvc_sub(rd, r2)); return; }
    emit32(enc_r(0x20, r2, r1, 0, rd, 0x33));
}
static inline void rv_sll(uint32_t rd, uint32_t r1, uint32_t r2)   { emit32(enc_r(0x00, r2, r1, 1, rd, 0x33)); }
static inline void rv_slt(uint32_t rd, uint32_t r1, uint32_t r2)   { emit32(enc_r(0x00, r2, r1, 2, rd, 0x33)); }
static inline void rv_sltu(uint32_t rd, uint32_t r1, uint32_t r2)  { emit32(enc_r(0x00, r2, r1, 3, rd, 0x33)); }
static inline void rv_xor(uint32_t rd, uint32_t r1, uint32_t r2) {
    if (dens() && rd == r1 && rvc_low(rd) && rvc_low(r2)) { emit16(rvc_xor(rd, r2)); return; }
    emit32(enc_r(0x00, r2, r1, 4, rd, 0x33));
}
static inline void rv_srl(uint32_t rd, uint32_t r1, uint32_t r2)   { emit32(enc_r(0x00, r2, r1, 5, rd, 0x33)); }
static inline void rv_sra(uint32_t rd, uint32_t r1, uint32_t r2)   { emit32(enc_r(0x20, r2, r1, 5, rd, 0x33)); }
static inline void rv_or(uint32_t rd, uint32_t r1, uint32_t r2) {
    if (dens() && rd == r1 && rvc_low(rd) && rvc_low(r2)) { emit16(rvc_or(rd, r2)); return; }
    emit32(enc_r(0x00, r2, r1, 6, rd, 0x33));
}
static inline void rv_and(uint32_t rd, uint32_t r1, uint32_t r2) {
    if (dens() && rd == r1 && rvc_low(rd) && rvc_low(r2)) { emit16(rvc_and(rd, r2)); return; }
    emit32(enc_r(0x00, r2, r1, 7, rd, 0x33));
}
static inline void rv_mul(uint32_t rd, uint32_t r1, uint32_t r2)   { emit32(enc_r(0x01, r2, r1, 0, rd, 0x33)); }
static inline void rv_mulh(uint32_t rd, uint32_t r1, uint32_t r2)  { emit32(enc_r(0x01, r2, r1, 1, rd, 0x33)); }
static inline void rv_div(uint32_t rd, uint32_t r1, uint32_t r2)   { emit32(enc_r(0x01, r2, r1, 4, rd, 0x33)); }
static inline void rv_divu(uint32_t rd, uint32_t r1, uint32_t r2)  { emit32(enc_r(0x01, r2, r1, 5, rd, 0x33)); }
static inline void rv_rem(uint32_t rd, uint32_t r1, uint32_t r2)   { emit32(enc_r(0x01, r2, r1, 6, rd, 0x33)); }
static inline void rv_remu(uint32_t rd, uint32_t r1, uint32_t r2)  { emit32(enc_r(0x01, r2, r1, 7, rd, 0x33)); }

static inline void rv_addi(uint32_t rd, uint32_t r1, int32_t imm) {
    if (dens()) {
        if (imm != 0 && rd == RV_SP && r1 == RV_SP && (imm & 15) == 0 &&
            imm >= -512 && imm <= 496) {
            emit16(rvc_addi16sp(imm));
            return;
        }
        if (r1 == RV_SP && rvc_low(rd) && imm > 0 && imm <= 1020 && (imm & 3) == 0) {
            emit16(rvc_addi4spn(rd, (unsigned)imm));
            return;
        }
        if (rd != 0 && imm >= -32 && imm <= 31) {
            if (r1 == RV_ZERO) { emit16(rvc_li(rd, imm)); return; }
            if (imm != 0 && rd == r1) { emit16(rvc_addi(rd, imm)); return; }
        }
    }
    emit32(enc_i(imm, r1, 0, rd, 0x13));
}
static inline void rv_addiw(uint32_t rd, uint32_t r1, int32_t imm) {
    if (dens() && rd != 0 && rd == r1 && imm != 0 && imm >= -32 && imm <= 31) {
        emit16(rvc_addiw(rd, imm));
        return;
    }
    emit32(enc_i(imm, r1, 0, rd, 0x1B));
}
static inline void rv_slti(uint32_t rd, uint32_t r1, int32_t imm)  { emit32(enc_i(imm, r1, 2, rd, 0x13)); }
static inline void rv_sltiu(uint32_t rd, uint32_t r1, int32_t imm) { emit32(enc_i(imm, r1, 3, rd, 0x13)); }
static inline void rv_xori(uint32_t rd, uint32_t r1, int32_t imm)  { emit32(enc_i(imm, r1, 4, rd, 0x13)); }
static inline void rv_andi(uint32_t rd, uint32_t r1, int32_t imm)  { emit32(enc_i(imm, r1, 7, rd, 0x13)); }
static inline void rv_slli(uint32_t rd, uint32_t r1, uint32_t sh) {
    if (dens() && rd != 0 && rd == r1 && sh > 0 && sh < 64) { emit16(rvc_slli(rd, sh)); return; }
    emit32(enc_i((int32_t)(sh & 63u), r1, 1, rd, 0x13));
}
static inline void rv_srli(uint32_t rd, uint32_t r1, uint32_t sh) {
    if (dens() && rd == r1 && rvc_low(rd) && sh > 0 && sh < 64) { emit16(rvc_srli(rd, sh)); return; }
    emit32(enc_i((int32_t)(sh & 63u), r1, 5, rd, 0x13));
}
static inline void rv_srai(uint32_t rd, uint32_t r1, uint32_t sh) {
    if (dens() && rd == r1 && rvc_low(rd) && sh > 0 && sh < 64) { emit16(rvc_srai(rd, sh)); return; }
    emit32(enc_i((int32_t)(0x400u | (sh & 63u)), r1, 5, rd, 0x13));
}
static inline void rv_lui(uint32_t rd, uint32_t imm20)             { emit32(enc_u(imm20, rd, 0x37)); }
static inline void rv_auipc(uint32_t rd, uint32_t imm20)           { emit32(enc_u(imm20, rd, 0x17)); }

static void rv_object_addr(unsigned rd, enum CfObjectTarget kind, uint32_t target) {
    cf_object_add_ref(s_off, kind, target, rd);
    rv_auipc(rd, 0);
    emit32(enc_i(0, rd, 0, rd, 0x13));
}
static inline void rv_ld(uint32_t rd, uint32_t r1, int32_t off) {
    if (dens() && off >= 0 && (off & 7) == 0 && off <= 248 &&
        rvc_low(rd) && rvc_low(r1)) {
        emit16(rvc_ld(rd, r1, (unsigned)off));
        return;
    }
    emit32(enc_i(off, r1, 3, rd, 0x03));
}
static inline void rv_sd(uint32_t r2, uint32_t r1, int32_t off) {
    if (dens() && off >= 0 && (off & 7) == 0 && off <= 248 &&
        rvc_low(r2) && rvc_low(r1)) {
        emit16(rvc_sd(r2, r1, (unsigned)off));
        return;
    }
    emit32(enc_s(off, r2, r1, 3, 0x23));
}
static inline void rv_fld(uint32_t fd, uint32_t r1, int32_t off)   { emit32(enc_i(off, r1, 3, fd, 0x07)); }
static inline void rv_fsd(uint32_t fs, uint32_t r1, int32_t off)   { emit32(enc_s(off, fs, r1, 3, 0x27)); }
static inline void rv_flw(uint32_t fd, uint32_t r1, int32_t off)   { emit32(enc_i(off, r1, 2, fd, 0x07)); }
static inline void rv_fsw(uint32_t fs, uint32_t r1, int32_t off)   { emit32(enc_s(off, fs, r1, 2, 0x27)); }
static inline void rv_jalr(uint32_t rd, uint32_t r1, int32_t off) {
    if (dens() && off == 0 && r1 != 0) {
        if (rd == 0)      { emit16(rvc_jr(r1));   return; }
        if (rd == RV_RA)  { emit16(rvc_jalr(r1)); return; }
    }
    emit32(enc_i(off, r1, 0, rd, 0x67));
}

static inline void rv_mv(uint32_t rd, uint32_t rs) {
    if (rd == rs) return;
    if (dens() && rd != 0 && rs != 0) { emit16(rvc_mv(rd, rs)); return; }
    emit32(enc_i(0, rs, 0, rd, 0x13));
}

/* Uncompressed move for fixed-size branch sequences (the branch displacement
 * assumes a 4-byte instruction). */
static inline void rv_mv32(uint32_t rd, uint32_t rs) {
    if (rd != rs) emit32(enc_i(0, rs, 0, rd, 0x13));
}

static inline void rv_fmv(uint32_t fd, uint32_t fs, bool is_f32) {
    if (fd == fs) return;
    uint32_t f7 = (0x04u << 2) | (is_f32 ? 0u : 1u);
    emit32(enc_r(f7, fs, fs, 0, fd, 0x53)); /* fsgnj.s/d */
}

static void rv_popcount(uint32_t rd); /* defined after rv_sp_ld below */

/* Load arbitrary 64-bit integer constant into rd (1-2 insns for int32, 2 insns via pool for int64!) */
static void rv_mov_imm64(uint32_t rd, uint64_t val) {
    int64_t sv = (int64_t)val;
    if (sv >= -2048 && sv <= 2047) {
        rv_addi(rd, RV_ZERO, (int32_t)sv);
        return;
    }
    if (sv >= -2147483648LL && sv <= 2147483647LL) {
        int32_t v32  = (int32_t)sv;
        int32_t lo12 = (v32 << 20) >> 20;
        uint32_t hi20 = (uint32_t)(v32 - lo12) >> 12;
        rv_lui(rd, hi20);
        if (lo12 != 0) rv_addiw(rd, rd, lo12);
        return;
    }
    /* Full 64-bit constant: PC-relative 2-insn load from deduplicated literal pool! */
    uint32_t pidx = rv_add_pool(val);
    add_fixup(RFIX_POOL_LD, pidx);
    rv_auipc(rd, 0);
    emit32(enc_i(0, rd, 3, rd, 0x03)); /* uncompressed: RFIX_POOL_LD patches poff+4 */
}

static uint32_t rv64_intern_extern(const char *name) {
    for (uint32_t e = 0; e < g_cf.extern_count; e++)
        if (strcmp(g_cf.externs[e].name, name) == 0) return e;
    if (g_cf.extern_count >= MAX_EXTERNS) cf_die(0, "extern table overflow");
    uint32_t eid = g_cf.extern_count++;
    memset(&g_cf.externs[eid], 0, sizeof(g_cf.externs[eid]));
    snprintf(g_cf.externs[eid].name, sizeof(g_cf.externs[eid].name), "%s", name);
    return eid;
}

/* PIC objects and shared libraries use general-dynamic TLS so a library can
 * be dlopen()ed.  OpenBSD's ld.so has no dynamic TLS relocation support. */
static bool rv64_elf_dynamic_tls(void) {
    return (g_cf.cli_flags & CLI_HOSTED_OBJ) != 0 &&
           (g_cf.cli_flags & (CLI_SHARED | CLI_PIC)) != 0 &&
           g_cf.target_os != CF_OS_OPENBSD;
}

static void rv_mov_extern(unsigned rd, ExternFn *symbol) {
    if (g_cf.cli_flags & CLI_HOSTED_OBJ) {
        rv_object_addr(rd, CF_OBJ_EXTERN, (uint32_t)(symbol - g_cf.externs));
        return;
    }
    if (!symbol->resolved_addr) {
        if (cf_link_active()) {
            symbol->resolved_addr = cf_link_lookup(symbol->name);
            if (!symbol->resolved_addr)
                symbol->resolved_addr = cf_resolve_extern_quiet(symbol->name);
        } else {
            symbol->resolved_addr = cf_resolve_extern(symbol->name);
        }
    }
    if (symbol->resolved_addr) {
        rv_mov_imm64(rd, (uint64_t)(uintptr_t)symbol->resolved_addr);
        return;
    }
    if (!cf_link_active())
        cf_die(0, "unresolved external symbol '%s' (not available for this target)", symbol->name);

    /* Skip the address literal and load it after the linker patches it. */
    emit32(enc_j(12, RV_ZERO));
    cf_link_record_reloc(s_off, symbol->name);
    emit32(0);
    emit32(0);
    rv_auipc(rd, 0);
    emit32(enc_i(-8, rd, 3, rd, 0x03));
}


/* SWAR popcount/ctz mask cache state (body of rv_popcount is after the
 * stack helpers, since it needs rv_sp_ld). */
#define RV_POP_MASK_SLOTS 4
static uint32_t s_pop_mask_base;
static bool     s_pop_mask_active;
static const uint64_t k_rv_pop_masks[RV_POP_MASK_SLOTS] = {
    0x5555555555555555ULL, 0x3333333333333333ULL,
    0x0F0F0F0F0F0F0F0FULL, 0x0101010101010101ULL
};

static void rv_popcount(uint32_t rd);

/* Load FP constant (f32 or f64) into fd (2 insns via PC-relative pool; +0.0 via fmv.d/w.x zero) */
static void rv_mov_fp_const(uint32_t fd, uint64_t bits, bool is_f32) {
    if (is_f32) {
        uint32_t b32 = (uint32_t)bits;
        if (b32 == 0u) {
            emit32(enc_r(0x78u, 0, RV_ZERO, 0, fd, 0x53)); /* fmv.w.x fd, zero (NaN-boxed +0.0f) */
            return;
        }
        uint32_t pidx = rv_add_pool((uint64_t)b32);
        add_fixup(RFIX_POOL_I32_FLW, pidx);
        rv_auipc(RV_T0, 0);
        rv_flw(fd, RV_T0, 0);
    } else {
        if (bits == 0ULL) {
            emit32(enc_r(0x79u, 0, RV_ZERO, 0, fd, 0x53)); /* fmv.d.x fd, zero (+0.0) */
            return;
        }
        uint32_t pidx = rv_add_pool(bits);
        add_fixup(RFIX_POOL_LD, pidx);
        rv_auipc(RV_T0, 0);
        rv_fld(fd, RV_T0, 0);
    }
}

/* rd = rs + imm (handles arbitrary signed 32-bit immediate; clobbers scratch if |imm| > 2047) */
static void rv_add_imm(uint32_t rd, uint32_t rs, int32_t imm, uint32_t scratch) {
    if (imm == 0) { rv_mv(rd, rs); return; }
    if (imm >= -2048 && imm <= 2047) {
        rv_addi(rd, rs, imm);
    } else {
        rv_mov_imm64(scratch, (uint64_t)(int64_t)imm);
        rv_add(rd, rs, scratch);
    }
}

/* ---- Machine-trap wrapper (__attribute__((interrupt))) ---- */

#define RV_IF_MEPC    256u
#define RV_IF_MSTATUS 264u
#define RV_IF_MCAUSE  272u
#define RV_IF_MTVAL   280u
#define RV_IF_SIZE    288u
#define RV_IF_SP_SLOT  16u
#define RV_IF_T0_SLOT  40u

static uint32_t load_int_op(uint16_t w, uint32_t scratch);

static inline uint32_t rv_csr_word(uint32_t csr, uint32_t rs1, uint32_t f3, uint32_t rd) {
    return (csr << 20) | (rs1 << 15) | (f3 << 12) | (rd << 7) | 0x73u;
}

/* Enter on any M-mode trap with the task sp still active. Saves x1..x31,
 * mepc/mstatus/mcause/mtval into a 288-byte frame and leaves a0 = &frame so
 * the C body (declared with one pointer parameter) can inspect/fix it. */
static void rv_if_save(void) {
    rv_addi(RV_SP, RV_SP, -(int32_t)RV_IF_SIZE);
    rv_sd(RV_RA, RV_SP, 8);
    rv_sd(3, RV_SP, 24);
    rv_sd(4, RV_SP, 32);
    rv_sd(RV_T0, RV_SP, RV_IF_T0_SLOT);
    rv_addi(RV_T0, RV_SP, (int32_t)RV_IF_SIZE);
    rv_sd(RV_T0, RV_SP, RV_IF_SP_SLOT);   /* original sp */
    for (uint32_t r = 6; r <= 31; r++)
        rv_sd(r, RV_SP, (int32_t)(r * 8u));
    emit32(rv_csr_word(0x341u, 0, 2, RV_T0)); /* csrr t0, mepc */
    rv_sd(RV_T0, RV_SP, RV_IF_MEPC);
    emit32(rv_csr_word(0x300u, 0, 2, RV_T0)); /* csrr t0, mstatus */
    rv_sd(RV_T0, RV_SP, RV_IF_MSTATUS);
    emit32(rv_csr_word(0x342u, 0, 2, RV_T0)); /* csrr t0, mcause */
    rv_sd(RV_T0, RV_SP, RV_IF_MCAUSE);
    emit32(rv_csr_word(0x343u, 0, 2, RV_T0)); /* csrr t0, mtval */
    rv_sd(RV_T0, RV_SP, RV_IF_MTVAL);
    rv_mv(RV_A0, RV_SP);                 /* C handler arg0 = trap frame */
}

/* Restore the saved context from the frame at sp and return with mret. */
static void rv_if_restore(void) {
    rv_ld(RV_T0, RV_SP, RV_IF_MEPC);
    emit32(rv_csr_word(0x341u, RV_T0, 1, 0)); /* csrw mepc, t0 */
    rv_ld(RV_T0, RV_SP, RV_IF_MSTATUS);
    emit32(rv_csr_word(0x300u, RV_T0, 1, 0)); /* csrw mstatus, t0 */
    rv_ld(RV_RA, RV_SP, 8);
    rv_ld(RV_T0, RV_SP, 24);
    rv_ld(RV_T0, RV_SP, 32);
    for (uint32_t r = 6; r <= 31; r++)
        rv_ld(r, RV_SP, (int32_t)(r * 8u));
    rv_ld(RV_SP, RV_SP, RV_IF_SP_SLOT);
    emit32(0x30200073u); /* mret */
}

/* Save callee-saved state, switch stacks and resume the new context at its
 * own post-switch label. Frame (112 bytes): [0]=resume pc, [8]=ra,
 * [16..104]=s0..s11. A brand-new task's frame has resume pc = trampoline. */
static void rv_ctx_switch(const Node *n) {
    static const uint8_t regs[13] = { 1, 8, 9, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27 };
    uint32_t oldp = load_int_op(n->in0, RV_T1);
    uint32_t newp = load_int_op(n->in1, RV_T2);
    rv_mv(RV_T1, oldp);
    rv_mv(RV_T2, newp);
    rv_addi(RV_SP, RV_SP, -112);
    uint32_t pc_off = s_off;
    rv_auipc(RV_T0, 0);            /* + addi -> address of L_resume */
    emit32(enc_i(0, RV_T0, 0, RV_T0, 0x13));
    rv_sd(RV_T0, RV_SP, 0);
    for (int i = 0; i < 13; i++) rv_sd(regs[i], RV_SP, 8 + i * 8);
    rv_sd(RV_SP, RV_T1, 0);        /* *old_sp = frame */
    rv_mv(RV_SP, RV_T2);
    rv_ld(RV_T0, RV_SP, 0);        /* resume pc */
    for (int i = 0; i < 13; i++) rv_ld(regs[i], RV_SP, 8 + i * 8);
    rv_addi(RV_SP, RV_SP, 112);
    rv_jalr(RV_ZERO, RV_T0, 0);    /* jr resume pc */
    uint32_t delta = s_off - pc_off;
    uint32_t hi = (((uint32_t)delta + 0x800u) >> 12) & 0xFFFFFu;
    uint32_t lo = (uint32_t)delta & 0xFFFu;
    uint32_t w0, w1;
    memcpy(&w0, g_cf.jit_buf + pc_off, 4);
    memcpy(&w1, g_cf.jit_buf + pc_off + 4, 4);
    w0 = (w0 & 0xFFFu) | (hi << 12);
    w1 = (w1 & 0xFFFFFu) | (lo << 20); /* addi imm[11:0] lives in bits 31:20 */
    memcpy(g_cf.jit_buf + pc_off, &w0, 4);
    memcpy(g_cf.jit_buf + pc_off + 4, &w1, 4);
}

/* Stack load/store at [sp + off] (safe for arbitrary frame sizes; uses RV_T0 if off > 2047) */
static void rv_sp_ld(uint32_t rd, uint32_t off) {
    if (s_frame_reg == RV_SP && dens() && rd != 0 && off <= 504u && (off & 7u) == 0u) {
        emit16(rvc_ldsp(rd, off));
    } else if (off <= 2047u) {
        rv_ld(rd, s_frame_reg, (int32_t)off);
    } else {
        rv_add_imm(RV_T0, s_frame_reg, (int32_t)off, RV_T0);
        rv_ld(rd, RV_T0, 0);
    }
}

static void rv_sp_sd(uint32_t rs, uint32_t off) {
    if (s_frame_reg == RV_SP && dens() && off <= 504u && (off & 7u) == 0u) {
        emit16(rvc_sdsp(rs, off));
    } else if (off <= 2047u) {
        rv_sd(rs, s_frame_reg, (int32_t)off);
    } else {
        uint32_t tmp = (rs == RV_T0) ? RV_T1 : RV_T0;
        rv_add_imm(tmp, s_frame_reg, (int32_t)off, tmp);
        rv_sd(rs, tmp, 0);
    }
}

static void rv_sp_fld(uint32_t fd, uint32_t off) {
    if (off <= 2047u) {
        rv_fld(fd, s_frame_reg, (int32_t)off);
    } else {
        rv_add_imm(RV_T0, s_frame_reg, (int32_t)off, RV_T0);
        rv_fld(fd, RV_T0, 0);
    }
}

static void rv_sp_fsd(uint32_t fs, uint32_t off) {
    if (off <= 2047u) {
        rv_fsd(fs, s_frame_reg, (int32_t)off);
    } else {
        rv_add_imm(RV_T0, s_frame_reg, (int32_t)off, RV_T0);
        rv_fsd(fs, RV_T0, 0);
    }
}

/* Per-core SWAR mask cache: each OP_POPCNT site loads a mask with 1 ld
 * instead of an auipc+ld pair (2 insns), saving 4 insns per site. The 4
 * masks are materialised once in the prologue (see emit_one_core_rv64).
 * Only active when the core uses OP_POPCNT/OP_CTZ/OP_CLZ without --zbb. */
static inline void rv_pop_mask_ld(uint32_t rd, unsigned mask_idx) {
    rv_sp_ld(rd, s_pop_mask_base + mask_idx * 8u);
}

static void rv_popcount(uint32_t rd) {
    rv_srli(RV_T1, rd, 1);
    if (s_pop_mask_active) rv_pop_mask_ld(RV_T2, 0);
    else rv_mov_imm64(RV_T2, 0x5555555555555555ULL);
    rv_and(RV_T1, RV_T1, RV_T2);
    rv_sub(rd, rd, RV_T1);
    if (s_pop_mask_active) rv_pop_mask_ld(RV_T2, 1);
    else rv_mov_imm64(RV_T2, 0x3333333333333333ULL);
    rv_srli(RV_T1, rd, 2);
    rv_and(RV_T1, RV_T1, RV_T2);
    rv_and(rd, rd, RV_T2);
    rv_add(rd, rd, RV_T1);
    rv_srli(RV_T1, rd, 4);
    rv_add(rd, rd, RV_T1);
    if (s_pop_mask_active) rv_pop_mask_ld(RV_T2, 2);
    else rv_mov_imm64(RV_T2, 0x0F0F0F0F0F0F0F0FULL);
    rv_and(rd, rd, RV_T2);
    if (s_pop_mask_active) rv_pop_mask_ld(RV_T2, 3);
    else rv_mov_imm64(RV_T2, 0x0101010101010101ULL);
    rv_mul(rd, rd, RV_T2);
    rv_srli(rd, rd, 56);
}

/* Zba address-generation (RV64_Zba): rd = rs1 + (rs2 << shamt), 1 insn.
 * shNadd: OP, funct3 = shamt << 1 (010/100/110), funct7 = 0010000.
 * NOTE the operand order: the SHIFTED source is field rs1 and the base is
 * field rs2 (verified against GCC: `a + (b<<1)` compiles to
 * `sh1add a0,a1,a0`, i.e. rs1=b shifted, rs2=a base). The helper therefore
 * takes (rd, base, idx): field rs1 = idx, field rs2 = base.
 * Verified byte-for-byte against llvm-mc (see commit message). */
static inline void rv_shNadd(uint32_t rd, uint32_t base, uint32_t idx, unsigned shamt) {
    emit32(enc_r(0x10u, base, idx, (shamt & 3u) << 1, rd, 0x33));
}

/* Zbb min/max (RV64_Zbb): funct7 = 0000101, funct3 = 100/101/110/111.
 * Verified byte-for-byte against llvm-mc (see commit message). */
static inline void rv_minmax(uint32_t rd, uint32_t rs1, uint32_t rs2,
                             bool is_max, bool is_unsigned) {
    uint32_t f3 = 4u | (is_max ? 2u : 0u) | (is_unsigned ? 1u : 0u);
    emit32(enc_r(0x05u, rs2, rs1, f3, rd, 0x33));
}

/* Operand / Destination Helpers */
static uint32_t load_int_op(uint16_t w, uint32_t scratch) {
    const Node *n = &g_cf.nodes[w];
    if (n->reg == REG_SPILLED) {
        rv_sp_ld(scratch, s_spill_base + (uint32_t)n->next * 8u);
        return scratch;
    }
    return n->reg;
}

static uint32_t load_fp_op(uint16_t w, uint32_t scratch_f) {
    const Node *n = &g_cf.nodes[w];
    if (n->reg == REG_SPILLED) {
        rv_sp_fld(scratch_f, s_spill_base + (uint32_t)n->next * 8u);
        return scratch_f;
    }
    return REG_FP_NUM(n->reg);
}

static uint32_t dst_int_reg(const Node *n, uint32_t scratch) {
    return (n->reg == REG_SPILLED) ? scratch : n->reg;
}

static void store_int_dst(const Node *n, uint32_t r) {
    if (n->reg == REG_SPILLED) {
        rv_sp_sd(r, s_spill_base + (uint32_t)n->next * 8u);
    }
}

/* A extension. Use full fences for all memory orders and reserve the aligned
 * containing word when changing a byte or halfword. No spills inside LR/SC. */
static void rv_atomic(const Node *n) {
    enum { ADDR = 10, VALUE = 11, EXPECT = 12, OLD = 13, MASK = 14, SHIFT = 15, KEEP = 16 };
    unsigned width = cf_mem_width(n->aux);
    unsigned size = width == 8 ? 3 : width == 4 ? 2 : width == 2 ? 1 : 0;
    bool cas = n->op == OP_ATOMIC_CAS;
    bool sign = n->aux == MEM_I8 || n->aux == MEM_I16 || n->aux == MEM_I32;
    rv_mv(ADDR, load_int_op(n->in0, RV_T0));
    if (cas) rv_mv(EXPECT, load_int_op(n->in1, RV_T0));
    if (n->op != OP_ATOMIC_LD) rv_mv(VALUE, load_int_op(cas ? n->in2 : n->in1, RV_T0));
    emit32(0x0330000f); /* fence rw,rw */
    if (n->op == OP_ATOMIC_LD) {
        emit32(enc_i(0, ADDR, size, OLD, 3));
    } else if (n->op == OP_ATOMIC_ST) {
        emit32(enc_s(0, VALUE, ADDR, size, 0x23));
    } else {
        /* a4-a6 can hold live wires. Save after staging all inputs. */
        rv_addi(RV_SP, RV_SP, -32);
        for (unsigned r = MASK; r <= KEEP; r++) rv_sd(r, RV_SP, (r - MASK) * 8);
        rv_mov_imm64(MASK, width == 8 ? UINT64_MAX : (UINT64_C(1) << (width * 8)) - 1);
        if (width < 4) {
            rv_andi(SHIFT, ADDR, 3);
            rv_slli(SHIFT, SHIFT, 3);
            rv_andi(ADDR, ADDR, -4);
            rv_sll(KEEP, MASK, SHIFT);
            rv_xori(KEEP, KEEP, -1);
        }
        if (cas) emit32(enc_i(0, EXPECT, width == 8 ? 3 : size + 4, RV_T2, 3));
        unsigned retry = s_off, fmt = width == 8 ? 3 : 2;
        emit32(enc_r(2 << 2, 0, ADDR, fmt, RV_T0, 0x2f)); /* lr.w/d */
        if (width < 4) rv_srl(OLD, RV_T0, SHIFT);
        rv_and(OLD, width < 4 ? OLD : RV_T0, MASK);
        unsigned fail = s_off;
        if (cas) emit32(0);
        unsigned rmw = cas ? ATOMIC_RMW_EXCHANGE : (unsigned)n->imm >> ATOMIC_ORDER_BITS;
        switch (rmw) {
        case ATOMIC_RMW_EXCHANGE: rv_mv(RV_T1, VALUE); break;
        case ATOMIC_RMW_AND: rv_and(RV_T1, OLD, VALUE); break;
        case ATOMIC_RMW_OR: rv_or(RV_T1, OLD, VALUE); break;
        case ATOMIC_RMW_XOR: rv_xor(RV_T1, OLD, VALUE); break;
        default: rv_add(RV_T1, OLD, VALUE); break;
        }
        if (width < 4) {
            rv_and(RV_T1, RV_T1, MASK);
            rv_sll(RV_T1, RV_T1, SHIFT);
            rv_and(RV_T0, RV_T0, KEEP);
            rv_or(RV_T1, RV_T1, RV_T0);
        }
        emit32(enc_r(3 << 2, RV_T1, ADDR, fmt, RV_T1, 0x2f)); /* sc.w/d */
        emit32(enc_b((int32_t)retry - (int32_t)s_off, 0, RV_T1, 1));
        if (cas) {
            rv_addi(OLD, 0, 1);
            emit32(enc_b(12, 0, 0, 0));
            uint32_t mismatch = enc_b(s_off - fail, RV_T2, OLD, 1);
            memcpy(g_cf.jit_buf + fail, &mismatch, 4);
            emit32(enc_s(0, OLD, EXPECT, size, 0x23));
            emit32(enc_i(0, 0, 0, OLD, 0x13));
        }
        for (unsigned r = MASK; r <= KEEP; r++) rv_ld(r, RV_SP, (r - MASK) * 8);
        rv_addi(RV_SP, RV_SP, 32);
    }
    emit32(0x0330000f);
    if (n->op == OP_ATOMIC_ST || n->reg == REG_NONE) return;
    if (!cas && width < 8) {
        rv_slli(OLD, OLD, 64 - width * 8);
        if (sign) rv_srai(OLD, OLD, 64 - width * 8);
        else rv_srli(OLD, OLD, 64 - width * 8);
    }
    unsigned rd = dst_int_reg(n, RV_T0);
    rv_mv(rd, OLD);
    store_int_dst(n, rd);
}

static uint32_t dst_fp_reg(const Node *n, uint32_t scratch_f) {
    return (n->reg == REG_SPILLED) ? scratch_f : (uint32_t)REG_FP_NUM(n->reg);
}

static void store_fp_dst(const Node *n, uint32_t f) {
    if (n->reg == REG_SPILLED) {
        rv_sp_fsd(f, s_spill_base + (uint32_t)n->next * 8u);
    }
}

/* Emit typed memory load/store: addr = base + (idx << scale) + off */
static void emit_rv_mem_op(bool is_store, uint8_t mk, uint32_t val_reg,
                           uint32_t base_reg, uint16_t idx_w, uint8_t scale, int32_t off) {
    uint32_t addr = base_reg;
    if (idx_w != WIRE_NONE) {
        uint32_t idx_r = load_int_op(idx_w, RV_T1);
        if (scale > 0 && (g_cf.cli_flags & CLI_ZBB) && scale <= 3) {
            /* Zba shNadd: addr = base + (idx << scale) in 1 insn. */
            rv_shNadd(RV_T0, addr, idx_r, scale);
            addr = RV_T0;
        } else {
            if (scale > 0) {
                rv_slli(RV_T1, idx_r, scale);
                idx_r = RV_T1;
            }
            rv_add(RV_T0, addr, idx_r);
            addr = RV_T0;
        }
    }
    int32_t disp = off;
    if (disp < -2048 || disp > 2047) {
        uint32_t tmp = (addr == RV_T0) ? RV_T1 : RV_T0;
        rv_mov_imm64(tmp, (uint64_t)(int64_t)disp);
        rv_add(RV_T0, addr, tmp);
        addr = RV_T0;
        disp = 0;
    }
    if (!is_store) {
        switch (mk) {
        case MEM_I8:  emit32(enc_i(disp, addr, 0, val_reg, 0x03)); break; /* lb  */
        case MEM_U8:  emit32(enc_i(disp, addr, 4, val_reg, 0x03)); break; /* lbu */
        case MEM_I16: emit32(enc_i(disp, addr, 1, val_reg, 0x03)); break; /* lh  */
        case MEM_U16: emit32(enc_i(disp, addr, 5, val_reg, 0x03)); break; /* lhu */
        case MEM_I32:
            if (dens() && disp >= 0 && (disp & 3) == 0) {
                if (addr == RV_SP && val_reg != 0 && disp <= 252) {
                    emit16(rvc_lwsp(val_reg, (unsigned)disp));
                    break;
                }
                if (disp <= 124 && rvc_low(val_reg) && rvc_low(addr)) {
                    emit16(rvc_lw(val_reg, addr, (unsigned)disp));
                    break;
                }
            }
            emit32(enc_i(disp, addr, 2, val_reg, 0x03)); break; /* lw  */
        case MEM_U32: emit32(enc_i(disp, addr, 6, val_reg, 0x03)); break; /* lwu */
        case MEM_I64:
            if (dens() && disp >= 0 && (disp & 7) == 0) {
                if (addr == RV_SP && val_reg != 0 && disp <= 504) {
                    emit16(rvc_ldsp(val_reg, (unsigned)disp));
                    break;
                }
                if (disp <= 248 && rvc_low(val_reg) && rvc_low(addr)) {
                    emit16(rvc_ld(val_reg, addr, (unsigned)disp));
                    break;
                }
            }
            emit32(enc_i(disp, addr, 3, val_reg, 0x03)); break; /* ld  */
        case MEM_F32: rv_flw(val_reg, addr, disp);                 break; /* flw (NaN-boxes) */
        case MEM_F64: rv_fld(val_reg, addr, disp);                 break; /* fld */
        }
    } else {
        switch (mk) {
        case MEM_I8:  case MEM_U8:  emit32(enc_s(disp, val_reg, addr, 0, 0x23)); break; /* sb  */
        case MEM_I16: case MEM_U16: emit32(enc_s(disp, val_reg, addr, 1, 0x23)); break; /* sh  */
        case MEM_I32: case MEM_U32:
            if (dens() && disp >= 0 && (disp & 3) == 0) {
                if (addr == RV_SP && disp <= 252) {
                    emit16(rvc_swsp(val_reg, (unsigned)disp));
                    break;
                }
                if (disp <= 124 && rvc_low(val_reg) && rvc_low(addr)) {
                    emit16(rvc_sw(val_reg, addr, (unsigned)disp));
                    break;
                }
            }
            emit32(enc_s(disp, val_reg, addr, 2, 0x23)); break; /* sw  */
        case MEM_I64:
            if (dens() && disp >= 0 && (disp & 7) == 0) {
                if (addr == RV_SP && disp <= 504) {
                    emit16(rvc_sdsp(val_reg, (unsigned)disp));
                    break;
                }
                if (disp <= 248 && rvc_low(val_reg) && rvc_low(addr)) {
                    emit16(rvc_sd(val_reg, addr, (unsigned)disp));
                    break;
                }
            }
            emit32(enc_s(disp, val_reg, addr, 3, 0x23)); break; /* sd  */
        case MEM_F32:               rv_fsw(val_reg, addr, disp);                 break; /* fsw */
        case MEM_F64:               rv_fsd(val_reg, addr, disp);                 break; /* fsd */
        }
    }
}

/* Conditional branch helper with automatic +/-4 KB vs +/-1 MB long-branch selection */
static void rv_emit_cond_br(uint32_t f3, uint32_t rs1, uint32_t rs2, uint32_t lbl_id) {
    /* --density: c.beqz/c.bnez for a known backward target.  These compare the
     * low-register operand with zero, so they only cover beq/bne rs2 = x0. */
    if (dens() && rs2 == RV_ZERO && (f3 == 0u || f3 == 1u) &&
        rs1 >= 8u && rs1 <= 15u) {
        uint32_t bknown = s_lbl_off[lbl_id];
        if (bknown != 0xFFFFFFFFu) {
            int32_t bd = (int32_t)bknown - (int32_t)s_off;
            if (bd >= -256 && bd <= 254) {
                emit16(f3 == 0u ? rvc_beqz(rs1, bd) : rvc_bnez(rs1, bd));
                return;
            }
        }
    }
    /* Check if backward label is already known & within +/-4 KB */
    uint32_t known = s_lbl_off[lbl_id];
    if (known != 0xFFFFFFFFu) {
        int32_t delta = (int32_t)known - (int32_t)s_off;
        if (delta >= -4096 && delta <= 4094) {
            emit32(enc_b(delta, rs2, rs1, f3));
            return;
        }
        /* Out-of-range backward branch: invert condition to skip JAL (+/-1 MB) */
        emit32(enc_b(8, rs2, rs1, f3 ^ 1u));
        emit32(enc_j((int32_t)known - (int32_t)s_off, RV_ZERO));
        return;
    }
    /* Forward branch */
    if (s_small_core) {
        add_fixup(RFIX_LBL_B13, lbl_id);
        emit32(enc_b(0, rs2, rs1, f3));
    } else {
        emit32(enc_b(8, rs2, rs1, f3 ^ 1u));
        add_fixup(RFIX_LBL_J21, lbl_id);
        emit32(enc_j(0, RV_ZERO));
    }
}

static void rv_emit_cmp_branch(uint8_t cc, uint32_t r1, uint32_t r2, uint32_t lbl_id) {
    switch (cc) {
    case CC_EQ: rv_emit_cond_br(0, r1, r2, lbl_id); break; /* beq  r1, r2 */
    case CC_NE: rv_emit_cond_br(1, r1, r2, lbl_id); break; /* bne  r1, r2 */
    case CC_LT: rv_emit_cond_br(4, r1, r2, lbl_id); break; /* blt  r1, r2 */
    case CC_GE: rv_emit_cond_br(5, r1, r2, lbl_id); break; /* bge  r1, r2 */
    case CC_GT: rv_emit_cond_br(4, r2, r1, lbl_id); break; /* blt  r2, r1 */
    case CC_LE: rv_emit_cond_br(5, r2, r1, lbl_id); break; /* bge  r2, r1 */
    case CC_LO: rv_emit_cond_br(6, r1, r2, lbl_id); break; /* bltu r1, r2 */
    case CC_HS: rv_emit_cond_br(7, r1, r2, lbl_id); break; /* bgeu r1, r2 */
    case CC_HI: rv_emit_cond_br(6, r2, r1, lbl_id); break; /* bltu r2, r1 */
    case CC_LS: rv_emit_cond_br(7, r2, r1, lbl_id); break; /* bgeu r2, r1 */
    default:    rv_emit_cond_br(1, r1, r2, lbl_id); break;
    }
}

/* Materialize 0/1 comparison result into rd */
static void rv_emit_cmp_val(uint8_t cc, uint32_t rd, uint32_t r1, uint32_t r2) {
    switch (cc) {
    case CC_EQ: rv_xor(rd, r1, r2);  rv_sltiu(rd, rd, 1); break;
    case CC_NE: rv_xor(rd, r1, r2);  rv_sltu(rd, RV_ZERO, rd); break;
    case CC_LT: rv_slt(rd, r1, r2);  break;
    case CC_GT: rv_slt(rd, r2, r1);  break;
    case CC_GE: rv_slt(rd, r1, r2);  rv_xori(rd, rd, 1); break;
    case CC_LE: rv_slt(rd, r2, r1);  rv_xori(rd, rd, 1); break;
    case CC_LO: rv_sltu(rd, r1, r2); break;
    case CC_HI: rv_sltu(rd, r2, r1); break;
    case CC_HS: rv_sltu(rd, r1, r2); rv_xori(rd, rd, 1); break;
    case CC_LS: rv_sltu(rd, r2, r1); rv_xori(rd, rd, 1); break;
    default:    rv_xor(rd, r1, r2);  rv_sltu(rd, RV_ZERO, rd); break;
    }
}

/* Materialize 0/1 FP comparison into GPR rd */
static void rv_emit_fcmp_val(uint8_t cc, uint32_t rd, uint32_t f1, uint32_t f2, bool is_f32) {
    uint32_t f7 = (0x14u << 2) | (is_f32 ? 0u : 1u);
    switch (cc) {
    case CC_EQ: emit32(enc_r(f7, f2, f1, 2, rd, 0x53)); break;                       /* feq f1, f2 */
    case CC_NE: emit32(enc_r(f7, f2, f1, 2, rd, 0x53)); rv_xori(rd, rd, 1); break;   /* !feq */
    case CC_LT: emit32(enc_r(f7, f2, f1, 1, rd, 0x53)); break;                       /* flt f1, f2 */
    case CC_LO: emit32(enc_r(f7, f2, f1, 1, rd, 0x53)); break;                       /* flt f1, f2 */
    case CC_LE: emit32(enc_r(f7, f2, f1, 0, rd, 0x53)); break;                       /* fle f1, f2 */
    case CC_LS: emit32(enc_r(f7, f2, f1, 0, rd, 0x53)); break;                       /* fle f1, f2 */
    case CC_GT: emit32(enc_r(f7, f1, f2, 1, rd, 0x53)); break;                       /* flt f2, f1 */
    case CC_HI: emit32(enc_r(f7, f1, f2, 1, rd, 0x53)); break;                       /* flt f2, f1 */
    case CC_GE: emit32(enc_r(f7, f1, f2, 0, rd, 0x53)); break;                       /* fle f2, f1 */
    case CC_HS: emit32(enc_r(f7, f1, f2, 0, rd, 0x53)); break;                       /* fle f2, f1 */
    default:    emit32(enc_r(f7, f2, f1, 2, rd, 0x53)); rv_xori(rd, rd, 1); break;
    }
}

/* Flush buffered OP_ARG bundle into LP64D arg registers (a0..a7, fa0..fa7) + stack overflow.
 * Handles parallel-move conflicts safely so a4..a7 can live in the combinational reg pool!
 * Returns extra stack bytes allocated for >8 args (caller restores sp after call). */
static uint32_t flush_pending_args(uint32_t call_fn_reg_preserve) {
    if (s_parg_cnt == 0) return 0;

    typedef struct {
        uint16_t wire;
        uint8_t  flags;
        bool     to_fp;
        bool     to_stack;
        uint8_t  dst_reg;   /* physical GPR (10..17) or FPR (10..17) */
        uint32_t stk_off;   /* byte offset from new sp if to_stack */
        bool     done;
    } MoveItem;

    MoveItem mv[MAX_CALL_ARGS];
    uint32_t stack_slots = 0;
    uint32_t int_slot = 0;

    for (int k = 0; k < s_parg_cnt; k++) {
        mv[k].wire     = s_pargs[k].wire;
        mv[k].flags    = s_pargs[k].flags;
        mv[k].done     = false;
        mv[k].to_stack = false;
        mv[k].stk_off  = 0;

        bool is_va = (s_pargs[k].next != 0xFFFFu);
        bool is_fp = (s_pargs[k].flags & FLAG_FLOAT) != 0;

        /* Named FP arguments use fa0..fa7 first. All other arguments use the
         * next integer register or stack slot in source order. */
        mv[k].to_fp = is_fp && !is_va && s_pargs[k].aux < 8u;
        if (mv[k].to_fp) {
            mv[k].dst_reg = (uint8_t)(RV_FA0 + s_pargs[k].aux);
        } else if (int_slot < 8u) {
            mv[k].dst_reg = (uint8_t)(RV_A0 + int_slot++);
        } else {
            mv[k].to_stack = true;
            mv[k].stk_off = stack_slots++ * 8u;
        }
    }

    uint32_t arg_stk = (stack_slots * 8u + 15u) & ~15u;
    if (arg_stk > 0) rv_add_imm(RV_SP, RV_SP, -(int32_t)arg_stk, RV_T0);
    (void)call_fn_reg_preserve;

    uint32_t bias = s_frame_reg == RV_SP ? arg_stk : 0;
    /* 1. Store all stack-bound arguments first (does not clobber any a0..a7 source regs) */
    for (int k = 0; k < s_parg_cnt; k++) {
        if (!mv[k].to_stack) continue;
        const Node *src = &g_cf.nodes[mv[k].wire];
        bool src_fp = (mv[k].flags & FLAG_FLOAT) != 0;
        if (src_fp) {
            uint32_t fs;
            if (src->reg == REG_SPILLED) {
                rv_sp_fld(RV_FT0, bias + s_spill_base + (uint32_t)src->next * 8u);
                fs = RV_FT0;
            } else {
                fs = REG_FP_NUM(src->reg);
            }
            rv_fsd(fs, RV_SP, mv[k].stk_off);
        } else {
            uint32_t rs;
            if (src->reg == REG_SPILLED) {
                rv_sp_ld(RV_T1, bias + s_spill_base + (uint32_t)src->next * 8u);
                rs = RV_T1;
            } else {
                rs = src->reg;
            }
            rv_sd(rs, RV_SP, mv[k].stk_off);
        }
        mv[k].done = true;
    }

    /* 2. Emit FP-to-FP fixed moves (fa0..fa7 are disjoint from RV64_FP_COMB, zero conflicts!) */
    for (int k = 0; k < s_parg_cnt; k++) {
        if (mv[k].done || !mv[k].to_fp) continue;
        const Node *src = &g_cf.nodes[mv[k].wire];
        bool is_f32 = (mv[k].flags & FLAG_F32) != 0;
        if (src->reg == REG_SPILLED) {
            rv_sp_fld(mv[k].dst_reg, bias + s_spill_base + (uint32_t)src->next * 8u);
        } else {
            rv_fmv(mv[k].dst_reg, REG_FP_NUM(src->reg), is_f32);
        }
        mv[k].done = true;
    }

    /* 3. Emit GPR moves (resolving any a4..a7 parallel-move dependencies via topological order + RV_T1 cycle break) */
    uint8_t cur_src[MAX_CALL_ARGS];
    for (int k = 0; k < s_parg_cnt; k++) {
        if (mv[k].done) { cur_src[k] = REG_NONE; continue; }
        const Node *src = &g_cf.nodes[mv[k].wire];
        bool src_fp = (mv[k].flags & FLAG_FLOAT) != 0;
        cur_src[k] = (src_fp || src->reg == REG_SPILLED) ? REG_SPILLED : src->reg;
    }

    for (int iter = 0; iter < 32; iter++) {
        bool any_left = false;
        bool progressed = false;
        for (int k = 0; k < s_parg_cnt; k++) {
            if (mv[k].done) continue;
            any_left = true;
            /* Safe to write mv[k].dst_reg if no other unfinished move reads it */
            bool blocked = false;
            for (int j = 0; j < s_parg_cnt; j++) {
                if (j != k && !mv[j].done && cur_src[j] == mv[k].dst_reg) {
                    blocked = true;
                    break;
                }
            }
            if (blocked) continue;
            const Node *src = &g_cf.nodes[mv[k].wire];
            bool src_fp = (mv[k].flags & FLAG_FLOAT) != 0;
            if (src_fp) {
                /* Variadic or >8th FP arg passed in integer reg a_k via fmv.x.d / fmv.x.w */
                uint32_t fs;
                if (src->reg == REG_SPILLED) {
                    rv_sp_fld(RV_FT0, bias + s_spill_base + (uint32_t)src->next * 8u);
                    fs = RV_FT0;
                } else {
                    fs = REG_FP_NUM(src->reg);
                }
                uint32_t f7 = (mv[k].flags & FLAG_F32) ? 0x70u : 0x71u; /* fmv.x.w / fmv.x.d */
                emit32(enc_r(f7, 0, fs, 0, mv[k].dst_reg, 0x53));
            } else if (cur_src[k] == REG_SPILLED) {
                rv_sp_ld(mv[k].dst_reg, bias + s_spill_base + (uint32_t)src->next * 8u);
            } else {
                rv_mv(mv[k].dst_reg, cur_src[k]);
            }
            mv[k].done = true;
            progressed = true;
        }
        if (!any_left) break;
        if (!progressed) {
            /* Break register cycle using scratch RV_T1 */
            for (int k = 0; k < s_parg_cnt; k++) {
                if (!mv[k].done && cur_src[k] != REG_SPILLED && cur_src[k] != mv[k].dst_reg) {
                    uint8_t old_r = cur_src[k];
                    rv_mv(RV_T1, old_r);
                    for (int j = 0; j < s_parg_cnt; j++) {
                        if (!mv[j].done && cur_src[j] == old_r) cur_src[j] = RV_T1;
                    }
                    break;
                }
            }
        }
    }

    s_parg_cnt = 0;
    return arg_stk;
}

/* ============================================================================
 * Per-Core RV64 Emission
 * ============================================================================ */
/* rd = cond ? rt : rf.
 *
 * RV64IMAFD has no conditional-select instruction, so this is a real branch:
 * 2-3 instructions (and only one arm is materialised at the call site) instead
 * of the 5-instruction XOR-mask (sltu/sub/xor/and/xor) it replaces. GCC and
 * Clang lower `?:` the same way for RISC-V.
 *
 * Precondition: `cond` is not `rd` and is not written before the branch, and it
 * may be any value (only its zero/non-zero-ness is tested). */
static void rv_select_br(uint32_t rd, uint32_t cond, uint32_t rt, uint32_t rf) {
    if (rd == rf) {
        emit32(enc_b(8, RV_ZERO, cond, 0)); /* beq cond, zero, +8 : keep rf */
        rv_mv32(rd, rt);
    } else if (rd == rt) {
        emit32(enc_b(8, RV_ZERO, cond, 1)); /* bne cond, zero, +8 : keep rt */
        rv_mv32(rd, rf);
    } else {
        rv_mv(rd, rf);
        emit32(enc_b(8, RV_ZERO, cond, 0)); /* beq cond, zero, +8 : keep rf */
        rv_mv32(rd, rt);
    }
}

static void emit_one_core_rv64(IPCore *core) {
    core->jit_offset = s_off;
    if (CF_DEBUG) cf_debug_core(core);
    if (core->is_asm) {
        s_off = cf_emit_asm_body(core, s_off, &s_end);
        return;
    }
    s_parg_cnt = 0;

    int int_pins = (core->num_int_flops < 11) ? core->num_int_flops : 11;
    int fp_pins  = (core->num_fp_flops  < 12) ? core->num_fp_flops  : 12;
    s_int_saved  = int_pins;
    s_fp_saved   = fp_pins;

    uint32_t body_bytes = (uint32_t)s_int_saved * 8u + (uint32_t)s_fp_saved * 8u +
                          (uint32_t)core->num_extra_flops * 8u + (uint32_t)core->num_spills * 8u;
    /* SWAR mask-cache pre-scan: 4 frame slots iff the core uses
     * OP_POPCNT/OP_CTZ/OP_CLZ without --zbb (see s_pop_mask_active below). */
    bool need_pop_masks = false;
    if (!(g_cf.cli_flags & CLI_ZBB)) {
        for (uint32_t sk = core->start_node; sk < core->end_node; sk++) {
            const Node *sn = &g_cf.nodes[sk];
            if (!(sn->flags & FLAG_DEAD) &&
                (sn->op == OP_POPCNT || sn->op == OP_CTZ || sn->op == OP_CLZ)) {
                need_pop_masks = true;
                break;
            }
        }
    }
    if (need_pop_masks) body_bytes += RV_POP_MASK_SLOTS * 8u;
    body_bytes = (body_bytes + 15u) & ~15u;
    body_bytes = (body_bytes + core->local_mem_bytes + 15u) & ~15u;

    if (core->uses_va_start) body_bytes += 64; /* a0..a7 home before incoming stack */
    s_frame_reg = core->dynamic_stack ? RV_S0 : RV_SP;
    bool rv_frameless = (!core->dynamic_stack && !core->has_calls && !core->has_tail_call && body_bytes == 0);
    s_frame_size      = rv_frameless ? 0u : (body_bytes + 16u); /* +16 for ra + s0 */

    s_gpr_save_base   = 16u; /* [sp+0]=ra, [sp+8]=s0, [sp+16..]=s1..s11 */
    s_fp_save_base    = s_gpr_save_base + (uint32_t)s_int_saved * 8u;
    s_extra_base      = s_fp_save_base  + (uint32_t)s_fp_saved  * 8u;
    s_spill_base      = s_extra_base    + (uint32_t)core->num_extra_flops * 8u;
    s_local_mem_base  = (s_spill_base   + (uint32_t)core->num_spills * 8u + 15u) & ~15u;

    /* SWAR mask cache: 4 frame slots after spills, before locals. Space was
     * reserved in body_bytes above, so the frame covers it. */
    s_pop_mask_base   = s_spill_base + (uint32_t)core->num_spills * 8u;
    s_pop_mask_active = need_pop_masks && !rv_frameless;
    if (s_pop_mask_active) {
        s_local_mem_base = s_pop_mask_base + RV_POP_MASK_SLOTS * 8u;
        s_local_mem_base = (s_local_mem_base + 15u) & ~15u;
    }

    /* The ARM64 backend shipped with a frame 16 bytes too small, because its
     * total was an independent sum of the pieces while each base rounded up to
     * 16 on the way; the last local then sat at offset == frame_size and the
     * emitted code wrote into its caller's frame (see CF_CHANGELOG and
     * tools/frame_check.py).  This layout is safe today only because the total is
     * re-rounded *after* local_mem_bytes is added - one more intermediate
     * rounding would break it the same way.  Assert rather than reason. */
    if (!rv_frameless && cf_safe_getenv("CF_PNR_CHECK") != NULL &&
        s_local_mem_base + core->local_mem_bytes > s_frame_size) {
        cf_die(0, "rv64 core '%s': locals end at %u but the frame is only %u bytes",
               core->name, s_local_mem_base + core->local_mem_bytes, s_frame_size);
    }

    /* Count live nodes to decide fast 1-insn +/-4 KB vs safe 2-insn +/-1 MB forward branches */
    uint32_t live_cnt = 0;
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        if (!(g_cf.nodes[i].flags & FLAG_DEAD)) live_cnt++;
    }
    s_small_core = (live_cnt <= 260u);

    /* Zbb min/max fusion pre-scan: OP_MUX(cond, a, b) where cond is a
     * single-use OP_CMP/OP_CMP_IMM over the same arms folds to one insn.
     * mux(lt(a,b), a, b)=min; mux(lt(a,b), b, a)=max; swapped operands or
     * inverted conditions flip the sense. Only when --zbb is on. */
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        s_rv_minmax_cmp[i] = WIRE_NONE;
        s_rv_cmp_fused[i] = 0;
        s_rv_wire_uses[i] = 0;
    }
    if (g_cf.cli_flags & CLI_ZBB) {
        for (uint32_t i = core->start_node; i < core->end_node; i++) {
            const Node *un = &g_cf.nodes[i];
            if (un->flags & FLAG_DEAD) continue;
            if (un->in0 != WIRE_NONE) s_rv_wire_uses[un->in0]++;
            if (un->in1 != WIRE_NONE) s_rv_wire_uses[un->in1]++;
            if (un->in2 != WIRE_NONE) s_rv_wire_uses[un->in2]++;
        }
        for (uint32_t i = core->start_node; i < core->end_node; i++) {
            const Node *mn = &g_cf.nodes[i];
            if ((mn->flags & FLAG_DEAD) || mn->op != OP_MUX ||
                (mn->flags & FLAG_FLOAT) || mn->in2 == WIRE_NONE) continue;
            const Node *cn = &g_cf.nodes[mn->in2];
            if ((cn->flags & FLAG_DEAD) || s_rv_wire_uses[mn->in2] != 1 ||
                cn->op != OP_CMP) continue;
            /* Arms must be the same pair the CMP compares (any order).
             * CMP_IMM is excluded (immediate operand, no min/max form). */
            uint16_t ca = cn->in0, cb = cn->in1;
            bool same_pair = (mn->in0 == ca && mn->in1 == cb) ||
                             (mn->in0 == cb && mn->in1 == ca);
            if (!same_pair) continue;
            /* Only ordered compares fold (mux(eq,a,b) is not min/max). */
            if (cn->aux != CC_LT && cn->aux != CC_LE && cn->aux != CC_GT &&
                cn->aux != CC_GE && cn->aux != CC_LO && cn->aux != CC_LS &&
                cn->aux != CC_HI && cn->aux != CC_HS) continue;
            s_rv_minmax_cmp[i] = mn->in2;
            s_rv_cmp_fused[mn->in2] = 1;
        }
    }

    /* ---- Prologue ---- */
    if (core->is_interrupt) rv_if_save();
    if (!rv_frameless) {
        rv_add_imm(RV_SP, RV_SP, -(int32_t)s_frame_size, RV_T0);
        rv_sd(RV_RA, RV_SP, 0);
        rv_sd(RV_S0, RV_SP, 8);
        if (core->dynamic_stack) rv_mv(RV_S0, RV_SP);
        else rv_add_imm(RV_S0, RV_SP, (int32_t)s_frame_size, RV_T0);
        for (int p = 0; p < s_int_saved; p++) {
            rv_sp_sd(RV_INT_PIN[p], s_gpr_save_base + (uint32_t)p * 8u);
        }
        for (int p = 0; p < s_fp_saved; p++) {
            rv_sp_fsd(RV_FP_PIN[p], s_fp_save_base + (uint32_t)p * 8u);
        }
        /* SWAR mask cache: materialise the 4 popcount masks once. Each
         * rv_mov_imm64 is an auipc+ld pair; every later OP_POPCNT site is
         * then a single ld. Net: +8 prologue insns, -4 per site. */
        if (s_pop_mask_active) {
            for (unsigned m = 0; m < RV_POP_MASK_SLOTS; m++) {
                rv_mov_imm64(RV_T0, k_rv_pop_masks[m]);
                rv_sp_sd(RV_T0, s_pop_mask_base + m * 8u);
            }
        }
    }

    if (core->uses_va_start) {
        for (unsigned k = 0; k < 8; k++)
            rv_sp_sd(RV_A0 + k, s_frame_size - 64 + k * 8);
    }

    /* Self tail-call entry point */
    core->body_offset = s_off;

    /* Unpack incoming LP64D arguments (a0..a7, fa0..fa7, stack) into Flip-Flops */
    uint32_t in_int = 0, in_fp = 0;
    uint32_t in_stk_slot = 0;
    for (uint8_t p = 0; p < core->num_params; p++) {
        uint8_t phys = core->slots[p].phys;
        if (core->slots[p].is_fp) {
            uint32_t fidx = in_fp++;
            bool is_f32 = core->slots[p].is_f32 != 0;
            if (fidx < 8u) {
                if (phys != REG_SPILLED && phys != REG_NONE) {
                    rv_fmv(REG_FP_NUM(phys), RV_FA0 + fidx, is_f32);
                } else if (phys == REG_SPILLED) {
                    rv_sp_fsd(RV_FA0 + fidx, s_extra_base + (uint32_t)core->slots[p].spill_idx * 8u);
                }
            } else {
                /* Overflow FP param passed in int arg reg or caller stack */
                if (in_int < 8u) {
                    uint32_t g = RV_A0 + in_int++;
                    uint32_t f7 = is_f32 ? 0x78u : 0x79u; /* fmv.w.x / fmv.d.x */
                    if (phys != REG_SPILLED && phys != REG_NONE) {
                        emit32(enc_r(f7, 0, g, 0, REG_FP_NUM(phys), 0x53));
                    } else if (phys == REG_SPILLED) {
                        rv_sp_sd(g, s_extra_base + (uint32_t)core->slots[p].spill_idx * 8u);
                    }
                } else {
                    uint32_t off = s_frame_size + in_stk_slot * 8u;
                    in_stk_slot++;
                    if (phys != REG_SPILLED && phys != REG_NONE) {
                        rv_sp_fld(REG_FP_NUM(phys), off);
                    } else if (phys == REG_SPILLED) {
                        rv_sp_fld(RV_FT0, off);
                        rv_sp_fsd(RV_FT0, s_extra_base + (uint32_t)core->slots[p].spill_idx * 8u);
                    }
                }
            }
        } else {
            uint32_t iidx = in_int++;
            if (iidx < 8u) {
                if (phys != REG_SPILLED && phys != REG_NONE) {
                    rv_mv(phys, RV_A0 + iidx);
                } else if (phys == REG_SPILLED) {
                    rv_sp_sd(RV_A0 + iidx, s_extra_base + (uint32_t)core->slots[p].spill_idx * 8u);
                }
            } else {
                uint32_t off = s_frame_size + in_stk_slot * 8u;
                in_stk_slot++;
                if (phys != REG_SPILLED && phys != REG_NONE) {
                    rv_sp_ld(phys, off);
                } else if (phys == REG_SPILLED) {
                    rv_sp_ld(RV_T1, off);
                    rv_sp_sd(RV_T1, s_extra_base + (uint32_t)core->slots[p].spill_idx * 8u);
                }
            }
        }
    }

    s_epi_lbl = cf_new_label(0);
    s_lbl_off[s_epi_lbl] = 0xFFFFFFFFu;

    bool is_bm = (g_cf.cli_flags & CLI_BARE_METAL) != 0;

    /* ---- Emit Netlist Nodes ---- */
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (CF_DEBUG) cf_debug_pc(s_off, CF_DEBUG->nodes[i]);
        uint8_t op = n->op;
        bool is_fp  = (n->flags & FLAG_FLOAT) != 0;
        bool is_f32 = (n->flags & FLAG_F32)   != 0;

        switch (op) {
        case OP_NOP:
            break;

        case OP_CONST: {
            uint64_t v = (uint64_t)g_cf.consts[n->imm];
            if (is_fp) {
                uint32_t fd = dst_fp_reg(n, RV_FT0);
                rv_mov_fp_const(fd, v, is_f32);
                store_fp_dst(n, fd);
            } else {
                uint32_t rd = dst_int_reg(n, RV_T0);
                rv_mov_imm64(rd, v);
                store_int_dst(n, rd);
            }
            break;
        }

        case OP_COPY: {
            if (is_fp) {
                uint32_t fs = load_fp_op(n->in0, RV_FT0);
                uint32_t fd = dst_fp_reg(n, RV_FT0);
                rv_fmv(fd, fs, is_f32);
                store_fp_dst(n, fd);
            } else {
                uint32_t rs = load_int_op(n->in0, RV_T0);
                uint32_t rd = dst_int_reg(n, RV_T0);
                rv_mv(rd, rs);
                store_int_dst(n, rd);
            }
            break;
        }

        /* --- Integer ALU & M Extension --- */
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_SMULH:
        case OP_SDIV: case OP_SMOD: case OP_UDIV: case OP_UMOD:
        case OP_AND: case OP_OR: case OP_XOR:
        case OP_SHL: case OP_ASR: case OP_LSR: {
            if (op == OP_OR && (g_cf.cli_flags & CLI_ZBB) &&
                n->in0 != WIRE_NONE && n->in1 != WIRE_NONE) {
                const Node *na = &g_cf.nodes[n->in0];
                const Node *nb = &g_cf.nodes[n->in1];
                while (na->op == OP_UXTW && na->in0 != WIRE_NONE) na = &g_cf.nodes[na->in0];
                while (nb->op == OP_UXTW && nb->in0 != WIRE_NONE) nb = &g_cf.nodes[nb->in0];
                const Node *shl_n = NULL, *lsr_n = NULL;
                bool a_shl = (na->op == OP_SHL || na->op == OP_SHL_IMM);
                bool b_shl = (nb->op == OP_SHL || nb->op == OP_SHL_IMM);
                bool a_lsr = (na->op == OP_LSR || na->op == OP_LSR_IMM);
                bool b_lsr = (nb->op == OP_LSR || nb->op == OP_LSR_IMM);
                if (a_shl && b_lsr) { shl_n = na; lsr_n = nb; }
                else if (b_shl && a_lsr) { shl_n = nb; lsr_n = na; }
                if (shl_n && lsr_n && shl_n->in0 != WIRE_NONE && lsr_n->in0 != WIRE_NONE) {
                    int s_src = shl_n->in0, l_src = lsr_n->in0;
                    while (g_cf.nodes[s_src].op == OP_UXTW && g_cf.nodes[s_src].in0 != WIRE_NONE)
                        s_src = g_cf.nodes[s_src].in0;
                    while (g_cf.nodes[l_src].op == OP_UXTW && g_cf.nodes[l_src].in0 != WIRE_NONE)
                        l_src = g_cf.nodes[l_src].in0;
                    if (s_src == l_src) {
                        int64_t shl_amt = -1, lsr_amt = -1;
                        if (shl_n->op == OP_SHL_IMM) shl_amt = (int64_t)(shl_n->aux & 63u);
                        else if (shl_n->in1 != WIRE_NONE && g_cf.nodes[shl_n->in1].op == OP_CONST)
                            shl_amt = g_cf.nodes[shl_n->in1].imm;
                        if (lsr_n->op == OP_LSR_IMM) lsr_amt = (int64_t)(lsr_n->aux & 63u);
                        else if (lsr_n->in1 != WIRE_NONE && g_cf.nodes[lsr_n->in1].op == OP_CONST)
                            lsr_amt = g_cf.nodes[lsr_n->in1].imm;
                        if (shl_amt >= 1 && shl_amt <= 31 && lsr_amt >= 1 && lsr_amt <= 31 &&
                            (shl_amt + lsr_amt) == 32) {
                            uint32_t rs = load_int_op((uint16_t)s_src, RV_T0);
                            uint32_t rd = dst_int_reg(n, RV_T0);
                            /* roriw rd, rs, lsr_amt (Zbb) */
                            emit32(enc_i(0x600 | (int32_t)lsr_amt, rs, 5, rd, 0x1B));
                            store_int_dst(n, rd);
                            break;
                        }
                        if (shl_amt >= 1 && shl_amt <= 63 && lsr_amt >= 1 && lsr_amt <= 63 &&
                            (shl_amt + lsr_amt) == 64 && shl_n->in0 == lsr_n->in0) {
                            uint32_t rs = load_int_op(shl_n->in0, RV_T0);
                            uint32_t rd = dst_int_reg(n, RV_T0);
                            /* rori rd, rs, lsr_amt (Zbb) */
                            emit32(enc_i(0x600 | (int32_t)lsr_amt, rs, 5, rd, 0x13));
                            store_int_dst(n, rd);
                            break;
                        }
                    }
                }
            }
            uint32_t r1 = load_int_op(n->in0, RV_T0);
            uint32_t r2 = load_int_op(n->in1, RV_T1);
            uint32_t rd = dst_int_reg(n, RV_T0);
            switch (op) {
            case OP_ADD:   rv_add(rd, r1, r2);  break;
            case OP_SUB:   rv_sub(rd, r1, r2);  break;
            case OP_MUL:   rv_mul(rd, r1, r2);  break;
            case OP_SMULH: rv_mulh(rd, r1, r2); break;
            case OP_SDIV:  rv_div(rd, r1, r2);  break;
            case OP_SMOD:  rv_rem(rd, r1, r2);  break;
            case OP_UDIV:  rv_divu(rd, r1, r2); break;
            case OP_UMOD:  rv_remu(rd, r1, r2); break;
            case OP_AND:   rv_and(rd, r1, r2);  break;
            case OP_OR:    rv_or(rd, r1, r2);   break;
            case OP_XOR:   rv_xor(rd, r1, r2);  break;
            case OP_SHL:   rv_sll(rd, r1, r2);  break;
            case OP_ASR:   rv_sra(rd, r1, r2);  break;
            case OP_LSR:   rv_srl(rd, r1, r2);  break;
            }
            store_int_dst(n, rd);
            break;
        }

        case OP_NEG: {
            uint32_t rs = load_int_op(n->in0, RV_T0);
            uint32_t rd = dst_int_reg(n, RV_T0);
            rv_sub(rd, RV_ZERO, rs);
            store_int_dst(n, rd);
            break;
        }
        case OP_BITNOT: {
            uint32_t rs = load_int_op(n->in0, RV_T0);
            uint32_t rd = dst_int_reg(n, RV_T0);
            rv_xori(rd, rs, -1);
            store_int_dst(n, rd);
            break;
        }
        case OP_LNOT: {
            uint32_t rs = load_int_op(n->in0, RV_T0);
            uint32_t rd = dst_int_reg(n, RV_T0);
            rv_sltiu(rd, rs, 1); /* seqz */
            store_int_dst(n, rd);
            break;
        }
        case OP_ABS: {
            uint32_t rs = load_int_op(n->in0, RV_T0);
            uint32_t rd = dst_int_reg(n, RV_T0);
            rv_srai(RV_T1, rs, 63);      /* mask = rs >> 63 */
            rv_xor(rd, rs, RV_T1);
            rv_sub(rd, rd, RV_T1);
            store_int_dst(n, rd);
            break;
        }
        case OP_POPCNT: case OP_CLZ: case OP_CTZ: {
            uint32_t rs = load_int_op(n->in0, RV_T0);
            uint32_t rd = dst_int_reg(n, RV_T0);
            if (g_cf.cli_flags & CLI_ZBB) {
                int32_t imm = op == OP_CLZ ? 0x600 : op == OP_CTZ ? 0x601 : 0x602;
                emit32(enc_i(imm, rs, 1, rd, 0x13));
            } else {
                if (op == OP_CTZ) {
                    /* Isolate the lowest set bit, then turn the zeros below it into ones. */
                    rv_sub(RV_T1, RV_ZERO, rs);
                    rv_and(rd, rs, RV_T1);
                    rv_addi(rd, rd, -1);
                } else {
                    rv_mv(rd, rs);
                    if (op == OP_CLZ) {
                        /* Fill below the highest bit, then count the zeros as ones. */
                        for (unsigned shift = 1; shift < 64; shift <<= 1) {
                            rv_srli(RV_T1, rd, shift);
                            rv_or(rd, rd, RV_T1);
                        }
                        rv_xori(rd, rd, -1);
                    }
                }
                rv_popcount(rd);
            }
            store_int_dst(n, rd);
            break;
        }

        /* --- Width Extensions --- */
        case OP_SXTB: {
            uint32_t rs = load_int_op(n->in0, RV_T0);
            uint32_t rd = dst_int_reg(n, RV_T0);
            rv_slli(rd, rs, 56); rv_srai(rd, rd, 56);
            store_int_dst(n, rd);
            break;
        }
        case OP_SXTH: {
            uint32_t rs = load_int_op(n->in0, RV_T0);
            uint32_t rd = dst_int_reg(n, RV_T0);
            rv_slli(rd, rs, 48); rv_srai(rd, rd, 48);
            store_int_dst(n, rd);
            break;
        }
        case OP_SXTW: {
            uint32_t rs = load_int_op(n->in0, RV_T0);
            uint32_t rd = dst_int_reg(n, RV_T0);
            rv_addiw(rd, rs, 0); /* 1-insn sext.w! */
            store_int_dst(n, rd);
            break;
        }
        case OP_UXTB: {
            uint32_t rs = load_int_op(n->in0, RV_T0);
            uint32_t rd = dst_int_reg(n, RV_T0);
            rv_andi(rd, rs, 0xFF);
            store_int_dst(n, rd);
            break;
        }
        case OP_UXTH: {
            uint32_t rs = load_int_op(n->in0, RV_T0);
            uint32_t rd = dst_int_reg(n, RV_T0);
            rv_slli(rd, rs, 48); rv_srli(rd, rd, 48);
            store_int_dst(n, rd);
            break;
        }
        case OP_UXTW: {
            uint32_t rs = load_int_op(n->in0, RV_T0);
            uint32_t rd = dst_int_reg(n, RV_T0);
            rv_slli(rd, rs, 32); rv_srli(rd, rd, 32);
            store_int_dst(n, rd);
            break;
        }

        /* --- Immediate Peepholes & DSP --- */
        case OP_SHL_IMM: case OP_ASR_IMM: case OP_LSR_IMM: {
            uint32_t rs = load_int_op(n->in0, RV_T0);
            uint32_t rd = dst_int_reg(n, RV_T0);
            if (op == OP_SHL_IMM)      rv_slli(rd, rs, n->aux);
            else if (op == OP_ASR_IMM) rv_srai(rd, rs, n->aux);
            else                       rv_srli(rd, rs, n->aux);
            store_int_dst(n, rd);
            break;
        }
        case OP_AND_IMM: {
            uint32_t rs = load_int_op(n->in0, RV_T0);
            uint32_t rd = dst_int_reg(n, RV_T0);
            int64_t  cv = g_cf.consts[n->imm];
            if (cv >= -2048 && cv <= 2047) {
                rv_andi(rd, rs, (int32_t)cv);
            } else {
                rv_mov_imm64(RV_T1, (uint64_t)cv);
                rv_and(rd, rs, RV_T1);
            }
            store_int_dst(n, rd);
            break;
        }
        case OP_ADD_IMM: case OP_SUB_IMM: {
            uint32_t rs = load_int_op(n->in0, RV_T0);
            uint32_t rd = dst_int_reg(n, RV_T0);
            int32_t imm = (op == OP_ADD_IMM) ? n->imm : -n->imm;
            rv_add_imm(rd, rs, imm, RV_T1);
            store_int_dst(n, rd);
            break;
        }
        case OP_DSP_MADD: {
            uint32_t r0 = load_int_op(n->in0, RV_T0);
            uint32_t r1 = load_int_op(n->in1, RV_T1);
            uint32_t r2 = load_int_op(n->in2, RV_T2);
            uint32_t rd = dst_int_reg(n, RV_T0);
            rv_mul(RV_T1, r0, r1);
            rv_add(rd, RV_T1, r2);
            store_int_dst(n, rd);
            break;
        }
        case OP_DSP_MSUB: {
            uint32_t r0 = load_int_op(n->in0, RV_T0);
            uint32_t r1 = load_int_op(n->in1, RV_T1);
            uint32_t r2 = load_int_op(n->in2, RV_T2);
            uint32_t rd = dst_int_reg(n, RV_T0);
            rv_mul(RV_T1, r0, r1);
            rv_sub(rd, r2, RV_T1);
            store_int_dst(n, rd);
            break;
        }
        case OP_DSP_ADD_SHL: {
            uint32_t r0 = load_int_op(n->in0, RV_T0);
            uint32_t r1 = load_int_op(n->in1, RV_T1);
            uint32_t rd = dst_int_reg(n, RV_T0);
            if ((g_cf.cli_flags & CLI_ZBB) && n->aux >= 1 && n->aux <= 3) {
                /* Zba shNadd: 1 insn instead of slli + add (2 insns). */
                rv_shNadd(rd, r0, r1, n->aux & 3u);
            } else {
                rv_slli(RV_T1, r1, n->aux);
                rv_add(rd, r0, RV_T1);
            }
            store_int_dst(n, rd);
            break;
        }
        case OP_DSP_ADD_ASR: {
            uint32_t r0 = load_int_op(n->in0, RV_T0);
            uint32_t r1 = load_int_op(n->in1, RV_T1);
            uint32_t rd = dst_int_reg(n, RV_T0);
            rv_srai(RV_T1, r1, n->aux);
            rv_add(rd, r0, RV_T1);
            store_int_dst(n, rd);
            break;
        }

        /* --- Integer Comparisons & Branchless MUX --- */
        case OP_CMP: {
            /* Skipped when fused into a Zbb min/max at the MUX site. */
            if (!s_rv_cmp_fused[i]) {
                uint32_t r1 = load_int_op(n->in0, RV_T0);
                uint32_t r2 = load_int_op(n->in1, RV_T1);
                uint32_t rd = dst_int_reg(n, RV_T0);
                rv_emit_cmp_val(n->aux, rd, r1, r2);
                store_int_dst(n, rd);
            }
            break;
        }
        case OP_CMP_IMM: {
            uint32_t r1 = load_int_op(n->in0, RV_T0);
            uint32_t rd = dst_int_reg(n, RV_T0);
            int32_t imm = n->imm;
            if (imm == 0) {
                rv_emit_cmp_val(n->aux, rd, r1, RV_ZERO);
            } else if (n->aux == CC_LT && imm >= -2048 && imm <= 2047) {
                rv_slti(rd, r1, imm);
            } else if (n->aux == CC_LO && imm >= 0 && imm <= 2047) {
                rv_sltiu(rd, r1, imm);
            } else {
                rv_mov_imm64(RV_T1, (uint64_t)(int64_t)imm);
                rv_emit_cmp_val(n->aux, rd, r1, RV_T1);
            }
            store_int_dst(n, rd);
            break;
        }
        case OP_MUX: {
            uint32_t rc = load_int_op(n->in2, RV_T2);
            if (is_fp) {
                uint32_t fa = load_fp_op(n->in0, RV_FT0);
                uint32_t fb = load_fp_op(n->in1, RV_FT1);
                uint32_t fd = dst_fp_reg(n, RV_FT0);
                if (fd == fa) {
                    emit32(enc_b(8, RV_ZERO, rc, 1)); /* bne rc, zero, +8 (keep fa) */
                    rv_fmv(fd, fb, is_f32);
                } else {
                    rv_fmv(fd, fb, is_f32);
                    emit32(enc_b(8, RV_ZERO, rc, 0)); /* beq rc, zero, +8 (keep fb) */
                    rv_fmv(fd, fa, is_f32);
                }
                store_fp_dst(n, fd);
            } else {
                /* Zbb min/max fusion: cond is a single-use CMP over the same
                 * arms — one insn instead of cmp + branch (rv_select_br). */
                uint16_t cmpw = s_rv_minmax_cmp[i];
                if (cmpw != WIRE_NONE) {
                    const Node *cn = &g_cf.nodes[cmpw];
                    uint16_t ca = cn->in0, cb = cn->in1;
                    /* True arm selects ca: mux(ca<cb, ca, cb) = min. */
                    bool true_is_ca = (n->in0 == ca);
                    bool is_unsigned = (cn->aux == CC_LO || cn->aux == CC_LS ||
                                        cn->aux == CC_HI || cn->aux == CC_HS);
                    bool is_max;
                    switch (cn->aux) {
                    case CC_LT: case CC_LE: case CC_LO: case CC_LS:
                        is_max = !true_is_ca;
                        break;
                    default: /* CC_GT/GE/HI/HS */
                        is_max = true_is_ca;
                        break;
                    }
                    uint32_t r1 = load_int_op(ca, RV_T0);
                    uint32_t r2 = load_int_op(cb, RV_T1);
                    uint32_t rd = dst_int_reg(n, RV_T0);
                    rv_minmax(rd, r1, r2, is_max, is_unsigned);
                    store_int_dst(n, rd);
                    break;
                }
                uint32_t ra = load_int_op(n->in0, RV_T0);
                uint32_t rb = load_int_op(n->in1, RV_T1);
                uint32_t rd = dst_int_reg(n, RV_T0);
                /* Branch select (no csel in RV64IMAFD). If the destination aliases
                 * the condition wire, materialise 0/1 into the scratch first. */
                if (rd == rc) {
                    rv_sltu(RV_T2, RV_ZERO, rc);
                    rc = RV_T2;
                }
                rv_select_br(rd, rc, ra, rb);
                store_int_dst(n, rd);
            }
            break;
        }
        case OP_MUX_CMP_IMM: {
            uint32_t rc = load_int_op(n->in2, RV_T2);
            /* Compute cond = (rc <cc> imm) into RV_T2 before touching ra/rb:
             * a non-zero imm needs RV_T0 as scratch. */
            if (n->imm == 0) {
                rv_emit_cmp_val(n->aux, RV_T2, rc, RV_ZERO);
            } else {
                rv_mov_imm64(RV_T0, (uint64_t)(int64_t)n->imm);
                rv_emit_cmp_val(n->aux, RV_T2, rc, RV_T0);
            }
            uint32_t ra = load_int_op(n->in0, RV_T0);
            uint32_t rb = load_int_op(n->in1, RV_T1);
            uint32_t rd = dst_int_reg(n, RV_T0);
            rv_select_br(rd, RV_T2, ra, rb); /* rd is a pin or RV_T0, never RV_T2 */
            store_int_dst(n, rd);
            break;
        }
        case OP_MUX_TST1: {
            /* (in2 & 1) == 0 ? in0 : (in1 + aux) */
            uint32_t rc = load_int_op(n->in2, RV_T2);
            uint32_t ra = load_int_op(n->in0, RV_T0);
            uint32_t rb = load_int_op(n->in1, RV_T1);
            uint32_t rd = dst_int_reg(n, RV_T0);
            rv_andi(RV_T2, rc, 1);         /* 1 if odd -> pick (in1 + aux) */
            uint32_t rv_odd = rb;
            if (n->aux != 0) {
                rv_addi(RV_T1, rb, (int32_t)n->aux);
                rv_odd = RV_T1;
            }
            rv_select_br(rd, RV_T2, rv_odd, ra);
            store_int_dst(n, rd);
            break;
        }

        /* --- IEEE-754 Hardware FP (F & D Extensions) --- */
        case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV: {
            uint32_t f1 = load_fp_op(n->in0, RV_FT0);
            uint32_t f2 = load_fp_op(n->in1, RV_FT1);
            uint32_t fd = dst_fp_reg(n, RV_FT0);
            uint32_t op5 = (op == OP_FADD) ? 0x00u : (op == OP_FSUB) ? 0x01u :
                           (op == OP_FMUL) ? 0x02u : 0x03u;
            uint32_t f7  = (op5 << 2) | (is_f32 ? 0u : 1u);
            emit32(enc_r(f7, f2, f1, 7u, fd, 0x53)); /* rm=DYN */
            store_fp_dst(n, fd);
            break;
        }
        case OP_FMIN: case OP_FMAX: {
            uint32_t f1 = load_fp_op(n->in0, RV_FT0);
            uint32_t f2 = load_fp_op(n->in1, RV_FT1);
            uint32_t fd = dst_fp_reg(n, RV_FT0);
            uint32_t f7 = (0x05u << 2) | (is_f32 ? 0u : 1u);
            emit32(enc_r(f7, f2, f1, (op == OP_FMIN) ? 0u : 1u, fd, 0x53));
            store_fp_dst(n, fd);
            break;
        }
        case OP_FNEG: case OP_FABS: {
            uint32_t fs = load_fp_op(n->in0, RV_FT0);
            uint32_t fd = dst_fp_reg(n, RV_FT0);
            uint32_t f7 = (0x04u << 2) | (is_f32 ? 0u : 1u);
            emit32(enc_r(f7, fs, fs, (op == OP_FNEG) ? 1u : 2u, fd, 0x53)); /* fsgnjn / fsgnjx */
            store_fp_dst(n, fd);
            break;
        }
        case OP_FSQRT: {
            uint32_t fs = load_fp_op(n->in0, RV_FT0);
            uint32_t fd = dst_fp_reg(n, RV_FT0);
            uint32_t f7 = (0x0Bu << 2) | (is_f32 ? 0u : 1u);
            emit32(enc_r(f7, 0u, fs, 7u, fd, 0x53));
            store_fp_dst(n, fd);
            break;
        }
        case OP_FFLOOR: {
            /* Exact IEEE floor(x): if |x| < 2^52 (or 2^23 for f32), fcvt.l.{d,s} RDN + fcvt.{d,s}.l + fsgnj */
            uint32_t fs = load_fp_op(n->in0, RV_FT0);
            uint32_t fd = dst_fp_reg(n, RV_FT0);
            uint32_t fmt = is_f32 ? 0u : 1u;
            uint64_t thresh = is_f32 ? 0x4B000000ULL : 0x4330000000000000ULL; /* 2^23 / 2^52 */
            /* RV_FT1 = fabs(fs); RV_FT2 = thresh */
            emit32(enc_r((0x04u << 2) | fmt, fs, fs, 2u, RV_FT1, 0x53));
            rv_mov_fp_const(RV_FT2, thresh, is_f32);
            emit32(enc_r((0x14u << 2) | fmt, RV_FT2, RV_FT1, 1u, RV_T0, 0x53)); /* flt t0, |x|, thresh */
            if (fd != fs) rv_fmv(fd, fs, is_f32);
            /* If t0 == 0 (NaN, Inf, or already integer), skip 3 conversion instructions (+16 bytes) */
            emit32(enc_b(16, RV_ZERO, RV_T0, 0)); /* beq t0, zero, +16 */
            emit32(enc_r((0x18u << 2) | fmt, 2u, fs, 2u, RV_T0, 0x53)); /* fcvt.l.{s,d} t0, fs, RDN */
            emit32(enc_r((0x1Au << 2) | fmt, 2u, RV_T0, 7u, RV_FT1, 0x53)); /* fcvt.{s,d}.l ft1, t0 */
            emit32(enc_r((0x04u << 2) | fmt, fs, RV_FT1, 0u, fd, 0x53)); /* fsgnj.{s,d} fd, ft1, fs */
            store_fp_dst(n, fd);
            break;
        }
        case OP_DSP_FMADD: case OP_DSP_FMSUB: {
            /* OP_DSP_FMADD: in0 * in1 + in2 -> FMADD (0x43)
             * OP_DSP_FMSUB: in2 - in0 * in1 -> FNMSUB (0x4B)! */
            uint32_t f0 = load_fp_op(n->in0, RV_FT0);
            uint32_t f1 = load_fp_op(n->in1, RV_FT1);
            uint32_t f2 = load_fp_op(n->in2, RV_FT2);
            uint32_t fd = dst_fp_reg(n, RV_FT0);
            uint32_t fmt = is_f32 ? 0u : 1u;
            uint32_t opc = (op == OP_DSP_FMADD) ? 0x43u : 0x4Bu;
            emit32(enc_r4(f2, fmt, f1, f0, 7u, fd, opc));
            store_fp_dst(n, fd);
            break;
        }
        case OP_FCMP: {
            uint32_t f1 = load_fp_op(n->in0, RV_FT0);
            uint32_t f2 = load_fp_op(n->in1, RV_FT1);
            uint32_t rd = dst_int_reg(n, RV_T0);
            rv_emit_fcmp_val(n->aux, rd, f1, f2, is_f32);
            store_int_dst(n, rd);
            break;
        }
        case OP_ITOF: case OP_UTOF: {
            uint32_t rs = load_int_op(n->in0, RV_T0);
            uint32_t fd = dst_fp_reg(n, RV_FT0);
            uint32_t f7 = (0x1Au << 2) | (is_f32 ? 0u : 1u);
            emit32(enc_r(f7, (op == OP_ITOF) ? 2u : 3u, rs, 7u, fd, 0x53));
            store_fp_dst(n, fd);
            break;
        }
        case OP_FTOI: case OP_FTOU: {
            uint32_t fs = load_fp_op(n->in0, RV_FT0);
            uint32_t rd = dst_int_reg(n, RV_T0);
            uint32_t f7 = (0x18u << 2) | (is_f32 ? 0u : 1u);
            emit32(enc_r(f7, (op == OP_FTOI) ? 2u : 3u, fs, 1u, rd, 0x53)); /* rm=RTZ */
            store_int_dst(n, rd);
            break;
        }
        case OP_F32_TO_F64: {
            uint32_t fs = load_fp_op(n->in0, RV_FT0);
            uint32_t fd = dst_fp_reg(n, RV_FT0);
            emit32(enc_r(0x21u, 0u, fs, 7u, fd, 0x53)); /* fcvt.d.s */
            store_fp_dst(n, fd);
            break;
        }
        case OP_F64_TO_F32: {
            uint32_t fs = load_fp_op(n->in0, RV_FT0);
            uint32_t fd = dst_fp_reg(n, RV_FT0);
            emit32(enc_r(0x20u, 1u, fs, 7u, fd, 0x53)); /* fcvt.s.d */
            store_fp_dst(n, fd);
            break;
        }

        /* --- Flip-Flops --- */
        case OP_FFLOP_RD: {
            if (n->flags & FLAG_PINNED) break; /* 0 instructions! */
            int slot = n->imm;
            uint8_t phys = core->slots[slot].phys;
            if (core->slots[slot].is_fp) {
                uint32_t fd = dst_fp_reg(n, RV_FT0);
                if (phys != REG_SPILLED && phys != REG_NONE) rv_fmv(fd, REG_FP_NUM(phys), is_f32);
                else rv_sp_fld(fd, s_extra_base + (uint32_t)core->slots[slot].spill_idx * 8u);
                store_fp_dst(n, fd);
            } else {
                uint32_t rd = dst_int_reg(n, RV_T0);
                if (phys != REG_SPILLED && phys != REG_NONE) rv_mv(rd, phys);
                else rv_sp_ld(rd, s_extra_base + (uint32_t)core->slots[slot].spill_idx * 8u);
                store_int_dst(n, rd);
            }
            break;
        }
        case OP_FFLOP_WR: {
            int slot = n->imm;
            uint8_t phys = core->slots[slot].phys;
            if (core->slots[slot].is_fp) {
                uint32_t fs = load_fp_op(n->in0, RV_FT0);
                if (phys != REG_SPILLED && phys != REG_NONE) rv_fmv(REG_FP_NUM(phys), fs, is_f32);
                else rv_sp_fsd(fs, s_extra_base + (uint32_t)core->slots[slot].spill_idx * 8u);
            } else {
                uint32_t rs = load_int_op(n->in0, RV_T0);
                if (phys != REG_SPILLED && phys != REG_NONE) rv_mv(phys, rs);
                else rv_sp_sd(rs, s_extra_base + (uint32_t)core->slots[slot].spill_idx * 8u);
            }
            break;
        }

        /* --- Addresses & Typed Memory --- */
        case OP_LABEL_ADDR: {
            uint32_t rd = dst_int_reg(n, RV_T0);
            add_fixup(RFIX_LBL_PCREL, (uint32_t)n->imm);
            rv_auipc(rd, 0);
            emit32(enc_i(0, rd, 0, rd, 0x13));
            store_int_dst(n, rd);
            break;
        }
        case OP_VA_BASE: {
            uint32_t rd = dst_int_reg(n, RV_T0);
            unsigned named_gp = in_int < 8 ? in_int : 8;
            uint32_t offset = s_frame_size - (8 - named_gp) * 8 + in_stk_slot * 8;
            rv_add_imm(rd, s_frame_reg, offset, RV_T1);
            store_int_dst(n, rd);
            break;
        }
        case OP_ATOMIC_FENCE: emit32(0x0330000f); break;
        case OP_ATOMIC_LD: case OP_ATOMIC_ST: case OP_ATOMIC_ADD:
        case OP_ATOMIC_RMW: case OP_ATOMIC_CAS:
            rv_atomic(n);
            break;
        case OP_ALLOCA: {
            uint32_t size = load_int_op(n->in0, RV_T0);
            rv_addi(RV_T1, size, 15);
            rv_andi(RV_T1, RV_T1, -16);
            rv_sub(RV_SP, RV_SP, RV_T1);
            uint32_t rd = dst_int_reg(n, RV_T0);
            rv_mv(rd, RV_SP);
            store_int_dst(n, rd);
            break;
        }
        case OP_STACK_ADDR: {
            uint32_t rd = dst_int_reg(n, RV_T0);
            rv_add_imm(rd, s_frame_reg, (int32_t)(s_local_mem_base + (uint32_t)n->imm), RV_T1);
            store_int_dst(n, rd);
            break;
        }
        case OP_TLS_ADDR: {
            uint32_t rd = dst_int_reg(n, RV_T0);
            if ((g_cf.cli_flags & CLI_HOSTED_OBJ) && g_cf.tls_desc &&
                g_cf.target_os != CF_OS_OPENBSD) {
                /* RISC-V TLSDESC: a0 = descriptor entry; load its resolver
                 * into t0, call it, then add the TP-relative result to tp. */
                cf_object_add_ref(s_off,
                                  n->aux ? CF_OBJ_TLSDESC_EXTERN : CF_OBJ_TLSDESC_GLOBAL,
                                  (uint32_t)n->imm, RV_A0);
                rv_auipc(RV_A0, 0);
                emit32(enc_i(0, RV_A0, 3u, RV_T0, 0x03u)); /* ld t0, 0(a0) */
                emit32(enc_i(0, RV_A0, 0u, RV_A0, 0x13u)); /* addi a0, a0, 0 */
                /* The RISC-V TLSDESC ABI links the resolver call through t0
                 * rather than clobbering the caller's ra. */
                rv_jalr(RV_T0, RV_T0, 0);
                rv_add(RV_A0, RV_A0, 4u); /* add a0, a0, tp */
                if (rd != RV_A0) rv_mv(rd, RV_A0);
            } else if (g_cf.cli_flags & CLI_HOSTED_OBJ) {
                if (rv64_elf_dynamic_tls()) {
                    /* General-dynamic TLS: a0 = &tls_index; call
                     * __tls_get_addr. */
                    cf_object_add_ref(s_off,
                                      n->aux ? CF_OBJ_TLSGD_EXTERN : CF_OBJ_TLSGD_GLOBAL,
                                      (uint32_t)n->imm, RV_A0);
                    rv_auipc(RV_A0, 0);
                    emit32(enc_i(0, RV_A0, 0, RV_A0, 0x13)); /* addi a0, a0, 0 */
                    uint32_t eid = rv64_intern_extern("__tls_get_addr");
                    rv_mov_extern(RV_T0, &g_cf.externs[eid]);
                    rv_jalr(RV_RA, RV_T0, 0);
                    if (rd != RV_A0) rv_mv(rd, RV_A0);
                } else {
                    rv_object_addr(rd, n->aux ? CF_OBJ_TLS_EXTERN : CF_OBJ_TLS_GLOBAL, (uint32_t)n->imm);
                    rv_add(rd, rd, 4u); /* add rd, rd, tp */
                }
            } else if (n->aux) {
                if (is_bm)
                    cf_die(0, "extern thread-local '%s' is not available in --bare-metal mode",
                           g_cf.externs[n->imm].name);
                ExternFn *ef = &g_cf.externs[n->imm];
                if (ef->jit_tls_ref) {
                    rv_mov_imm64(RV_A0, (uint64_t)(uintptr_t)cf_jit_tls_ref(ef));
                    rv_mov_imm64(RV_T0, (uint64_t)(uintptr_t)cf_jit_tls_extern_addr);
                    rv_jalr(RV_RA, RV_T0, 0);
                    if (rd != RV_A0) rv_mv(rd, RV_A0);
                } else {
                    rv_mov_extern(rd, &g_cf.externs[n->imm]);
                }
            } else if (is_bm) {
                const GlobalVar *var = &g_cf.globals[n->imm];
                rv_mov_imm64(rd, (uint64_t)(uintptr_t)cf_jit_data_ptr() + var->data_off);
            } else {
                const GlobalVar *var = &g_cf.globals[n->imm];
                rv_mov_imm64(RV_A0, (uint64_t)(uintptr_t)cf_jit_data_ptr());
                rv_mov_imm64(RV_A1, var->data_off);
                rv_mov_imm64(RV_A2, var->byte_size);
                rv_mov_imm64(RV_T0, (uint64_t)(uintptr_t)cf_jit_tls_addr);
                rv_jalr(RV_RA, RV_T0, 0);
                if (rd != RV_A0) rv_mv(rd, RV_A0);
            }
            store_int_dst(n, rd);
            break;
        }
        case OP_GLOB_ADDR: {
            uint32_t rd = dst_int_reg(n, RV_T0);
            if (g_cf.cli_flags & CLI_HOSTED_OBJ) {
                rv_object_addr(rd, CF_OBJ_GLOBAL, (uint32_t)n->imm);
            } else {
                uint64_t base = is_bm ? BM_RV64_DATA_BASE : (uint64_t)(uintptr_t)cf_jit_data_ptr();
                rv_mov_imm64(rd, base + (uint32_t)n->imm);
            }
            store_int_dst(n, rd);
            break;
        }
        case OP_STR_ADDR: {
            uint32_t rd = dst_int_reg(n, RV_T0);
            if (g_cf.cli_flags & CLI_HOSTED_OBJ) {
                rv_object_addr(rd, CF_OBJ_STRING, (uint32_t)n->imm);
            } else {
                uint64_t base = is_bm ? BM_RV64_STR_BASE : (uint64_t)(uintptr_t)cf_jit_strings_ptr();
                rv_mov_imm64(rd, base + (uint32_t)n->imm);
            }
            store_int_dst(n, rd);
            break;
        }
        case OP_CORE_ADDR: {
            uint32_t rd = dst_int_reg(n, RV_T0);
            if (n->aux == 1) {
                rv_mov_extern(rd, &g_cf.externs[n->imm]);
            } else if (g_cf.cli_flags & CLI_HOSTED_OBJ) {
                rv_object_addr(rd, CF_OBJ_CORE, (uint32_t)n->imm);
            } else {
                /* PC-relative auipc + addi (+/-2 GB): works identically in JIT & bare-metal! */
                add_fixup(RFIX_CORE_PCREL, (uint32_t)n->imm);
                rv_auipc(rd, 0);
                emit32(enc_i(0, rd, 0, rd, 0x13)); /* fixed 8-byte pair */
            }
            store_int_dst(n, rd);
            break;
        }
        case OP_MEM_BLOCK: {
            /* Bulk zero/copy as a register loop over a0..a2: argument
             * registers are dead after the prologue (parameters were moved to
             * Flip-Flops) and PnR never assigns them, so the loop cannot
             * clobber a live wire. Tails under 16 bytes stay unrolled. */
            bool copy = n->in1 != WIRE_NONE;
            uint32_t size = (uint32_t)n->imm;
            if (!size) break;
            uint32_t dest = load_int_op(n->in0, RV_T0);
            uint32_t source = copy ? load_int_op(n->in1, RV_T1) : 0;
            uint32_t dst = RV_A0, src = RV_A0 + 1, cnt = RV_A0 + 2;
            uint32_t iters = size >> 4, tail = size & 15u, head = 0;
            /* Stage the addresses out of a0..a2 before using them as copy
             * data/cursors.  PnR never assigns a0..a2, but a call result is
             * returned in a0 through the ABI, so `dest` or `source` can be
             * a0 here and the unrolled `ld a2,[source]` would then clobber
             * the address it still needs.  t2/t1 are never assigned and are
             * not used as data below (the tail uses t0). */
            if (copy) {
                rv_mv(RV_T2, dest);   dest = RV_T2;
                rv_mv(RV_T1, source); source = RV_T1;
            }
            /* Small blocks: unroll instead of paying for loop setup. */
            if (size <= 64) {
                uint32_t off = 0;
                for (; off + 8 <= size; off += 8) {
                    if (copy) { rv_ld(RV_A2, source, (int32_t)off); rv_sd(RV_A2, dest, (int32_t)off); }
                    else      { rv_sd(RV_ZERO, dest, (int32_t)off); }
                }
                for (; off < size;) {
                    uint32_t left = size - off;
                    unsigned width = left >= 4 ? 4 : left >= 2 ? 2 : 1;
                    uint8_t kind = width == 4 ? MEM_U32 : width == 2 ? MEM_U16 : MEM_U8;
                    if (copy) emit_rv_mem_op(false, kind, RV_A2, source, WIRE_NONE, 0, (int32_t)off);
                    emit_rv_mem_op(true, kind, copy ? RV_A2 : RV_ZERO, dest, WIRE_NONE, 0, (int32_t)off);
                    off += width;
                }
                break;
            }
            if (iters) {
                rv_mv(dst, dest);                          /* a0 = dst cursor */
                if (copy) rv_mv(src, source);              /* a1 = src cursor */
                rv_mov_imm64(cnt, iters);                   /* a2 = count */
                uint32_t lbl = cf_new_label(0);
                s_lbl_off[lbl] = s_off;
                if (copy) {
                    rv_ld(RV_T0, src, 0);                   /* ld  t0, 0(a1) */
                    rv_sd(RV_T0, dst, 0);                   /* sd  t0, 0(a0) */
                    rv_ld(RV_T0, src, 8);                   /* ld  t0, 8(a1) */
                    rv_sd(RV_T0, dst, 8);                   /* sd  t0, 8(a0) */
                    rv_addi(src, src, 16);                  /* addi a1, a1, 16 */
                } else {
                    rv_sd(RV_ZERO, dst, 0);                 /* sd  zero, 0(a0) */
                    rv_sd(RV_ZERO, dst, 8);                 /* sd  zero, 8(a0) */
                }
                rv_addi(dst, dst, 16);                      /* addi a0, a0, 16 */
                rv_addi(cnt, cnt, -1);                      /* addi a2, a2, -1 */
                rv_emit_cond_br(1u, cnt, RV_ZERO, lbl);     /* bne a2, zero, loop */
                head = iters << 4;
            }
            for (uint32_t off = 0; off < tail;) {
                uint32_t left = tail - off;
                unsigned width = left >= 8 ? 8 : left >= 4 ? 4 : left >= 2 ? 2 : 1;
                uint8_t kind = width == 8 ? MEM_I64 : width == 4 ? MEM_U32 : width == 2 ? MEM_U16 : MEM_U8;
                int32_t pos = (int32_t)(head + off);
                if (copy) emit_rv_mem_op(false, kind, RV_T0, source, WIRE_NONE, 0, pos);
                emit_rv_mem_op(true, kind, copy ? RV_T0 : RV_ZERO, dest, WIRE_NONE, 0, pos);
                off += width;
            }
            break;
        }
        case OP_MEM_LD: {
            uint32_t base = load_int_op(n->in0, RV_T0);
            uint8_t mk = MEM_AUX_KIND(n->aux);
            uint8_t sc = MEM_AUX_SCALE(n->aux);
            if (mk == MEM_F32 || mk == MEM_F64) {
                uint32_t fd = dst_fp_reg(n, RV_FT0);
                emit_rv_mem_op(false, mk, fd, base, n->in1, sc, n->imm);
                store_fp_dst(n, fd);
            } else {
                uint32_t rd = dst_int_reg(n, RV_T0);
                emit_rv_mem_op(false, mk, rd, base, n->in1, sc, n->imm);
                store_int_dst(n, rd);
            }
            break;
        }
        case OP_MEM_ST: {
            uint32_t base = load_int_op(n->in0, RV_T0);
            uint8_t mk = MEM_AUX_KIND(n->aux);
            uint8_t sc = MEM_AUX_SCALE(n->aux);
            if (mk == MEM_F32 || mk == MEM_F64) {
                uint32_t fs = load_fp_op(n->in2, RV_FT0);
                emit_rv_mem_op(true, mk, fs, base, n->in1, sc, n->imm);
            } else if (!(g_cf.nodes[n->in2].flags & FLAG_FLOAT) &&
                       g_cf.nodes[n->in2].op == OP_CONST &&
                       g_cf.consts[g_cf.nodes[n->in2].imm] == 0) {
                /* Hardware zero register x0 — 0 mov instructions! */
                emit_rv_mem_op(true, mk, RV_ZERO, base, n->in1, sc, n->imm);
            } else {
                /* Use RV_T2 for spilled store value so it never collides with RV_T0 (base/addr) or RV_T1 (idx)! */
                uint32_t rs = load_int_op(n->in2, RV_T2);
                emit_rv_mem_op(true, mk, rs, base, n->in1, sc, n->imm);
            }
            break;
        }

        /* --- Control Flow --- */
        case OP_LABEL:
            s_lbl_off[n->imm] = s_off;
            break;
        case OP_JMP_IND:
            rv_jalr(RV_ZERO, load_int_op(n->in0, RV_T0), 0);
            break;
        case OP_JMP:
            if (dens()) {
                uint32_t known = s_lbl_off[n->imm];
                if (known != 0xFFFFFFFFu) {
                    int32_t d = (int32_t)known - (int32_t)s_off;
                    if (d >= -2048 && d <= 2046) {
                        emit16(rvc_j(d));
                        break;
                    }
                }
            }
            add_fixup(RFIX_LBL_J21, (uint32_t)n->imm);
            emit32(enc_j(0, RV_ZERO));
            break;
        case OP_BRZ: case OP_BRNZ: {
            uint32_t rs = load_int_op(n->in0, RV_T0);
            rv_emit_cond_br((op == OP_BRZ) ? 0u : 1u, rs, RV_ZERO, (uint32_t)n->imm);
            break;
        }
        case OP_BR_CMP: {
            uint32_t r1 = load_int_op(n->in0, RV_T0);
            uint32_t r2 = load_int_op(n->in1, RV_T1);
            rv_emit_cmp_branch(n->aux, r1, r2, (uint32_t)n->imm);
            break;
        }
        case OP_BR_CMP_IMM: {
            uint32_t r1 = load_int_op(n->in0, RV_T0);
            int32_t imm = (int32_t)(uint16_t)n->next;
            if (imm == 0) {
                rv_emit_cmp_branch(n->aux, r1, RV_ZERO, (uint32_t)n->imm);
            } else {
                rv_mov_imm64(RV_T1, (uint64_t)(int64_t)imm);
                rv_emit_cmp_branch(n->aux, r1, RV_T1, (uint32_t)n->imm);
            }
            break;
        }
        case OP_BR_FCMP: {
            uint32_t f1 = load_fp_op(n->in0, RV_FT0);
            uint32_t f2 = load_fp_op(n->in1, RV_FT1);
            rv_emit_fcmp_val(n->aux, RV_T0, f1, f2, is_f32);
            rv_emit_cond_br(1u, RV_T0, RV_ZERO, (uint32_t)n->imm); /* bne t0, zero */
            break;
        }

        /* --- Function Calls & LP64D ABI --- */
        case OP_ARG:
            if (s_parg_cnt >= MAX_CALL_ARGS) cf_die(0, "too many arguments");
            s_pargs[s_parg_cnt++] = (RvPendingArg){n->in0, n->flags, n->aux, n->next};
            break;
        case OP_CORE_CALL: {
            uint32_t arg_stk = flush_pending_args(REG_NONE);
            if (g_cf.cli_flags & CLI_HOSTED_OBJ) {
                rv_object_addr(RV_T0, CF_OBJ_CORE, (uint32_t)n->imm);
                rv_jalr(RV_RA, RV_T0, 0);
            } else {
                add_fixup(RFIX_CORE_JAL, (uint32_t)n->imm);
                emit32(enc_j(0, RV_RA));
            }
            if (arg_stk > 0) rv_add_imm(RV_SP, RV_SP, (int32_t)arg_stk, RV_T0);
            if (is_fp) {
                uint32_t fd = dst_fp_reg(n, RV_FT0);
                rv_fmv(fd, RV_FA0, is_f32);
                store_fp_dst(n, fd);
            } else if (n->reg != REG_NONE) {
                uint32_t rd = dst_int_reg(n, RV_T0);
                rv_mv(rd, RV_A0);
                store_int_dst(n, rd);
            }
            break;
        }
        case OP_CORE_TAIL: {
            uint32_t arg_stk = flush_pending_args(REG_NONE);
            (void)arg_stk;
            add_fixup(RFIX_CORE_TAIL, (uint32_t)n->imm);
            emit32(enc_j(0, RV_ZERO));
            break;
        }
        case OP_EXTERN_CALL: {
            ExternFn *ef = &g_cf.externs[n->imm];
            /* Bare metal has no libc, but the SMP dispatcher is part of the image
             * at a fixed address: call it position-independently. */
            if (is_bm && strcmp(ef->name, "cf_run_parallel") == 0) {
                uint32_t arg_stk = flush_pending_args(REG_NONE);
                (void)arg_stk;
                /* The fixup must be registered *before* the pair it patches:
                 * add_fixup() records the current emission offset. */
                add_fixup(RFIX_BM_DISPATCH, 0);
                rv_auipc(RV_T0, 0);
                emit32(enc_i(0, RV_T0, 0, RV_T0, 0x13)); /* fixed pair */
                rv_jalr(RV_RA, RV_T0, 0);
                break;
            }
            if (is_bm) cf_die(0, "extern call '%s' not available in --bare-metal mode", ef->name);
            uint32_t arg_stk = flush_pending_args(REG_NONE);
            int nr = cf_syscall_number(n);
            if (nr >= 0) {
                rv_addi(RV_A0 + 7, RV_ZERO, nr); /* a7 */
                emit32(0x00000073u); /* ecall */
                if (cf_syscall_check_error(n)) {
                    rv_srai(RV_T0, RV_A0, 63);
                    rv_or(RV_A0, RV_A0, RV_T0);
                }
            } else {
                rv_mov_extern(RV_T0, ef);
                rv_jalr(RV_RA, RV_T0, 0);
            }
            if (arg_stk > 0) rv_add_imm(RV_SP, RV_SP, (int32_t)arg_stk, RV_T0);
            if (is_fp) {
                uint32_t fd = dst_fp_reg(n, RV_FT0);
                rv_fmv(fd, RV_FA0, is_f32);
                store_fp_dst(n, fd);
            } else if (n->reg != REG_NONE) {
                uint32_t rd = dst_int_reg(n, RV_T0);
                rv_mv(rd, RV_A0);
                store_int_dst(n, rd);
            }
            break;
        }
        case OP_CALL_IND: {
            /* Save target fn pointer into RV_T2 BEFORE flushing args into a0..a7! */
            uint32_t fn_r = load_int_op(n->in0, RV_T2);
            rv_mv(RV_T2, fn_r);
            uint32_t arg_stk = flush_pending_args(RV_T2);
            rv_jalr(RV_RA, RV_T2, 0);
            if (arg_stk > 0) rv_add_imm(RV_SP, RV_SP, (int32_t)arg_stk, RV_T0);
            if (is_fp) {
                uint32_t fd = dst_fp_reg(n, RV_FT0);
                rv_fmv(fd, RV_FA0, is_f32);
                store_fp_dst(n, fd);
            } else if (n->reg != REG_NONE) {
                uint32_t rd = dst_int_reg(n, RV_T0);
                rv_mv(rd, RV_A0);
                store_int_dst(n, rd);
            }
            break;
        }
        case OP_RET: {
            if (n->in0 != WIRE_NONE) {
                /* Operand-node FP flags back up a RET node that lacks
                 * FLAG_FLOAT (some frontends leave it unset). */
                bool op_is_fp = is_fp ||
                    ((g_cf.nodes[n->in0].flags & FLAG_FLOAT) != 0);
                bool op_is_f32 = is_f32 ||
                    ((g_cf.nodes[n->in0].flags & FLAG_F32) != 0);
                if (op_is_fp) {
                    uint32_t fs = load_fp_op(n->in0, RV_FT0);
                    rv_fmv(RV_FA0, fs, op_is_f32);
                } else {
                    uint32_t rs = load_int_op(n->in0, RV_T0);
                    rv_mv(RV_A0, rs);
                }
            }
            if (i + 1 < core->end_node) {
                add_fixup(RFIX_LBL_J21, s_epi_lbl);
                emit32(enc_j(0, RV_ZERO));
            }
            break;
        }

        /* --- Bare-Metal MMIO & CPU Intrinsics (QEMU virt M-Mode) --- */
        case OP_PEEK8: case OP_PEEK32: case OP_PEEK64: {
            uint32_t ra = load_int_op(n->in0, RV_T0);
            uint32_t rd = dst_int_reg(n, RV_T0);
            uint32_t f3 = (op == OP_PEEK8) ? 4u : (op == OP_PEEK32 ? 6u : 3u); /* lbu / lwu / ld */
            emit32(enc_i(0, ra, f3, rd, 0x03));
            emit32(0x0330000Fu); /* fence rw, rw */
            store_int_dst(n, rd);
            break;
        }
        case OP_POKE8: case OP_POKE32: case OP_POKE64: {
            uint32_t ra = load_int_op(n->in0, RV_T0);
            uint32_t rv = load_int_op(n->in1, RV_T1);
            uint32_t f3 = (op == OP_POKE8) ? 0u : (op == OP_POKE32 ? 2u : 3u); /* sb / sw / sd */
            emit32(0x0330000Fu); /* fence rw, rw */
            emit32(enc_s(0, rv, ra, f3, 0x23));
            emit32(0x0330000Fu); /* fence rw, rw */
            break;
        }
        case OP_TIMER_TICKS: {
            uint32_t rd = dst_int_reg(n, RV_T0);
            emit32((0xC01u << 20) | (2u << 12) | (rd << 7) | 0x73u); /* rdtime rd */
            store_int_dst(n, rd);
            break;
        }
        case OP_TIMER_FREQ: {
            uint32_t rd = dst_int_reg(n, RV_T0);
            rv_mov_imm64(rd, 10000000ULL); /* 10 MHz standard QEMU virt timebase */
            store_int_dst(n, rd);
            break;
        }
        case OP_ASM_FIXED:
            emit32((uint32_t)n->imm);
            break;
        case OP_COMPILER_BARRIER:
            break;
        case OP_BREAKPOINT:
            emit32(0x00100073u);
            break;
        case OP_CSR_READ: {
            uint32_t rd = dst_int_reg(n, RV_T0);
            emit32(rv_csr_word((uint32_t)n->imm, 0, 2, rd));
            store_int_dst(n, rd);
            break;
        }
        case OP_CSR_WRITE:
        case OP_CSR_SET:
        case OP_CSR_CLEAR: {
            uint32_t rs = load_int_op(n->in0, RV_T0);
            uint32_t f3 = (op == OP_CSR_WRITE) ? 1u : (op == OP_CSR_SET) ? 2u : 3u;
            emit32(rv_csr_word((uint32_t)n->imm, rs, f3, 0));
            break;
        }
        case OP_IRQ_ENABLE:
            emit32(rv_csr_word(0x300u, 8u, 6u, 0)); /* csrsi mstatus, 8 (MIE) */
            break;
        case OP_IRQ_DISABLE:
            emit32(rv_csr_word(0x300u, 8u, 7u, 0)); /* csrci mstatus, 8 */
            break;
        case OP_CTX_SWITCH:
            rv_ctx_switch(n);
            break;
        case OP_SYSCALL: {
            uint32_t nr = load_int_op(n->in0, RV_T0);
            uint32_t arg = load_int_op(n->in1, RV_T1);
            rv_mv(RV_T0, nr);
            rv_mv(RV_T1, arg);
            rv_mv(13u, RV_T0);     /* a3 = syscall number */
            rv_mv(RV_A0, RV_T1);   /* a0 = argument */
            emit32(0x00000073u);   /* ecall */
            uint32_t rd = dst_int_reg(n, RV_T0);
            rv_mv(rd, RV_A0);
            store_int_dst(n, rd);
            break;
        }
        case OP_ENTER_USER: {
            uint32_t entry = load_int_op(n->in0, RV_T0);
            uint32_t usp = load_int_op(n->in1, RV_T1);
            rv_mv(RV_T0, entry);
            rv_mv(RV_T1, usp);
            emit32(rv_csr_word(0x341u, RV_T0, 1, 0)); /* csrw mepc, t0 */
            rv_mov_imm64(RV_T2, 0x1800ULL);            /* MPP = U (clear bits) */
            emit32(rv_csr_word(0x300u, RV_T2, 3, 0));  /* csrc mstatus, t2 */
            rv_mov_imm64(RV_T2, 0x80ULL);              /* MPIE = 1 */
            emit32(rv_csr_word(0x300u, RV_T2, 2, 0));  /* csrs mstatus, t2 */
            rv_mov_imm64(RV_T2, 0x200000000ULL);       /* UXL = 2 (RV64 user) */
            emit32(rv_csr_word(0x300u, RV_T2, 2, 0));  /* csrs mstatus, t2 */
            /* Allow U-mode access via one all-memory NAPOT PMP region. */
            rv_mov_imm64(RV_T2, 0x3FFFFFFFFFFFFFFFULL);
            emit32(rv_csr_word(0x3B0u, RV_T2, 1, 0));  /* csrw pmpaddr0, t2 */
            rv_mov_imm64(RV_T2, 0x1FULL);              /* A=NAPOT, RWX */
            emit32(rv_csr_word(0x3A0u, RV_T2, 1, 0));  /* csrw pmpcfg0, t2 */
            rv_mv(RV_SP, RV_T1);                       /* user stack pointer */
            emit32(0x30200073u);                       /* mret -> U-mode */
            break;
        }
        case OP_WFI:
            emit32(0x10500073u); /* wfi */
            break;
        case OP_POWEROFF:
            /* QEMU virt SiFive Test Finisher @ 0x100000: write 0x5555 (FINISHER_PASS) */
            rv_lui(RV_T0, 0x100u);       /* t0 = 0x100000 */
            rv_lui(RV_T1, 5u);
            rv_addi(RV_T1, RV_T1, 0x555); /* t1 = 0x5555 */
            emit32(enc_s(0, RV_T1, RV_T0, 2, 0x23)); /* sw t1, 0(t0) */
            emit32(0x10500073u); /* wfi fallback */
            break;
        default:
            /* 128-bit SIMD (OP_V*) is never synthesized for the RV64IMAFD baseline and port
             * I/O (OP_INB/OP_OUTB/OP_OUTW) is x86-only, so reaching here means the netlist
             * asked for an op this backend cannot encode. Fail loudly: a silent no-op would
             * miscompile without any diagnostic. */
            cf_die(0, "RV64 backend: unsupported opcode %u in core '%s'",
                   (unsigned)op, core->name);
        }
    }

    /* ---- Epilogue ---- */
    s_lbl_off[s_epi_lbl] = s_off;

    if (!rv_frameless) {
        for (int p = 0; p < s_fp_saved; p++) {
            rv_sp_fld(RV_FP_PIN[p], s_fp_save_base + (uint32_t)p * 8u);
        }
        for (int p = 0; p < s_int_saved; p++) {
            rv_sp_ld(RV_INT_PIN[p], s_gpr_save_base + (uint32_t)p * 8u);
        }
        if (core->dynamic_stack) rv_mv(RV_SP, RV_S0);
        rv_ld(RV_RA, RV_SP, 0);
        rv_ld(RV_S0, RV_SP, 8);
        rv_add_imm(RV_SP, RV_SP, (int32_t)s_frame_size, RV_T0);
    }
    if (core->is_interrupt) rv_if_restore();
    else rv_jalr(RV_ZERO, RV_RA, 0); /* ret */
}

static void patch_rv_pair(uint32_t offset, int32_t delta) {
    uint32_t lo = (uint32_t)delta & 0xFFFu;
    uint32_t hi = (((uint32_t)delta + 0x800u) >> 12) & 0xFFFFFu;
    uint32_t words[2];
    memcpy(words, g_cf.jit_buf + offset, sizeof(words));
    words[0] = (words[0] & 0xFFFu) | (hi << 12);
    words[1] = (words[1] & 0xFFFFFu) | (lo << 20);
    memcpy(g_cf.jit_buf + offset, words, sizeof(words));
}

static uint32_t emit_rv_pool(void) {
    if (!s_pool_cnt) return 0;
    while (s_off & 7u) {
        if (dens()) emit16(rvc_nop());
        else emit32(0x00000013u);
    }
    uint32_t base = s_off, size = s_pool_cnt * 8u;
    if (s_off + size > s_end) cf_die(0, "RV64 literal pool buffer overflow");
    memcpy(g_cf.jit_buf + s_off, s_pool, size);
    s_off += size;
    s_pool_cnt = 0;
    return base;
}

void cf_bitstream_emit_rv64(void) {
    /* In link mode each TU is appended at its own slab offset. */
    s_off      = cf_link_active() ? g_cf.jit_base_off : 0;
    s_end      = cf_jit_capacity();
    s_fix_cnt  = 0;
    s_pool_cnt = 0;
    memset(s_lbl_off, 0xFF, sizeof(s_lbl_off));
    cf_object_reset_refs();

    bool object = (g_cf.cli_flags & CLI_HOSTED_OBJ) != 0;
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        if (!g_cf.cores[c].is_defined) continue;
        if (object) {
            while (s_off & 7u) {
                if (dens()) emit16(rvc_nop());
                else emit32(0x00000013u);
            }
        }
        uint32_t first = s_fix_cnt;
        emit_one_core_rv64(&g_cf.cores[c]);
        if (object && s_pool_cnt) {
            uint32_t base = emit_rv_pool(), next = first;
            for (uint32_t i = first; i < s_fix_cnt; i++) {
                const RvFixup *fixup = &s_fixups[i];
                if (fixup->kind == RFIX_POOL_LD || fixup->kind == RFIX_POOL_I32_FLW) {
                    uint32_t target = base + fixup->target_id * 8u;
                    patch_rv_pair(fixup->patch_off, (int32_t)target - (int32_t)fixup->patch_off);
                } else {
                    s_fixups[next++] = *fixup;
                }
            }
            s_fix_cnt = next;
        }
    }

    /* Emit 8-byte aligned PC-relative constant/FP pool right after executable code */
    uint32_t pool_base = emit_rv_pool();

    /* Patch all forward branches, calls, and PC-relative literal pool pairs */
    for (uint32_t i = 0; i < s_fix_cnt; i++) {
        uint32_t poff = s_fixups[i].patch_off;
        uint32_t kind = s_fixups[i].kind;
        uint32_t tid  = s_fixups[i].target_id;
        uint32_t target = 0;

        switch (kind) {
        case RFIX_LBL_B13:
        case RFIX_LBL_PCREL:
        case RFIX_LBL_J21:     target = s_lbl_off[tid]; break;
        case RFIX_CORE_JAL:
        case RFIX_CORE_PCREL:  target = g_cf.cores[tid].jit_offset; break;
        case RFIX_BM_DISPATCH:
            /* image-relative: the dispatcher sits before the code base */
            target = (uint32_t)(int32_t)(BM_RV64_DISPATCH - BM_RV64_CODE_BASE);
            break;
        case RFIX_CORE_TAIL:   target = g_cf.cores[tid].body_offset; break;
        case RFIX_POOL_LD:
        case RFIX_POOL_I32_FLW: target = pool_base + tid * 8u; break;
        }

        int32_t delta = (int32_t)target - (int32_t)poff;

        if (kind == RFIX_LBL_B13) {
            if (delta < -4096 || delta > 4094) {
                cf_die(0, "RV64 B-type branch offset out of range (%d)", delta);
            }
            uint32_t insn = 0;
            memcpy(&insn, g_cf.jit_buf + poff, 4);
            uint32_t rs1 = (insn >> 15) & 31u;
            uint32_t rs2 = (insn >> 20) & 31u;
            uint32_t f3  = (insn >> 12) & 7u;
            insn = enc_b(delta, rs2, rs1, f3);
            memcpy(g_cf.jit_buf + poff, &insn, 4);
        } else if (kind == RFIX_LBL_J21 || kind == RFIX_CORE_JAL || kind == RFIX_CORE_TAIL) {
            if (delta < -1048576 || delta > 1048574) {
                cf_die(0, "RV64 JAL offset out of range (%d)", delta);
            }
            uint32_t insn = 0;
            memcpy(&insn, g_cf.jit_buf + poff, 4);
            uint32_t rd = (insn >> 7) & 31u;
            insn = enc_j(delta, rd);
            memcpy(g_cf.jit_buf + poff, &insn, 4);
        } else {
            /* AUIPC + I-type (ADDI / LD / FLD / FLW): +/-2 GB PC-relative */
            patch_rv_pair(poff, delta);
        }
    }

    g_cf.jit_len = s_off;
}

uint32_t cf_rv64_label_offset(uint32_t id) {
    return id < MAX_LABELS ? s_lbl_off[id] : 0;
}
