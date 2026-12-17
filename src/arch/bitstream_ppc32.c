/* ============================================================================
 * CFabric - PowerPC 32-bit (big-endian, ILP32) Bitstream Emitter
 *
 * A spill-all emitter like ARM32/RV32: every wire lives in a frame slot, the
 * frame pointer is r31 and slots hang below it at 8-byte spacing. Local
 * memory (64-bit objects, VLAs) sits below the slots.
 *
 * Calling convention: the 32-bit PowerPC ELF ABI - r3-r10 arguments (a 64-bit
 * integer takes an even-aligned pair), r3 result, r14-r31 callee saved,
 * r1 stack (16-byte aligned, back chain at 0(r1)), LR for return.
 *
 * Verified against QEMU's `bamboo` machine (PPC440EP): console is the
 * NS16550A UART at BM_PPC32_UART and the image loads at BM_PPC32_BASE.
 * 64-bit integers use the frontend's limb lowering (ty_is_wide_int).
 * ============================================================================ */
#include "cfabric_ir.h"

#include <string.h>
#include <stdlib.h>

/* Registers */
#define R0   0u
#define R1   1u   /* stack pointer */
#define R3   3u
#define R4   4u
#define R5   5u
#define R6   6u
#define R7   7u
#define R8   8u
#define R9   9u
#define R10 10u
#define R11 11u
#define R12 12u
#define R31 31u  /* frame pointer */

/* FP registers */
#define F0   0u   /* scratch */
#define F1   1u   /* argument 0 / result */
#define F2   2u
#define F3   3u   /* scratch */
#define F4   4u

enum Ppc32FixKind {
    PFIX_BRANCH = CF_PPC32_FIX_BRANCH,  /* bc, target is a label id */
    PFIX_JMP = CF_PPC32_FIX_JMP,        /* b, target is a label id */
    PFIX_CORE_CALL = CF_PPC32_FIX_CORE_CALL,  /* bl to a core */
    PFIX_STR = CF_PPC32_FIX_STR,        /* li32 pair -> string pool */
    PFIX_GLOB = CF_PPC32_FIX_GLOB,      /* li32 pair -> data arena */
    PFIX_CORE_ADDR = CF_PPC32_FIX_CORE_ADDR,  /* li32 pair -> a core's code */
    PFIX_LABEL_ADDR = CF_PPC32_FIX_LABEL_ADDR, /* li32 pair -> a code label */
    PFIX_TEXT_ADDR = CF_PPC32_FIX_TEXT_ADDR,  /* li32 pair -> an image offset */
    PFIX_SWITCH_ENTRY = CF_PPC32_FIX_SWITCH_ENTRY, /* jump-table word: absolute label address */
    PFIX_EXTERN_CALL = CF_PPC32_FIX_EXTERN_CALL,
    PFIX_OBJ_EXTERN = CF_PPC32_FIX_OBJ_EXTERN,
    PFX_PLACEHOLDER   /* rewritten to PFIX_TEXT_ADDR before resolution */
};

typedef struct {
    uint32_t off;
    uint32_t target;
    uint32_t extra;
    uint8_t  kind;
} Ppc32Fixup;

typedef struct {
    uint16_t wire;
    uint8_t  wide;
    uint8_t  fp;
    uint8_t  f32;
    uint8_t  variadic;   /* a `...` argument: va_arg reads the saved home */
} Ppc32Arg;

static uint8_t   *s_buf;
static uint32_t   s_off;
static uint32_t   s_cap;
static uint32_t   s_lbl[MAX_LABELS];
static uint32_t   s_all_lbl[MAX_LABELS];
static Ppc32Fixup s_fix[MAX_FIXUPS];
static uint32_t   s_fix_cnt;
static Ppc32Arg   s_args[MAX_CALL_ARGS];
static uint32_t   s_argc;
static uint32_t   s_frame_bytes;
static uint32_t   s_slot_base = 16;   /* linkage + saved callee-saved registers */
static int        s_saved_count;
static uint8_t    s_saved_regs[17];
static uint32_t   s_gpr_span;
static int        s_fp_saved;
static uint8_t    s_fp_saved_regs[18];

/* -c: the linker owns section placement, so cross-section references become
 * relocations instead of absolute addresses. */
static bool obj_mode(void) { return (g_cf.cli_flags & CLI_HOSTED_OBJ) != 0; }

/* ---- base encoders ------------------------------------------------------- */

static void emit32(uint32_t insn) {
    if (s_off + 4u > s_cap) cf_die(0, "PPC32 JIT buffer overflow");
    /* PowerPC is big-endian: write the instruction most-significant byte first. */
    s_buf[s_off + 0] = (uint8_t)(insn >> 24);
    s_buf[s_off + 1] = (uint8_t)(insn >> 16);
    s_buf[s_off + 2] = (uint8_t)(insn >> 8);
    s_buf[s_off + 3] = (uint8_t)insn;
    s_off += 4u;
}

static inline uint32_t enc_d(uint32_t op, uint32_t rt, uint32_t ra, int32_t d) {
    return (op << 26) | (rt << 21) | (ra << 16) | ((uint32_t)d & 0xFFFFu);
}
static inline uint32_t enc_x(uint32_t rt, uint32_t ra, uint32_t rb, uint32_t xo) {
    return (31u << 26) | (rt << 21) | (ra << 16) | (rb << 11) | ((xo & 0x3FFu) << 1);
}
static inline uint32_t enc_i(int32_t li, uint32_t lk) {
    return (18u << 26) | ((uint32_t)li & 0x03FFFFFCu) | lk;
}
static inline uint32_t enc_b(uint32_t bo, uint32_t bi, int32_t bd) {
    return (16u << 26) | (bo << 21) | (bi << 16) | ((uint32_t)bd & 0xFFFCu);
}
static inline uint32_t enc_m(uint32_t rs, uint32_t ra, uint32_t sh,
                             uint32_t mb, uint32_t me) {
    return (21u << 26) | (rs << 21) | (ra << 16) | (sh << 11) | (mb << 6) | (me << 1);
}

/* ---- integer instructions ------------------------------------------------ */

static void ppc_add(uint32_t rd, uint32_t ra, uint32_t rb)  { emit32(enc_x(rd, ra, rb, 266)); }
static void ppc_sub(uint32_t rd, uint32_t a, uint32_t b)    { emit32(enc_x(rd, b, a, 40)); /* b - a */ }
static void ppc_and(uint32_t rd, uint32_t a, uint32_t b)    { emit32(enc_x(a, rd, b, 28)); }
static void ppc_or(uint32_t rd, uint32_t a, uint32_t b)     { emit32(enc_x(a, rd, b, 444)); }
static void ppc_xor(uint32_t rd, uint32_t a, uint32_t b)    { emit32(enc_x(a, rd, b, 316)); }
static void ppc_nor(uint32_t rd, uint32_t a, uint32_t b)    { emit32(enc_x(a, rd, b, 124)); }
static void ppc_slw(uint32_t rd, uint32_t a, uint32_t b)    { emit32(enc_x(a, rd, b, 24)); }
static void ppc_srw(uint32_t rd, uint32_t a, uint32_t b)    { emit32(enc_x(a, rd, b, 536)); }
static void ppc_sraw(uint32_t rd, uint32_t a, uint32_t b)   { emit32(enc_x(a, rd, b, 792)); }
static void ppc_srawi(uint32_t rd, uint32_t a, uint32_t sh) { emit32(enc_x(a, rd, sh & 31u, 824)); }
static void ppc_mullw(uint32_t rd, uint32_t a, uint32_t b)  { emit32(enc_x(rd, a, b, 235)); }
static void ppc_mulhw(uint32_t rd, uint32_t a, uint32_t b)  { emit32(enc_x(rd, a, b, 75)); }
static void ppc_mulhwu(uint32_t rd, uint32_t a, uint32_t b) { emit32(enc_x(rd, a, b, 11)); }
static void ppc_divw(uint32_t rd, uint32_t a, uint32_t b)   { emit32(enc_x(rd, a, b, 491)); }
static void ppc_divwu(uint32_t rd, uint32_t a, uint32_t b)  { emit32(enc_x(rd, a, b, 459)); }
static void ppc_neg(uint32_t rd, uint32_t a)                { emit32(enc_x(rd, a, 0, 104)); }
static void ppc_cntlzw(uint32_t rd, uint32_t a)             { emit32(enc_x(a, rd, 0, 26)); }
static void ppc_extsb(uint32_t rd, uint32_t a)              { emit32(enc_x(a, rd, 0, 954)); }
static void ppc_extsh(uint32_t rd, uint32_t a)              { emit32(enc_x(a, rd, 0, 922)); }

static void ppc_cmpw(uint32_t a, uint32_t b)  { emit32((31u << 26) | (a << 16) | (b << 11)); }
static void ppc_cmplw(uint32_t a, uint32_t b) { emit32((31u << 26) | (a << 16) | (b << 11) | (32u << 1)); }
static void ppc_cmpwi(uint32_t a, int32_t imm)  { emit32((11u << 26) | (a << 16) | ((uint32_t)imm & 0xFFFFu)); }

static void ppc_mfcr(uint32_t rd)  { emit32(enc_x(rd, 0, 0, 19)); }
static void ppc_mflr(uint32_t rd)  { emit32(enc_x(rd, 8, 0, 339)); }
static void ppc_mtlr(uint32_t rs)  { emit32(enc_x(rs, 8, 0, 467)); }
static void ppc_mtctr(uint32_t rs) { emit32(enc_x(rs, 9, 0, 467)); }

static void ppc_lwz(uint32_t rd, uint32_t ra, int32_t d) { emit32(enc_d(32, rd, ra, d)); }
static void ppc_stw(uint32_t rs, uint32_t ra, int32_t d) { emit32(enc_d(36, rs, ra, d)); }
static void ppc_stwu(uint32_t rs, uint32_t ra, int32_t d){ emit32(enc_d(37, rs, ra, d)); }
static void ppc_lbz(uint32_t rd, uint32_t ra, int32_t d) { emit32(enc_d(34, rd, ra, d)); }
static void ppc_lhz(uint32_t rd, uint32_t ra, int32_t d) { emit32(enc_d(40, rd, ra, d)); }
static void ppc_lha(uint32_t rd, uint32_t ra, int32_t d) { emit32(enc_d(42, rd, ra, d)); }
static void ppc_stb(uint32_t rs, uint32_t ra, int32_t d) { emit32(enc_d(38, rs, ra, d)); }
static void ppc_sth(uint32_t rs, uint32_t ra, int32_t d) { emit32(enc_d(44, rs, ra, d)); }

static void ppc_addi(uint32_t rd, uint32_t ra, int32_t imm) { emit32(enc_d(14, rd, ra, imm)); }
static void ppc_addis(uint32_t rd, uint32_t ra, int32_t imm){ emit32(enc_d(15, rd, ra, imm)); }
static void ppc_ori(uint32_t ra, uint32_t rs, uint32_t ui)  { emit32(enc_d(24, rs, ra, (int32_t)ui)); }
static void ppc_xori(uint32_t ra, uint32_t rs, uint32_t ui) { emit32(enc_d(26, rs, ra, (int32_t)ui)); }
static void ppc_xoris(uint32_t ra, uint32_t rs, uint32_t ui){ emit32(enc_d(27, rs, ra, (int32_t)ui)); }

static void ppc_li(uint32_t rd, int32_t imm)  { ppc_addi(rd, 0, imm); }
static void ppc_lis(uint32_t rd, uint32_t hi) { ppc_addis(rd, 0, (int32_t)hi); }
static void ppc_mr(uint32_t rd, uint32_t rs)  { ppc_or(rd, rs, rs); }
static void ppc_b(int32_t off)  { emit32(enc_i(off, 0)); }
static void ppc_bl(int32_t off) { emit32(enc_i(off, 1)); }
static void ppc_blr(void)       { emit32((19u << 26) | (20u << 21) | (16u << 1)); }
static void ppc_bctr(void)      { emit32((19u << 26) | (20u << 21) | (528u << 1)); }
/* bctrl: branch to CTR and set LR (an indirect *call*; bctr does not link). */
static void ppc_bctrl(void)     { emit32((19u << 26) | (20u << 21) | (528u << 1) | 1u); }
/* Load-reserve / store-conditional (32-bit) and the barrier instructions. */
static void ppc_lwarx(uint32_t rd, uint32_t ra, uint32_t rb) { emit32(enc_x(rd, ra, rb, 20)); }
static void ppc_stwcx(uint32_t rs, uint32_t ra, uint32_t rb) { emit32(enc_x(rs, ra, rb, 150) | 1u); }
static void ppc_sync(void)  { emit32(0x7C0004ACu); }
static void ppc_lwsync(void){ emit32(0x7C2004ACu); }

/* ---- floating point ------------------------------------------------------ */

static void fp_lfs(uint32_t fd, uint32_t ra, int32_t d)  { emit32(enc_d(48, fd, ra, d)); }
static void fp_lfd(uint32_t fd, uint32_t ra, int32_t d)  { emit32(enc_d(50, fd, ra, d)); }
static void fp_mr(uint32_t fd, uint32_t fs) {
    if (fd != fs) emit32((63u << 26) | (fd << 21) | (fs << 11) | (72u << 1));
}
static void fp_stfs(uint32_t fs, uint32_t ra, int32_t d) { emit32(enc_d(52, fs, ra, d)); }
static void fp_stfd(uint32_t fs, uint32_t ra, int32_t d) { emit32(enc_d(54, fs, ra, d)); }
/* X-form FP op: fd, fa, fb. */
static void fp_x(uint32_t opcode, uint32_t fd, uint32_t fa, uint32_t fb, uint32_t xo) {
    emit32((opcode << 26) | (fd << 21) | (fa << 16) | (fb << 11) | ((xo & 0x3FFu) << 1));
}
/* A-form FP op (fmul/fmadd family): fd, fa, fc, fb.  opcode is 63 for the
 * double forms and 59 for the single forms (fmuls/fmadds/fnmsubs). */
static void fp_a(uint32_t opcode, uint32_t fd, uint32_t fa, uint32_t fc,
                 uint32_t fb, uint32_t xo) {
    emit32((opcode << 26) | (fd << 21) | (fa << 16) | (fb << 11) |
           ((fc & 0x1Fu) << 6) | ((xo & 0x1Fu) << 1));
}
static void fp_fcmpu(uint32_t fa, uint32_t fb) { emit32((63u << 26) | (fa << 16) | (fb << 11)); }

static void ppc_emit_rlwinm(uint32_t ra, uint32_t rs, uint32_t sh,
                            uint32_t mb, uint32_t me);

/* ---- pseudo-instructions ------------------------------------------------- */

static void li32(uint32_t rd, uint32_t val) {
    int32_t s = (int32_t)val;
    if (s >= -32768 && s <= 32767) { ppc_li(rd, s); return; }
    ppc_lis(rd, val >> 16);
    if (val & 0xFFFFu) ppc_ori(rd, rd, val & 0xFFFFu);
}

static void add_imm32(uint32_t rd, uint32_t rs, int32_t imm) {
    if (imm == 0) { if (rd != rs) ppc_mr(rd, rs); return; }
    if (imm >= -32768 && imm <= 32767) { ppc_addi(rd, rs, imm); return; }
    li32(R12, (uint32_t)imm);
    ppc_add(rd, rs, R12);
}

/* r31-relative word load/store (16-bit signed displacement). */
static void lw_at(uint32_t rd, int32_t off) {
    if (off >= -32768 && off <= 32767) { ppc_lwz(rd, R31, off); return; }
    li32(R12, (uint32_t)off);
    ppc_add(R12, R31, R12);
    ppc_lwz(rd, R12, 0);
}
static void sw_at(uint32_t rs, int32_t off) {
    if (off >= -32768 && off <= 32767) { ppc_stw(rs, R31, off); return; }
    li32(R12, (uint32_t)off);
    ppc_add(R12, R31, R12);
    ppc_stw(rs, R12, 0);
}

static bool node_f32(const Node *n);

/* r31-relative FP load/store (f32 uses lfs/stfs, f64 lfd/stfd). */
static int32_t slot_disp(uint16_t slot);
static void fp_load(uint32_t fd, uint16_t slot, bool f32) {
    int32_t off = slot_disp(slot);
    uint32_t base = R31;
    if (off < -32768 || off > 32767) { li32(R12, (uint32_t)off); ppc_add(R12, R31, R12); base = R12; off = 0; }
    if (f32) fp_lfs(fd, base, off); else fp_lfd(fd, base, off);
}
static void fp_store(uint16_t slot, uint32_t fs, bool f32) {
    int32_t off = slot_disp(slot);
    uint32_t base = R31;
    if (off < -32768 || off > 32767) { li32(R12, (uint32_t)off); ppc_add(R12, R31, R12); base = R12; off = 0; }
    if (f32) fp_stfs(fs, base, off); else fp_stfd(fs, base, off);
}

/* A floating-point Flip-Flop either lives in a callee-saved FPR or in a frame
 * slot.  (FP wires still always spill, so only locals need this.) */
static void fp_load_local(uint32_t fd, const FlopSlot *f, bool f32) {
    if (REG_IS_FP(f->phys)) fp_mr(fd, REG_FP_NUM(f->phys));
    else fp_load(fd, f->spill_idx, f32);
}
static void fp_store_local(const FlopSlot *f, uint32_t fs, bool f32) {
    if (REG_IS_FP(f->phys)) fp_mr(REG_FP_NUM(f->phys), fs);
    else fp_store(f->spill_idx, fs, f32);
}

/* Slots live below the 16-byte linkage/register-save area. */
static int32_t slot_disp(uint16_t slot) { return -(int32_t)s_slot_base - (int32_t)slot * 8; }

/* int32 in rd -> double in fd.  The PPC440 in the bamboo machine does not
 * implement fcfid, so build 2^52 + x in memory and subtract the bias.  For a
 * signed value the low word is stored with its sign bit flipped, which makes
 * the loaded value 2^52 + 2^31 + x for every int32.  rt is a scratch GPR and
 * fscratch holds the bias; slot must be an 8-byte frame slot. */
static void fp_int_to_double(uint32_t fd, uint32_t fscratch, uint32_t rd,
                             uint32_t rt, uint16_t slot, bool uns) {
    li32(rt, 0x43300000u);
    sw_at(rt, slot_disp(slot));
    if (!uns) ppc_xoris(rd, rd, 0x8000u);
    sw_at(rd, slot_disp(slot) + 4);
    fp_load(fd, slot, false);
    li32(rt, 0x43300000u);
    sw_at(rt, slot_disp(slot));
    li32(rt, uns ? 0u : 0x80000000u);
    sw_at(rt, slot_disp(slot) + 4);
    fp_load(fscratch, slot, false);
    fp_x(63u, fd, fd, fscratch, 20);          /* fsub fd, fd, fscratch */
}
static uint16_t expr_slot(const IPCore *core, uint16_t node_id) {
    return (uint16_t)(core->num_extra_flops + g_cf.nodes[node_id].next);
}
static void fp_load_wire(const IPCore *core, uint32_t fd, uint16_t id, bool f32) {
    const Node *w = &g_cf.nodes[id];
    if (REG_IS_FP(w->reg)) fp_mr(fd, REG_FP_NUM(w->reg));
    else fp_load(fd, expr_slot(core, id), f32);
}
static void fp_store_wire(const IPCore *core, uint16_t id, uint32_t fs, bool f32) {
    const Node *w = &g_cf.nodes[id];
    if (REG_IS_FP(w->reg)) fp_mr(REG_FP_NUM(w->reg), fs);
    else fp_store(expr_slot(core, id), fs, f32);
}
static void load_slot(uint32_t rd, uint16_t slot) { lw_at(rd, slot_disp(slot)); }
static void store_slot(uint16_t slot, uint32_t rs) { sw_at(rs, slot_disp(slot)); }

/* A wire (or Flip-Flop) either lives in a callee-saved register r14..r30 chosen
 * by PnR or in a frame slot; these helpers hide the difference. */
static bool reg_home(uint8_t r) { return r < 32u; }

static void load_wire(const IPCore *core, uint32_t rd, uint16_t id) {
    const Node *w = &g_cf.nodes[id];
    /* Rematerialised constants are never stored: rebuild the immediate here. */
    if (g_cf_remat[id] && w->op == OP_CONST) { li32(rd, (uint32_t)g_cf.consts[w->imm]); return; }
    if (reg_home(w->reg)) { if (w->reg != rd) ppc_mr(rd, w->reg); }
    else load_slot(rd, expr_slot(core, id));
}
static void store_wire(const IPCore *core, uint16_t id, uint32_t rs) {
    const Node *w = &g_cf.nodes[id];
    if (reg_home(w->reg)) { if (w->reg != rs) ppc_mr(w->reg, rs); }
    else store_slot(expr_slot(core, id), rs);
}
static void load_local(uint32_t rd, const FlopSlot *f) {
    if (reg_home(f->phys)) { if (f->phys != rd) ppc_mr(rd, f->phys); }
    else load_slot(rd, f->spill_idx);
}
static void store_local(const FlopSlot *f, uint32_t rs) {
    if (reg_home(f->phys)) { if (f->phys != rs) ppc_mr(f->phys, rs); }
    else store_slot(f->spill_idx, rs);
}

/* ---- fixups -------------------------------------------------------------- */

static void add_fixup(uint8_t kind, uint32_t off, uint32_t target) {
    if (s_fix_cnt >= MAX_FIXUPS) cf_die(0, "PPC32 fixup table overflow");
    s_fix[s_fix_cnt++] = (Ppc32Fixup){off, target, 0, kind};
}
/* lis rd, 0 ; ori rd, rd, 0 - patched with an absolute address at the end. */
static void emit_addr(uint8_t kind, uint32_t target, uint32_t rd) {
    uint32_t at = s_off;
    ppc_lis(rd, 0);
    if (obj_mode()) ppc_addi(rd, rd, 0);   /* @ha/@l pair for the linker */
    else            ppc_ori(rd, rd, 0);    /* absolute lis/ori pair */
    add_fixup(kind, at, target);
}

static void patch_addr(uint32_t at, uint32_t value) {
    uint32_t w0, w1;
    memcpy(&w0, s_buf + at, 4); w0 = __builtin_bswap32(w0);
    memcpy(&w1, s_buf + at + 4, 4); w1 = __builtin_bswap32(w1);
    w0 = (w0 & 0xFFFF0000u) | ((value >> 16) & 0xFFFFu);
    w1 = (w1 & 0xFFFF0000u) | (value & 0xFFFFu);
    w0 = __builtin_bswap32(w0); w1 = __builtin_bswap32(w1);
    memcpy(s_buf + at, &w0, 4);
    memcpy(s_buf + at + 4, &w1, 4);
}

static uint32_t branch_placeholder(uint32_t bo, uint32_t bi) {
    uint32_t at = s_off;
    emit32(enc_b(bo, bi, 0));
    return at;
}
static void patch_bc(uint32_t at, uint32_t target) {
    uint32_t old, w;
    memcpy(&old, s_buf + at, 4);
    old = __builtin_bswap32(old);
    int32_t disp = (int32_t)target - (int32_t)at;
    if (disp < -32768 || disp > 32764)
        cf_die(0, "PPC32: branch displacement out of range (%d)", disp);
    w = (old & 0xFFFF0003u) | ((uint32_t)disp & 0x0000FFFCu);
    w = __builtin_bswap32(w);
    memcpy(s_buf + at, &w, 4);
}

/* ---- memory address ------------------------------------------------------ */

static void emit_mem_addr(const IPCore *core, const Node *n) {
    load_wire(core, R3, n->in0);
    if (n->in1 != 0xffffu) {
        load_wire(core, R4, n->in1);
        uint8_t sc = (uint8_t)((n->aux >> 4) & 3u);
        if (sc > 0u) emit32(enc_m(R4, R4, sc, 0, 31u - sc)); /* slwi r4,r4,sc */
        ppc_add(R3, R3, R4);
    }
    if (n->imm != 0) add_imm32(R3, R3, (int32_t)n->imm);
}

/* ---- epilogue ------------------------------------------------------------ */

static void emit_epilogue(void) {
    for (int k = 0; k < s_saved_count; k++)
        ppc_lwz(s_saved_regs[k], R31, -12 - 4 * k);
    for (int k = 0; k < s_fp_saved; k++)
        fp_lfd(s_fp_saved_regs[k], R31, -(int32_t)(16u + s_gpr_span) - 8 * k);
    ppc_mr(R1, R31);
    ppc_lwz(R0, R1, -4);
    ppc_lwz(R31, R1, -8);
    ppc_mtlr(R0);
    ppc_blr();
}

/* ---- argument staging ---------------------------------------------------- */

static bool node_f32(const Node *n) { return (n->flags & FLAG_F32) != 0; }

static uint32_t flush_args(const IPCore *core) {
    uint32_t argc = s_argc;
    uint8_t  to_stack[MAX_CALL_ARGS];
    uint8_t  regno[MAX_CALL_ARGS];
    uint32_t stkoff[MAX_CALL_ARGS];
    uint32_t reg = 0, stack_off = 0, fp_reg = 0;
    uint8_t  to_fp[MAX_CALL_ARGS];

    for (uint32_t k = 0; k < argc; k++) {
        to_stack[k] = 0;
        to_fp[k] = 0;
        regno[k] = 0;
        stkoff[k] = 0;
        if (s_args[k].fp) {
            if (fp_reg < 8u) { to_fp[k] = 1; regno[k] = (uint8_t)fp_reg++; continue; }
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
        } else {
            to_stack[k] = 1;
            if (s_args[k].wide && (stack_off & 4u)) stack_off += 4u;
            stkoff[k] = stack_off;
            stack_off += need * 4u;
        }
    }
    /* The linkage area (8 bytes) is followed by the eight-word parameter
     * area the ABI reserves for r3-r10 - a variadic callee homes the
     * registers there for va_list - and then the stack arguments. */
    uint32_t total = (8u + 32u + stack_off + 15u) & ~15u;
    ppc_stwu(R1, R1, -(int32_t)total);

    for (uint32_t k = 0; k < argc; k++) {
        if (!to_stack[k]) continue;
        if (s_args[k].fp) {
            fp_load_wire(core, F0, s_args[k].wire, s_args[k].f32 != 0);
            if (s_args[k].f32) fp_stfs(F0, R1, (int32_t)stkoff[k] + 40);
            else               fp_stfd(F0, R1, (int32_t)stkoff[k] + 40);
            continue;
        }
        load_wire(core, R5, s_args[k].wire);
        if (s_args[k].wide) {
            ppc_lwz(R6, R5, 0);                    /* high word */
            ppc_stw(R6, R1, (int32_t)stkoff[k] + 40);
            ppc_lwz(R6, R5, 4);                    /* low word */
            ppc_stw(R6, R1, (int32_t)stkoff[k] + 44);
        } else {
            ppc_stw(R5, R1, (int32_t)stkoff[k] + 40);
        }
    }
    for (uint32_t k = 0; k < argc; k++) {
        if (to_stack[k]) continue;
        if (to_fp[k]) { fp_load_wire(core, regno[k] + F1, s_args[k].wire, s_args[k].f32 != 0); continue; }
        if (s_args[k].wide) {
            load_wire(core, R3 + regno[k], s_args[k].wire);
            /* va_list reads the saved home as a native 64-bit object, so a
             * `...` pair is staged in memory order (high word in the even
             * register); a named pair keeps the ABI's even=low order, which
             * the prologue's parameter store mirrors. */
            if (s_args[k].variadic) {
                ppc_lwz(R3 + (uint32_t)regno[k] + 1u, R3 + regno[k], 4);  /* low word */
                ppc_lwz(R3 + regno[k], R3 + regno[k], 0);                 /* high word */
            } else {
                ppc_lwz(R3 + (uint32_t)regno[k] + 1u, R3 + regno[k], 0);  /* high word */
                ppc_lwz(R3 + regno[k], R3 + regno[k], 4);                 /* low word */
            }
        } else {
            load_wire(core, R3 + regno[k], s_args[k].wire);
        }
    }
    s_argc = 0;
    return total;
}

static void store_call_result(const IPCore *core, const Node *n, uint16_t nid) {
    if (n->flags & FLAG_FLOAT) {
        fp_store_wire(core, nid, F1, node_f32(n));
        return;
    }
    if (n->in2 != 0xffffu && n->in2 != WIRE_NONE) {
        load_wire(core, R5, n->in2);
        ppc_stw(R4, R5, 0);   /* high word */
        ppc_stw(R3, R5, 4);   /* low word */
        store_wire(core, nid, R5);
        return;
    }
    store_wire(core, nid, R3);
}

/* ---- comparisons --------------------------------------------------------- */

/* base CR bit (0=LT, 1=GT, 2=EQ) for a condition code and whether it inverts */
static void cc_bit(uint8_t cc, uint32_t *bit, bool *inv, bool *uns) {
    *inv = false;
    *uns = false;
    switch (cc) {
    case CC_EQ: *bit = 2; break;
    case CC_NE: *bit = 2; *inv = true; break;
    case CC_LT: *bit = 0; break;
    case CC_GE: *bit = 0; *inv = true; break;
    case CC_GT: *bit = 1; break;
    case CC_LE: *bit = 1; *inv = true; break;
    case CC_LO: *bit = 0; *uns = true; break;
    case CC_HS: *bit = 0; *uns = true; *inv = true; break;
    case CC_HI: *bit = 1; *uns = true; break;
    case CC_LS: *bit = 1; *uns = true; *inv = true; break;
    default:    *bit = 2; break;
    }
}

/* Compare r3 with r4, leaving the CR0 bits set. */
static void emit_compare(uint32_t a, uint32_t b, bool uns) {
    if (uns) ppc_cmplw(a, b);
    else     ppc_cmpw(a, b);
}

static void ppc_emit_rlwinm(uint32_t ra, uint32_t rs, uint32_t sh,
                            uint32_t mb, uint32_t me) {
    emit32(enc_m(rs, ra, sh & 31u, mb, me));
}

/* Branch to a label id from CR0 bit `bit`, inverted around a `b` so the
 * reach is the I-form's +/-32 MB rather than bc's +/-32 KB. */
static void emit_cr_branch(uint32_t bit, bool inv, uint32_t lbl) {
    uint32_t bo = inv ? 4u : 12u;
    emit32(enc_b(bo ^ 8u, bit, 8));   /* skip the b when the inverse holds */
    add_fixup(PFIX_JMP, s_off, lbl);
    ppc_b(0);
}

/* Compare f0 with f1 (fcmpu) and leave the 0/1 value of <cc> in r3. */
static void fp_cmp_value(uint8_t cc) {
    fp_fcmpu(F0, F1);
    ppc_mfcr(R3);
    switch (cc) {
    case CC_EQ: ppc_emit_rlwinm(R3, R3, 3, 31, 31); break;
    case CC_NE: ppc_emit_rlwinm(R3, R3, 3, 31, 31); ppc_xori(R3, R3, 1); break;
    case CC_LT: ppc_emit_rlwinm(R3, R3, 1, 31, 31); break;
    case CC_GT: ppc_emit_rlwinm(R3, R3, 2, 31, 31); break;
    case CC_LE: ppc_emit_rlwinm(R4, R3, 1, 31, 31);
                ppc_emit_rlwinm(R3, R3, 3, 31, 31);
                ppc_or(R3, R3, R4); break;
    case CC_GE: ppc_emit_rlwinm(R4, R3, 2, 31, 31);
                ppc_emit_rlwinm(R3, R3, 3, 31, 31);
                ppc_or(R3, R3, R4); break;
    default:    ppc_emit_rlwinm(R3, R3, 3, 31, 31); break;
    }
}

/* ---- atomics ------------------------------------------------------------- */

/* One 32-bit atomic operation.  in0 = address; LD/ST/ADD/RMW use in0/in1,
 * CAS uses in0 = address, in1 = expected-value pointer, in2 = desired.
 * imm = memory order, with the RMW operation in the upper bits. */
static void ppc_atomic(const IPCore *core, const Node *n) {
    uint16_t nid = (uint16_t)(n - g_cf.nodes);
    uint32_t width = cf_mem_width(n->aux);
    int order = n->imm & ((1u << ATOMIC_ORDER_BITS) - 1u);
    bool acquire = order != ATOMIC_RELAXED && order != ATOMIC_RELEASE;
    bool release = order >= ATOMIC_RELEASE;
    uint32_t fmask = width == 1u ? 0xFFu : width == 2u ? 0xFFFFu : 0xFFFFFFFFu;
    bool le = !cf_target_big_endian();

    load_wire(core, R5, n->in0);   /* address */

    if (n->op == OP_ATOMIC_LD) {
        if (acquire) ppc_lwsync();
        if (width == 1u) ppc_lbz(R3, R5, 0);
        else if (width == 2u) ppc_lhz(R3, R5, 0);
        else ppc_lwz(R3, R5, 0);
        store_wire(core, nid, R3);
        return;
    }
    if (n->op == OP_ATOMIC_ST) {
        load_wire(core, R6, n->in1);
        if (release) ppc_lwsync();
        if (width == 1u) ppc_stb(R6, R5, 0);
        else if (width == 2u) ppc_sth(R6, R5, 0);
        else ppc_stw(R6, R5, 0);
        return;
    }

    /* Sub-word objects are updated inside their aligned word.  Bit numbering
     * is least-significant-first in the value, so a little-endian target
     * shifts by the byte offset and a big-endian one by the distance from the
     * word's top.  The address mask goes through a register: `andi.` would
     * zero-extend 0xfffffffc and drop the top half of the address. */
    li32(R3, (int32_t)fmask);
    if (width != 4u) {
        li32(R4, 3);
        ppc_and(R10, R5, R4);              /* byte offset */
        if (!le) {
            /* shift = (4-width-offset)*8; offset and 4-width both fit in two
             * bits, so the subtraction is an XOR. */
            ppc_li(R11, (int32_t)(4u - width));
            ppc_xor(R10, R10, R11);
        }
        ppc_slw(R10, R10, R4);             /* (offset or 4-width-offset) << 3 */
        li32(R4, -4);
        ppc_and(R5, R5, R4);
    } else {
        ppc_li(R10, 0);
    }
    ppc_slw(R11, R3, R10);     /* field mask, in place */
    ppc_nor(R12, R11, R11);    /* its complement: ~x == nor(x,x) */

    if (n->op == OP_ATOMIC_CAS) {
        load_wire(core, R6, n->in2);   /* desired value */
        ppc_and(R6, R6, R3);
        ppc_slw(R6, R6, R10);          /* desired, in place */
        load_wire(core, R9, n->in1);   /* expected pointer */
        if (width == 1u) ppc_lbz(R9, R9, 0);
        else if (width == 2u) ppc_lhz(R9, R9, 0);
        else ppc_lwz(R9, R9, 0);       /* expected value */
        uint32_t retry = s_off;
        ppc_lwarx(R7, 0, R5);
        ppc_srw(R8, R7, R10);
        ppc_and(R8, R8, R3);           /* old field */
        ppc_cmpw(R8, R9);
        uint32_t fail = branch_placeholder(4, 2);  /* bne fail */
        ppc_and(R7, R7, R12);
        ppc_or(R7, R7, R6);
        ppc_stwcx(R7, 0, R5);
        emit32(enc_b(4, 2, (int32_t)retry - (int32_t)s_off)); /* bne retry */
        ppc_li(R4, 1);
        uint32_t done = s_off;
        ppc_b(0);
        patch_bc(fail, s_off);
        load_wire(core, R4, n->in1);   /* expected pointer again */
        if (width == 1u) ppc_stb(R8, R4, 0);
        else if (width == 2u) ppc_sth(R8, R4, 0);
        else ppc_stw(R8, R4, 0);       /* *expected = old value */
        ppc_li(R4, 0);
        {
            uint32_t w = enc_i((int32_t)s_off - (int32_t)done, 0);
            s_buf[done + 0] = (uint8_t)(w >> 24);
            s_buf[done + 1] = (uint8_t)(w >> 16);
            s_buf[done + 2] = (uint8_t)(w >> 8);
            s_buf[done + 3] = (uint8_t)w;
        }
        store_wire(core, nid, R4);
        return;
    }

    /* ADD / RMW: retry loop returning the old field. */
    load_wire(core, R6, n->in1);
    unsigned rmw = (unsigned)n->imm >> ATOMIC_ORDER_BITS;
    uint32_t retry = s_off;
    ppc_lwarx(R7, 0, R5);
    ppc_srw(R8, R7, R10);
    ppc_and(R8, R8, R3);               /* old field */
    switch (rmw) {
    case ATOMIC_RMW_ADD: case ATOMIC_RMW_C11_ADD: ppc_add(R9, R8, R6); break;
    case ATOMIC_RMW_SUB: case ATOMIC_RMW_C11_SUB: ppc_sub(R9, R8, R6); break;
    case ATOMIC_RMW_AND: ppc_and(R9, R8, R6); break;
    case ATOMIC_RMW_OR:  ppc_or(R9, R8, R6);  break;
    case ATOMIC_RMW_XOR: ppc_xor(R9, R8, R6); break;
    case ATOMIC_RMW_EXCHANGE: ppc_mr(R9, R6); break;
    default: cf_die(0, "PPC32: unsupported atomic RMW operation %u", rmw);
    }
    ppc_and(R9, R9, R3);               /* keep it inside the field */
    ppc_slw(R9, R9, R10);
    ppc_and(R7, R7, R12);
    ppc_or(R7, R7, R9);
    ppc_stwcx(R7, 0, R5);
    emit32(enc_b(4, 2, (int32_t)retry - (int32_t)s_off)); /* bne retry */
    store_wire(core, nid, R8);
}

/* ---- per-core emission --------------------------------------------------- */

static void emit_core(IPCore *core) {
    core->jit_offset = s_off;
    if (CF_DEBUG) cf_debug_core(core);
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

    /* r14..r30 are callee-saved; save exactly the ones the allocator used. */
    s_saved_count = 0;
    for (uint32_t r = 14; r < 31; r++)
        if (core->used_callee_mask & (1u << r)) s_saved_regs[s_saved_count++] = (uint8_t)r;
    s_gpr_span = ((uint32_t)s_saved_count * 4u + 7u) & ~7u;
    s_fp_saved = 0;
    for (uint32_t r = 14; r < 32; r++)
        if (core->used_callee_fp_mask & (1u << r)) s_fp_saved_regs[s_fp_saved++] = (uint8_t)r;
    s_slot_base = 16u + s_gpr_span + (uint32_t)s_fp_saved * 8u;

    s_frame_bytes = ((s_slot_base + max_slots * 8u + local_mem) + 15u) & ~15u;

    /* Prologue: save LR/r31 below the caller's sp, r31 = caller sp, allocate.
     * stwu's displacement is 16-bit signed, so a larger frame is subtracted
     * with r12 as scratch (r12 carries no argument). */
    ppc_mflr(R0);
    if (s_frame_bytes <= 32767u) {
        ppc_stw(R0, R1, -4);
        ppc_stw(R31, R1, -8);
        ppc_mr(R31, R1);
        ppc_stwu(R1, R1, -(int32_t)s_frame_bytes);
    } else {
        ppc_stw(R0, R1, -4);
        ppc_stw(R31, R1, -8);
        ppc_mr(R31, R1);
        li32(R12, s_frame_bytes);
        ppc_sub(R1, R1, R12);            /* r1 - r12 */
    }
    for (int k = 0; k < s_saved_count; k++)
        ppc_stw(s_saved_regs[k], R31, -12 - 4 * k);
    if (core->uses_va_start)
        for (uint32_t r = 0; r < 8u; r++) ppc_stw(R3 + r, R31, (int32_t)(8u + 4u * r));
    for (int k = 0; k < s_fp_saved; k++)
        fp_stfd(s_fp_saved_regs[k], R31, -(int32_t)(16u + s_gpr_span) - 8 * k);

    {
        uint32_t reg = 0, stack_off = 0, fp_reg = 0;
        uint32_t arg_off = 8u + 32u;   /* stack arguments follow the parameter area */
        for (uint16_t p = 0; p < core->num_params; p++) {
            CType pty = g_cf.param_types[core->param_offset + p];
            if (ty_is_float(pty)) {
                bool f32 = ty_is_f32(pty);
                if (fp_reg < 8u) {
                    fp_store_local(&core->slots[p], fp_reg + F1, f32);
                    fp_reg++;
                } else {
                    if (!f32 && (stack_off & 7u)) stack_off = (stack_off + 7u) & ~7u;
                    if (f32) fp_lfs(F0, R31, (int32_t)(arg_off + stack_off));
                    else     fp_lfd(F0, R31, (int32_t)(arg_off + stack_off));
                    fp_store_local(&core->slots[p], F0, f32);
                    stack_off += f32 ? 4u : 8u;
                }
                continue;
            }
            bool wide = ty_is_wide_int(pty);
            uint32_t need = wide ? 2u : 1u;
            if (wide && (reg & 1u)) reg++;
            if (reg + need <= 8u) {
                if (wide) {
                    int32_t off = g_cf.body_params[core->body_param_offset + p].quad_offset -
                                  (int32_t)s_frame_bytes;
                    sw_at(R3 + reg + 1u, off);      /* high word first */
                    sw_at(R3 + reg, off + 4);       /* low word */
                } else {
                    store_local(&core->slots[p], R3 + reg);
                }
                reg += need;
            } else {
                if (wide) {
                    if (stack_off & 4u) stack_off += 4u;
                    int32_t off = g_cf.body_params[core->body_param_offset + p].quad_offset -
                                  (int32_t)s_frame_bytes;
                    lw_at(R6, (int32_t)(arg_off + stack_off));   /* high word */
                    lw_at(R5, (int32_t)(arg_off + stack_off) + 4); /* low word */
                    sw_at(R6, off);
                    sw_at(R5, off + 4);
                    stack_off += 8;
                } else {
                    lw_at(R5, (int32_t)(arg_off + stack_off));
                    store_local(&core->slots[p], R5);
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
        case OP_CONST:
            if (n->flags & FLAG_FLOAT) {
                uint64_t bits = (uint64_t)g_cf.consts[n->imm];
                if (node_f32(n)) {
                    li32(R3, (uint32_t)bits);
                    store_wire(core, i, R3);
                } else {
                    /* native big-endian double: high word first */
                    li32(R3, (uint32_t)(bits >> 32));
                    store_wire(core, i, R3);
                    li32(R3, (uint32_t)bits);
                    sw_at(R3, slot_disp(dst) + 4);
                }
                break;
            }
            li32(R3, (uint32_t)g_cf.consts[n->imm]);
            store_wire(core, i, R3);
            break;
        case OP_FFLOP_RD:
            if (n->flags & FLAG_FLOAT) {
                fp_load_local(F0, &core->slots[n->imm], node_f32(n));
                fp_store_wire(core, i, F0, node_f32(n));
            } else {
                load_local(R3, &core->slots[n->imm]);
                store_wire(core, i, R3);
            }
            break;
        case OP_FFLOP_WR:
            if (n->flags & FLAG_FLOAT) {
                fp_load_wire(core, F0, n->in0, node_f32(n));
                fp_store_local(&core->slots[n->imm], F0, node_f32(n));
            } else {
                load_wire(core, R3, n->in0);
                store_local(&core->slots[n->imm], R3);
            }
            break;
        case OP_COPY:
        case OP_SXTW:
        case OP_UXTW:
            if ((n->flags & FLAG_FLOAT) && n->op == OP_COPY) {
                fp_load_wire(core, F0, n->in0, node_f32(n));
                fp_store_wire(core, i, F0, node_f32(n));
            } else {
                load_wire(core, R3, n->in0);
                store_wire(core, i, R3);
            }
            break;
        case OP_SXTB:
            load_wire(core, R3, n->in0);
            ppc_extsb(R3, R3);
            store_wire(core, i, R3);
            break;
        case OP_SXTH:
            load_wire(core, R3, n->in0);
            ppc_extsh(R3, R3);
            store_wire(core, i, R3);
            break;
        case OP_UXTB:
            load_wire(core, R3, n->in0);
            ppc_emit_rlwinm(R3, R3, 0, 24, 31);
            store_wire(core, i, R3);
            break;
        case OP_UXTH:
            load_wire(core, R3, n->in0);
            ppc_emit_rlwinm(R3, R3, 0, 16, 31);
            store_wire(core, i, R3);
            break;
        case OP_ADD:
            load_wire(core, R3, n->in0);
            load_wire(core, R4, n->in1);
            ppc_add(R3, R3, R4);
            store_wire(core, i, R3);
            break;
        case OP_SUB:
            load_wire(core, R3, n->in0);
            load_wire(core, R4, n->in1);
            ppc_sub(R3, R3, R4);
            store_wire(core, i, R3);
            break;
        case OP_ADD_IMM:
            load_wire(core, R3, n->in0);
            add_imm32(R3, R3, (int32_t)n->imm);
            store_wire(core, i, R3);
            break;
        case OP_SUB_IMM:
            load_wire(core, R3, n->in0);
            add_imm32(R3, R3, -(int32_t)n->imm);
            store_wire(core, i, R3);
            break;
        case OP_NEG:
            load_wire(core, R3, n->in0);
            ppc_neg(R3, R3);
            store_wire(core, i, R3);
            break;
        case OP_ABS:
            load_wire(core, R3, n->in0);
            ppc_srawi(R4, R3, 31);
            ppc_xor(R3, R3, R4);
            ppc_sub(R3, R3, R4);
            store_wire(core, i, R3);
            break;
        case OP_BITNOT:
            load_wire(core, R3, n->in0);
            ppc_nor(R3, R3, R3);
            store_wire(core, i, R3);
            break;
        case OP_LNOT:
            load_wire(core, R3, n->in0);
            ppc_cntlzw(R3, R3);
            ppc_emit_rlwinm(R3, R3, 27, 5, 31);  /* >> 5 */
            store_wire(core, i, R3);
            break;
        case OP_MUL:
            load_wire(core, R3, n->in0);
            load_wire(core, R4, n->in1);
            ppc_mullw(R3, R3, R4);
            store_wire(core, i, R3);
            break;
        case OP_SDIV:
            load_wire(core, R3, n->in0);
            load_wire(core, R4, n->in1);
            ppc_divw(R3, R3, R4);
            store_wire(core, i, R3);
            break;
        case OP_UDIV:
            load_wire(core, R3, n->in0);
            load_wire(core, R4, n->in1);
            ppc_divwu(R3, R3, R4);
            store_wire(core, i, R3);
            break;
        case OP_SMOD:
        case OP_UMOD:
            load_wire(core, R3, n->in0);
            load_wire(core, R4, n->in1);
            if (n->op == OP_SMOD) ppc_divw(R5, R3, R4);
            else                  ppc_divwu(R5, R3, R4);
            ppc_mullw(R5, R5, R4);
            ppc_sub(R3, R3, R5);   /* a - q*b */
            store_wire(core, i, R3);
            break;
        case OP_AND:
            load_wire(core, R3, n->in0);
            load_wire(core, R4, n->in1);
            ppc_and(R3, R3, R4);
            store_wire(core, i, R3);
            break;
        case OP_OR:
            load_wire(core, R3, n->in0);
            load_wire(core, R4, n->in1);
            ppc_or(R3, R3, R4);
            store_wire(core, i, R3);
            break;
        case OP_XOR:
            load_wire(core, R3, n->in0);
            load_wire(core, R4, n->in1);
            ppc_xor(R3, R3, R4);
            store_wire(core, i, R3);
            break;
        case OP_AND_IMM:
            load_wire(core, R3, n->in0);
            li32(R4, (uint32_t)g_cf.consts[n->imm]);
            ppc_and(R3, R3, R4);
            store_wire(core, i, R3);
            break;
        case OP_SHL_IMM:
            load_wire(core, R3, n->in0);
            ppc_emit_rlwinm(R3, R3, (uint32_t)n->aux, 0, 31u - (uint32_t)n->aux);
            store_wire(core, i, R3);
            break;
        case OP_LSR_IMM:
            load_wire(core, R3, n->in0);
            if (n->aux == 0) { /* no-op */ }
            else ppc_emit_rlwinm(R3, R3, 32u - (uint32_t)n->aux, (uint32_t)n->aux, 31);
            store_wire(core, i, R3);
            break;
        case OP_ASR_IMM:
            load_wire(core, R3, n->in0);
            ppc_srawi(R3, R3, (uint32_t)n->aux);
            store_wire(core, i, R3);
            break;
        case OP_SHL:
            load_wire(core, R3, n->in0);
            load_wire(core, R4, n->in1);
            ppc_slw(R3, R3, R4);
            store_wire(core, i, R3);
            break;
        case OP_LSR:
            load_wire(core, R3, n->in0);
            load_wire(core, R4, n->in1);
            ppc_srw(R3, R3, R4);
            store_wire(core, i, R3);
            break;
        case OP_ASR:
            load_wire(core, R3, n->in0);
            load_wire(core, R4, n->in1);
            ppc_sraw(R3, R3, R4);
            store_wire(core, i, R3);
            break;
        case OP_DSP_ADD_SHL:
            load_wire(core, R3, n->in0);
            load_wire(core, R4, n->in1);
            ppc_emit_rlwinm(R4, R4, (uint32_t)n->aux, 0, 31u - (uint32_t)n->aux);
            ppc_add(R3, R3, R4);
            store_wire(core, i, R3);
            break;
        case OP_DSP_ADD_ASR:
            load_wire(core, R3, n->in0);
            load_wire(core, R4, n->in1);
            ppc_srawi(R4, R4, (uint32_t)n->aux);
            ppc_add(R3, R3, R4);
            store_wire(core, i, R3);
            break;
        case OP_DSP_MADD:
            load_wire(core, R3, n->in0);
            load_wire(core, R4, n->in1);
            load_wire(core, R5, n->in2);
            ppc_mullw(R3, R3, R4);
            ppc_add(R3, R3, R5);
            store_wire(core, i, R3);
            break;
        case OP_DSP_MSUB:
            load_wire(core, R3, n->in0);
            load_wire(core, R4, n->in1);
            load_wire(core, R5, n->in2);
            ppc_mullw(R3, R3, R4);
            ppc_sub(R3, R5, R3);   /* in2 - in0*in1 */
            store_wire(core, i, R3);
            break;
        case OP_SMULH:
            load_wire(core, R3, n->in0);
            load_wire(core, R4, n->in1);
            ppc_mulhw(R3, R3, R4);
            store_wire(core, i, R3);
            break;
        case OP_MULHI32:
            load_wire(core, R3, n->in0);
            load_wire(core, R4, n->in1);
            ppc_mulhwu(R3, R3, R4);
            store_wire(core, i, R3);
            break;
        case OP_POPCNT: {
            /* SWAR population count over 32 bits. */
            load_wire(core, R3, n->in0);
            ppc_emit_rlwinm(R4, R3, 31, 1, 31);    /* srwi 1 */
            li32(R5, 0x55555555u);
            ppc_and(R4, R4, R5);
            ppc_sub(R3, R3, R4);                   /* x - ((x>>1) & mask) */
            ppc_emit_rlwinm(R4, R3, 30, 2, 31);    /* srwi 2 */
            li32(R5, 0x33333333u);
            ppc_and(R4, R4, R5);
            ppc_and(R3, R3, R5);
            ppc_add(R3, R3, R4);
            ppc_emit_rlwinm(R4, R3, 28, 4, 31);    /* srwi 4 */
            ppc_add(R3, R3, R4);
            li32(R5, 0x0F0F0F0Fu);
            ppc_and(R3, R3, R5);
            li32(R5, 0x01010101u);
            ppc_mullw(R3, R3, R5);
            ppc_emit_rlwinm(R3, R3, 8, 24, 31);    /* srwi 24 */
            store_wire(core, i, R3);
            break;
        }
        case OP_CLZ:
            load_wire(core, R3, n->in0);
            ppc_cntlzw(R3, R3);
            ppc_addi(R3, R3, 32);
            store_wire(core, i, R3);
            break;
        case OP_CTZ:
            /* tz32(x) = 31 - clz32(x & -x); 64 when x is zero.  The branch
             * must test x itself, before it is consumed. */
            load_wire(core, R3, n->in0);
            ppc_cmpwi(R3, 0);
            {
                uint32_t at = branch_placeholder(4, 2);     /* bne x != 0 */
                ppc_li(R3, 64);
                uint32_t skip = branch_placeholder(20, 0);  /* b done */
                patch_bc(at, s_off);
                ppc_neg(R4, R3);
                ppc_and(R3, R3, R4);
                ppc_cntlzw(R3, R3);
                ppc_li(R5, 31);
                ppc_sub(R3, R5, R3);
                patch_bc(skip, s_off);
            }
            store_wire(core, i, R3);
            break;
        case OP_CMP:
            load_wire(core, R3, n->in0);
            load_wire(core, R4, n->in1);
            {
                uint32_t bit; bool inv, uns;
                cc_bit((uint8_t)n->aux, &bit, &inv, &uns);
                emit_compare(R3, R4, uns);
                ppc_mfcr(R3);
                ppc_emit_rlwinm(R3, R3, bit + 1u, 31, 31);
                if (inv) ppc_xori(R3, R3, 1u);
            }
            store_wire(core, i, R3);
            break;
        case OP_CMP_IMM:
            load_wire(core, R3, n->in0);
            li32(R4, (uint32_t)(int32_t)n->imm);
            {
                uint32_t bit; bool inv, uns;
                cc_bit((uint8_t)n->aux, &bit, &inv, &uns);
                emit_compare(R3, R4, uns);
                ppc_mfcr(R3);
                ppc_emit_rlwinm(R3, R3, bit + 1u, 31, 31);
                if (inv) ppc_xori(R3, R3, 1u);
            }
            store_wire(core, i, R3);
            break;
        case OP_MUX: {
            if (n->flags & FLAG_FLOAT) {
                bool single = node_f32(n);
                load_wire(core, R5, n->in2);
                fp_load_wire(core, F0, n->in1, single);
                fp_load_wire(core, F1, n->in0, single);
                ppc_cmpwi(R5, 0);
                uint32_t at = branch_placeholder(12, 2);   /* beq -> false */
                fp_store_wire(core, i, F1, single);
                uint32_t at2 = s_off;
                ppc_b(0);
                patch_bc(at, s_off);
                fp_store_wire(core, i, F0, single);
                patch_bc(at2, s_off);
                break;
            }
            load_wire(core, R5, n->in2);
            load_wire(core, R3, n->in1);
            load_wire(core, R4, n->in0);
            ppc_cmpwi(R5, 0);
            uint32_t at = branch_placeholder(12, 2);   /* beq -> false */
            ppc_mr(R3, R4);
            patch_bc(at, s_off);
            store_wire(core, i, R3);
            break;
        }
        case OP_MUX_CMP_IMM: {
            load_wire(core, R5, n->in2);
            load_wire(core, R3, n->in1);
            load_wire(core, R4, n->in0);
            li32(R6, (uint32_t)(int32_t)n->imm);
            uint32_t bit; bool inv, uns;
            cc_bit((uint8_t)n->aux, &bit, &inv, &uns);
            emit_compare(R5, R6, uns);
            uint32_t at = branch_placeholder(inv ? 12 : 4, bit);
            ppc_mr(R3, R4);
            patch_bc(at, s_off);
            store_wire(core, i, R3);
            break;
        }
        case OP_MUX_TST1: {
            load_wire(core, R5, n->in2);
            load_wire(core, R3, n->in0);
            load_wire(core, R4, n->in1);
            emit32(enc_d(28, R5, R6, 1));              /* andi. r6, r5, 1 */
            uint32_t at = branch_placeholder(12, 2);   /* beq (bit == 0) -> done */
            if (n->aux) add_imm32(R4, R4, (int32_t)n->aux);
            ppc_mr(R3, R4);
            patch_bc(at, s_off);
            store_wire(core, i, R3);
            break;
        }
        case OP_FADD:
        case OP_FSUB:
        case OP_FMUL:
        case OP_FDIV: {
            bool single = node_f32(n);
            uint32_t opcode = single ? 59u : 63u;
            fp_load_wire(core, F0, n->in0, single);
            fp_load_wire(core, F1, n->in1, single);
            if (n->op == OP_FMUL)      fp_a(opcode, F0, F0, F1, 0, 25);
            else if (n->op == OP_FADD) fp_x(opcode, F0, F0, F1, 21);
            else if (n->op == OP_FSUB) fp_x(opcode, F0, F0, F1, 20);
            else                      fp_x(opcode, F0, F0, F1, 18);
            fp_store_wire(core, i, F0, single);
            break;
        }
        case OP_FNEG:
            fp_load_wire(core, F0, n->in0, node_f32(n));
            fp_x(63u, F0, F0, 0, 40);
            fp_store_wire(core, i, F0, node_f32(n));
            break;
        case OP_FABS:
            fp_load_wire(core, F0, n->in0, node_f32(n));
            fp_x(63u, F0, F0, 0, 264);
            fp_store_wire(core, i, F0, node_f32(n));
            break;
        case OP_FSQRT:
            fp_load_wire(core, F0, n->in0, node_f32(n));
            fp_x(node_f32(n) ? 59u : 63u, F0, F0, 0, 22);
            fp_store_wire(core, i, F0, node_f32(n));
            break;
        case OP_FFLOOR: {
            bool single = node_f32(n);
            fp_load_wire(core, F0, n->in0, single);
            fp_x(63u, F1, F0, 0, 15);            /* fctiwz f1, f0 */
            fp_store(dst, F1, false);            /* the int32 in the low word */
            lw_at(R3, slot_disp(dst) + 4);       /* int32 result */
            fp_int_to_double(F1, F2, R3, R5, dst, false);
            fp_fcmpu(F0, F1);
            /* CR0[LT] is exactly x < trunc(x): only then does floor need to
             * step down by one. */
            uint32_t at = branch_placeholder(12, 0);
            /* subtract 1.0 */
            li32(R5, 0x3FF00000u);
            sw_at(R5, slot_disp(dst) + 0);
            li32(R5, 0);
            sw_at(R5, slot_disp(dst) + 4);
            fp_lfd(F2, R31, slot_disp(dst));
            fp_x(63u, F1, F1, F2, 20);           /* fsub f1, f1, f2 */
            patch_bc(at, s_off);
            fp_store(dst, F1, single);
            break;
        }
        case OP_FMIN:
        case OP_FMAX: {
            bool single = node_f32(n);
            fp_load_wire(core, F0, n->in0, single);
            fp_load_wire(core, F1, n->in1, single);
            fp_fcmpu(F0, F1);
            ppc_mfcr(R3);
            /* branch when the first operand should be kept */
            uint32_t bit = n->op == OP_FMIN ? 0u : 1u;   /* min: a < b ; max: a > b */
            uint32_t at = branch_placeholder(12, bit);
            ppc_mr(R3, R3);                              /* no-op to keep layout simple */
            fp_store_wire(core, i, F1, single);
            uint32_t at2 = s_off;
            ppc_b(0);
            patch_bc(at, s_off);
            fp_store_wire(core, i, F0, single);
            {
                uint32_t w = enc_i((int32_t)s_off - (int32_t)at2, 0);
                s_buf[at2 + 0] = (uint8_t)(w >> 24);
                s_buf[at2 + 1] = (uint8_t)(w >> 16);
                s_buf[at2 + 2] = (uint8_t)(w >> 8);
                s_buf[at2 + 3] = (uint8_t)w;
            }
            break;
        }
        case OP_DSP_FMADD: {
            bool single = node_f32(n);
            fp_load_wire(core, F0, n->in2, single);
            fp_load_wire(core, F1, n->in0, single);
            fp_load_wire(core, F2, n->in1, single);
            fp_a(single ? 59u : 63u, F0, F1, F2, F0, 29); /* fmadd(s) */
            fp_store_wire(core, i, F0, single);
            break;
        }
        case OP_DSP_FMSUB: {
            bool single = node_f32(n);
            fp_load_wire(core, F0, n->in2, single);
            fp_load_wire(core, F1, n->in0, single);
            fp_load_wire(core, F2, n->in1, single);
            fp_a(single ? 59u : 63u, F0, F1, F2, F0, 30); /* fnmsub(s) */
            fp_store_wire(core, i, F0, single);
            break;
        }
        case OP_FCMP: {
            fp_load_wire(core, F0, n->in0, node_f32(n));
            fp_load_wire(core, F1, n->in1, node_f32(n));
            fp_cmp_value((uint8_t)n->aux);
            store_wire(core, i, R3);
            break;
        }
        case OP_BR_FCMP: {
            fp_load_wire(core, F0, n->in0, node_f32(n));
            fp_load_wire(core, F1, n->in1, node_f32(n));
            fp_cmp_value((uint8_t)n->aux);
            ppc_cmpwi(R3, 0);
            /* fp_cmp_value leaves 0/1 in r3: branch when it is nonzero. */
            emit_cr_branch(2u, true, (uint32_t)n->imm);
            break;
        }
        case OP_ITOF:
        case OP_UTOF:
            load_wire(core, R3, n->in0);
            fp_int_to_double(F0, F1, R3, R4, dst, n->op == OP_UTOF);
            fp_store(dst, F0, node_f32(n));
            break;
        case OP_FTOI:
        case OP_FTOU: {
            /* fctiwz converts as signed, so values at or above 2^31 would
             * saturate: convert x - 2^31 and add 2^31 back. */
            fp_load_wire(core, F0, n->in0, node_f32(n));
            int32_t off = slot_disp(dst);
            li32(R5, 0x41E00000u); sw_at(R5, off);       /* 2^31, native order */
            li32(R5, 0);          sw_at(R5, off + 4);
            fp_lfd(F1, R31, off);
            fp_fcmpu(F0, F1);
            uint32_t at = branch_placeholder(12, 0);     /* blt x < 2^31 */
            fp_x(63u, F2, F0, F1, 20);                   /* fsub f2, f0, f1 */
            fp_x(63u, F2, 0, F2, 15);                    /* fctiwz f2, f2 */
            fp_store(dst, F2, false);
            lw_at(R3, off + 4);
            li32(R5, 0x80000000u);
            ppc_add(R3, R3, R5);
            uint32_t skip = branch_placeholder(20, 0);   /* b done */
            patch_bc(at, s_off);
            fp_x(63u, F0, 0, F0, 15);                    /* fctiwz f0, f0 */
            fp_store(dst, F0, false);
            lw_at(R3, off + 4);
            patch_bc(skip, s_off);
            store_wire(core, i, R3);
            break;
        }
        case OP_F32_TO_F64:
            fp_load_wire(core, F0, n->in0, true);
            fp_store_wire(core, i, F0, false);
            break;
        case OP_F64_TO_F32:
            fp_load_wire(core, F0, n->in0, false);
            fp_x(63u, F0, 0, F0, 12);        /* frsp: round to single */
            fp_store_wire(core, i, F0, true);
            break;
        case OP_ATOMIC_FENCE:
            if (n->imm >= ATOMIC_SEQ_CST) ppc_sync();
            else                         ppc_lwsync();
            break;
        case OP_ATOMIC_LD:
        case OP_ATOMIC_ST:
        case OP_ATOMIC_ADD:
        case OP_ATOMIC_RMW:
        case OP_ATOMIC_CAS:
            ppc_atomic(core, n);
            break;
        case OP_STACK_ADDR:
            add_imm32(R3, R31, (int32_t)n->imm - (int32_t)s_frame_bytes);
            store_wire(core, i, R3);
            break;
        case OP_VA_BASE:
            if (n->aux != VA_STACK)
                cf_die(0, "PPC32: only the stack va_list area is supported");
            add_imm32(R3, R31, 8 + (int32_t)n->imm);
            store_wire(core, i, R3);
            break;
        case OP_ALLOCA:
            load_wire(core, R3, n->in0);
            ppc_lwz(R3, R3, 4);   /* low word of the 64-bit size */
            ppc_addi(R3, R3, 15);
            ppc_emit_rlwinm(R3, R3, 0, 0, 27);
            ppc_sub(R1, R1, R3);      /* r1 - r3 */
            ppc_mr(R3, R1);
            store_wire(core, i, R3);
            break;
        case OP_STR_ADDR:
            emit_addr(PFIX_STR, (uint32_t)n->imm, R3);
            store_wire(core, i, R3);
            break;
        case OP_GLOB_ADDR:
            emit_addr(PFIX_GLOB, (uint32_t)n->imm, R3);
            store_wire(core, i, R3);
            break;
        case OP_CORE_ADDR:
            if (n->aux == 1) {
                if (!obj_mode()) cf_die(0, "PPC32: external function addresses require object mode");
                emit_addr(PFIX_OBJ_EXTERN, (uint32_t)n->imm, R3);
            } else {
                emit_addr(PFIX_CORE_ADDR, (uint32_t)n->imm, R3);
            }
            store_wire(core, i, R3);
            break;
        case OP_MEM_LD: {
            uint8_t mk = (uint8_t)(n->aux & 0x0Fu);
            emit_mem_addr(core, n);
            if (mk == MEM_F32) { fp_lfs(F0, R3, 0); fp_store_wire(core, i, F0, true); break; }
            if (mk == MEM_F64) { fp_lfd(F0, R3, 0); fp_store_wire(core, i, F0, false); break; }
            switch (mk) {
            case MEM_I8:  ppc_lbz(R3, R3, 0); ppc_extsb(R3, R3); break;
            case MEM_U8:  ppc_lbz(R3, R3, 0); break;
            case MEM_I16: ppc_lha(R3, R3, 0); break;
            case MEM_U16: ppc_lhz(R3, R3, 0); break;
            case MEM_I32:
            case MEM_U32: ppc_lwz(R3, R3, 0); break;
            case MEM_I64: {
                /* Materialise the loaded 8-byte object in the destination
                 * slot and return its address as the wide-int handle. */
                int32_t d = slot_disp(expr_slot(core, i));
                ppc_lwz(R4, R3, 0);
                ppc_lwz(R5, R3, 4);
                sw_at(R4, d);
                sw_at(R5, d + 4);
                add_imm32(R3, R31, d);
                break;
            }
            default: cf_die(0, "PPC32: 64-bit/FP memory loads are not supported yet");
            }
            store_wire(core, i, R3);
            break;
        }
        case OP_MEM_ST: {
            uint8_t mk = (uint8_t)(n->aux & 0x0Fu);
            emit_mem_addr(core, n);
            if (mk == MEM_F32) { fp_load_wire(core, F0, n->in2, true);  fp_stfs(F0, R3, 0); break; }
            if (mk == MEM_F64) { fp_load_wire(core, F0, n->in2, false); fp_stfd(F0, R3, 0); break; }
            load_wire(core, R4, n->in2);
            switch (mk) {
            case MEM_I8:
            case MEM_U8:  ppc_stb(R4, R3, 0); break;
            case MEM_I16:
            case MEM_U16: ppc_sth(R4, R3, 0); break;
            case MEM_I32:
            case MEM_U32: ppc_stw(R4, R3, 0); break;
            case MEM_I64: {
                /* A constant is still a single 64-bit pool value; anything
                 * else is a handle on an 8-byte object (copy word for word,
                 * which keeps the target's native word order). */
                const Node *vn = &g_cf.nodes[n->in2];
                if (vn->op == OP_CONST) {
                    uint64_t bits = (uint64_t)g_cf.consts[vn->imm];
                    uint32_t lo = (uint32_t)bits, hi = (uint32_t)(bits >> 32);
                    li32(R4, cf_target_big_endian() ? hi : lo);
                    ppc_stw(R4, R3, 0);
                    li32(R4, cf_target_big_endian() ? lo : hi);
                    ppc_stw(R4, R3, 4);
                } else {
                    ppc_lwz(R5, R4, 4);
                    ppc_stw(R5, R3, 4);
                    ppc_lwz(R5, R4, 0);
                    ppc_stw(R5, R3, 0);
                }
                break;
            }
            default: cf_die(0, "PPC32: 64-bit/FP memory stores are not supported yet");
            }
            break;
        }
        case OP_MEM_BLOCK:
            if (n->imm == 0) break;
            load_wire(core, R3, n->in0);
            if (n->in1 != 0xffffu) load_wire(core, R4, n->in1);
            li32(R5, (uint32_t)n->imm);
            ppc_mtctr(R5);
            {
                uint32_t loop = s_off;
                if (n->in1 != 0xffffu) { ppc_lbz(R6, R4, 0); ppc_addi(R4, R4, 1); }
                else                  ppc_li(R6, 0);
                ppc_stb(R6, R3, 0);
                ppc_addi(R3, R3, 1);
                emit32(enc_b(16, 0, (int32_t)loop - (int32_t)s_off)); /* bdnz */
            }
            break;
        case OP_PEEK8:
        case OP_PEEK32:
            load_wire(core, R3, n->in0);
            if (n->op == OP_PEEK8) ppc_lbz(R3, R3, 0);
            else                  ppc_lwz(R3, R3, 0);
            store_wire(core, i, R3);
            break;
        case OP_POKE8:
        case OP_POKE32:
            load_wire(core, R3, n->in0);
            load_wire(core, R4, n->in1);
            if (n->op == OP_POKE8) ppc_stb(R4, R3, 0);
            else                  ppc_stw(R4, R3, 0);
            break;
        case OP_ARG: {
            bool fp = (n->flags & FLAG_FLOAT) != 0;
            if (s_argc < MAX_CALL_ARGS)
                s_args[s_argc++] = (Ppc32Arg){ n->in0,
                                              (uint8_t)(!fp && n->imm == 8),
                                              (uint8_t)fp,
                                              (uint8_t)(fp && (n->flags & FLAG_F32)),
                                              (uint8_t)(n->next != 0xFFFFu) };
            break;
        }
        case OP_CORE_CALL:
        case OP_CORE_TAIL: {
            uint32_t arg_stk = flush_args(core);
            add_fixup(PFIX_CORE_CALL, s_off, (uint32_t)n->imm);
            ppc_bl(0);
            if (arg_stk > 0u) ppc_addi(R1, R1, (int32_t)arg_stk);
            if (n->op == OP_CORE_TAIL) {
                emit_epilogue();
            } else {
                store_call_result(core, n, i);
            }
            break;
        }
        case OP_CALL_IND: {
            load_wire(core, R11, n->in0);
            uint32_t arg_stk = flush_args(core);
            ppc_mtctr(R11);
            ppc_bctrl();
            if (arg_stk > 0u) ppc_addi(R1, R1, (int32_t)arg_stk);
            store_call_result(core, n, i);
            break;
        }
        case OP_EXTERN_CALL: {
            const char *fn = g_cf.externs[n->imm].name;
            uint32_t arg_stk = flush_args(core);
            if (obj_mode()) {
                add_fixup(PFIX_EXTERN_CALL, s_off, (uint32_t)n->imm);
                ppc_bl(0);
                if (arg_stk > 0u) ppc_addi(R1, R1, (int32_t)arg_stk);
                store_call_result(core, n, i);
                break;
            }
            if (strcmp(fn, "putchar") == 0) {
                li32(R4, BM_PPC32_UART);
                ppc_stb(R3, R4, 0);
                ppc_li(R3, 0);
            } else if (strcmp(fn, "exit") == 0 || strcmp(fn, "_exit") == 0 ||
                       strcmp(fn, "abort") == 0 || strcmp(fn, "cpu_poweroff") == 0) {
                ppc_b(0); /* spin; the harness stops QEMU */
            } else {
                cf_die(0, "PPC32: extern call '%s' is not available in --bare-metal mode", fn);
            }
            if (arg_stk > 0u) ppc_addi(R1, R1, (int32_t)arg_stk);
            store_call_result(core, n, i);
            break;
        }
        case OP_JMP:
            add_fixup(PFIX_JMP, s_off, (uint32_t)n->imm);
            ppc_b(0);
            break;
        case OP_JMP_IND:
            load_wire(core, R3, n->in0);
            ppc_mtctr(R3);
            ppc_bctr();
            break;
        case OP_LABEL_ADDR:
            emit_addr(PFIX_LABEL_ADDR, (uint32_t)n->imm, R3);
            store_wire(core, i, R3);
            break;
        case OP_SWITCH_TBL: {
            uint32_t tid = (uint32_t)n->imm;
            uint32_t cnt = g_cf.switch_tables[tid].count;
            uint32_t def = g_cf.switch_tables[tid].default_lbl;
            int64_t  min_v = g_cf.switch_tables[tid].min_val;
            uint32_t entry_off = g_cf.switch_tables[tid].entry_offset;
            load_wire(core, R3, n->in0);
            if (min_v != 0) add_imm32(R3, R3, (int32_t)(0 - min_v));
            li32(R4, cnt);
            ppc_cmplw(R3, R4);
            add_fixup(PFIX_BRANCH, s_off, def);
            (void)branch_placeholder(4, 0);   /* bge -> default */
            uint32_t fix_idx = s_fix_cnt;
            emit_addr(PFX_PLACEHOLDER, 0, R4); /* target filled in below */
            ppc_emit_rlwinm(R5, R3, 2, 0, 29);
            ppc_add(R4, R4, R5);
            ppc_lwz(R5, R4, 0);
            ppc_mtctr(R5);
            ppc_bctr();
            uint32_t table = s_off;
            s_fix[fix_idx].kind = PFIX_TEXT_ADDR;
            s_fix[fix_idx].target = table;
            for (uint32_t k = 0; k < cnt; k++) {
                add_fixup(PFIX_SWITCH_ENTRY, s_off, g_cf.switch_labels[entry_off + k]);
                emit32(0);
            }
            break;
        }
        case OP_BRZ:
        case OP_BRNZ:
            load_wire(core, R3, n->in0);
            ppc_cmpwi(R3, 0);
            emit_cr_branch(2u, n->op == OP_BRNZ, (uint32_t)n->imm);
            break;
        case OP_BR_CMP:
            load_wire(core, R3, n->in0);
            load_wire(core, R4, n->in1);
            {
                uint32_t bit; bool inv, uns;
                cc_bit((uint8_t)n->aux, &bit, &inv, &uns);
                emit_compare(R3, R4, uns);
                emit_cr_branch(bit, inv, (uint32_t)n->imm);
            }
            break;
        case OP_BR_CMP_IMM:
            load_wire(core, R3, n->in0);
            li32(R4, (uint32_t)(int32_t)(int16_t)n->next);
            {
                uint32_t bit; bool inv, uns;
                cc_bit((uint8_t)n->aux, &bit, &inv, &uns);
                emit_compare(R3, R4, uns);
                emit_cr_branch(bit, inv, (uint32_t)n->imm);
            }
            break;
        case OP_RET:
            if (n->in0 != 0xffffu) {
                if (n->flags & FLAG_FLOAT) {
                    fp_load_wire(core, F1, n->in0, node_f32(n));
                } else if (n->imm == 8) {
                    load_wire(core, R3, n->in0);
                    ppc_lwz(R4, R3, 0);   /* high word */
                    ppc_lwz(R3, R3, 4);   /* low word */
                } else {
                    load_wire(core, R3, n->in0);
                }
            } else {
                ppc_li(R3, 0);
            }
            emit_epilogue();
            break;
        case OP_WFI:
            emit32(0x7C00007Cu); /* wait */
            break;
        case OP_POWEROFF:
            ppc_b(0);
            break;
        default:
            cf_die(0, "PPC32: unsupported IR opcode %u", n->op);
        }
    }

    /* Resolve intra-core branches. */
    for (uint32_t fi = core_fix_start; fi < s_fix_cnt; fi++) {
        Ppc32Fixup f = s_fix[fi];
        if (f.kind == PFIX_BRANCH) {
            patch_bc(f.off, s_lbl[f.target]);
        } else if (f.kind == PFIX_JMP) {
            int32_t disp = (int32_t)s_lbl[f.target] - (int32_t)f.off;
            if (disp < -(1 << 25) || disp > (1 << 25) - 4)
                cf_die(0, "PPC32: jump displacement out of range (%d)", disp);
            uint32_t w = enc_i(disp, 0);
            w = __builtin_bswap32(w);
            memcpy(s_buf + f.off, &w, 4);
        } else if (f.kind == PFIX_LABEL_ADDR && !obj_mode()) {
            patch_addr(f.off, BM_PPC32_CODE_BASE + s_lbl[f.target]);
        }
    }
}

void cf_bitstream_emit_ppc32(void) {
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
        Ppc32Fixup f = s_fix[fi];
        if (f.kind == PFIX_BRANCH || f.kind == PFIX_JMP ||
            f.kind == PFIX_LABEL_ADDR) continue;
        if (obj_mode()) continue; /* the linker owns these relocations */
        switch (f.kind) {
        case PFIX_CORE_CALL: {
            int32_t disp = (int32_t)g_cf.cores[f.target].jit_offset - (int32_t)f.off;
            if (disp < -(1 << 25) || disp > (1 << 25) - 4)
                cf_die(0, "PPC32: core call displacement out of range (%d)", disp);
            uint32_t w = __builtin_bswap32(enc_i(disp, 1));
            memcpy(s_buf + f.off, &w, 4);
            break;
        }
        case PFIX_STR:
            patch_addr(f.off, BM_PPC32_CODE_BASE + str_base + f.target);
            break;
        case PFIX_GLOB:
            patch_addr(f.off, BM_PPC32_CODE_BASE + glob_base + f.target);
            break;
        case PFIX_CORE_ADDR:
            patch_addr(f.off, BM_PPC32_CODE_BASE + g_cf.cores[f.target].jit_offset);
            break;
        case PFIX_TEXT_ADDR:
            patch_addr(f.off, BM_PPC32_CODE_BASE + f.target);
            break;
        case PFIX_SWITCH_ENTRY: {
            uint32_t w = __builtin_bswap32(BM_PPC32_CODE_BASE + s_all_lbl[f.target]);
            memcpy(s_buf + f.off, &w, 4);
            break;
        }
        default:
            break;
        }
    }
}

/* ---- Relocation records for the ELF32 PPC object writer ------------------- */
uint32_t cf_ppc32_fixup_count(void) { return s_fix_cnt; }

void cf_ppc32_fixup_get(uint32_t index, uint32_t *off, uint32_t *kind, uint32_t *target) {
    if (index >= s_fix_cnt) return;
    *off = s_fix[index].off;
    *kind = s_fix[index].kind;
    *target = s_fix[index].target;
}

uint32_t cf_ppc32_label_offset(uint32_t label) {
    return label < MAX_LABELS ? s_all_lbl[label] : 0u;
}
