/* ============================================================================
 * CFabric - MIPS32 (big-endian, ILP32) Bitstream Emitter
 *
 * A spill-all emitter like ARM32/RV32/PPC32: every wire lives in a frame slot,
 * the frame pointer is $fp (r30) and slots hang below it at 8-byte spacing.
 * Local memory (64-bit objects, VLAs) sits below the slots.
 *
 * Calling convention: the O32 ABI - $a0-$a3 arguments (a 64-bit integer takes
 * an even-aligned pair, high word first), $v0/$v1 result, $s0-$s7 callee
 * saved, $sp stack (8-byte aligned, argument area at 0($sp)), $ra for return.
 *
 * Delay slots: every branch, jump and jump-register is followed by a NOP in
 * its delay slot.  Filling delay slots is a later optimisation.
 *
 * Verified against QEMU's `malta` machine: console is the FPGA 16550 UART at
 * BM_MIPS32_UART (connected to the third serial port) and the image loads in
 * kseg0 at BM_MIPS32_BASE.  64-bit integers use the frontend's limb lowering
 * (ty_is_wide_int).
 * ============================================================================ */
#include "cfabric_ir.h"

#include <string.h>

/* Registers (O32 names). */
#define ZERO 0u
#define AT   1u
#define V0   2u
#define V1   3u
#define A0   4u
#define A1   5u
#define A2   6u
#define A3   7u
#define T0   8u
#define T1   9u
#define T2   10u
#define T3   11u
#define T4   12u
#define T5   13u
#define T6   14u
#define T7   15u
#define T8   24u
#define T9   25u
#define SP   29u
#define FP   30u  /* frame pointer ($s8) */
#define RA   31u

/* FP registers (used by the floating-point milestone). */
#define F0   0u
#define F2   2u
#define F4   4u
#define F5   5u
#define F6   6u
#define F12  12u

/* Fixup kinds.  Mirrors the PPC32 set so the eventual ELF32 object writer can
 * consume the same records. */
enum Mips32FixKind {
    MFIX_BRANCH = CF_MIPS32_FIX_BRANCH, /* beq/bne, target is a label id */
    MFIX_JMP = CF_MIPS32_FIX_JMP,       /* j, target is a label id */
    MFIX_CORE_CALL = CF_MIPS32_FIX_CORE_CALL, /* jal to a core */
    MFIX_STR = CF_MIPS32_FIX_STR,       /* lui/addiu pair -> string pool */
    MFIX_GLOB = CF_MIPS32_FIX_GLOB,     /* lui/addiu pair -> data arena */
    MFIX_CORE_ADDR = CF_MIPS32_FIX_CORE_ADDR, /* lui/addiu pair -> a core's code */
    MFIX_LABEL_ADDR = CF_MIPS32_FIX_LABEL_ADDR, /* lui/addiu pair -> a code label */
    MFIX_TEXT_ADDR = CF_MIPS32_FIX_TEXT_ADDR,  /* lui/addiu pair -> an image offset */
    MFIX_SWITCH_ENTRY = CF_MIPS32_FIX_SWITCH_ENTRY, /* jump-table word */
    MFIX_EXTERN_CALL = CF_MIPS32_FIX_EXTERN_CALL,
    MFIX_OBJ_EXTERN = CF_MIPS32_FIX_OBJ_EXTERN
};

typedef struct {
    uint32_t off;
    uint32_t target;
    uint32_t extra;
    uint8_t  kind;
} Mips32Fixup;

typedef struct {
    uint16_t wire;
    uint8_t  wide;
    uint8_t  fp;
    uint8_t  f32;
} Mips32Arg;

static uint8_t    *s_buf;
static uint32_t    s_off;
static uint32_t    s_cap;
static uint32_t    s_lbl[MAX_LABELS];
static uint32_t    s_all_lbl[MAX_LABELS];
static Mips32Fixup s_fix[MAX_FIXUPS];
static uint32_t    s_fix_cnt;
static Mips32Arg   s_args[MAX_CALL_ARGS];
static uint32_t    s_argc;
static uint32_t    s_frame_bytes;
static uint32_t    s_core_start;
static uint32_t    s_slot_base = 16;   /* linkage + saved callee-saved registers */
static int         s_saved_count;
static uint8_t     s_saved_regs[8];

static bool obj_mode(void) { return (g_cf.cli_flags & CLI_HOSTED_OBJ) != 0; }

/* Where the emitted code is loaded in the final image. */
static uint32_t mips_code_base(void) {
    if (cf_target_psx()) return BM_PSX_CODE_BASE;
    if (cf_target_n64()) return BM_N64_CODE_BASE;
    return BM_MIPS32_CODE_BASE;
}

/* ---- base encoders ------------------------------------------------------- */

static void emit32(uint32_t insn) {
    if (s_off + 4u > s_cap) cf_die(0, "MIPS32 JIT buffer overflow");
    if (cf_mips_le()) {
        s_buf[s_off + 0] = (uint8_t)insn;
        s_buf[s_off + 1] = (uint8_t)(insn >> 8);
        s_buf[s_off + 2] = (uint8_t)(insn >> 16);
        s_buf[s_off + 3] = (uint8_t)(insn >> 24);
    } else {
        s_buf[s_off + 0] = (uint8_t)(insn >> 24);
        s_buf[s_off + 1] = (uint8_t)(insn >> 16);
        s_buf[s_off + 2] = (uint8_t)(insn >> 8);
        s_buf[s_off + 3] = (uint8_t)insn;
    }
    s_off += 4u;
}

/* R-type: rs, rt, rd, shamt, funct. */
static inline uint32_t enc_r(uint32_t rs, uint32_t rt, uint32_t rd, uint32_t sh, uint32_t fn) {
    return (rs << 21) | (rt << 16) | (rd << 11) | ((sh & 31u) << 6) | (fn & 0x3Fu);
}
/* I-type. */
static inline uint32_t enc_i(uint32_t op, uint32_t rs, uint32_t rt, int32_t imm) {
    return (op << 26) | (rs << 21) | (rt << 16) | ((uint32_t)imm & 0xFFFFu);
}
/* J-type. */
static inline uint32_t enc_j(uint32_t op, uint32_t target) {
    return (op << 26) | ((target >> 2) & 0x03FFFFFFu);
}
/* SPECIAL2. */
static inline uint32_t enc_s2(uint32_t rs, uint32_t rt, uint32_t rd, uint32_t fn) {
    return (0x1Cu << 26) | (rs << 21) | (rt << 16) | (rd << 11) | (fn & 0x3Fu);
}

/* ---- integer instructions ------------------------------------------------ */

static void m_nop(void)                     { emit32(0); }
static void m_addu(uint32_t rd, uint32_t a, uint32_t b) { emit32(enc_r(a, b, rd, 0, 0x21)); }
static void m_subu(uint32_t rd, uint32_t a, uint32_t b) { emit32(enc_r(a, b, rd, 0, 0x23)); }
static void m_and(uint32_t rd, uint32_t a, uint32_t b)  { emit32(enc_r(a, b, rd, 0, 0x24)); }
static void m_or(uint32_t rd, uint32_t a, uint32_t b)   { emit32(enc_r(a, b, rd, 0, 0x25)); }
static void m_xor(uint32_t rd, uint32_t a, uint32_t b)  { emit32(enc_r(a, b, rd, 0, 0x26)); }
static void m_nor(uint32_t rd, uint32_t a, uint32_t b)  { emit32(enc_r(a, b, rd, 0, 0x27)); }
static void m_slt(uint32_t rd, uint32_t a, uint32_t b)  { emit32(enc_r(a, b, rd, 0, 0x2a)); }
static void m_sltu(uint32_t rd, uint32_t a, uint32_t b) { emit32(enc_r(a, b, rd, 0, 0x2b)); }
static void m_sll(uint32_t rd, uint32_t rt, uint32_t sh) { emit32(enc_r(0, rt, rd, sh, 0x00)); }
static void m_srl(uint32_t rd, uint32_t rt, uint32_t sh) { emit32(enc_r(0, rt, rd, sh, 0x02)); }
static void m_sra(uint32_t rd, uint32_t rt, uint32_t sh) { emit32(enc_r(0, rt, rd, sh, 0x03)); }
static void m_sllv(uint32_t rd, uint32_t rt, uint32_t rs) { emit32(enc_r(rs, rt, rd, 0, 0x04)); }
static void m_srlv(uint32_t rd, uint32_t rt, uint32_t rs) { emit32(enc_r(rs, rt, rd, 0, 0x06)); }
static void m_srav(uint32_t rd, uint32_t rt, uint32_t rs) { emit32(enc_r(rs, rt, rd, 0, 0x07)); }
static void m_mult(uint32_t a, uint32_t b)  { emit32(enc_r(a, b, 0, 0, 0x18)); }
static void m_multu(uint32_t a, uint32_t b) { emit32(enc_r(a, b, 0, 0, 0x19)); }
static void m_div(uint32_t a, uint32_t b)   { emit32(enc_r(a, b, 0, 0, 0x1a)); }
static void m_divu(uint32_t a, uint32_t b)  { emit32(enc_r(a, b, 0, 0, 0x1b)); }
static void m_mfhi(uint32_t rd) { emit32(enc_r(0, 0, rd, 0, 0x10)); }
static void m_mflo(uint32_t rd) { emit32(enc_r(0, 0, rd, 0, 0x12)); }

static void m_addiu(uint32_t rt, uint32_t rs, int32_t imm) { emit32(enc_i(0x09, rs, rt, imm)); }
static void m_sltiu(uint32_t rt, uint32_t rs, int32_t imm) { emit32(enc_i(0x0b, rs, rt, imm)); }
static void m_andi(uint32_t rt, uint32_t rs, uint32_t imm) { emit32(enc_i(0x0c, rs, rt, (int32_t)imm)); }
static void m_ori(uint32_t rt, uint32_t rs, uint32_t imm)  { emit32(enc_i(0x0d, rs, rt, (int32_t)imm)); }
static void m_xori(uint32_t rt, uint32_t rs, uint32_t imm) { emit32(enc_i(0x0e, rs, rt, (int32_t)imm)); }
static void m_lui(uint32_t rt, uint32_t imm)               { emit32(enc_i(0x0f, 0, rt, (int32_t)imm)); }

static void m_lw(uint32_t rt, uint32_t base, int32_t off)  { emit32(enc_i(0x23, base, rt, off)); }
static void m_lb(uint32_t rt, uint32_t base, int32_t off)  { emit32(enc_i(0x20, base, rt, off)); }
static void m_lbu(uint32_t rt, uint32_t base, int32_t off) { emit32(enc_i(0x24, base, rt, off)); }
static void m_lh(uint32_t rt, uint32_t base, int32_t off)  { emit32(enc_i(0x21, base, rt, off)); }
static void m_lhu(uint32_t rt, uint32_t base, int32_t off) { emit32(enc_i(0x25, base, rt, off)); }
static void m_sw(uint32_t rt, uint32_t base, int32_t off)  { emit32(enc_i(0x2b, base, rt, off)); }
static void m_sb(uint32_t rt, uint32_t base, int32_t off)  { emit32(enc_i(0x28, base, rt, off)); }
static void m_sh(uint32_t rt, uint32_t base, int32_t off)  { emit32(enc_i(0x29, base, rt, off)); }

static void m_jr(uint32_t rs)  { emit32(enc_r(rs, 0, 0, 0, 0x08)); }
static void m_jalr(uint32_t rs) { emit32(enc_r(rs, 0, RA, 0, 0x09)); }

/* ---- floating point (COP1) ---------------------------------------------- */

#define FMT_S 16u
#define FMT_D 17u
#define FMT_W 20u

static inline uint32_t enc_fp(uint32_t fmt, uint32_t ft, uint32_t fs, uint32_t fd, uint32_t fn) {
    return (0x11u << 26) | (fmt << 21) | (ft << 16) | (fs << 11) | (fd << 6) | (fn & 0x3Fu);
}
static inline uint32_t enc_cop1x(uint32_t fr, uint32_t ft, uint32_t fs, uint32_t fd, uint32_t fn) {
    return (0x13u << 26) | (fr << 21) | (ft << 16) | (fs << 11) | (fd << 6) | (fn & 0x3Fu);
}

static void fp_arith(uint32_t fd, uint32_t fs, uint32_t ft, uint32_t fn, bool d) {
    emit32(enc_fp(d ? FMT_D : FMT_S, ft, fs, fd, fn));
}
static void fp_unary(uint32_t fd, uint32_t fs, uint32_t fn, bool d) {
    emit32(enc_fp(d ? FMT_D : FMT_S, 0, fs, fd, fn));
}
static void fp_mov(uint32_t fd, uint32_t fs, bool d)  { fp_unary(fd, fs, 6, d); }
static void fp_abs(uint32_t fd, uint32_t fs, bool d)  { fp_unary(fd, fs, 5, d); }
static void fp_neg(uint32_t fd, uint32_t fs, bool d)  { fp_unary(fd, fs, 7, d); }
static void fp_sqrt(uint32_t fd, uint32_t fs, bool d) { fp_unary(fd, fs, 4, d); }
/* cvt.w uses the FPU rounding mode; C conversions and trunc.w round toward
 * zero. */
static void fp_trunc_w(uint32_t fd, uint32_t fs, bool d) { emit32(enc_fp(d ? FMT_D : FMT_S, 0, fs, fd, 13)); }
static void fp_floor_w(uint32_t fd, uint32_t fs, bool d) { emit32(enc_fp(d ? FMT_D : FMT_S, 0, fs, fd, 15)); }
static void fp_cvt_s_w(uint32_t fd, uint32_t fs) { emit32(enc_fp(FMT_W, 0, fs, fd, 32)); }
static void fp_cvt_d_w(uint32_t fd, uint32_t fs) { emit32(enc_fp(FMT_W, 0, fs, fd, 33)); }
static void fp_cvt_s_d(uint32_t fd, uint32_t fs) { emit32(enc_fp(FMT_D, 0, fs, fd, 32)); }
static void fp_cvt_d_s(uint32_t fd, uint32_t fs) { emit32(enc_fp(FMT_S, 0, fs, fd, 33)); }
/* c.cond: 50 eq, 60 lt, 62 le (false for unordered, like C's <,<=,==). */
static void fp_cmp(uint32_t fs, uint32_t ft, bool d, uint32_t cond) {
    emit32(enc_fp(d ? FMT_D : FMT_S, ft, fs, 0, cond));
}
static void fp_bc1(bool t, int32_t off) {
    emit32((0x11u << 26) | (8u << 21) | ((t ? 1u : 0u) << 16) | ((uint32_t)off & 0xFFFFu));
    m_nop();
}
static void fp_mfc1(uint32_t rt, uint32_t fs) { emit32((0x11u << 26) | (0u << 21) | (rt << 16) | (fs << 11)); }
static void fp_mtc1(uint32_t rt, uint32_t fs) { emit32((0x11u << 26) | (4u << 21) | (rt << 16) | (fs << 11)); }
static void fp_cfc1(uint32_t rt)              { emit32((0x11u << 26) | (2u << 21) | (rt << 16) | (31u << 11)); }
static void fp_lwc1(uint32_t ft, uint32_t base, int32_t off) { emit32(enc_i(0x31, base, ft, off)); }
static void fp_swc1(uint32_t ft, uint32_t base, int32_t off) { emit32(enc_i(0x39, base, ft, off)); }
static void fp_ldc1(uint32_t ft, uint32_t base, int32_t off) { emit32(enc_i(0x35, base, ft, off)); }
static void fp_sdc1(uint32_t ft, uint32_t base, int32_t off) { emit32(enc_i(0x3d, base, ft, off)); }
static void fp_madd(uint32_t fd, uint32_t fs, uint32_t ft, uint32_t fr, bool d) {
    emit32(enc_cop1x(fr, ft, fs, fd, d ? 0x21u : 0x20u));
}

/* ---- pseudo-instructions ------------------------------------------------- */

static void li32(uint32_t rd, uint32_t val) {
    int32_t s = (int32_t)val;
    if (s >= -32768 && s <= 32767) { m_addiu(rd, ZERO, s); return; }
    m_lui(rd, val >> 16);
    if (val & 0xFFFFu) m_ori(rd, rd, val & 0xFFFFu);
}

static void add_imm32(uint32_t rd, uint32_t rs, int32_t imm) {
    if (imm == 0) { if (rd != rs) m_addu(rd, rs, ZERO); return; }
    if (imm >= -32768 && imm <= 32767) { m_addiu(rd, rs, imm); return; }
    li32(AT, (uint32_t)imm);
    m_addu(rd, rs, AT);
}

static void move_reg(uint32_t rd, uint32_t rs) { m_addu(rd, rs, ZERO); }

/* fp-relative word load/store, materialising large displacements when the
 * frame is bigger than a 16-bit signed immediate can reach. */
static void lw_at(uint32_t rd, int32_t off) {
    if (off >= -32768 && off <= 32767) { m_lw(rd, FP, off); return; }
    li32(AT, (uint32_t)off);
    m_addu(AT, FP, AT);
    m_lw(rd, AT, 0);
}
static void sw_at(uint32_t rs, int32_t off) {
    if (off >= -32768 && off <= 32767) { m_sw(rs, FP, off); return; }
    li32(AT, (uint32_t)off);
    m_addu(AT, FP, AT);
    m_sw(rs, AT, 0);
}
/* sp-relative word store (argument area during staging). */
static void sw_sp(uint32_t rs, int32_t off) {
    if (off >= -32768 && off <= 32767) { m_sw(rs, SP, off); return; }
    li32(AT, (uint32_t)off);
    m_addu(AT, SP, AT);
    m_sw(rs, AT, 0);
}

/* Slots live below the linkage/register-save area.  s_slot_base grows with the
 * callee-saved registers the allocator handed out. */
static int32_t slot_disp(uint16_t slot) { return -(int32_t)s_slot_base - (int32_t)slot * 8; }
static uint16_t expr_slot(const IPCore *core, uint16_t node_id) {
    return (uint16_t)(core->num_extra_flops + g_cf.nodes[node_id].next);
}
static void load_slot(uint32_t rd, uint16_t slot) { lw_at(rd, slot_disp(slot)); }
static void store_slot(uint16_t slot, uint32_t rs) { sw_at(rs, slot_disp(slot)); }

/* A wire (or Flip-Flop) either lives in a physical register $s0..$s7 chosen by
 * PnR or in a frame slot; these helpers hide the difference. */
static bool reg_home(uint8_t r) { return r < 32u; }

static void load_wire(const IPCore *core, uint32_t rd, uint16_t id) {
    const Node *w = &g_cf.nodes[id];
    if (reg_home(w->reg)) { if (w->reg != rd) move_reg(rd, w->reg); }
    else load_slot(rd, expr_slot(core, id));
}
static void store_wire(const IPCore *core, uint16_t id, uint32_t rs) {
    const Node *w = &g_cf.nodes[id];
    if (reg_home(w->reg)) { if (w->reg != rs) move_reg(w->reg, rs); }
    else store_slot(expr_slot(core, id), rs);
}
static void load_local(uint32_t rd, const FlopSlot *f) {
    if (reg_home(f->phys)) { if (f->phys != rd) move_reg(rd, f->phys); }
    else load_slot(rd, f->spill_idx);
}
static void store_local(const FlopSlot *f, uint32_t rs) {
    if (reg_home(f->phys)) { if (f->phys != rs) move_reg(f->phys, rs); }
    else store_slot(f->spill_idx, rs);
}

/* fp-relative FP load/store (f32 uses lwc1/swc1, f64 ldc1/sdc1). */
static void fp_load(uint32_t fd, uint16_t slot, bool f32) {
    int32_t off = slot_disp(slot);
    uint32_t base = FP;
    if (off < -32768 || off > 32767) { li32(AT, (uint32_t)off); m_addu(AT, FP, AT); base = AT; off = 0; }
    if (f32) fp_lwc1(fd, base, off); else fp_ldc1(fd, base, off);
}
static void fp_store(uint16_t slot, uint32_t fs, bool f32) {
    int32_t off = slot_disp(slot);
    uint32_t base = FP;
    if (off < -32768 || off > 32767) { li32(AT, (uint32_t)off); m_addu(AT, FP, AT); base = AT; off = 0; }
    if (f32) fp_swc1(fs, base, off); else fp_sdc1(fs, base, off);
}

/* A single-precision FP wire can live in a shared GPR home (the FPU register
 * file is separate, so the value is moved across with mtc1/mfc1).  Doubles
 * always spill: their pair home is reserved for Flip-Flops. */
static void fp_load_wire(const IPCore *core, uint32_t fd, uint16_t id, bool f32) {
    const Node *w = &g_cf.nodes[id];
    if (f32 && w->reg < 32u) { fp_mtc1(w->reg, fd); return; }
    fp_load(fd, expr_slot(core, id), f32);
}
static void fp_store_wire(const IPCore *core, uint16_t id, uint32_t fs, bool f32) {
    const Node *w = &g_cf.nodes[id];
    if (f32 && w->reg < 32u) { fp_mfc1(w->reg, fs); return; }
    fp_store(expr_slot(core, id), fs, f32);
}

/* ---- fixups -------------------------------------------------------------- */

static void add_fixup(uint8_t kind, uint32_t off, uint32_t target) {
    if (s_fix_cnt >= MAX_FIXUPS) cf_die(0, "MIPS32 fixup table overflow");
    s_fix[s_fix_cnt++] = (Mips32Fixup){off, target, 0, kind};
}

/* lui rd, 0 ; ori rd, rd, 0 - patched with an absolute address at the end. */
static void emit_addr(uint8_t kind, uint32_t target, uint32_t rd) {
    uint32_t at = s_off;
    m_lui(rd, 0);
    if (obj_mode()) m_addiu(rd, rd, 0);   /* %hi/%lo pair for the linker */
    else            m_ori(rd, rd, 0);     /* absolute lui/ori pair */
    add_fixup(kind, at, target);
}

static uint32_t rd_insn(uint32_t at) {
    uint32_t w;
    memcpy(&w, s_buf + at, 4);
    return cf_mips_le() ? w : __builtin_bswap32(w);
}
static void wr_insn(uint32_t at, uint32_t w) {
    if (!cf_mips_le()) w = __builtin_bswap32(w);
    memcpy(s_buf + at, &w, 4);
}

static void patch_addr(uint32_t at, uint32_t value) {
    uint32_t w0 = rd_insn(at), w1 = rd_insn(at + 4);
    w0 = (w0 & 0xFFFF0000u) | ((value >> 16) & 0xFFFFu);
    w1 = (w1 & 0xFFFF0000u) | (value & 0xFFFFu);
    wr_insn(at, w0);
    wr_insn(at + 4, w1);
}

/* Object mode: the %hi/%lo addend lives in the instruction pair itself
 * (MIPS ELF uses REL, not RELA). */
static void patch_pair_addend(uint32_t at, uint32_t a) {
    uint32_t w0 = rd_insn(at), w1 = rd_insn(at + 4);
    w0 = (w0 & 0xFFFF0000u) | (((a + 0x8000u) >> 16) & 0xFFFFu);
    w1 = (w1 & 0xFFFF0000u) | (a & 0xFFFFu);
    wr_insn(at, w0);
    wr_insn(at + 4, w1);
}

/* Emit a branch with a placeholder displacement; returns the instruction
 * offset for patch_branch(). */
static uint32_t branch_placeholder(uint32_t op, uint32_t rs, uint32_t rt) {
    uint32_t at = s_off;
    emit32(enc_i(op, rs, rt, 0));
    m_nop();
    return at;
}
static void patch_branch(uint32_t at, uint32_t target) {
    int32_t disp = ((int32_t)target - (int32_t)(at + 4)) >> 2;
    if (disp < -32768 || disp > 32767)
        cf_die(0, "MIPS32: branch displacement out of range (%d)", disp);
    uint32_t w = rd_insn(at);
    w = (w & 0xFFFF0000u) | ((uint32_t)disp & 0xFFFFu);
    wr_insn(at, w);
}
/* Patch a j/jal's 26-bit target field (absolute address in bare-metal mode). */
static void patch_j(uint32_t at, uint32_t target) {
    uint32_t w = rd_insn(at);
    w = (w & 0xFC000000u) | ((target >> 2) & 0x03FFFFFFu);
    wr_insn(at, w);
}

/* ---- MIPS I (R3000A) lowerings ------------------------------------------- */

/* The R3000A has no SPECIAL2 instructions: lower MUL and CLZ. */
static void m_mul(uint32_t rd, uint32_t a, uint32_t b) {
    if (!cf_mips_mips1()) { emit32(enc_s2(a, b, rd, 0x02)); return; }
    m_mult(a, b);
    m_mflo(rd);
}
static void m_clz(uint32_t rd, uint32_t rt) {
    if (!cf_mips_mips1()) { emit32(enc_s2(rt, 0, rd, 0x20)); return; }
    /* rd = 32 when rt == 0, else the leading-zero count.  AT is the working
     * copy so rt may alias rd. */
    m_addu(AT, rt, ZERO);
    uint32_t at_zero = branch_placeholder(0x04, AT, ZERO);  /* beq AT, zero */
    m_addiu(rd, ZERO, 0);
    uint32_t loop = s_off;
    uint32_t bltz_at = s_off;
    emit32(enc_i(0x01, AT, 0, 0));      /* bltz AT -> done */
    m_sll(AT, AT, 1);                  /* delay slot: always executes */
    m_addiu(rd, rd, 1);
    uint32_t back = branch_placeholder(0x04, ZERO, ZERO);   /* b loop */
    uint32_t zero_lbl = s_off;
    m_addiu(rd, ZERO, 32);
    uint32_t done = s_off;
    patch_branch(at_zero, zero_lbl);
    patch_branch(bltz_at, done);
    patch_branch(back, loop);
}

/* ---- memory address ------------------------------------------------------ */

static void emit_mem_addr(const IPCore *core, const Node *n) {
    load_wire(core, T0, n->in0);
    if (n->in1 != 0xffffu) {
        load_wire(core, T1, n->in1);
        uint8_t sc = (uint8_t)((n->aux >> 4) & 3u);
        if (sc > 0u) m_sll(T1, T1, sc);
        m_addu(T0, T0, T1);
    }
    if (n->imm != 0) add_imm32(T0, T0, (int32_t)n->imm);
}

/* ---- epilogue ------------------------------------------------------------ */

static void emit_epilogue(void) {
    for (int k = 0; k < s_saved_count; k++)
        m_lw(s_saved_regs[k], FP, -12 - 4 * k);
    move_reg(SP, FP);
    m_lw(RA, SP, -4);
    m_lw(FP, SP, -8);
    m_jr(RA);
    m_nop();
}

/* ---- argument staging ---------------------------------------------------- */

static bool node_f32(const Node *n) { return (n->flags & FLAG_F32) != 0; }

static uint32_t flush_args(const IPCore *core) {
    uint32_t argc = s_argc;
    uint8_t  to_stack[MAX_CALL_ARGS];
    uint8_t  regno[MAX_CALL_ARGS];
    uint32_t stkoff[MAX_CALL_ARGS];
    uint32_t reg = 0, stack_off = 0;
    uint8_t  to_fp[MAX_CALL_ARGS];
    uint32_t fp_reg = 0;

    for (uint32_t k = 0; k < argc; k++) {
        to_stack[k] = 0;
        to_fp[k] = 0;
        regno[k] = 0;
        stkoff[k] = 0;
        if (s_args[k].fp) {
            /* O32 FP: even FP registers from f12, f14, ... */
            if (fp_reg < 8u) { to_fp[k] = 1; regno[k] = (uint8_t)fp_reg++; continue; }
            to_stack[k] = 1;
            stkoff[k] = stack_off;
            stack_off += s_args[k].f32 ? 4u : 8u;
            continue;
        }
        uint32_t need = s_args[k].wide ? 2u : 1u;
        if (s_args[k].wide && (reg & 1u)) reg++;
        if (reg + need <= 4u) {
            regno[k] = (uint8_t)reg;
            reg += need;
        } else {
            to_stack[k] = 1;
            if (s_args[k].wide && (stack_off & 4u)) stack_off += 4u;
            stkoff[k] = stack_off;
            stack_off += need * 4u;
        }
    }
    /* O32: the callee's argument area starts after the 16-byte home slots. */
    uint32_t total = (16u + stack_off + 7u) & ~7u;
    m_addiu(SP, SP, -(int32_t)total);

    for (uint32_t k = 0; k < argc; k++) {
        if (!to_stack[k]) continue;
        if (s_args[k].fp) {
            fp_load_wire(core, F4, s_args[k].wire, s_args[k].f32 != 0);
            if (s_args[k].f32) fp_swc1(F4, SP, (int32_t)stkoff[k] + 16);
            else               fp_sdc1(F4, SP, (int32_t)stkoff[k] + 16);
            continue;
        }
        load_wire(core, T0, s_args[k].wire);
        if (s_args[k].wide) {
            m_lw(T1, T0, 0);                    /* high word */
            sw_sp(T1, (int32_t)stkoff[k] + 16);
            m_lw(T1, T0, 4);                    /* low word */
            sw_sp(T1, (int32_t)stkoff[k] + 20);
        } else {
            sw_sp(T0, (int32_t)stkoff[k] + 16);
        }
    }
    for (uint32_t k = 0; k < argc; k++) {
        if (to_stack[k]) continue;
        if (to_fp[k]) { fp_load_wire(core, F12 + 2u * regno[k], s_args[k].wire, s_args[k].f32 != 0); continue; }
        if (s_args[k].wide) {
            load_wire(core, A0 + regno[k], s_args[k].wire);
            m_lw(A0 + (uint32_t)regno[k] + 1u, A0 + regno[k], 4);  /* low word */
            m_lw(A0 + regno[k], A0 + regno[k], 0);                 /* high word */
        } else {
            load_wire(core, A0 + regno[k], s_args[k].wire);
        }
    }
    s_argc = 0;
    return total;
}

static void store_call_result(const IPCore *core, const Node *n, uint16_t nid) {
    if (n->flags & FLAG_FLOAT) {
        /* FP result wires always spill, so the frame slot is still their home. */
        fp_store_wire(core, nid, F0, node_f32(n));
        return;
    }
    if (n->in2 != 0xffffu && n->in2 != WIRE_NONE) {
        load_wire(core, T0, n->in2);
        m_sw(V0, T0, 0);   /* high word */
        m_sw(V1, T0, 4);   /* low word */
        store_wire(core, nid, T0);
        return;
    }
    store_wire(core, nid, V0);
}

/* ---- comparisons --------------------------------------------------------- */

/* 0/1 value of `a <cc> b` in rd. */
static void cmp_value(uint8_t cc, uint32_t a, uint32_t b, uint32_t rd) {
    switch (cc) {
    case CC_EQ: m_xor(AT, a, b); m_sltiu(rd, AT, 1); break;
    case CC_NE: m_xor(AT, a, b); m_sltu(rd, ZERO, AT); break;
    case CC_LT: m_slt(rd, a, b); break;
    case CC_GE: m_slt(AT, a, b); m_xori(rd, AT, 1); break;
    case CC_GT: m_slt(rd, b, a); break;
    case CC_LE: m_slt(AT, b, a); m_xori(rd, AT, 1); break;
    case CC_LO: m_sltu(rd, a, b); break;
    case CC_HS: m_sltu(AT, a, b); m_xori(rd, AT, 1); break;
    case CC_HI: m_sltu(rd, b, a); break;
    case CC_LS: m_sltu(AT, b, a); m_xori(rd, AT, 1); break;
    default:    m_xor(AT, a, b); m_sltiu(rd, AT, 1); break;
    }
}

/* Branch to a label id when `a <cc> b` holds. */
static void emit_branch_cc(uint8_t cc, uint32_t a, uint32_t b, uint32_t lbl) {
    if (cc == CC_EQ) {
        add_fixup(MFIX_BRANCH, s_off, lbl);
        emit32(enc_i(0x04, a, b, 0)); m_nop();
        return;
    }
    if (cc == CC_NE) {
        add_fixup(MFIX_BRANCH, s_off, lbl);
        emit32(enc_i(0x05, a, b, 0)); m_nop();
        return;
    }
    cmp_value(cc, a, b, AT);
    add_fixup(MFIX_BRANCH, s_off, lbl);
    emit32(enc_i(0x05, AT, ZERO, 0)); m_nop();   /* bne at, zero */
}

/* ---- atomics ------------------------------------------------------------- */

/* One 32-bit atomic operation on MIPS32's load-linked/store-conditional pair.
 * in0 = address; LD/ST/ADD/RMW use in0/in1, CAS uses in0 = address,
 * in1 = expected-value pointer, in2 = desired.  imm = memory order, with the
 * RMW operation in the upper bits. */
static void mips_atomic(const IPCore *core, const Node *n) {
    if (cf_target_psx())
        cf_die(0, "PS1: atomics are not supported (the R3000A has no ll/sc)");
    uint16_t nid = (uint16_t)(n - g_cf.nodes);
    uint32_t width = cf_mem_width(n->aux);
    int order = n->imm & ((1u << ATOMIC_ORDER_BITS) - 1u);
    bool acquire = order != ATOMIC_RELAXED && order != ATOMIC_RELEASE;
    bool release = order >= ATOMIC_RELEASE;
    uint32_t fmask = width == 1u ? 0xFFu : width == 2u ? 0xFFFFu : 0xFFFFFFFFu;
    bool le = !cf_target_big_endian();

    load_wire(core, T0, n->in0);   /* address */

    if (n->op == OP_ATOMIC_LD) {
        if (width == 1u) m_lbu(T1, T0, 0);
        else if (width == 2u) m_lhu(T1, T0, 0);
        else m_lw(T1, T0, 0);
        if (acquire) emit32(0x0000000Fu);      /* sync */
        store_wire(core, nid, T1);
        return;
    }
    if (n->op == OP_ATOMIC_ST) {
        load_wire(core, T1, n->in1);
        if (release) emit32(0x0000000Fu);      /* sync */
        if (width == 1u) m_sb(T1, T0, 0);
        else if (width == 2u) m_sh(T1, T0, 0);
        else m_sw(T1, T0, 0);
        return;
    }

    /* Sub-word objects are updated inside their aligned word, so a
     * read-modify-write on a byte is atomic with respect to the whole word.
     * A little-endian target shifts by the byte offset; a big-endian one by
     * the distance from the word's top. */
    li32(V1, (int32_t)fmask);
    if (width != 4u) {
        m_andi(T6, T0, 3);
        m_sll(T6, T6, 3);
        if (!le) { li32(T7, (uint32_t)((4u - width) * 8u)); m_subu(T6, T7, T6); }
        li32(T5, -4);                  /* andi would zero-extend 0xfffc */
        m_and(T0, T0, T5);
    } else {
        li32(T6, 0);
    }
    m_sllv(T7, V1, T6);    /* field mask, in place */
    m_nor(V0, T7, ZERO);   /* its complement (xori zero-extends) */

    if (n->op == OP_ATOMIC_CAS) {
        load_wire(core, A2, n->in1);   /* expected pointer */
        load_wire(core, A3, n->in2);   /* desired value */
        m_and(A3, A3, V1);
        m_sllv(A3, A3, T6);            /* desired, in place */
        if (width == 1u) m_lbu(T5, A2, 0);
        else if (width == 2u) m_lhu(T5, A2, 0);
        else m_lw(T5, A2, 0);          /* expected value */
        uint32_t retry = s_off;
        emit32(enc_i(0x30, T0, T2, 0));            /* ll t2, 0(t0) */
        m_srlv(T3, T2, T6);
        m_and(T3, T3, V1);                         /* old field */
        uint32_t fail = branch_placeholder(0x05, T3, T5); /* bne t3, t5 -> fail */
        m_and(T2, T2, V0);
        m_or(T2, T2, A3);
        emit32(enc_i(0x38, T0, T2, 0));            /* sc t2, 0(t0) */
        uint32_t again = branch_placeholder(0x04, T2, ZERO); /* beq t2, zero -> retry */
        m_addiu(V0, ZERO, 1);
        uint32_t done = s_off;
        emit32(enc_i(0x04, ZERO, ZERO, 0)); m_nop();  /* b done */
        patch_branch(fail, s_off);
        if (width == 1u) m_sb(T3, A2, 0);
        else if (width == 2u) m_sh(T3, A2, 0);
        else m_sw(T3, A2, 0);                      /* *expected = old value */
        m_addiu(V0, ZERO, 0);
        patch_branch(done, s_off);
        patch_branch(again, retry);
        store_wire(core, nid, V0);
        return;
    }

    /* ADD / RMW: retry loop returning the old value. */
    load_wire(core, T1, n->in1);
    unsigned rmw = (unsigned)n->imm >> ATOMIC_ORDER_BITS;
    uint32_t retry = s_off;
    emit32(enc_i(0x30, T0, T2, 0));                /* ll t2, 0(t0) */
    m_srlv(T3, T2, T6);
    m_and(T3, T3, V1);                             /* old field */
    switch (rmw) {
    case ATOMIC_RMW_ADD: case ATOMIC_RMW_C11_ADD: m_addu(T4, T3, T1); break;
    case ATOMIC_RMW_SUB: case ATOMIC_RMW_C11_SUB: m_subu(T4, T3, T1); break;
    case ATOMIC_RMW_AND: m_and(T4, T3, T1); break;
    case ATOMIC_RMW_OR:  m_or(T4, T3, T1);  break;
    case ATOMIC_RMW_XOR: m_xor(T4, T3, T1); break;
    case ATOMIC_RMW_EXCHANGE: move_reg(T4, T1); break;
    default: cf_die(0, "MIPS32: unsupported atomic RMW operation %u", rmw);
    }
    m_and(T4, T4, V1);                             /* keep it inside the field */
    m_sllv(T4, T4, T6);
    m_and(T2, T2, V0);
    m_or(T2, T2, T4);
    emit32(enc_i(0x38, T0, T2, 0));                /* sc t2, 0(t0) */
    uint32_t again = branch_placeholder(0x04, T2, ZERO); /* beq t2, zero -> retry */
    patch_branch(again, retry);
    store_wire(core, nid, T3);
}

/* ---- per-core emission --------------------------------------------------- */

static void emit_core(IPCore *core) {
    core->jit_offset = s_off;
    if (CF_DEBUG) cf_debug_core(core);
    s_core_start = s_off;
    s_argc = 0;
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

    /* Save every callee-saved register the allocator handed out ($s0..$s7). */
    s_saved_count = 0;
    for (uint32_t r = 16; r < 24; r++)
        if (core->used_callee_mask & (1u << r)) s_saved_regs[s_saved_count++] = (uint8_t)r;
    s_slot_base = 16u + (((uint32_t)s_saved_count * 4u + 7u) & ~7u);

    s_frame_bytes = ((s_slot_base + max_slots * 8u + local_mem) + 7u) & ~7u;

    /* Prologue: allocate the frame, save $ra/$fp and the callee-saved
     * registers above it, $fp = caller $sp.  A frame larger than the 16-bit
     * signed immediate is materialised in t0/t1 (neither carries an
     * argument). */
    if (s_frame_bytes <= 32767u) {
        m_addiu(SP, SP, -(int32_t)s_frame_bytes);
        m_sw(RA, SP, (int32_t)s_frame_bytes - 4);
        m_sw(FP, SP, (int32_t)s_frame_bytes - 8);
        m_addiu(FP, SP, (int32_t)s_frame_bytes);
    } else {
        li32(T0, s_frame_bytes);
        m_subu(SP, SP, T0);
        m_addu(T1, SP, T0);              /* caller $sp */
        m_sw(RA, T1, -4);
        m_sw(FP, T1, -8);
        move_reg(FP, T1);
    }
    for (int k = 0; k < s_saved_count; k++)
        m_sw(s_saved_regs[k], FP, -12 - 4 * k);
    if (core->uses_va_start)
        for (uint32_t r = 0; r < 4u; r++) m_sw(A0 + r, FP, (int32_t)(4u * r));

    {
        uint32_t reg = 0, stack_off = 0, fp_reg = 0;
        for (uint16_t p = 0; p < core->num_params; p++) {
            CType pty = g_cf.param_types[core->param_offset + p];
            if (cf_target_psx() && ty_is_float(pty))
                cf_die(0, "PS1: floating point parameters are not supported (the R3000A has no FPU)");
            if (ty_is_float(pty) && core->is_variadic) {
                /* o32 variadic: the caller coerces a named floating-point
                 * argument to an even-aligned integer pair (high word first
                 * on this big-endian target), exactly as on AAPCS32, so it
                 * arrives in the core bank, not the FP bank. */
                bool f32 = ty_is_f32(pty);
                uint32_t need = f32 ? 1u : 2u;
                if (need == 2u && (reg & 1u)) reg++;
                uint32_t first, second = 0;
                if (reg + need <= 4u) {
                    first = A0 + reg;
                    second = f32 ? 0 : A0 + reg + 1u;
                    reg += need;
                } else {
                    if (need == 2u && (stack_off & 4u)) stack_off += 4u;
                    lw_at(T0, (int32_t)(16u + stack_off));
                    first = T0;
                    if (!f32) { lw_at(T1, (int32_t)(20u + stack_off)); second = T1; }
                    stack_off += need * 4u;
                }
                /* The pair's first word is the high half on a big-endian
                 * target and the low half on a little-endian one. */
                uint32_t hi = first, lo = 0;
                if (!f32) {
                    hi = cf_target_big_endian() ? first : second;
                    lo = cf_target_big_endian() ? second : first;
                }
                /* In a 32-bit FPU register pair the even register holds the
                 * low word (the hardware pair order), so place them that
                 * way before an sdc1. */
                const FlopSlot *pf = &core->slots[p];
                uint32_t fd = (pf->is_fp && pf->phys < 32u) ? pf->phys : F0;
                if (!f32) fp_mtc1(lo, fd);
                fp_mtc1(hi, f32 ? fd : fd + 1u);
                if (!pf->is_fp || pf->phys >= 32u) fp_store(pf->spill_idx, F0, f32);
                continue;
            }
            if (ty_is_float(pty)) {
                bool f32 = ty_is_f32(pty);
                if (fp_reg < 8u) {
                    const FlopSlot *pf = &core->slots[p];
                    if (pf->is_fp && pf->phys < 32u) {
                        fp_mfc1(pf->phys, F12 + 2u * fp_reg);
                        if (!f32) fp_mfc1(pf->phys + 1u, F12 + 2u * fp_reg + 1u);
                    } else {
                        fp_store(pf->spill_idx, F12 + 2u * fp_reg, f32);
                    }
                    fp_reg++;
                } else {
                    if (!f32 && (stack_off & 7u)) stack_off = (stack_off + 7u) & ~7u;
                    if (f32) fp_lwc1(F0, FP, (int32_t)(16u + stack_off));
                    else     fp_ldc1(F0, FP, (int32_t)(16u + stack_off));
                    const FlopSlot *pf = &core->slots[p];
                    if (pf->is_fp && pf->phys < 32u && !f32) {
                        fp_mfc1(pf->phys, F0);
                        fp_mfc1(pf->phys + 1u, F0 + 1u);
                    } else if (pf->is_fp && pf->phys < 32u) {
                        fp_mfc1(pf->phys, F0);
                    } else {
                        fp_store(pf->spill_idx, F0, f32);
                    }
                    stack_off += f32 ? 4u : 8u;
                }
                continue;
            }
            bool wide = ty_is_wide_int(pty);
            uint32_t need = wide ? 2u : 1u;
            if (wide && (reg & 1u)) reg++;
            if (reg + need <= 4u) {
                if (wide) {
                    int32_t off = g_cf.body_params[core->body_param_offset + p].quad_offset -
                                  (int32_t)s_frame_bytes;
                    sw_at(A0 + reg, off);          /* high word first */
                    sw_at(A0 + reg + 1u, off + 4);  /* low word */
                } else {
                    store_local(&core->slots[p], A0 + reg);
                }
                reg += need;
            } else {
                if (wide) {
                    if (stack_off & 4u) stack_off += 4u;
                    int32_t off = g_cf.body_params[core->body_param_offset + p].quad_offset -
                                  (int32_t)s_frame_bytes;
                    lw_at(T1, (int32_t)(16u + stack_off));   /* high word */
                    lw_at(T0, (int32_t)(20u + stack_off));   /* low word */
                    sw_at(T1, off);
                    sw_at(T0, off + 4);
                    stack_off += 8;
                } else {
                    lw_at(T0, (int32_t)(16u + stack_off));
                    store_local(&core->slots[p], T0);
                    stack_off += 4;
                }
            }
        }
    }

    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (cf_target_psx() && (n->flags & FLAG_FLOAT))
            cf_die(0, "PS1: floating point is not supported (the R3000A has no FPU)");
        if (CF_DEBUG) cf_debug_pc(s_off, CF_DEBUG->nodes[i]);
        uint16_t dst = (uint16_t)(core->num_extra_flops + n->next);

        switch (n->op) {
        case OP_NOP:
            break;
        case OP_LABEL:
            if (n->imm < MAX_LABELS) { s_lbl[n->imm] = s_off; s_all_lbl[n->imm] = s_off; }
            break;
        case OP_CONST:
            if (n->flags & FLAG_FLOAT) {
                uint64_t bits = (uint64_t)g_cf.consts[n->imm];
                if (node_f32(n)) {
                    li32(T0, (uint32_t)bits);
                    store_wire(core, i, T0);
                } else {
                    uint32_t first = cf_target_big_endian() ? (uint32_t)(bits >> 32) : (uint32_t)bits;
                    uint32_t second = cf_target_big_endian() ? (uint32_t)bits : (uint32_t)(bits >> 32);
                    li32(T0, first);
                    store_wire(core, i, T0);
                    li32(T0, second);
                    sw_at(T0, slot_disp(dst) + 4);
                }
                break;
            }
            li32(T0, (uint32_t)g_cf.consts[n->imm]);
            store_wire(core, i, T0);
            break;
        case OP_FFLOP_RD:
            if (n->flags & FLAG_FLOAT) {
                const FlopSlot *f = &core->slots[n->imm];
                if (f->is_fp && f->phys < 32u) {
                    /* value in a shared GPR home (a double is a word pair) */
                    /* The FPU pair is [even=low, odd=high] while the frame
                     * slot is big-endian [high, low]: swap the words. */
                    if (f->is_f32) {
                        store_wire(core, i, (uint32_t)f->phys);
                    } else if (cf_target_big_endian()) {
                        /* FPU pair [even=low, odd=high], BE slot [high, low]. */
                        sw_at(f->phys + 1u, slot_disp(dst));
                        sw_at(f->phys, slot_disp(dst) + 4);
                    } else {
                        /* LE slot is [low, high]: same order as the FPU pair. */
                        sw_at(f->phys, slot_disp(dst));
                        sw_at(f->phys + 1u, slot_disp(dst) + 4);
                    }
                } else {
                    fp_load(F0, f->spill_idx, node_f32(n));
                    fp_store_wire(core, i, F0, node_f32(n));
                }
            } else {
                load_local(T0, &core->slots[n->imm]);
                store_wire(core, i, T0);
            }
            break;
        case OP_FFLOP_WR:
            if (n->flags & FLAG_FLOAT) {
                const FlopSlot *f = &core->slots[n->imm];
                if (f->is_fp && f->phys < 32u) {
                    uint16_t src = expr_slot(core, n->in0);
                    if (f->is_f32) {
                        load_wire(core, (uint32_t)f->phys, n->in0);
                    } else if (cf_target_big_endian()) {
                        lw_at(f->phys + 1u, slot_disp(src));
                        lw_at(f->phys, slot_disp(src) + 4);
                    } else {
                        lw_at(f->phys, slot_disp(src));
                        lw_at(f->phys + 1u, slot_disp(src) + 4);
                    }
                } else {
                    fp_load_wire(core, F0, n->in0, node_f32(n));
                    fp_store(f->spill_idx, F0, node_f32(n));
                }
            } else {
                load_wire(core, T0, n->in0);
                store_local(&core->slots[n->imm], T0);
            }
            break;
        case OP_COPY:
        case OP_SXTW:
        case OP_UXTW:
            if ((n->flags & FLAG_FLOAT) && n->op == OP_COPY) {
                fp_load_wire(core, F0, n->in0, node_f32(n));
                fp_store_wire(core, i, F0, node_f32(n));
            } else {
                load_wire(core, T0, n->in0);
                store_wire(core, i, T0);
            }
            break;
        case OP_SXTB:
            load_wire(core, T0, n->in0);
            m_sll(T0, T0, 24);
            m_sra(T0, T0, 24);
            store_wire(core, i, T0);
            break;
        case OP_SXTH:
            load_wire(core, T0, n->in0);
            m_sll(T0, T0, 16);
            m_sra(T0, T0, 16);
            store_wire(core, i, T0);
            break;
        case OP_UXTB:
            load_wire(core, T0, n->in0);
            m_andi(T0, T0, 0xFFu);
            store_wire(core, i, T0);
            break;
        case OP_UXTH:
            load_wire(core, T0, n->in0);
            m_andi(T0, T0, 0xFFFFu);
            store_wire(core, i, T0);
            break;
        case OP_ADD:
            load_wire(core, T0, n->in0);
            load_wire(core, T1, n->in1);
            m_addu(T0, T0, T1);
            store_wire(core, i, T0);
            break;
        case OP_SUB:
            load_wire(core, T0, n->in0);
            load_wire(core, T1, n->in1);
            m_subu(T0, T0, T1);
            store_wire(core, i, T0);
            break;
        case OP_ADD_IMM:
            load_wire(core, T0, n->in0);
            add_imm32(T0, T0, (int32_t)n->imm);
            store_wire(core, i, T0);
            break;
        case OP_SUB_IMM:
            load_wire(core, T0, n->in0);
            add_imm32(T0, T0, -(int32_t)n->imm);
            store_wire(core, i, T0);
            break;
        case OP_NEG:
            load_wire(core, T0, n->in0);
            m_subu(T0, ZERO, T0);
            store_wire(core, i, T0);
            break;
        case OP_ABS:
            load_wire(core, T0, n->in0);
            m_sra(T1, T0, 31);
            m_xor(T0, T0, T1);
            m_subu(T0, T0, T1);
            store_wire(core, i, T0);
            break;
        case OP_BITNOT:
            load_wire(core, T0, n->in0);
            m_nor(T0, T0, ZERO);
            store_wire(core, i, T0);
            break;
        case OP_LNOT:
            load_wire(core, T0, n->in0);
            m_sltiu(T0, T0, 1);
            store_wire(core, i, T0);
            break;
        case OP_MUL:
            load_wire(core, T0, n->in0);
            load_wire(core, T1, n->in1);
            m_mul(T0, T0, T1);
            store_wire(core, i, T0);
            break;
        case OP_SDIV:
            load_wire(core, T0, n->in0);
            load_wire(core, T1, n->in1);
            m_div(T0, T1);
            m_mflo(T0);
            store_wire(core, i, T0);
            break;
        case OP_UDIV:
            load_wire(core, T0, n->in0);
            load_wire(core, T1, n->in1);
            m_divu(T0, T1);
            m_mflo(T0);
            store_wire(core, i, T0);
            break;
        case OP_SMOD:
        case OP_UMOD:
            load_wire(core, T0, n->in0);
            load_wire(core, T1, n->in1);
            if (n->op == OP_SMOD) m_div(T0, T1); else m_divu(T0, T1);
            m_mfhi(T0);
            store_wire(core, i, T0);
            break;
        case OP_AND:
            load_wire(core, T0, n->in0);
            load_wire(core, T1, n->in1);
            m_and(T0, T0, T1);
            store_wire(core, i, T0);
            break;
        case OP_OR:
            load_wire(core, T0, n->in0);
            load_wire(core, T1, n->in1);
            m_or(T0, T0, T1);
            store_wire(core, i, T0);
            break;
        case OP_XOR:
            load_wire(core, T0, n->in0);
            load_wire(core, T1, n->in1);
            m_xor(T0, T0, T1);
            store_wire(core, i, T0);
            break;
        case OP_AND_IMM:
            load_wire(core, T0, n->in0);
            li32(T1, (uint32_t)g_cf.consts[n->imm]);
            m_and(T0, T0, T1);
            store_wire(core, i, T0);
            break;
        case OP_SHL_IMM:
            load_wire(core, T0, n->in0);
            m_sll(T0, T0, (uint32_t)n->aux);
            store_wire(core, i, T0);
            break;
        case OP_LSR_IMM:
            load_wire(core, T0, n->in0);
            if (n->aux) m_srl(T0, T0, (uint32_t)n->aux);
            store_wire(core, i, T0);
            break;
        case OP_ASR_IMM:
            load_wire(core, T0, n->in0);
            m_sra(T0, T0, (uint32_t)n->aux);
            store_wire(core, i, T0);
            break;
        case OP_SHL:
            load_wire(core, T0, n->in0);
            load_wire(core, T1, n->in1);
            m_sllv(T0, T0, T1);
            store_wire(core, i, T0);
            break;
        case OP_LSR:
            load_wire(core, T0, n->in0);
            load_wire(core, T1, n->in1);
            m_srlv(T0, T0, T1);
            store_wire(core, i, T0);
            break;
        case OP_ASR:
            load_wire(core, T0, n->in0);
            load_wire(core, T1, n->in1);
            m_srav(T0, T0, T1);
            store_wire(core, i, T0);
            break;
        case OP_DSP_ADD_SHL:
            load_wire(core, T0, n->in0);
            load_wire(core, T1, n->in1);
            m_sll(T1, T1, (uint32_t)n->aux);
            m_addu(T0, T0, T1);
            store_wire(core, i, T0);
            break;
        case OP_DSP_ADD_ASR:
            load_wire(core, T0, n->in0);
            load_wire(core, T1, n->in1);
            m_sra(T1, T1, (uint32_t)n->aux);
            m_addu(T0, T0, T1);
            store_wire(core, i, T0);
            break;
        case OP_DSP_MADD:
            load_wire(core, T0, n->in0);
            load_wire(core, T1, n->in1);
            load_wire(core, T2, n->in2);
            m_mul(T0, T0, T1);
            m_addu(T0, T0, T2);
            store_wire(core, i, T0);
            break;
        case OP_DSP_MSUB:
            load_wire(core, T0, n->in0);
            load_wire(core, T1, n->in1);
            load_wire(core, T2, n->in2);
            m_mul(T0, T0, T1);
            m_subu(T0, T2, T0);
            store_wire(core, i, T0);
            break;
        case OP_SMULH:
            load_wire(core, T0, n->in0);
            load_wire(core, T1, n->in1);
            m_mult(T0, T1);
            m_mfhi(T0);
            store_wire(core, i, T0);
            break;
        case OP_MULHI32:
            load_wire(core, T0, n->in0);
            load_wire(core, T1, n->in1);
            m_multu(T0, T1);
            m_mfhi(T0);
            store_wire(core, i, T0);
            break;
        case OP_POPCNT: {
            load_wire(core, T0, n->in0);
            m_srl(T1, T0, 1);
            li32(T2, 0x55555555u); m_and(T1, T1, T2); m_subu(T0, T0, T1);
            m_srl(T1, T0, 2);
            li32(T2, 0x33333333u); m_and(T1, T1, T2); m_and(T0, T0, T2); m_addu(T0, T0, T1);
            m_srl(T1, T0, 4);      m_addu(T0, T0, T1);
            li32(T2, 0x0F0F0F0Fu); m_and(T0, T0, T2);
            li32(T2, 0x01010101u); m_mul(T0, T0, T2);
            m_srl(T0, T0, 24);
            store_wire(core, i, T0);
            break;
        }
        case OP_CLZ:
            /* The IR contract is the 64-bit leading-zero count: on a 32-bit
             * word that is clz32 + 32 (64 when the value is zero). */
            load_wire(core, T0, n->in0);
            m_clz(T0, T0);
            m_addiu(T0, T0, 32);
            store_wire(core, i, T0);
            break;
        case OP_CTZ: {
            /* The IR contract is the 64-bit trailing-zero count: ctz32(x)
             * = 31 - clz(x & -x) for a non-zero word, 64 when x is zero. */
            load_wire(core, T0, n->in0);
            m_subu(T1, ZERO, T0);
            m_and(T1, T0, T1);
            m_clz(T1, T1);
            li32(T2, 31);
            m_subu(T1, T2, T1);
            uint32_t at_zero = branch_placeholder(0x04, T0, ZERO); /* beq x, zero */
            uint32_t done = s_off;
            emit32(enc_i(0x04, ZERO, ZERO, 0)); m_nop();            /* b done (placeholder) */
            uint32_t lzero = s_off;
            li32(T1, 64);
            uint32_t ldone = s_off;
            patch_branch(at_zero, lzero);
            patch_branch(done, ldone);
            store_wire(core, i, T1);
            break;
        }
        case OP_CMP:
            load_wire(core, T0, n->in0);
            load_wire(core, T1, n->in1);
            cmp_value((uint8_t)n->aux, T0, T1, T2);
            store_wire(core, i, T2);
            break;
        case OP_CMP_IMM:
            load_wire(core, T0, n->in0);
            li32(T1, (uint32_t)(int32_t)n->imm);
            cmp_value((uint8_t)n->aux, T0, T1, T2);
            store_wire(core, i, T2);
            break;
        case OP_MUX: {
            if (n->flags & FLAG_FLOAT) {
                bool f32 = node_f32(n);
                load_wire(core, T0, n->in2);
                fp_load_wire(core, F0, n->in1, f32);
                fp_load_wire(core, F2, n->in0, f32);
                uint32_t at = branch_placeholder(0x04, T0, ZERO);    /* beq cond, zero */
                fp_store_wire(core, i, F2, f32);
                uint32_t at2 = branch_placeholder(0x04, ZERO, ZERO); /* b done */
                patch_branch(at, s_off);
                fp_store_wire(core, i, F0, f32);
                patch_branch(at2, s_off);
                break;
            }
            load_wire(core, T0, n->in2);
            load_wire(core, T1, n->in1);
            load_wire(core, T2, n->in0);
            uint32_t at = branch_placeholder(0x04, T0, ZERO);   /* beq cond, zero */
            move_reg(T1, T2);
            patch_branch(at, s_off);
            store_wire(core, i, T1);
            break;
        }
        case OP_MUX_CMP_IMM: {
            load_wire(core, T0, n->in2);
            li32(T1, (uint32_t)(int32_t)n->imm);
            cmp_value((uint8_t)n->aux, T0, T1, T2);
            load_wire(core, T1, n->in1);
            load_wire(core, T0, n->in0);
            uint32_t at = branch_placeholder(0x04, T2, ZERO);   /* beq cmp, zero */
            move_reg(T1, T0);
            patch_branch(at, s_off);
            store_wire(core, i, T1);
            break;
        }
        case OP_MUX_TST1: {
            load_wire(core, T0, n->in2);
            load_wire(core, T1, n->in0);
            load_wire(core, T2, n->in1);
            m_andi(T3, T0, 1);
            uint32_t at = branch_placeholder(0x04, T3, ZERO);   /* beq bit, zero */
            if (n->aux) add_imm32(T2, T2, (int32_t)n->aux);
            move_reg(T1, T2);
            patch_branch(at, s_off);
            store_wire(core, i, T1);
            break;
        }
        case OP_FADD:
        case OP_FSUB:
        case OP_FMUL:
        case OP_FDIV: {
            bool d = !node_f32(n);
            fp_load_wire(core, F0, n->in0, !d);
            fp_load_wire(core, F2, n->in1, !d);
            uint32_t fn = n->op == OP_FADD ? 0u : n->op == OP_FSUB ? 1u : n->op == OP_FMUL ? 2u : 3u;
            fp_arith(F0, F0, F2, fn, d);
            fp_store_wire(core, i, F0, !d);
            break;
        }
        case OP_FNEG:
            fp_load_wire(core, F0, n->in0, node_f32(n));
            fp_neg(F0, F0, !node_f32(n));
            fp_store_wire(core, i, F0, node_f32(n));
            break;
        case OP_FABS:
            fp_load_wire(core, F0, n->in0, node_f32(n));
            fp_abs(F0, F0, !node_f32(n));
            fp_store_wire(core, i, F0, node_f32(n));
            break;
        case OP_FSQRT:
            fp_load_wire(core, F0, n->in0, node_f32(n));
            fp_sqrt(F0, F0, !node_f32(n));
            fp_store_wire(core, i, F0, node_f32(n));
            break;
        case OP_FFLOOR: {
            bool f32 = node_f32(n);
            fp_load_wire(core, F0, n->in0, f32);
            fp_floor_w(F2, F0, !f32);         /* (int)floor(x) */
            if (f32) fp_cvt_s_w(F0, F2); else fp_cvt_d_w(F0, F2);
            fp_store_wire(core, i, F0, f32);
            break;
        }
        case OP_FMIN:
        case OP_FMAX: {
            bool f32 = node_f32(n);
            fp_load_wire(core, F0, n->in0, f32);
            fp_load_wire(core, F2, n->in1, f32);
            fp_mov(F4, F2, !f32);             /* default: b */
            /* The branch skips the move to a, so it must be taken exactly when
             * b is the answer: min keeps b when b < a, max when a < b. */
            if (n->op == OP_FMIN) fp_cmp(F2, F0, !f32, 60);
            else                  fp_cmp(F0, F2, !f32, 60);
            uint32_t at = s_off;
            fp_bc1(true, 0);
            fp_mov(F4, F0, !f32);
            patch_branch(at, s_off);
            fp_store_wire(core, i, F4, f32);
            break;
        }
        case OP_DSP_FMADD:
        case OP_DSP_FMSUB: {
            bool d = !node_f32(n);
            fp_load_wire(core, F0, n->in2, !d);
            fp_load_wire(core, F2, n->in0, !d);
            fp_load_wire(core, F4, n->in1, !d);
            if (n->op == OP_DSP_FMADD) {
                fp_madd(F0, F2, F4, F0, d);
            } else {
                /* MIPS msub is fs*ft - fr, not fr - fs*ft: expand instead. */
                fp_arith(F6, F2, F4, 0x02, d);   /* f6 = f2 * f4 */
                fp_arith(F0, F0, F6, 0x01, d);   /* f0 = f0 - f6 */
            }
            fp_store_wire(core, i, F0, !d);
            break;
        }
        case OP_FCMP: {
            bool f32 = node_f32(n);
            fp_load_wire(core, F0, n->in0, f32);
            fp_load_wire(core, F2, n->in1, f32);
            uint8_t cc = (uint8_t)n->aux;
            /* After the optional swap, < and > use c.lt and <= / >= use c.le. */
            uint32_t cond = (cc == CC_LT || cc == CC_GT) ? 60u
                          : (cc == CC_LE || cc == CC_GE) ? 62u : 50u;
            bool swap = (cc == CC_GT || cc == CC_GE);
            fp_cmp(swap ? F2 : F0, swap ? F0 : F2, !f32, cond);
            fp_cfc1(T0);
            m_srl(T0, T0, 23);
            m_andi(T0, T0, 1);
            if (cc == CC_NE) m_xori(T0, T0, 1);
            store_wire(core, i, T0);
            break;
        }
        case OP_ITOF:
        case OP_UTOF: {
            bool d = !node_f32(n);
            load_wire(core, T0, n->in0);
            /* Convert unconditionally: the negative path used to be the only
             * one that loaded F0, so a non-negative input converted whatever
             * the previous operation left there. */
            fp_mtc1(T0, F0);
            if (d) fp_cvt_d_w(F0, F0); else fp_cvt_s_w(F0, F0);
            if (n->op == OP_UTOF) {
                /* x >= 2^31: convert x - 2^31 exactly and add 2^31 back
                 * (halving and doubling would drop the low bit). */
                uint32_t at = branch_placeholder(0x01, T0, 1);  /* bgez t0 -> done */
                li32(T1, 0x80000000u);
                m_xor(T0, T0, T1);
                fp_mtc1(T0, F0);
                if (d) fp_cvt_d_w(F0, F0); else fp_cvt_s_w(F0, F0);
                /* 2^31: the even register of a pair holds the low word. */
                if (d) { fp_mtc1(ZERO, F2); li32(T1, 0x41E00000u); fp_mtc1(T1, F2 + 1u); }
                else   { li32(T1, 0x4F000000u); fp_mtc1(T1, F2); }
                fp_arith(F0, F0, F2, 0, d);              /* + 2^31 */
                patch_branch(at, s_off);
            }
            fp_store_wire(core, i, F0, !d);
            break;
        }
        case OP_FTOI:
        case OP_FTOU: {
            bool f32 = node_f32(n);
            fp_load_wire(core, F0, n->in0, f32);
            if (n->op == OP_FTOU) {
                /* 2^31 in the source format, in f4 */
                if (f32) { li32(T0, 0x4F000000u); fp_mtc1(T0, F4); }
                else     { fp_mtc1(ZERO, F4); li32(T0, 0x41E00000u); fp_mtc1(T0, F5); }
                fp_cmp(F0, F4, !f32, 60);                /* x < 2^31 ? */
                uint32_t at = s_off;
                fp_bc1(true, 0);                         /* small: skip the adjust */
                fp_arith(F6, F0, F4, 1, !f32);           /* x - 2^31 */
                fp_trunc_w(F2, F6, !f32);
                fp_mfc1(T0, F2);
                li32(T1, 0x80000000u);
                m_addu(T0, T0, T1);
                uint32_t skip = s_off;
                emit32(enc_i(0x04, ZERO, ZERO, 0)); m_nop();  /* b done */
                uint32_t small = s_off;
                fp_trunc_w(F2, F0, !f32);                /* the trunc must be on */
                fp_mfc1(T0, F2);                        /* the small path itself */
                patch_branch(at, small);
                patch_branch(skip, s_off);
            } else {
                fp_trunc_w(F2, F0, !f32);
                fp_mfc1(T0, F2);
            }
            store_wire(core, i, T0);
            break;
        }
        case OP_F32_TO_F64:
            fp_load_wire(core, F0, n->in0, true);
            fp_cvt_d_s(F0, F0);
            fp_store_wire(core, i, F0, false);
            break;
        case OP_F64_TO_F32:
            fp_load_wire(core, F0, n->in0, false);
            fp_cvt_s_d(F0, F0);
            fp_store_wire(core, i, F0, true);
            break;
        case OP_ATOMIC_FENCE:
            if (cf_target_psx())
                cf_die(0, "PS1: atomics are not supported (the R3000A has no ll/sc)");
            emit32(0x0000000Fu);   /* sync: a full barrier covers every order */
            break;
        case OP_ATOMIC_LD:
        case OP_ATOMIC_ST:
        case OP_ATOMIC_ADD:
        case OP_ATOMIC_RMW:
        case OP_ATOMIC_CAS:
            mips_atomic(core, n);
            break;
        case OP_STACK_ADDR:
            add_imm32(T0, FP, (int32_t)n->imm - (int32_t)s_frame_bytes);
            store_wire(core, i, T0);
            break;
        case OP_VA_BASE:
            if (n->aux != VA_STACK)
                cf_die(0, "MIPS32: only the stack va_list area is supported");
            add_imm32(T0, FP, (int32_t)n->imm);
            store_wire(core, i, T0);
            break;
        case OP_ALLOCA:
            load_wire(core, T0, n->in0);
            m_lw(T0, T0, cf_target_big_endian() ? 4 : 0);   /* low word of the 64-bit size */
            m_addiu(T0, T0, 15);
            li32(T1, 0xFFFFFFF0u);
            m_and(T0, T0, T1);
            m_subu(SP, SP, T0);
            move_reg(T0, SP);
            store_wire(core, i, T0);
            break;
        case OP_STR_ADDR:
            emit_addr(MFIX_STR, (uint32_t)n->imm, T0);
            store_wire(core, i, T0);
            break;
        case OP_GLOB_ADDR:
            emit_addr(MFIX_GLOB, (uint32_t)n->imm, T0);
            store_wire(core, i, T0);
            break;
        case OP_CORE_ADDR:
            if (n->aux == 1) {
                if (!obj_mode()) cf_die(0, "MIPS32: external function addresses require object mode");
                emit_addr(MFIX_OBJ_EXTERN, (uint32_t)n->imm, T0);
            } else {
                emit_addr(MFIX_CORE_ADDR, (uint32_t)n->imm, T0);
            }
            store_wire(core, i, T0);
            break;
        case OP_MEM_LD: {
            uint8_t mk = (uint8_t)(n->aux & 0x0Fu);
            emit_mem_addr(core, n);
            if (mk == MEM_F32) { fp_lwc1(F0, T0, 0); fp_store_wire(core, i, F0, true);  break; }
            if (mk == MEM_F64) { fp_ldc1(F0, T0, 0); fp_store_wire(core, i, F0, false); break; }
            switch (mk) {
            case MEM_I8:  m_lb(T0, T0, 0); break;
            case MEM_U8:  m_lbu(T0, T0, 0); break;
            case MEM_I16: m_lh(T0, T0, 0); break;
            case MEM_U16: m_lhu(T0, T0, 0); break;
            case MEM_I32:
            case MEM_U32: m_lw(T0, T0, 0); break;
            case MEM_I64: {
                /* Materialise the loaded 8-byte object in the destination
                 * slot and return its address as the wide-int handle. */
                int32_t d = slot_disp(expr_slot(core, i));
                m_lw(T1, T0, 0);
                m_lw(T2, T0, 4);
                sw_at(T1, d);
                sw_at(T2, d + 4);
                add_imm32(T0, FP, d);
                break;
            }
            default: cf_die(0, "MIPS32: 64-bit memory loads are not supported yet");
            }
            store_wire(core, i, T0);
            break;
        }
        case OP_MEM_ST: {
            uint8_t mk = (uint8_t)(n->aux & 0x0Fu);
            emit_mem_addr(core, n);
            if (mk == MEM_F32) { fp_load_wire(core, F0, n->in2, true);  fp_swc1(F0, T0, 0); break; }
            if (mk == MEM_F64) { fp_load_wire(core, F0, n->in2, false); fp_sdc1(F0, T0, 0); break; }
            load_wire(core, T1, n->in2);
            switch (mk) {
            case MEM_I8:
            case MEM_U8:  m_sb(T1, T0, 0); break;
            case MEM_I16:
            case MEM_U16: m_sh(T1, T0, 0); break;
            case MEM_I32:
            case MEM_U32: m_sw(T1, T0, 0); break;
            case MEM_I64: {
                /* A constant is still a single 64-bit pool value; anything
                 * else is a handle on an 8-byte object (copy word for word,
                 * which keeps the target's native word order). */
                const Node *vn = &g_cf.nodes[n->in2];
                if (vn->op == OP_CONST) {
                    uint64_t bits = (uint64_t)g_cf.consts[vn->imm];
                    uint32_t lo = (uint32_t)bits, hi = (uint32_t)(bits >> 32);
                    li32(T1, cf_target_big_endian() ? hi : lo);
                    m_sw(T1, T0, 0);
                    li32(T1, cf_target_big_endian() ? lo : hi);
                    m_sw(T1, T0, 4);
                } else {
                    m_lw(T2, T1, 4);
                    m_sw(T2, T0, 4);
                    m_lw(T2, T1, 0);
                    m_sw(T2, T0, 0);
                }
                break;
            }
            default: cf_die(0, "MIPS32: 64-bit memory stores are not supported yet");
            }
            break;
        }
        case OP_MEM_BLOCK:
            if (n->imm == 0) break;
            load_wire(core, T0, n->in0);
            if (n->in1 != 0xffffu) load_wire(core, T1, n->in1);
            li32(T2, (uint32_t)n->imm);
            {
                uint32_t loop = s_off;
                if (n->in1 != 0xffffu) { m_lbu(T3, T1, 0); m_addiu(T1, T1, 1); }
                else                  li32(T3, 0);
                m_sb(T3, T0, 0);
                m_addiu(T0, T0, 1);
                m_addiu(T2, T2, -1);
                emit32(enc_i(0x05, T2, ZERO, ((int32_t)loop - (int32_t)(s_off + 4)) >> 2));
                m_nop();
            }
            break;
        case OP_PEEK8:
        case OP_PEEK32:
            load_wire(core, T0, n->in0);
            if (n->op == OP_PEEK8) m_lbu(T0, T0, 0);
            else                  m_lw(T0, T0, 0);
            store_wire(core, i, T0);
            break;
        case OP_POKE8:
        case OP_POKE32:
            load_wire(core, T0, n->in0);
            load_wire(core, T1, n->in1);
            if (n->op == OP_POKE8) m_sb(T1, T0, 0);
            else                  m_sw(T1, T0, 0);
            break;
        case OP_ARG: {
            bool fp = (n->flags & FLAG_FLOAT) != 0;
            if (s_argc < MAX_CALL_ARGS)
                s_args[s_argc++] = (Mips32Arg){ n->in0,
                                               (uint8_t)(!fp && n->imm == 8),
                                               (uint8_t)fp,
                                               (uint8_t)(fp && (n->flags & FLAG_F32)) };
            break;
        }
        case OP_CORE_CALL:
        case OP_CORE_TAIL: {
            uint32_t arg_stk = flush_args(core);
            add_fixup(MFIX_CORE_CALL, s_off, (uint32_t)n->imm);
            emit32(enc_j(0x03, 0)); m_nop();   /* jal */
            if (arg_stk > 0u) m_addiu(SP, SP, (int32_t)arg_stk);
            if (n->op == OP_CORE_TAIL) {
                emit_epilogue();
            } else {
                store_call_result(core, n, i);
            }
            break;
        }
        case OP_CALL_IND: {
            load_wire(core, T9, n->in0);
            uint32_t arg_stk = flush_args(core);
            m_jalr(T9); m_nop();
            if (arg_stk > 0u) m_addiu(SP, SP, (int32_t)arg_stk);
            store_call_result(core, n, i);
            break;
        }
        case OP_EXTERN_CALL: {
            const char *fn = g_cf.externs[n->imm].name;
            uint32_t arg_stk = flush_args(core);
            if (obj_mode()) {
                add_fixup(MFIX_EXTERN_CALL, s_off, (uint32_t)n->imm);
                emit32(enc_j(0x03, 0)); m_nop();
                if (arg_stk > 0u) m_addiu(SP, SP, (int32_t)arg_stk);
                store_call_result(core, n, i);
                break;
            }
            if (strcmp(fn, "putchar") == 0) {
                if (cf_target_n64()) {
                    /* The N64 has no debug UART; discard the character. */
                    m_addiu(V0, ZERO, 0);
                    if (arg_stk > 0u) m_addiu(SP, SP, (int32_t)arg_stk);
                    store_call_result(core, n, i);
                    break;
                }
                if (cf_target_psx()) {
                    /* PCSX-Redux debug API: a byte written here is logged a
                     * line at a time.  Harmless on real hardware (expansion
                     * region 2). */
                    li32(T0, BM_PSX_TTY);
                    m_sb(A0, T0, 0);
                    m_addiu(V0, ZERO, 0);
                    if (arg_stk > 0u) m_addiu(SP, SP, (int32_t)arg_stk);
                    store_call_result(core, n, i);
                    break;
                }
                li32(T0, BM_MIPS32_UART);
                uint32_t wait = s_off;
                m_lbu(T1, T0, (int32_t)BM_MIPS32_UART_LSR);
                m_andi(T1, T1, 0x20u);
                emit32(enc_i(0x04, T1, ZERO, ((int32_t)wait - (int32_t)(s_off + 4)) >> 2)); /* beq */
                m_nop();
                m_sb(A0, T0, 0);
                m_addiu(V0, ZERO, 0);
            } else if (strcmp(fn, "exit") == 0 || strcmp(fn, "_exit") == 0 ||
                       strcmp(fn, "abort") == 0 || strcmp(fn, "cpu_poweroff") == 0) {
                emit32(enc_i(0x04, ZERO, ZERO, -1)); m_nop(); /* spin */
            } else {
                cf_die(0, "MIPS32: extern call '%s' is not available in --bare-metal mode", fn);
            }
            if (arg_stk > 0u) m_addiu(SP, SP, (int32_t)arg_stk);
            store_call_result(core, n, i);
            break;
        }
        case OP_JMP:
            add_fixup(MFIX_JMP, s_off, (uint32_t)n->imm);
            emit32(enc_j(0x02, 0)); m_nop();   /* j */
            break;
        case OP_JMP_IND:
            load_wire(core, T9, n->in0);
            m_jr(T9); m_nop();
            break;
        case OP_LABEL_ADDR:
            emit_addr(MFIX_LABEL_ADDR, (uint32_t)n->imm, T0);
            store_wire(core, i, T0);
            break;
        case OP_SWITCH_TBL: {
            uint32_t tid = (uint32_t)n->imm;
            uint32_t cnt = g_cf.switch_tables[tid].count;
            uint32_t def = g_cf.switch_tables[tid].default_lbl;
            int64_t  min_v = g_cf.switch_tables[tid].min_val;
            uint32_t entry_off = g_cf.switch_tables[tid].entry_offset;
            load_wire(core, T0, n->in0);
            if (min_v != 0) add_imm32(T0, T0, (int32_t)(0 - min_v));
            li32(T1, cnt);
            m_sltu(AT, T0, T1);
            add_fixup(MFIX_BRANCH, s_off, def);
            emit32(enc_i(0x04, AT, ZERO, 0)); m_nop();   /* beq at,zero -> default */
            uint32_t fix_idx = s_fix_cnt;
            emit_addr(MFIX_TEXT_ADDR, 0, T2);            /* la t2, table */
            m_sll(T0, T0, 2);
            m_addu(T2, T2, T0);
            m_lw(T3, T2, 0);
            m_jr(T3); m_nop();
            uint32_t table = s_off;
            s_fix[fix_idx].target = table;
            s_fix[fix_idx].extra = s_core_start;
            for (uint32_t k = 0; k < cnt; k++) {
                add_fixup(MFIX_SWITCH_ENTRY, s_off, g_cf.switch_labels[entry_off + k]);
                s_fix[s_fix_cnt - 1].extra = s_core_start;
                emit32(0);
            }
            break;
        }
        case OP_BRZ:
            load_wire(core, T0, n->in0);
            add_fixup(MFIX_BRANCH, s_off, (uint32_t)n->imm);
            emit32(enc_i(0x04, T0, ZERO, 0)); m_nop();   /* beq t0,zero */
            break;
        case OP_BRNZ:
            load_wire(core, T0, n->in0);
            add_fixup(MFIX_BRANCH, s_off, (uint32_t)n->imm);
            emit32(enc_i(0x05, T0, ZERO, 0)); m_nop();   /* bne t0,zero */
            break;
        case OP_BR_CMP:
            load_wire(core, T0, n->in0);
            load_wire(core, T1, n->in1);
            emit_branch_cc((uint8_t)n->aux, T0, T1, (uint32_t)n->imm);
            break;
        case OP_BR_CMP_IMM:
            load_wire(core, T0, n->in0);
            li32(T1, (uint32_t)(int32_t)(int16_t)n->next);
            emit_branch_cc((uint8_t)n->aux, T0, T1, (uint32_t)n->imm);
            break;
        case OP_BR_FCMP: {
            bool f32 = node_f32(n);
            fp_load_wire(core, F0, n->in0, f32);
            fp_load_wire(core, F2, n->in1, f32);
            uint8_t cc = (uint8_t)n->aux;
            /* After the optional swap, < and > use c.lt and <= / >= use c.le. */
            uint32_t cond = (cc == CC_LT || cc == CC_GT) ? 60u
                          : (cc == CC_LE || cc == CC_GE) ? 62u : 50u;
            bool swap = (cc == CC_GT || cc == CC_GE);
            fp_cmp(swap ? F2 : F0, swap ? F0 : F2, !f32, cond);
            add_fixup(MFIX_BRANCH, s_off, (uint32_t)n->imm);
            fp_bc1(cc != CC_NE, 0);
            break;
        }
        case OP_RET:
            if (n->in0 != 0xffffu) {
                if (n->flags & FLAG_FLOAT) {
                    fp_load_wire(core, F0, n->in0, node_f32(n));
                } else if (n->imm == 8) {
                    load_wire(core, T0, n->in0);
                    m_lw(V0, T0, 0);   /* high word */
                    m_lw(V1, T0, 4);   /* low word */
                } else {
                    load_wire(core, V0, n->in0);
                }
            } else {
                m_addiu(V0, ZERO, 0);
            }
            emit_epilogue();
            break;
        case OP_WFI:
            emit32(0x42000020u); /* wait */
            break;
        case OP_POWEROFF:
            emit32(enc_i(0x04, ZERO, ZERO, -1)); m_nop();
            break;
        default:
            cf_die(0, "MIPS32: unsupported IR opcode %u", n->op);
        }
    }

    /* Resolve intra-core branches and jumps. */
    for (uint32_t fi = core_fix_start; fi < s_fix_cnt; fi++) {
        Mips32Fixup f = s_fix[fi];
        if (f.kind == MFIX_BRANCH) {
            patch_branch(f.off, s_lbl[f.target]);
        } else if (f.kind == MFIX_JMP) {
            if (obj_mode()) patch_j(f.off, s_lbl[f.target] - s_core_start);
            else            patch_j(f.off, mips_code_base() + s_lbl[f.target]);
        } else if (f.kind == MFIX_LABEL_ADDR) {
            if (obj_mode()) patch_pair_addend(f.off, s_lbl[f.target] - s_core_start);
            else            patch_addr(f.off, mips_code_base() + s_lbl[f.target]);
        }
    }
}

void cf_bitstream_emit_mips32(void) {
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
    uint32_t str_base  = g_cf.jit_len;
    uint32_t glob_base = (str_base + g_cf.str_used + 7u) & ~7u;   /* match the image: 64-bit globals are 8-byte aligned */

    for (uint32_t fi = 0; fi < s_fix_cnt; fi++) {
        Mips32Fixup f = s_fix[fi];
        if (f.kind == MFIX_BRANCH || f.kind == MFIX_JMP ||
            f.kind == MFIX_LABEL_ADDR) continue;
        if (obj_mode()) {
            /* Fill in the REL addends; the linker resolves the symbols. */
            switch (f.kind) {
            case MFIX_STR:
            case MFIX_GLOB:       patch_pair_addend(f.off, f.target); break;
            case MFIX_TEXT_ADDR:  patch_pair_addend(f.off, f.target - f.extra); break;
            case MFIX_CORE_ADDR:  patch_pair_addend(f.off, 0); break;
            case MFIX_SWITCH_ENTRY: wr_insn(f.off, s_all_lbl[f.target] - f.extra); break;
            default: break;
            }
            continue;
        }
        switch (f.kind) {
        case MFIX_CORE_CALL:
            patch_j(f.off, mips_code_base() + g_cf.cores[f.target].jit_offset);
            break;
        case MFIX_STR:
            patch_addr(f.off, mips_code_base() + str_base + f.target);
            break;
        case MFIX_GLOB:
            patch_addr(f.off, mips_code_base() + glob_base + f.target);
            break;
        case MFIX_CORE_ADDR:
            patch_addr(f.off, mips_code_base() + g_cf.cores[f.target].jit_offset);
            break;
        case MFIX_TEXT_ADDR:
            patch_addr(f.off, mips_code_base() + f.target);
            break;
        case MFIX_SWITCH_ENTRY:
            wr_insn(f.off, mips_code_base() + s_all_lbl[f.target]);
            break;
        default:
            break;
        }
    }
}

/* ---- Relocation records for the ELF32 MIPS object writer ------------------ */
uint32_t cf_mips32_fixup_count(void) { return s_fix_cnt; }

void cf_mips32_fixup_get(uint32_t index, uint32_t *off, uint32_t *kind, uint32_t *target) {
    if (index >= s_fix_cnt) return;
    *off = s_fix[index].off;
    *kind = s_fix[index].kind;
    *target = s_fix[index].target;
}

uint32_t cf_mips32_label_offset(uint32_t label) {
    return label < MAX_LABELS ? s_all_lbl[label] : 0u;
}
