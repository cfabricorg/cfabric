/* ============================================================================
 * CFabric — Netlist -> typed stack IR lowering
 *
 * One netlist core becomes one StProgram.  The lowering is deliberately
 * naive in this milestone: every wire gets its own local and every node is
 * evaluated as "load operands, operate, store result".  That keeps the
 * verifier's invariants obvious (the operand stack is empty at every label)
 * and leaves the code-shaping work to the optimization milestone.
 *
 * Local layout (JVM slot numbering):
 *   0 .. 2*num_params-1   parameters, each a 64-bit slot pair (all params are
 *                         `long` in the target ABI; FP values arrive as raw
 *                         bit patterns and are converted in the prologue)
 *   base_slots            one pair per PNR flip-flop slot
 *   base_wires            one pair per netlist wire in this core
 * ============================================================================ */
#include "stack_ir.h"

#include <stdlib.h>

#define ST_ARG_MAX 128

typedef struct {
    StProgram    *p;
    const IPCore *core;
    uint32_t      start_node;
    uint32_t      slot_base;   /* JVM slot of flip-flop slot 0 */
    uint32_t      wire_base;   /* JVM slot of the first wire local */
    uint32_t      wire_count;
    uint32_t      slot_count;
    uint32_t      scratch;     /* next free scratch local */
    uint32_t      node_index;
    uint16_t      arg_wire[ST_ARG_MAX];
    uint8_t       arg_type[ST_ARG_MAX];
    uint32_t      nargs;
    char         *err;
    size_t        errlen;
    bool          failed;
} Lower;

/* Strings live immediately after the data arena in the shadow heap. */
static uint32_t st_string_base(void) {
    return (g_cf.data_used + 15u) & ~15u;
}
uint32_t cf_jvm_string_base(void) { return st_string_base(); }
uint32_t cf_jvm_heap_bytes(void) { return st_string_base() + g_cf.str_used + 65536u; }


static void st_fail(Lower *L, const Node *n, uint32_t index) {
    if (L->failed) return;
    snprintf(L->err, L->errlen, "core '%s': unsupported op %s at wire %u",
             L->core->name, cf_op_name(n->op), index);
    L->failed = true;
}

static uint32_t st_new_label(Lower *L) {
    uint32_t id = L->p->label_count++;
    if (id >= ST_MAX_LABELS) {
        if (!L->failed) {
            snprintf(L->err, L->errlen, "core '%s': too many labels", L->core->name);
            L->failed = true;
        }
        return 0;
    }
    return id;
}

/* Netlist label id -> dense per-core label id. */
static uint32_t st_net_label(Lower *L, uint32_t net) {
    if (net >= ST_MAX_LABELS) {
        if (!L->failed) {
            snprintf(L->err, L->errlen, "core '%s': label %u out of range", L->core->name, net);
            L->failed = true;
        }
        return 0;
    }
    if (L->p->label_slot[net] < 0) {
        uint32_t id = L->p->label_count++;
        if (id >= ST_MAX_LABELS) {
            if (!L->failed) {
                snprintf(L->err, L->errlen, "core '%s': too many labels", L->core->name);
                L->failed = true;
            }
            return 0;
        }
        L->p->label_slot[net] = (int32_t)id;
        L->p->label_net[id] = net;
    }
    return (uint32_t)L->p->label_slot[net];
}

static bool st_push(Lower *L, uint8_t op, uint8_t type, uint16_t a, uint32_t b) {
    StProgram *p = L->p;
    if (p->count >= ST_MAX_INS) {
        if (!L->failed) {
            snprintf(L->err, L->errlen, "core '%s': stack IR overflow (%u instructions)",
                     L->core->name, p->count);
            L->failed = true;
        }
        return false;
    }
    p->ins[p->count++] = (StIns){ .op = op, .type = type, .a = a, .b = b };
    return true;
}

static uint32_t st_const(Lower *L, uint64_t bits) {
    StProgram *p = L->p;
    for (uint32_t i = 0; i < p->const_count; i++)
        if ((uint64_t)p->consts[i] == bits) return i;
    if (p->const_count >= ST_MAX_INS) {
        if (!L->failed) {
            snprintf(L->err, L->errlen, "core '%s': constant pool overflow", L->core->name);
            L->failed = true;
        }
        return 0;
    }
    p->consts[p->const_count] = (int64_t)bits;
    return p->const_count++;
}

/* --- Wire typing ---------------------------------------------------------- */

static uint8_t st_mem_type(uint8_t kind) {
    switch (kind) {
    case MEM_F32: return ST_TYPE_F32;
    case MEM_F64: return ST_TYPE_F64;
    default:      return ST_TYPE_I64;
    }
}

static uint8_t st_wire_type(const Node *n) {
    if (n->op == OP_MEM_LD) return st_mem_type(MEM_AUX_KIND(n->aux));
    if (!(n->flags & FLAG_FLOAT)) return ST_TYPE_I64;
    return (n->flags & FLAG_F32) ? ST_TYPE_F32 : ST_TYPE_F64;
}

static uint8_t st_slot_type(const IPCore *core, uint32_t slot) {
    if (slot < core->num_locals && core->slots[slot].is_fp)
        return core->slots[slot].is_f32 ? ST_TYPE_F32 : ST_TYPE_F64;
    return ST_TYPE_I64;
}

static uint32_t st_slot_local(const Lower *L, uint32_t slot) {
    return L->slot_base + 2u * slot;
}

static uint32_t st_wire_local(const Lower *L, uint32_t wire) {
    return L->wire_base + 2u * (wire - L->start_node);
}

/* --- Emission primitives -------------------------------------------------- */

static void st_load(Lower *L, uint32_t wire, uint8_t expect) {
    const Node *n = &g_cf.nodes[wire];
    uint8_t type = st_wire_type(n);
    if (expect && type != expect) {
        if (!L->failed) {
            snprintf(L->err, L->errlen,
                     "core '%s': wire %u has type %u where %u was expected (node %u, %s)",
                     L->core->name, wire, type, expect, L->node_index,
                     L->node_index < g_cf.node_count ? cf_op_name(g_cf.nodes[L->node_index].op) : "?");
            L->failed = true;
        }
        return;
    }
    st_push(L, ST_LOAD, type, (uint16_t)st_wire_local(L, wire), 0);
}

static void st_store(Lower *L, uint32_t wire, uint8_t type) {
    st_push(L, ST_STORE, type, (uint16_t)st_wire_local(L, wire), 0);
}

static void st_const_i64(Lower *L, int64_t v) {
    st_push(L, ST_CONST, ST_TYPE_I64, 0, st_const(L, (uint64_t)v));
}

/* Convert an FP wire to its raw bit pattern (for the 64-bit call ABI). */
static void st_to_bits(Lower *L, uint8_t type) {
    if (type == ST_TYPE_F64)      st_push(L, ST_CONV, ST_TYPE_I64, ST_CONV_BITS_FROM_D, 0);
    else if (type == ST_TYPE_F32) st_push(L, ST_CONV, ST_TYPE_I64, ST_CONV_BITS_FROM_F, 0);
}

static void st_from_bits(Lower *L, uint8_t type) {
    if (type == ST_TYPE_F64)      st_push(L, ST_CONV, ST_TYPE_F64, ST_CONV_BITS_TO_D, 0);
    else if (type == ST_TYPE_F32) st_push(L, ST_CONV, ST_TYPE_F32, ST_CONV_BITS_TO_F, 0);
}

/* Address of an OP_MEM_LD/ST operand: base + (idx << scale) + imm. */
static void st_address(Lower *L, const Node *n) {
    if (n->in0 == WIRE_NONE) {
        st_const_i64(L, n->imm);
        return;
    }
    st_load(L, n->in0, ST_TYPE_I64);
    if (n->in1 != WIRE_NONE) {
        uint8_t scale = MEM_AUX_SCALE(n->aux);
        st_load(L, n->in1, ST_TYPE_I64);
        if (scale) {
            st_const_i64(L, (int64_t)scale);
            st_push(L, ST_BIN, ST_TYPE_I64, ST_B_SHL, 0);
        }
        st_push(L, ST_BIN, ST_TYPE_I64, ST_B_ADD, 0);
    }
    if (n->imm) {
        st_const_i64(L, n->imm);
        st_push(L, ST_BIN, ST_TYPE_I64, ST_B_ADD, 0);
    }
}

/* --- Prologue ------------------------------------------------------------- */

static void st_prologue(Lower *L) {
    const IPCore *core = L->core;
    L->p->num_params = core->num_params;
    /* Parameters are flip-flop slots 0..num_params-1, and every slot is a
     * 64-bit JVM local pair, so the parameter locals are the slot locals. */
    L->slot_base = 0;
    if (core->num_locals > MAX_LOCALS) {
        snprintf(L->err, L->errlen, "core '%s': %u flip-flop slots exceed the limit",
                 core->name, core->num_locals);
        L->failed = true;
        return;
    }
    L->slot_count = core->num_locals;
    L->wire_count = core->end_node - core->start_node;
    L->wire_base = L->slot_base + 2u * L->slot_count;
    L->scratch = L->wire_base + 2u * L->wire_count;
    if (L->scratch > ST_MAX_LOCALS) {
        snprintf(L->err, L->errlen,
                 "core '%s': %u wires need %u JVM locals (limit %u); "
                 "the one-local-per-wire lowering needs the optimizer milestone",
                 core->name, L->wire_count, L->scratch, ST_MAX_LOCALS);
        L->failed = true;
        return;
    }
    L->p->max_locals = (uint16_t)L->scratch;

    /* Parameters arrive as raw 64-bit values in consecutive slot pairs. */
    for (uint32_t i = 0; i < core->num_params && i < MAX_CALL_ARGS; i++) {
        uint32_t slot = st_slot_local(L, i);
        uint8_t type = st_slot_type(core, i);
        st_push(L, ST_LOAD, ST_TYPE_I64, (uint16_t)slot, 0);
        st_from_bits(L, type);
        st_push(L, ST_STORE, type, (uint16_t)slot, 0);
    }
}

/* --- Per-node lowering ---------------------------------------------------- */

static void st_lower_node(Lower *L, uint32_t i) {
    const Node *n = &g_cf.nodes[i];
    uint8_t type = st_wire_type(n);
    uint8_t cc = n->aux;

    switch (n->op) {
    case OP_NOP:
        return;

    case OP_CONST: {
        uint64_t bits = (uint64_t)g_cf.consts[n->imm];
        st_push(L, ST_CONST, type, 0, st_const(L, type == ST_TYPE_F32 ? (uint32_t)bits : bits));
        st_store(L, i, type);
        return;
    }

    case OP_COPY:
        st_load(L, n->in0, 0);
        st_store(L, i, st_wire_type(&g_cf.nodes[n->in0]));
        return;

    case OP_ADD: case OP_SUB: case OP_MUL: case OP_AND: case OP_OR: case OP_XOR:
    case OP_SHL: case OP_ASR: case OP_LSR: case OP_SDIV: case OP_SMOD:
    case OP_UDIV: case OP_UMOD: {
        uint8_t bin;
        switch (n->op) {
        case OP_ADD: bin = ST_B_ADD; break;
        case OP_SUB: bin = ST_B_SUB; break;
        case OP_MUL: bin = ST_B_MUL; break;
        case OP_AND: bin = ST_B_AND; break;
        case OP_OR:  bin = ST_B_OR;  break;
        case OP_XOR: bin = ST_B_XOR; break;
        case OP_SHL: bin = ST_B_SHL; break;
        case OP_ASR: bin = ST_B_ASR; break;
        case OP_LSR: bin = ST_B_LSR; break;
        case OP_SDIV: bin = ST_B_DIV; break;
        case OP_SMOD: bin = ST_B_REM; break;
        case OP_UDIV: bin = ST_B_DIV; break;
        default:      bin = ST_B_REM; break;
        }
        st_load(L, n->in0, ST_TYPE_I64);
        st_load(L, n->in1, ST_TYPE_I64);
        if (n->op == OP_UDIV) bin = ST_B_UDIV;
        else if (n->op == OP_UMOD) bin = ST_B_UREM;
        st_push(L, ST_BIN, ST_TYPE_I64, bin, 0);
        st_store(L, i, ST_TYPE_I64);
        return;
    }

    case OP_SHL_IMM: case OP_ASR_IMM: case OP_LSR_IMM: {
        st_load(L, n->in0, ST_TYPE_I64);
        st_const_i64(L, n->aux & 63u);
        uint8_t bin = n->op == OP_SHL_IMM ? ST_B_SHL :
                      n->op == OP_ASR_IMM ? ST_B_ASR : ST_B_LSR;
        st_push(L, ST_BIN, ST_TYPE_I64, bin, 0);
        st_store(L, i, ST_TYPE_I64);
        return;
    }

    case OP_ADD_IMM: case OP_SUB_IMM: {
        st_load(L, n->in0, ST_TYPE_I64);
        st_const_i64(L, n->imm);
        st_push(L, ST_BIN, ST_TYPE_I64, n->op == OP_ADD_IMM ? ST_B_ADD : ST_B_SUB, 0);
        st_store(L, i, ST_TYPE_I64);
        return;
    }

    case OP_AND_IMM:
        st_load(L, n->in0, ST_TYPE_I64);
        st_const_i64(L, g_cf.consts[n->imm]);
        st_push(L, ST_BIN, ST_TYPE_I64, ST_B_AND, 0);
        st_store(L, i, ST_TYPE_I64);
        return;

    case OP_NEG:
        st_load(L, n->in0, type);
        st_push(L, ST_UN, type, ST_U_NEG, 0);
        st_store(L, i, type);
        return;

    case OP_BITNOT:
        st_load(L, n->in0, ST_TYPE_I64);
        st_const_i64(L, -1);
        st_push(L, ST_BIN, ST_TYPE_I64, ST_B_XOR, 0);
        st_store(L, i, ST_TYPE_I64);
        return;

    case OP_LNOT:
        st_load(L, n->in0, ST_TYPE_I64);
        st_const_i64(L, 0);
        st_push(L, ST_CMP, ST_TYPE_I64, CC_EQ, 0);
        st_push(L, ST_CONV, ST_TYPE_I64, ST_C_I2L, 0);
        st_store(L, i, ST_TYPE_I64);
        return;

    case OP_ABS:
        st_load(L, n->in0, type);
        st_push(L, ST_UN, type, ST_U_ABS, 0);
        st_store(L, i, type);
        return;

    case OP_POPCNT: case OP_CTZ:
        st_load(L, n->in0, ST_TYPE_I64);
        st_push(L, ST_UN, ST_TYPE_I64, n->op == OP_POPCNT ? ST_U_POPCNT : ST_U_CTZ, 0);
        st_store(L, i, ST_TYPE_I64);
        return;

    case OP_SXTB: case OP_SXTH: case OP_SXTW:
    case OP_UXTB: case OP_UXTH: case OP_UXTW: {
        uint32_t bits = n->op == OP_SXTB || n->op == OP_UXTB ? 8 :
                        n->op == OP_SXTH || n->op == OP_UXTH ? 16 : 32;
        uint32_t shift = 64 - bits;
        uint8_t bin = (n->op == OP_SXTB || n->op == OP_SXTH || n->op == OP_SXTW)
                      ? ST_B_ASR : ST_B_LSR;
        st_load(L, n->in0, ST_TYPE_I64);
        st_const_i64(L, (int64_t)shift);
        st_push(L, ST_BIN, ST_TYPE_I64, ST_B_SHL, 0);
        st_const_i64(L, (int64_t)shift);
        st_push(L, ST_BIN, ST_TYPE_I64, bin, 0);
        st_store(L, i, ST_TYPE_I64);
        return;
    }

    case OP_CMP:
        st_load(L, n->in0, ST_TYPE_I64);
        st_load(L, n->in1, ST_TYPE_I64);
        st_push(L, ST_CMP, ST_TYPE_I64, cc, 0);
        st_push(L, ST_CONV, ST_TYPE_I64, ST_C_I2L, 0);
        st_store(L, i, ST_TYPE_I64);
        return;

    case OP_CMP_IMM:
        st_load(L, n->in0, ST_TYPE_I64);
        st_const_i64(L, n->imm);
        st_push(L, ST_CMP, ST_TYPE_I64, cc, 0);
        st_push(L, ST_CONV, ST_TYPE_I64, ST_C_I2L, 0);
        st_store(L, i, ST_TYPE_I64);
        return;

    case OP_DSP_ADD_SHL: case OP_DSP_ADD_ASR: {
        /* in0 + (in1 << aux) / in0 + (in1 >>s aux) */
        st_load(L, n->in0, ST_TYPE_I64);
        st_load(L, n->in1, ST_TYPE_I64);
        st_const_i64(L, n->aux & 63u);
        st_push(L, ST_BIN, ST_TYPE_I64, n->op == OP_DSP_ADD_SHL ? ST_B_SHL : ST_B_ASR, 0);
        st_push(L, ST_BIN, ST_TYPE_I64, ST_B_ADD, 0);
        st_store(L, i, ST_TYPE_I64);
        return;
    }

    case OP_DSP_MADD: case OP_DSP_MSUB: {
        /* in0 * in1 + in2, or in2 - in0 * in1 */
        if (n->op == OP_DSP_MSUB) st_load(L, n->in2, ST_TYPE_I64);
        st_load(L, n->in0, ST_TYPE_I64);
        st_load(L, n->in1, ST_TYPE_I64);
        st_push(L, ST_BIN, ST_TYPE_I64, ST_B_MUL, 0);
        if (n->op == OP_DSP_MADD) st_load(L, n->in2, ST_TYPE_I64);
        st_push(L, ST_BIN, ST_TYPE_I64, n->op == OP_DSP_MADD ? ST_B_ADD : ST_B_SUB, 0);
        st_store(L, i, ST_TYPE_I64);
        return;
    }

    case OP_DSP_FMADD: case OP_DSP_FMSUB: {
        if (n->op == OP_DSP_FMSUB) st_load(L, n->in2, type);
        st_load(L, n->in0, type);
        st_load(L, n->in1, type);
        st_push(L, ST_BIN, type, ST_B_MUL, 0);
        if (n->op == OP_DSP_FMADD) st_load(L, n->in2, type);
        st_push(L, ST_BIN, type, n->op == OP_DSP_FMADD ? ST_B_ADD : ST_B_SUB, 0);
        st_store(L, i, type);
        return;
    }

    case OP_MUX_TST1: {
        /* (in2 & 1) == 0 ? in0 : (in1 + aux) */
        uint32_t l_else = st_new_label(L), l_end = st_new_label(L);
        st_load(L, n->in2, ST_TYPE_I64);
        st_const_i64(L, 1);
        st_push(L, ST_BIN, ST_TYPE_I64, ST_B_AND, 0);
        st_push(L, ST_BRZ, ST_TYPE_VOID, (uint16_t)l_else, 0);
        st_load(L, n->in0, type);
        st_store(L, i, type);
        st_push(L, ST_JMP, ST_TYPE_VOID, (uint16_t)l_end, 0);
        st_push(L, ST_LABEL, ST_TYPE_VOID, (uint16_t)l_else, 0);
        st_load(L, n->in1, type);
        st_const_i64(L, n->aux);
        st_push(L, ST_BIN, ST_TYPE_I64, ST_B_ADD, 0);
        st_store(L, i, type);
        st_push(L, ST_LABEL, ST_TYPE_VOID, (uint16_t)l_end, 0);
        return;
    }

    case OP_SMULH: {
        st_load(L, n->in0, ST_TYPE_I64);
        st_load(L, n->in1, ST_TYPE_I64);
        st_push(L, ST_BIN, ST_TYPE_I64, ST_B_SMULH, 0);
        st_store(L, i, ST_TYPE_I64);
        return;
    }

    case OP_MULHI32: {
        st_load(L, n->in0, ST_TYPE_I64);
        st_const_i64(L, 0xFFFFFFFF);
        st_push(L, ST_BIN, ST_TYPE_I64, ST_B_AND, 0);
        st_load(L, n->in1, ST_TYPE_I64);
        st_const_i64(L, 0xFFFFFFFF);
        st_push(L, ST_BIN, ST_TYPE_I64, ST_B_AND, 0);
        st_push(L, ST_BIN, ST_TYPE_I64, ST_B_MULHI32, 0);
        st_store(L, i, ST_TYPE_I64);
        return;
    }

    case OP_MUX: {
        /* cond ? in0 : in1, with the destination local as the join. */
        uint32_t l_else = st_new_label(L), l_end = st_new_label(L);
        st_load(L, n->in2, ST_TYPE_I64);
        st_push(L, ST_BRZ, ST_TYPE_VOID, (uint16_t)l_else, 0);
        st_load(L, n->in0, type);
        st_store(L, i, type);
        st_push(L, ST_JMP, ST_TYPE_VOID, (uint16_t)l_end, 0);
        st_push(L, ST_LABEL, ST_TYPE_VOID, (uint16_t)l_else, 0);
        st_load(L, n->in1, type);
        st_store(L, i, type);
        st_push(L, ST_LABEL, ST_TYPE_VOID, (uint16_t)l_end, 0);
        return;
    }

    case OP_MUX_CMP_IMM: {
        uint32_t l_else = st_new_label(L), l_end = st_new_label(L);
        st_load(L, n->in2, ST_TYPE_I64);
        st_const_i64(L, n->imm);
        st_push(L, ST_BRCMP, ST_TYPE_I64, (uint16_t)l_else, cc);
        st_load(L, n->in0, type);
        st_store(L, i, type);
        st_push(L, ST_JMP, ST_TYPE_VOID, (uint16_t)l_end, 0);
        st_push(L, ST_LABEL, ST_TYPE_VOID, (uint16_t)l_else, 0);
        st_load(L, n->in1, type);
        st_store(L, i, type);
        st_push(L, ST_LABEL, ST_TYPE_VOID, (uint16_t)l_end, 0);
        return;
    }

    case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV: {
        uint8_t bin = (n->op == OP_FADD) ? ST_B_ADD :
                      (n->op == OP_FSUB) ? ST_B_SUB :
                      (n->op == OP_FMUL) ? ST_B_MUL : ST_B_DIV;
        st_load(L, n->in0, type);
        st_load(L, n->in1, type);
        st_push(L, ST_BIN, type, bin, 0);
        st_store(L, i, type);
        return;
    }

    case OP_FNEG: case OP_FABS: case OP_FSQRT: case OP_FFLOOR: {
        uint8_t un = (n->op == OP_FNEG) ? ST_U_NEG :
                     (n->op == OP_FABS) ? ST_U_ABS :
                     (n->op == OP_FSQRT) ? ST_U_SQRT : ST_U_FLOOR;
        st_load(L, n->in0, type);
        st_push(L, ST_UN, type, un, 0);
        st_store(L, i, type);
        return;
    }

    case OP_FMIN: case OP_FMAX:
        st_load(L, n->in0, type);
        st_load(L, n->in1, type);
        st_push(L, ST_UN, type, n->op == OP_FMIN ? ST_U_FMIN : ST_U_FMAX, 0);
        st_store(L, i, type);
        return;

    case OP_FCMP: {
        /* The compare node itself is integer-valued; the operands carry the
         * float width. */
        uint8_t ft = st_wire_type(&g_cf.nodes[n->in0]);
        st_load(L, n->in0, ft);
        st_load(L, n->in1, ft);
        st_push(L, ST_FCMP, ft, cc, 0);
        st_push(L, ST_CONV, ST_TYPE_I64, ST_C_I2L, 0);
        st_store(L, i, ST_TYPE_I64);
        return;
    }

    case OP_ITOF:
        st_load(L, n->in0, ST_TYPE_I64);
        st_push(L, ST_CONV, type, type == ST_TYPE_F32 ? ST_C_L2F : ST_C_L2D, 0);
        st_store(L, i, type);
        return;

    case OP_UTOF:
        st_load(L, n->in0, ST_TYPE_I64);
        st_push(L, ST_CONV, ST_TYPE_F64, ST_CONV_UTOF, 0);
        st_store(L, i, ST_TYPE_F64);
        return;

    case OP_FTOI: {
        uint8_t ft = st_wire_type(&g_cf.nodes[n->in0]);
        st_load(L, n->in0, ft);
        st_push(L, ST_CONV, ST_TYPE_I64, ft == ST_TYPE_F32 ? ST_C_F2L : ST_C_D2L, 0);
        st_store(L, i, ST_TYPE_I64);
        return;
    }

    case OP_FTOU: {
        uint8_t ft = st_wire_type(&g_cf.nodes[n->in0]);
        st_load(L, n->in0, ft);
        st_push(L, ST_CONV, ST_TYPE_I64, ST_CONV_FTOU, 0);
        st_store(L, i, ST_TYPE_I64);
        return;
    }

    case OP_F32_TO_F64:
        st_load(L, n->in0, ST_TYPE_F32);
        st_push(L, ST_CONV, ST_TYPE_F64, ST_C_F2D, 0);
        st_store(L, i, ST_TYPE_F64);
        return;

    case OP_F64_TO_F32:
        st_load(L, n->in0, ST_TYPE_F64);
        st_push(L, ST_CONV, ST_TYPE_F32, ST_C_D2F, 0);
        st_store(L, i, ST_TYPE_F32);
        return;

    case OP_FFLOP_RD: {
        uint8_t t = st_slot_type(L->core, (uint32_t)n->imm);
        st_push(L, ST_LOAD, t, (uint16_t)st_slot_local(L, (uint32_t)n->imm), 0);
        st_store(L, i, t);
        return;
    }

    case OP_FFLOP_WR: {
        uint8_t want = st_slot_type(L->core, (uint32_t)n->imm);
        uint8_t have = st_wire_type(&g_cf.nodes[n->in0]);
        if (want != have) {
            if (!L->failed) {
                snprintf(L->err, L->errlen,
                         "core '%s': flip-flop %d stores a type-%u wire into a type-%u slot",
                         L->core->name, n->imm, have, want);
                L->failed = true;
            }
            return;
        }
        st_load(L, n->in0, want);
        st_push(L, ST_STORE, want, (uint16_t)st_slot_local(L, (uint32_t)n->imm), 0);
        return;
    }

    case OP_GLOB_ADDR:
        st_const_i64(L, n->imm);
        st_store(L, i, ST_TYPE_I64);
        return;

    case OP_STR_ADDR:
        st_const_i64(L, (int64_t)st_string_base() + n->imm);
        st_store(L, i, ST_TYPE_I64);
        return;

    case OP_MEM_LD: {
        uint8_t kind = MEM_AUX_KIND(n->aux);
        st_address(L, n);
        st_push(L, ST_MEM_LD, st_mem_type(kind), kind, MEM_AUX_SCALE(n->aux));
        st_store(L, i, st_mem_type(kind));
        return;
    }

    case OP_MEM_ST: {
        uint8_t kind = MEM_AUX_KIND(n->aux);
        uint8_t vt = st_mem_type(kind);
        /* Value first, then address: the target helper ABI is (addr, value). */
        st_load(L, n->in2, vt);
        st_address(L, n);
        st_push(L, ST_MEM_ST, ST_TYPE_VOID, kind, 0);
        return;
    }

    case OP_LABEL:
        st_push(L, ST_LABEL, ST_TYPE_VOID, (uint16_t)st_net_label(L, (uint32_t)n->imm), 0);
        return;

    case OP_JMP:
        st_push(L, ST_JMP, ST_TYPE_VOID, (uint16_t)st_net_label(L, (uint32_t)n->imm), 0);
        return;

    case OP_BRZ:
        st_load(L, n->in0, ST_TYPE_I64);
        st_push(L, ST_BRZ, ST_TYPE_VOID, (uint16_t)st_net_label(L, (uint32_t)n->imm), 0);
        return;

    case OP_BRNZ:
        st_load(L, n->in0, ST_TYPE_I64);
        st_push(L, ST_BRZ, ST_TYPE_VOID, (uint16_t)st_net_label(L, (uint32_t)n->imm), 1);
        return;

    case OP_BR_CMP:
        st_load(L, n->in0, ST_TYPE_I64);
        st_load(L, n->in1, ST_TYPE_I64);
        st_push(L, ST_BRCMP, ST_TYPE_I64, (uint16_t)st_net_label(L, (uint32_t)n->imm), cc);
        return;

    case OP_BR_CMP_IMM:
        st_load(L, n->in0, ST_TYPE_I64);
        st_const_i64(L, (int16_t)n->next);
        st_push(L, ST_BRCMP, ST_TYPE_I64, (uint16_t)st_net_label(L, (uint32_t)n->imm), cc);
        return;

    case OP_BR_FCMP: {
        uint8_t ft = st_wire_type(&g_cf.nodes[n->in0]);
        st_load(L, n->in0, ft);
        st_load(L, n->in1, ft);
        st_push(L, ST_BRCMP, ft, (uint16_t)st_net_label(L, (uint32_t)n->imm), cc);
        return;
    }

    case OP_ARG: {
        uint32_t idx = n->aux & ~ARG_QUAD;
        if (idx >= ST_ARG_MAX) {
            st_fail(L, n, i);
            return;
        }
        L->arg_wire[idx] = n->in0;
        L->arg_type[idx] = st_wire_type(&g_cf.nodes[n->in0]);
        if (idx + 1 > L->nargs) L->nargs = idx + 1;
        return;
    }

    case OP_CORE_CALL: {
        uint32_t nargs = n->aux;
        bool ret_void = cf_core_returns_void((uint32_t)n->imm);
        for (uint32_t a = 0; a < nargs; a++) {
            if (!L->arg_wire[a]) {
                if (!L->failed) {
                    snprintf(L->err, L->errlen, "core '%s': call argument %u is missing",
                             L->core->name, a);
                    L->failed = true;
                }
                return;
            }
            st_load(L, L->arg_wire[a], 0);
            st_to_bits(L, L->arg_type[a]);
            L->arg_wire[a] = 0;
        }
        if (ret_void) {
            st_push(L, ST_CALL, ST_TYPE_VOID, (uint16_t)n->imm, nargs);
        } else {
            st_push(L, ST_CALL, type, (uint16_t)n->imm, nargs);
            st_from_bits(L, type);
            st_store(L, i, type);
        }
        L->nargs = 0;
        return;
    }

    case OP_CORE_TAIL: {
        uint32_t nargs = n->aux;
        bool ret_void = cf_core_returns_void((uint32_t)n->imm);
        for (uint32_t a = 0; a < nargs; a++) {
            if (!L->arg_wire[a]) {
                if (!L->failed) {
                    snprintf(L->err, L->errlen, "core '%s': tail-call argument %u is missing",
                             L->core->name, a);
                    L->failed = true;
                }
                return;
            }
            st_load(L, L->arg_wire[a], 0);
            st_to_bits(L, L->arg_type[a]);
            L->arg_wire[a] = 0;
        }
        if (ret_void) {
            st_push(L, ST_CALL, ST_TYPE_VOID, (uint16_t)n->imm, nargs);
            st_push(L, ST_RET_VOID, ST_TYPE_VOID, 0, 0);
        } else {
            st_push(L, ST_CALL, type, (uint16_t)n->imm, nargs);
            st_from_bits(L, type);
            st_push(L, ST_RET, ST_TYPE_I64, 0, 0);
        }
        L->nargs = 0;
        return;
    }

    case OP_RET:
        if (n->in0 == WIRE_NONE) {
            st_push(L, ST_RET_VOID, ST_TYPE_VOID, 0, 0);
        } else {
            uint8_t rt = st_wire_type(&g_cf.nodes[n->in0]);
            st_load(L, n->in0, rt);
            st_to_bits(L, rt);
            st_push(L, ST_RET, ST_TYPE_I64, 0, 0);
        }
        return;

    default:
        st_fail(L, n, i);
        return;
    }
}

bool st_lower_core(StProgram *p, const IPCore *core, char *err, size_t errlen) {
    Lower L = {0};
    L.p = p;
    L.core = core;
    L.start_node = core->start_node;
    L.err = err;
    L.errlen = errlen;

    st_prologue(&L);
    if (L.failed) return false;

    bool trace = getenv("CF_JVM_TRACE_NODES") != NULL;
    for (uint32_t i = core->start_node; i < core->end_node && !L.failed; i++) {
        if (trace) {
            const Node *n = &g_cf.nodes[i];
            fprintf(stderr, "  node w%u %s in=(%d,%d,%d) aux=%u imm=%d -> ir %u\n",
                    i, cf_op_name(n->op), n->in0, n->in1, n->in2, n->aux, n->imm, p->count);
        }
        L.node_index = i;
        st_lower_node(&L, i);
    }
    if (L.failed) return false;

    /* Fall off the end of the method body: implicit void return. */
    if (p->count == 0 || p->ins[p->count - 1].op != ST_RET) {
        const StIns *last = p->count ? &p->ins[p->count - 1] : NULL;
        if (!last || (last->op != ST_RET && last->op != ST_RET_VOID && last->op != ST_JMP))
            st_push(&L, ST_RET_VOID, ST_TYPE_VOID, 0, 0);
    }
    return !L.failed;
}
