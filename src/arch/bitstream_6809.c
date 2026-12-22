/* ============================================================================
 * CFabric - Motorola 6809 bitstream emitter (ILP16, Vectrex cartridge)
 *
 * Data model: 16-bit int, 16-bit pointers, big-endian.  The program runs from
 * a Vectrex cartridge: ROM at $0000-$7FFF, 1 KiB of RAM at $C800-$CBFF, the VIA
 * at $D000 and the BIOS at $F000-$FFFF.
 *
 * Frame layout (U is the frame pointer):
 *    0(U)         saved caller U (pushed by the prologue)
 *    2(U)         return address (pushed by JSR)
 *    4 + 2*k(U)   incoming stack argument k (caller pushes right-to-left)
 *   -2*(slot+1)(U) spilled local / expression slot
 *   -frame_bytes(U) .. : OP_STACK_ADDR local memory (arrays and structs)
 *
 * Register use:
 *   D  (A:B)  accumulator, 16-bit value, return value
 *   X         pointer / scratch
 *   Y         scratch (memory-operand base)
 *   U         frame pointer
 *   S         hardware stack pointer (arguments and return addresses)
 *
 * Everything is spilled between IR operations, like the PDP-11 backend: each
 * IR node loads its operands from frame slots, operates in D, and stores the
 * result back.  There is no register allocator in this milestone.
 * ============================================================================ */
#include "cfabric_ir.h"
#include "m6809_enc.h"

#include <stdlib.h>
#include <string.h>

/* Cartridge layout.  The GCE header is 20 bytes and the startup stub is 24
 * bytes, so compiled code starts at 0x2C.  bm_6809.c builds the same layout. */
#define M6809_ENTRY_OFF 0x14u
#define M6809_CODE_ORG  0x30u
#define M6809_RAM_BASE  0xC880u
#define M6809_STACK_TOP 0xCBEAu

/* Shorten the common opcode pairs. */
#define OP_IDX(op) ((uint8_t)((op) + 0x20u))
#define OP_EXT(op) ((uint8_t)((op) + 0x30u))

typedef struct {
    uint32_t off;
    uint32_t target;
    uint8_t  kind;
} M6809Fixup;

enum {
    M6F_LABEL_ABS = 0, /* absolute 16-bit address of a local label */
    M6F_LABEL_REL = 1, /* 16-bit PC-relative displacement to a local label */
    M6F_CORE_CALL = 2, /* absolute 16-bit address of a compiled core */
    M6F_CORE_ADDR = 3, /* same, materialized as a value */
    M6F_STR       = 4, /* absolute address in the string pool */
    M6F_GLOB      = 5, /* absolute address in the global arena */
    M6F_HELPER    = 6  /* absolute address of an emitted runtime helper */
};

enum { H_UDIV = 0, H_SDIV = 1, H_COUNT = 2 };

static M6809Buf  s_b;
static uint32_t  s_code_base = M6809_CODE_ORG;
static uint32_t  s_lbl[MAX_LABELS];
static M6809Fixup s_fix[MAX_FIXUPS];
static uint32_t  s_fix_cnt;
static uint32_t  s_args[MAX_CALL_ARGS];
static uint32_t  s_argc;
static uint32_t  s_frame_bytes;
static bool      s_need_udiv;
static bool      s_need_sdiv;
static uint32_t  s_helper_off[H_COUNT];

static void add_fixup(uint8_t kind, uint32_t off, uint32_t target) {
    if (s_fix_cnt >= MAX_FIXUPS) cf_die(0, "6809: too many fixups");
    s_fix[s_fix_cnt++] = (M6809Fixup){off, target, kind};
}

static int16_t slot_disp(uint16_t slot) {
    int32_t d = -2 * ((int32_t)slot + 1);
    if (d < -32768 || d > 32767) cf_die(0, "6809: frame slot offset out of range");
    return (int16_t)d;
}

static uint16_t expr_slot(const IPCore *core, uint16_t node_id) {
    return (uint16_t)(core->num_extra_flops + g_cf.nodes[node_id].next);
}

/* --- Small branch-patching helpers ---------------------------------------- */
/* Emit a short branch with a placeholder operand and return its offset. */
static uint32_t sbr(uint8_t op) {
    m6809_emit8(&s_b, op);
    uint32_t at = s_b.off;
    m6809_emit8(&s_b, 0);
    return at;
}
static void sbr_patch(uint32_t at, uint32_t target) {
    int32_t rel = (int32_t)target - (int32_t)(at + 1u);
    if (rel < -128 || rel > 127)
        cf_die(0, "6809: short branch out of range (%d)", (int)rel);
    s_b.buf[at] = (uint8_t)(rel & 0xFF);
}

/* --- Condition codes ------------------------------------------------------ */
static uint8_t cc_branch(uint8_t cc) {
    switch (cc) {
        case CC_EQ: return M6809_BEQ;
        case CC_NE: return M6809_BNE;
        case CC_LT: return M6809_BLT;
        case CC_LE: return M6809_BLE;
        case CC_GT: return M6809_BGT;
        case CC_GE: return M6809_BGE;
        case CC_LO: return M6809_BCS;  /* BLO */
        case CC_LS: return M6809_BLS;
        case CC_HI: return M6809_BHI;
        case CC_HS: return M6809_BCC;  /* BHS */
        default:    return M6809_BEQ;
    }
}

static uint8_t invert_branch(uint8_t op) {
    switch (op) {
        case M6809_BEQ: return M6809_BNE;
        case M6809_BNE: return M6809_BEQ;
        case M6809_BLT: return M6809_BGE;
        case M6809_BGE: return M6809_BLT;
        case M6809_BLE: return M6809_BGT;
        case M6809_BGT: return M6809_BLE;
        case M6809_BCS: return M6809_BCC;
        case M6809_BCC: return M6809_BCS;
        case M6809_BLS: return M6809_BHI;
        case M6809_BHI: return M6809_BLS;
        default:        return M6809_BEQ;
    }
}

/* D = 1 when the flags satisfy cc, else 0. */
static void materialize_cc(uint8_t cc) {
    uint32_t b = sbr(invert_branch(cc_branch(cc)));
    m6809_op_imm16(&s_b, M6809_LDD, 1);
    uint32_t j = sbr(M6809_BRA);
    sbr_patch(b, s_b.off);
    m6809_op_imm16(&s_b, M6809_LDD, 0);
    sbr_patch(j, s_b.off);
}

/* Far conditional branch to a local label: the inverted short branch skips a
 * long branch, whose 16-bit displacement is patched after the core is laid
 * out (relative, so the code base cancels out). */
static void emit_jcc_label(uint8_t cc, uint32_t label) {
    m6809_branch(&s_b, invert_branch(cc_branch(cc)), 3);
    uint32_t off = m6809_lbra(&s_b);
    add_fixup(M6F_LABEL_REL, off, label);
}

/* --- Slot access ---------------------------------------------------------- */
static void ldD(uint16_t slot) {
    m6809_op_idx(&s_b, OP_IDX(M6809_LDD), M6809_U, slot_disp(slot));
}
static void stD(uint16_t slot) {
    m6809_op_idx(&s_b, OP_IDX(M6809_STD), M6809_U, slot_disp(slot));
}
static void ldX(uint16_t slot) {
    m6809_op_idx(&s_b, OP_IDX(M6809_LDX), M6809_U, slot_disp(slot));
}
static void ldY(uint16_t slot) {
    m6809_op2_idx(&s_b, M68092_LDY, M6809_U, slot_disp(slot));
}
static void ldaLow(uint16_t slot) {
    m6809_op_idx(&s_b, OP_IDX(M6809_LDA), M6809_U, (int16_t)(slot_disp(slot) + 1));
}
static void ldbLow(uint16_t slot) {
    m6809_op_idx(&s_b, OP_IDX(M6809_LDB), M6809_U, (int16_t)(slot_disp(slot) + 1));
}

/* D <<= 1 / >>= 1 (logical) / >>= 1 (arithmetic). */
static void shl1(void) { m6809_emit8(&s_b, 0x58); m6809_emit8(&s_b, 0x49); } /* ASLB; ROLA */
static void lsr1(void) { m6809_emit8(&s_b, 0x44); m6809_emit8(&s_b, 0x56); } /* LSRA; RORB */
static void asr1(void) { m6809_emit8(&s_b, 0x47); m6809_emit8(&s_b, 0x56); } /* ASRA; RORB */

/* --- Prologue / epilogue -------------------------------------------------- */
static void emit_epilogue(void) {
    m6809_tfr(&s_b, M6809_R_U, M6809_R_S);   /* S = U */
    m6809_puls(&s_b, M6809_PSH_U);           /* restore U; S -> return address */
    m6809_emit8(&s_b, M6809_RTS);
}

/* --- Vectrex BIOS extern calls -------------------------------------------- */
typedef struct { const char *name; uint16_t addr; } VecBios;
static const VecBios s_bios[] = {
    {"Wait_Recal",  0xF192u}, {"DP_to_D0",   0xF1AAu}, {"DP_to_C8",   0xF1AFu},
    {"Read_Btns",   0xF1BAu}, {"Intensity_a",0xF2ABu}, {"Moveto_d",   0xF312u},
    {"Draw_Line_d", 0xF3DFu}, {"Dot_List",   0xF2D5u}, {"Reset0Ref",  0xF354u},
    {"Reset0Int",   0xF36Bu}, {"Cold_Start", 0xF000u}, {"Sound_Byte", 0xF256u},
    {"Clear_Sound", 0xF272u}, {"Do_Sound",   0xF289u}, {"Sound_Byte_x",0xF259u},
};

static uint16_t bios_lookup(const char *name) {
    for (size_t i = 0; i < sizeof(s_bios) / sizeof(s_bios[0]); i++)
        if (strcmp(s_bios[i].name, name) == 0) return s_bios[i].addr;
    return 0;
}

/* Set the direct page to $D0 (VIA) so the BIOS routines find their zero page. */
static void set_dp_d0(void) {
    m6809_op_imm8(&s_b, M6809_LDA, 0xD0u);
    m6809_tfr(&s_b, M6809_R_A, M6809_R_DP);
}

static void emit_extern(const Node *n, uint16_t dst) {
    uint32_t argc = s_argc;
    const char *fn = g_cf.externs[n->imm].name;
    s_argc = 0;

    if (strcmp(fn, "exit") == 0 || strcmp(fn, "_exit") == 0 ||
        strcmp(fn, "_Exit") == 0 || strcmp(fn, "abort") == 0) {
        if (argc >= 1u) ldbLow((uint16_t)s_args[0]);
        m6809_emit8(&s_b, M6809_SWI);
        return;
    }

    uint16_t addr = bios_lookup(fn);
    if (addr == 0) {
        /* Unknown external: return zero rather than jumping into nothing. */
        m6809_emit8(&s_b, 0x4Fu);  /* CLRA */
        m6809_emit8(&s_b, 0x5Fu);  /* CLRB */
        stD(dst);
        return;
    }

    set_dp_d0();
    if (argc >= 1u) ldaLow((uint16_t)s_args[0]);
    if (argc >= 2u) ldbLow((uint16_t)s_args[1]);
    if (argc >= 3u) ldX((uint16_t)s_args[2]);
    if (argc >= 4u) ldY((uint16_t)s_args[3]);
    /* The BIOS is free to use U as an index register, but U is our frame
     * pointer, so preserve it across the call. */
    m6809_pshs(&s_b, M6809_PSH_U);
    m6809_op_ext(&s_b, 0xBDu, addr);
    m6809_puls(&s_b, M6809_PSH_U);
    stD(dst);
}

/* --- Effective address for OP_MEM_LD/ST ----------------------------------- */
static void emit_mem_addr(const IPCore *core, const Node *n) {
    /* Y = base pointer. */
    ldY(expr_slot(core, n->in0));
    if (n->in1 != WIRE_NONE) {
        ldD(expr_slot(core, n->in1));
        uint8_t sc = (uint8_t)((n->aux >> 4) & 3u);
        for (uint8_t i = 0; i < sc; i++) shl1();
        /* X = Y + D */
        m6809_emit8(&s_b, M6809_LEAX);
        m6809_emit_idx_mode(&s_b, M6809_Y, 0xB);
    } else {
        m6809_tfr(&s_b, M6809_R_Y, M6809_R_X);
    }
    if (n->imm != 0) {
        if (n->imm < -32768 || n->imm > 32767)
            cf_die(0, "6809: memory displacement out of range");
        m6809_emit8(&s_b, M6809_LEAX);
        m6809_emit_idx(&s_b, M6809_X, (int16_t)n->imm);
    }
}

/* Load the value at (X) into D according to the access kind. */
static void load_through_x(uint8_t mk) {
    if (mk == MEM_I8) {
        m6809_op_idx(&s_b, OP_IDX(M6809_LDB), M6809_X, 0);
        m6809_emit8(&s_b, M6809_SEX);
    } else if (mk == MEM_U8) {
        m6809_emit8(&s_b, 0x4Fu);  /* CLRA */
        m6809_op_idx(&s_b, OP_IDX(M6809_LDB), M6809_X, 0);
    } else {
        m6809_op_idx(&s_b, OP_IDX(M6809_LDD), M6809_X, 0);
    }
}

static void store_through_x(uint8_t mk) {
    if (mk == MEM_I8 || mk == MEM_U8)
        m6809_op_idx(&s_b, OP_IDX(M6809_STB), M6809_X, 0);
    else
        m6809_op_idx(&s_b, OP_IDX(M6809_STD), M6809_X, 0);
}

/* --- 16-bit multiply ------------------------------------------------------ */
/* D = a, X = b on entry; D = low 16 bits of a*b on exit.  MUL only multiplies
 * A by B, so the 16x16 product is assembled from the four byte products. */
static void emit_mul16(void) {
    m6809_pshs(&s_b, M6809_PSH_X);  /* b */
    m6809_pshs(&s_b, M6809_PSH_D);  /* a: a_hi@0 a_lo@1 b_hi@2 b_lo@3 */
    m6809_op_idx(&s_b, OP_IDX(M6809_LDA), M6809_S, 1);  /* a_lo */
    m6809_op_idx(&s_b, OP_IDX(M6809_LDB), M6809_S, 3);  /* b_lo */
    m6809_emit8(&s_b, M6809_MUL);
    m6809_pshs(&s_b, M6809_PSH_D);  /* t1: t1_hi@0 t1_lo@1 a_hi@2 a_lo@3 b_hi@4 b_lo@5 */
    m6809_op_idx(&s_b, OP_IDX(M6809_LDA), M6809_S, 2);  /* a_hi */
    m6809_op_idx(&s_b, OP_IDX(M6809_LDB), M6809_S, 5);  /* b_lo */
    m6809_emit8(&s_b, M6809_MUL);
    m6809_op_idx(&s_b, OP_IDX(M6809_ADDB), M6809_S, 0);
    m6809_op_idx(&s_b, OP_IDX(M6809_STB), M6809_S, 0);
    m6809_op_idx(&s_b, OP_IDX(M6809_LDA), M6809_S, 3);  /* a_lo */
    m6809_op_idx(&s_b, OP_IDX(M6809_LDB), M6809_S, 4);  /* b_hi */
    m6809_emit8(&s_b, M6809_MUL);
    m6809_op_idx(&s_b, OP_IDX(M6809_ADDB), M6809_S, 0);
    m6809_tfr(&s_b, M6809_R_B, M6809_R_A);              /* high byte */
    m6809_op_idx(&s_b, OP_IDX(M6809_LDB), M6809_S, 1);  /* low byte */
    m6809_emit8(&s_b, M6809_LEAS);
    m6809_emit_idx(&s_b, M6809_S, 6);
}

/* --- Runtime division helpers --------------------------------------------- */
/* Calling convention: the caller pushes the divisor and then the dividend,
 * so on entry 2,S is the dividend and 4,S the divisor.  _udivmod returns the
 * quotient in D and the remainder in X; _sdivmod has the same interface with
 * signed (truncating) semantics. */
static void emit_udiv_helper(void) {
    s_helper_off[H_UDIV] = s_b.off;
    /* Entry: ret@0, dividend@2, divisor@4.  R (remainder) is kept in D and
     * Q (quotient) is built in place over the dividend on the stack. */
    m6809_op2_idx(&s_b, M68092_LDY, M6809_S, 4);        /* Y = divisor */
    m6809_op_imm16(&s_b, M6809_LDD, 0);                 /* R = 0 */
    m6809_pshs(&s_b, M6809_PSH_Y);                      /* divisor at ,S */
    m6809_op2_imm16(&s_b, M68092_LDY, 16);
    uint32_t loop = s_b.off;
    m6809_unary_idx(&s_b, M6809_U_ASL, M6809_S, 5);     /* Q <<= 1 */
    m6809_unary_idx(&s_b, M6809_U_ROL, M6809_S, 4);
    m6809_emit8(&s_b, 0x59);                            /* ROLB */
    m6809_emit8(&s_b, 0x49);                            /* ROLA: R = (R<<1)|C */
    m6809_op2_idx(&s_b, M68092_CMPD, M6809_S, 0);
    uint32_t skip = sbr(M6809_BCS);
    m6809_op_idx(&s_b, OP_IDX(M6809_SUBD), M6809_S, 0);
    m6809_unary_idx(&s_b, M6809_U_INC, M6809_S, 5);     /* Q |= 1 */
    sbr_patch(skip, s_b.off);
    m6809_emit8(&s_b, M6809_LEAY);
    m6809_emit_idx(&s_b, M6809_Y, -1);
    m6809_op2_imm16(&s_b, M68092_CMPY, 0);
    uint32_t back = sbr(M6809_BNE);
    sbr_patch(back, loop);
    m6809_tfr(&s_b, M6809_R_D, M6809_R_X);              /* remainder -> X */
    m6809_op_idx(&s_b, OP_IDX(M6809_LDD), M6809_S, 4);  /* quotient -> D */
    m6809_emit8(&s_b, M6809_LEAS);
    m6809_emit_idx(&s_b, M6809_S, 2);                   /* drop saved divisor */
    m6809_emit8(&s_b, M6809_RTS);
}

static void emit_sdiv_helper(void) {
    s_helper_off[H_SDIV] = s_b.off;
    /* Save a and b, then push their absolute values. */
    m6809_op_idx(&s_b, OP_IDX(M6809_LDD), M6809_S, 2);
    m6809_pshs(&s_b, M6809_PSH_D);                      /* a */
    m6809_op_idx(&s_b, OP_IDX(M6809_LDD), M6809_S, 6);  /* b (shifted by the push) */
    m6809_pshs(&s_b, M6809_PSH_D);                      /* b, a */
    m6809_op_idx(&s_b, OP_IDX(M6809_LDD), M6809_S, 2);  /* a */
    uint32_t ap = sbr(M6809_BPL);
    m6809_emit8(&s_b, 0x43); m6809_emit8(&s_b, 0x53);   /* COMA; COMB */
    m6809_op_imm16(&s_b, M6809_ADDD, 1);
    sbr_patch(ap, s_b.off);
    m6809_pshs(&s_b, M6809_PSH_D);                      /* |a|, b, a */
    m6809_op_idx(&s_b, OP_IDX(M6809_LDD), M6809_S, 2);  /* b */
    uint32_t bp = sbr(M6809_BPL);
    m6809_emit8(&s_b, 0x43); m6809_emit8(&s_b, 0x53);
    m6809_op_imm16(&s_b, M6809_ADDD, 1);
    sbr_patch(bp, s_b.off);
    m6809_pshs(&s_b, M6809_PSH_D);                      /* |b|, |a|, b, a */
    /* Call _udivmod(|a|, |b|): push |b| then |a| (the callee sees the
     * dividend at 2,S and the divisor at 4,S once JSR has pushed its
     * return address). */
    m6809_op_idx(&s_b, OP_IDX(M6809_LDD), M6809_S, 0);  /* |b| */
    m6809_pshs(&s_b, M6809_PSH_D);
    m6809_op_idx(&s_b, OP_IDX(M6809_LDD), M6809_S, 4);  /* |a| */
    m6809_pshs(&s_b, M6809_PSH_D);
    m6809_op_ext(&s_b, 0xBD, (uint16_t)(s_code_base + s_helper_off[H_UDIV]));
    m6809_emit8(&s_b, M6809_LEAS);
    m6809_emit_idx(&s_b, M6809_S, 4);                   /* drop call args */
    /* Quotient sign = sign(a) ^ sign(b); remainder sign = sign(a). */
    m6809_op_idx(&s_b, OP_IDX(M6809_LDA), M6809_S, 4);  /* b high */
    m6809_op_idx(&s_b, OP_IDX(M6809_EORA), M6809_S, 6); /* a high */
    uint32_t qp = sbr(M6809_BPL);
    m6809_emit8(&s_b, 0x43); m6809_emit8(&s_b, 0x53);
    m6809_op_imm16(&s_b, M6809_ADDD, 1);
    sbr_patch(qp, s_b.off);
    m6809_op_idx(&s_b, OP_IDX(M6809_LDA), M6809_S, 6);  /* a high */
    uint32_t rp = sbr(M6809_BPL);
    m6809_pshs(&s_b, M6809_PSH_D);
    m6809_tfr(&s_b, M6809_R_X, M6809_R_D);
    m6809_emit8(&s_b, 0x43); m6809_emit8(&s_b, 0x53);
    m6809_op_imm16(&s_b, M6809_ADDD, 1);
    m6809_tfr(&s_b, M6809_R_D, M6809_R_X);
    m6809_puls(&s_b, M6809_PSH_D);
    sbr_patch(rp, s_b.off);
    m6809_emit8(&s_b, M6809_LEAS);
    m6809_emit_idx(&s_b, M6809_S, 8);
    m6809_emit8(&s_b, M6809_RTS);
}

/* --- Core emission -------------------------------------------------------- */
static void emit_core(IPCore *core) {
    core->jit_offset = s_b.off;
    s_argc = 0;
    uint32_t core_fix_start = s_fix_cnt;
    memset(s_lbl, 0, sizeof(s_lbl));

    uint16_t max_slots = core->num_extra_flops;
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op != OP_NOP && n->op != OP_LABEL && n->op != OP_JMP &&
            n->op != OP_BRZ && n->op != OP_BRNZ && n->op != OP_BR_CMP &&
            n->op != OP_BR_CMP_IMM && n->op != OP_RET && n->op != OP_MEM_ST &&
            n->op != OP_FFLOP_WR && n->op != OP_ARG) {
            uint16_t s = (uint16_t)(core->num_extra_flops + n->next + 1u);
            if (s > max_slots) max_slots = s;
        }
    }
    uint32_t local_mem = (core->local_mem_bytes + 1u) & ~1u;
    s_frame_bytes = (uint32_t)max_slots * 2u + local_mem;
    if (s_frame_bytes > 32000u)
        cf_die(0, "6809: stack frame is too large (%u bytes)", s_frame_bytes);

    /* Prologue. */
    m6809_pshs(&s_b, M6809_PSH_U);
    m6809_tfr(&s_b, M6809_R_S, M6809_R_U);
    if (s_frame_bytes) {
        m6809_emit8(&s_b, M6809_LEAS);
        m6809_emit_idx(&s_b, M6809_S, (int16_t)-(int32_t)s_frame_bytes);
    }
    for (uint16_t p = 0; p < core->num_params; p++) {
        m6809_op_idx(&s_b, OP_IDX(M6809_LDD), M6809_U, (int16_t)(4 + 2 * (int32_t)p));
        stD(core->slots[p].spill_idx);
    }

    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        uint16_t dst = (uint16_t)(core->num_extra_flops + n->next);

        switch (n->op) {
        case OP_NOP:
            break;
        case OP_LABEL:
            if ((uint32_t)n->imm < MAX_LABELS) s_lbl[n->imm] = s_b.off;
            break;
        case OP_CONST:
            if (g_cf.consts[n->imm] == 0) {
                m6809_emit8(&s_b, 0x4Fu);  /* CLRA */
                m6809_emit8(&s_b, 0x5Fu);  /* CLRB */
                stD(dst);
            } else {
                m6809_op_imm16(&s_b, M6809_LDD, (uint16_t)g_cf.consts[n->imm]);
                stD(dst);
            }
            break;
        case OP_FFLOP_RD:
            ldD(core->slots[n->imm].spill_idx);
            stD(dst);
            break;
        case OP_FFLOP_WR:
            ldD(expr_slot(core, n->in0));
            stD(core->slots[n->imm].spill_idx);
            break;
        case OP_COPY:
        case OP_SXTW:
        case OP_UXTW:
        case OP_SXTH:
        case OP_UXTH:
            ldD(expr_slot(core, n->in0));
            stD(dst);
            break;
        case OP_SXTB:
            ldbLow(expr_slot(core, n->in0));
            m6809_emit8(&s_b, M6809_SEX);
            stD(dst);
            break;
        case OP_UXTB:
            m6809_emit8(&s_b, 0x4Fu);  /* CLRA */
            ldbLow(expr_slot(core, n->in0));
            stD(dst);
            break;
        case OP_ADD:
            ldD(expr_slot(core, n->in0));
            m6809_op_idx(&s_b, OP_IDX(M6809_ADDD), M6809_U, slot_disp(expr_slot(core, n->in1)));
            stD(dst);
            break;
        case OP_ADD_IMM:
            ldD(expr_slot(core, n->in0));
            if (n->imm == 0) {
                /* nothing */
            } else {
                m6809_op_imm16(&s_b, M6809_ADDD, (uint16_t)n->imm);
            }
            stD(dst);
            break;
        case OP_SUB:
            ldD(expr_slot(core, n->in0));
            m6809_op_idx(&s_b, OP_IDX(M6809_SUBD), M6809_U, slot_disp(expr_slot(core, n->in1)));
            stD(dst);
            break;
        case OP_SUB_IMM:
            ldD(expr_slot(core, n->in0));
            if (n->imm != 0) {
                m6809_op_imm16(&s_b, M6809_SUBD, (uint16_t)n->imm);
            }
            stD(dst);
            break;
        case OP_NEG:
            m6809_op_imm16(&s_b, M6809_LDD, 0);
            m6809_op_idx(&s_b, OP_IDX(M6809_SUBD), M6809_U, slot_disp(expr_slot(core, n->in0)));
            stD(dst);
            break;
        case OP_ABS: {
            ldD(expr_slot(core, n->in0));
            uint32_t skip = sbr(M6809_BPL);
            m6809_op_imm16(&s_b, M6809_LDD, 0);
            m6809_op_idx(&s_b, OP_IDX(M6809_SUBD), M6809_U, slot_disp(expr_slot(core, n->in0)));
            sbr_patch(skip, s_b.off);
            stD(dst);
            break;
        }
        case OP_BITNOT:
            ldD(expr_slot(core, n->in0));
            m6809_emit8(&s_b, 0x43);  /* COMA */
            m6809_emit8(&s_b, 0x53);  /* COMB */
            stD(dst);
            break;
        case OP_LNOT: {
            ldD(expr_slot(core, n->in0));
            uint32_t b = sbr(M6809_BNE);
            m6809_op_imm16(&s_b, M6809_LDD, 1);
            uint32_t j = sbr(M6809_BRA);
            sbr_patch(b, s_b.off);
            m6809_op_imm16(&s_b, M6809_LDD, 0);
            sbr_patch(j, s_b.off);
            stD(dst);
            break;
        }
        case OP_MUL:
            ldD(expr_slot(core, n->in0));
            ldX(expr_slot(core, n->in1));
            emit_mul16();
            stD(dst);
            break;
        case OP_UDIV:
        case OP_UMOD:
        case OP_SDIV:
        case OP_SMOD: {
            bool sgn = (n->op == OP_SDIV || n->op == OP_SMOD);
            if (sgn) s_need_sdiv = true; else s_need_udiv = true;
            ldD(expr_slot(core, n->in1));
            m6809_pshs(&s_b, M6809_PSH_D);                  /* divisor */
            ldD(expr_slot(core, n->in0));
            m6809_pshs(&s_b, M6809_PSH_D);                  /* dividend */
            m6809_emit8(&s_b, 0xBD);                        /* JSR extended */
            uint32_t at = s_b.off;
            m6809_emit16(&s_b, 0);
            add_fixup(M6F_HELPER, at, sgn ? H_SDIV : H_UDIV);
            m6809_emit8(&s_b, M6809_LEAS);
            m6809_emit_idx(&s_b, M6809_S, 4);
            if (n->op == OP_UMOD || n->op == OP_SMOD)
                m6809_tfr(&s_b, M6809_R_X, M6809_R_D);
            stD(dst);
            break;
        }
        case OP_AND:
            ldD(expr_slot(core, n->in0));
            ldX(expr_slot(core, n->in1));
            m6809_pshs(&s_b, M6809_PSH_X);
            m6809_op_idx(&s_b, OP_IDX(M6809_ANDA), M6809_S, 0);
            m6809_op_idx(&s_b, OP_IDX(M6809_ANDB), M6809_S, 1);
            m6809_emit8(&s_b, M6809_LEAS);
            m6809_emit_idx(&s_b, M6809_S, 2);
            stD(dst);
            break;
        case OP_AND_IMM:
            ldD(expr_slot(core, n->in0));
            m6809_op_imm8(&s_b, M6809_ANDA, (uint8_t)((uint16_t)g_cf.consts[n->imm] >> 8));
            m6809_op_imm8(&s_b, M6809_ANDB, (uint8_t)((uint16_t)g_cf.consts[n->imm] & 0xFFu));
            stD(dst);
            break;
        case OP_OR:
            ldD(expr_slot(core, n->in0));
            ldX(expr_slot(core, n->in1));
            m6809_pshs(&s_b, M6809_PSH_X);
            m6809_op_idx(&s_b, OP_IDX(M6809_ORA), M6809_S, 0);
            m6809_op_idx(&s_b, OP_IDX(M6809_ORB), M6809_S, 1);
            m6809_emit8(&s_b, M6809_LEAS);
            m6809_emit_idx(&s_b, M6809_S, 2);
            stD(dst);
            break;
        case OP_XOR:
            ldD(expr_slot(core, n->in0));
            ldX(expr_slot(core, n->in1));
            m6809_pshs(&s_b, M6809_PSH_X);
            m6809_op_idx(&s_b, OP_IDX(M6809_EORA), M6809_S, 0);
            m6809_op_idx(&s_b, OP_IDX(M6809_EORB), M6809_S, 1);
            m6809_emit8(&s_b, M6809_LEAS);
            m6809_emit_idx(&s_b, M6809_S, 2);
            stD(dst);
            break;
        case OP_SHL_IMM:
        case OP_LSR_IMM:
        case OP_ASR_IMM: {
            ldD(expr_slot(core, n->in0));
            uint8_t cnt = (uint8_t)(n->aux & 0x1Fu);
            for (uint8_t k = 0; k < cnt; k++) {
                if (n->op == OP_SHL_IMM) shl1();
                else if (n->op == OP_LSR_IMM) lsr1();
                else asr1();
            }
            stD(dst);
            break;
        }
        case OP_SHL:
        case OP_LSR:
        case OP_ASR: {
            ldD(expr_slot(core, n->in0));
            ldX(expr_slot(core, n->in1));
            m6809_op_imm16(&s_b, M6809_CMPX, 0);
            uint32_t done = sbr(M6809_BEQ);
            uint32_t loop = s_b.off;
            if (n->op == OP_SHL) shl1();
            else if (n->op == OP_LSR) lsr1();
            else asr1();
            m6809_emit8(&s_b, M6809_LEAX);
            m6809_emit_idx(&s_b, M6809_X, -1);
            m6809_op_imm16(&s_b, M6809_CMPX, 0);
            uint32_t back = sbr(M6809_BNE);
            sbr_patch(back, loop);
            sbr_patch(done, s_b.off);
            stD(dst);
            break;
        }
        case OP_DSP_ADD_SHL:
        case OP_DSP_ADD_ASR: {
            ldD(expr_slot(core, n->in1));
            uint8_t cnt = (uint8_t)(n->aux & 0x1Fu);
            for (uint8_t k = 0; k < cnt; k++) {
                if (n->op == OP_DSP_ADD_SHL) shl1(); else asr1();
            }
            m6809_op_idx(&s_b, OP_IDX(M6809_ADDD), M6809_U, slot_disp(expr_slot(core, n->in0)));
            stD(dst);
            break;
        }
        case OP_DSP_MADD:
            ldD(expr_slot(core, n->in0));
            ldX(expr_slot(core, n->in1));
            emit_mul16();
            m6809_op_idx(&s_b, OP_IDX(M6809_ADDD), M6809_U, slot_disp(expr_slot(core, n->in2)));
            stD(dst);
            break;
        case OP_DSP_MSUB:
            ldD(expr_slot(core, n->in0));
            ldX(expr_slot(core, n->in1));
            emit_mul16();
            m6809_pshs(&s_b, M6809_PSH_D);
            ldD(expr_slot(core, n->in2));
            m6809_op_idx(&s_b, OP_IDX(M6809_SUBD), M6809_S, 0);
            m6809_emit8(&s_b, M6809_LEAS);
            m6809_emit_idx(&s_b, M6809_S, 2);
            stD(dst);
            break;
        case OP_CMP:
            ldD(expr_slot(core, n->in0));
            m6809_op2_idx(&s_b, M68092_CMPD, M6809_U, slot_disp(expr_slot(core, n->in1)));
            materialize_cc(n->aux);
            stD(dst);
            break;
        case OP_CMP_IMM:
            ldD(expr_slot(core, n->in0));
            m6809_op2_imm16(&s_b, M68092_CMPD, (uint16_t)n->imm);
            materialize_cc(n->aux);
            stD(dst);
            break;
        case OP_MUX: {
            ldD(expr_slot(core, n->in2));
            uint32_t b = sbr(M6809_BEQ);
            ldD(expr_slot(core, n->in0));
            uint32_t j = sbr(M6809_BRA);
            sbr_patch(b, s_b.off);
            ldD(expr_slot(core, n->in1));
            sbr_patch(j, s_b.off);
            stD(dst);
            break;
        }
        case OP_MUX_CMP_IMM: {
            ldD(expr_slot(core, n->in2));
            m6809_op2_imm16(&s_b, M68092_CMPD, (uint16_t)n->imm);
            uint32_t b = sbr(invert_branch(cc_branch(n->aux)));
            ldD(expr_slot(core, n->in1));
            uint32_t j = sbr(M6809_BRA);
            sbr_patch(b, s_b.off);
            ldD(expr_slot(core, n->in0));
            sbr_patch(j, s_b.off);
            stD(dst);
            break;
        }
        case OP_MUX_TST1: {
            ldD(expr_slot(core, n->in2));
            m6809_op_imm8(&s_b, M6809_BITA, 1u);
            uint32_t b = sbr(M6809_BEQ);
            ldD(expr_slot(core, n->in1));
            m6809_op_imm16(&s_b, M6809_ADDD, (uint16_t)n->aux);
            uint32_t j = sbr(M6809_BRA);
            sbr_patch(b, s_b.off);
            ldD(expr_slot(core, n->in0));
            sbr_patch(j, s_b.off);
            stD(dst);
            break;
        }
        case OP_STACK_ADDR:
            m6809_tfr(&s_b, M6809_R_U, M6809_R_D);
            if ((uint32_t)n->imm != s_frame_bytes)
                m6809_op_imm16(&s_b, M6809_SUBD, (uint16_t)(s_frame_bytes - (uint32_t)n->imm));
            stD(dst);
            break;
        case OP_STR_ADDR:
            m6809_op_imm16(&s_b, M6809_LDD, 0);
            add_fixup(M6F_STR, s_b.off - 2u, (uint32_t)n->imm);
            stD(dst);
            break;
        case OP_GLOB_ADDR:
            m6809_op_imm16(&s_b, M6809_LDD, 0);
            add_fixup(M6F_GLOB, s_b.off - 2u, (uint32_t)n->imm);
            stD(dst);
            break;
        case OP_CORE_ADDR:
            if (n->aux == 1u)
                cf_die(0, "6809: external function addresses are not supported");
            m6809_op_imm16(&s_b, M6809_LDD, 0);
            add_fixup(M6F_CORE_ADDR, s_b.off - 2u, (uint32_t)n->imm);
            stD(dst);
            break;
        case OP_MEM_LD: {
            uint8_t mk = (uint8_t)(n->aux & 0x0Fu);
            if (n->in1 == WIRE_NONE && n->imm == 0) {
                ldX(expr_slot(core, n->in0));
            } else {
                emit_mem_addr(core, n);
            }
            load_through_x(mk);
            stD(dst);
            break;
        }
        case OP_MEM_ST: {
            uint8_t mk = (uint8_t)(n->aux & 0x0Fu);
            if (n->in1 == WIRE_NONE && n->imm == 0) {
                ldX(expr_slot(core, n->in0));
                ldD(expr_slot(core, n->in2));
            } else {
                emit_mem_addr(core, n);
                ldD(expr_slot(core, n->in2));
            }
            store_through_x(mk);
            break;
        }
        case OP_ARG:
            if (s_argc < MAX_CALL_ARGS)
                s_args[s_argc++] = expr_slot(core, n->in0);
            break;
        case OP_CORE_CALL:
        case OP_CORE_TAIL: {
            uint32_t argc = s_argc;
            for (int32_t k = (int32_t)argc - 1; k >= 0; k--) {
                ldD((uint16_t)s_args[k]);
                m6809_pshs(&s_b, M6809_PSH_D);
            }
            s_argc = 0;
            m6809_emit8(&s_b, 0xBD);  /* JSR extended */
            uint32_t at = s_b.off;
            m6809_emit16(&s_b, 0);
            add_fixup(M6F_CORE_CALL, at, (uint32_t)n->imm);
            if (argc > 0u) {
                m6809_emit8(&s_b, M6809_LEAS);
                m6809_emit_idx(&s_b, M6809_S, (int16_t)(argc * 2u));
            }
            if (n->op == OP_CORE_TAIL) emit_epilogue();
            else stD(dst);
            break;
        }
        case OP_CALL_IND: {
            uint32_t argc = s_argc;
            for (int32_t k = (int32_t)argc - 1; k >= 0; k--) {
                ldD((uint16_t)s_args[k]);
                m6809_pshs(&s_b, M6809_PSH_D);
            }
            s_argc = 0;
            ldD(expr_slot(core, n->in0));
            m6809_tfr(&s_b, M6809_R_D, M6809_R_X);
            m6809_op_idx(&s_b, 0xADu, M6809_X, 0);  /* JSR ,X */
            if (argc > 0u) {
                m6809_emit8(&s_b, M6809_LEAS);
                m6809_emit_idx(&s_b, M6809_S, (int16_t)(argc * 2u));
            }
            stD(dst);
            break;
        }
        case OP_EXTERN_CALL:
            emit_extern(n, dst);
            break;
        case OP_JMP: {
            uint32_t off = m6809_lbra(&s_b);
            add_fixup(M6F_LABEL_REL, off, (uint32_t)n->imm);
            break;
        }
        case OP_BRZ:
        case OP_BRNZ:
            ldD(expr_slot(core, n->in0));
            emit_jcc_label(n->op == OP_BRZ ? CC_EQ : CC_NE, (uint32_t)n->imm);
            break;
        case OP_BR_CMP:
            ldD(expr_slot(core, n->in0));
            m6809_op2_idx(&s_b, M68092_CMPD, M6809_U, slot_disp(expr_slot(core, n->in1)));
            emit_jcc_label(n->aux, (uint32_t)n->imm);
            break;
        case OP_BR_CMP_IMM:
            ldD(expr_slot(core, n->in0));
            m6809_op2_imm16(&s_b, M68092_CMPD, (uint16_t)n->next);
            emit_jcc_label(n->aux, (uint32_t)n->imm);
            break;
        case OP_RET:
            if (n->in0 != WIRE_NONE) ldD(expr_slot(core, n->in0));
            else { m6809_emit8(&s_b, 0x4Fu); m6809_emit8(&s_b, 0x5Fu); } /* CLRA/CLRB */
            emit_epilogue();
            break;
        default:
            cf_die(0, "6809: unsupported IR op %u (%s)", (unsigned)n->op,
                   cf_op_name(n->op));
        }
    }

    emit_epilogue();

    for (uint32_t f = core_fix_start; f < s_fix_cnt; f++) {
        if (s_fix[f].kind == M6F_LABEL_REL) {
            int32_t rel = (int32_t)s_lbl[s_fix[f].target] - (int32_t)(s_fix[f].off + 2u);
            if (rel < -32768 || rel > 32767)
                cf_die(0, "6809: long branch out of range (%d)", (int)rel);
            s_b.buf[s_fix[f].off]     = (uint8_t)((rel >> 8) & 0xFF);
            s_b.buf[s_fix[f].off + 1] = (uint8_t)(rel & 0xFF);
        } else if (s_fix[f].kind == M6F_LABEL_ABS) {
            uint16_t addr = (uint16_t)(s_code_base + s_lbl[s_fix[f].target]);
            s_b.buf[s_fix[f].off]     = (uint8_t)(addr >> 8);
            s_b.buf[s_fix[f].off + 1] = (uint8_t)(addr & 0xFF);
        }
    }
}

void cf_bitstream_emit_6809(void) {
    s_b.buf = g_cf.jit_buf;
    s_b.off = 0;
    s_b.cap = JIT_BUF_SIZE;
    s_code_base = M6809_CODE_ORG;
    s_fix_cnt = 0;
    s_need_udiv = false;
    s_need_sdiv = false;

    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        if (g_cf.cores[c].is_defined) emit_core(&g_cf.cores[c]);
    }

    if (s_need_sdiv) s_need_udiv = true;   /* _sdivmod calls _udivmod */
    if (s_need_udiv) emit_udiv_helper();
    if (s_need_sdiv) emit_sdiv_helper();

    for (uint32_t f = 0; f < s_fix_cnt; f++) {
        uint32_t off = s_fix[f].off;
        uint16_t value;
        if (s_fix[f].kind == M6F_CORE_CALL || s_fix[f].kind == M6F_CORE_ADDR) {
            if (!g_cf.cores[s_fix[f].target].is_defined)
                cf_die(0, "6809: call to undefined core '%s'",
                       g_cf.cores[s_fix[f].target].name);
            value = (uint16_t)(s_code_base + g_cf.cores[s_fix[f].target].jit_offset);
        } else if (s_fix[f].kind == M6F_HELPER) {
            value = (uint16_t)(s_code_base + s_helper_off[s_fix[f].target]);
        } else {
            continue;
        }
        s_b.buf[off]     = (uint8_t)(value >> 8);
        s_b.buf[off + 1] = (uint8_t)(value & 0xFF);
    }

    if (s_code_base + s_b.off > 0x8000u)
        cf_die(0, "6809: code (%u B at 0x%04x) does not fit in the 32 KiB cartridge space",
               s_b.off, (unsigned)s_code_base);
    g_cf.jit_len = s_b.off;
}

/* --- Data/string fixups, patched by the cartridge writer ------------------- */
void cf_m6809_patch_data(uint8_t *buf, uint16_t str_base, uint16_t data_base) {
    for (uint32_t f = 0; f < s_fix_cnt; f++) {
        uint16_t value;
        if (s_fix[f].kind == M6F_STR)       value = (uint16_t)(str_base + s_fix[f].target);
        else if (s_fix[f].kind == M6F_GLOB) value = (uint16_t)(data_base + s_fix[f].target);
        else continue;
        buf[s_fix[f].off]     = (uint8_t)(value >> 8);
        buf[s_fix[f].off + 1] = (uint8_t)(value & 0xFF);
    }
}
