/* ============================================================================
 * CFabric — Typed stack IR verifier
 *
 * Two passes:
 *
 *   1. A linear pass over the instruction list checks operand-stack depth and
 *      per-instruction types, the block-boundary invariant (stack empty at
 *      labels, branches and returns), branch-target resolution, call arity,
 *      the per-slot single-type lifetime and the resulting max_stack /
 *      max_locals.
 *
 *   2. A block-level fixpoint over the CFG computes the local-type state at
 *      every basic block (labels are block starts), joins conflicting paths to
 *      `top`, and checks every local load against the *join* state instead of
 *      the linear one.  The resulting per-label and per-split-point vectors
 *      are deduplicated into the frame table a JVM StackMapTable is built
 *      from.
 *
 * The frame table is the source of truth for the classfile emitter: it is the
 * exact local state the JVM type checker reconstructs, so a lowering bug turns
 * into a compiler diagnostic instead of a VerifyError at run time.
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

/* Post-instruction operand-stack depth, filled by the linear pass.  A depth of
 * zero marks a point where a method may be split and where an internal branch
 * target can be described by a locals-only frame. */
static uint16_t s_depth[ST_MAX_INS];

uint16_t st_depth_at(uint32_t i) {
    return i < ST_MAX_INS ? s_depth[i] : 0;
}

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

/* --- Frame table ---------------------------------------------------------- */

void st_frames_free(StProgram *p) {
    for (uint32_t i = 0; i < p->frame_count; i++) free(p->frames[i].types);
    free(p->frames);
    p->frames = NULL;
    p->frame_count = 0;
    p->frame_cap = 0;
}

static uint16_t v_frame_static(StProgram *p, const uint8_t *types, uint32_t len) {
    for (uint32_t i = 0; i < p->frame_count; i++)
        if (memcmp(p->frames[i].types, types, len) == 0) return (uint16_t)i;
    if (p->frame_count >= 60000) return ST_NO_FRAME;
    if (p->frame_count == p->frame_cap) {
        uint32_t cap = p->frame_cap ? p->frame_cap * 2 : 16;
        StFrame *f = realloc(p->frames, cap * sizeof(*f));
        if (!f) return ST_NO_FRAME;
        p->frames = f;
        p->frame_cap = cap;
    }
    uint8_t *copy = malloc(len ? len : 1);
    if (!copy) return ST_NO_FRAME;
    memcpy(copy, types, len);
    p->frames[p->frame_count].types = copy;
    return (uint16_t)p->frame_count++;
}

/* --- Pass 1: linear stack pass -------------------------------------------- */

static bool v_linear(V *v) {
    StProgram *p = v->p;

    /* Parameters arrive as 64-bit values; the lowering's prologue retypes FP
     * slots. */
    for (uint32_t i = 0; i < p->num_params; i++) {
        if (2u * i + 1 >= ST_MAX_LOCALS) break;
        p->local_written[2u * i] = 1;
        p->local_type[2u * i] = ST_TYPE_I64;
        p->local_written[2u * i + 1] = 1;
        p->local_type[2u * i + 1] = ST_TYPE_VOID;
        if (2u * i + 2 > p->max_locals) p->max_locals = (uint16_t)(2u * i + 2);
    }

    /* The lowered vararg-area cell is written by ST_VA_AREA, which is an
     * emitter primitive with no explicit IR store of its own. */
    if (p->va_tmp >= 0 && (uint32_t)p->va_tmp + 1 < ST_MAX_LOCALS) {
        p->local_written[p->va_tmp] = 1;
        p->local_type[p->va_tmp] = ST_TYPE_I64;
        p->local_written[p->va_tmp + 1] = 1;
        p->local_type[p->va_tmp + 1] = ST_TYPE_VOID;
        if ((uint32_t)p->va_tmp + 2 > p->max_locals)
            p->max_locals = (uint16_t)(p->va_tmp + 2);
    }

    bool trace = getenv("CF_ST_TRACE") != NULL;
    for (uint32_t i = 0; i < p->count && v->ok; i++) {
        const StIns *in = &p->ins[i];
        if (trace) fprintf(stderr, "  %4u op=%u type=%u a=%u depth=%u\n", i, in->op, in->type, in->a, v->n);
        switch (in->op) {
        case ST_CONST:
            v_push(v, in->type, i);
            break;

        case ST_LOAD:
            v_note_local(v, i, in->a, in->type, false);
            v_push(v, in->type, i);
            break;

        case ST_STORE: {
            uint8_t got = v_pop(v, i);
            if (!v_expect(v, i, got, in->type, "store")) break;
            v_note_local(v, i, in->a, in->type, true);
            break;
        }

        case ST_POP:
            v_pop(v, i);
            break;

        case ST_DUP: {
            if (!v->n) { v_fail(v, i, "dup on an empty stack"); break; }
            v_push(v, v->t[v->n - 1], i);
            break;
        }

        case ST_BIN: {
            uint8_t b = v_pop(v, i);
            uint8_t a = v_pop(v, i);
            if (!v_expect(v, i, a, in->type, "binary lhs")) break;
            if (!v_expect(v, i, b, in->type, "binary rhs")) break;
            v_push(v, in->type, i);
            break;
        }

        case ST_UN: {
            uint8_t a = v_pop(v, i);
            v_expect(v, i, a, in->type, "unary operand");
            v_push(v, in->type, i);
            break;
        }

        case ST_CONV: {
            uint8_t from = (uint8_t)(in->a >> 8), to = (uint8_t)(in->a & 0xFF);
            if (in->a == ST_CONV_UTOF) { from = ST_TYPE_I64; to = ST_TYPE_F64; }
            else if (in->a == ST_CONV_FTOU) { from = ST_TYPE_F64; to = ST_TYPE_I64; }
            else if (in->a == ST_CONV_UTOF_F) { from = ST_TYPE_I64; to = ST_TYPE_F32; }
            else if (in->a == ST_CONV_BITS_FROM_D) { from = ST_TYPE_F64; to = ST_TYPE_I64; }
            else if (in->a == ST_CONV_BITS_TO_D) { from = ST_TYPE_I64; to = ST_TYPE_F64; }
            else if (in->a == ST_CONV_BITS_FROM_F) { from = ST_TYPE_F32; to = ST_TYPE_I64; }
            else if (in->a == ST_CONV_BITS_TO_F) { from = ST_TYPE_I64; to = ST_TYPE_F32; }
            uint8_t a = v_pop(v, i);
            v_expect(v, i, a, from, "conversion operand");
            v_push(v, to, i);
            break;
        }

        case ST_CMP: {
            uint8_t b = v_pop(v, i);
            uint8_t a = v_pop(v, i);
            if (!v_expect(v, i, a, in->type, "compare lhs")) break;
            if (!v_expect(v, i, b, in->type, "compare rhs")) break;
            v_push(v, ST_TYPE_I32, i);
            break;
        }

        case ST_FCMP: {
            uint8_t b = v_pop(v, i);
            uint8_t a = v_pop(v, i);
            v_expect(v, i, a, in->type, "float compare lhs");
            v_expect(v, i, b, in->type, "float compare rhs");
            v_push(v, ST_TYPE_I32, i);
            break;
        }

        case ST_LABEL:
            if (v->n) { v_fail(v, i, "operand stack is not empty at a label"); break; }
            if (p->label_seen[in->a] & 1u) v_fail(v, i, "duplicate label definition");
            p->label_seen[in->a] |= 1u;
            break;

        case ST_JMP:
            if (v->n) { v_fail(v, i, "operand stack is not empty at a jump"); break; }
            p->label_seen[in->a] |= 2u;
            break;

        case ST_BRZ: {
            uint8_t a = v_pop(v, i);
            v_expect(v, i, a, ST_TYPE_I64, "branch condition");
            if (v->n) { v_fail(v, i, "operand stack is not empty at a branch"); break; }
            p->label_seen[in->a] |= 2u;
            break;
        }

        case ST_BRCMP: {
            uint8_t b = v_pop(v, i);
            uint8_t a = v_pop(v, i);
            v_expect(v, i, a, in->type, "branch lhs");
            v_expect(v, i, b, in->type, "branch rhs");
            if (v->n) { v_fail(v, i, "operand stack is not empty at a branch"); break; }
            p->label_seen[in->a] |= 2u;
            break;
        }

        case ST_CALL: {
            uint32_t argc = in->b;
            if (in->a < g_cf.core_count) {
                const IPCore *cal = &g_cf.cores[in->a];
                uint32_t want = cal->num_params + (cal->is_variadic ? 1u : 0u);
                if (want != argc)
                    v_fail(v, i, "call arity does not match the callee's parameters");
            }
            for (uint32_t k = 0; k < argc; k++) {
                uint8_t a = v_pop(v, i);
                v_expect(v, i, a, ST_TYPE_I64, "call argument");
            }
            if (in->type != ST_TYPE_VOID) v_push(v, in->type, i);
            break;
        }

        case ST_RET: {
            uint8_t a = v_pop(v, i);
            v_expect(v, i, a, in->type, "return value");
            if (v->n) v_fail(v, i, "operand stack is not empty at a return");
            break;
        }

        case ST_RET_VOID:
            if (v->n) v_fail(v, i, "operand stack is not empty at a return");
            break;

        case ST_SHL_IMM:
        case ST_ASR_IMM:
        case ST_LSR_IMM: {
            uint8_t a = v_pop(v, i);
            v_expect(v, i, a, ST_TYPE_I64, "immediate shift operand");
            v_push(v, ST_TYPE_I64, i);
            break;
        }

        case ST_ARR_BASE:
            v_push(v, ST_TYPE_REF, i);
            break;

        case ST_ARR_LD: {
            uint8_t idx = v_pop(v, i);
            v_expect(v, i, idx, ST_TYPE_I32, "array index");
            uint8_t ref = v_pop(v, i);
            v_expect(v, i, ref, ST_TYPE_REF, "array reference");
            v_push(v, in->type, i);
            break;
        }

        case ST_FRAME_ADDR:
            v_push(v, ST_TYPE_I64, i);
            break;

        case ST_CALL_IND: {
            /* args first (deepest), then the callee id */
            for (uint32_t k = 0; k < in->b; k++)
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "indirect call argument");
            v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "indirect callee");
            v_push(v, ST_TYPE_I64, i);
            break;
        }

        case ST_VA_AREA: {
            for (uint32_t k = 0; k < in->b; k++)
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "variadic call argument");
            break;
        }

        case ST_VA_LEAVE:
            break;

        case ST_VA_BASE:
            v_push(v, ST_TYPE_I64, i);
            break;

        case ST_LABEL_ADDR:
            if ((uint32_t)in->a >= ST_MAX_LABELS) {
                v_fail(v, i, "label address out of range");
                break;
            }
            v_push(v, ST_TYPE_I64, i);
            break;

        case ST_JMP_IND:
            v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "computed goto address");
            if (v->n) { v_fail(v, i, "operand stack is not empty at a branch"); break; }
            if (p->addr_max == 0) {
                v_fail(v, i, "computed goto without a label whose address is taken in this function");
                break;
            }
            /* Every address-taken label is an implicit target. */
            for (uint32_t a = 0; a < p->label_count && a < p->addr_max; a++)
                if (p->label_addr[a]) p->label_seen[a] |= 2u;
            break;

        case ST_ALLOCA:
            v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "alloca size");
            v_push(v, ST_TYPE_I64, i);
            break;

        case ST_ARR_ST: {
            uint8_t val = v_pop(v, i);
            uint8_t want = in->b == MEM_F32 ? ST_TYPE_F32 :
                           in->b == MEM_F64 ? ST_TYPE_F64 : ST_TYPE_I64;
            v_expect(v, i, val, want, "array store value");
            uint8_t idx = v_pop(v, i);
            v_expect(v, i, idx, ST_TYPE_I32, "array index");
            uint8_t ref = v_pop(v, i);
            v_expect(v, i, ref, ST_TYPE_REF, "array reference");
            break;
        }

        case ST_MEM_LD: {
            uint8_t addr = v_pop(v, i);
            v_expect(v, i, addr, ST_TYPE_I64, "load address");
            v_push(v, in->type, i);
            break;
        }

        case ST_INVOKE: {
            uint8_t a = in->type;
            switch (in->a) {
            case ST_LIB_PRINT_BYTES:
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "printf length");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "printf offset");
                break;
            case ST_LIB_PRINT_ONE:
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "printf bits");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "printf format length");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "printf format offset");
                break;
            case ST_LIB_PRINT_DOUBLE:
                v_expect(v, i, v_pop(v, i), ST_TYPE_F64, "printf double");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "printf format length");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "printf format offset");
                break;
            case ST_LIB_MEMCPY:
            case ST_LIB_MEMSET:
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "libc length");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "libc value/source");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "libc destination");
                break;
            case ST_LIB_STRCMP:
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "strcmp rhs");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "strcmp lhs");
                v_push(v, ST_TYPE_I64, i);
                break;
            case ST_LIB_STRLEN:
            case ST_LIB_MALLOC:
            case ST_LIB_ATOI:
            case ST_LIB_GETENV:
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "libc argument");
                v_push(v, ST_TYPE_I64, i);
                break;
            case ST_LIB_PRINT_F64_FIX:
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "printf precision");
                v_expect(v, i, v_pop(v, i), ST_TYPE_F64, "printf double");
                break;
            case ST_LIB_SIN:
            case ST_LIB_COS:
                v_expect(v, i, v_pop(v, i), ST_TYPE_F64, "math argument");
                v_push(v, ST_TYPE_F64, i);
                break;
            case ST_LIB_STRTOL:
            case ST_LIB_STRTOUL:
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "strtol base");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "strtol end pointer");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "strtol string");
                v_push(v, ST_TYPE_I64, i);
                break;
            case ST_LIB_STRTOD:
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "strtod end pointer");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "strtod string");
                v_push(v, ST_TYPE_F64, i);
                break;
            case ST_LIB_STRTOF:
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "strtof end pointer");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "strtof string");
                v_push(v, ST_TYPE_F32, i);
                break;
            case ST_LIB_MEMCHR:
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "memchr length");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "memchr byte");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "memchr string");
                v_push(v, ST_TYPE_I64, i);
                break;
            case ST_LIB_STRCSPN:
            case ST_LIB_STRSPN:
            case ST_LIB_STRPBRK:
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "strspan set");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "strspan string");
                v_push(v, ST_TYPE_I64, i);
                break;
            case ST_LIB_STRNCAT:
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "strncat length");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "strncat source");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "strncat destination");
                break;
            case ST_LIB_SN_BEGIN:
                break;
            case ST_LIB_SN_END:
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "snprintf size");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "snprintf buffer");
                v_push(v, ST_TYPE_I64, i);
                break;
            case ST_LIB_QSORT:
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "qsort comparator");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "qsort element size");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "qsort count");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "qsort base");
                break;
            case ST_LIB_VSNPRINTF:
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "vsnprintf cursor");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "vsnprintf format");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "vsnprintf size");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "vsnprintf buffer");
                v_push(v, ST_TYPE_I64, i);
                break;
            case ST_LIB_PRINT_INT_FMT:
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "printf upper");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "printf signed");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "printf hasPrec");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "printf precision");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "printf width");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "printf flags");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "printf base");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "printf value");
                break;
            case ST_LIB_PRINT_FLOAT:
                v_expect(v, i, v_pop(v, i), ST_TYPE_F64, "printf double");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "printf round flag");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "printf keep-zero flag");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "printf precision");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "printf format length");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "printf format");
                break;
            case ST_LIB_PRINTF_RT:
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "printf argument area");
                v_push(v, ST_TYPE_I64, i);      /* the printed length */
                break;
            case ST_LIB_SNPRINTF_RT:
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "snprintf argument area");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "snprintf format slot");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "snprintf size");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "snprintf buffer");
                v_push(v, ST_TYPE_I64, i);
                break;
            case ST_LIB_PRINT_STR:
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "printf value");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "printf kind");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "printf format length");
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "printf format");
                break;
            case ST_LIB_FREE:
            case ST_LIB_PRINT_CSTR:
            case ST_LIB_PRINT_I64:
            case ST_LIB_PRINT_U64:
            case ST_LIB_PUTCHAR:
            case ST_LIB_PUTS:
            case ST_LIB_EXIT:
                v_expect(v, i, v_pop(v, i), ST_TYPE_I64, "libc argument");
                break;
            default:
                v_fail(v, i, "unknown libc helper");
                break;
            }
            (void)a;
            break;
        }

        case ST_MEM_ST: {
            uint8_t addr = v_pop(v, i);
            v_expect(v, i, addr, ST_TYPE_I64, "store address");
            uint8_t val = v_pop(v, i);
            uint8_t want = in->a == MEM_F32 ? ST_TYPE_F32 :
                           in->a == MEM_F64 ? ST_TYPE_F64 : ST_TYPE_I64;
            v_expect(v, i, val, want, "store value");
            break;
        }

        default:
            v_fail(v, i, "unknown stack IR opcode");
            break;
        }
        s_depth[i] = (uint16_t)v->n;
    }

    if (v->ok && v->n) v_fail(v, p->count, "operand stack is not empty at the end of the program");

    /* Every branch target must be a label in this program. */
    for (uint32_t l = 0; v->ok && l < p->label_count; l++) {
        if ((p->label_seen[l] & 2u) && !(p->label_seen[l] & 1u)) {
            char msg[64];
            snprintf(msg, sizeof(msg), "label %u is a target but has no definition", l);
            v_fail(v, 0, msg);
        }
    }
    return v->ok;
}

/* --- Pass 2: CFG local dataflow + frames ---------------------------------- */

typedef struct {
    uint32_t start;
    uint32_t end;
    uint8_t *in;        /* max_locals entries */
    bool     reached;
} VBlock;

/* Successor propagation with a `top` join. */
static void v_prop(VBlock *blocks, uint32_t dst, const uint8_t *state,
                   uint32_t nloc, uint32_t *queue, uint32_t *qtail, bool *queued) {
    if (!blocks[dst].reached) {
        memcpy(blocks[dst].in, state, nloc);
        blocks[dst].reached = true;
    } else {
        bool changed = false;
        for (uint32_t k = 0; k < nloc; k++) {
            uint8_t t = (blocks[dst].in[k] == state[k]) ? state[k] : ST_TYPE_VOID;
            if (t != blocks[dst].in[k]) { blocks[dst].in[k] = t; changed = true; }
        }
        if (!changed) return;
    }
    if (!queued[dst]) {
        queue[(*qtail)++] = dst;
        queued[dst] = true;
    }
}

static bool v_frames(V *v) {
    StProgram *p = v->p;
    uint32_t nloc = p->max_locals ? p->max_locals : 1;

    /* Label id -> instruction index. */
    uint32_t *label_ins = malloc((p->label_count ? p->label_count : 1) * sizeof(uint32_t));
    uint32_t *label_block = malloc((p->label_count ? p->label_count : 1) * sizeof(uint32_t));
    uint32_t *starts = malloc(((size_t)p->label_count + 1) * sizeof(uint32_t));
    uint8_t *init = calloc(nloc, 1);
    if (!label_ins || !label_block || !starts || !init) {
        free(label_ins); free(label_block); free(starts); free(init);
        v_fail(v, 0, "out of memory while computing stack map frames");
        return false;
    }
    for (uint32_t l = 0; l < p->label_count; l++) { label_ins[l] = 0xFFFFFFFFu; label_block[l] = 0; }
    for (uint32_t i = 0; i < p->count; i++)
        if (p->ins[i].op == ST_LABEL) label_ins[p->ins[i].a] = i;

    /* Block starts: instruction 0 plus every label. */
    uint32_t nb = 0;
    starts[nb++] = 0;
    for (uint32_t i = 0; i < p->count; i++) {
        if (p->ins[i].op != ST_LABEL) continue;
        uint32_t a = p->ins[i].a;
        if (i != 0) {
            starts[nb] = i;
            label_block[a] = nb;
            nb++;
        } else {
            label_block[a] = 0;
        }
    }

    VBlock *blocks = calloc(nb, sizeof(*blocks));
    uint32_t *queue = malloc(((size_t)nb + 1) * sizeof(uint32_t));
    bool *queued = calloc(nb, 1);
    uint8_t *cur = malloc(nloc);
    if (!blocks || !queue || !queued || !cur) {
        free(label_ins); free(label_block); free(starts); free(init);
        free(blocks); free(queue); free(queued); free(cur);
        v_fail(v, 0, "out of memory while computing stack map frames");
        return false;
    }
    for (uint32_t b = 0; b < nb; b++) {
        blocks[b].start = starts[b];
        blocks[b].end = (b + 1 < nb) ? starts[b + 1] : p->count;
        blocks[b].in = calloc(nloc, 1);
        if (!blocks[b].in) { v_fail(v, 0, "out of memory while computing stack map frames"); goto out_fail; }
    }

    /* Entry state: ABI parameters plus the locals the emitter zeroes. */
    for (uint32_t i = 0; i < p->num_params; i++)
        if (2u * i + 1 < nloc) init[2u * i] = ST_TYPE_I64;
    for (uint32_t s = 0; s < nloc; s++)
        if (p->local_init[s] && p->local_type[s] != ST_TYPE_VOID) init[s] = p->local_type[s];
    if (p->frame_local >= 0 && (uint32_t)p->frame_local + 1 < nloc) {
        init[p->frame_local] = ST_TYPE_I64;
        init[p->frame_local + 1] = ST_TYPE_VOID;
    }
    if (p->atomic_tmp >= 0) {
        for (uint32_t k = 0; k < 4 && (uint32_t)p->atomic_tmp + k < nloc; k += 2) {
            init[p->atomic_tmp + k] = ST_TYPE_I64;
            if ((uint32_t)p->atomic_tmp + k + 1 < nloc)
                init[p->atomic_tmp + k + 1] = ST_TYPE_VOID;
        }
    }
    if (p->va_tmp >= 0) {
        for (uint32_t k = 0; k < 2 && (uint32_t)p->va_tmp + k < nloc; k += 2) {
            init[p->va_tmp + k] = ST_TYPE_I64;
            if ((uint32_t)p->va_tmp + k + 1 < nloc)
                init[p->va_tmp + k + 1] = ST_TYPE_VOID;
        }
    }
    if (p->ind_scratch >= 0) {
        for (uint32_t k = 0; k < p->ind_slots && (uint32_t)p->ind_scratch + k < nloc; k += 2) {
            init[p->ind_scratch + k] = ST_TYPE_I64;
            if ((uint32_t)p->ind_scratch + k + 1 < nloc)
                init[p->ind_scratch + k + 1] = ST_TYPE_VOID;
        }
    }

    if (getenv("CF_ST_TRACE")) {
        fprintf(stderr, "  [frames] nloc=%u ind=%d/%u init:", nloc, p->ind_scratch,
                p->ind_slots);
        for (uint32_t k = 0; k < nloc; k++) fprintf(stderr, " %u", init[k]);
        fprintf(stderr, "\n");
    }
    uint32_t qhead = 0, qtail = 0;
    memcpy(blocks[0].in, init, nloc);
    blocks[0].reached = true;
    p->frame_entry = v_frame_static(p, init, nloc);
    if (p->frame_entry == ST_NO_FRAME) {
        v_fail(v, 0, "too many distinct stack map frames");
        goto out_fail;
    }
    queue[qtail++] = 0;
    queued[0] = true;

    while (qhead < qtail && v->ok) {
        uint32_t b = queue[qhead++];
        queued[b] = false;
        memcpy(cur, blocks[b].in, nloc);
        bool terminated = false;

        for (uint32_t i = blocks[b].start; i < blocks[b].end; i++) {
            const StIns *in = &p->ins[i];
            if (in->op == ST_LOAD) {
                if (cur[in->a] != in->type) {
                    char msg[96];
                    snprintf(msg, sizeof(msg),
                             "local %u is %s here (joined state), but loaded as type %u",
                             in->a, cur[in->a] == ST_TYPE_VOID ? "undefined" : "another type",
                             in->type);
                    v_fail(v, i, msg);
                    break;
                }
            } else if (in->op == ST_STORE) {
                cur[in->a] = in->type;
                if (cf_jvm_stack_type_width(in->type) == 2 && (uint32_t)in->a + 1 < nloc)
                    cur[in->a + 1] = ST_TYPE_VOID;
            }

            /* A depth-0 point is a legal split point and the state an internal
             * branch target starts from.  Labels have their own frame. */
            if ((s_depth[i] == 0 || in->op == ST_CMP || in->op == ST_FCMP ||
                 in->op == ST_CALL_IND) &&
                in->op != ST_LABEL) {
                uint16_t id = v_frame_static(p, cur, nloc);
                if (id == ST_NO_FRAME) { v_fail(v, i, "too many distinct stack map frames"); break; }
                p->frame_at[i] = id;
            }

            switch (in->op) {
            case ST_JMP:
                v_prop(blocks, label_block[in->a], cur, nloc, queue, &qtail, queued);
                terminated = true;
                break;
            case ST_BRZ:
            case ST_BRCMP:
                v_prop(blocks, label_block[in->a], cur, nloc, queue, &qtail, queued);
                break;
            case ST_JMP_IND: {
                /* One edge per address-taken label: the target is only known
                 * at run time, so every such label must accept this state. */
                bool bad = false;
                for (uint32_t a = 0; a < p->label_count && a < p->addr_max; a++) {
                    if (!p->label_addr[a]) continue;
                    if (label_ins[a] == 0xFFFFFFFFu) {
                        v_fail(v, i, "computed goto names an undefined label");
                        bad = true;
                        break;
                    }
                    v_prop(blocks, label_block[a], cur, nloc, queue, &qtail, queued);
                }
                terminated = !bad;
                break;
            }
            case ST_RET:
            case ST_RET_VOID:
                terminated = true;
                break;
            default:
                break;
            }
            if (terminated) {
                if (i + 1 != blocks[b].end)
                    v_fail(v, i + 1, "unreachable code after a terminator");
                break;
            }
        }

        if (!v->ok) break;
        if (!terminated) {
            if (blocks[b].end >= p->count) {
                v_fail(v, p->count, "control falls off the end of the program");
                break;
            }
            v_prop(blocks, b + 1, cur, nloc, queue, &qtail, queued);
        }
    }

    /* Labels must be reachable: an unreachable block would still need a frame
     * that no path can justify. */
    for (uint32_t b = 0; v->ok && b < nb; b++) {
        if (blocks[b].reached) continue;
        v_fail(v, blocks[b].start, "unreachable code (no path reaches this block)");
    }

    /* Publish the label frames. */
    for (uint32_t a = 0; v->ok && a < p->label_count; a++) {
        if (label_ins[a] == 0xFFFFFFFFu) continue;
        uint32_t b = label_block[a];
        if (!blocks[b].reached) continue;
        uint16_t id = v_frame_static(p, blocks[b].in, nloc);
        if (id == ST_NO_FRAME) { v_fail(v, label_ins[a], "too many distinct stack map frames"); break; }
        p->frame_for_label[a] = id;
    }

out_fail:
    for (uint32_t b = 0; b < nb; b++) free(blocks ? blocks[b].in : NULL);
    free(blocks);
    free(label_ins);
    free(label_block);
    free(starts);
    free(init);
    free(queue);
    free(queued);
    free(cur);
    return v->ok;
}

bool st_verify(StProgram *p, const IPCore *core, char *err, size_t errlen) {
    V v = { .p = p, .core = core->name, .err = err, .errlen = errlen, .ok = true };

    if (!v_linear(&v)) { p->verified = false; return false; }
    if (!v_frames(&v)) { p->verified = false; return false; }
    p->verified = true;
    return true;
}
