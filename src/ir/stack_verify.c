/* ============================================================================
 * CFabric — Typed stack IR verifier
 *
 * Checks, in one linear pass:
 *   - operand-stack depth and per-instruction type requirements;
 *   - the block-boundary invariant (stack empty at labels, branches, returns);
 *   - local definite assignment and single-type lifetime;
 *   - branch targets resolve to a label in the same program;
 *   - call arity against the callee's declared parameter count;
 *   - the resulting max_stack / max_locals.
 *
 * The verifier is the source of truth for StackMapTable work later: its local
 * types and stack depths are exactly the frames a v50+ classfile needs.
 * ============================================================================ */
#include "stack_ir.h"

#include <stdlib.h>

typedef struct {
    uint8_t     t[64];
    uint32_t    n;
    StProgram  *p;
    const char *core;
    char       *err;
    size_t      errlen;
    bool        ok;
} V;

uint32_t cf_jvm_stack_type_width(uint8_t type) {
    return (type == ST_TYPE_I64 || type == ST_TYPE_F64) ? 2u : 1u;
}

static void v_fail(V *v, uint32_t index, const char *what) {
    if (!v->ok) return;
    snprintf(v->err, v->errlen, "core '%s': stack IR verify failed at ins %u: %s",
             v->core, index, what);
    v->ok = false;
}

static void v_push(V *v, uint8_t type, uint32_t index) {
    if (v->n >= 64) { v_fail(v, index, "operand stack overflow"); return; }
    v->t[v->n++] = type;
    if (v->n > v->p->max_stack) v->p->max_stack = (uint16_t)v->n;
}

static uint8_t v_pop(V *v, uint32_t index) {
    if (!v->n) { v_fail(v, index, "operand stack underflow"); return ST_TYPE_VOID; }
    return v->t[--v->n];
}

static bool v_expect(V *v, uint32_t index, uint8_t got, uint8_t want, const char *what) {
    if (got == want) return true;
    char msg[96];
    snprintf(msg, sizeof(msg), "%s: expected type %u, found %u", what, want, got);
    v_fail(v, index, msg);
    return false;
}

static void v_note_local(V *v, uint32_t index, uint16_t local, uint8_t type, bool write) {
    StProgram *p = v->p;
    if (local > ST_MAX_LOCALS) { v_fail(v, index, "local index out of range"); return; }
    uint32_t width = cf_jvm_stack_type_width(type);
    uint32_t end = (uint32_t)local + width;
    if (end > ST_MAX_LOCALS) { v_fail(v, index, "local extends past the slot limit"); return; }
    if (end > p->max_locals) p->max_locals = (uint16_t)end;

    if (!write) {
        if (!p->local_written[local]) {
            char msg[80];
            snprintf(msg, sizeof(msg), "load from uninitialized local %u", local);
            v_fail(v, index, msg);
            return;
        }
        if (p->local_type[local] != type) { v_fail(v, index, "local load type mismatch"); return; }
        return;
    }
    if (p->local_written[local] && p->local_type[local] != type) {
        /* Parameter slots arrive as raw 64-bit ABI values; the lowering's
         * prologue retypes FP slots once from bits to float/double. */
        bool abi_retype = local < 2u * p->num_params &&
                          p->local_type[local] == ST_TYPE_I64 &&
                          (type == ST_TYPE_F32 || type == ST_TYPE_F64);
        if (!abi_retype) {
            v_fail(v, index, "local store changes the local's type");
            return;
        }
    }
    p->local_written[local] = 1;
    p->local_type[local] = type;
    if (width == 2) {
        p->local_written[local + 1] = 1;
        p->local_type[local + 1] = ST_TYPE_VOID;   /* continuation marker */
    }
}

bool st_verify(StProgram *p, const IPCore *core, char *err, size_t errlen) {
    V v = { .p = p, .core = core->name, .err = err, .errlen = errlen, .ok = true };

    /* Parameters arrive as 64-bit values; the prologue retypes FP slots. */
    for (uint32_t i = 0; i < p->num_params; i++) {
        if (2u * i + 1 >= ST_MAX_LOCALS) break;
        p->local_written[2u * i] = 1;
        p->local_type[2u * i] = ST_TYPE_I64;
        p->local_written[2u * i + 1] = 1;
        p->local_type[2u * i + 1] = ST_TYPE_VOID;
        if (2u * i + 2 > p->max_locals) p->max_locals = (uint16_t)(2u * i + 2);
    }

    bool trace = getenv("CF_ST_TRACE") != NULL;
    for (uint32_t i = 0; i < p->count && v.ok; i++) {
        const StIns *in = &p->ins[i];
        if (trace) fprintf(stderr, "  %4u op=%u type=%u a=%u depth=%u\n", i, in->op, in->type, in->a, v.n);
        switch (in->op) {
        case ST_CONST:
            v_push(&v, in->type, i);
            break;

        case ST_LOAD:
            v_note_local(&v, i, in->a, in->type, false);
            v_push(&v, in->type, i);
            break;

        case ST_STORE: {
            uint8_t got = v_pop(&v, i);
            if (!v_expect(&v, i, got, in->type, "store")) break;
            v_note_local(&v, i, in->a, in->type, true);
            break;
        }

        case ST_POP:
            v_pop(&v, i);
            break;

        case ST_DUP: {
            if (!v.n) { v_fail(&v, i, "dup on an empty stack"); break; }
            v_push(&v, v.t[v.n - 1], i);
            break;
        }

        case ST_BIN: {
            uint8_t b = v_pop(&v, i);
            uint8_t a = v_pop(&v, i);
            if (!v_expect(&v, i, a, in->type, "binary lhs")) break;
            if (!v_expect(&v, i, b, in->type, "binary rhs")) break;
            v_push(&v, in->type, i);
            break;
        }

        case ST_UN: {
            uint8_t a = v_pop(&v, i);
            v_expect(&v, i, a, in->type, "unary operand");
            v_push(&v, in->type, i);
            break;
        }

        case ST_CONV: {
            uint8_t from = (uint8_t)(in->a >> 8), to = (uint8_t)(in->a & 0xFF);
            if (in->a == ST_CONV_UTOF) { from = ST_TYPE_I64; to = ST_TYPE_F64; }
            else if (in->a == ST_CONV_FTOU) { from = ST_TYPE_F64; to = ST_TYPE_I64; }
            else if (in->a == ST_CONV_BITS_FROM_D) { from = ST_TYPE_F64; to = ST_TYPE_I64; }
            else if (in->a == ST_CONV_BITS_TO_D) { from = ST_TYPE_I64; to = ST_TYPE_F64; }
            else if (in->a == ST_CONV_BITS_FROM_F) { from = ST_TYPE_F32; to = ST_TYPE_I64; }
            else if (in->a == ST_CONV_BITS_TO_F) { from = ST_TYPE_I64; to = ST_TYPE_F32; }
            uint8_t a = v_pop(&v, i);
            v_expect(&v, i, a, from, "conversion operand");
            v_push(&v, to, i);
            break;
        }

        case ST_CMP: {
            uint8_t b = v_pop(&v, i);
            uint8_t a = v_pop(&v, i);
            if (!v_expect(&v, i, a, in->type, "compare lhs")) break;
            if (!v_expect(&v, i, b, in->type, "compare rhs")) break;
            v_push(&v, ST_TYPE_I32, i);
            break;
        }

        case ST_FCMP: {
            uint8_t b = v_pop(&v, i);
            uint8_t a = v_pop(&v, i);
            v_expect(&v, i, a, in->type, "float compare lhs");
            v_expect(&v, i, b, in->type, "float compare rhs");
            v_push(&v, ST_TYPE_I32, i);
            break;
        }

        case ST_LABEL:
            if (v.n) { v_fail(&v, i, "operand stack is not empty at a label"); break; }
            if (p->label_seen[in->a] & 1u) v_fail(&v, i, "duplicate label definition");
            p->label_seen[in->a] |= 1u;
            break;

        case ST_JMP:
            if (v.n) { v_fail(&v, i, "operand stack is not empty at a jump"); break; }
            p->label_seen[in->a] |= 2u;
            break;

        case ST_BRZ: {
            uint8_t a = v_pop(&v, i);
            v_expect(&v, i, a, ST_TYPE_I64, "branch condition");
            if (v.n) { v_fail(&v, i, "operand stack is not empty at a branch"); break; }
            p->label_seen[in->a] |= 2u;
            break;
        }

        case ST_BRCMP: {
            uint8_t b = v_pop(&v, i);
            uint8_t a = v_pop(&v, i);
            v_expect(&v, i, a, in->type, "branch lhs");
            v_expect(&v, i, b, in->type, "branch rhs");
            if (v.n) { v_fail(&v, i, "operand stack is not empty at a branch"); break; }
            p->label_seen[in->a] |= 2u;
            break;
        }

        case ST_CALL: {
            uint32_t argc = in->b;
            if (in->a < g_cf.core_count && g_cf.cores[in->a].num_params != argc)
                v_fail(&v, i, "call arity does not match the callee's parameters");
            for (uint32_t k = 0; k < argc; k++) {
                uint8_t a = v_pop(&v, i);
                v_expect(&v, i, a, ST_TYPE_I64, "call argument");
            }
            if (in->type != ST_TYPE_VOID) v_push(&v, in->type, i);
            break;
        }

        case ST_RET: {
            uint8_t a = v_pop(&v, i);
            v_expect(&v, i, a, in->type, "return value");
            if (v.n) v_fail(&v, i, "operand stack is not empty at a return");
            break;
        }

        case ST_RET_VOID:
            if (v.n) v_fail(&v, i, "operand stack is not empty at a return");
            break;

        case ST_SHL_IMM:
        case ST_ASR_IMM:
        case ST_LSR_IMM: {
            uint8_t a = v_pop(&v, i);
            v_expect(&v, i, a, ST_TYPE_I64, "immediate shift operand");
            v_push(&v, ST_TYPE_I64, i);
            break;
        }

        case ST_ARR_BASE:
            v_push(&v, ST_TYPE_REF, i);
            break;

        case ST_ARR_LD: {
            uint8_t idx = v_pop(&v, i);
            v_expect(&v, i, idx, ST_TYPE_I32, "array index");
            uint8_t ref = v_pop(&v, i);
            v_expect(&v, i, ref, ST_TYPE_REF, "array reference");
            v_push(&v, in->type, i);
            break;
        }

        case ST_ARR_ST: {
            uint8_t val = v_pop(&v, i);
            uint8_t want = in->b == MEM_F32 ? ST_TYPE_F32 :
                           in->b == MEM_F64 ? ST_TYPE_F64 : ST_TYPE_I64;
            v_expect(&v, i, val, want, "array store value");
            uint8_t idx = v_pop(&v, i);
            v_expect(&v, i, idx, ST_TYPE_I32, "array index");
            uint8_t ref = v_pop(&v, i);
            v_expect(&v, i, ref, ST_TYPE_REF, "array reference");
            break;
        }

        case ST_MEM_LD: {
            uint8_t addr = v_pop(&v, i);
            v_expect(&v, i, addr, ST_TYPE_I64, "load address");
            v_push(&v, in->type, i);
            break;
        }

        case ST_MEM_ST: {
            uint8_t addr = v_pop(&v, i);
            v_expect(&v, i, addr, ST_TYPE_I64, "store address");
            uint8_t val = v_pop(&v, i);
            uint8_t want = in->a == MEM_F32 ? ST_TYPE_F32 :
                           in->a == MEM_F64 ? ST_TYPE_F64 : ST_TYPE_I64;
            v_expect(&v, i, val, want, "store value");
            break;
        }

        default:
            v_fail(&v, i, "unknown stack IR opcode");
            break;
        }
    }

    if (v.ok && v.n) v_fail(&v, p->count, "operand stack is not empty at the end of the program");

    /* Every branch target must be a label in this program. */
    for (uint32_t l = 0; v.ok && l < p->label_count; l++) {
        if ((p->label_seen[l] & 2u) && !(p->label_seen[l] & 1u)) {
            char msg[64];
            snprintf(msg, sizeof(msg), "label %u is a target but has no definition", l);
            v_fail(&v, 0, msg);
        }
    }
    p->verified = v.ok;
    return v.ok;
}
