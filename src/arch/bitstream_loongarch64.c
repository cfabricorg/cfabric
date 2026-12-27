/* LoongArch64 LP64D. Spill wires and locals in 8-byte slots after saved
 * fp and ra. r22 stays fixed through alloca and stack argument setup.
 * r12-r15 hold operands. r20 is reserved for large displacements. */
#include "loongarch64.h"
#include <string.h>

enum { RA = 1, SP = 3, A0 = 4, X = 12, Y = 13, Z = 14, TMP = 20, FP = 22 };
LaRef cf_la_refs[MAX_FIXUPS];
unsigned cf_la_count;
static unsigned pos, capacity, frame, locals, va_start_offset;
static uint32_t labels[MAX_LABELS];

static void put(unsigned at, uint32_t word) {
    memcpy(g_cf.jit_buf + at, &word, 4);
}

static void emit(uint32_t word) {
    if (pos + 4 > capacity) cf_die(0, "LoongArch64: code buffer full");
    put(pos, word);
    pos += 4;
}

static void reference(LaKind kind, unsigned id) {
    if (cf_la_count >= MAX_FIXUPS) cf_die(0, "LoongArch64: too many fixups");
    cf_la_refs[cf_la_count++] = (LaRef){kind, pos, id};
    if (kind == LA_LOCAL) emit(LA_B);
    else if (kind == LA_CALL || kind == LA_EXTERNAL_CALL) emit(LA_BL);
    else {
        emit(la_hi(LA_PCALAU12I, X, 0));
        emit(la_ins(LA_ADDI_D, X, X, 0));
    }
}

static void move(unsigned d, unsigned s) {
    emit(la_ins(LA_OR, d, s, 0));
}

static bool fits12(int64_t v) { return v >= -2048 && v <= 2047; }

static void constant(unsigned d, int64_t v) {
    if (fits12(v)) {
        emit(la_ins(LA_ADDI_D, d, 0, v));
        return;
    }
    uint64_t bits = v;
    emit(la_hi(LA_LU12I_W, d, bits >> 12));
    if (bits & 4095) emit(la_ins(LA_ORI, d, d, bits & 4095));
    if (v == (int32_t)v) return;
    emit(la_hi(LA_LU32I_D, d, bits >> 32));
    emit(la_ins(LA_LU52I_D, d, d, bits >> 52));
}

static void add(unsigned d, unsigned s, int64_t delta) {
    if (fits12(delta)) emit(la_ins(LA_ADDI_D, d, s, delta));
    else {
        constant(TMP, delta);
        emit(la_ins(LA_ADD_D, d, s, TMP));
    }
}

static void mem(unsigned op, unsigned reg, unsigned base, int32_t offset) {
    if (!fits12(offset)) {
        add(TMP, base, offset);
        base = TMP;
        offset = 0;
    }
    emit(la_ins(op, reg, base, offset));
}

static unsigned slot(unsigned index) { return 16 + 8 * index; }

static unsigned wire(const IPCore *c, unsigned id) {
    return slot(c->num_extra_flops + g_cf.nodes[id].next);
}

static void load(const IPCore *c, unsigned reg, unsigned id) {
    mem(LA_LD_D, reg, FP, wire(c, id));
}

static void extend(unsigned bits, bool sign) {
    emit(la_ins(LA_SLLI_D, X, X, 64 - bits));
    emit(la_ins(sign ? LA_SRAI_D : LA_SRLI_D, X, X, 64 - bits));
}

/* Return a canonical boolean in X. */
static void compare(unsigned cc) {
    if (cc == CC_EQ || cc == CC_NE) {
        emit(la_ins(LA_XOR, X, X, Y));
        if (cc == CC_EQ) emit(la_ins(LA_SLTUI, X, X, 1));
        else emit(la_ins(LA_SLTU, X, 0, X));
        return;
    }
    bool swap = cc == CC_GT || cc == CC_LE || cc == CC_HI || cc == CC_LS;
    emit(la_ins(cc >= CC_LO ? LA_SLTU : LA_SLT, X, swap ? Y : X, swap ? X : Y));
    if (cc == CC_LE || cc == CC_GE || cc == CC_LS || cc == CC_HS)
        emit(la_ins(LA_XORI, X, X, 1));
}

static void branch(bool nonzero, unsigned label) {
    /* Skip an unconditional B so even large functions can use this branch. */
    emit(la_branch(nonzero ? LA_BEQ : LA_BNE, X, 0, 2));
    reference(LA_LOCAL, label);
}

static void memory(const IPCore *c, const Node *n) {
    static const unsigned loads[] = {
        LA_LD_B, LA_LD_BU, LA_LD_H, LA_LD_HU, LA_LD_W, LA_LD_WU, LA_LD_D, LA_LD_WU, LA_LD_D
    };
    static const unsigned stores[] = {
        LA_ST_B, LA_ST_B, LA_ST_H, LA_ST_H, LA_ST_W, LA_ST_W, LA_ST_D, LA_ST_W, LA_ST_D
    };
    unsigned kind = n->aux & 15;
    if (kind > MEM_F64) cf_die(0, "LoongArch64: invalid memory kind");
    load(c, Y, n->in0);
    if (n->in1 != WIRE_NONE) {
        unsigned scale = (n->aux >> 4) & 3;
        load(c, Z, n->in1);
        if (scale) emit(la_ins(LA_SLLI_D, Z, Z, scale));
        emit(la_ins(LA_ADD_D, Y, Y, Z));
    }
    if (n->op == OP_MEM_ST) {
        load(c, X, n->in2);
        mem(stores[kind], X, Y, n->imm);
    } else mem(loads[kind], X, Y, n->imm);
}

static void epilogue(void) {
    add(SP, FP, frame);
    mem(LA_LD_D, RA, FP, 8);
    mem(LA_LD_D, FP, FP, 0);
    emit(la_ins(LA_JIRL, 0, RA, 0));
}

static void prologue(const IPCore *c) {
    locals = (slot(c->num_extra_flops + c->num_spills) + 15) & ~15u;
    frame = (locals + c->local_mem_bytes + 15) & ~15u;
    if (c->uses_va_start) frame += 64;
    add(SP, SP, -(int64_t)frame);
    mem(LA_ST_D, FP, SP, 0);
    mem(LA_ST_D, RA, SP, 8);
    move(FP, SP);
    unsigned gp = 0, fp = 0, stack = frame;
    for (unsigned p = 0; p < c->num_params; p++) {
        unsigned src = X;
        if (c->slots[p].is_fp && fp < 8) emit(la_ins(LA_MOVFR2GR_D, X, fp++, 0));
        else if (gp < 8) src = A0 + gp++;
        else {
            mem(LA_LD_D, X, FP, stack);
            stack += 8;
        }
        mem(LA_ST_D, src, FP, slot(c->slots[p].spill_idx));
    }
    if (c->uses_va_start) {
        va_start_offset = stack - 8 * (8 - gp);
        for (; gp < 8; gp++) mem(LA_ST_D, A0 + gp, FP, frame - 8 * (8 - gp));
    }
}

static void call(const IPCore *c, const Node *n, const Node **args, unsigned count) {
    unsigned gp = 0, fp = 0, stack = 0;
    unsigned reserve = count > 8 ? ((count - 8) * 8 + 15) & ~15u : 0;
    if (reserve) add(SP, SP, -(int64_t)reserve);
    for (unsigned i = 0; i < count; i++) {
        const Node *arg = args[i];
        if ((arg->flags & FLAG_FLOAT) && fp < 8 && arg->next == WIRE_NONE) {
            load(c, X, arg->in0);
            emit(la_ins(LA_MOVGR2FR_D, fp++, X, 0));
        } else if (gp < 8) load(c, A0 + gp++, arg->in0);
        else {
            load(c, X, arg->in0);
            mem(LA_ST_D, X, SP, stack);
            stack += 8;
        }
    }
    if (n->op == OP_CALL_IND) {
        load(c, X, n->in0);
        emit(la_ins(LA_JIRL, RA, X, 0));
    } else reference(n->op == OP_EXTERN_CALL ? LA_EXTERNAL_CALL : LA_CALL, n->imm);
    if (reserve) add(SP, SP, reserve);
    if (n->flags & FLAG_FLOAT) emit(la_ins(LA_MOVFR2GR_D, X, 0, 0));
    else move(X, A0);
}

/* Spills hold raw FP bits. Use caller-saved ft0..ft2 for arithmetic. */
static void floating(const IPCore *c, const Node *n) {
    bool single = (n->flags & FLAG_F32) != 0;
    load(c, X, n->in0);
    emit(la_ins(LA_MOVGR2FR_D, 8, X, 0));
    if (n->in1 != WIRE_NONE) {
        load(c, Y, n->in1);
        emit(la_ins(LA_MOVGR2FR_D, 9, Y, 0));
    }
    unsigned op = 0, rhs = 0;
    switch (n->op) {
    case OP_FADD: op = single ? LA_FADD_S : LA_FADD_D; rhs = 9; break;
    case OP_FSUB: op = single ? LA_FSUB_S : LA_FSUB_D; rhs = 9; break;
    case OP_FMUL: op = single ? LA_FMUL_S : LA_FMUL_D; rhs = 9; break;
    case OP_FDIV: op = single ? LA_FDIV_S : LA_FDIV_D; rhs = 9; break;
    case OP_FMIN: op = single ? LA_FMIN_S : LA_FMIN_D; rhs = 9; break;
    case OP_FMAX: op = single ? LA_FMAX_S : LA_FMAX_D; rhs = 9; break;
    case OP_FNEG: op = single ? LA_FNEG_S : LA_FNEG_D; break;
    case OP_FABS: op = single ? LA_FABS_S : LA_FABS_D; break;
    case OP_FSQRT: op = single ? LA_FSQRT_S : LA_FSQRT_D; break;
    case OP_F32_TO_F64: op = LA_FCVT_D_S; break;
    case OP_F64_TO_F32: op = LA_FCVT_S_D; break;
    case OP_UTOF:
        /* For values >= 2^63, halve with a sticky low bit, then double
         * after rounding. Smaller values use signed conversion directly. */
        op = single ? LA_FFINT_S_L : LA_FFINT_D_L;
        emit(la_branch(LA_BGE, X, 0, 8));
        emit(la_ins(LA_SRLI_D, Y, X, 1));
        emit(la_ins(LA_ANDI, X, X, 1));
        emit(la_ins(LA_OR, X, X, Y));
        emit(la_ins(LA_MOVGR2FR_D, 8, X, 0));
        emit(la_ins(op, 8, 8, 0));
        emit(la_ins(single ? LA_FADD_S : LA_FADD_D, 8, 8, 8));
        emit(la_jump(LA_B, 2));
        break;
    case OP_FTOU:
        /* Subtract 2^63 before truncation and restore that bit in the GPR. */
        constant(Y, single ? 0x5f000000LL : 0x43e0000000000000LL);
        emit(la_ins(LA_MOVGR2FR_D, 9, Y, 0));
        emit(la_ins(single ? LA_FCMP_CLE_S : LA_FCMP_CLE_D, 0, 9, 8));
        emit(la_ins(LA_MOVCF2GR, Y, 0, 0));
        emit(la_branch(LA_BEQ, Y, 0, 2));
        emit(la_ins(single ? LA_FSUB_S : LA_FSUB_D, 8, 8, 9));
        emit(la_ins(single ? LA_FTINTRZ_L_S : LA_FTINTRZ_L_D, 8, 8, 0));
        emit(la_ins(LA_MOVFR2GR_D, X, 8, 0));
        emit(la_ins(LA_SLLI_D, Y, Y, 63));
        emit(la_ins(LA_OR, X, X, Y));
        return;
    case OP_FTOI: op = single ? LA_FTINTRZ_L_S : LA_FTINTRZ_L_D; break;
    case OP_ITOF: op = single ? LA_FFINT_S_L : LA_FFINT_D_L; break;
    case OP_DSP_FMADD: case OP_DSP_FMSUB:
        load(c, Z, n->in2);
        emit(la_ins(LA_MOVGR2FR_D, 10, Z, 0));
        emit(la_ins(single ? LA_FMUL_S : LA_FMUL_D, 9, 8, 9));
        if (n->op == OP_DSP_FMADD) op = single ? LA_FADD_S : LA_FADD_D;
        else op = single ? LA_FSUB_S : LA_FSUB_D;
        emit(la_ins(op, 8, 10, 9));
        emit(la_ins(LA_MOVFR2GR_D, X, 8, 0));
        return;
    case OP_FCMP: case OP_BR_FCMP: {
        unsigned cc = n->aux;
        bool invert = cc == CC_NE || cc >= CC_NGT;
        if (cc >= CC_NGT) {
            static const unsigned positive[] = {CC_GT, CC_GE, CC_LT, CC_LE};
            cc = positive[cc - CC_NGT];
        }
        bool swap = cc == CC_GT || cc == CC_GE || cc == CC_HI || cc == CC_HS;
        if (cc == CC_EQ || cc == CC_NE) op = single ? LA_FCMP_CEQ_S : LA_FCMP_CEQ_D;
        else if (cc == CC_LE || cc == CC_GE || cc == CC_LS || cc == CC_HS)
            op = single ? LA_FCMP_CLE_S : LA_FCMP_CLE_D;
        else op = single ? LA_FCMP_CLT_S : LA_FCMP_CLT_D;
        emit(la_ins(op, 0, swap ? 9 : 8, swap ? 8 : 9));
        emit(la_ins(LA_MOVCF2GR, X, 0, 0));
        if (invert) emit(la_ins(LA_XORI, X, X, 1));
        return;
    }
    default: cf_die(0, "LoongArch64: unsupported floating operation");
    }
    emit(la_ins(op, 8, 8, rhs));
    emit(la_ins(LA_MOVFR2GR_D, X, 8, 0));
}

/* Use full barriers for every order. Byte and halfword updates reserve the
 * surrounding aligned word and merge only the selected little-endian field. */
static void atomic_op(const IPCore *c, const Node *n) {
    enum { EXPECTED = 10, PTR = 11, MASK = 15, SHIFT = 16, WORD = 17, NEW = 18, KEEP = 19 };
    unsigned width = cf_mem_width(n->aux);
    unsigned ld = width == 8 ? LA_LD_D : width == 4 ? LA_LD_WU : width == 2 ? LA_LD_HU : LA_LD_BU;
    unsigned st = width == 8 ? LA_ST_D : width == 4 ? LA_ST_W : width == 2 ? LA_ST_H : LA_ST_B;
    bool cas = n->op == OP_ATOMIC_CAS;
    bool sign = n->aux == MEM_I8 || n->aux == MEM_I16 || n->aux == MEM_I32;
    load(c, Y, n->in0);
    if (n->op != OP_ATOMIC_LD) load(c, Z, cas ? n->in2 : n->in1);
    emit(LA_DBAR);
    if (n->op == OP_ATOMIC_LD) mem(ld, X, Y, 0);
    else if (n->op == OP_ATOMIC_ST) mem(st, Z, Y, 0);
    else {
        if (cas) {
            load(c, PTR, n->in1);
            mem(ld, EXPECTED, PTR, 0);
        }
        constant(MASK, width == 8 ? -1 : (INT64_C(1) << (width * 8)) - 1);
        if (width < 4) {
            emit(la_ins(LA_ANDI, SHIFT, Y, 3));
            emit(la_ins(LA_SLLI_D, SHIFT, SHIFT, 3));
            constant(TMP, -4);
            emit(la_ins(LA_AND, Y, Y, TMP));
            emit(la_ins(LA_SLL_D, KEEP, MASK, SHIFT));
            emit(la_ins(LA_NOR, KEEP, KEEP, 0));
        }
        unsigned retry = pos;
        emit(la_ins(width == 8 ? LA_LL_D : LA_LL_W, WORD, Y, 0));
        if (width < 4) emit(la_ins(LA_SRL_D, X, WORD, SHIFT));
        emit(la_ins(LA_AND, X, width < 4 ? X : WORD, MASK));
        unsigned fail = pos;
        if (cas) emit(0);
        /* The frontend already negates subtraction operands. */
        unsigned rmw = cas ? ATOMIC_RMW_EXCHANGE : (unsigned)n->imm >> ATOMIC_ORDER_BITS;
        switch (rmw) {
        case ATOMIC_RMW_EXCHANGE: move(NEW, Z); break;
        case ATOMIC_RMW_AND: emit(la_ins(LA_AND, NEW, X, Z)); break;
        case ATOMIC_RMW_OR: emit(la_ins(LA_OR, NEW, X, Z)); break;
        case ATOMIC_RMW_XOR: emit(la_ins(LA_XOR, NEW, X, Z)); break;
        default: emit(la_ins(LA_ADD_D, NEW, X, Z)); break;
        }
        if (width < 4) {
            emit(la_ins(LA_AND, NEW, NEW, MASK));
            emit(la_ins(LA_SLL_D, NEW, NEW, SHIFT));
            emit(la_ins(LA_AND, WORD, WORD, KEEP));
            emit(la_ins(LA_OR, NEW, NEW, WORD));
        }
        emit(la_ins(width == 8 ? LA_SC_D : LA_SC_W, NEW, Y, 0));
        emit(la_branch(LA_BEQ, NEW, 0, ((int)retry - (int)pos) / 4));
        if (cas) {
            constant(X, 1);
            emit(la_jump(LA_B, 3));
            put(fail, la_branch(LA_BNE, X, EXPECTED, (pos - fail) / 4));
            mem(st, X, PTR, 0);
            constant(X, 0);
        }
    }
    emit(LA_DBAR);
    if (sign && !cas && n->op != OP_ATOMIC_ST) extend(width * 8, true);
}

static void emit_core(IPCore *c) {
    static const unsigned binary[] = {
        [OP_ADD] = LA_ADD_D, [OP_SUB] = LA_SUB_D, [OP_MUL] = LA_MUL_D,
        [OP_SDIV] = LA_DIV_D, [OP_SMOD] = LA_MOD_D, [OP_UDIV] = LA_DIV_DU,
        [OP_UMOD] = LA_MOD_DU, [OP_AND] = LA_AND, [OP_OR] = LA_OR, [OP_XOR] = LA_XOR,
        [OP_SHL] = LA_SLL_D, [OP_ASR] = LA_SRA_D, [OP_LSR] = LA_SRL_D,
        [OP_SMULH] = LA_MULH_D
    };
    const Node *args[MAX_CALL_ARGS];
    unsigned count = 0, first = cf_la_count;
    if (c->is_asm) cf_die(0, "LoongArch64: assembly bodies unsupported");
    c->jit_offset = pos;
    prologue(c);
    for (unsigned i = c->start_node; i < c->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op < sizeof(binary) / sizeof(*binary) && binary[n->op]) {
            load(c, X, n->in0);
            load(c, Y, n->in1);
            emit(la_ins(binary[n->op], X, X, Y));
        } else switch (n->op) {
        case OP_NOP: case OP_COMPILER_BARRIER: continue;
        case OP_LABEL:
            if ((unsigned)n->imm >= MAX_LABELS) cf_die(0, "LoongArch64: invalid label");
            labels[n->imm] = pos;
            continue;
        case OP_LABEL_ADDR: reference(LA_LABEL_ADDR, n->imm); break;
        case OP_JMP_IND:
            load(c, X, n->in0);
            emit(la_ins(LA_JIRL, 0, X, 0));
            continue;
        case OP_JMP: reference(LA_LOCAL, n->imm); continue;
        case OP_BRZ: case OP_BRNZ:
            load(c, X, n->in0);
            branch(n->op == OP_BRNZ, n->imm);
            continue;
        case OP_CMP: case OP_CMP_IMM: case OP_BR_CMP: case OP_BR_CMP_IMM:
            load(c, X, n->in0);
            if (n->op == OP_CMP || n->op == OP_BR_CMP) load(c, Y, n->in1);
            else constant(Y, n->op == OP_CMP_IMM ? n->imm : (int16_t)n->next);
            compare(n->aux);
            if (n->op == OP_BR_CMP || n->op == OP_BR_CMP_IMM) {
                branch(true, n->imm);
                continue;
            }
            break;
        case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV:
        case OP_FNEG: case OP_FABS: case OP_FMIN: case OP_FMAX: case OP_FSQRT:
        case OP_FCMP: case OP_BR_FCMP: case OP_F32_TO_F64: case OP_F64_TO_F32:
        case OP_ITOF: case OP_FTOI: case OP_FTOU: case OP_UTOF:
        case OP_DSP_FMADD: case OP_DSP_FMSUB:
            floating(c, n);
            if (n->op == OP_BR_FCMP) { branch(true, n->imm); continue; }
            break;
        case OP_CONST: constant(X, g_cf.consts[n->imm]); break;
        case OP_COPY: load(c, X, n->in0); break;
        case OP_FFLOP_RD:
            mem(LA_LD_D, X, FP, slot(c->slots[n->imm].spill_idx));
            break;
        case OP_FFLOP_WR:
            load(c, X, n->in0);
            mem(LA_ST_D, X, FP, slot(c->slots[n->imm].spill_idx));
            continue;
        case OP_SXTB: case OP_SXTH: case OP_SXTW:
        case OP_UXTB: case OP_UXTH: case OP_UXTW:
            load(c, X, n->in0);
            extend(n->op == OP_SXTB || n->op == OP_UXTB ? 8 :
                   n->op == OP_SXTH || n->op == OP_UXTH ? 16 : 32, n->op <= OP_SXTW);
            break;
        case OP_NEG: case OP_BITNOT: case OP_LNOT: case OP_ABS:
        case OP_CTZ: case OP_CLZ: case OP_POPCNT:
            load(c, X, n->in0);
            if (n->op == OP_NEG) emit(la_ins(LA_SUB_D, X, 0, X));
            if (n->op == OP_BITNOT) emit(la_ins(LA_NOR, X, X, 0));
            if (n->op == OP_LNOT) emit(la_ins(LA_SLTUI, X, X, 1));
            if (n->op == OP_ABS) {
                emit(la_ins(LA_SRAI_D, Y, X, 63));
                emit(la_ins(LA_XOR, X, X, Y));
                emit(la_ins(LA_SUB_D, X, X, Y));
            }
            if (n->op == OP_CTZ || n->op == OP_CLZ)
                emit(la_ins(n->op == OP_CTZ ? LA_CTZ_D : LA_CLZ_D, X, X, 0));
            if (n->op == OP_POPCNT) {
                constant(Y, 0);
                emit(la_branch(LA_BEQ, X, 0, 5));
                add(Z, X, -1);
                emit(la_ins(LA_AND, X, X, Z));
                add(Y, Y, 1);
                emit(la_jump(LA_B, -4));
                move(X, Y);
            }
            break;
        case OP_ADD_IMM: case OP_SUB_IMM: case OP_AND_IMM:
            load(c, X, n->in0);
            if (n->op == OP_AND_IMM) {
                constant(Y, g_cf.consts[n->imm]);
                emit(la_ins(LA_AND, X, X, Y));
            } else add(X, X, n->op == OP_ADD_IMM ? n->imm : -(int64_t)n->imm);
            break;
        case OP_ASR_IMM: case OP_LSR_IMM: case OP_SHL_IMM:
        case OP_DSP_ADD_SHL: case OP_DSP_ADD_ASR: {
            bool dsp = n->op == OP_DSP_ADD_SHL || n->op == OP_DSP_ADD_ASR;
            load(c, X, dsp ? n->in1 : n->in0);
            emit(la_ins(n->op == OP_LSR_IMM ? LA_SRLI_D :
                        n->op == OP_ASR_IMM || n->op == OP_DSP_ADD_ASR ? LA_SRAI_D : LA_SLLI_D,
                        X, X, n->aux & 63));
            if (dsp) {
                load(c, Y, n->in0);
                emit(la_ins(LA_ADD_D, X, X, Y));
            }
            break;
        }
        case OP_DSP_MADD: case OP_DSP_MSUB: case OP_MULHI32:
            load(c, X, n->in0);
            load(c, Y, n->in1);
            emit(la_ins(LA_MUL_D, X, X, Y));
            if (n->op == OP_MULHI32) emit(la_ins(LA_SRLI_D, X, X, 32));
            else {
                load(c, Y, n->in2);
                emit(la_ins(n->op == OP_DSP_MADD ? LA_ADD_D : LA_SUB_D, X, Y, X));
            }
            break;
        case OP_MUX: case OP_MUX_TST1: case OP_MUX_CMP_IMM:
            load(c, X, n->in2);
            if (n->op == OP_MUX_CMP_IMM) {
                constant(Y, n->imm);
                compare(n->aux);
            } else if (n->op == OP_MUX_TST1) {
                emit(la_ins(LA_ANDI, X, X, 1));
                emit(la_ins(LA_XORI, X, X, 1));
            }
            load(c, Y, n->in0);
            load(c, Z, n->in1);
            if (n->op == OP_MUX_TST1) add(Z, Z, n->aux);
            emit(la_ins(LA_MASKEQZ, Y, Y, X));
            emit(la_ins(LA_MASKNEZ, Z, Z, X));
            emit(la_ins(LA_OR, X, Y, Z));
            break;
        case OP_VA_BASE: add(X, FP, va_start_offset + n->imm); break;
        case OP_STACK_ADDR: add(X, FP, locals + n->imm); break;
        case OP_ALLOCA:
            load(c, X, n->in0);
            add(X, X, 15);
            constant(Y, -16);
            emit(la_ins(LA_AND, X, X, Y));
            emit(la_ins(LA_SUB_D, SP, SP, X));
            move(X, SP);
            break;
        case OP_STR_ADDR: reference(LA_STRING, n->imm); break;
        case OP_GLOB_ADDR: reference(LA_GLOBAL, n->imm); break;
        case OP_CORE_ADDR: reference(n->aux ? LA_EXTERNAL : LA_FUNCTION, n->imm); break;
        case OP_ATOMIC_FENCE: emit(LA_DBAR); continue;
        case OP_ATOMIC_LD: case OP_ATOMIC_ST: case OP_ATOMIC_CAS:
        case OP_ATOMIC_RMW: case OP_ATOMIC_ADD:
            atomic_op(c, n);
            if (n->op == OP_ATOMIC_ST) continue;
            break;
        case OP_MEM_LD: memory(c, n); break;
        case OP_MEM_ST: memory(c, n); continue;
        case OP_PEEK8: case OP_PEEK32: case OP_PEEK64:
            load(c, X, n->in0);
            mem(n->op == OP_PEEK8 ? LA_LD_BU : n->op == OP_PEEK32 ? LA_LD_WU : LA_LD_D, X, X, 0);
            break;
        case OP_POKE8: case OP_POKE32: case OP_POKE64:
            load(c, X, n->in0);
            load(c, Y, n->in1);
            mem(n->op == OP_POKE8 ? LA_ST_B : n->op == OP_POKE32 ? LA_ST_W : LA_ST_D, Y, X, 0);
            continue;
        case OP_ARG:
            if (count == MAX_CALL_ARGS) cf_die(0, "LoongArch64: too many arguments");
            args[count++] = n;
            continue;
        case OP_CORE_CALL: case OP_CALL_IND: case OP_CORE_TAIL: case OP_EXTERN_CALL:
            call(c, n, args, count);
            count = 0;
            if (n->op == OP_CORE_TAIL) { epilogue(); continue; }
            break;
        case OP_RET:
            if (n->in0 == WIRE_NONE) constant(A0, 0);
            else if (ty_is_float(c->ret_type)) {
                load(c, X, n->in0);
                emit(la_ins(LA_MOVGR2FR_D, 0, X, 0));
            } else load(c, A0, n->in0);
            epilogue();
            continue;
        default: cf_die(0, "LoongArch64: unsupported IR op %s", cf_op_name(n->op));
        }
        mem(LA_ST_D, X, FP, wire(c, i));
    }
    epilogue();
    unsigned keep = first;
    for (unsigned i = first; i < cf_la_count; i++) {
        LaRef f = cf_la_refs[i];
        if (f.kind != LA_LOCAL && f.kind != LA_LABEL_ADDR) {
            cf_la_refs[keep++] = f;
            continue;
        }
        if (f.target >= MAX_LABELS || labels[f.target] < c->jit_offset || labels[f.target] > pos)
            cf_die(0, "LoongArch64: invalid branch target");
        int32_t delta = (int32_t)labels[f.target] - (int32_t)f.offset;
        if (f.kind == LA_LOCAL) put(f.offset, la_jump(LA_B, delta / 4));
        else {
            /* The full PC-relative distance remains valid when linked. */
            put(f.offset, la_hi(LA_PCADDU12I, X, ((uint32_t)delta + 2048) >> 12));
            put(f.offset + 4, la_ins(LA_ADDI_D, X, X, delta));
        }
    }
    cf_la_count = keep;
}

void cf_bitstream_emit_loongarch64(void) {
    pos = cf_la_count = 0;
    capacity = cf_jit_capacity();
    memset(labels, 0xff, sizeof(labels));
    for (unsigned i = 0; i < g_cf.core_count; i++)
        if (cf_core_has_body(&g_cf.cores[i])) emit_core(&g_cf.cores[i]);
    g_cf.jit_len = pos;
}
