/* ATmega328P flash image. A (r25:r24) holds results, B is the second
 * operand. Y is the post-allocation SP. Slots start at Y+1, followed by
 * local objects, saved Y, a two-byte return PC and caller-pushed arguments.
 * Function pointers are word PCs. All data pointers address SRAM. */
#include "avr_enc.h"
#include <string.h>

enum { SRAM = 0x100, RAM_END = 0x8ff, FLASH = 32768 };
enum FixKind { LABEL, FUNCTION, POINTER };
typedef struct {
    enum FixKind kind;
    uint32_t offset, id;
} Fixup;
static Fixup fixes[MAX_FIXUPS];
static unsigned nfix, labels[MAX_LABELS];

static void reference(enum FixKind kind, unsigned id) {
    if (nfix == MAX_FIXUPS) cf_die(0, "AVR: too many fixups");
    fixes[nfix++] = (Fixup){kind, pos, id};
    if (kind == POINTER) ldi16(A, 0);
    else emit(0);
}

static void set_sp(unsigned r) {
    /* OUT SPH, high; OUT SPL, low. Interrupts stay disabled. */
    emit(0xbe0e | (r + 1) << 4);
    emit(0xbe0d | r << 4);
}

static void frame_access(bool store, unsigned r, unsigned offset) {
    unsigned base = Y;
    if (offset > 62) {
        movw(Z, Y);
        add_imm(Z, offset);
        base = Z;
        offset = 0;
    }
    mem(store, r, base, offset);
    mem(store, r + 1, base, offset + 1);
}

static void epilogue(unsigned frame) {
    add_imm(Y, frame);
    set_sp(Y);
    emit(0x91df); /* pop r29 */
    emit(0x91cf); /* pop r28 */
    emit(RET);
}

static void negate(unsigned r) {
    emit(0x9400 | r << 4); /* COM */
    emit(0x9400 | (r + 1) << 4);
    add_imm(r, 1);
}

static void absolute(unsigned r) {
    rr(AND, r + 1, r + 1);
    branch(BRPL, 4);
    negate(r);
}

static void multiply(void) {
    rr(MUL, A, B);
    movw(18, 0);
    rr(MUL, A + 1, B);
    rr(ADD, 19, 0);
    rr(MUL, A, B + 1);
    rr(ADD, 19, 0);
    movw(A, 18);
    rr(EOR, 1, 1);
}

/* Restoring division. Shift dividend bits out of A into r19:r18 and
 * shift quotient bits back into A. Remainder follows the dividend sign. */
static void divide(bool sign, bool remainder) {
    if (sign) {
        rr(MOV, 21, A + 1);
        if (!remainder) rr(EOR, 21, B + 1);
        absolute(A);
        absolute(B);
    }
    ldi16(18, 0);
    emit(immediate(LDI, 20, 16));
    unsigned loop = pos;
    pair(ADD, ADC, A, A);
    pair(ADC, ADC, 18, 18);
    pair(CP, CPC, 18, B);
    branch(BRLO, 3);
    pair(SUB, SBC, 18, B);
    emit(0x9583); /* inc r24 */
    emit(0x954a); /* dec r20 */
    branch(BRNE, ((int)loop - (int)pos) / 2 - 1);
    if (remainder) movw(A, 18);
    if (sign) {
        rr(AND, 21, 21);
        branch(BRPL, 4);
        negate(A);
    }
}

static void shift(unsigned op) {
    if (op == OP_SHL || op == OP_SHL_IMM || op == OP_DSP_ADD_SHL) {
        pair(ADD, ADC, A, A);
    } else {
        emit((op == OP_LSR || op == OP_LSR_IMM) ? 0x9596 : 0x9595); /* LSR/ASR */
        emit(0x9587); /* ror r24 */
    }
}

static unsigned compare(unsigned cc) {
    bool swap = cc == CC_LE || cc == CC_GT || cc == CC_LS || cc == CC_HI;
    pair(CP, CPC, swap ? B : A, swap ? A : B);
    switch (cc) {
    case CC_EQ: return BREQ;
    case CC_NE: return BRNE;
    case CC_LT: case CC_GT: return BRLT;
    case CC_GE: case CC_LE: return BRGE;
    case CC_LO: case CC_HI: return BRLO;
    case CC_HS: case CC_LS: return BRSH;
    default: cf_die(0, "AVR: unsupported comparison %u", cc);
    }
    return 0;
}

static void extend_byte(bool sign) {
    emit(immediate(LDI, A + 1, 0));
    if (sign) {
        emit(0xfd87); /* sbrc r24,7 */
        emit(immediate(LDI, A + 1, 255));
    }
}

static unsigned wire(const IPCore *core, unsigned id) {
    return 1 + 2 * (core->num_extra_flops + g_cf.nodes[id].next);
}

static void load(const IPCore *core, unsigned r, unsigned id) {
    frame_access(false, r, wire(core, id));
}

static void memory(const IPCore *core, const Node *n) {
    unsigned kind = n->aux & 15;
    if (kind > MEM_U16) cf_die(0, "AVR: unsupported memory width");
    load(core, B, n->in0);
    if (n->in1 != WIRE_NONE) {
        load(core, A, n->in1);
        for (unsigned i = (n->aux >> 4) & 3; i; i--) shift(OP_SHL);
        pair(ADD, ADC, B, A);
    }
    add_imm(B, n->imm);
    bool store = n->op == OP_MEM_ST;
    if (store) load(core, A, n->in2);
    movw(Z, B);
    mem(store, A, Z, 0);
    if (kind >= MEM_I16) mem(store, A + 1, Z, 1);
    else if (!store) extend_byte(kind == MEM_I8);
}

static void emit_core(IPCore *core) {
    unsigned start = nfix, argc = 0, args[MAX_CALL_ARGS];
    unsigned locals = 1 + 2 * (core->num_extra_flops + core->num_spills);
    unsigned frame = locals - 1 + core->local_mem_bytes;
    if (frame + 4 + g_cf.data_used + g_cf.str_used > RAM_END + 1 - SRAM)
        cf_die(0, "AVR: stack frame for '%s' exceeds available SRAM", core->name);
    if (core->is_asm || ty_is_wide_int(core->ret_type))
        cf_die(0, "AVR: unsupported function '%s'", core->name);
    core->jit_offset = pos;
    emit(0x93cf); /* push r28 */
    emit(0x93df); /* push r29 */
    emit(0xb7cd); /* in r28,SPL */
    emit(0xb7de); /* in r29,SPH */
    add_imm(Y, -frame);
    set_sp(Y);
    for (unsigned p = 0; p < core->num_params; p++) {
        frame_access(false, A, frame + 5 + 2 * p);
        frame_access(true, A, 1 + 2 * core->slots[p].spill_idx);
    }

    for (unsigned i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->flags & FLAG_FLOAT) cf_die(0, "AVR: floating point is unsupported");
        unsigned cond;
        switch (n->op) {
        case OP_NOP: continue;
        case OP_LABEL:
            if ((unsigned)n->imm >= MAX_LABELS) cf_die(0, "AVR: invalid label");
            labels[n->imm] = pos;
            continue;
        case OP_CONST: ldi16(A, g_cf.consts[n->imm]); break;
        case OP_FFLOP_RD:
            frame_access(false, A, 1 + 2 * core->slots[n->imm].spill_idx);
            break;
        case OP_FFLOP_WR:
            load(core, A, n->in0);
            frame_access(true, A, 1 + 2 * core->slots[n->imm].spill_idx);
            continue;
        case OP_COPY: case OP_SXTH: case OP_UXTH: case OP_SXTW: case OP_UXTW:
            load(core, A, n->in0);
            break;
        case OP_SXTB: case OP_UXTB:
            load(core, A, n->in0);
            extend_byte(n->op == OP_SXTB);
            break;
        case OP_ADD_IMM: case OP_SUB_IMM:
            load(core, A, n->in0);
            add_imm(A, n->op == OP_ADD_IMM ? (unsigned)n->imm : 0u - n->imm);
            break;
        case OP_NEG: case OP_ABS: case OP_BITNOT:
            load(core, A, n->in0);
            if (n->op == OP_NEG) negate(A);
            else if (n->op == OP_ABS) absolute(A);
            else { emit(0x9580); emit(0x9590); }
            break;
        case OP_SHL_IMM: case OP_ASR_IMM: case OP_LSR_IMM:
        case OP_DSP_ADD_SHL: case OP_DSP_ADD_ASR: {
            bool dsp = n->op == OP_DSP_ADD_SHL || n->op == OP_DSP_ADD_ASR;
            load(core, A, dsp ? n->in1 : n->in0);
            for (unsigned k = 0; k < n->aux; k++) shift(n->op);
            if (dsp) {
                load(core, B, n->in0);
                pair(ADD, ADC, A, B);
            }
            break;
        }
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_DSP_MADD: case OP_DSP_MSUB:
        case OP_AND: case OP_AND_IMM: case OP_OR: case OP_XOR:
        case OP_SDIV: case OP_UDIV: case OP_SMOD: case OP_UMOD:
        case OP_SHL: case OP_ASR: case OP_LSR:
            load(core, A, n->in0);
            if (n->op == OP_AND_IMM) ldi16(B, g_cf.consts[n->imm]);
            else load(core, B, n->in1);
            switch (n->op) {
            case OP_ADD: pair(ADD, ADC, A, B); break;
            case OP_SUB: pair(SUB, SBC, A, B); break;
            case OP_AND: case OP_AND_IMM: pair(AND, AND, A, B); break;
            case OP_OR: pair(OR, OR, A, B); break;
            case OP_XOR: pair(EOR, EOR, A, B); break;
            case OP_MUL: multiply(); break;
            case OP_DSP_MADD: case OP_DSP_MSUB:
                multiply();
                if (n->op == OP_DSP_MSUB) negate(A);
                load(core, B, n->in2);
                pair(ADD, ADC, A, B);
                break;
            case OP_SHL: case OP_ASR: case OP_LSR:
                rr(AND, B, B);
                branch(BREQ, 4);
                shift(n->op);
                emit(0x956a); /* dec r22 */
                branch(BRNE, -4);
                break;
            default:
                divide(n->op == OP_SDIV || n->op == OP_SMOD,
                       n->op == OP_SMOD || n->op == OP_UMOD);
            }
            break;
        case OP_BRZ: case OP_BRNZ: case OP_BR_CMP: case OP_BR_CMP_IMM:
        case OP_CMP: case OP_CMP_IMM: case OP_LNOT:
            load(core, A, n->in0);
            if (n->op == OP_CMP || n->op == OP_BR_CMP) load(core, B, n->in1);
            else if (n->op == OP_BR_CMP_IMM) ldi16(B, n->next);
            else ldi16(B, n->op == OP_CMP_IMM ? n->imm : 0);
            cond = compare(n->op == OP_BRNZ ? CC_NE :
                           n->op == OP_BRZ || n->op == OP_LNOT ? CC_EQ : n->aux);
            if (n->op == OP_CMP || n->op == OP_CMP_IMM || n->op == OP_LNOT) {
                ldi16(A, 0); /* LDI preserves condition flags */
                branch(cond ^ 0x400, 1);
                emit(0x9583);
                break;
            }
            branch(cond ^ 0x400, 2);
            /* fall through */
        case OP_JMP:
            emit(JMP);
            reference(LABEL, n->imm);
            continue;
        case OP_MUX: case OP_MUX_CMP_IMM: case OP_MUX_TST1:
            load(core, A, n->in2);
            if (n->op == OP_MUX_TST1) {
                emit(immediate(0x7000, A, 1)); /* andi */
                cond = BREQ;
            } else {
                ldi16(B, n->op == OP_MUX ? 0 : n->imm);
                cond = compare(n->op == OP_MUX ? CC_NE : n->aux);
            }
            /* Preserve SREG even when a large frame needs address arithmetic. */
            emit(0xb74f); /* in r20,SREG */
            load(core, B, n->in1);
            if (n->op == OP_MUX_TST1) add_imm(B, n->aux);
            load(core, A, n->in0);
            emit(0xbf4f); /* out SREG,r20 */
            branch(cond, 1);
            movw(A, B);
            break;
        case OP_STACK_ADDR: movw(A, Y); add_imm(A, locals + n->imm); break;
        case OP_GLOB_ADDR: ldi16(A, SRAM + n->imm); break;
        case OP_STR_ADDR: ldi16(A, SRAM + g_cf.data_used + n->imm); break;
        case OP_CORE_ADDR:
            if (n->aux) cf_die(0, "AVR: external function pointer");
            reference(POINTER, n->imm);
            break;
        case OP_MEM_LD: memory(core, n); break;
        case OP_MEM_ST: memory(core, n); continue;
        case OP_ARG:
            if (argc == MAX_CALL_ARGS || n->imm > 2)
                cf_die(0, "AVR: unsupported call arguments");
            args[argc++] = n->in0;
            continue;
        case OP_CORE_CALL: case OP_CORE_TAIL: case OP_CALL_IND:
            for (unsigned k = argc; k; k--) {
                load(core, A, args[k - 1]);
                emit(0x939f); /* push r25 */
                emit(0x938f); /* push r24 */
            }
            if (n->op == OP_CALL_IND) {
                load(core, A, n->in0);
                movw(Z, A);
                emit(0x9509); /* icall */
            } else {
                emit(CALL);
                reference(FUNCTION, n->imm);
            }
            if (argc) set_sp(Y);
            argc = 0;
            if (n->op == OP_CORE_TAIL) { epilogue(frame); continue; }
            break;
        case OP_EXTERN_CALL:
            cf_die(0, "AVR: unsupported external '%s'", g_cf.externs[n->imm].name);
            continue;
        case OP_RET:
            if (n->in0 == WIRE_NONE) ldi16(A, 0);
            else load(core, A, n->in0);
            epilogue(frame);
            continue;
        default: cf_die(0, "AVR: unsupported IR op %s", cf_op_name(n->op));
        }
        frame_access(true, A, wire(core, i));
    }
    epilogue(frame);
    for (unsigned i = start; i < nfix; i++) {
        Fixup f = fixes[i];
        if (f.kind != LABEL) continue;
        if (f.id >= MAX_LABELS || labels[f.id] < core->jit_offset)
            cf_die(0, "AVR: undefined label");
        patch(f.offset, labels[f.id] / 2);
    }
}

void cf_bitstream_emit_avr(void) {
    if (g_cf.main_core_id < 0) cf_die(0, "AVR requires main() or kmain()");
    if (g_cf.data_used + g_cf.str_used >= RAM_END + 1 - SRAM)
        cf_die(0, "AVR: globals and strings exceed SRAM");
    capacity = cf_jit_capacity();
    if (capacity > FLASH) capacity = FLASH;
    pos = nfix = 0;
    memset(labels, 0, sizeof(labels));

    emit(0x94f8); /* cli */
    rr(EOR, 1, 1);
    ldi16(Y, RAM_END);
    set_sp(Y);
    ldi16(X, SRAM);
    if (g_cf.data_used) {
        ldi16(A, g_cf.data_used);
        emit(0x921d); /* st X+,r1 */
        emit(0x9701); /* sbiw r24,1 */
        branch(BRNE, -3);
    }
    unsigned strings = pos;
    if (g_cf.str_used) {
        ldi16(Z, 0);
        ldi16(A, g_cf.str_used);
        emit(0x9005); /* lpm r0,Z+ */
        emit(0x920d); /* st X+,r0 */
        emit(0x9701);
        branch(BRNE, -4);
    }
    if (g_cf.init_core_id >= 0) {
        emit(CALL);
        reference(FUNCTION, g_cf.init_core_id);
    }
    emit(CALL);
    reference(FUNCTION, g_cf.main_core_id);
    emit(HALT); /* rjmp . */

    for (unsigned i = 0; i < g_cf.core_count; i++)
        if (g_cf.cores[i].is_defined) emit_core(&g_cf.cores[i]);
    for (unsigned i = 0; i < nfix; i++) {
        Fixup f = fixes[i];
        if (f.kind == LABEL) continue;
        if (f.id >= g_cf.core_count || !g_cf.cores[f.id].is_defined)
            cf_die(0, "AVR: undefined function");
        unsigned pc = g_cf.cores[f.id].jit_offset / 2;
        if (f.kind == FUNCTION) patch(f.offset, pc);
        else {
            patch(f.offset, immediate(LDI, A, pc));
            patch(f.offset + 2, immediate(LDI, A + 1, pc >> 8));
        }
    }
    if (g_cf.str_used) {
        if (g_cf.str_used > capacity - pos) cf_die(0, "AVR: strings exceed flash");
        patch(strings, immediate(LDI, Z, pos));
        patch(strings + 2, immediate(LDI, Z + 1, pos >> 8));
        memcpy(g_cf.jit_buf + pos, g_cf.str_pool, g_cf.str_used);
        pos += g_cf.str_used;
    }
    g_cf.jit_len = pos;
}
