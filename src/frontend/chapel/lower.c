#include "chapel.h"
#include "cuda_tuning.h"
#include "internal.h"
#include "cfabric_ir.h"
#include "util.h"
#include "policy.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Lower only resolved nodes. Source identifiers never become C expressions. */
static void emit(Parser *p, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void emit(Parser *p, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) ch_error(p, p->token, "cannot format output");
    size_t need = p->used + n + 1;
    if (need > p->capacity) {
        size_t cap = 4096 + need * 2;
        char *code = realloc(p->code, cap);
        if (!code) ch_error(p, p->token, "out of memory");
        p->capacity = cap;
        p->code = code;
    }
    va_start(ap, fmt);
    vsnprintf(p->code + p->used, p->capacity - p->used, fmt, ap);
    va_end(ap);
    p->used += n;
}

static const char *ctype(Parser *p, Type type) {
    if (p->metal && type == I64) return "long";
    static const char *const names[] = {"", "void", "unsigned short", "_Bool", "int", "long long", "float", "double", "const char *"};
    return names[type];
}

static void proc_name(Parser *p, Symbol *s) {
    if (s->exported) emit(p, "%s", s->name.text);
    else emit(p, "ch_proc%d", s->id);
}

static void expr(Parser *p, Expr *e);

/* A coordinate from the same axis already has a zero-based storage offset.
 * For other subscripts check against the snapshotted logical domain. */
static bool same_bound(Expr *a, Expr *b);

static bool int_literal(Expr *e, long long *value) {
    if (!e || e->kind != LITERAL || (e->type != I32 && e->type != I64)) return false;
    char *end = NULL;
    long long v = strtoll(e->token.text, &end, 10);
    if (!end || *end) return false;
    *value = v;
    return true;
}

/* Match `bound` as `base + offset` or `base - offset` with a literal. */
static bool bound_offset(Expr *bound, Expr *base, long long *offset) {
    long long lb = 0, bb = 0;
    if (int_literal(bound, &lb) && int_literal(base, &bb)) {
        *offset = lb - bb;
        return true;
    }
    if (same_bound(bound, base)) {
        *offset = 0;
        return true;
    }
    if (!bound || bound->kind != BINARY) return false;
    bool add = !strcmp(bound->token.text, "+");
    if (!add && strcmp(bound->token.text, "-")) return false;
    long long k = 0;
    if (same_bound(bound->left, base) && int_literal(bound->right, &k)) {
        *offset = add ? k : -k;
        return true;
    }
    if (add && same_bound(bound->right, base) && int_literal(bound->left, &k)) {
        *offset = k;
        return true;
    }
    return false;
}

/* AUDIT[BLACK] CHPL-06 (source): elides bounds check on mutable domain bound -> heap overflow */
static bool same_bound(Expr *a, Expr *b) {
    if (!a || !b) return a == b;
    if (a->kind != b->kind || a->type != b->type || a->symbol != b->symbol ||
        strcmp(a->token.text, b->token.text)) return false;
    return same_bound(a->left, b->left) && same_bound(a->right, b->right);
}

static void offset(Parser *p, Domain *d, int axis, Expr *index) {
    Symbol *iv = index->symbol;
    if (index->kind == VARIABLE && iv->iteration == d && iv->axis == axis) {
        emit(p, "v%d", iv->id);
        return;
    }
        /* A rectangular loop over a sub-domain of the array needs no check. */
    if (index->kind == VARIABLE && iv->iteration && iv->iteration != d &&
        iv->axis == axis && iv->iteration->inclusive[axis] == d->inclusive[axis]) {
        long long a = 0, off = 0;
        Expr *loop_lo = iv->iteration->lo[axis], *loop_hi = iv->iteration->hi[axis];
        if (loop_lo && loop_hi &&
            bound_offset(loop_lo, d->lo[axis], &a) && a >= 0 &&
            bound_offset(loop_hi, d->hi[axis], &off) && off <= 0) {
            if (a == 0) emit(p, "v%d", iv->id);
            else emit(p, "(v%d + %lld)", iv->id, a);
            return;
        }
    }
    /* A serial range loop that stays inside the array domain cannot go
     * out of bounds, so the checked offset collapses to a subtraction. */
    if (index) {
        Symbol *lv = NULL;
        long long k = 0;
        if (index->kind == VARIABLE) lv = index->symbol;
        else if (index->kind == BINARY && index->left && index->left->kind == VARIABLE &&
                 (index->token.text[0] == '+' || index->token.text[0] == '-') &&
                 index->token.text[1] == 0 && int_literal(index->right, &k)) {
            lv = index->left->symbol;
            if (index->token.text[0] == '-') k = -k;
        }
        for (Stmt *loop = p->current_loop; lv && loop; loop = loop->parent_loop) {
            if (loop->domain || loop->step || loop->count || loop->chars || loop->symbol != lv)
                continue;
            long long a = 0, off = 0;
            if (loop->inclusive != d->inclusive[axis] ||
                !bound_offset(loop->value, d->lo[axis], &a) || a < 0 ||
                !bound_offset(loop->high, d->hi[axis], &off) || off > 0 ||
                a + k < 0 || k > -off)
                break;
            Expr *lo = d->lo[axis];
            if (lo && lo->kind == LITERAL && !strcmp(lo->token.text, "0")) {
                emit(p, "(");
                expr(p, index);
                emit(p, ")");
            } else if (lo && lo->kind == LITERAL) {
                emit(p, "(");
                expr(p, index);
                emit(p, " - %s)", lo->token.text);
            } else {
                emit(p, "(");
                expr(p, index);
                emit(p, " - lo%d_%d)", d->id, axis);
            }
            return;
        }
    }
    emit(p, "ch_index(");
    expr(p, index);
    emit(p, ", lo%d_%d, n%d_%d)", d->id, axis, d->id, axis);
}

static void domain_size(Parser *p, Domain *d) {
    int id = d->id;
    emit(p, "long long size%d = (long long)n%d_0", id, id);
    if (d->rank == 2) emit(p, " * n%d_1", id);
    emit(p, ";\n");
}

#include "views.inc"

/* Only literal, nonempty shapes qualify. Keep the aggregate budget
 * per procedure bounded even across nested scopes and param loops. */
static unsigned small_extent(Domain *d, int i) {
    if (!d->lo[i] || !d->hi[i] || d->lo[i]->kind != LITERAL || d->hi[i]->kind != LITERAL)
        return 0;
    long long lo = strtoll(d->lo[i]->token.text, NULL, 10);
    long long hi = strtoll(d->hi[i]->token.text, NULL, 10);
    unsigned long long diff = (unsigned long long)hi - (unsigned long long)lo;
    if (hi < lo || diff >= 256) return 0;
    return (unsigned)diff + d->inclusive[i];
}

static void domain(Parser *p, Domain *d) {
    int id = d->id;
    for (int i = 0; i < d->rank; i++) {
        emit(p, "long long lo%d_%d = ", id, i);
        expr(p, d->lo[i]);
        unsigned n = small_extent(d, i);
        if (n) {
            emit(p, ";\nint n%d_%d = %u;\n", id, i, n);
            continue;
        }
        emit(p, ";\nint n%d_%d = ch_extent(lo%d_%d, ", id, i, id, i);
        expr(p, d->hi[i]);
        emit(p, ", %d);\n", d->inclusive[i]);
    }
    domain_size(p, d);
}

static void array_decl(Parser *p, Symbol *sym) {
    const char *type = ctype(p, sym->type);
    unsigned count = 1;
    for (int i = 0; i < sym->domain->rank; i++) count *= small_extent(sym->domain, i);
    unsigned bytes = count * (sym->type == F64 || sym->type == I64 ? 8 : 4);
    if (count && bytes <= 1024 - p->stack_bytes && !cf_target_gpu()) {
        sym->stack_storage = true;
        p->stack_bytes += bytes;
        emit(p, "%s v%d[%u] = {0};\n", type, sym->id, count);
        return;
    }
    emit(p, "%s *v%d = (%s*)ch_alloc(size%d, sizeof(%s));\n",
         type, sym->id, type, sym->domain->id, type);
}

/* Recognize the affine, disjoint stores of a batch of dense projections.
 * All dimensions are i32 and each induction variable is i64, so both the
 * element offsets and the final loop advances fit in signed 64 bits. */
static bool grid_index(Expr *e, Symbol *major, Symbol *stride, Symbol *minor) {
    if (e->kind != BINARY || strcmp(e->token.text, "+") ||
        e->right->kind != VARIABLE || e->right->symbol != minor) return false;
    Expr *base = e->left;
    return base->kind == BINARY && !strcmp(base->token.text, "*") &&
           base->left->kind == VARIABLE && base->left->symbol == major &&
           base->right->kind == VARIABLE && base->right->symbol == stride;
}

static bool grid_matrix_input(Expr *e, Symbol *major, Expr *sum) {
    if (e->type != F32) return false;
    if (e->kind == PACKED_LOAD) e = e->left;
    return e->kind == INDEX && e->symbol->pointer && e->symbol->immutable &&
           !e->symbol->view && !e->symbol->domain &&
           grid_index(e->left, major, sum->right->symbol, sum->symbol);
}

/* Hoist dense row products out of the reduction. The native SIMD matcher
 * already handles base+i, including packed widening and scalar tails. */
static bool dense_matrix_dot(Parser *p, Expr *sum, int id) {
    Expr *product = sum->left;
    if (p->metal || g_cf.no_simd || (g_cf.cli_flags & CLI_OVERFLOW) ||
        (g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64) ||
        sum->right->kind != VARIABLE || sum->right->type != I32 ||
        product->kind != BINARY || strcmp(product->token.text, "*")) return false;
    Expr *args[] = {product->left, product->right}, *loads[2];
    for (int j = 0; j < 2; j++) {
        Expr *a = args[j];
        loads[j] = a->kind == PACKED_LOAD ? a->left : a;
        if (loads[j]->kind != INDEX || loads[j]->left->kind != BINARY ||
            loads[j]->left->left->kind != BINARY) return false;
        Expr *major = loads[j]->left->left->left;
        if (major->kind != VARIABLE || major->type != I64 || major->symbol == sum->symbol ||
            !grid_matrix_input(a, major->symbol, sum)) return false;
    }
    int iv = sum->symbol->id;
    emit(p, "if (count%d > 0) {\n", id);
    for (int j = 0; j < 2; j++) {
        emit(p, "long long base%d_%d = ", id, j);
        expr(p, loads[j]->left->left);
        emit(p, ";\n");
    }
    emit(p, "for (long long v%d = 0; v%d < count%d; v%d++) {\nv%d += ", iv, iv, id, iv, id);
    for (int j = 0; j < 2; j++) {
        if (j) emit(p, " * ");
        if (args[j] != loads[j]) emit(p, "%s(", args[j]->token.text);
        emit(p, "v%d[base%d_%d + v%d]", loads[j]->symbol->id, id, j, iv);
        if (args[j] != loads[j]) emit(p, ")");
    }
    emit(p, ";\n}\n}\n");
    return true;
}

/* Specialize a feature vector times one matrix row when both inner
 * strides are one. Keep offsets and padded outer strides in elements.
 * The fallback handles transposes, broadcasting and negative strides. */
static bool contiguous_dot(Parser *p, Expr *sum, int id) {
    if (p->metal || g_cf.no_simd || (g_cf.cli_flags & CLI_OVERFLOW) ||
        (g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64)) return false;
    Expr *product = sum->left;
    if (product->kind != BINARY || strcmp(product->token.text, "*")) return false;
    Expr *x = product->left, *w = product->right;
    bool packed = w->kind == PACKED_LOAD;
    if (packed) w = w->left;
    if (x->kind != INDEX || !x->symbol->view || x->right || x->type != F32 ||
        w->kind != INDEX || !w->symbol->view || !w->right || (!packed && w->type != F32) ||
        x->left->kind != VARIABLE || x->left->symbol != sum->symbol ||
        w->right->kind != VARIABLE || w->right->symbol != sum->symbol ||
        w->left->kind != VARIABLE || w->left->symbol == sum->symbol) return false;

    int a = x->symbol->id, b = w->symbol->id, iv = sum->symbol->id;
    emit(p, "if (count%d > 0 && stride%d_0 == 1 && stride%d_1 == 1) {\n", id, a, b);
    emit(p, "long long base%d = off%d + stride%d_0 * ", id, b, b);
    expr(p, w->left);
    emit(p, ";\nfor (long long v%d = 0; v%d < count%d; v%d++) {\n", iv, iv, id, iv);
    emit(p, "v%d += v%d[off%d + v%d] * ", id, a, a, iv);
    if (packed) emit(p, "%s(", product->right->token.text);
    emit(p, "v%d[base%d + v%d]", b, id, iv);
    if (packed) emit(p, ")");
    emit(p, ";\n}\n} else {\n");
    return true;
}

/* One input vector and a contiguous weight row, with optional widening. */
static bool row_dot_shape(Expr *sum) {
    if (!sum->right || sum->type != F32) return false;
    Expr *product = sum->left;
    if (product->kind != BINARY || strcmp(product->token.text, "*")) return false;
    Expr *x = product->left, *w = product->right;
    if (x->type != F32 || w->type != F32) return false;
    if (x->kind == PACKED_LOAD) x = x->left;
    if (w->kind == PACKED_LOAD) w = w->left;
    if (x->kind != INDEX || x->symbol->view || x->symbol->domain ||
        w->kind != INDEX || w->symbol->view || w->symbol->domain ||
        x->left->kind != VARIABLE || x->left->symbol != sum->symbol) return false;
    Expr *index = w->left;
    if (index->kind != BINARY || strcmp(index->token.text, "+") ||
        index->left->kind != VARIABLE || index->left->symbol == sum->symbol ||
        index->right->kind != VARIABLE || index->right->symbol != sum->symbol) return false;
    return true;
}

/* Packed vector loads require only element alignment, so a sliced
 * pointer or odd row offset remains valid. */
static bool metal_dot_shape(Expr *sum) {
    return row_dot_shape(sum) && sum->right->type == I32;
}

static void metal_vectors(Parser *p, Expr *sum, bool aligned) {
    Expr *x = sum->left->left, *w = sum->left->right;
    const char *input = x->kind == PACKED_LOAD ? "packed_ushort4" : "packed_float4";
    const char *weight = w->kind == PACKED_LOAD ? "packed_ushort4" : "packed_float4";
    if (aligned) {
        input = x->kind == PACKED_LOAD ? "ushort4" : "float4";
        weight = w->kind == PACKED_LOAD ? "ushort4" : "float4";
    }
    if (x->kind == PACKED_LOAD) x = x->left;
    if (w->kind == PACKED_LOAD) w = w->left;
    emit(p, "#ifdef CF_CH_THREAD_ARGS\n");
    for (int i = 0; i < 2; i++) {
        const char *space = i ? "device" : "thread";
        if (i) emit(p, "#else\n");
        emit(p, "%s const %s *ch_x = (%s const %s *)v%d;\n", space, input, space, input, x->symbol->id);
        emit(p, "%s const %s *ch_w = (%s const %s *)(v%d + v%d);\n",
             space, weight, space, weight, w->symbol->id, w->left->left->symbol->id);
    }
    emit(p, "#endif\n");
}

static void metal_vector_load(Parser *p, Expr *operand, const char *vector) {
    if (operand->kind != PACKED_LOAD) emit(p, "float4(%s)", vector);
    else if (!strcmp(operand->token.text, "__builtin_cfabric_fp16"))
        emit(p, "float4(as_type<half4>(ushort4(%s)))", vector);
    else emit(p, "as_type<float4>(uint4(%s) << 16)", vector);
}

static bool metal_dot(Parser *p, Expr *sum, int id) {
    if (!p->metal || !metal_dot_shape(sum)) return false;
    int iv = sum->symbol->id;
    /* Packed four-element loads work for one lane per row as well as for a
     * 32-lane SIMD group, and the scalar tail covers any column count. */
    emit(p, "if (count%d > 0) {\n%s v%d = 0;\nuint ch_vec = uint(count%d) / 4;\n"
            "if (ch_vec > 0) {\n", id, ctype(p, I64), iv, id);
    metal_vectors(p, sum, false);
    emit(p, "for (uint j = uint(ch_lane); j < ch_vec; j += uint(ch_width)) {\n");
    emit(p, "v%d += dot(", id);
    metal_vector_load(p, sum->left->left, "ch_x[j]");
    emit(p, ", ");
    metal_vector_load(p, sum->left->right, "ch_w[j]");
    emit(p, ");\n}\n}\n");
    emit(p, "for (uint ch_i = ch_vec * 4 + uint(ch_lane); ch_i < uint(count%d); "
            "ch_i += uint(ch_width)) {\n"
            "v%d = ch_i;\nv%d += ", id, iv, id);
    expr(p, sum->left);
    emit(p, ";\n}\n} else {\n");
    return true;
}

static const char *fold_identity(const char *op, Type type) {
    if (*op == '*' || *op == '&') return "1";
    if (*op != 'm') return "0";
    bool minimum = !strcmp(op, "min");
    switch (type) {
    case F32: return minimum ? "3.402823466e38f" : "(-3.402823466e38f)";
    case F64: return minimum ? "1.7976931348623157e308" : "(-1.7976931348623157e308)";
    case I32: return minimum ? "2147483647" : "(-2147483647-1)";
    default: return minimum ? "9223372036854775807LL" : "(-9223372036854775807LL-1)";
    }
}

static void fold_update(Parser *p, const char *op, Expr *operand, int id) {
    if (*op == 'm') {
        emit(p, "%s item%d = ", ctype(p, operand->type), id);
        expr(p, operand);
        emit(p, "; if (item%d %s v%d) v%d = item%d", id, !strcmp(op, "min") ? "<" : ">", id, id, id);
    } else {
        emit(p, "v%d %c= ", id, *op);
        expr(p, operand);
    }
}

/* Reduce over flat storage without materializing the promoted expression. */
static const char *group_sum(Parser *p) {
    if (p->metal) return "simd_sum";
    switch (p->options->row_lanes) {
    case 4: return "cf_cuda_sum4";
    case 8: return "cf_cuda_sum8";
    case 16: return "cf_cuda_sum16";
    default: return "cf_cuda_warp_sum";
    }
}

static void reduction(Parser *p, Expr *e, int id, bool warp) {
    const char *op = e->token.text;
    bool sum = !strcmp(op, "+");
    emit(p, "%s v%d = %s;\n", ctype(p, e->type), id, fold_identity(op, e->type));
    bool specialized = false;
    if (e->right) {
        int iv = e->symbol->id;
        const char *index = ctype(p, I64);
        emit(p, "%s count%d = ", ctype(p, e->right->type), id);
        expr(p, e->right);
        emit(p, ";\n");
        if (sum && dense_matrix_dot(p, e, id)) return;
        specialized = sum && ((warp && metal_dot(p, e, id)) || contiguous_dot(p, e, id));
        /* A final warp stride can cross INT64_MAX. Keep the counter
         * unsigned, but expose a signed Chapel index inside the body. */
        if (warp && e->right->type == I64 && (e->right->kind != LITERAL ||
            strtoll(e->right->token.text, NULL, 10) > INT64_MAX - 31))
            emit(p, "unsigned %s ch_limit%d = count%d > 0 ? count%d : 0;\n"
                    "%s v%d;\n"
                    "for (unsigned %s ch_i = ch_lane; ch_i < ch_limit%d; ch_i += ch_width) {\n"
                    "v%d = ch_i;\n", index, id, id, id, index, iv, index, id, iv);
        else if (warp)
            emit(p, "for (%s v%d = ch_lane; v%d < count%d; v%d += ch_width) {\n",
                 index, iv, iv, id, iv);
        else emit(p, "for (%s v%d = 0; v%d < count%d; v%d++) {\n", index, iv, iv, id, iv);
    } else {
        emit(p, "for (long long r%d = 0; r%d < size%d; r%d++) {\n",
             id, id, e->symbol->domain->id, id);
    }
    p->reduce_id = id;
    if (sum) emit(p, "v%d += ", id);
    else fold_update(p, op, e->left, id);
    /* A reduction permits a tree. Expose a top-level product to the
     * SIMD dot matcher, preserving grouping inside each operand. */
    Expr *body = e->left;
    if (sum && body->kind == BINARY && !strcmp(body->token.text, "*")) {
        expr(p, body->left);
        emit(p, " * ");
        expr(p, body->right);
    } else if (sum) expr(p, body);
    p->reduce_id = 0;
    emit(p, ";\n}\n");
    if (specialized) emit(p, "}\n");
    if (warp) emit(p, "if (ch_width > 1) v%d = %s(v%d);\n", id,
                   group_sum(p), id);
}

static void expr(Parser *p, Expr *e) {
    const char *text = e->token.text;
    switch (e->kind) {
    case LITERAL:
        if (e->type == BOOL) emit(p, "%d", !strcmp(text, "true"));
        else if (e->type == I64 && !strcmp(text, "-9223372036854775808"))
            emit(p, p->metal ? "(-9223372036854775807L-1)" : "(-9223372036854775807LL-1)");
        else if (e->type == I64) emit(p, "%lld%s", strtoll(text, NULL, 10), p->metal ? "L" : "LL");
        else if (e->type == STRING) emit(p, "%s", text);
        else if (e->type == F32) emit(p, "%sf", text);
        else emit(p, "%s%s", text, p->metal && e->type == F64 ? "f" : "");
        break;
    case VARIABLE: {
        Symbol *v = e->symbol;
        if (v->element_of) {
            Symbol *a = v->element_of;
            if (a->type) flat_element(p, a, v->ordinal);
            else emit(p, "(r%d + lo%d_0)", v->ordinal, a->domain->id);
        } else if (v->iteration) {
            /* Keep zero-based coordinates visible as induction variables
             * when they index a separate pointer alongside a local array. */
            Expr *lo = v->iteration->lo[v->axis];
            if (lo && lo->kind == LITERAL && !strcmp(lo->token.text, "0"))
                emit(p, "v%d", v->id);
            else emit(p, "(v%d + lo%d_%d)", v->id, v->iteration->id, v->axis);
        } else if (v->domain) flat_element(p, v, p->reduce_id);
        else if (v->borrowed && !v->pointer) emit(p, "(*v%d)", v->id);
        else emit(p, "v%d", v->id);
        break;
    }
    case ARRAY_ARG:
        emit(p, "v%d", e->symbol->id);
        if (e->left) {
            emit(p, " + (");
            expr(p, e->left);
            emit(p, ")");
        }
        break;
    case ARRAY_SIZE:
        emit(p, "size%d", e->symbol->domain->id);
        break;
    case DOMAIN_BOUND: {
        int id = e->symbol->domain->id;
        if (e->ordinal == 0) emit(p, "lo%d_0", id);
        else emit(p, "(lo%d_0 + n%d_0 - 1)", id, id);
        break;
    }
    case STRING_METHOD:
        if (!strcmp(text, "strip")) {
            emit(p, "ch_strstrip(");
            expr(p, e->left);
            emit(p, ")");
        } else if (!strcmp(text, "find")) {
            emit(p, "ch_strfind(");
            expr(p, e->left);
            emit(p, ", ");
            expr(p, e->right);
            emit(p, ")");
        } else if (!strcmp(text, "count")) {
            emit(p, "ch_strcount(");
            expr(p, e->left);
            emit(p, ", ");
            expr(p, e->right);
            emit(p, ")");
        } else if (!strcmp(text, "startsWith")) {
            emit(p, "(strncmp(");
            expr(p, e->left);
            emit(p, ", ");
            expr(p, e->right);
            emit(p, ", (unsigned long)strlen(");
            expr(p, e->right);
            emit(p, ")) == 0)");
        } else {
            emit(p, "ch_strends(");
            expr(p, e->left);
            emit(p, ", ");
            expr(p, e->right);
            emit(p, ")");
        }
        break;
    case STRING_INDEX:
        emit(p, "ch_strat(");
        expr(p, e->left);
        emit(p, ", ");
        expr(p, e->right);
        emit(p, ")");
        break;
    case STRING_LENGTH:
        emit(p, "(long long)strlen(");
        expr(p, e->left);
        emit(p, ")");
        break;
    case INDEX: {
        Domain *d = e->symbol->domain;
        emit(p, "v%d[", e->symbol->id);
        if (e->symbol->pointer) {
            if (e->symbol->view) {
                int id = e->symbol->id;
                emit(p, "off%d + stride%d_0 * (", id, id);
                expr(p, e->left);
                if (e->right) {
                    emit(p, ") + stride%d_1 * (", id);
                    expr(p, e->right);
                }
                emit(p, ")");
            } else expr(p, e->left);
            emit(p, "]");
            break;
        }
        offset(p, d, 0, e->left);
        if (e->symbol->strided) emit(p, " * stride%d_0", e->symbol->id);
        if (d->rank == 2) {
            if (e->symbol->strided) emit(p, " + ");
            else emit(p, " * n%d_1 + ", d->id);
            offset(p, d, 1, e->right);
            if (e->symbol->strided) emit(p, " * stride%d_1", e->symbol->id);
        }
        emit(p, "]");
        break;
    }
    case PACKED_LOAD:
        if (e == p->packed_weight) {
            /* grid_matrix proved the index has the form row*K+i. Each
             * 16x16 tile stores two planes of 16 rows by eight values. */
            Expr *offset = e->left->left;
            int row = offset->left->left->symbol->id, k = offset->right->symbol->id;
            emit(p, "%s(v%d[(v%d&~15LL)*((ch_k+15)&~15LL)+(v%d/16)*256"
                    "+(v%d&8)*16+(v%d&15)*8+(v%d&7)])",
                 text, e->left->symbol->id, row, k, k, row, k);
        } else if (p->metal) {
            bool half = !strcmp(text, "__builtin_cfabric_fp16");
            emit(p, "%s", half ? "float(as_type<half>(" : "as_type<float>(uint(");
            expr(p, e->left);
            emit(p, "%s", half ? "))" : ") << 16)");
        } else {
            emit(p, "%s(", text);
            expr(p, e->left);
            emit(p, ")");
        }
        break;
    case MATH_CALL: {
        const char *fn = text;
        bool single = e->type == F32;
        if (!strcmp(text, "abs")) fn = e->type > I64 ? "fabs" : "llabs";
        if (p->metal) emit(p, "metal::%s(", text);
        else emit(p, "%s%s(", fn, single && e->type > I64 ? "f" : "");
        expr(p, e->left);
        if (e->right) {
            emit(p, ", ");
            expr(p, e->right);
        }
        emit(p, ")");
        break;
    }
    case ARRAY_LITERAL:
        ch_error(p, e->token, "array literal requires an array assignment");
    case TUPLE_LITERAL:
        ch_error(p, e->token, "tuple value requires tuple context");
    case COMPREHENSION:
        ch_error(p, e->token, "comprehension requires an array declaration");
    case TERNARY:
        emit(p, "((");
        expr(p, e->cond);
        emit(p, ") ? (");
        expr(p, e->left);
        emit(p, ") : (");
        expr(p, e->right);
        emit(p, "))");
        break;
    case REDUCE:
        /* AUDIT[RED] CHPL-13 (source): REDUCE in any subexpression fails lowering */
        ch_error(p, e->token, "unsupported nested reduction expression");
    case MAXIMUM:
    case MINIMUM:
        if (p->metal) emit(p, "metal::%s(", text);
        else emit(p, "ch_%s%d(", text, e->type);
        expr(p, e->left);
        emit(p, ", ");
        expr(p, e->right);
        emit(p, ")");
        break;
    case UNARY:
        emit(p, "(%s(", text);
        expr(p, e->left);
        emit(p, "))");
        break;
    case CAST:
        if (e->type == STRING && e->left->type > I64) {
            emit(p, "ch_real_to_str((double)(");
            expr(p, e->left);
            emit(p, "))");
        } else if (e->type == STRING && e->left->type >= I32) {
            emit(p, "ch_int_to_str((long long)(");
            expr(p, e->left);
            emit(p, "))");
        } else if (e->left->type == STRING && e->type > I64) {
            emit(p, "ch_str_to_real(");
            expr(p, e->left);
            emit(p, ")");
        } else if (e->left->type == STRING && e->type >= I32) {
            emit(p, "ch_str_to_int(");
            expr(p, e->left);
            emit(p, ")");
        } else {
            emit(p, "((%s)(", ctype(p, e->type));
            expr(p, e->left);
            emit(p, "))");
        }
        break;
    case BINARY:
        if (e->left->type == STRING) {
            if (!strcmp(text, "+")) {
                emit(p, "ch_strcat(");
                expr(p, e->left);
                emit(p, ", ");
                expr(p, e->right);
                emit(p, ")");
            } else {
                emit(p, "(strcmp(");
                expr(p, e->left);
                emit(p, ", ");
                expr(p, e->right);
                emit(p, ") %s 0)", text);
            }
            break;
        }
        if (!strcmp(text, "**")) {
            emit(p, e->type == F32 ? "powf(" : e->type == F64 ? "pow(" : "ch_pow_ll(");
            expr(p, e->left);
            emit(p, ", ");
            expr(p, e->right);
            emit(p, ")");
            break;
        }
        emit(p, "(");
        expr(p, e->left);
        emit(p, " %s ", text);
        expr(p, e->right);
        emit(p, ")");
        break;
    case CALL: {
        Symbol *formal = e->symbol->params;
        proc_name(p, e->symbol);
        emit(p, "(");
        for (Expr *a = e->left; a; a = a->next) {
            if (a != e->left) emit(p, ", ");
            if (formal->borrowed && !formal->pointer && !formal->domain)
                emit(p, "&v%d", a->symbol->id);
            else expr(p, a);
            if (formal->strided)
                for (int i = 0; i < formal->domain->rank; i++) {
                    emit(p, ", ");
                    stride(p, a->symbol, i);
                }
            if (formal->query) {
                Domain *d = a->symbol->domain;
                for (int i = 0; i < d->rank; i++)
                    emit(p, ", lo%d_%d, n%d_%d", d->id, i, d->id, i);
            }
            formal = formal->next_param;
        }
        emit(p, ")");
        break;
    }
    }
}

static void lower_statements(Parser *p, Stmt *s, Stmt *warp_store);
static void statements(Parser *p, Stmt *s) { lower_statements(p, s, NULL); }

static void block(Parser *p, Stmt *s) {
    emit(p, "{\n");
    statements(p, s);
    emit(p, "}\n");
}

/* Re-emitting these statements is safe: the two copies sit in mutually
 * exclusive branches and none of them mutates symbol state while lowering. */
static bool duplicable_body(Stmt *s) {
    for (; s; s = s->next) {
        if (s->kind == DECL || s->kind == SHARED_ARRAY || s->kind == LOCATE ||
            s->kind == REINDEX || s->kind == CHECK_SHAPE || s->kind == READ_STMT ||
            s->kind == ON_GPU || s->kind == PROCEDURE)
            return false;
        if (s->kind == BLOCK || s->kind == IF_STMT || s->kind == WHILE_STMT ||
            s->kind == FOR_STMT || s->kind == SELECT_STMT) {
            if (!duplicable_body(s->body) || !duplicable_body(s->other)) return false;
        }
    }
    return true;
}

/* Strip-mine a dense projection only when writing four rows together
 * cannot clobber future input. Distances avoid end-address overflow. */
static bool host_projection(Parser *p, Stmt *loop) {
    if (g_cf.no_simd || g_cf.no_sse || g_cf.par_threads || (g_cf.cli_flags & CLI_OVERFLOW) ||
        (g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64) ||
        loop->domain || loop->chars || !loop->value || !loop->high || !loop->token.text ||
        strcmp(loop->token.text, "forall") || loop->inclusive || loop->step || loop->count ||
        loop->value->kind != LITERAL || strcmp(loop->value->token.text, "0") ||
        loop->high->kind != VARIABLE || loop->high->type != I32 || !loop->high->symbol->immutable)
        return false;
    const char *setting = cf_safe_getenv("CF_SIMD_DOT_ROWS");
    if (!setting || strcmp(setting, "4")) return false;
    Stmt *base = loop->body, *out = base ? base->next : NULL;
    if (!out || out->next || base->kind != DECL || !base->symbol->immutable ||
        !base->value || base->value->kind != BINARY || strcmp(base->value->token.text, "*") ||
        base->value->left->kind != VARIABLE || base->value->left->symbol != loop->symbol ||
        base->value->right->kind != VARIABLE || out->kind != ASSIGN || strcmp(out->token.text, "=") ||
        !out->symbol->pointer || out->symbol->view || out->symbol->type != F32 ||
        !out->target || out->target->kind != INDEX || out->target->left->kind != VARIABLE ||
        out->target->left->symbol != loop->symbol) return false;
    Expr *sum = out->value;
    if (sum->kind != REDUCE || strcmp(sum->token.text, "+") || !row_dot_shape(sum) ||
        sum->right->kind != VARIABLE || sum->right->type != I32 || !sum->right->symbol->immutable ||
        sum->right->symbol != base->value->right->symbol) return false;
    Expr *x = sum->left->left, *w = sum->left->right;
    if (x->kind != INDEX || w->kind != INDEX || w->left->left->symbol != base->symbol ||
        !x->symbol->pointer || !w->symbol->pointer) return false;
    int m = loop->high->symbol->id, n = sum->right->symbol->id, y = out->symbol->id;
    emit(p, "{ long long row = 0, m = v%d, n = v%d;\n"
            "unsigned long long a = (unsigned long long)v%d, b = (unsigned long long)v%d, "
            "c = (unsigned long long)v%d;\n"
            "if (m >= 4 && n >= 4 && (c < a ? a-c >= m*4 : c-a >= n*4) && "
            "(c < b ? b-c >= m*4 : c-b >= (unsigned long long)m*n*4)) {\n"
            "for (; row+3 < m; row += 4) {\n", m, n, x->symbol->id, w->symbol->id, y);
    for (int j = 0; j < 4; j++)
        emit(p, "const float *b%d = v%d + (row+%d)*n; float s%d = 0;\n", j, w->symbol->id, j, j);
    emit(p, "for (long long k = 0; k < v%d; k++) {\n", n);
    for (int j = 0; j < 4; j++)
        emit(p, "s%d += v%d[k]*b%d[k];\n", j, x->symbol->id, j);
    emit(p, "}\n");
    for (int j = 0; j < 4; j++) emit(p, "v%d[row+%d] = s%d;\n", y, j, j);
    emit(p, "}}\nfor (long long v%d = row; v%d < m; v%d++) ", loop->symbol->id,
         loop->symbol->id, loop->symbol->id);
    block(p, loop->body);
    emit(p, "}\n");
    return true;
}

static void range_loop(Parser *p, Stmt *s) {
    if (host_projection(p, s)) return;
    if (s->chars) {
        int id = s->symbol->id;
        emit(p, "{ const char *ch_s%d = ", id);
        expr(p, s->value);
        emit(p, ";\nfor (unsigned long ch_i%d = 0; ch_s%d[ch_i%d]; ch_i%d++) {\n"
                "char ch_b%d[2] = { ch_s%d[ch_i%d], 0 };\nconst char *v%d = ch_b%d;\n",
             id, id, id, id, id, id, id, id, id);
        statements(p, s->body);
        emit(p, "}}\n");
        return;
    }
    if (s->symbol->element_of) {
        int id = s->symbol->id;
        for (Domain *d = s->zip_domains; d; d = d->next) domain(p, d);
        for (int i = 1; i < s->zip_count; i++) {
            int other = s->zip_components[i]->domain->id;
            if (other == s->domain->id) continue;
            emit(p, "if (size%d != size%d) { printf(\"Chapel zippered iterations have non-equal lengths\\n\"); exit(1); }\n",
                 other, s->domain->id);
        }
        /* Preserve the checked int extent on rank-one zip loops. The
         * CPU dispatcher can prove these iteration bounds directly. */
        const char *header = s->domain->rank == 1
            ? "for (long long r%d = 0; r%d < n%d_0; r%d++) "
            : "for (long long r%d = 0; r%d < size%d; r%d++) ";
        emit(p, header, id, id, s->domain->id, id);
        block(p, s->body);
        return;
    }
    if (s->domain) {
        for (int i = 0; i < s->domain->rank; i++) {
            int v = s->indices[i]->id;
            emit(p, "for (long long v%d = 0; v%d < n%d_%d; v%d++) {\n",
                 v, v, s->domain->id, i, v);
        }
        statements(p, s->body);
        for (int i = 0; i < s->domain->rank; i++) emit(p, "}\n");
        return;
    }
    int id = s->symbol->id;
    /* AUDIT[BLACK] CHPL-05 (verified): strided/counted lo..<hi ignores inclusive (runs lo..hi) */
    if (s->step || s->count) {
        emit(p, "{ long long lo%d = ", id);
        expr(p, s->value);
        emit(p, ";\nlong long step%d = ", id);
        if (s->step) expr(p, s->step);
        else emit(p, "1");
        emit(p, ";\nlong long hi%d = ", id);
        if (s->high) expr(p, s->high);
        else {
            emit(p, "lo%d + (", id);
            expr(p, s->count);
            emit(p, ") - 1");
        }
        emit(p, ";\nlong long total%d = 0, start%d = lo%d;\n", id, id, id);
        emit(p, "if (step%d > 0) { if (hi%d >= lo%d) total%d = (hi%d - lo%d) / step%d + 1; }\n"
                "else if (step%d < 0) { long long mag%d = -step%d; if (hi%d >= lo%d) {"
                " total%d = (hi%d - lo%d) / mag%d + 1; start%d = lo%d + (total%d - 1) * mag%d; } }\n"
                "else { printf(\"Chapel range stride zero\\n\"); exit(1); }\n",
             id, id, id, id, id, id, id, id, id, id, id, id, id, id, id, id, id, id, id, id);
        if (s->count && s->high) {
            emit(p, "{ long long c%d = ", id);
            expr(p, s->count);
            emit(p, "; if (c%d < 0) c%d = 0; if (c%d < total%d) total%d = c%d; }\n",
                 id, id, id, id, id, id);
        }
        emit(p, "for (long long k%d = 0; k%d < total%d; k%d++) {\n"
                "long long v%d = start%d + k%d * step%d;\n", id, id, id, id, id, id, id, id);
        statements(p, s->body);
        emit(p, "}}\n");
        return;
    }
    /* Keep zero and the original signed extent visible to SIMD and worker
     * selection. Other ranges still snapshot both expressions exactly once. */
    Stmt *saved_loop = p->current_loop;
    p->current_loop = s;
    s->parent_loop = saved_loop;
    /* A zero-based unit range with an int(32) extent lets the C backend prove
     * affine array windows and outline the loop. Narrow the bound when the
     * runtime value fits and keep the int(64) loop for larger extents. */
    if (g_cf.par_threads && !s->inclusive && s->value->kind == LITERAL &&
        !strcmp(s->value->token.text, "0") && s->high->kind != LITERAL &&
        s->high->type == I64 && duplicable_body(s->body)) {
        emit(p, "{ long long hi%d = ", id);
        expr(p, s->high);
        emit(p, ";\nif (hi%d >= 0 && hi%d <= 2147483647LL) {\nint lim%d = (int)hi%d;\n"
                "for (long long v%d = 0; v%d < lim%d; v%d++) ",
             id, id, id, id, id, id, id, id);
        block(p, s->body);
        emit(p, "} else {\nfor (long long v%d = 0; v%d < hi%d; v%d++) ", id, id, id, id);
        block(p, s->body);
        emit(p, "}}\n");
        p->current_loop = saved_loop;
        return;
    }
    if (!s->inclusive && s->value->kind == LITERAL && !strcmp(s->value->token.text, "0") &&
        (s->high->kind == LITERAL ||
         (s->high->kind == VARIABLE && s->high->symbol->immutable && !s->high->symbol->iteration))) {
        emit(p, "for (long long v%d = 0; v%d < ", id, id);
        expr(p, s->high);
        emit(p, "; v%d++) ", id);
        block(p, s->body);
        p->current_loop = saved_loop;
        return;
    }
    emit(p, "{ long long lo%d = ", id);
    expr(p, s->value);
    emit(p, "; long long hi%d = ", id);
    expr(p, s->high);
    emit(p, ";\nfor (long long v%d = lo%d; v%d %s hi%d; v%d++) {\n",
         id, id, id, s->inclusive ? "<=" : "<", id, id);
    statements(p, s->body);
    /* Avoid incrementing beyond the largest representable inclusive bound. */
    if (s->inclusive) emit(p, "if (v%d == hi%d) break;\n", id, id);
    emit(p, "}}\n");
    p->current_loop = saved_loop;
}

static bool uses_symbol(const Expr *e, const Symbol *sym) {
    return e && (e->symbol == sym || uses_symbol(e->left, sym) || uses_symbol(e->right, sym));
}

/* Independent sums with a common bound can share both the warp walk and
 * repeated read-only inputs. Limit live accumulators and keep each lane's
 * accumulation order. grid_expr has excluded writes, calls and arrays. */
static Stmt *simd_sum_group(Parser *p, Stmt *first) {
    if (first->kind != DECL || first->symbol->type != F32 ||
        !first->value || first->value->kind != REDUCE) return first;
    Expr *bound = first->value->right;
    bool literal = bound->kind == LITERAL;
    if (literal) {
        if (strtoll(bound->token.text, NULL, 10) > INT64_MAX - 31) return first;
    } else if (bound->kind != VARIABLE || bound->type != I32) return first;
    Stmt *last = first;
    for (int n = 1; n < 4; n++) {
        Stmt *s = last->next;
        if (!s || s->kind != DECL || s->symbol->type != F32 ||
            !s->value || s->value->kind != REDUCE) break;
        Expr *other = s->value->right;
        if (other->kind != bound->kind || (literal ?
            strcmp(other->token.text, bound->token.text) : other->symbol != bound->symbol)) break;
        bool dependent = false;
        for (Stmt *prev = first; prev != s; prev = prev->next)
            if (uses_symbol(s->value, prev->symbol)) dependent = true;
        if (dependent) break;
        last = s;
    }
    if (last == first) return first;
    for (Stmt *s = first; s != last->next; s = s->next)
        emit(p, "float v%d = 0;\n", s->symbol->id);
    emit(p, "for (%s ch_i = ch_lane; ch_i < ", ctype(p, I64));
    expr(p, bound);
    emit(p, "; ch_i += ch_width) {\n");
    for (Stmt *s = first; s != last->next; s = s->next) {
        emit(p, "%s v%d = ch_i; v%d += ", ctype(p, I64), s->value->symbol->id, s->symbol->id);
        expr(p, s->value->left);
        emit(p, ";\n");
    }
    emit(p, "}\nif (ch_width > 1) {\n");
    for (Stmt *s = first; s != last->next; s = s->next)
        emit(p, "v%d = %s(v%d);\n", s->symbol->id, group_sum(p), s->symbol->id);
    emit(p, "}\n");
    return last;
}

static void lower_statements(Parser *p, Stmt *s, Stmt *warp_store) {
    Stmt *first = s;
    for (; s; s = s->next) {
        if (warp_store) {
            Stmt *last = simd_sum_group(p, s);
            if (last != s) { s = last; continue; }
        }
        Symbol *sym = s->symbol;
        /* Evaluate reductions before using the scalar result, including
         * before releasing any live arrays at an early return. */
        Symbol temporary = {0};
        Expr result = {0};
        Expr *value = s->value;
        if (value && value->kind == REDUCE && s->kind != OUTPUT) {
            if (s->kind == WHILE_STMT || s->kind == FOR_STMT)
                ch_error(p, value->token, "unsupported reduction in loop header");
            temporary.id = ++p->next_id;
            reduction(p, value, temporary.id, warp_store != NULL);
            result.kind = VARIABLE;
            result.type = value->type;
            result.symbol = &temporary;
            value = &result;
        }
        switch (s->kind) {
        case SHARED_ARRAY: case SYNC_THREADS:
            ch_error(p, s->token, "shared memory and barriers require a supported CUDA block loop");
        case LOCATE: {
            Symbol *a = s->indices[1];
            int id = sym->id, loc = s->indices[0]->id, d = a->domain->id;
            const char *ty = ctype(p, sym->type);
            bool minimum = !strcmp(s->token.text, "minloc");
            emit(p, "%s v%d = %s; long long v%d = 9223372036854775807LL;\n",
                 ty, id, fold_identity(minimum ? "min" : "max", sym->type), loc);
            emit(p, "for (long long r%d = 0; r%d < size%d; r%d++) { %s item%d = ", id, id, d, id, ty, id);
            flat_element(p, a, id);
            emit(p, "; if (!r%d || item%d %s v%d) { v%d = item%d; v%d = lo%d_0 + r%d; } }\n",
                 id, id, minimum ? "<" : ">", id, id, id, loc, d, id);
            break;
        }
        case REINDEX:
            emit(p, "%s *v%d = v%d;\n", ctype(p, sym->type), sym->id, sym->slice->id);
            for (int i = 0; i < sym->domain->rank; i++) {
                emit(p, "long long stride%d_%d = ", sym->id, i);
                stride(p, sym->slice, i);
                emit(p, ";\n");
            }
            break;
        case CHECK_SHAPE:
            for (int i = 0; i < s->domain->rank; i++) {
                emit(p, "if (n%d_%d != n%d_%d", sym->domain->id, i, s->domain->id, i);
                if (s->inclusive) emit(p, " || lo%d_%d != lo%d_%d", sym->domain->id, i, s->domain->id, i);
                emit(p, ") { printf(\"Chapel shape mismatch\\n\"); exit(1); }\n");
            }
            break;
        case DECL:
            if (sym->slice) { view_decl(p, sym); break; }
            if (s->domain) domain(p, s->domain);
            if (sym->domain) {
                if (sym->type)
                    for (Symbol *a = sym; a; a = a->next_array) array_decl(p, a);
                break;
            }
            emit(p, "%s v%d = ", ctype(p, sym->type), sym->id);
            if (value) expr(p, value);
            else emit(p, sym->type == STRING ? "\"\"" : "0");
            emit(p, ";\n");
            break;
        case ASSIGN:
            if (!s->target && value && value->kind == ARRAY_LITERAL) {
                if (!sym->domain || sym->domain->rank != 1 || sym->slice || s->scan)
                    ch_error(p, value->token, "unsupported array literal assignment");
                int count = 0;
                for (Expr *item = value->left; item; item = item->next) count++;
                emit(p, "if (size%d != %d) { printf(\"Chapel shape mismatch\\n\"); exit(1); }\n",
                     sym->domain->id, count);
                int index = 0;
                for (Expr *item = value->left; item; item = item->next, index++) {
                    emit(p, "v%d[%d] = ", sym->id, index);
                    expr(p, item);
                    emit(p, ";\n");
                }
                break;
            }
            if (s->accumulate) {
                /* Keep simple reductions as one loop body statement so the C
                 * vectorizer can match the canonical reduction pattern. */
                if (*s->accumulate == 'm') emit(p, "{ ");
                fold_update(p, s->accumulate, value, sym->id);
                emit(p, *s->accumulate == 'm' ? "; }\n" : ";\n");
            } else if (!s->target) {
                int id = ++p->next_id;
                bool snapshot = may_overlap(sym, value);
                if (s->scan)
                    emit(p, "%s v%d = %s;\n", ctype(p, value->type), id, fold_identity(s->scan, value->type));
                if (snapshot) {
                    const char *ty = ctype(p, value->type);
                    emit(p, "%s *copy%d = (%s*)ch_alloc(size%d, sizeof(%s));\n", ty, id, ty, sym->domain->id, ty);
                    emit(p, "for (long long r%d = 0; r%d < size%d; r%d++) copy%d[r%d] = ",
                         id, id, sym->domain->id, id, id, id);
                    p->reduce_id = id;
                    expr(p, value);
                    p->reduce_id = 0;
                    emit(p, ";\n");
                }
                emit(p, "for (long long r%d = 0; r%d < size%d; r%d++) {\n",
                     id, id, sym->domain->id, id);
                p->reduce_id = id;
                if (s->scan) {
                    if (snapshot) {
                        Symbol item = {.id = ++p->next_id};
                        Expr input = {.kind = VARIABLE, .symbol = &item, .type = value->type};
                        emit(p, "%s v%d = copy%d[r%d]; ", ctype(p, value->type), item.id, id, id);
                        fold_update(p, s->scan, &input, id);
                    } else fold_update(p, s->scan, value, id);
                    emit(p, ";\n");
                }
                flat_element(p, sym, id);
                emit(p, " %s ", s->token.text);
                if (s->scan) emit(p, "v%d", id);
                else if (snapshot) emit(p, "copy%d[r%d]", id, id);
                else expr(p, value);
                p->reduce_id = 0;
                emit(p, ";\n}\n");
                if (snapshot) emit(p, "free(copy%d);\n", id);
            } else {
                if (warp_store) emit(p, "if (ch_lane == 0) ");
                expr(p, s->target);
                emit(p, " %s ", s->token.text);
                expr(p, value);
                emit(p, ";\n");
            }
            break;
        case ON_GPU:
            ch_error(p, s->token, "on here.gpus requires --gpu=cuda --gpu-auto-loop --gpu-run");
        case OUTPUT:
            for (Expr *item = value; item;) {
                Expr *next = item->next;
                Symbol out_tmp = {0};
                Expr out_value = {0};
                if (item->kind == REDUCE) {
                    out_tmp.id = ++p->next_id;
                    reduction(p, item, out_tmp.id, warp_store != NULL);
                    out_value.kind = VARIABLE;
                    out_value.type = item->type;
                    out_value.symbol = &out_tmp;
                    item = &out_value;
                }
                if (item->kind == VARIABLE && item->symbol->domain && item->symbol->domain->rank == 2) {
                    Symbol *arr = item->symbol;
                    int rid = ++p->next_id, cid = ++p->next_id;
                    emit(p, "for (long long r%d = 0; r%d < n%d_0; r%d++) {\n", rid, rid, arr->domain->id, rid);
                    emit(p, "if (r%d) printf(\"\\n\");\n", rid);
                    emit(p, "for (long long r%d = 0; r%d < n%d_1; r%d++) {\n", cid, cid, arr->domain->id, cid);
                    emit(p, "if (r%d) printf(\" \");\n", cid);
                    if (arr->type == BOOL) emit(p, "printf(\"%%s\", ");
                    else if (arr->type == STRING) emit(p, "printf(\"%%s\", ");
                    else emit(p, arr->type >= F32 ? "printf(\"%%g\", (double)(" : "printf(\"%%lld\", (long long)(");
                    /* AUDIT[BLACK] CHPL-08 (verified): writeln(arr2d) ignores strides on 2D ref slices */
                    emit(p, "v%d[r%d * n%d_1 + r%d]", arr->id, rid, arr->domain->id, cid);
                    if (arr->type == BOOL) emit(p, " ? \"true\" : \"false\");\n");
                    else if (arr->type == STRING) emit(p, ");\n");
                    else emit(p, "));\n");
                    emit(p, "}\n}\n");
                } else if (item->kind == VARIABLE && item->symbol->domain) {
                    Symbol *arr = item->symbol;
                    if (arr->domain->rank != 1)
                        ch_error(p, item->token, "unsupported array rank for output");
                    int rid = ++p->next_id;
                    emit(p, "for (long long r%d = 0; r%d < size%d; r%d++) {\n"
                            "if (r%d) printf(\" \");\n", rid, rid, arr->domain->id, rid, rid);
                    if (arr->type == BOOL) {
                        emit(p, "printf(\"%%s\", ");
                        flat_element(p, arr, rid);
                        emit(p, " ? \"true\" : \"false\");\n");
                    } else if (arr->type == STRING) {
                        emit(p, "printf(\"%%s\", ");
                        flat_element(p, arr, rid);
                        emit(p, ");\n");
                    } else {
                        emit(p, arr->type >= F32 ? "printf(\"%%g\", (double)(" : "printf(\"%%lld\", (long long)(");
                        flat_element(p, arr, rid);
                        emit(p, "));\n");
                    }
                    emit(p, "}\n");
                } else if (item->type == STRING) {
                    emit(p, "printf(\"%%s\", ");
                    expr(p, item);
                    emit(p, ");\n");
                } else if (item->type == BOOL) {
                    emit(p, "printf(\"%%s\", ");
                    expr(p, item);
                    emit(p, " ? \"true\" : \"false\");\n");
                } else {
                    emit(p, item->type >= F32 ? "printf(\"%%g\", (double)(" :
                                                "printf(\"%%lld\", (long long)(");
                    expr(p, item);
                    emit(p, "));\n");
                }
                item = next;
            }
            if (s->newline) emit(p, "printf(\"\\n\");\n");
            break;
        case IF_STMT:
            emit(p, "if (");
            expr(p, value);
            emit(p, ") ");
            block(p, s->body);
            if (s->other) {
                emit(p, "else ");
                block(p, s->other);
            }
            break;
        case WHILE_STMT:
            if (s->post) {
                emit(p, "do ");
                block(p, s->body);
                emit(p, "while (");
                expr(p, value);
                emit(p, ");\n");
            } else {
                emit(p, "while (");
                expr(p, value);
                emit(p, ") ");
                block(p, s->body);
            }
            break;
        case SELECT_STMT:
            emit(p, "{ %s v%d = ", ctype(p, sym->type), sym->id);
            expr(p, value);
            emit(p, ";\n");
            statements(p, s->body);
            emit(p, "}\n");
            break;
        /* AUDIT[ORANGE] CHPL-14 (source): readln(string) reads 1023B word via scanf; dynamic strings leak */
        case READ_STMT:
            if (sym->type == I32)
                emit(p, "if (scanf(\"%%d\", &v%d) != 1) { printf(\"Chapel readln failed\\n\"); exit(1); }\n", sym->id);
            else if (sym->type == I64)
                emit(p, "if (scanf(\"%%lld\", &v%d) != 1) { printf(\"Chapel readln failed\\n\"); exit(1); }\n", sym->id);
            else if (sym->type == F32)
                emit(p, "if (scanf(\"%%f\", &v%d) != 1) { printf(\"Chapel readln failed\\n\"); exit(1); }\n", sym->id);
            else if (sym->type == F64)
                emit(p, "if (scanf(\"%%lf\", &v%d) != 1) { printf(\"Chapel readln failed\\n\"); exit(1); }\n", sym->id);
            else if (sym->type == BOOL)
                emit(p, "{ int ch_read = 0; if (scanf(\"%%d\", &ch_read) != 1) { printf(\"Chapel readln failed\\n\"); exit(1); } v%d = ch_read != 0; }\n", sym->id);
            else
                emit(p, "{ char *ch_buf = (char *)malloc(1024); if (!ch_buf) { printf(\"Chapel allocation failed\\n\"); exit(1); } "
                        "ch_buf[0] = 0; if (scanf(\" %%1023s\", ch_buf) != 1) ch_buf[0] = 0; v%d = ch_buf; }\n", sym->id);
            break;
        case HALT_STMT:
            emit(p, "{ const char *ch_halt = ");
            if (value) expr(p, value);
            else emit(p, "\"halt\"");
            emit(p, "; write(2, \"error: halt reached - \", 22); "
                    "write(2, ch_halt, (unsigned long)strlen(ch_halt)); "
                    "write(2, \"\\n\", 1); exit(1); }\n");
            break;
        /* AUDIT[RED] CHPL-11 (source): break/continue jump past free() of loop-local heap arrays */
        case BREAK_STMT:
            emit(p, "break;\n");
            break;
        case CONTINUE_STMT:
            emit(p, "continue;\n");
            break;
        case FOR_STMT: range_loop(p, s); break;
        case BLOCK: block(p, s->body); break;
        case RETURN_STMT:
            emit(p, "{\n");
            if (value) {
                emit(p, "%s result = ", ctype(p, value->type));
                expr(p, value);
                emit(p, ";\n");
            }
            for (Symbol *a = sym; a && !a->procedure; a = a->previous)
                if (a->domain && a->type && !a->borrowed && !a->stack_storage) emit(p, "free(v%d);\n", a->id);
            emit(p, "return%s; }\n", value ? " result" : "");
            break;
        case CALL_STMT:
            expr(p, value);
            emit(p, ";\n");
            break;
        case PROCEDURE: ch_error(p, s->token, "nested procedure");
        }
    }
    for (Stmt *d = first; d; d = d->next) {
        if (d->kind == DECL && d->symbol->type && d->symbol->domain && !d->symbol->borrowed)
            for (Symbol *a = d->symbol; a; a = a->next_array)
                if (!a->stack_storage) emit(p, "free(v%d);\n", a->id);
    }
}

/* GPU-auto-loop is opt-in. Work from resolved Chapel symbols so an
 * ordinary for or a reduction loop can never become a second grid. */
static bool grid_expr(Expr *e, Symbol *output, Symbol *iv) {
    if (!e) return true;
    switch (e->kind) {
    case LITERAL: return true;
    case VARIABLE: return !e->symbol->domain && !e->symbol->pointer;
    case INDEX:
        if (e->symbol == output)
            return e->left->kind == VARIABLE && e->left->symbol == iv && !e->right;
        return e->symbol->pointer && (e->symbol->immutable || e->symbol->shared) &&
               grid_expr(e->left, output, iv) && grid_expr(e->right, output, iv);
    case REDUCE:
        return e->right && grid_expr(e->left, output, iv) && grid_expr(e->right, output, iv);
    case UNARY: case CAST: case PACKED_LOAD: case MATH_CALL: case BINARY: case MINIMUM: case MAXIMUM:
        return grid_expr(e->left, output, iv) && grid_expr(e->right, output, iv);
    default: return false;
    }
}

/* Allow a named dot followed by left-associated FP32 additions. A bias
 * reads the current row and a residual reads the current output index.
 * Never fuse a read of another output or a second reduction. */
static bool matrix_additions(Expr *e, Stmt *rows, Symbol *input) {
    while (e->kind == BINARY && !strcmp(e->token.text, "+")) {
        Expr *a = e->right;
        if (a->kind != INDEX || a->type != F32 || !a->symbol->pointer ||
            !a->symbol->immutable || a->symbol->domain || a->symbol->view ||
            !((a->left->kind == VARIABLE && a->left->symbol == rows->symbol) ||
              grid_index(a->left, rows->body->symbol, rows->high->symbol, rows->symbol)))
            return false;
        e = e->left;
    }
    return e->kind == VARIABLE && e->symbol == input;
}

/* An inline activation can reuse the accumulated value (e.g. SiLU).
 * A per-token normalization scale can also multiply a projection. */
static bool matrix_activation(Expr *e, Stmt *rows, Symbol *input) {
    if (e->type != F32) return false;
    switch (e->kind) {
    case LITERAL: return true;
    case CAST: return e->left->kind == LITERAL;
    case VARIABLE: return e->symbol == input;
    case UNARY: case MATH_CALL: return matrix_activation(e->left, rows, input);
    case BINARY:
        if (e->right->kind == INDEX) {
            Expr *factor = e->right;
            if (!strcmp(e->token.text, "*"))
                return e->left->kind == VARIABLE && e->left->symbol == input &&
                       factor->symbol->pointer && factor->symbol->immutable && !factor->symbol->view &&
                       factor->type == F32 && factor->left->kind == VARIABLE &&
                       factor->left->symbol == rows->body->symbol;
            return matrix_additions(e, rows, input);
        }
        /* fall through */
    case MINIMUM: case MAXIMUM:
        return matrix_activation(e->left, rows, input) &&
               matrix_activation(e->right, rows, input);
    default: return false;
    }
}

/* Device views are unchecked descriptors. Require the store to cover the
 * declared axes exactly. The caller supplies non-overlapping strides. */
static bool output_axis(Expr *index, Symbol *iv, Expr *extent, Expr *bound) {
    return index && index->kind == VARIABLE && index->symbol == iv &&
           bound->kind == VARIABLE && extent->symbol == bound->symbol;
}

static bool matrix_output(Expr *target, Stmt *rows) {
    Stmt *batch = rows->body;
    Domain *view = target->symbol->view;
    if (!view) return grid_index(target->left, batch->symbol, rows->high->symbol, rows->symbol);
    return view->rank == 2 && output_axis(target->left, batch->symbol, view->hi[0], batch->high) &&
           output_axis(target->right, rows->symbol, view->hi[1], rows->high);
}

/* Preserve the resolved axes, storage conversions and scalar epilogue
 * together until the target chooses its matrix implementation. */
typedef struct {
    Stmt *batch, *dot, *store;
    Expr *x, *w;
    Symbol *features, *weights, *cols;
} MatrixPlan;

static bool matrix_plan(Stmt *rows, MatrixPlan *plan) {
    Stmt *batch = rows->body;
    if (!batch || batch->next || batch->kind != FOR_STMT || batch->domain || batch->inclusive ||
        !strcmp(batch->token.text, "for") || batch->value->kind != LITERAL ||
        strcmp(batch->value->token.text, "0") || batch->high->kind != VARIABLE ||
        batch->high->type != I32 || rows->high->kind != VARIABLE || rows->high->type != I32) return false;
    Stmt *dot = batch->body, *store = dot;
    Symbol *input = NULL;
    while (store && store->kind == DECL) {
        if (!store->symbol->immutable || store->symbol->type != F32 ||
            store->symbol->domain || !store->value ||
            (input && (!uses_symbol(store->value, input) ||
                       !matrix_activation(store->value, rows, input)))) return false;
        input = store->symbol;
        store = store->next;
    }
    if (!store || store->next || store->kind != ASSIGN || strcmp(store->token.text, "=") ||
        !store->symbol->pointer || store->symbol->type != F32 ||
        !store->target || store->target->kind != INDEX ||
        !matrix_output(store->target, rows)) return false;
    if (input && (!uses_symbol(store->value, input) ||
                  !matrix_activation(store->value, rows, input))) return false;
    Expr *sum = dot->value;
    if (sum->kind != REDUCE || strcmp(sum->token.text, "+") || sum->type != F32 || !sum->right || sum->right->kind != VARIABLE ||
        sum->right->type != I32) return false;
    Expr *mul = sum->left;
    if (mul->kind != BINARY || strcmp(mul->token.text, "*") ||
        !grid_matrix_input(mul->left, batch->symbol, sum) ||
        !grid_matrix_input(mul->right, rows->symbol, sum)) return false;
    Expr *x = mul->left, *w = mul->right;
    if (plan) *plan = (MatrixPlan){batch, dot, store, x, w,
        (x->kind == PACKED_LOAD ? x->left : x)->symbol,
        (w->kind == PACKED_LOAD ? w->left : w)->symbol, sum->right->symbol};
    return true;
}

static bool grid_matrix(Stmt *rows) {
    return matrix_plan(rows, NULL);
}

/* The parser rejects writes to captured scalars. A private accumulator
 * lives inside the grid-stride loop and is reset for each output. */
static bool grid_local(Stmt *s) {
    if (s->kind != DECL && !(s->kind == ASSIGN && s->target && s->target->kind == VARIABLE))
        return false;
    return !s->symbol->domain && !s->symbol->pointer;
}

#include "fusion.inc"
#include "rect_grid.inc"
#include "grid_multi.inc"

/* A uniform block loop keeps barriers outside the tail predicate, even
 * when only one thread owns an element of the last block. */
static void check_shared_grid(Parser *p, Stmt *loop) {
    Stmt *alloc = loop->body, *put = alloc->next, *sync = put ? put->next : NULL;
    Stmt *out = sync ? sync->next : NULL;
    if (g_cf.target_arch != ARCH_CUDA || !loop->block_size || loop->iterations || p->options->tuning ||
        p->options->schedule || g_cf.gpu_tensor_cores)
        ch_error(p, loop->token, "shared arrays require CUDA and a fixed @gpu.blockSize");
    if (!put || put->kind != ASSIGN || put->symbol != alloc->symbol || strcmp(put->token.text, "=") ||
        !sync || sync->kind != SYNC_THREADS || !out || out->next || out->kind != ASSIGN ||
        !out->symbol->pointer || out->symbol->shared || out->symbol->view || strcmp(out->token.text, "=") ||
        out->target->left->kind != VARIABLE || out->target->left->symbol != loop->symbol ||
        !grid_expr(put->target->left, NULL, loop->symbol) || !grid_expr(put->value, NULL, loop->symbol) ||
        !grid_expr(out->value, NULL, loop->symbol) || put->value->kind == REDUCE || out->value->kind == REDUCE ||
        uses_symbol(put->value, alloc->symbol) || uses_symbol(put->target->left, alloc->symbol))
        ch_error(p, loop->token, "expected shared store, syncThreads() and one output[i] assignment");
}

static void shared_grid(Parser *p, Stmt *loop) {
    Stmt *alloc = loop->body, *put = alloc->next, *out = put->next->next;
    const char *type = ctype(p, alloc->symbol->type);
    int iv = loop->symbol->id;
    emit(p, "%s *v%d = (%s *)cf_cuda_shared_bytes(%s);\n", type, alloc->symbol->id, type,
         alloc->value->token.text);
    emit(p, "long long ch_end = ");
    expr(p, loop->high);
    emit(p, ";\nlong long lane = cf_cuda_thread();\n"
            "long long base = (long long)__cf_tid() - lane;\n"
            "long long step = __cf_grid_threads();\n"
            "while (base < ch_end) {\n"
            "long long v%d = base + lane;\n"
            "if (lane < ch_end-base) { ", iv);
    expr(p, put->target);
    emit(p, " = ");
    expr(p, put->value);
    emit(p, "; }\ncf_cuda_barrier();\nif (lane < ch_end-base) { ");
    expr(p, out->target);
    emit(p, " = ");
    expr(p, out->value);
    emit(p, "; }\ncf_cuda_barrier();\nif (step >= ch_end-base) break; base += step; }\n");
}

static Stmt *simd_store(Stmt *loop);

static Stmt *grid_function(Parser *p) {
    if (!cf_target_gpu() || !(g_cf.cli_flags & CLI_GPU_AUTOLOOP)) return NULL;
    if (g_cf.cli_flags & (CLI_GPU_PERSIST | CLI_GPU_RUN))
        ch_error(p, p->token, "Chapel GPU forall requires a regular launch with device buffers");
    const char *name = cf_gpu_kernel_filter();
    Stmt *entry = NULL;
    for (Stmt *fn = p->functions; fn; fn = fn->next) {
        if (!fn->symbol->exported || (*name && strcmp(name, fn->symbol->name.text))) continue;
        if (entry) ch_error(p, fn->token, "select one Chapel export with --gpu-kernel");
        entry = fn;
    }
    if (!entry) ch_error(p, p->token, "Chapel GPU forall needs an exported kernel");
    if (!*name) cf_gpu_set_kernel_filter(entry->symbol->name.text);
    for (Symbol *a = entry->symbol->params; a; a = a->next_param)
        if (a->view && !a->immutable && (g_cf.target_arch != ARCH_CUDA || p->options->tuning))
            ch_error(p, a->name, "writable GPU views require CUDA without tuning");
    Stmt *loop = entry->body;
    if (loop && loop->kind == DECL && loop->domain && !loop->symbol->type && loop->next &&
        loop->next->kind == FOR_STMT && loop->next->domain == loop->domain) loop = loop->next;
    fuse_grid_stages(p, loop);
    if (g_cf.target_arch == ARCH_CUDA && p->options->row_lanes && (!loop || loop->kind != FOR_STMT || loop->domain ||
        loop->iterations || !loop->body || !simd_store(loop)))
        ch_error(p, entry->token, "--gpu-row-lanes requires a row reduction");
    if (loop && (loop->block_size || loop->iterations)) {
        if (g_cf.target_arch != ARCH_CUDA)
            ch_error(p, loop->token, "GPU loop attributes currently require CUDA");
        if (loop->iterations && (loop->domain || g_cf.gpu_tensor_cores || p->options->schedule == CH_SCHEDULE_WARP))
            ch_error(p, loop->token, "itersPerThread requires a one-dimensional thread schedule");
        if (loop->block_size % 32 && p->options->schedule == CH_SCHEDULE_WARP)
            ch_error(p, loop->token, "warp schedule requires a multiple of 32 threads");
        g_cf.gpu_required_threads = loop->block_size;
    }
    if (entry->symbol->type == VOID_TYPE && loop && !loop->next && loop->kind == FOR_STMT &&
        rectangular_grid(loop)) {
        if (p->options->tuning || p->options->schedule || g_cf.gpu_tensor_cores)
            ch_error(p, loop->token, "rectangular GPU grid requires elementwise scheduling");
        entry->body = loop;
        return entry;
    }
    if (entry->symbol->type != VOID_TYPE || !loop || loop->next || loop->kind != FOR_STMT ||
        (strcmp(loop->token.text, "forall") && strcmp(loop->token.text, "foreach")) ||
        loop->domain || loop->inclusive ||
        loop->value->kind != LITERAL || strcmp(loop->value->token.text, "0") ||
        (loop->high->kind != VARIABLE && loop->high->kind != LITERAL))
        ch_error(p, entry->token, "expected a single forall i in 0..<n in a void GPU export");

    if (loop->body && loop->body->kind == SHARED_ARRAY) {
        check_shared_grid(p, loop);
        return entry;
    }
    if (grid_matrix(loop)) return entry;
    if (grid_multi_loop(loop)) return entry;

    /* Only a single thread may own a read-modify-write element. Keep
     * reductions read-only, since a whole warp can read the same row. */
    Stmt *store = loop->body;
    bool inplace = g_cf.target_arch == ARCH_CUDA;
    while (store && grid_local(store)) {
        if (store->value && store->value->kind == REDUCE) inplace = false;
        store = store->next;
    }
    if (!store || store->next || store->kind != ASSIGN || strcmp(store->token.text, "=") ||
        !store->symbol->pointer || !store->target || store->target->kind != INDEX ||
        store->target->left->kind != VARIABLE || store->target->left->symbol != loop->symbol)
        ch_error(p, loop->token, "GPU forall needs local scalars and one output[i] = expression");
    Domain *view = store->symbol->view;
    if (view && (view->rank != 1 || !output_axis(store->target->left, loop->symbol, view->hi[0], loop->high)))
        ch_error(p, loop->token, "expected output view matching the loop extent");
    if (store->value->kind == REDUCE) inplace = false;
    for (Stmt *s = loop->body; s; s = s->next)
        if (!grid_expr(s->value, inplace ? store->symbol : NULL, loop->symbol))
            ch_error(p, loop->token, "GPU forall requires independent iterations and read-only inputs");
    return entry;
}

/* A named reduction and a direct store use the same schedule. Every
 * intermediate reduction must produce a scalar valid in all lanes. */
static Stmt *simd_store(Stmt *loop) {
    bool found = false;
    for (Stmt *s = loop->body; s; s = s->next) {
        Expr *e = s->value;
        if (e && e->kind == REDUCE) {
            if (strcmp(e->token.text, "+") || e->type != F32 || !e->right ||
                (e->right->type != I32 && e->right->type != I64)) return NULL;
            found = true;
        }
        if (!s->next && found)
            return s->kind == ASSIGN && s->target && s->symbol->pointer ? s : NULL;
    }
    return NULL;
}

static void cuda_matrix_dot(Parser *p, int weight, int input, const char *type, bool aligned) {
    bool pipeline = p->options->async_tiles && aligned;
    if (pipeline)
        emit(p, "const unsigned *plane = (const unsigned *)(v%d+tile*ch_k)+cf_cuda_lane();\n"
                "cf_cuda_mma_prefetch(plane,0);\n", weight);
    emit(p, "for (long long k=0; k<ch_k; k+=16) {\n");
    if (pipeline) {
        emit(p, "unsigned page = k & 16;\n"
                "if (k+16 < ch_k) {\n"
                "cf_cuda_mma_prefetch(plane+(k+16)*8,page^16);\n"
                "cf_cuda_mma_wait_next();\n"
                "} else cf_cuda_mma_drain();\n"
                "unsigned long long a01=cf_cuda_mma_pair(page), a23=cf_cuda_mma_pair(page+8);\n");
    } else if (g_cf.gpu_packed_mma) {
        emit(p, "const unsigned *a=(const unsigned *)(v%d+tile*ch_k+k*16)+cf_cuda_lane();\n"
                "unsigned long long a01=a[0]|((unsigned long long)a[32]<<32);\n"
                "unsigned long long a23=a[64]|((unsigned long long)a[96]<<32);\n", weight);
    } else {
        emit(p, "long long lo=r<ch_rows?r:0, hi=r+8<ch_rows?r+8:0;\n"
                "const unsigned *a=(const unsigned *)(v%d+lo*ch_k+k)+pair;\n"
                "const unsigned *d=(const unsigned *)(v%d+hi*ch_k+k)+pair;\n"
                "unsigned long long a01=a[0]|((unsigned long long)d[0]<<32);\n"
                "unsigned long long a23=a[4]|((unsigned long long)d[4]<<32);\n", weight, weight);
    }
    emit(p, "const float *b=v%d+input*ch_k+k+2*pair;\n", input);
    if (aligned) {
        emit(p, "unsigned long long x0=cf_cuda_load_f32x2(b), x1=cf_cuda_load_f32x2(b+8);\n"
                "unsigned long long b01=cf_cuda_pack_%s(cf_cuda_uint_as_float(x0),"
                "cf_cuda_uint_as_float(x0>>32))|"
                "((unsigned long long)cf_cuda_pack_%s(cf_cuda_uint_as_float(x1),"
                "cf_cuda_uint_as_float(x1>>32))<<32);\n", type, type);
    } else {
        emit(p, "unsigned long long b01=cf_cuda_pack_%s(b[0],b[1])|"
                "((unsigned long long)cf_cuda_pack_%s(b[8],b[9])<<32);\n", type, type);
    }
    emit(p, "cf_cuda_mma_accum_%s(a01,a23,b01);\n}\n", type);
}

/* A warp owns 16 weight rows by eight activations. Each lane supplies
 * two adjacent K values for rows g,g+8 and columns k,k+8. Reuse the
 * checked Chapel store expression for the optional FP32 epilogue. */
static void cuda_matrix(Parser *p, Stmt *rows) {
    MatrixPlan plan;
    if (!matrix_plan(rows, &plan))
        ch_error(p, rows->token, "--gpu-tensor-cores requires a batched matrix projection");
    Stmt *batch = plan.batch, *dot = plan.dot;
    Expr *x = plan.x, *w = plan.w;
    if (x->kind != INDEX || w->kind != PACKED_LOAD)
        ch_error(p, dot->token, "--gpu-tensor-cores requires FP32 activations and BF16 or FP16 weights");
    const char *type = !strcmp(w->token.text, "__builtin_cfabric_fp16") ? "f16" : "bf16";
    int weight = plan.weights->id;
    emit(p, "long long ch_rows=v%d, ch_batch=v%d, ch_k=v%d;\n",
         rows->high->symbol->id, batch->high->symbol->id, plan.cols->id);
    emit(p, "if (ch_rows>0 && ch_batch>0 && ch_k>0 && !(ch_k&15) && "
            "!((unsigned long long)v%d&3) && !(cf_cuda_block_size()&31)) {\n"
            "unsigned g=cf_cuda_lane()/4, pair=cf_cuda_lane()%%4;\n"
            "for (long long base=0; base<ch_batch; base+=8) {\n"
            "long long input=base+g<ch_batch ? base+g : base;\n"
            "for (long long tile=(__cf_tid()/32)*16; tile<ch_rows; "
            "tile+=(__cf_grid_threads()/32)*16) {\n"
            "long long r=tile+g;\n"
            "cf_cuda_mma_zero();\n", weight);
    if (g_cf.gpu_packed_mma) {
        p->packed_weight = w;
    }
    bool paired = g_cf.gpu_packed_mma && !p->options->mma_scalar_loads;
    if (paired) {
        /* K is a multiple of 16 and each lane starts on an even column.
         * Select once per tile and preserve MMA rounding on shifted views. */
        emit(p, "if (!((unsigned long long)v%d&7)%s) {\n", x->symbol->id,
             p->options->async_tiles ? " && cf_cuda_block_size() <= 256 && ch_k >= 32" : "");
        cuda_matrix_dot(p, weight, x->symbol->id, type, true);
        emit(p, "} else {\n");
    }
    cuda_matrix_dot(p, weight, x->symbol->id, type, false);
    if (paired) emit(p, "}\n");
    for (int i = 0; i < 4; i++) {
        emit(p, "{ long long v%d=r+%d, v%d=base+pair*2+%d;\n"
                "if (v%d<ch_batch && v%d<ch_rows) {\n", rows->symbol->id, i/2*8,
                batch->symbol->id, i%2, batch->symbol->id, rows->symbol->id);
        if (dot->kind == DECL) {
            emit(p, "float v%d=cf_cuda_mma_read(%d);\n", dot->symbol->id, i);
            lower_statements(p, dot->next, NULL);
        } else {
            expr(p, dot->target);
            emit(p, " = cf_cuda_mma_read(%d);\n", i);
        }
        emit(p, "} }\n");
    }
    emit(p, "} }\nreturn;\n}\n");
}

/* The Thor crossover tracks the bytes of weights read by a row. Only
 * dispatch on a single dot with a grid-uniform bound available before
 * the row loop. A row-local value cannot select a converged shuffle. */
static Expr *cuda_row_bound(Stmt *loop, int *cutoff) {
    Expr *bound = NULL;
    for (Stmt *s = loop->body; s; s = s->next) {
        Expr *sum = s->value;
        if (!sum || sum->kind != REDUCE) continue;
        if (bound || !row_dot_shape(sum)) return NULL;
        bound = sum->right;
        if (bound->kind != LITERAL && !(bound->kind == VARIABLE &&
            bound->symbol->id < loop->symbol->id)) return NULL;
        *cutoff = ch_cuda_thread_cutoff(sum->left->right->kind == PACKED_LOAD);
    }
    return bound;
}

static void grid_loop(Parser *p, Stmt *loop) {
    if (loop->body->kind == SHARED_ARRAY) { shared_grid(p, loop); return; }
    if (loop->domain) { rectangular_loop(p, loop); return; }
    if (g_cf.gpu_tensor_cores) cuda_matrix(p, loop);
    int iv = loop->symbol->id;
    emit(p, "long long ch_end = ");
    expr(p, loop->high);
    emit(p, ";\nlong long ch_step = (long long)__cf_grid_threads();\n"
            "long long v%d = (long long)__cf_tid();\n", iv);
    if (loop->iterations) {
        /* Assign consecutive logical iterations to a single thread.
         * Compute the final partial group's size before adding its base. */
        emit(p, "if (ch_end <= 0) return;\n"
                "long long ch_groups = 1 + (ch_end-1)/%u;\n"
                "for (long long group=v%d; group<ch_groups; group+=ch_step) {\n"
                "long long base = group * %u;\n"
                "for (long long j=0; j<%u && j<ch_end-base; j++) { v%d = base+j;\n",
             loop->iterations, iv, loop->iterations, loop->iterations, iv);
        statements(p, loop->body);
        emit(p, "} if (ch_step >= ch_groups-group) break; }\n");
        return;
    }
    /* Each full warp owns one output and walks adjacent reduction indices.
     * With a partial warp, use the regular one-thread-per-output schedule.
     * Every lane, including lanes with no elements, must reach the shuffle. */
    ChapelSchedule schedule = p->options->schedule;
    Stmt *warp_store = g_cf.target_arch == ARCH_CUDA && schedule != CH_SCHEDULE_THREAD ?
                       simd_store(loop) : NULL;
    int cutoff = 0;
    Expr *bound = warp_store && schedule == CH_SCHEDULE_AUTO ? cuda_row_bound(loop, &cutoff) : NULL;
    if (bound && bound->kind == LITERAL) {
        int64_t cols = strtoll(bound->token.text, NULL, 10);
        if (cols <= cutoff) warp_store = NULL;
        /* Only the crossover range needs the runtime row count. */
        if (!warp_store || cols > 48 || cols == 32) bound = NULL;
    }
    if (warp_store) {
        emit(p, "long long ch_lane = 0, ch_width = 1;\n"
                "if ((cf_cuda_block_size() & 31) == 0");
        if (bound) {
            emit(p, " && ");
            expr(p, bound);
            /* On Thor, many independent short rows hide latency better
             * than a warp reduction. Keep aligned FP32 width 32 on warps. */
            emit(p, " > %d && (ch_end < 16384 || ", cutoff);
            expr(p, bound);
            emit(p, " > 48");
            if (cutoff == 16) {
                emit(p, " || ");
                expr(p, bound);
                emit(p, " == 32");
            }
            emit(p, ")");
        }
        unsigned lanes = p->options->row_lanes;
        if (lanes) {
            unsigned shift = lanes == 4 ? 2 : lanes == 8 ? 3 : 4;
            emit(p, ") {\nch_width = %u; ch_lane = cf_cuda_lane() & %u;\n"
                    "ch_step >>= %u; v%d >>= %u;\n}\n", lanes, lanes-1, shift, iv, shift);
        } else emit(p, ") {\nch_width = 32; ch_lane = cf_cuda_lane();\n"
                       "ch_step >>= 5; v%d >>= 5;\n}\n", iv);
    }
    emit(p, "while (v%d < ch_end) {\n", iv);
    lower_statements(p, loop->body, warp_store);
    /* Do not advance past INT64_MAX, even for an overprovisioned grid. */
    emit(p, "if (ch_step >= ch_end - v%d) break;\nv%d += ch_step;\n}\n", iv, iv);
}

/* Extents fit the current i32 affine proof domain. Do the subtraction
 * unsigned so empty ranges and extreme signed endpoints cannot overflow. */
static const char array_runtime[] =
    "extern void *calloc(unsigned long long, unsigned long long);\n"
    "extern void free(void *); extern void exit(int);\n"
    "static inline int ch_extent(long long lo, long long hi, int inclusive) {\n"
    "  if (hi < lo) return 0;\n"
    "  unsigned long long n = (unsigned long long)hi - (unsigned long long)lo;\n"
    "  if (n > 2147483647ULL - inclusive) { printf(\"Chapel domain too large\\n\"); exit(1); }\n"
    "  return (int)n + inclusive;\n"
    "}\n"
    "static inline long long ch_index(long long i, long long lo, int n) {\n"
    "  unsigned long long j = (unsigned long long)i - (unsigned long long)lo;\n"
    "  if (j >= (unsigned long long)n) { printf(\"Chapel index out of bounds\\n\"); exit(1); }\n"
    "  return j;\n"
    "}\n"
    "static inline long long ch_slice(long long start, int count, long long lo, int n) {\n"
    "  if (!count) return 0;\n"
    "  long long j = ch_index(start, lo, n);\n"
    "  if (j + count > n) { printf(\"Chapel slice out of bounds\\n\"); exit(1); }\n"
    "  return j;\n"
    "}\n"
    "static void *ch_alloc(long long n, unsigned long long width) {\n"
    "  if (n == 0) return 0;\n"
    "  if ((unsigned long long)n > 9223372036854775807ULL / width) exit(1);\n"
    "  void *a = calloc(n, width);\n"
    "  if (!a) { printf(\"Chapel allocation failed\\n\"); exit(1); }\n"
    "  return a;\n"
    "}\n";

void ch_lower(Parser *p) {
    Stmt *grid = grid_function(p);
    if (grid) emit(p, "extern unsigned long long __cf_tid(void); "
                      "extern unsigned long long __cf_grid_threads(void);\n");
    if (grid && g_cf.target_arch == ARCH_CUDA)
        emit(p, "extern void *cf_cuda_shared_bytes(unsigned long long); extern unsigned cf_cuda_thread(void); "
                "extern void cf_cuda_barrier(void); "
                "extern unsigned cf_cuda_block_size(void); extern unsigned cf_cuda_lane(void); "
                "extern float cf_cuda_warp_sum(float);\n");
    if (grid && g_cf.target_arch == ARCH_CUDA && p->options->row_lanes)
        emit(p, "extern float %s(float);\n", group_sum(p));
    if (grid && p->options->async_tiles)
        emit(p, "extern void cf_cuda_mma_prefetch(const unsigned *, unsigned);\n"
                "extern void cf_cuda_mma_wait_next(void); extern void cf_cuda_mma_drain(void);\n"
                "extern unsigned long long cf_cuda_mma_pair(unsigned);\n");
    if (grid && g_cf.gpu_tensor_cores)
        emit(p, "extern void cf_cuda_mma_zero(void); extern float cf_cuda_mma_read(unsigned);\n"
                "extern unsigned long long cf_cuda_load_f32x2(const float *);\n"
                "extern float cf_cuda_uint_as_float(unsigned);\n"
                "extern unsigned cf_cuda_pack_bf16(float,float), cf_cuda_pack_f16(float,float);\n"
                "extern void cf_cuda_mma_accum_f16(unsigned long long,unsigned long long,unsigned long long);\n"
                "extern void cf_cuda_mma_accum_bf16(unsigned long long,unsigned long long,unsigned long long);\n");
    emit(p, "extern int printf(const char *, ...);\n");
    emit(p, "extern void exit(int);\n");
    if (p->math_used) emit(p, "extern float sqrtf(float); extern double sqrt(double);\n"
                          "extern float expf(float); extern double exp(double);\n"
                          "extern float sinf(float); extern double sin(double);\n"
                          "extern float cosf(float); extern double cos(double);\n"
                          "extern float tanf(float); extern double tan(double);\n"
                          "extern float logf(float); extern double log(double);\n"
                          "extern float log2f(float); extern double log2(double);\n"
                          "extern float log10f(float); extern double log10(double);\n"
                          "extern float atan2f(float, float); extern double atan2(double, double);\n"
                          "extern float powf(float, float); extern double pow(double, double);\n"
                          "extern float fabsf(float); extern double fabs(double);\n"
                          "extern float floorf(float); extern double floor(double);\n"
                          "extern float ceilf(float); extern double ceil(double);\n"
                          "extern float roundf(float); extern double round(double);\n"
                          "extern float truncf(float); extern double trunc(double);\n"
                          "extern long long llabs(long long);\n");
    if (p->read_used) emit(p, "extern int scanf(const char *, ...);\n");
    if (p->halt_used) emit(p, "extern long write(int, const void *, unsigned long);\n"
        "extern unsigned long strlen(const char *);\n");
    unsigned str_ops = p->str_ops;
    bool str_malloc = (str_ops & (STR_CAT | STR_STRIP | STR_TOSTR)) != 0 || p->read_used;
    bool str_length = (str_ops & (STR_LEN | STR_CAT | STR_INDEX | STR_FIND | STR_COUNT |
                                  STR_STRIP | STR_STARTS | STR_ENDS | STR_TOSTR)) != 0;
    if (str_length) emit(p, "extern unsigned long strlen(const char *);\n");
    if (str_ops & STR_CMP) emit(p, "extern int strcmp(const char *, const char *);\n");
    if (str_malloc) emit(p, "extern void *malloc(unsigned long);\n");
    if (str_ops & (STR_CAT | STR_STRIP)) emit(p, "extern void *memcpy(void *, const void *, unsigned long);\n");
    if (str_ops & STR_STARTS) emit(p, "extern int strncmp(const char *, const char *, unsigned long);\n");
    if (str_ops & (STR_FIND | STR_COUNT)) emit(p, "extern char *strstr(const char *, const char *);\n");
    if (str_ops & STR_ENDS) emit(p, "extern int memcmp(const void *, const void *, unsigned long);\n");
    if (str_ops & STR_TOSTR) emit(p, "extern int sprintf(char *, const char *, ...);\n");
    if (str_ops & STR_FROMSTR) emit(p, "extern long long strtoll(const char *, char **, int);\n"
                                       "extern double strtod(const char *, char **);\n");
    if (str_ops & STR_CAT) emit(p,
        "static inline const char *ch_strcat(const char *a, const char *b) {\n"
        "  unsigned long na = strlen(a), nb = strlen(b);\n"
        "  char *r = (char *)malloc(na + nb + 1);\n"
        "  if (!r) { printf(\"Chapel allocation failed\\n\"); exit(1); }\n"
        "  memcpy(r, a, na); memcpy(r + na, b, nb + 1);\n"
        "  return r;\n"
        "}\n");
    if (str_ops & STR_TOSTR) emit(p,
        "static inline const char *ch_int_to_str(long long v) {\n"
        "  char *r = (char *)malloc(32);\n"
        "  if (!r) { printf(\"Chapel allocation failed\\n\"); exit(1); }\n"
        "  sprintf(r, \"%%lld\", v);\n"
        "  return r;\n"
        "}\n");
    if (str_ops & STR_TOSTR) emit(p,
        "static inline const char *ch_real_to_str(double v) {\n"
        "  char *r = (char *)malloc(48);\n"
        "  if (!r) { printf(\"Chapel allocation failed\\n\"); exit(1); }\n"
        "  sprintf(r, \"%%g\", v);\n"
        "  for (char *p = r; *p; p++) if (*p == '.' || *p == 'e' || *p == 'E') return r;\n"
        "  unsigned long n = strlen(r);\n"
        "  r[n] = '.'; r[n + 1] = '0'; r[n + 2] = 0;\n"
        "  return r;\n"
        "}\n");
    if (str_ops & STR_FROMSTR) emit(p,
        "static inline long long ch_str_to_int(const char *s) {\n"
        "  char *end = 0;\n"
        "  while (*s == ' ' || *s == '\\t' || *s == '\\n') s++;\n"
        "  long long v = strtoll(s, &end, 10);\n"
        "  if (end == s) { printf(\"Chapel string to integer conversion failed\\n\"); exit(1); }\n"
        "  return v;\n"
        "}\n");
    if (str_ops & STR_FROMSTR) emit(p,
        "static inline double ch_str_to_real(const char *s) {\n"
        "  char *end = 0;\n"
        "  while (*s == ' ' || *s == '\\t' || *s == '\\n') s++;\n"
        "  double v = strtod(s, &end);\n"
        "  if (end == s) { printf(\"Chapel string to real conversion failed\\n\"); exit(1); }\n"
        "  return v;\n"
        "}\n");
    if (str_ops & STR_FIND) emit(p,
        "static inline long long ch_strfind(const char *s, const char *sub) {\n"
        "  const char *at = strstr(s, sub);\n"
        "  return at ? (long long)(at - s) : -1;\n"
        "}\n");
    if (str_ops & STR_COUNT) emit(p,
        "static inline long long ch_strcount(const char *s, const char *sub) {\n"
        "  unsigned long n = strlen(sub), count = 0;\n"
        "  if (!n) return 0;\n"
        "  for (const char *at = s; (at = strstr(at, sub)); at += n) count++;\n"
        "  return (long long)count;\n"
        "}\n");
    if (str_ops & STR_STRIP) emit(p,
        "static inline const char *ch_strstrip(const char *s) {\n"
        "  unsigned long start = 0, end = strlen(s);\n"
        "  for (; start < end && (s[start] == ' ' || s[start] == '\\t' || s[start] == '\\n' || s[start] == '\\r'); start++);\n"
        "  for (; end > start && (s[end-1] == ' ' || s[end-1] == '\\t' || s[end-1] == '\\n' || s[end-1] == '\\r'); end--);\n"
        "  unsigned long n = end - start;\n"
        "  char *r = (char *)malloc(n + 1);\n"
        "  if (!r) { printf(\"Chapel allocation failed\\n\"); exit(1); }\n"
        "  memcpy(r, s + start, n); r[n] = 0;\n"
        "  return r;\n"
        "}\n");
    if (str_ops & STR_ENDS) emit(p,
        "static inline int ch_strends(const char *s, const char *suffix) {\n"
        "  unsigned long n = strlen(s), m = strlen(suffix);\n"
        "  return m <= n && !memcmp(s + n - m, suffix, m);\n"
        "}\n");
    /* AUDIT[BLACK] CHPL-09 (verified): ch_strat 64-slot static ring buffer clobbers live chars */
    if (str_ops & STR_INDEX) emit(p,
        "static inline const char *ch_strat(const char *s, long long i) {\n"
        "  static char ring[64][2];\n"
        "  static unsigned slot = 0;\n"
        "  unsigned long n = strlen(s);\n"
        "  if (i < 0 || (unsigned long)i >= n) { printf(\"Chapel string index out of bounds\\n\"); exit(1); }\n"
        "  slot = (slot + 1) & 63;\n"
        "  ring[slot][0] = s[i]; ring[slot][1] = 0;\n"
        "  return ring[slot];\n"
        "}\n");
    if (p->pow_used) emit(p, "extern float powf(float, float); extern double pow(double, double);\n"
        "static inline long long ch_pow_ll(long long a, long long b) {\n"
        "  if (b < 0) return a == 1 ? 1 : a == -1 ? ((b & 1) ? -1 : 1) : 0;\n"
        "  long long r = 1;\n"
        "  while (b) { if (b & 1) r *= a; b >>= 1; if (b) a *= a; }\n"
        "  return r;\n"
        "}\n");
    if (p->arrays && !grid) emit(p, "%s", array_runtime);
    for (Type t = I32; t <= F64; t++) {
        const char *ty = ctype(p, t);
        if (p->max_used[t]) emit(p, "static inline %s ch_max%d(%s a, %s b) { return a > b ? a : b; }\n", ty, t, ty, ty);
        if (p->min_used[t]) emit(p, "static inline %s ch_min%d(%s a, %s b) { return a < b ? a : b; }\n", ty, t, ty, ty);
    }
    Symbol *entry = NULL;
    bool library = false;
    for (Stmt *fn = p->functions; fn; fn = fn->next) {
        Symbol *sym = fn->symbol;
        if (!strcmp(sym->name.text, "main")) {
            if (p->main || sym->params || sym->exported)
                ch_error(p, sym->name, "unsupported main signature or module initialization");
            entry = sym;
        }
        if (sym->exported) library = true;
        emit(p, "%s ", ctype(p, sym->type));
        proc_name(p, sym);
        emit(p, "(");
        if (!sym->params) emit(p, "void");
        for (Symbol *a = sym->params; a; a = a->next_param) {
            if (a != sym->params) emit(p, ", ");
            if (a->pointer && a->immutable) emit(p, "const ");
            emit(p, "%s %sv%d", ctype(p, a->type), a->domain || a->pointer || a->borrowed ? "*" : "", a->id);
            if (a->view) {
                emit(p, ", long long off%d", a->id);
                for (int i = 0; i < a->view->rank; i++)
                    emit(p, ", long long stride%d_%d", a->id, i);
            }
            if (a->strided)
                for (int i = 0; i < a->domain->rank; i++)
                    emit(p, ", long long stride%d_%d", a->id, i);
            if (a->query)
                for (int i = 0; i < a->domain->rank; i++)
                    emit(p, ", long long lo%d_%d, int n%d_%d", a->domain->id, i, a->domain->id, i);
        }
        emit(p, ") {\n");
        for (Symbol *a = sym->params; a; a = a->next_param)
            if (a->query) domain_size(p, a->domain);
        p->stack_bytes = 0;
        if (fn == grid) grid_loop(p, fn->body);
        else statements(p, fn->body);
        emit(p, "}\n");
    }
    if (!entry && !p->main && library) return;
    p->stack_bytes = 0;
    emit(p, "int main(void) {\n");
    if (entry) {
        if (entry->type != VOID_TYPE) emit(p, "return ");
        proc_name(p, entry);
        emit(p, "();\n");
    } else statements(p, p->main);
    emit(p, "return 0;\n}\n");
}

#include "metal.inc"
#include "hip.inc"

static void check_profile_ptx(Parser *p) {
    if (!p->options->profile_ptx) return;
    uint8_t digest[32];
    cf_sha256(cf_gpu_source(), cf_gpu_source_len(), digest);
    char actual[65];
    for (int i = 0; i < 32; i++) sprintf(actual + 2*i, "%02x", digest[i]);
    if (p->options->profile_threads) {
        const char *directive = strstr(cf_gpu_source(), " .reqntid ");
        unsigned threads = directive ? strtoul(directive + strlen(" .reqntid "), NULL, 10) : 0;
        if (threads && threads != p->options->profile_threads)
            ch_error(p, p->token, "--gpu-profile launch conflicts with @gpu.blockSize");
    }
    if (strcmp(actual, p->options->profile_ptx))
        ch_error(p, p->token, "--gpu-profile does not match the generated PTX, retune this projection");
}

static void check_tuning_abi(Parser *p) {
    Stmt *entry = grid_function(p);
    Symbol *arg = entry->symbol->params;
    Type expected[] = {p->options->packed_features ? U16 : F32,
                       p->options->packed_weights ? U16 : F32, F32, I32, I32, I32};
    bool batch = p->options->tuning_batch;
    int count = batch ? 6 : 5;
    Symbol *args[6];
    for (int i = 0; i < count; i++, arg = arg->next_param) {
        args[i] = arg;
        if (!arg || arg->type != expected[i] || arg->pointer != (i < 3) ||
            (i < 3 && arg->immutable != (i < 2)) || arg->view || arg->domain || arg->borrowed ||
            (i == 3 && (entry->body->high->kind != VARIABLE || entry->body->high->symbol != arg)) ||
            (i + 1 == count && arg->next_param))
            ch_error(p, entry->token, batch ? "--gpu-batch expects (x, weights, output, rows, cols, batch)" :
                     "--gpu-tune expects a vector projection (x, weights, output, rows, cols)");
    }
    if (batch) {
        Stmt *loop = entry->body->body;
        if (!grid_matrix(entry->body) || loop->high->symbol != args[5] ||
            loop->body->kind != ASSIGN || loop->body->value->right->symbol != args[4])
            ch_error(p, entry->token, "--gpu-batch requires a dense batched dot product");
        Expr *product = loop->body->value->left;
        Expr *x = product->left, *w = product->right;
        if (g_cf.gpu_tensor_cores && (x->kind != INDEX || w->kind != PACKED_LOAD ||
            strcmp(w->token.text, "__builtin_cfabric_bf16")))
            ch_error(p, entry->token, "tensor-core tuning requires FP32 activations and packed BF16 weights");
        if (x->kind == PACKED_LOAD) x = x->left;
        if (w->kind == PACKED_LOAD) w = w->left;
        if (x->symbol != args[0] || w->symbol != args[1])
            ch_error(p, entry->token, "--gpu-batch expects features before weights");
    }
    if (!batch && grid_matrix(entry->body))
        ch_error(p, entry->token, "batched projections require --gpu-batch");
    if (p->options->schedule == CH_SCHEDULE_WARP && !simd_store(entry->body))
        ch_error(p, entry->token, "--gpu-tune warp schedule needs a row reduction");
}

void chapel_compile_pipeline(const char *source, const char *path, const ChapelOptions *options) {
    Parser p = {.options = options, .path = path, .cursor = source, .line_start = source, .line = 1};
    ch_parse(&p);
    if (options->tuning) check_tuning_abi(&p);
    const char *cache = options->cache_dir ? ch_cache_path(&p, source) : NULL;
    if (cache && ch_cache_load(cache)) {
        check_profile_ptx(&p);
        ch_destroy(&p);
        return;
    }
    ch_lower(&p);
    /* AUDIT[ORANGE] CHPL-15 (source): raw getenv bypasses --safe; use Sort/Random/etc silent no-ops */
    if (getenv("CF_CHAPEL_DUMP_C")) fputs(p.code, stderr);
    Parser structured = {.metal = g_cf.target_arch == ARCH_METAL, .options = options, .next_id = p.next_id};
    if ((structured.metal || g_cf.target_arch == ARCH_HIP) && !(g_cf.cli_flags & CLI_OVERFLOW)) {
        Stmt *grid = grid_function(&p);
        if (grid && !grid->body->domain) {
            if (structured.metal) metal_grid(&structured, grid);
            else hip_matrix(&structured, grid);
        }
    }
    if (g_cf.target_arch == ARCH_HIP && !structured.code &&
        (options->row_lanes || options->token_tile || options->schedule || options->wmma))
        cf_die(0, "HIP scheduling requires a dense batched projection");
    g_cf.structured_grid_body = structured.code;
    cf_compile_pipeline(p.code);
    g_cf.gpu_required_threads = 0;
    g_cf.structured_grid_body = NULL;
    g_cf.gpu_bf16_batch = false;
    free(structured.code);
    check_profile_ptx(&p);
    if (cache) ch_cache_store(cache);
    ch_destroy(&p);
}

#include "resident.inc"
