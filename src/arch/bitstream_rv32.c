/* ============================================================================
 * CFabric - RISC-V 32-bit (RV32IMAFD / ILP32D) Bitstream Emitter
 *
 * A separate spill-all emitter (like ARM32/PDP-11): every wire lives in a
 * frame slot, so there is no register allocation and no liveness pressure.
 * The frame pointer is s0, slots hang below it at 8-byte spacing (a double
 * needs a full 8-byte home), and local memory (wide 64-bit objects, VLAs,
 * va_list storage) sits below the slots.
 *
 * Calling convention: the RISC-V ILP32D psABI - a0-a7 arguments (a 64-bit
 * integer takes an even-aligned register pair), fa0-fa7 floating point,
 * a0/a1 and fa0 results, s0-s11 callee saved, sp 16-byte aligned at calls.
 *
 * 64-bit integers on this 32-bit target are handles to 8-byte objects lowered
 * by the C frontend (see ty_is_wide_int); the emitter only widens at ABI
 * boundaries (arguments, returns, call results) and for memory copies.
 * ============================================================================ */
#include "cfabric_ir.h"
#include "object.h"
#include "rv64_enc.h"

#include <string.h>

/* Physical RISC-V register numbers */
#define RV_ZERO 0u
#define RV_RA   1u
#define RV_SP   2u
#define RV_T0   5u
#define RV_T1   6u
#define RV_T2   7u
#define RV_S0   8u   /* frame pointer */
#define RV_A0  10u
#define RV_A1  (RV_A0 + 1u)
#define RV_A2  (RV_A0 + 2u)
#define RV_A3  (RV_A0 + 3u)
#define RV_T3  28u
#define RV_T4  29u
#define RV_T5  30u

/* FP scratch and argument registers */
#define RV_FT0  0u
#define RV_FT1  1u
#define RV_FT2  2u
#define RV_FA0 10u

enum Rv32FixKind {
    RFIX_BRANCH = CF_RV32_FIX_BRANCH,  /* B-type conditional branch, target is a label id */
    RFIX_JMP = CF_RV32_FIX_JMP,        /* J-type unconditional jump, target is a label id */
    RFIX_CORE_CALL = CF_RV32_FIX_CORE_CALL,  /* JAL ra to a core */
    RFIX_STR = CF_RV32_FIX_STR,        /* LUI+ADDI -> string pool */
    RFIX_GLOB = CF_RV32_FIX_GLOB,      /* LUI+ADDI -> data arena */
    RFIX_CORE_ADDR = CF_RV32_FIX_CORE_ADDR,  /* LUI+ADDI -> a core's code */
    RFIX_LABEL_ADDR = CF_RV32_FIX_LABEL_ADDR, /* LUI+ADDI -> a code label (per core) */
    RFIX_SWITCH_ENTRY = CF_RV32_FIX_SWITCH_ENTRY, /* jump-table word: label - pair address */
    RFIX_EXTERN_CALL = CF_RV32_FIX_EXTERN_CALL,   /* JAL ra to an extern symbol (object mode) */
    RFIX_OBJ_EXTERN = CF_RV32_FIX_OBJ_EXTERN,
    RFIX_OBJ_TLS = CF_RV32_FIX_OBJ_TLS
};

typedef struct {
    uint32_t off;
    uint32_t target;
    uint32_t extra;
    uint8_t  kind;
} Rv32Fixup;

typedef struct {
    uint16_t wire;
    uint8_t  wide; /* integer-register pair, including variadic doubles */
    uint8_t  fp;
    uint8_t  f32;
} Rv32Arg;

static uint8_t  *s_buf;
static uint32_t  s_off;
static uint32_t  s_cap;
static uint32_t  s_lbl[MAX_LABELS];
static uint32_t  s_all_lbl[MAX_LABELS];
static Rv32Fixup s_fix[MAX_FIXUPS];
static uint32_t  s_fix_cnt;
static Rv32Arg   s_args[MAX_CALL_ARGS];
static uint32_t  s_argc;
static uint32_t  s_frame_bytes;
static uint32_t  s_save_bytes;   /* callee-saved registers stashed above the slots */
static int       s_saved_count;
static uint8_t   s_saved_regs[11];
static uint32_t  s_gpr_span;
static int       s_fp_saved;
static uint8_t   s_fp_saved_regs[12];

/* ---- base encoders ------------------------------------------------------- */

static void emit32(uint32_t insn) {
    if (cf_rv32_integer()) {
        switch (insn & 0x7fu) {
        case 0x07: case 0x27: case 0x43: case 0x47: case 0x4b: case 0x4f: case 0x53:
            cf_die(0, "RV32IMC/IMAC: floating-point lowering requires F/D extensions");
            break;
        case 0x2f:
            if (g_cf.target_cpu == CF_CPU_RV32IMC)
                cf_die(0, "RV32IMC: atomic instruction requires the A extension");
            break;
        }
    }
    if (s_off + 4u > s_cap) cf_die(0, "RV32 JIT buffer overflow");
    memcpy(s_buf + s_off, &insn, 4);
    s_off += 4u;
}

/* --density: emit a 16-bit RVC instruction.  The encoders in rv64_enc.c are
 * shared with RV64; only the RV32-valid subset is used here (no c.ld/c.sd,
 * shift amounts 1..31).  Control flow stays 32-bit so fixup patching never
 * has to know an instruction's width. */
static inline bool dens(void) { return (g_cf.cli_flags & CLI_DENSITY) != 0; }

/* -c: the linker owns section placement, so cross-section references become
 * relocations instead of PC-relative deltas. */
static bool obj_mode(void) { return (g_cf.cli_flags & CLI_HOSTED_OBJ) != 0; }

static void emit16(uint16_t insn) {
    if (s_off + 2u > s_cap) cf_die(0, "RV32 JIT buffer overflow");
    memcpy(s_buf + s_off, &insn, 2);
    s_off += 2u;
}
static inline bool rvc_low(uint32_t r) { return r >= 8u && r <= 15u; }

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
    return (((u >> 5) & 0x7Fu) << 25) | (rs2 << 20) | (rs1 << 15) | (f3 << 12) |
           ((u & 0x1Fu) << 7) | op;
}
static inline uint32_t enc_b(int32_t off, uint32_t rs2, uint32_t rs1, uint32_t f3) {
    uint32_t u = (uint32_t)off;
    return (((u >> 12) & 1u) << 31) | (((u >> 5) & 0x3Fu) << 25) | (rs2 << 20) |
           (rs1 << 15) | (f3 << 12) | (((u >> 1) & 0xFu) << 8) |
           (((u >> 11) & 1u) << 7) | 0x63u;
}
static inline uint32_t enc_u(uint32_t imm20, uint32_t rd, uint32_t op) {
    return ((imm20 & 0xFFFFFu) << 12) | (rd << 7) | op;
}
static inline uint32_t enc_j(int32_t off, uint32_t rd) {
    uint32_t u = (uint32_t)off;
    return (((u >> 20) & 1u) << 31) | (((u >> 1) & 0x3FFu) << 21) |
           (((u >> 11) & 1u) << 20) | (((u >> 12) & 0xFFu) << 12) | (rd << 7) | 0x6Fu;
}
/* FP arithmetic: fmt 0 = .s, 1 = .d (bit 25). */
static inline uint32_t enc_fp(uint32_t f7, uint32_t rs2, uint32_t rs1,
                              uint32_t rm, uint32_t rd) {
    return (f7 << 25) | (rs2 << 20) | (rs1 << 15) | (rm << 12) | (rd << 7) | 0x53u;
}
static inline uint32_t enc_fma(uint32_t op, uint32_t fmt, uint32_t rs3,
                               uint32_t rs2, uint32_t rs1, uint32_t rm, uint32_t rd) {
    return (rs3 << 27) | (fmt << 25) | (rs2 << 20) | (rs1 << 15) | (rm << 12) |
           (rd << 7) | op;
}

/* ---- integer instructions ------------------------------------------------ */

static void rv_add(uint32_t rd, uint32_t r1, uint32_t r2) {
    if (dens() && rd == r1 && rd != 0 && r2 != 0) { emit16(rvc_add(rd, r2)); return; }
    emit32(enc_r(0x00, r2, r1, 0, rd, 0x33));
}
static void rv_sub(uint32_t rd, uint32_t r1, uint32_t r2) {
    if (dens() && rd == r1 && rvc_low(rd) && rvc_low(r2)) { emit16(rvc_sub(rd, r2)); return; }
    emit32(enc_r(0x20, r2, r1, 0, rd, 0x33));
}
static void rv_and(uint32_t rd, uint32_t r1, uint32_t r2) {
    if (dens() && rd == r1 && rvc_low(rd) && rvc_low(r2)) { emit16(rvc_and(rd, r2)); return; }
    emit32(enc_r(0x00, r2, r1, 7, rd, 0x33));
}
static void rv_or(uint32_t rd, uint32_t r1, uint32_t r2) {
    if (dens() && rd == r1 && rvc_low(rd) && rvc_low(r2)) { emit16(rvc_or(rd, r2)); return; }
    emit32(enc_r(0x00, r2, r1, 6, rd, 0x33));
}
static void rv_xor(uint32_t rd, uint32_t r1, uint32_t r2) {
    if (dens() && rd == r1 && rvc_low(rd) && rvc_low(r2)) { emit16(rvc_xor(rd, r2)); return; }
    emit32(enc_r(0x00, r2, r1, 4, rd, 0x33));
}
static void rv_sll(uint32_t rd, uint32_t r1, uint32_t r2)  { emit32(enc_r(0x00, r2, r1, 1, rd, 0x33)); }
static void rv_srl(uint32_t rd, uint32_t r1, uint32_t r2)  { emit32(enc_r(0x00, r2, r1, 5, rd, 0x33)); }
static void rv_sra(uint32_t rd, uint32_t r1, uint32_t r2)  { emit32(enc_r(0x20, r2, r1, 5, rd, 0x33)); }
static void rv_slt(uint32_t rd, uint32_t r1, uint32_t r2)  { emit32(enc_r(0x00, r2, r1, 2, rd, 0x33)); }
static void rv_sltu(uint32_t rd, uint32_t r1, uint32_t r2) { emit32(enc_r(0x00, r2, r1, 3, rd, 0x33)); }
static void rv_mul(uint32_t rd, uint32_t r1, uint32_t r2)  { emit32(enc_r(0x01, r2, r1, 0, rd, 0x33)); }
static void rv_mulh(uint32_t rd, uint32_t r1, uint32_t r2) { emit32(enc_r(0x01, r2, r1, 1, rd, 0x33)); }
static void rv_mulhu(uint32_t rd, uint32_t r1, uint32_t r2){ emit32(enc_r(0x01, r2, r1, 3, rd, 0x33)); }
static void rv_div(uint32_t rd, uint32_t r1, uint32_t r2)  { emit32(enc_r(0x01, r2, r1, 4, rd, 0x33)); }
static void rv_divu(uint32_t rd, uint32_t r1, uint32_t r2) { emit32(enc_r(0x01, r2, r1, 5, rd, 0x33)); }
static void rv_rem(uint32_t rd, uint32_t r1, uint32_t r2)  { emit32(enc_r(0x01, r2, r1, 6, rd, 0x33)); }
static void rv_remu(uint32_t rd, uint32_t r1, uint32_t r2) { emit32(enc_r(0x01, r2, r1, 7, rd, 0x33)); }

static void rv_addi(uint32_t rd, uint32_t r1, int32_t imm) {
    if (dens()) {
        if (rd == r1 && rd != 0 && imm >= -32 && imm <= 31 && imm != 0) {
            emit16(rvc_addi(rd, imm)); return;
        }
        if (r1 == RV_ZERO && rd != 0 && imm >= -32 && imm <= 31) {
            emit16(rvc_li(rd, imm)); return;
        }
        if (rd == RV_SP && r1 == RV_SP && imm != 0 && (imm & 15) == 0 &&
            imm >= -512 && imm <= 496) {
            emit16(rvc_addi16sp(imm)); return;
        }
    }
    emit32(enc_i(imm, r1, 0, rd, 0x13));
}
static void rv_andi(uint32_t rd, uint32_t r1, int32_t imm) { emit32(enc_i(imm, r1, 7, rd, 0x13)); }
static void rv_xori(uint32_t rd, uint32_t r1, int32_t imm) { emit32(enc_i(imm, r1, 4, rd, 0x13)); }
static void rv_sltiu(uint32_t rd, uint32_t r1, int32_t imm){ emit32(enc_i(imm, r1, 3, rd, 0x13)); }
static void rv_slli(uint32_t rd, uint32_t r1, uint32_t sh) {
    sh &= 31u;
    if (dens() && rd == r1 && rd != 0 && sh != 0) { emit16(rvc_slli(rd, sh)); return; }
    emit32(enc_i((int32_t)sh, r1, 1, rd, 0x13));
}
static void rv_srli(uint32_t rd, uint32_t r1, uint32_t sh) {
    sh &= 31u;
    if (dens() && rd == r1 && rvc_low(rd) && sh != 0) { emit16(rvc_srli(rd, sh)); return; }
    emit32(enc_i((int32_t)sh, r1, 5, rd, 0x13));
}
static void rv_srai(uint32_t rd, uint32_t r1, uint32_t sh) {
    sh &= 31u;
    if (dens() && rd == r1 && rvc_low(rd) && sh != 0) { emit16(rvc_srai(rd, sh)); return; }
    emit32(enc_i(0x400 | (int32_t)sh, r1, 5, rd, 0x13));
}
static void rv_lui(uint32_t rd, uint32_t imm20)            { emit32(enc_u(imm20, rd, 0x37)); }
static void rv_auipc(uint32_t rd, uint32_t imm20)          { emit32(enc_u(imm20, rd, 0x17)); }

static void rv_lw(uint32_t rd, uint32_t r1, int32_t off) {
    if (dens() && (off & 3) == 0 && off >= 0) {
        if (r1 == RV_SP && rd != 0 && off <= 252) { emit16(rvc_lwsp(rd, (uint32_t)off)); return; }
        if (rvc_low(rd) && rvc_low(r1) && off <= 124) { emit16(rvc_lw(rd, r1, (uint32_t)off)); return; }
    }
    emit32(enc_i(off, r1, 2, rd, 0x03));
}
static void rv_lb(uint32_t rd, uint32_t r1, int32_t off)  { emit32(enc_i(off, r1, 0, rd, 0x03)); }
static void rv_lbu(uint32_t rd, uint32_t r1, int32_t off) { emit32(enc_i(off, r1, 4, rd, 0x03)); }
static void rv_lh(uint32_t rd, uint32_t r1, int32_t off)  { emit32(enc_i(off, r1, 1, rd, 0x03)); }
static void rv_lhu(uint32_t rd, uint32_t r1, int32_t off) { emit32(enc_i(off, r1, 5, rd, 0x03)); }
static void rv_sw(uint32_t r2, uint32_t r1, int32_t off) {
    if (dens() && (off & 3) == 0 && off >= 0) {
        if (r1 == RV_SP && off <= 252) { emit16(rvc_swsp(r2, (uint32_t)off)); return; }
        if (rvc_low(r2) && rvc_low(r1) && off <= 124) { emit16(rvc_sw(r2, r1, (uint32_t)off)); return; }
    }
    emit32(enc_s(off, r2, r1, 2, 0x23));
}
static void rv_sb(uint32_t r2, uint32_t r1, int32_t off)  { emit32(enc_s(off, r2, r1, 0, 0x23)); }
static void rv_sh(uint32_t r2, uint32_t r1, int32_t off)  { emit32(enc_s(off, r2, r1, 1, 0x23)); }

static void rv_jal(uint32_t rd, int32_t off)              { emit32(enc_j(off, rd)); }
static void rv_jalr(uint32_t rd, uint32_t r1, int32_t off){ emit32(enc_i(off, r1, 0, rd, 0x67)); }
static void rv_bne(uint32_t r1, uint32_t r2, int32_t off) { emit32(enc_b(off, r2, r1, 1)); }
static void rv_mv(uint32_t rd, uint32_t rs) {
    if (rd == rs) return;
    if (dens() && rd != 0 && rs != 0) { emit16(rvc_mv(rd, rs)); return; }
    rv_addi(rd, rs, 0);
}
static void rv_ret(void) {
    if (dens()) { emit16(rvc_jr(RV_RA)); return; }
    rv_jalr(RV_ZERO, RV_RA, 0);
}
static void rv_wfi(void) { emit32(0x10500073u); }

/* ---- FP instructions ----------------------------------------------------- */

static void fp_flw(uint32_t fd, uint32_t r1, int32_t off) { emit32(enc_i(off, r1, 2, fd, 0x07)); }
static void fp_fsw(uint32_t fs, uint32_t r1, int32_t off) { emit32(enc_s(off, fs, r1, 2, 0x27)); }
static void fp_fld(uint32_t fd, uint32_t r1, int32_t off) { emit32(enc_i(off, r1, 3, fd, 0x07)); }
static void fp_fsd(uint32_t fs, uint32_t r1, int32_t off) { emit32(enc_s(off, fs, r1, 3, 0x27)); }
static void fp_fmv_wx(uint32_t fd, uint32_t rs)  { emit32(enc_fp(0x78, 0, rs, 0, fd)); }
/* FMV.S/D is FSGNJ.S/D with both sources equal (a plain register move); the
 * FCVT encodings used to be here and silently converted instead. */
static void fp_fmv_s(uint32_t fd, uint32_t fs)   { emit32(enc_fp(0x10, fs, fs, 0, fd)); }
static void fp_fmv_d(uint32_t fd, uint32_t fs)   { emit32(enc_fp(0x11, fs, fs, 0, fd)); }
static void fp_arith(uint32_t f7, uint32_t fd, uint32_t f1, uint32_t f2) {
    emit32(enc_fp(f7, f2, f1, 0, fd));
}
static void fp_fneg(uint32_t fd, uint32_t fs, bool dbl) { emit32(enc_fp(dbl ? 0x11 : 0x10, fs, fs, 1, fd)); }
static void fp_fabs(uint32_t fd, uint32_t fs, bool dbl) { emit32(enc_fp(dbl ? 0x11 : 0x10, fs, fs, 2, fd)); }
static void fp_fsqrt(uint32_t fd, uint32_t fs, bool dbl) { emit32(enc_fp(dbl ? 0x2D : 0x2C, 0, fs, 0, fd)); }
static void fp_fcvt_w(uint32_t rd, uint32_t fs, bool dbl, bool uns, bool rtz) {
    uint32_t f7 = (dbl ? 0x61u : 0x60u);
    emit32(enc_fp(f7, uns ? 1u : 0u, fs, rtz ? 1u : 0u, rd));
}
static void fp_fcvt_from_w(uint32_t fd, uint32_t rs, bool dbl, bool uns) {
    uint32_t f7 = (dbl ? 0x69u : 0x68u);
    emit32(enc_fp(f7, uns ? 1u : 0u, rs, 0, fd));
}
static void fp_cmp(uint32_t rd, uint32_t f1, uint32_t f2, uint32_t f3, bool dbl) {
    emit32(enc_fp(dbl ? 0x51u : 0x50u, f2, f1, f3, rd));
}
static void fp_fmin(uint32_t fd, uint32_t f1, uint32_t f2, bool dbl) {
    emit32(enc_fp(dbl ? 0x15u : 0x14u, f2, f1, 0, fd));
}
static void fp_fmax(uint32_t fd, uint32_t f1, uint32_t f2, bool dbl) {
    emit32(enc_fp(dbl ? 0x15u : 0x14u, f2, f1, 1, fd));
}
static void fp_cvt_s_d(uint32_t fd, uint32_t fs) { emit32(enc_fp(0x20, 1, fs, 0, fd)); }
static void fp_cvt_d_s(uint32_t fd, uint32_t fs) { emit32(enc_fp(0x21, 0, fs, 0, fd)); }

/* ---- pseudo-instructions ------------------------------------------------- */

/* Materialise a 32-bit constant. */
static void li32(uint32_t rd, uint32_t val) {
    int32_t s = (int32_t)val;
    if (s >= -2048 && s <= 2047) { rv_addi(rd, RV_ZERO, s); return; }
    uint32_t hi = (uint32_t)((val + 0x800u) >> 12);
    int32_t lo = (int32_t)(val - (hi << 12));
    rv_lui(rd, hi & 0xFFFFFu);
    if (lo) rv_addi(rd, rd, lo);
}

/* rd = rs + imm, using `scratch` when imm does not fit the 12-bit field. */
static void add_imm32(uint32_t rd, uint32_t rs, int32_t imm, uint32_t scratch) {
    if (imm == 0) { rv_mv(rd, rs); return; }
    if (imm >= -2048 && imm <= 2047) { rv_addi(rd, rs, imm); return; }
    li32(scratch, (uint32_t)imm);
    rv_add(rd, rs, scratch);
}

/* s0-relative word load/store with a scratch fallback for large offsets. */
static void lw_at(uint32_t rd, int32_t off) {
    if (off >= -2048 && off <= 2047) { rv_lw(rd, RV_S0, off); return; }
    li32(RV_T0, (uint32_t)off);
    rv_add(RV_T0, RV_S0, RV_T0);
    rv_lw(rd, RV_T0, 0);
}
static void sw_at(uint32_t rs, int32_t off) {
    if (off >= -2048 && off <= 2047) { rv_sw(rs, RV_S0, off); return; }
    li32(RV_T0, (uint32_t)off);
    rv_add(RV_T0, RV_S0, RV_T0);
    rv_sw(rs, RV_T0, 0);
}

/* One 8-byte slot per spilled wire: a double needs a full home and an
 * integer simply leaves the upper word unused (same model as ARM32). */
static int32_t slot_disp(uint16_t slot) { return -(int32_t)(slot + 2u) * 8 - (int32_t)s_save_bytes; }

static uint16_t expr_slot(const IPCore *core, uint16_t node_id) {
    return (uint16_t)(core->num_extra_flops + g_cf.nodes[node_id].next);
}

static void load_slot(uint32_t rd, uint16_t slot) { lw_at(rd, slot_disp(slot)); }
static void store_slot(uint16_t slot, uint32_t rs) { sw_at(rs, slot_disp(slot)); }

/* A wire (or Flip-Flop) either lives in a callee-saved register chosen by PnR
 * or in a frame slot; these helpers hide the difference. */
static bool reg_home(uint8_t r) { return r < 32u; }

static void load_wire(const IPCore *core, uint32_t rd, uint16_t id) {
    const Node *w = &g_cf.nodes[id];
    /* Rematerialised constants are never stored: rebuild the immediate here. */
    if (g_cf_remat[id] && w->op == OP_CONST) { li32(rd, (uint32_t)g_cf.consts[w->imm]); return; }
    if (reg_home(w->reg)) { if (w->reg != rd) rv_addi(rd, w->reg, 0); }
    else load_slot(rd, expr_slot(core, id));
}
static void store_wire(const IPCore *core, uint16_t id, uint32_t rs) {
    const Node *w = &g_cf.nodes[id];
    if (reg_home(w->reg)) { if (w->reg != rs) rv_addi(w->reg, rs, 0); }
    else store_slot(expr_slot(core, id), rs);
}
static void load_local(uint32_t rd, const FlopSlot *f) {
    if (reg_home(f->phys)) { if (f->phys != rd) rv_addi(rd, f->phys, 0); }
    else load_slot(rd, f->spill_idx);
}
static void store_local(const FlopSlot *f, uint32_t rs) {
    if (reg_home(f->phys)) { if (f->phys != rs) rv_addi(f->phys, rs, 0); }
    else store_slot(f->spill_idx, rs);
}

static void fp_load(uint32_t fd, uint16_t slot, bool f32) {
    int32_t d = slot_disp(slot);
    uint32_t base = RV_S0;
    if (d < -2048 || d > 2047) {
        li32(RV_T0, (uint32_t)d);
        rv_add(RV_T0, RV_S0, RV_T0);
        base = RV_T0;
        d = 0;
    }
    if (f32) fp_flw(fd, base, d);
    else     fp_fld(fd, base, d);
}
static void fp_store(uint16_t slot, uint32_t fs, bool f32) {
    int32_t d = slot_disp(slot);
    uint32_t base = RV_S0;
    if (d < -2048 || d > 2047) {
        li32(RV_T0, (uint32_t)d);
        rv_add(RV_T0, RV_S0, RV_T0);
        base = RV_T0;
        d = 0;
    }
    if (f32) fp_fsw(fs, base, d);
    else     fp_fsd(fs, base, d);
}
static void fp_load_wire(const IPCore *core, uint32_t fd, uint16_t id, bool f32) {
    const Node *w = &g_cf.nodes[id];
    if (REG_IS_FP(w->reg)) {
        uint32_t r = REG_FP_NUM(w->reg);
        if (r != fd) { if (f32) fp_fmv_s(fd, r); else fp_fmv_d(fd, r); }
    } else fp_load(fd, expr_slot(core, id), f32);
}
static void fp_store_wire(const IPCore *core, uint16_t id, uint32_t fs, bool f32) {
    const Node *w = &g_cf.nodes[id];
    if (REG_IS_FP(w->reg)) {
        uint32_t r = REG_FP_NUM(w->reg);
        if (r != fs) { if (f32) fp_fmv_s(r, fs); else fp_fmv_d(r, fs); }
    } else fp_store(expr_slot(core, id), fs, f32);
}
static void fp_load_local(uint32_t fd, const FlopSlot *f, bool f32) {
    if (REG_IS_FP(f->phys)) {
        uint32_t r = REG_FP_NUM(f->phys);
        if (r != fd) { if (f32) fp_fmv_s(fd, r); else fp_fmv_d(fd, r); }
    } else fp_load(fd, f->spill_idx, f32);
}
static void fp_store_local(const FlopSlot *f, uint32_t fs, bool f32) {
    if (REG_IS_FP(f->phys)) {
        uint32_t r = REG_FP_NUM(f->phys);
        if (r != fs) { if (f32) fp_fmv_s(r, fs); else fp_fmv_d(r, fs); }
    } else fp_store(f->spill_idx, fs, f32);
}

/* ---- fixups -------------------------------------------------------------- */

static void add_fixup(uint8_t kind, uint32_t off, uint32_t target) {
    if (s_fix_cnt >= MAX_FIXUPS) cf_die(0, "RV32 fixup table overflow");
    s_fix[s_fix_cnt++] = (Rv32Fixup){off, target, 0, kind};
}
static void add_fixup_extra(uint8_t kind, uint32_t off, uint32_t target, uint32_t extra) {
    if (s_fix_cnt >= MAX_FIXUPS) cf_die(0, "RV32 fixup table overflow");
    s_fix[s_fix_cnt++] = (Rv32Fixup){off, target, extra, kind};
}

/* Materialise the address of `target` in rd: auipc rd, 0 ; addi rd, rd, 0,
 * patched to a PC-relative delta (position independent within the image). */
static void emit_pc_addr(uint8_t kind, uint32_t target, uint32_t rd) {
    add_fixup(kind, s_off, target);
    if (obj_mode()) {
        /* lui rd, %hi(sym) ; addi rd, rd, %lo(sym) - relocated by the linker. */
        rv_lui(rd, 0);
        rv_addi(rd, rd, 0);
        return;
    }
    rv_auipc(rd, 0);
    rv_addi(rd, rd, 0);
}

/* Apply an AUIPC+ADDI pair at `off` for the absolute target. */
static void patch_pcrel(uint32_t off, uint32_t target) {
    int32_t delta = (int32_t)target - (int32_t)off;
    uint32_t hi = ((uint32_t)delta + 0x800u) >> 12;
    int32_t  lo = delta - (int32_t)(hi << 12);
    uint32_t w0, w1;
    memcpy(&w0, s_buf + off, 4);
    memcpy(&w1, s_buf + off + 4, 4);
    w0 = (w0 & 0x00000FFFu) | (hi << 12);
    w1 = (w1 & 0x000FFFFFu) | (((uint32_t)lo & 0xFFFu) << 20);
    memcpy(s_buf + off, &w0, 4);
    memcpy(s_buf + off + 4, &w1, 4);
}

static uint32_t branch_placeholder(uint32_t f3, uint32_t r1, uint32_t r2) {
    uint32_t at = s_off;
    emit32(enc_b(0, r2, r1, f3));
    return at;
}
static void patch_b(uint32_t at, uint32_t target) {
    uint32_t old;
    memcpy(&old, s_buf + at, 4);
    uint32_t rs1 = (old >> 15) & 0x1Fu;
    uint32_t rs2 = (old >> 20) & 0x1Fu;
    uint32_t f3  = (old >> 12) & 7u;
    uint32_t w = enc_b((int32_t)target - (int32_t)at, rs2, rs1, f3);
    memcpy(s_buf + at, &w, 4);
}

/* ---- memory address computation ----------------------------------------- */

static void emit_mem_addr(const IPCore *core, const Node *n) {
    load_wire(core, RV_A0, n->in0);
    if (n->in1 != 0xffffu) {
        load_wire(core, RV_A1, n->in1);
        uint8_t sc = (uint8_t)((n->aux >> 4) & 3u);
        if (sc > 0u) rv_slli(RV_A1, RV_A1, sc);
        rv_add(RV_A0, RV_A0, RV_A1);
    }
    if (n->imm != 0) add_imm32(RV_A0, RV_A0, (int32_t)n->imm, RV_T0);
}

/* ---- machine-trap wrapper (__attribute__((interrupt))) ------------------ */

#define RV32_IF_MEPC    128
#define RV32_IF_MSTATUS 132
#define RV32_IF_MCAUSE  136
#define RV32_IF_MTVAL   140
#define RV32_IF_SIZE    144

static int s_core_interrupt;

static inline uint32_t rv32_csr_word(uint32_t csr, uint32_t rs1, uint32_t f3, uint32_t rd) {
    return (csr << 20) | (rs1 << 15) | (f3 << 12) | (rd << 7) | 0x73u;
}

static void rv32_if_save(void) {
    rv_addi(RV_SP, RV_SP, -(int32_t)RV32_IF_SIZE);
    rv_sw(RV_RA, RV_SP, 4);
    rv_sw(3, RV_SP, 12);
    rv_sw(4, RV_SP, 16);
    rv_sw(RV_T0, RV_SP, 20);
    rv_addi(RV_T0, RV_SP, (int32_t)RV32_IF_SIZE);
    rv_sw(RV_T0, RV_SP, 8); /* original sp */
    for (uint32_t r = 6; r <= 31; r++)
        rv_sw(r, RV_SP, (int32_t)(r * 4u));
    emit32(rv32_csr_word(0x341u, 0, 2, RV_T0)); rv_sw(RV_T0, RV_SP, RV32_IF_MEPC);
    emit32(rv32_csr_word(0x300u, 0, 2, RV_T0)); rv_sw(RV_T0, RV_SP, RV32_IF_MSTATUS);
    emit32(rv32_csr_word(0x342u, 0, 2, RV_T0)); rv_sw(RV_T0, RV_SP, RV32_IF_MCAUSE);
    emit32(rv32_csr_word(0x343u, 0, 2, RV_T0)); rv_sw(RV_T0, RV_SP, RV32_IF_MTVAL);
    rv_mv(RV_A0, RV_SP);
}

static void rv32_if_restore(void) {
    rv_lw(RV_T0, RV_SP, RV32_IF_MEPC);
    emit32(rv32_csr_word(0x341u, RV_T0, 1, 0));
    rv_lw(RV_T0, RV_SP, RV32_IF_MSTATUS);
    emit32(rv32_csr_word(0x300u, RV_T0, 1, 0));
    rv_lw(RV_RA, RV_SP, 4);
    rv_lw(3, RV_SP, 12);
    rv_lw(4, RV_SP, 16);
    for (uint32_t r = 6; r <= 31; r++)
        rv_lw(r, RV_SP, (int32_t)(r * 4u));
    rv_lw(RV_T0, RV_SP, 20);
    emit32(enc_i(8, RV_SP, 2, RV_SP, 0x03)); /* lw sp, 8(sp) */
    emit32(0x30200073u);                     /* mret */
}

/* ---- prologue / epilogue -------------------------------------------------- */

static void emit_epilogue(void) {
    rv_addi(RV_SP, RV_S0, 8);
    for (int k = 0; k < s_saved_count; k++)
        rv_lw(s_saved_regs[k], RV_SP, -16 - 4 * (k + 1));
    for (int k = 0; k < s_fp_saved; k++)
        fp_fld(s_fp_saved_regs[k], RV_SP, -16 - (int32_t)s_gpr_span - 8 * (k + 1));
    rv_lw(RV_RA, RV_SP, -4);
    rv_lw(RV_S0, RV_SP, -8);
    if (s_core_interrupt) rv32_if_restore();
    else rv_ret();
}

/* ---- argument staging (ILP32D) ------------------------------------------- */

static bool node_f32(const Node *n) { return (n->flags & FLAG_F32) != 0; }

static uint32_t flush_args(const IPCore *core) {
    uint32_t argc = s_argc;
    uint8_t  to_stack[MAX_CALL_ARGS];
    uint8_t  to_fp[MAX_CALL_ARGS];
    uint8_t  regno[MAX_CALL_ARGS];
    uint32_t stkoff[MAX_CALL_ARGS];
    uint32_t reg = 0, stack_off = 0, fp_reg = 0;
    bool needs_fp_scratch = false;

    for (uint32_t k = 0; k < argc; k++) {
        to_stack[k] = 0;
        to_fp[k] = 0;
        regno[k] = 0;
        stkoff[k] = 0;
        if (s_args[k].fp && !s_args[k].wide) {
            if (fp_reg < 8u) {
                to_fp[k] = 1;
                regno[k] = (uint8_t)fp_reg++;
                continue;
            }
            /* Beyond fa0-fa7 the psABI passes FP arguments on the stack; a
             * double is 8-byte aligned. */
            to_stack[k] = 1;
            if (!s_args[k].f32 && (stack_off & 7u)) stack_off = (stack_off + 7u) & ~7u;
            stkoff[k] = stack_off;
            stack_off += s_args[k].f32 ? 4u : 8u;
            continue;
        }
        uint32_t need = s_args[k].wide ? 2u : 1u;
        if (s_args[k].wide && (reg & 1u)) reg++;
        if (reg + need <= 8u) {
            regno[k] = (uint8_t)reg;
            reg += need;
            if (s_args[k].fp) needs_fp_scratch = true;
        } else {
            to_stack[k] = 1;
            if (s_args[k].wide && (stack_off & 4u)) stack_off += 4u;
            stkoff[k] = stack_off;
            stack_off += need * 4u;
        }
    }
    /* ILP32D passes variadic doubles in an aligned GPR pair. RV32 has
     * no fmv.x.d, so transfer through an aligned slot above stacked args. */
    uint32_t scratch = (stack_off + 7u) & ~7u;
    uint32_t total = ((needs_fp_scratch ? scratch + 8u : stack_off) + 15u) & ~15u;
    if (total > 0u) add_imm32(RV_SP, RV_SP, -(int32_t)total, RV_T0);

    /* Stack arguments first: register arguments are loaded afterwards and
     * must not be clobbered by this staging. */
    for (uint32_t k = 0; k < argc; k++) {
        if (!to_stack[k]) continue;
        if (s_args[k].fp) {
            fp_load_wire(core, RV_FT0, s_args[k].wire, s_args[k].f32 != 0);
            if (s_args[k].f32 && s_args[k].wide) fp_cvt_d_s(RV_FT0, RV_FT0);
            if (s_args[k].f32 && !s_args[k].wide) fp_fsw(RV_FT0, RV_SP, (int32_t)stkoff[k]);
            else fp_fsd(RV_FT0, RV_SP, (int32_t)stkoff[k]);
            continue;
        }
        load_wire(core, RV_T0, s_args[k].wire);
        if (s_args[k].wide) {
            rv_lw(RV_T1, RV_T0, 4);
            rv_sw(RV_T1, RV_SP, (int32_t)stkoff[k] + 4);
            rv_lw(RV_T1, RV_T0, 0);
            rv_sw(RV_T1, RV_SP, (int32_t)stkoff[k]);
        } else {
            rv_sw(RV_T0, RV_SP, (int32_t)stkoff[k]);
        }
    }
    for (uint32_t k = 0; k < argc; k++) {
        if (to_fp[k]) {
            fp_load_wire(core, regno[k] + RV_FA0, s_args[k].wire, s_args[k].f32 != 0);
        } else if (!to_stack[k]) {
            if (s_args[k].fp) {
                fp_load_wire(core, RV_FT0, s_args[k].wire, s_args[k].f32 != 0);
                if (s_args[k].f32) fp_cvt_d_s(RV_FT0, RV_FT0);
                fp_fsd(RV_FT0, RV_SP, (int32_t)scratch);
                rv_lw(RV_A0 + regno[k], RV_SP, (int32_t)scratch);
                rv_lw(RV_A0 + regno[k] + 1u, RV_SP, (int32_t)scratch + 4);
            } else if (s_args[k].wide) {
                load_wire(core, RV_A0 + regno[k], s_args[k].wire);
                rv_lw(RV_A0 + (uint32_t)regno[k] + 1u, RV_A0 + regno[k], 4);
                rv_lw(RV_A0 + regno[k], RV_A0 + regno[k], 0);
            } else {
                load_wire(core, RV_A0 + regno[k], s_args[k].wire);
            }
        }
    }
    s_argc = 0;
    return total;
}

/* Store a call result: narrow in a0, 64-bit in a0:a1 written into the
 * destination object (whose address the call wire holds), FP in fa0. */
static void store_call_result(const IPCore *core, const Node *n, uint16_t i) {
    if (n->flags & FLAG_FLOAT) {
        fp_store_wire(core, i, RV_FA0, node_f32(n));
        return;
    }
    if (n->in2 != 0xffffu && n->in2 != WIRE_NONE) {
        load_wire(core, RV_A2, n->in2);
        rv_sw(RV_A0, RV_A2, 0);
        rv_sw(RV_A1, RV_A2, 4);
        store_wire(core, i, RV_A2);
        return;
    }
    store_wire(core, i, RV_A0);
}

/* ---- comparisons --------------------------------------------------------- */

/* Emit `rd = (r1 <cc> r2)` as 0/1. */
static void emit_cmp_val(uint8_t cc, uint32_t rd, uint32_t r1, uint32_t r2) {
    switch (cc) {
    case CC_EQ: rv_xor(rd, r1, r2); rv_sltiu(rd, rd, 1); break;
    case CC_NE: rv_xor(rd, r1, r2); rv_sltu(rd, RV_ZERO, rd); break;
    case CC_LT: rv_slt(rd, r1, r2); break;
    case CC_GE: rv_slt(rd, r1, r2); rv_xori(rd, rd, 1); break;
    case CC_GT: rv_slt(rd, r2, r1); break;
    case CC_LE: rv_slt(rd, r2, r1); rv_xori(rd, rd, 1); break;
    case CC_LO: rv_sltu(rd, r1, r2); break;
    case CC_HS: rv_sltu(rd, r1, r2); rv_xori(rd, rd, 1); break;
    case CC_HI: rv_sltu(rd, r2, r1); break;
    case CC_LS: rv_sltu(rd, r2, r1); rv_xori(rd, rd, 1); break;
    default:    rv_sltiu(rd, RV_ZERO, 1); break;
    }
}

/* Branch to a label id, inverting the condition around a JAL so the reach is
 * the J-type's +/-1 MB rather than the B-type's +/-4 KB. */
static void emit_long_branch(uint32_t inv_f3, uint32_t r1, uint32_t r2, uint32_t lbl) {
    emit32(enc_b(8, r2, r1, inv_f3));   /* skip the jal when the inverse holds */
    add_fixup(RFIX_JMP, s_off, lbl);
    rv_jal(RV_ZERO, 0);
}

/* Branch to a label id if (r1 <cc> r2). */
static void emit_cmp_branch(uint8_t cc, uint32_t r1, uint32_t r2, uint32_t lbl) {
    uint32_t f3;
    bool swap = false;
    switch (cc) {
    case CC_EQ: f3 = 0; break;
    case CC_NE: f3 = 1; break;
    case CC_LT: f3 = 4; break;
    case CC_GE: f3 = 5; break;
    case CC_GT: f3 = 4; swap = true; break;
    case CC_LE: f3 = 5; swap = true; break;
    case CC_LO: f3 = 6; break;
    case CC_HS: f3 = 7; break;
    case CC_HI: f3 = 6; swap = true; break;
    case CC_LS: f3 = 7; swap = true; break;
    default:    f3 = 0; break;
    }
    emit_long_branch(f3 ^ 1u, swap ? r2 : r1, swap ? r1 : r2, lbl);
}

/* ---- atomics (A extension) ----------------------------------------------- */

/* AMO word form: funct5 in bits 31..27, aq/rl, rs2, rs1, funct3 = 2 (.w). */
static void rv_amo_w(uint32_t rd, uint32_t rs1, uint32_t rs2, uint32_t funct5,
                     bool aq, bool rl) {
    emit32((funct5 << 27) | (aq ? 1u << 26 : 0u) | (rl ? 1u << 25 : 0u) |
           (rs2 << 20) | (rs1 << 15) | (2u << 12) | (rd << 7) | 0x2Fu);
}
static void rv_lr_w(uint32_t rd, uint32_t rs1) { rv_amo_w(rd, rs1, 0, 0x02, false, false); }
static void rv_sc_w(uint32_t rd, uint32_t rs1, uint32_t rs2) { rv_amo_w(rd, rs1, rs2, 0x03, false, false); }
static void rv_fence(void) { emit32(0x0FF0000Fu); }  /* fence iorw, iorw */

/* One atomic operation.  Word-sized objects use the A extension directly;
 * 1- and 2-byte objects are read-modify-written inside their aligned word so
 * the operation is atomic with respect to other accesses to that word.
 * in0 = address; LD/ST/ADD/RMW use in0/in1, CAS uses in0 = address,
 * in1 = expected-value pointer, in2 = desired.  imm = memory order with the
 * RMW operation in the upper bits. */
static void rv32_atomic(const IPCore *core, const Node *n) {
    uint16_t nid = (uint16_t)(n - g_cf.nodes);
    uint32_t width = cf_mem_width(n->aux);
    int order = n->imm & ((1u << ATOMIC_ORDER_BITS) - 1u);
    bool acquire = order != ATOMIC_RELAXED && order != ATOMIC_RELEASE;
    bool release = order >= ATOMIC_RELEASE;
    uint32_t fmask = width == 1u ? 0xFFu : width == 2u ? 0xFFFFu : 0xFFFFFFFFu;
    bool le = !cf_target_big_endian();

    load_wire(core, RV_A0, n->in0);   /* address */

    if (n->op == OP_ATOMIC_LD) {
        if (width == 1u) rv_lbu(RV_A1, RV_A0, 0);
        else if (width == 2u) rv_lhu(RV_A1, RV_A0, 0);
        else rv_lw(RV_A1, RV_A0, 0);
        if (acquire) rv_fence();
        store_wire(core, nid, RV_A1);
        return;
    }
    if (n->op == OP_ATOMIC_ST) {
        load_wire(core, RV_A1, n->in1);
        if (release) rv_fence();
        if (width == 1u) rv_sb(RV_A1, RV_A0, 0);
        else if (width == 2u) rv_sh(RV_A1, RV_A0, 0);
        else rv_sw(RV_A1, RV_A0, 0);
        return;
    }

    /* Align the address down and derive the field's shift and mask.  Bit
     * numbering is least-significant-first in the value, so a little-endian
     * target shifts by the byte offset and a big-endian one by the distance
     * from the word's top. */
    li32(RV_A3, (int32_t)fmask);
    if (width != 4u) {
        rv_andi(RV_T0, RV_A0, 3);
        rv_slli(RV_T0, RV_T0, 3);
        if (!le) {
            li32(RV_T1, (int32_t)((4u - width) * 8u));
            rv_sub(RV_T0, RV_T1, RV_T0);
        }
        rv_andi(RV_A0, RV_A0, -4);
    } else {
        li32(RV_T0, 0);
    }
    rv_sll(RV_T1, RV_A3, RV_T0);          /* field mask, in place */
    rv_xori(RV_T2, RV_T1, -1);            /* its complement */

    if (n->op == OP_ATOMIC_CAS) {
        load_wire(core, RV_T3, n->in1);   /* expected pointer */
        load_wire(core, RV_T4, n->in2);   /* desired value */
        if (width == 1u) rv_lbu(RV_A2, RV_T3, 0);
        else if (width == 2u) rv_lhu(RV_A2, RV_T3, 0);
        else rv_lw(RV_A2, RV_T3, 0);
        rv_and(RV_T4, RV_T4, RV_A3);
        rv_sll(RV_T4, RV_T4, RV_T0);      /* desired, in place */
        uint32_t retry = s_off;
        rv_lr_w(RV_A1, RV_A0);
        rv_srl(RV_T5, RV_A1, RV_T0);
        rv_and(RV_T5, RV_T5, RV_A3);      /* old field */
        uint32_t br = s_off;
        rv_bne(RV_T5, RV_A2, 0);          /* patched -> fail */
        rv_and(RV_A1, RV_A1, RV_T2);
        rv_or(RV_A1, RV_A1, RV_T4);
        rv_sc_w(RV_T5, RV_A0, RV_A1);
        rv_bne(RV_T5, RV_ZERO, (int32_t)retry - (int32_t)s_off);  /* retry */
        li32(RV_A2, 1);
        uint32_t jdone = s_off;
        rv_jal(RV_ZERO, 0);               /* patched -> done */
        uint32_t fail = s_off;
        if (width == 1u) rv_sb(RV_T5, RV_T3, 0);
        else if (width == 2u) rv_sh(RV_T5, RV_T3, 0);
        else rv_sw(RV_T5, RV_T3, 0);
        li32(RV_A2, 0);
        uint32_t w = enc_b((int32_t)(fail - br), RV_A2, RV_T5, 1);
        memcpy(s_buf + br, &w, 4);
        w = enc_j((int32_t)(s_off - jdone), RV_ZERO);
        memcpy(s_buf + jdone, &w, 4);
        if (order == ATOMIC_SEQ_CST) rv_fence();
        store_wire(core, nid, RV_A2);
        return;
    }

    /* ADD / RMW: retry loop returning the old field. */
    load_wire(core, RV_T3, n->in1);
    unsigned rmw = (unsigned)n->imm >> ATOMIC_ORDER_BITS;
    uint32_t retry = s_off;
    rv_lr_w(RV_A1, RV_A0);
    rv_srl(RV_A2, RV_A1, RV_T0);
    rv_and(RV_A2, RV_A2, RV_A3);          /* old field */
    switch (rmw) {
    case ATOMIC_RMW_ADD: case ATOMIC_RMW_C11_ADD: rv_add(RV_T4, RV_A2, RV_T3); break;
    case ATOMIC_RMW_SUB: case ATOMIC_RMW_C11_SUB: rv_sub(RV_T4, RV_A2, RV_T3); break;
    case ATOMIC_RMW_AND: rv_and(RV_T4, RV_A2, RV_T3); break;
    case ATOMIC_RMW_OR:  rv_or(RV_T4, RV_A2, RV_T3);  break;
    case ATOMIC_RMW_XOR: rv_xor(RV_T4, RV_A2, RV_T3); break;
    case ATOMIC_RMW_EXCHANGE: rv_mv(RV_T4, RV_T3); break;
    default: cf_die(0, "RV32: unsupported atomic RMW operation %u", rmw);
    }
    rv_and(RV_T4, RV_T4, RV_A3);          /* keep the operation inside the field */
    rv_sll(RV_T4, RV_T4, RV_T0);
    rv_and(RV_A1, RV_A1, RV_T2);
    rv_or(RV_A1, RV_A1, RV_T4);
    rv_sc_w(RV_T4, RV_A0, RV_A1);
    rv_bne(RV_T4, RV_ZERO, (int32_t)retry - (int32_t)s_off);
    if (order == ATOMIC_SEQ_CST) rv_fence();
    store_wire(core, nid, RV_A2);
}

/* ---- per-core emission --------------------------------------------------- */

static bool     s_va_home;       /* a variadic core saved a0-a7 */
static uint32_t s_va_base;       /* offset from s0 to that saved block */

static void emit_core(IPCore *core) {
    core->jit_offset = s_off;
    if (CF_DEBUG) cf_debug_core(core);
    s_core_interrupt = core->is_interrupt != 0;
    if (core->is_interrupt) rv32_if_save();
    s_argc = 0;
    s_va_home = core->uses_va_start != 0;
    s_va_base = 0;
    uint32_t core_fix_start = s_fix_cnt;
    memset(s_lbl, 0, sizeof(s_lbl));

    uint16_t max_slots = core->num_extra_flops;
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->reg < 32u) continue;   /* lives in a register: no frame slot */
        if (n->op != OP_NOP && n->op != OP_LABEL && n->op != OP_JMP &&
            n->op != OP_BRZ && n->op != OP_BRNZ && n->op != OP_BR_CMP &&
            n->op != OP_BR_CMP_IMM && n->op != OP_BR_FCMP && n->op != OP_RET &&
            n->op != OP_MEM_ST && n->op != OP_FFLOP_WR && n->op != OP_ARG) {
            uint16_t s = (uint16_t)(core->num_extra_flops + n->next + 1u);
            if (s > max_slots) max_slots = s;
        }
    }
    uint32_t local_mem = (core->local_mem_bytes + 7u) & ~7u;

    /* Callee-saved registers go in a save area just above the slots; the
     * frame grows by the save area plus the eight-byte gap that keeps slot 0
     * off the ra/s0 block.  $s0 stays at old-sp - 8 so the incoming stack
     * arguments are addressed exactly as before. */
    s_saved_count = 0;
    for (uint32_t r = 9; r < 28; r++) {
        if (r >= 18 || r == 9) {
            if (core->used_callee_mask & (1u << r)) s_saved_regs[s_saved_count++] = (uint8_t)r;
        }
    }
    s_gpr_span = ((uint32_t)s_saved_count * 4u + 7u) & ~7u;
    s_fp_saved = 0;
    for (uint32_t r = 0; r < 32; r++)
        if (core->used_callee_fp_mask & (1u << r)) s_fp_saved_regs[s_fp_saved++] = (uint8_t)r;
    s_save_bytes = s_gpr_span + (uint32_t)s_fp_saved * 8u;
    s_frame_bytes = ((max_slots * 8u + local_mem + s_save_bytes + 8u) + 15u) & ~15u;

    /* Variadic: save a0-a7 in a block below the incoming sp, contiguous with
     * the caller's stack arguments (as AAPCS32 does) - va_list walks both.
     * s0 stays at old-sp - 8, so the block is s0+8 and the stack arguments
     * start at s0+40. */
    if (s_va_home) {
        rv_addi(RV_SP, RV_SP, -32);
        for (uint32_t r = 0; r < 8u; r++) rv_sw(RV_A0 + r, RV_SP, (int32_t)(4u * r));
        s_va_base = 8u;
    }
    /* Prologue: ra/s0 save, s0 = old sp - 8, then the save area and the frame. */
    rv_addi(RV_SP, RV_SP, -(int32_t)(16u + s_save_bytes));
    rv_sw(RV_RA, RV_SP, (int32_t)(12u + s_save_bytes));
    rv_sw(RV_S0, RV_SP, (int32_t)(8u + s_save_bytes));
    for (int k = 0; k < s_saved_count; k++)
        rv_sw(s_saved_regs[k], RV_SP, (int32_t)(s_save_bytes - 4u * (uint32_t)(k + 1)));
    for (int k = 0; k < s_fp_saved; k++)
        fp_fsd(s_fp_saved_regs[k], RV_SP, (int32_t)(s_save_bytes - s_gpr_span - 8u * (uint32_t)(k + 1)));
    if (dens()) emit16(rvc_addi4spn(RV_S0, (uint32_t)(8 + s_save_bytes)));
    else        rv_addi(RV_S0, RV_SP, (int32_t)(8u + s_save_bytes));
    if (s_frame_bytes > 0u) add_imm32(RV_SP, RV_SP, -(int32_t)s_frame_bytes, RV_T0);

    /* Parameters per the ILP32D psABI: integer in a0-a7 (64-bit values take
     * an even-aligned pair), floating point in fa0-fa7, then the stack. */
    {
        uint32_t reg = 0, stack_off = 0, fp_reg = 0;
        uint32_t arg_off = 8u + (s_va_home ? 32u : 0u);
        for (uint16_t p = 0; p < core->num_params; p++) {
            CType pty = g_cf.param_types[core->param_offset + p];
            if (ty_is_float(pty) && core->is_variadic) {
                /* Variadic: the caller coerces a named float argument to an
                 * even-aligned integer pair (AAPCS32 model), so it arrives in
                 * the core bank, not fa0-fa7. */
                bool f32 = ty_is_f32(pty);
                uint32_t need = f32 ? 1u : 2u;
                if (need == 2u && (reg & 1u)) reg++;
                uint32_t w0, w1 = 0;
                if (reg + need <= 8u) {
                    w0 = RV_A0 + reg;
                    w1 = w0 + 1u;
                    reg += need;
                } else {
                    if (need == 2u && (stack_off & 4u)) stack_off += 4u;
                    lw_at(RV_T0, (int32_t)(arg_off + stack_off));
                    w0 = RV_T0;
                    if (!f32) { lw_at(RV_T1, (int32_t)(arg_off + stack_off + 4u)); w1 = RV_T1; }
                    stack_off += need * 4u;
                }
                const FlopSlot *pf = &core->slots[p];
                if (REG_IS_FP(pf->phys)) {
                    uint32_t fd = REG_FP_NUM(pf->phys);
                    if (f32) {
                        fp_fmv_wx(fd, w0);
                    } else {
                        /* No 64-bit GPR-to-FPR move: stage the native pair in
                         * the free 8-byte gap just below the ra/s0 block and
                         * load it as a double. */
                        int32_t gap = -8;
                        rv_sw(w0, RV_S0, gap);
                        rv_sw(w1, RV_S0, gap + 4);
                        fp_fld(fd, RV_S0, gap);
                    }
                } else if (reg_home(pf->phys)) {
                    rv_addi(pf->phys, w0, 0);
                    if (!f32) rv_addi(pf->phys + 1u, w1, 0);
                } else {
                    rv_sw(w0, RV_S0, slot_disp(pf->spill_idx));
                    if (!f32) rv_sw(w1, RV_S0, slot_disp(pf->spill_idx) + 4);
                }
                continue;
            }
            if (ty_is_float(pty)) {
                bool f32 = ty_is_f32(pty);
                if (fp_reg < 8u) {
                    fp_store_local(&core->slots[p], fp_reg + RV_FA0, f32);
                    fp_reg++;
                } else {
                    /* Stack-passed FP parameter (beyond fa0-fa7). */
                    if (!f32 && (stack_off & 7u)) stack_off = (stack_off + 7u) & ~7u;
                    if (f32) fp_flw(RV_FT0, RV_S0, (int32_t)(arg_off + stack_off));
                    else     fp_fld(RV_FT0, RV_S0, (int32_t)(arg_off + stack_off));
                    fp_store_local(&core->slots[p], RV_FT0, f32);
                    stack_off += f32 ? 4u : 8u;
                }
                continue;
            }
            bool wide = ty_is_wide_int(pty);
            if (wide && !g_cf.body_params)
                cf_die(0, "RV32: missing wide parameter storage in '%s'", core->name);
            uint32_t need = wide ? 2u : 1u;
            if (wide && (reg & 1u)) reg++;
            if (reg + need <= 8u) {
                if (wide) {
                    int32_t off = g_cf.body_params[core->body_param_offset + p].quad_offset -
                                  (int32_t)s_frame_bytes;
                    sw_at(RV_A0 + reg, off);
                    sw_at(RV_A0 + reg + 1u, off + 4);
                } else {
                    store_local(&core->slots[p], RV_A0 + reg);
                }
                reg += need;
            } else {
                if (wide) {
                    if (stack_off & 4u) stack_off += 4u;
                    int32_t off = g_cf.body_params[core->body_param_offset + p].quad_offset -
                                  (int32_t)s_frame_bytes;
                    lw_at(RV_T0, (int32_t)(arg_off + stack_off));
                    lw_at(RV_T1, (int32_t)(arg_off + stack_off + 4u));
                    sw_at(RV_T0, off);
                    sw_at(RV_T1, off + 4);
                    stack_off += 8;
                } else {
                    lw_at(RV_T0, (int32_t)(arg_off + stack_off));
                    store_local(&core->slots[p], RV_T0);
                    stack_off += 4;
                }
            }
        }
    }

    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || g_cf_remat[i]) continue;
        if (CF_DEBUG) cf_debug_pc(s_off, CF_DEBUG->nodes[i]);
        uint16_t dst = (uint16_t)(core->num_extra_flops + n->next);

        switch (n->op) {
        case OP_NOP:
            break;
        case OP_LABEL:
            if (n->imm < MAX_LABELS) { s_lbl[n->imm] = s_off; s_all_lbl[n->imm] = s_off; }
            break;
        case OP_VA_BASE:
            if (n->aux != VA_STACK)
                cf_die(0, "RV32: only the stack va_list area is supported");
            add_imm32(RV_T0, RV_S0, (int32_t)(s_va_base + (uint32_t)n->imm), RV_T1);
            store_wire(core, i, RV_T0);
            break;
        case OP_CONST:
            if (n->flags & FLAG_FLOAT) {
                uint64_t bits = (uint64_t)g_cf.consts[n->imm];
                li32(RV_A0, (uint32_t)bits);
                store_wire(core, i, RV_A0);
                if (!node_f32(n)) {
                    li32(RV_A0, (uint32_t)(bits >> 32));
                    sw_at(RV_A0, slot_disp(dst) + 4);
                }
            } else {
                li32(RV_A0, (uint32_t)g_cf.consts[n->imm]);
                store_wire(core, i, RV_A0);
            }
            break;
        case OP_FFLOP_RD:
            if (n->flags & FLAG_FLOAT) {
                fp_load_local(RV_FT0, &core->slots[n->imm], node_f32(n));
                fp_store_wire(core, i, RV_FT0, node_f32(n));
            } else {
                load_local(RV_A0, &core->slots[n->imm]);
                store_wire(core, i, RV_A0);
            }
            break;
        case OP_FFLOP_WR:
            if (n->flags & FLAG_FLOAT) {
                fp_load_wire(core, RV_FT0, n->in0, node_f32(n));
                fp_store_local(&core->slots[n->imm], RV_FT0, node_f32(n));
            } else {
                load_wire(core, RV_A0, n->in0);
                store_local(&core->slots[n->imm], RV_A0);
            }
            break;
        case OP_COPY:
        case OP_SXTW:
        case OP_UXTW:
            if ((n->flags & FLAG_FLOAT) && n->op == OP_COPY) {
                fp_load_wire(core, RV_FT0, n->in0, node_f32(n));
                fp_store_wire(core, i, RV_FT0, node_f32(n));
            } else {
                load_wire(core, RV_A0, n->in0);
                store_wire(core, i, RV_A0);
            }
            break;
        case OP_SXTB:
            load_wire(core, RV_A0, n->in0);
            rv_slli(RV_A0, RV_A0, 24);
            rv_srai(RV_A0, RV_A0, 24);
            store_wire(core, i, RV_A0);
            break;
        case OP_SXTH:
            load_wire(core, RV_A0, n->in0);
            rv_slli(RV_A0, RV_A0, 16);
            rv_srai(RV_A0, RV_A0, 16);
            store_wire(core, i, RV_A0);
            break;
        case OP_UXTB:
            load_wire(core, RV_A0, n->in0);
            rv_andi(RV_A0, RV_A0, 0xFF);
            store_wire(core, i, RV_A0);
            break;
        case OP_UXTH:
            load_wire(core, RV_A0, n->in0);
            rv_slli(RV_A0, RV_A0, 16);
            rv_srli(RV_A0, RV_A0, 16);
            store_wire(core, i, RV_A0);
            break;
        case OP_ADD:
            load_wire(core, RV_A0, n->in0);
            load_wire(core, RV_A1, n->in1);
            rv_add(RV_A0, RV_A0, RV_A1);
            store_wire(core, i, RV_A0);
            break;
        case OP_SUB:
            load_wire(core, RV_A0, n->in0);
            load_wire(core, RV_A1, n->in1);
            rv_sub(RV_A0, RV_A0, RV_A1);
            store_wire(core, i, RV_A0);
            break;
        case OP_ADD_IMM:
            load_wire(core, RV_A0, n->in0);
            add_imm32(RV_A0, RV_A0, (int32_t)n->imm, RV_T0);
            store_wire(core, i, RV_A0);
            break;
        case OP_SUB_IMM:
            load_wire(core, RV_A0, n->in0);
            add_imm32(RV_A0, RV_A0, -(int32_t)n->imm, RV_T0);
            store_wire(core, i, RV_A0);
            break;
        case OP_NEG:
            load_wire(core, RV_A0, n->in0);
            rv_sub(RV_A0, RV_ZERO, RV_A0);
            store_wire(core, i, RV_A0);
            break;
        case OP_ABS:
            load_wire(core, RV_A0, n->in0);
            rv_srai(RV_T0, RV_A0, 31);
            rv_xor(RV_A0, RV_A0, RV_T0);
            rv_sub(RV_A0, RV_A0, RV_T0);
            store_wire(core, i, RV_A0);
            break;
        case OP_BITNOT:
            load_wire(core, RV_A0, n->in0);
            rv_xori(RV_A0, RV_A0, -1);
            store_wire(core, i, RV_A0);
            break;
        case OP_LNOT:
            load_wire(core, RV_A0, n->in0);
            rv_sltiu(RV_A0, RV_A0, 1);
            store_wire(core, i, RV_A0);
            break;
        case OP_MUL:
            load_wire(core, RV_A0, n->in0);
            load_wire(core, RV_A1, n->in1);
            rv_mul(RV_A0, RV_A0, RV_A1);
            store_wire(core, i, RV_A0);
            break;
        case OP_SDIV:
        case OP_UDIV:
            load_wire(core, RV_A0, n->in0);
            load_wire(core, RV_A1, n->in1);
            if (n->op == OP_SDIV) rv_div(RV_A0, RV_A0, RV_A1);
            else                  rv_divu(RV_A0, RV_A0, RV_A1);
            store_wire(core, i, RV_A0);
            break;
        case OP_SMOD:
        case OP_UMOD:
            load_wire(core, RV_A0, n->in0);
            load_wire(core, RV_A1, n->in1);
            if (n->op == OP_SMOD) rv_rem(RV_A0, RV_A0, RV_A1);
            else                  rv_remu(RV_A0, RV_A0, RV_A1);
            store_wire(core, i, RV_A0);
            break;
        case OP_AND:
            load_wire(core, RV_A0, n->in0);
            load_wire(core, RV_A1, n->in1);
            rv_and(RV_A0, RV_A0, RV_A1);
            store_wire(core, i, RV_A0);
            break;
        case OP_OR:
            load_wire(core, RV_A0, n->in0);
            load_wire(core, RV_A1, n->in1);
            rv_or(RV_A0, RV_A0, RV_A1);
            store_wire(core, i, RV_A0);
            break;
        case OP_XOR:
            load_wire(core, RV_A0, n->in0);
            load_wire(core, RV_A1, n->in1);
            rv_xor(RV_A0, RV_A0, RV_A1);
            store_wire(core, i, RV_A0);
            break;
        case OP_AND_IMM:
            load_wire(core, RV_A0, n->in0);
            li32(RV_A1, (uint32_t)g_cf.consts[n->imm]);
            rv_and(RV_A0, RV_A0, RV_A1);
            store_wire(core, i, RV_A0);
            break;
        case OP_SHL_IMM:
        case OP_LSR_IMM:
        case OP_ASR_IMM:
            load_wire(core, RV_A0, n->in0);
            if (n->op == OP_SHL_IMM)      rv_slli(RV_A0, RV_A0, (uint32_t)n->aux);
            else if (n->op == OP_LSR_IMM) rv_srli(RV_A0, RV_A0, (uint32_t)n->aux);
            else                         rv_srai(RV_A0, RV_A0, (uint32_t)n->aux);
            store_wire(core, i, RV_A0);
            break;
        case OP_SHL:
        case OP_LSR:
        case OP_ASR:
            load_wire(core, RV_A0, n->in0);
            load_wire(core, RV_A1, n->in1);
            if (n->op == OP_SHL)      rv_sll(RV_A0, RV_A0, RV_A1);
            else if (n->op == OP_LSR) rv_srl(RV_A0, RV_A0, RV_A1);
            else                     rv_sra(RV_A0, RV_A0, RV_A1);
            store_wire(core, i, RV_A0);
            break;
        case OP_DSP_ADD_SHL:
            load_wire(core, RV_A0, n->in0);
            load_wire(core, RV_A1, n->in1);
            rv_slli(RV_A1, RV_A1, (uint32_t)n->aux);
            rv_add(RV_A0, RV_A0, RV_A1);
            store_wire(core, i, RV_A0);
            break;
        case OP_DSP_ADD_ASR:
            load_wire(core, RV_A0, n->in0);
            load_wire(core, RV_A1, n->in1);
            rv_srai(RV_A1, RV_A1, (uint32_t)n->aux);
            rv_add(RV_A0, RV_A0, RV_A1);
            store_wire(core, i, RV_A0);
            break;
        case OP_DSP_MADD:
            load_wire(core, RV_A0, n->in0);
            load_wire(core, RV_A1, n->in1);
            load_wire(core, RV_A2, n->in2);
            rv_mul(RV_A0, RV_A0, RV_A1);
            rv_add(RV_A0, RV_A0, RV_A2);
            store_wire(core, i, RV_A0);
            break;
        case OP_DSP_MSUB:
            load_wire(core, RV_A2, n->in2);
            load_wire(core, RV_A0, n->in0);
            load_wire(core, RV_A1, n->in1);
            rv_mul(RV_A0, RV_A0, RV_A1);
            rv_sub(RV_A0, RV_A2, RV_A0);
            store_wire(core, i, RV_A0);
            break;
        case OP_SMULH:
            load_wire(core, RV_A0, n->in0);
            load_wire(core, RV_A1, n->in1);
            rv_mulh(RV_A0, RV_A0, RV_A1);
            store_wire(core, i, RV_A0);
            break;
        case OP_MULHI32:
            load_wire(core, RV_A0, n->in0);
            load_wire(core, RV_A1, n->in1);
            rv_mulhu(RV_A0, RV_A0, RV_A1);
            store_wire(core, i, RV_A0);
            break;
        case OP_POPCNT:
            /* SWAR population count over 32 bits. */
            load_wire(core, RV_A0, n->in0);
            rv_srli(RV_A1, RV_A0, 1);
            li32(RV_A2, 0x55555555u);
            rv_and(RV_A1, RV_A1, RV_A2);
            rv_sub(RV_A0, RV_A0, RV_A1);
            rv_srli(RV_A1, RV_A0, 2);
            li32(RV_A2, 0x33333333u);
            rv_and(RV_A1, RV_A1, RV_A2);
            rv_and(RV_A0, RV_A0, RV_A2);
            rv_add(RV_A0, RV_A0, RV_A1);
            rv_srli(RV_A1, RV_A0, 4);
            rv_add(RV_A0, RV_A0, RV_A1);
            li32(RV_A2, 0x0F0F0F0Fu);
            rv_and(RV_A0, RV_A0, RV_A2);
            li32(RV_A2, 0x01010101u);
            rv_mul(RV_A0, RV_A0, RV_A2);
            rv_srli(RV_A0, RV_A0, 24);
            store_wire(core, i, RV_A0);
            break;
        case OP_CLZ:
            /* IR contract is the 64-bit leading-zero count: on a 32-bit word
             * that is 64 - popcount(smear(x)) (clz32 + 32, 64 for zero). */
            load_wire(core, RV_A0, n->in0);
            rv_srli(RV_A1, RV_A0, 1);
            rv_or(RV_A0, RV_A0, RV_A1);
            rv_srli(RV_A1, RV_A0, 2);
            rv_or(RV_A0, RV_A0, RV_A1);
            rv_srli(RV_A1, RV_A0, 4);
            rv_or(RV_A0, RV_A0, RV_A1);
            rv_srli(RV_A1, RV_A0, 8);
            rv_or(RV_A0, RV_A0, RV_A1);
            rv_srli(RV_A1, RV_A0, 16);
            rv_or(RV_A0, RV_A0, RV_A1);
            /* popcount(RV_A0) into RV_A0 */
            rv_srli(RV_A1, RV_A0, 1);
            li32(RV_A2, 0x55555555u);
            rv_and(RV_A1, RV_A1, RV_A2);
            rv_sub(RV_A0, RV_A0, RV_A1);
            rv_srli(RV_A1, RV_A0, 2);
            li32(RV_A2, 0x33333333u);
            rv_and(RV_A1, RV_A1, RV_A2);
            rv_and(RV_A0, RV_A0, RV_A2);
            rv_add(RV_A0, RV_A0, RV_A1);
            rv_srli(RV_A1, RV_A0, 4);
            rv_add(RV_A0, RV_A0, RV_A1);
            li32(RV_A2, 0x0F0F0F0Fu);
            rv_and(RV_A0, RV_A0, RV_A2);
            li32(RV_A2, 0x01010101u);
            rv_mul(RV_A0, RV_A0, RV_A2);
            rv_srli(RV_A0, RV_A0, 24);
            li32(RV_A1, 64u);
            rv_sub(RV_A0, RV_A1, RV_A0);
            store_wire(core, i, RV_A0);
            break;
        case OP_CTZ:
            /* ctz32(x) = popcount(smear(x & -x)) - 1; the IR wants 64 for 0. */
            load_wire(core, RV_A0, n->in0);
            rv_mv(RV_T3, RV_A0);
            rv_sub(RV_A1, RV_ZERO, RV_A0);
            rv_and(RV_A0, RV_A0, RV_A1);
            rv_srli(RV_A1, RV_A0, 1);
            rv_or(RV_A0, RV_A0, RV_A1);
            rv_srli(RV_A1, RV_A0, 2);
            rv_or(RV_A0, RV_A0, RV_A1);
            rv_srli(RV_A1, RV_A0, 4);
            rv_or(RV_A0, RV_A0, RV_A1);
            rv_srli(RV_A1, RV_A0, 8);
            rv_or(RV_A0, RV_A0, RV_A1);
            rv_srli(RV_A1, RV_A0, 16);
            rv_or(RV_A0, RV_A0, RV_A1);
            rv_srli(RV_A1, RV_A0, 1);
            li32(RV_A2, 0x55555555u);
            rv_and(RV_A1, RV_A1, RV_A2);
            rv_sub(RV_A0, RV_A0, RV_A1);
            rv_srli(RV_A1, RV_A0, 2);
            li32(RV_A2, 0x33333333u);
            rv_and(RV_A1, RV_A1, RV_A2);
            rv_and(RV_A0, RV_A0, RV_A2);
            rv_add(RV_A0, RV_A0, RV_A1);
            rv_srli(RV_A1, RV_A0, 4);
            rv_add(RV_A0, RV_A0, RV_A1);
            li32(RV_A2, 0x0F0F0F0Fu);
            rv_and(RV_A0, RV_A0, RV_A2);
            li32(RV_A2, 0x01010101u);
            rv_mul(RV_A0, RV_A0, RV_A2);
            rv_srli(RV_A0, RV_A0, 24);
            rv_addi(RV_A0, RV_A0, -1);
            {
                uint32_t at = branch_placeholder(1, RV_T3, RV_ZERO); /* bne in, zero, done */
                li32(RV_A0, 64u);
                patch_b(at, s_off);
            }
            store_wire(core, i, RV_A0);
            break;
        case OP_CMP:
            load_wire(core, RV_A0, n->in0);
            load_wire(core, RV_A1, n->in1);
            emit_cmp_val((uint8_t)n->aux, RV_A0, RV_A0, RV_A1);
            store_wire(core, i, RV_A0);
            break;
        case OP_CMP_IMM:
            load_wire(core, RV_A0, n->in0);
            li32(RV_A1, (uint32_t)(int32_t)n->imm);
            emit_cmp_val((uint8_t)n->aux, RV_A0, RV_A0, RV_A1);
            store_wire(core, i, RV_A0);
            break;
        case OP_MUX:
            if (n->flags & FLAG_FLOAT) {
                bool f32 = node_f32(n);
                load_wire(core, RV_T0, n->in2);
                fp_load_wire(core, RV_FT0, n->in1, f32);
                fp_load_wire(core, RV_FT1, n->in0, f32);
                uint32_t at = branch_placeholder(0, RV_T0, RV_ZERO);
                fp_store_wire(core, i, RV_FT1, f32);
                uint32_t at2 = s_off;
                rv_jal(RV_ZERO, 0);
                patch_b(at, s_off);
                fp_store_wire(core, i, RV_FT0, f32);
                uint32_t w = enc_j((int32_t)s_off - (int32_t)at2, RV_ZERO);
                memcpy(s_buf + at2, &w, 4);
                break;
            }
            load_wire(core, RV_T0, n->in2);
            load_wire(core, RV_A0, n->in1);
            load_wire(core, RV_A1, n->in0);
            {
                uint32_t at = branch_placeholder(1, RV_T0, RV_ZERO); /* bne t0, zero -> true */
                uint32_t at2 = s_off;
                rv_jal(RV_ZERO, 0);
                patch_b(at, s_off);
                rv_mv(RV_A0, RV_A1);
                uint32_t w = enc_j((int32_t)s_off - (int32_t)at2, RV_ZERO);
                memcpy(s_buf + at2, &w, 4);
            }
            store_wire(core, i, RV_A0);
            break;
        case OP_MUX_CMP_IMM: {
            load_wire(core, RV_T0, n->in2);
            load_wire(core, RV_A0, n->in1);
            load_wire(core, RV_A1, n->in0);
            li32(RV_T1, (uint32_t)(int32_t)n->imm);
            emit_cmp_val((uint8_t)n->aux, RV_T2, RV_T0, RV_T1);
            uint32_t at = branch_placeholder(0, RV_T2, RV_ZERO); /* beqz -> false */
            rv_mv(RV_A0, RV_A1);
            patch_b(at, s_off);
            store_wire(core, i, RV_A0);
            break;
        }
        case OP_MUX_TST1: {
            load_wire(core, RV_T0, n->in2);
            load_wire(core, RV_A0, n->in0);
            load_wire(core, RV_A1, n->in1);
            rv_andi(RV_T1, RV_T0, 1);
            uint32_t at = branch_placeholder(0, RV_T1, RV_ZERO); /* beqz -> done */
            if (n->aux) add_imm32(RV_A1, RV_A1, (int32_t)n->aux, RV_T2);
            rv_mv(RV_A0, RV_A1);
            patch_b(at, s_off);
            store_wire(core, i, RV_A0);
            break;
        }
        case OP_FADD:
        case OP_FSUB:
        case OP_FMUL:
        case OP_FDIV: {
            bool dbl = !node_f32(n);
            uint32_t base = n->op == OP_FADD ? 0x00u : (n->op == OP_FSUB ? 0x04u :
                            (n->op == OP_FMUL ? 0x08u : 0x0Cu));
            fp_load_wire(core, RV_FT0, n->in0, !dbl);
            fp_load_wire(core, RV_FT1, n->in1, !dbl);
            fp_arith(base + (dbl ? 1u : 0u), RV_FT0, RV_FT0, RV_FT1);
            fp_store_wire(core, i, RV_FT0, !dbl);
            break;
        }
        case OP_FNEG:
            fp_load_wire(core, RV_FT0, n->in0, node_f32(n));
            fp_fneg(RV_FT0, RV_FT0, !node_f32(n));
            fp_store_wire(core, i, RV_FT0, node_f32(n));
            break;
        case OP_FABS:
            fp_load_wire(core, RV_FT0, n->in0, node_f32(n));
            fp_fabs(RV_FT0, RV_FT0, !node_f32(n));
            fp_store_wire(core, i, RV_FT0, node_f32(n));
            break;
        case OP_FSQRT:
            fp_load_wire(core, RV_FT0, n->in0, node_f32(n));
            fp_fsqrt(RV_FT0, RV_FT0, !node_f32(n));
            fp_store_wire(core, i, RV_FT0, node_f32(n));
            break;
        case OP_FFLOOR: {
            bool dbl = !node_f32(n);
            fp_load_wire(core, RV_FT0, n->in0, !dbl);
            fp_fcvt_w(RV_A0, RV_FT0, dbl, false, true);
            fp_fcvt_from_w(RV_FT1, RV_A0, dbl, false);
            fp_cmp(RV_A1, RV_FT0, RV_FT1, 1, dbl);   /* x < trunc(x) */
            uint32_t at = branch_placeholder(0, RV_A1, RV_ZERO);
            /* one must be subtracted: build 1.0 in FT2 */
            if (dbl) {
                /* store 1.0 bits into the dst slot and load them */
                li32(RV_A2, 0);
                store_wire(core, i, RV_A2);
                li32(RV_A2, 0x3FF00000u);
                sw_at(RV_A2, slot_disp(dst) + 4);
                fp_load(RV_FT2, dst, false);
            } else {
                li32(RV_A2, 0x3F800000u);
                fp_fmv_wx(RV_FT2, RV_A2);
            }
            fp_arith((dbl ? 0x05u : 0x04u), RV_FT1, RV_FT1, RV_FT2); /* trunc - 1 */
            patch_b(at, s_off);
            fp_store_wire(core, i, RV_FT1, !dbl);
            break;
        }
        case OP_FMIN:
        case OP_FMAX: {
            bool dbl = !node_f32(n);
            fp_load_wire(core, RV_FT0, n->in0, !dbl);
            fp_load_wire(core, RV_FT1, n->in1, !dbl);
            if (n->op == OP_FMIN) fp_fmin(RV_FT0, RV_FT0, RV_FT1, dbl);
            else                  fp_fmax(RV_FT0, RV_FT0, RV_FT1, dbl);
            fp_store_wire(core, i, RV_FT0, !dbl);
            break;
        }
        case OP_DSP_FMADD:
        case OP_DSP_FMSUB: {
            bool dbl = !node_f32(n);
            uint32_t fmt = dbl ? 1u : 0u;
            fp_load_wire(core, RV_FT0, n->in0, !dbl);
            fp_load_wire(core, RV_FT1, n->in1, !dbl);
            fp_load_wire(core, RV_FT2, n->in2, !dbl);
            if (n->op == OP_DSP_FMADD)
                emit32(enc_fma(0x43u, fmt, RV_FT2, RV_FT1, RV_FT0, 0, RV_FT0));
            else
                emit32(enc_fma(0x4Bu, fmt, RV_FT2, RV_FT1, RV_FT0, 0, RV_FT0)); /* fnmsub */
            fp_store_wire(core, i, RV_FT0, !dbl);
            break;
        }
        case OP_FCMP: {
            bool dbl = !node_f32(n);
            fp_load_wire(core, RV_FT0, n->in0, !dbl);
            fp_load_wire(core, RV_FT1, n->in1, !dbl);
            uint32_t f3;
            bool swap = false, inv = false;
            switch (n->aux) {
            case CC_EQ: f3 = 2; break;
            case CC_NE: f3 = 2; inv = true; break;
            case CC_LT: f3 = 1; break;
            case CC_LE: f3 = 0; break;
            case CC_GT: f3 = 1; swap = true; break;
            case CC_GE: f3 = 0; swap = true; break;
            default:    f3 = 2; break;
            }
            fp_cmp(RV_A0, swap ? RV_FT1 : RV_FT0, swap ? RV_FT0 : RV_FT1, f3, dbl);
            if (inv) rv_xori(RV_A0, RV_A0, 1);
            store_wire(core, i, RV_A0);
            break;
        }
        case OP_BR_FCMP: {
            bool dbl = !node_f32(n);
            fp_load_wire(core, RV_FT0, n->in0, !dbl);
            fp_load_wire(core, RV_FT1, n->in1, !dbl);
            uint32_t f3;
            bool swap = false, branch_true = true;
            switch (n->aux) {
            case CC_EQ: f3 = 2; break;
            case CC_NE: f3 = 2; branch_true = false; break;
            case CC_LT: f3 = 1; break;
            case CC_LE: f3 = 0; break;
            case CC_GT: f3 = 1; swap = true; break;
            case CC_GE: f3 = 0; swap = true; break;
            default:    f3 = 2; break;
            }
            fp_cmp(RV_A0, swap ? RV_FT1 : RV_FT0, swap ? RV_FT0 : RV_FT1, f3, dbl);
            emit_long_branch(branch_true ? 0u : 1u, RV_A0, RV_ZERO, (uint32_t)n->imm);
            break;
        }
        case OP_ITOF:
        case OP_UTOF: {
            bool dbl = !node_f32(n);
            load_wire(core, RV_A0, n->in0);
            fp_fcvt_from_w(RV_FT0, RV_A0, dbl, n->op == OP_UTOF);
            fp_store_wire(core, i, RV_FT0, !dbl);
            break;
        }
        case OP_FTOI:
        case OP_FTOU: {
            bool dbl = !node_f32(n);
            fp_load_wire(core, RV_FT0, n->in0, !dbl);
            fp_fcvt_w(RV_A0, RV_FT0, dbl, n->op == OP_FTOU, true);
            store_wire(core, i, RV_A0);
            break;
        }
        case OP_F32_TO_F64:
            fp_load_wire(core, RV_FT0, n->in0, true);
            fp_cvt_d_s(RV_FT0, RV_FT0);
            fp_store_wire(core, i, RV_FT0, false);
            break;
        case OP_F64_TO_F32:
            fp_load_wire(core, RV_FT0, n->in0, false);
            fp_cvt_s_d(RV_FT0, RV_FT0);
            fp_store_wire(core, i, RV_FT0, true);
            break;
        case OP_STACK_ADDR:
            add_imm32(RV_A0, RV_S0, (int32_t)n->imm - (int32_t)s_frame_bytes, RV_T0);
            store_wire(core, i, RV_A0);
            break;
        case OP_ALLOCA:
            /* The size is a 64-bit value: a handle to an 8-byte object, so
             * read its low word. */
            load_wire(core, RV_A0, n->in0);
            rv_lw(RV_A0, RV_A0, 0);
            rv_addi(RV_A0, RV_A0, 7);
            rv_andi(RV_A0, RV_A0, -8);
            rv_sub(RV_SP, RV_SP, RV_A0);
            rv_mv(RV_A0, RV_SP);
            store_wire(core, i, RV_A0);
            break;
        case OP_STR_ADDR:
            emit_pc_addr(RFIX_STR, (uint32_t)n->imm, RV_A0);
            store_wire(core, i, RV_A0);
            break;
        case OP_GLOB_ADDR:
            emit_pc_addr(RFIX_GLOB, (uint32_t)n->imm, RV_A0);
            store_wire(core, i, RV_A0);
            break;
        case OP_TLS_ADDR: {
            if (n->aux)
                cf_die(0, "RV32 hosted TLS: extern thread-local is not supported yet");
            if (g_cf.cli_flags & CLI_SHARED) {
                /* a0 = __tls_get_addr(&tls_index) */
                add_fixup(RFIX_OBJ_TLS, s_off, (uint32_t)n->imm);
                rv_lui(RV_A0, 0);
                rv_addi(RV_A0, RV_A0, 0);
                add_fixup(RFIX_EXTERN_CALL, s_off, cf_elf32_tls_resolver());
                rv_jal(RV_RA, 0);
                store_wire(core, i, RV_A0);
                break;
            }
            /* a0 = tp, a1 = TP-relative offset loaded from a linker GOT slot. */
            rv_addi(RV_A0, 4u, 0); /* mv a0, tp */
            add_fixup(RFIX_OBJ_TLS, s_off, (uint32_t)n->imm);
            rv_lui(RV_A1, 0);
            rv_addi(RV_A1, RV_A1, 0);
            rv_lw(RV_A1, RV_A1, 0);
            rv_add(RV_A0, RV_A0, RV_A1);
            store_wire(core, i, RV_A0);
            break;
        }
        case OP_CORE_ADDR:
            if (n->aux == 1) {
                if (!obj_mode()) cf_die(0, "RV32: external function addresses require object mode");
                uint32_t at = s_off;
                rv_lui(RV_A0, 0);
                rv_addi(RV_A0, RV_A0, 0);
                add_fixup(RFIX_OBJ_EXTERN, at, (uint32_t)n->imm);
            } else {
                emit_pc_addr(RFIX_CORE_ADDR, (uint32_t)n->imm, RV_A0);
            }
            store_wire(core, i, RV_A0);
            break;
        case OP_MEM_LD: {
            uint8_t mk = (uint8_t)(n->aux & 0x0Fu);
            emit_mem_addr(core, n);
            if (mk == MEM_F32) { fp_flw(RV_FT0, RV_A0, 0); fp_store_wire(core, i, RV_FT0, true); break; }
            if (mk == MEM_F64) { fp_fld(RV_FT0, RV_A0, 0); fp_store_wire(core, i, RV_FT0, false); break; }
            switch (mk) {
            case MEM_I8:  rv_lb(RV_A0, RV_A0, 0); break;
            case MEM_U8:  rv_lbu(RV_A0, RV_A0, 0); break;
            case MEM_I16: rv_lh(RV_A0, RV_A0, 0); break;
            case MEM_U16: rv_lhu(RV_A0, RV_A0, 0); break;
            case MEM_I32:
            case MEM_U32: rv_lw(RV_A0, RV_A0, 0); break;
            case MEM_I64: {
                /* Materialise the loaded 8-byte object in the destination
                 * slot and return its address as the wide-int handle. */
                uint16_t dslot = expr_slot(core, i);
                int32_t d = slot_disp(dslot);
                rv_lw(RV_A1, RV_A0, 0);
                rv_lw(RV_A2, RV_A0, 4);
                sw_at(RV_A1, d);
                sw_at(RV_A2, d + 4);
                li32(RV_A0, (uint32_t)d);
                rv_add(RV_A0, RV_S0, RV_A0);
                break;
            }
            default: cf_die(0, "RV32: 64-bit memory loads are not supported yet");
            }
            store_wire(core, i, RV_A0);
            break;
        }
        case OP_MEM_ST: {
            uint8_t mk = (uint8_t)(n->aux & 0x0Fu);
            emit_mem_addr(core, n);
            if (mk == MEM_F32) { fp_load_wire(core, RV_FT0, n->in2, true); fp_fsw(RV_FT0, RV_A0, 0); break; }
            if (mk == MEM_F64) { fp_load_wire(core, RV_FT0, n->in2, false); fp_fsd(RV_FT0, RV_A0, 0); break; }
            load_wire(core, RV_A1, n->in2);
            switch (mk) {
            case MEM_I8:
            case MEM_U8:  rv_sb(RV_A1, RV_A0, 0); break;
            case MEM_I16:
            case MEM_U16: rv_sh(RV_A1, RV_A0, 0); break;
            case MEM_I32:
            case MEM_U32: rv_sw(RV_A1, RV_A0, 0); break;
            case MEM_I64: {
                /* A constant is still a single 64-bit pool value; anything
                 * else is a handle on an 8-byte object (copy word for word,
                 * which keeps the target's native word order). */
                const Node *vn = &g_cf.nodes[n->in2];
                if (vn->op == OP_CONST) {
                    uint64_t bits = (uint64_t)g_cf.consts[vn->imm];
                    li32(RV_A1, (uint32_t)bits);
                    li32(RV_A2, (uint32_t)(bits >> 32));
                } else {
                    rv_lw(RV_A2, RV_A1, 4);
                    rv_lw(RV_A1, RV_A1, 0);
                }
                rv_sw(RV_A1, RV_A0, 0);
                rv_sw(RV_A2, RV_A0, 4);
                break;
            }
            default: cf_die(0, "RV32: 64-bit memory stores are not supported yet");
            }
            break;
        }
        case OP_MEM_BLOCK:
            if (n->imm == 0) break;
            load_wire(core, RV_A0, n->in0);
            if (n->in1 != 0xffffu) load_wire(core, RV_A1, n->in1);
            li32(RV_A2, (uint32_t)n->imm);
            {
                uint32_t loop = s_off;
                if (n->in1 != 0xffffu) { rv_lbu(RV_A3, RV_A1, 0); rv_addi(RV_A1, RV_A1, 1); }
                else                  rv_addi(RV_A3, RV_ZERO, 0);
                rv_sb(RV_A3, RV_A0, 0);
                rv_addi(RV_A0, RV_A0, 1);
                rv_addi(RV_A2, RV_A2, -1);
                {
                    int32_t disp = (int32_t)loop - (int32_t)s_off;
                    rv_bne(RV_A2, RV_ZERO, disp);
                }
            }
            break;
        case OP_PEEK8:
        case OP_PEEK32:
            load_wire(core, RV_A0, n->in0);
            if (n->op == OP_PEEK8) rv_lbu(RV_A0, RV_A0, 0);
            else                  rv_lw(RV_A0, RV_A0, 0);
            store_wire(core, i, RV_A0);
            break;
        case OP_POKE8:
        case OP_POKE32:
            load_wire(core, RV_A0, n->in0);
            load_wire(core, RV_A1, n->in1);
            if (n->op == OP_POKE8) rv_sb(RV_A1, RV_A0, 0);
            else                  rv_sw(RV_A1, RV_A0, 0);
            break;
        case OP_ATOMIC_FENCE:
            rv_fence();
            break;
        case OP_ATOMIC_LD:
        case OP_ATOMIC_ST:
        case OP_ATOMIC_ADD:
        case OP_ATOMIC_RMW:
        case OP_ATOMIC_CAS:
            rv32_atomic(core, n);
            break;
        case OP_ARG: {
            bool fp = (n->flags & FLAG_FLOAT) != 0;
            if (s_argc < MAX_CALL_ARGS)
                s_args[s_argc++] = (Rv32Arg){ n->in0,
                                             (uint8_t)(fp ? n->next != UINT16_MAX : n->imm == 8),
                                             (uint8_t)fp,
                                             (uint8_t)(fp && (n->flags & FLAG_F32)) };
            break;
        }
        case OP_CORE_CALL:
        case OP_CORE_TAIL: {
            uint32_t arg_stk = flush_args(core);
            add_fixup(RFIX_CORE_CALL, s_off, (uint32_t)n->imm);
            rv_jal(RV_RA, 0);
            if (arg_stk > 0u) add_imm32(RV_SP, RV_SP, (int32_t)arg_stk, RV_T0);
            if (n->op == OP_CORE_TAIL) {
                emit_epilogue();
            } else {
                store_call_result(core, n, i);
            }
            break;
        }
        case OP_CALL_IND: {
            load_wire(core, RV_T2, n->in0);
            uint32_t arg_stk = flush_args(core);
            rv_jalr(RV_RA, RV_T2, 0);
            if (arg_stk > 0u) add_imm32(RV_SP, RV_SP, (int32_t)arg_stk, RV_T0);
            store_call_result(core, n, i);
            break;
        }
        case OP_EXTERN_CALL: {
            const char *fn = g_cf.externs[n->imm].name;
            uint32_t arg_stk = flush_args(core);
            if (obj_mode()) {
                add_fixup(RFIX_EXTERN_CALL, s_off, (uint32_t)n->imm);
                rv_jal(RV_RA, 0);
                if (arg_stk > 0u) add_imm32(RV_SP, RV_SP, (int32_t)arg_stk, RV_T0);
                store_call_result(core, n, i);
                break;
            }
            if (strcmp(fn, "putchar") == 0) {
                /* NS16550A UART on QEMU's RISC-V virt machine. */
                li32(RV_T0, 0x10000000u);
                rv_sb(RV_A0, RV_T0, 0);
                rv_addi(RV_A0, RV_ZERO, 0);
            } else if (strcmp(fn, "exit") == 0 || strcmp(fn, "_exit") == 0 ||
                       strcmp(fn, "abort") == 0 || strcmp(fn, "cpu_poweroff") == 0) {
                /* SiFive test finisher: write FINISHER_PASS and spin. */
                li32(RV_T0, 0x100000u);
                li32(RV_T1, 0x5555u);
                rv_sw(RV_T1, RV_T0, 0);
                rv_jal(RV_ZERO, 0);
            } else if (strcmp(fn, "cf_run_parallel") == 0) {
                cf_die(0, "RV32: cf_run_parallel is not supported yet");
            } else {
                cf_die(0, "RV32: extern call '%s' is not available in --bare-metal mode", fn);
            }
            if (arg_stk > 0u) add_imm32(RV_SP, RV_SP, (int32_t)arg_stk, RV_T0);
            store_call_result(core, n, i);
            break;
        }
        case OP_JMP:
            add_fixup(RFIX_JMP, s_off, (uint32_t)n->imm);
            rv_jal(RV_ZERO, 0);
            break;
        case OP_JMP_IND:
            load_wire(core, RV_A0, n->in0);
            rv_jalr(RV_ZERO, RV_A0, 0);
            break;
        case OP_LABEL_ADDR:
            emit_pc_addr(RFIX_LABEL_ADDR, (uint32_t)n->imm, RV_A0);
            store_wire(core, i, RV_A0);
            break;
        case OP_SWITCH_TBL: {
            uint32_t tid = (uint32_t)n->imm;
            uint32_t cnt = g_cf.switch_tables[tid].count;
            uint32_t def = g_cf.switch_tables[tid].default_lbl;
            int64_t  min_v = g_cf.switch_tables[tid].min_val;
            uint32_t entry_off = g_cf.switch_tables[tid].entry_offset;
            load_wire(core, RV_A0, n->in0);
            if (min_v != 0) add_imm32(RV_A0, RV_A0, (int32_t)(0 - min_v), RV_T0);
            li32(RV_T0, cnt);
            emit_long_branch(6u, RV_A0, RV_T0, def);  /* bltu a0, t0, next; else default */
            uint32_t at = s_off;
            rv_auipc(RV_T1, 0);                        /* t1 = A */
            rv_slli(RV_T2, RV_A0, 2);
            rv_add(RV_T2, RV_T1, RV_T2);
            /* table follows the jalr: offset = table - A */
            uint32_t lw_at_off = s_off;
            rv_lw(RV_T3, RV_T2, 0);
            rv_add(RV_T1, RV_T1, RV_T3);
            rv_jalr(RV_ZERO, RV_T1, 0);
            if (s_off & 2u) emit16(rvc_nop());   /* 4-byte-align the jump table */
            uint32_t table = s_off;
            {
                uint32_t w, delta = table - at;
                memcpy(&w, s_buf + lw_at_off, 4);
                w = (w & 0x000FFFFFu) | ((delta & 0xFFFu) << 20);
                memcpy(s_buf + lw_at_off, &w, 4);
            }
            for (uint32_t k = 0; k < cnt; k++) {
                add_fixup_extra(RFIX_SWITCH_ENTRY, s_off,
                                g_cf.switch_labels[entry_off + k], at);
                emit32(0);
            }
            break;
        }
        case OP_BRZ:
        case OP_BRNZ:
            load_wire(core, RV_A0, n->in0);
            emit_long_branch(n->op == OP_BRZ ? 1u : 0u, RV_A0, RV_ZERO, (uint32_t)n->imm);
            break;
        case OP_BR_CMP:
            load_wire(core, RV_A0, n->in0);
            load_wire(core, RV_A1, n->in1);
            emit_cmp_branch((uint8_t)n->aux, RV_A0, RV_A1, (uint32_t)n->imm);
            break;
        case OP_BR_CMP_IMM:
            load_wire(core, RV_A0, n->in0);
            li32(RV_A1, (uint32_t)(int32_t)(int16_t)n->next);
            emit_cmp_branch((uint8_t)n->aux, RV_A0, RV_A1, (uint32_t)n->imm);
            break;
        case OP_RET:
            if (n->in0 != 0xffffu) {
                if (n->flags & FLAG_FLOAT) {
                    fp_load_wire(core, RV_FA0, n->in0, node_f32(n));
                } else if (n->imm == 8) {
                    load_wire(core, RV_A0, n->in0);
                    rv_lw(RV_A1, RV_A0, 4);
                    rv_lw(RV_A0, RV_A0, 0);
                } else {
                    load_wire(core, RV_A0, n->in0);
                }
            } else {
                rv_addi(RV_A0, RV_ZERO, 0);
            }
            emit_epilogue();
            break;
        case OP_CSR_READ:
            emit32(rv32_csr_word((uint32_t)n->imm, 0, 2, RV_A0));
            store_wire(core, i, RV_A0);
            break;
        case OP_CSR_WRITE:
        case OP_CSR_SET:
        case OP_CSR_CLEAR: {
            load_wire(core, RV_A0, n->in0);
            uint32_t f3 = (n->op == OP_CSR_WRITE) ? 1u : (n->op == OP_CSR_SET) ? 2u : 3u;
            emit32(rv32_csr_word((uint32_t)n->imm, RV_A0, f3, 0));
            break;
        }
        case OP_IRQ_ENABLE:
            emit32(rv32_csr_word(0x300u, 8u, 6u, 0));
            break;
        case OP_IRQ_DISABLE:
            emit32(rv32_csr_word(0x300u, 8u, 7u, 0));
            break;
        case OP_SYSCALL: {
            load_wire(core, 13u, n->in0);    /* a3 = syscall number */
            load_wire(core, RV_A0, n->in1);  /* a0 = argument */
            emit32(0x00000073u);             /* ecall */
            store_wire(core, i, RV_A0);
            break;
        }
        case OP_ENTER_USER: {
            load_wire(core, RV_A0, n->in0);  /* entry */
            load_wire(core, RV_A1, n->in1);  /* user sp */
            emit32(rv32_csr_word(0x341u, RV_A0, 1, 0)); /* csrw mepc, a0 */
            li32(RV_A2, 0x1800u);
            emit32(rv32_csr_word(0x300u, RV_A2, 3, 0)); /* csrc mstatus, a2 */
            li32(RV_A2, 0x80u);
            emit32(rv32_csr_word(0x300u, RV_A2, 2, 0)); /* csrs mstatus, a2 */
            li32(RV_A2, 0xFFFFFFFFu);
            emit32(rv32_csr_word(0x3B0u, RV_A2, 1, 0)); /* pmpaddr0 */
            li32(RV_A2, 0x1Fu);                         /* NAPOT, RWX */
            emit32(rv32_csr_word(0x3A0u, RV_A2, 1, 0)); /* pmpcfg0 */
            rv_mv(RV_SP, RV_A1);
            emit32(0x30200073u);                        /* mret -> U-mode */
            break;
        }
        case OP_CTX_SWITCH: {
            /* Frame (56 bytes): [0]=resume pc, [4]=ra, [8..52]=s0..s11. */
            load_wire(core, RV_T1, n->in0);
            load_wire(core, RV_T2, n->in1);
            rv_addi(RV_SP, RV_SP, -56);
            uint32_t pc_off = s_off;
            emit32(enc_u(0, RV_T0, 0x17));             /* auipc t0, 0 */
            emit32(enc_i(0, RV_T0, 0, RV_T0, 0x13));   /* addi t0, t0, delta */
            rv_sw(RV_T0, RV_SP, 0);
            rv_sw(RV_RA, RV_SP, 4);
            rv_sw(RV_S0, RV_SP, 8);
            rv_sw(9, RV_SP, 12);
            rv_sw(18, RV_SP, 16);
            rv_sw(19, RV_SP, 20);
            rv_sw(20, RV_SP, 24);
            rv_sw(21, RV_SP, 28);
            rv_sw(22, RV_SP, 32);
            rv_sw(23, RV_SP, 36);
            rv_sw(24, RV_SP, 40);
            rv_sw(25, RV_SP, 44);
            rv_sw(26, RV_SP, 48);
            rv_sw(27, RV_SP, 52);
            rv_sw(RV_SP, RV_T1, 0);
            rv_mv(RV_SP, RV_T2);
            rv_lw(RV_T0, RV_SP, 0);
            rv_lw(RV_RA, RV_SP, 4);
            rv_lw(RV_S0, RV_SP, 8);
            rv_lw(9, RV_SP, 12);
            rv_lw(18, RV_SP, 16);
            rv_lw(19, RV_SP, 20);
            rv_lw(20, RV_SP, 24);
            rv_lw(21, RV_SP, 28);
            rv_lw(22, RV_SP, 32);
            rv_lw(23, RV_SP, 36);
            rv_lw(24, RV_SP, 40);
            rv_lw(25, RV_SP, 44);
            rv_lw(26, RV_SP, 48);
            rv_lw(27, RV_SP, 52);
            rv_addi(RV_SP, RV_SP, 56);
            rv_jalr(RV_ZERO, RV_T0, 0);
            uint32_t delta = s_off - pc_off;
            uint32_t hi = (((uint32_t)delta + 0x800u) >> 12) & 0xFFFFFu;
            uint32_t lo = (uint32_t)delta & 0xFFFu;
            uint32_t w0, w1;
            memcpy(&w0, s_buf + pc_off, 4);
            memcpy(&w1, s_buf + pc_off + 4, 4);
            w0 = (w0 & 0xFFFu) | (hi << 12);
            w1 = (w1 & 0xFFFFFu) | (lo << 20);
            memcpy(s_buf + pc_off, &w0, 4);
            memcpy(s_buf + pc_off + 4, &w1, 4);
            break;
        }
        case OP_BREAKPOINT:
            emit32(0x00100073u); /* ebreak */
            break;
        case OP_WFI:
            rv_wfi();
            break;
        case OP_POWEROFF:
            li32(RV_T0, 0x100000u);
            li32(RV_T1, 0x5555u);
            rv_sw(RV_T1, RV_T0, 0);
            rv_jal(RV_ZERO, 0);
            break;
        default:
            cf_die(0, "RV32: unsupported IR opcode %u", n->op);
        }
    }

    /* Resolve intra-core branches, label addresses and switch tables. */
    for (uint32_t fi = core_fix_start; fi < s_fix_cnt; fi++) {
        Rv32Fixup f = s_fix[fi];
        if (f.kind == RFIX_BRANCH) {
            uint32_t target = s_lbl[f.target];
            int32_t disp = (int32_t)target - (int32_t)f.off;
            if (disp < -4096 || disp > 4094)
                cf_die(0, "RV32: branch displacement out of range (%d)", disp);
            uint32_t old, w;
            memcpy(&old, s_buf + f.off, 4);
            w = enc_b(disp, (old >> 20) & 0x1Fu, (old >> 15) & 0x1Fu, (old >> 12) & 7u);
            memcpy(s_buf + f.off, &w, 4);
        } else if (f.kind == RFIX_JMP) {
            uint32_t target = s_lbl[f.target];
            int32_t disp = (int32_t)target - (int32_t)f.off;
            if (disp < -(1 << 20) || disp > (1 << 20) - 2)
                cf_die(0, "RV32: jump displacement out of range (%d)", disp);
            uint32_t w = enc_j(disp, RV_ZERO);
            memcpy(s_buf + f.off, &w, 4);
        } else if (f.kind == RFIX_LABEL_ADDR) {
            patch_pcrel(f.off, s_lbl[f.target]);
        } else if (f.kind == RFIX_SWITCH_ENTRY) {
            uint32_t word = s_lbl[f.target] - f.extra;
            memcpy(s_buf + f.off, &word, 4);
        }
    }
}

void cf_bitstream_emit_rv32(void) {
    s_buf = g_cf.jit_buf;
    s_off = 0;
    s_cap = JIT_BUF_SIZE;
    s_fix_cnt = 0;
    memset(s_lbl, 0, sizeof(s_lbl));
    memset(s_all_lbl, 0, sizeof(s_all_lbl));

    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        if (g_cf.cores[c].is_defined) emit_core(&g_cf.cores[c]);
    }

    g_cf.jit_len = s_off;
    /* The code is PC-relative. Point string and global accesses at the
     * data-bus alias of the bytes following the text. */
    uint32_t str_base = g_cf.jit_len + (g_cf.rv32_dram_base - g_cf.rv32_ram_base);
    uint32_t glob_base = (str_base + g_cf.str_used + 7u) & ~7u;   /* match the image: 64-bit globals are 8-byte aligned */

    for (uint32_t fi = 0; fi < s_fix_cnt; fi++) {
        Rv32Fixup f = s_fix[fi];
        if (f.kind == RFIX_BRANCH || f.kind == RFIX_JMP ||
            f.kind == RFIX_LABEL_ADDR || f.kind == RFIX_SWITCH_ENTRY) continue;
        if (obj_mode()) continue; /* the linker owns these relocations */
        if (f.kind == RFIX_CORE_CALL) {
            uint32_t target = g_cf.cores[f.target].jit_offset;
            int32_t disp = (int32_t)target - (int32_t)f.off;
            if (disp < -(1 << 20) || disp > (1 << 20) - 2)
                cf_die(0, "RV32: core call displacement out of range (%d)", disp);
            uint32_t w = enc_j(disp, RV_RA);
            memcpy(s_buf + f.off, &w, 4);
        } else {
            uint32_t target = 0;
            if (f.kind == RFIX_STR) target = str_base + f.target;
            else if (f.kind == RFIX_GLOB) target = glob_base + f.target;
            else if (f.kind == RFIX_CORE_ADDR) target = g_cf.cores[f.target].jit_offset;
            patch_pcrel(f.off, target);
        }
    }
}

/* ---- Relocation records for the ELF32 RISC-V object writer ---------------- */
uint32_t cf_rv32_fixup_count(void) { return s_fix_cnt; }

void cf_rv32_fixup_get(uint32_t index, uint32_t *off, uint32_t *kind, uint32_t *target) {
    if (index >= s_fix_cnt) return;
    *off = s_fix[index].off;
    *kind = s_fix[index].kind;
    *target = s_fix[index].target;
}

uint32_t cf_rv32_label_offset(uint32_t label) {
    return label < MAX_LABELS ? s_all_lbl[label] : 0u;
}
