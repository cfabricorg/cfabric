#include "internal.h"
#include "cfabric_ir.h"
#include "diag.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>

/* Bindings use the lexical indices assigned in check.c. Immutable scalars
 * stay on wires. Mutable scalars and control-flow joins use flip-flops.
 * Slices and wide integers have two components. Records and fixed arrays
 * live in addressable storage owned by the caller or current frame. */
typedef uint16_t Wire;
typedef struct {
    RsTypeKind kind;
    int id;
    RsTypeKind elem;
    int elem_id;
    size_t len;
} Type;

typedef struct {
    Type type;
    Wire w, hi; /* hi also caches a packed word for immutable byte arrays */
} Value;


typedef struct {
    Value value;
    bool slots;
    Wire live;
    int drop;
    int fn_id; /* 1-based function index when bound to a function item */
} Binding;

typedef struct Loop {
    struct Loop *parent;
    const RsStmt *stmt;
    unsigned base, next, end;
} Loop;

typedef struct {
    uint32_t size, align;
    uint32_t *offsets;
    bool busy;
} Layout;

typedef struct {
    RsModule *mod;
    const RsFn *fn;
    IPCore *core;
    Layout *records, *tuples, *enums;
    int *drops;
    int *fn_core; /* fn index -> core id, -1 for external functions */
    int *fn_ext;  /* fn index -> extern id, -1 until registered */
    bool *evaluating;
    Binding locals[256];
    const char *local_names[256];
    size_t local_name_lens[256];
    unsigned count;
    Loop *loop;
    Wire result;
    unsigned unroll;
    RsSpan span;
} Lower;

static Value expression(Lower *l, const RsExpr *e);
static Value block(Lower *l, const RsBlock *b, Type expected);
static void statement(Lower *l, const RsStmt *s);
static void return_value(Lower *l, Value v);

static const char *s_cur_fn = "";
static int s_cur_line = 0;
static bool named(const char *s, size_t n, const char *name) {
    return n == strlen(name) && !memcmp(s, name, n);
}

static Type type(RsTypeKind kind, int id) { return (Type){.kind = kind, .id = id}; }
static Type tuple_elem_type(const RsTupleDef *td, size_t i) {
    return (Type){td->types[i], td->struct_ids[i], td->elem_types[i],
                  td->elem_struct_ids[i], td->array_lens[i]};
}
static Type scalar(RsTypeKind kind) { return type(kind, -1); }
static Type expr_type(const RsExpr *e) {
    return (Type){e->type, e->struct_id, e->elem_type, e->elem_struct_id, e->array_len};
}
static Type field_type(const RsStructField *f) {
    return (Type){f->type, f->struct_id, f->elem_type, f->elem_struct_id, f->array_len};
}
static Type param_type(const RsParam *p) {
    return (Type){p->type, p->struct_id, p->elem_type, p->elem_struct_id, p->array_len};
}
static Type variant_type(const RsEnumVariant *v) {
    return (Type){v->payload_type, v->payload_struct_id, v->payload_elem_type,
                  v->payload_elem_struct_id, v->payload_array_len};
}
static Type element(Lower *l, Type t) {
    if (t.kind == RS_TY_SLICE) {
        const RsSliceDef *s = &l->mod->slices[t.id];
        return type(s->elem_type, s->elem_struct_id);
    }
    if (t.kind == RS_TY_PTR) {
        const RsPtrDef *p = &l->mod->ptrs[t.id];
        return type(p->elem_type, p->elem_struct_id);
    }
    return type(t.elem, t.elem_id);
}
static Value value(Type t, Wire w) { return (Value){t, w, WIRE_NONE}; }
static Value unit(void) { return value(scalar(RS_TY_VOID), WIRE_NONE); }
static bool wide(Type t) { return t.kind == RS_TY_I128 || t.kind == RS_TY_U128; }
static bool pair(Type t) { return wide(t) || t.kind == RS_TY_SLICE || t.kind == RS_TY_DYN; }
static bool fp(Type t) { return t.kind == RS_TY_F32 || t.kind == RS_TY_F64; }
static bool uns(Type t) {
    return (t.kind >= RS_TY_U8 && t.kind <= RS_TY_USIZE) || t.kind == RS_TY_U128 ||
           t.kind == RS_TY_BOOL || t.kind == RS_TY_PTR;
}
static bool record(Lower *l, Type t) {
    return t.kind == RS_TY_STRUCT || t.kind == RS_TY_TUPLE || t.kind == RS_TY_ARRAY ||
           (t.kind == RS_TY_ENUM && l->mod->enums[t.id].has_any_payload);
}
static CType abi_type_impl(const char *file, int line, Type t) {
    static const uint8_t bases[] = {
        [RS_TY_VOID] = TY_VOID, [RS_TY_BOOL] = TY_BOOL, [RS_TY_I8] = TY_I8,
        [RS_TY_I16] = TY_I16, [RS_TY_I32] = TY_I32, [RS_TY_I64] = TY_I64,
        [RS_TY_U8] = TY_U8, [RS_TY_U16] = TY_U16, [RS_TY_U32] = TY_U32,
        [RS_TY_U64] = TY_U64, [RS_TY_F32] = TY_F32, [RS_TY_F64] = TY_F64,
        [RS_TY_ENUM] = TY_I32
    };
    if (t.kind == RS_TY_UNKNOWN)
        return (CType){.base = TY_U64};
    if (t.kind == RS_TY_PTR) return (CType){.base = TY_U8, .ptr_depth = 1};
    if (t.kind == RS_TY_USIZE || t.kind == RS_TY_ISIZE) {
        int base = cf_ptr_size() == 8 ? TY_I64 : cf_ptr_size() == 4 ? TY_I32 : TY_I16;
        return (CType){.base = base + (t.kind == RS_TY_USIZE)};
    }
    if (t.kind >= sizeof(bases) / sizeof(bases[0]) || (t.kind != RS_TY_VOID && !bases[t.kind]))
        cf_die(0, "rust: expected a scalar ABI type (kind=%d id=%d fn=%s line=%d at %s:%d)",
               (int)t.kind, t.id, s_cur_fn ? s_cur_fn : "", s_cur_line, file, line);
    return (CType){.base = bases[t.kind]};
}
#define abi_type(t) abi_type_impl(__FILE__, __LINE__, (t))
static unsigned width_impl(const char *file, int line, Type t) {
    if (t.kind == RS_TY_BOOL) return 1;
    if (t.kind == RS_TY_VOID) return 0;
    return cf_type_size(abi_type_impl(file, line, t)) * 8;
}
#define width(t) width_impl(__FILE__, __LINE__, (t))
static Type part(Type t, int i) {
    if (wide(t)) return scalar(RS_TY_U64);
    if (t.kind == RS_TY_SLICE || t.kind == RS_TY_DYN) return scalar(i ? RS_TY_USIZE : RS_TY_PTR);
    return t;
}

static uint32_t aligned(Lower *l, uint64_t n, unsigned a) {
    if (n > INT32_MAX - a)
        cf_micro_diag_error_at(l->span.line, l->span.col, "object too large");
    return (n + a - 1) & ~(a - 1);
}

/* Compute each concrete record layout once. A tagged enum has a 32-bit
 * discriminant followed by space for its largest aligned payload. */
static Layout layout(Lower *l, Type t) {
    const RsModule *m = l->mod;
    if (t.kind == RS_TY_ARRAY) {
        if (t.len == 0) return (Layout){.size = 0, .align = 1};
        Type et = element(l, t);
        Layout el = layout(l, et);
        if (el.size && t.len > INT32_MAX / el.size)
            cf_micro_diag_error_at(l->span.line, l->span.col, "array too large");
        return (Layout){.size = el.size * t.len, .align = el.align};
    }
    if (!record(l, t)) {
        uint32_t n = cf_type_size(abi_type(part(t, 0)));
        return (Layout){.size = pair(t) ? 2 * n : n, .align = n};
    }
    Layout *r = t.kind == RS_TY_STRUCT ? &l->records[t.id] :
                t.kind == RS_TY_ENUM ? &l->enums[t.id] : &l->tuples[t.id];
    if (r->busy) cf_micro_diag_error_at(l->span.line, l->span.col, "recursive value type");
    if (r->align) return *r;
    r->busy = true;
    r->align = 1;
    if (t.kind == RS_TY_ENUM) {
        const RsEnumDef *ed = &m->enums[t.id];
        for (size_t i = 0; i < ed->variant_count; i++) {
            const RsEnumVariant *v = &ed->variants[i];
            if (!v->has_payload) continue;
            Type vt = variant_type(v);
            Layout item = layout(l, vt);
            if (item.align > r->align) r->align = item.align;
            if (item.size > r->size) r->size = item.size;
        }
        r->offsets = rs_alloc(&l->mod->arena, sizeof(uint32_t));
        r->offsets[0] = aligned(l, 4, r->align);
        if (r->align < 4) r->align = 4;
        r->size = aligned(l, r->offsets[0] + (uint64_t)r->size, r->align);
    } else {
        const RsTupleDef *td = t.kind == RS_TY_TUPLE ? &m->tuples[t.id] : NULL;
        size_t n = td ? td->count : m->structs[t.id].field_count;
        r->offsets = rs_alloc(&l->mod->arena, n * sizeof(uint32_t));
        for (size_t i = 0; i < n; i++) {
            Type ft = td ? tuple_elem_type(td, i) :
                           field_type(&m->structs[t.id].fields[i]);
            Layout item = layout(l, ft);
            if (item.align > r->align) r->align = item.align;
            r->offsets[i] = aligned(l, r->size, item.align);
            r->size = aligned(l, r->offsets[i] + (uint64_t)item.size, 1);
        }
        r->size = aligned(l, r->size ? r->size : 1, r->align);
    }
    r->busy = false;
    return *r;
}

static Wire node(uint8_t op, uint8_t flags, uint8_t aux, Wire a, Wire b, Wire c, int32_t imm) {
    if (g_cf.node_count >= MAX_NODES)
        cf_die(0, "rust: netlist node limit exceeded in '%s'",
               s_cur_fn ? s_cur_fn : "?");
    return cf_ir_append(op, flags, aux, a, b, c, imm);
}
static Wire num(int64_t x) {
    return node(OP_CONST, FLAG_PURE | (x >= 0 ? FLAG_NONNEG : 0), 0,
                WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(x));
}
static uint8_t flags(Type t) {
    if (fp(t)) return FLAG_FLOAT | (t.kind == RS_TY_F32 ? FLAG_F32 : 0);
    if (t.kind == RS_TY_BOOL) return FLAG_BOOL | FLAG_NONNEG;
    return uns(t) && width(t) < 64 ? FLAG_NONNEG : 0;
}
static Wire op2(uint8_t op, Wire a, Wire b) {
    return node(op, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
}
static Wire op1(uint8_t op, Wire a) { return op2(op, a, WIRE_NONE); }
static Wire shift(uint8_t op, Wire w, unsigned n) {
    return n ? node(op, FLAG_PURE, n, w, WIRE_NONE, WIRE_NONE, 0) : w;
}
static Wire cmp(uint8_t cc, Wire a, Wire b) {
    return node(OP_CMP, FLAG_PURE | FLAG_BOOL | FLAG_NONNEG, cc, a, b, WIRE_NONE, 0);
}
static Wire mux(Wire cond, Wire a, Wire b) {
    return node(OP_MUX, FLAG_PURE | (g_cf.nodes[a].flags & (FLAG_FLOAT | FLAG_F32)),
                0, a, b, cond, 0);
}
static unsigned label(void) { return cf_new_label(0); }
static void branch(uint8_t op, Wire cond, unsigned dest) {
    node(op, 0, 0, cond, WIRE_NONE, WIRE_NONE, dest);
}
static void jump(unsigned dest) { branch(OP_JMP, WIRE_NONE, dest); }
static void mark(unsigned dest) { branch(OP_LABEL, WIRE_NONE, dest); }

static Wire new_slot(Lower *l, Type t) {
    if (l->core->num_locals >= MAX_LOCALS)
        cf_micro_diag_error_at(l->span.line, l->span.col, "too many local slots");
    cf_flop_count(l->core, fp(t));
    return cf_add_core_slot(l->core, (FlopSlot){.is_fp = fp(t), .is_f32 = t.kind == RS_TY_F32});
}
static Wire read_slot(Type t, Wire slot) {
    Wire w = node(OP_FFLOP_RD, FLAG_PURE | flags(t), 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, slot);
    cf_ir_set_node_bits(w, width(t), uns(t));
    return w;
}
static void write_slot(Wire slot, Wire w) {
    node(OP_FFLOP_WR, g_cf.nodes[w].flags & (FLAG_FLOAT | FLAG_F32), 0, w, WIRE_NONE, WIRE_NONE, slot);
}
static Wire stack_bytes(Lower *l, uint32_t size, uint32_t align) {
    if (!align) align = 1;
    uint32_t off = aligned(l, l->core->local_mem_bytes, align);
    uint32_t n = size ? size : 1;
    l->core->local_mem_bytes = aligned(l, off + (uint64_t)n, 1);
    cf_record_local_object(l->core, off, n);
    return node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, off);
}
static Wire frame(Lower *l, Type t) {
    Layout r = layout(l, t);
    return stack_bytes(l, r.size, r.align);
}
static Wire offset(Wire base, unsigned off) {
    if (!off) return base;
    if (g_cf.nodes[base].op == OP_STACK_ADDR)
        return node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                    g_cf.nodes[base].imm + off);
    return op2(OP_ADD, base, num(off));
}
static Wire indexed(Lower *l, Wire base, Type t, Wire i) {
    unsigned size = layout(l, t).size;
    if (!size) return base;
    if (g_cf.nodes[i].op == OP_CONST) {
        uint64_t index = g_cf.consts[g_cf.nodes[i].imm];
        if (index <= INT32_MAX / size) return offset(base, index * size);
    }
    return op2(OP_ADD, base, size == 1 ? i : op2(OP_MUL, i, num(size)));
}
static uint8_t mem_kind(Type t) {
    if (fp(t)) return t.kind == RS_TY_F32 ? MEM_F32 : MEM_F64;
    unsigned bits = width(t);
    return bits <= 8 ? MEM_I8 + uns(t) : bits == 16 ? MEM_I16 + uns(t) :
           bits == 32 ? MEM_I32 + uns(t) : MEM_I64;
}
static Wire load(Type t, Wire addr, int off) {
    Wire w = node(OP_MEM_LD, FLAG_PURE | flags(t), mem_kind(t), addr, WIRE_NONE, WIRE_NONE, off);
    cf_ir_set_node_bits(w, width(t), uns(t));
    return w;
}
static void store(Type t, Wire addr, int off, Wire w) {
    node(OP_MEM_ST, flags(t) & (FLAG_FLOAT | FLAG_F32), mem_kind(t), addr, WIRE_NONE, w, off);
}
static Value fetch(Lower *l, Type t, Wire addr, int off) {
    if (record(l, t)) return value(t, offset(addr, off));
    Type low = part(t, 0);
    Value v = value(t, load(low, addr, off));
    if (pair(t)) v.hi = load(part(t, 1), addr, off + width(low) / 8);
    return v;
}
static void copy_bytes(Wire dest, Wire src, unsigned n) {
    if (dest == src || !n) return;
    if (n >= 32 && cf_bulk_mem_ok()) {
        node(OP_MEM_BLOCK, 0, 0, dest, src, WIRE_NONE, n);
        return;
    }
    for (unsigned off = 0; off < n;) {
        unsigned left = n - off;
        Type t = scalar(left >= 8 ? RS_TY_U64 : left >= 4 ? RS_TY_U32 : left >= 2 ? RS_TY_U16 : RS_TY_U8);
        store(t, dest, off, src == WIRE_NONE ? num(0) : load(t, src, off));
        off += width(t) / 8;
    }
}
static void put(Lower *l, Wire addr, int off, Value v) {
    if (record(l, v.type)) {
        Layout r = layout(l, v.type);
        if (v.type.kind == RS_TY_ENUM && r.size == 8) {
            /* Keep tag and payload accesses disjoint, even through returns.
             * The scalar replacement pass can then promote both fields. */
            Type word = scalar(RS_TY_U32);
            store(word, addr, off, load(word, v.w, 0));
            store(word, addr, off + 4, load(word, v.w, 4));
        } else copy_bytes(offset(addr, off), v.w, r.size);
    } else {
        Type low = part(v.type, 0);
        store(low, addr, off, v.w);
        if (pair(v.type)) store(part(v.type, 1), addr, off + width(low) / 8, v.hi);
    }
}
static Binding temporary(Lower *l, Type t) {
    Binding b = {.value = value(t, WIRE_NONE), .live = WIRE_NONE, .drop = -1};
    if (record(l, t)) b.value.w = frame(l, t);
    else if (t.kind != RS_TY_VOID) {
        b.slots = true;
        b.value.w = new_slot(l, part(t, 0));
        if (pair(t)) b.value.hi = new_slot(l, part(t, 1));
    }
    return b;
}
static Value get(Binding b) {
    Value v = b.value;
    if (b.slots) {
        v.w = read_slot(part(v.type, 0), v.w);
        if (pair(v.type)) v.hi = read_slot(part(v.type, 1), v.hi);
    }
    return v;
}
static void set(Lower *l, Binding b, Value v) {
    if (b.slots) {
        write_slot(b.value.w, v.w);
        if (pair(v.type)) write_slot(b.value.hi, v.hi);
    } else if (v.type.kind != RS_TY_VOID) put(l, b.value.w, 0, v);
    if (b.live != WIRE_NONE) write_slot(b.live, num(1));
}

static Wire constant_array(Lower *l, Type t, const RsExpr *e);
static Wire constant_literal(Lower *l, Type t, const RsExpr *e, size_t *out_count);

#include "lower_numeric.inc"
#include "lower_calls.inc"
#include "lower_expr.inc"

/* Stage all RHS reads before replacing any fields, including swaps such as
 * p = Point { x: p.y, y: p.x }. This keeps the stores visible to SROA. */
static bool replace_fields(Lower *l, Binding b, const RsExpr *e) {
    Type t = b.value.type;
    if (e->kind != RS_EXPR_STRUCT_LIT || t.kind != RS_TY_STRUCT ||
        t.id != e->struct_id || b.drop >= 0) return false;
    const RsStructDef *sd = &l->mod->structs[t.id];
    if (sd->field_count != e->u.struct_lit.field_count) return false;
    for (size_t i = 0; i < sd->field_count; i++)
        if (record(l, field_type(&sd->fields[i]))) return false;
    Value *items = rs_alloc(&l->mod->arena, sizeof(Value) * sd->field_count);
    Layout r = layout(l, t);
    for (size_t i = 0; i < sd->field_count; i++) {
        const RsFieldInit *f = &e->u.struct_lit.fields[i];
        items[i] = typed_expr(l, f->value, field_type(&sd->fields[f->index]));
    }
    for (size_t i = 0; i < sd->field_count; i++)
        put(l, b.value.w, r.offsets[e->u.struct_lit.fields[i].index], items[i]);
    return true;
}

static void lvalue_addr(Lower *l, const RsExpr *e, Wire *out_addr,
                        unsigned *out_off, Type *out_type) {
    if (!e) cf_micro_diag_error_at(l->span.line, l->span.col, "invalid assignment target");
    if (e->kind == RS_EXPR_VAR) {
        Binding b = l->locals[e->binding];
        *out_addr = b.value.w;
        *out_off = 0;
        *out_type = b.value.type;
        return;
    }
    if (e->kind == RS_EXPR_FIELD) {
        lvalue_addr(l, e->u.field.base, out_addr, out_off, out_type);
        if (out_type->kind == RS_TY_PTR && out_type->id >= 0 &&
            (size_t)out_type->id < l->mod->ptr_count &&
            l->mod->ptrs[out_type->id].elem_type == RS_TY_STRUCT)
            *out_type = type(RS_TY_STRUCT, l->mod->ptrs[out_type->id].elem_struct_id);
        if (out_type->kind == RS_TY_STRUCT && out_type->id >= 0 &&
            (size_t)out_type->id < l->mod->struct_count) {
            const RsStructDef *bsd = &l->mod->structs[out_type->id];
            if (lower_container_name_starts(bsd->name, bsd->name_len, "Box") &&
                bsd->field_count >= 1 &&
                bsd->fields[0].elem_type == RS_TY_STRUCT &&
                bsd->fields[0].elem_struct_id >= 0 &&
                (size_t)bsd->fields[0].elem_struct_id < l->mod->struct_count) {
                *out_addr = load(scalar(RS_TY_PTR),
                                 offset(*out_addr, *out_off), 0);
                *out_off = 0;
                *out_type = type(RS_TY_STRUCT,
                                 bsd->fields[0].elem_struct_id);
            }
        }
        if (out_type->kind != RS_TY_STRUCT || out_type->id < 0 ||
            (size_t)out_type->id >= l->mod->struct_count)
            cf_micro_diag_error_at(e->span.line, e->span.col,
                                   "field assignment on non-struct value");
        unsigned idx = e->u.field.index;
        *out_off += layout(l, *out_type).offsets[idx];
        const RsStructField *sf = &l->mod->structs[out_type->id].fields[idx];
        *out_type = field_type(sf);
        return;
    }
    if (e->kind == RS_EXPR_TUPLE_INDEX) {
        lvalue_addr(l, e->u.tuple_index.base, out_addr, out_off, out_type);
        if (out_type->kind == RS_TY_PTR && out_type->id >= 0 &&
            (size_t)out_type->id < l->mod->ptr_count &&
            (l->mod->ptrs[out_type->id].elem_type == RS_TY_STRUCT ||
             l->mod->ptrs[out_type->id].elem_type == RS_TY_TUPLE))
            *out_type = type(l->mod->ptrs[out_type->id].elem_type,
                             l->mod->ptrs[out_type->id].elem_struct_id);
        unsigned idx = (unsigned)e->u.tuple_index.index;
        if (out_type->kind == RS_TY_STRUCT && out_type->id >= 0 &&
            (size_t)out_type->id < l->mod->struct_count) {
            *out_off += layout(l, *out_type).offsets[idx];
            const RsStructField *sf = &l->mod->structs[out_type->id].fields[idx];
            *out_type = field_type(sf);
        } else if (out_type->kind == RS_TY_TUPLE && out_type->id >= 0 &&
                   (size_t)out_type->id < l->mod->tuple_count) {
            *out_off += layout(l, *out_type).offsets[idx];
            const RsTupleDef *td = &l->mod->tuples[out_type->id];
            *out_type = tuple_elem_type(td, idx);
        } else {
            cf_micro_diag_error_at(e->span.line, e->span.col,
                                   "tuple indexing on non-tuple value");
        }
        return;
    }
    if (e->kind == RS_EXPR_INDEX) {
        lvalue_addr(l, e->u.index.base, out_addr, out_off, out_type);
        Wire idx = expression(l, e->u.index.index).w;
        if (out_type->kind == RS_TY_PTR && out_type->id >= 0 &&
            (size_t)out_type->id < l->mod->ptr_count &&
            l->mod->ptrs[out_type->id].elem_type == RS_TY_STRUCT &&
            l->mod->ptrs[out_type->id].elem_struct_id >= 0 &&
            (size_t)l->mod->ptrs[out_type->id].elem_struct_id < l->mod->struct_count)
            *out_type = type(RS_TY_STRUCT, l->mod->ptrs[out_type->id].elem_struct_id);
        if (out_type->kind == RS_TY_STRUCT && out_type->id >= 0 &&
            (size_t)out_type->id < l->mod->struct_count) {
            const RsStructDef *csd = &l->mod->structs[out_type->id];
            bool vec_like =
                lower_container_name_starts(csd->name, csd->name_len, "Vec") ||
                lower_container_name_starts(csd->name, csd->name_len, "VecDeque");
            if (vec_like && csd->template_arg_count >= 1 &&
                !rs_type_is_unresolved(csd->template_args[0])) {
                Type el = type(csd->template_args[0], csd->template_arg_sids[0]);
                Wire base_ptr = load(scalar(RS_TY_PTR),
                                     offset(*out_addr, *out_off), 0);
                *out_addr = indexed(l, base_ptr, el, idx);
                *out_off = 0;
                *out_type = el;
                return;
            }
            bool wrapper =
                lower_container_name_starts(csd->name, csd->name_len, "Box") ||
                lower_container_name_starts(csd->name, csd->name_len, "Arc") ||
                lower_container_name_starts(csd->name, csd->name_len, "Rc") ||
                lower_container_name_starts(csd->name, csd->name_len, "RefCell") ||
                lower_container_name_starts(csd->name, csd->name_len, "Mutex");
            if (wrapper && csd->template_arg_count >= 1) {
                RsTypeKind ity = csd->template_args[0];
                if (ity == RS_TY_ARRAY) {
                    Type el = type(csd->template_arg_elem_types[0],
                                   csd->template_arg_elem_sids[0]);
                    Wire base_ptr = load(scalar(RS_TY_PTR),
                                         offset(*out_addr, *out_off), 0);
                    *out_addr = indexed(l, base_ptr, el, idx);
                    *out_off = 0;
                    *out_type = el;
                    return;
                } else if (ity == RS_TY_SLICE) {
                    int ssid = csd->template_arg_sids[0];
                    if (ssid >= 0 && (size_t)ssid < l->mod->slice_count) {
                        const RsSliceDef *sl = &l->mod->slices[ssid];
                        Type el = type(sl->elem_type, sl->elem_struct_id);
                        Wire base_ptr = load(scalar(RS_TY_PTR),
                                             offset(*out_addr, *out_off), 0);
                        *out_addr = indexed(l, base_ptr, el, idx);
                        *out_off = 0;
                        *out_type = el;
                        return;
                    }
                }
            }
        }
        Type el = element(l, *out_type);
        *out_addr = indexed(l, offset(*out_addr, *out_off), el, idx);
        *out_off = 0;
        *out_type = el;
        return;
    }
    if (e->kind == RS_EXPR_UNARY && e->u.unary.op == RS_UN_DEREF) {
        const RsExpr *op = e->u.unary.operand;
        if (op && op->type != RS_TY_PTR && op->type != RS_TY_TUPLE &&
            !(op->type == RS_TY_STRUCT && op->struct_id >= 0 &&
              (size_t)op->struct_id < l->mod->struct_count &&
              lower_container_name_starts(l->mod->structs[op->struct_id].name,
                                         l->mod->structs[op->struct_id].name_len,
                                         "Box"))) {
            lvalue_addr(l, op, out_addr, out_off, out_type);
            return;
        }
        Value ptr = expression(l, op);
        if (ptr.type.kind == RS_TY_TUPLE) {
            *out_addr = ptr.w;
            *out_off = 0;
            *out_type = ptr.type;
            return;
        }
        if (ptr.type.kind == RS_TY_STRUCT && ptr.type.id >= 0 &&
            (size_t)ptr.type.id < l->mod->struct_count) {
            const RsStructDef *bsd = &l->mod->structs[ptr.type.id];
            if (lower_container_name_starts(bsd->name, bsd->name_len, "Box") &&
                bsd->field_count >= 1) {
                RsTypeKind ity = bsd->template_arg_count >= 1
                    ? bsd->template_args[0] : bsd->fields[0].elem_type;
                int isid = bsd->template_arg_count >= 1
                    ? bsd->template_arg_sids[0] : bsd->fields[0].elem_struct_id;
                if (bsd->fields[0].type == RS_TY_DYN) {
                    *out_addr = ptr.w;
                    *out_off = 0;
                    *out_type = type(RS_TY_DYN, bsd->fields[0].struct_id);
                } else {
                    *out_addr = load(scalar(RS_TY_PTR), ptr.w, 0);
                    *out_off = 0;
                    *out_type = type(ity, isid);
                }
                return;
            }
        }
        if (ptr.type.kind != RS_TY_PTR)
            cf_micro_diag_error_at(e->span.line, e->span.col, "expected pointer");
        *out_addr = ptr.w;
        *out_off = 0;
        *out_type = element(l, ptr.type);
        return;
    }
    cf_micro_diag_error_at(e->span.line, e->span.col, "invalid assignment target");
}

static void assignment(Lower *l, const RsStmt *s) {
    if (s->u.assign_s.global_assign) {
        (void)expression(l, s->u.assign_s.value);
        return;
    }
    Binding b = l->locals[s->binding];
    Type t = b.value.type;
    if (s->u.assign_s.generic_target) {
        Wire addr = WIRE_NONE;
        unsigned off = 0;
        Type lt = t;
        lvalue_addr(l, s->u.assign_s.target, &addr, &off, &lt);
        Value v;
        if (s->u.assign_s.op == RS_ASSIGN_EQ) {
            v = typed_expr(l, s->u.assign_s.value, lt);
        } else {
            Value rhs = expression(l, s->u.assign_s.value);
            Value lhs = fetch(l, lt, addr, off);
            RsBinaryOp op = s->u.assign_s.op - RS_ASSIGN_ADD;
            v = convert(l, lt, binary(l, op, lhs, rhs));
        }
        put(l, addr, off, v);
        return;
    }
    bool indirect = s->u.assign_s.is_deref || s->u.assign_s.field || s->u.assign_s.index;
    Wire addr = WIRE_NONE;
    unsigned off = 0;
    if (s->u.assign_s.is_deref) {
        const RsExpr *dt = s->u.assign_s.deref_target;
        if (dt && dt->type != RS_TY_PTR && dt->kind == RS_EXPR_VAR) {
            Binding tb = l->locals[dt->binding];
            if (tb.slots) {
                Value v;
                if (s->u.assign_s.op == RS_ASSIGN_EQ) {
                    v = typed_expr(l, s->u.assign_s.value, t);
                } else {
                    Value rhs = expression(l, s->u.assign_s.value);
                    RsBinaryOp op = s->u.assign_s.op - RS_ASSIGN_ADD;
                    v = convert(l, t, binary(l, op, get(tb), rhs));
                }
                set(l, tb, v);
                return;
            }
        }
        if (dt && dt->type != RS_TY_PTR) {
            unsigned doff = 0;
            Type lt = t;
            lvalue_addr(l, dt, &addr, &doff, &lt);
            if (lt.kind == RS_TY_STRUCT && lt.id >= 0 &&
                (size_t)lt.id < l->mod->struct_count) {
                const RsStructDef *bsd = &l->mod->structs[lt.id];
                if (lower_container_name_starts(bsd->name, bsd->name_len, "Box") &&
                    bsd->field_count >= 1) {
                    if (bsd->fields[0].type == RS_TY_DYN) {
                        t = type(RS_TY_DYN, bsd->fields[0].struct_id);
                        off = doff;
                    } else {
                        addr = load(scalar(RS_TY_PTR), offset(addr, doff), 0);
                        RsTypeKind ity = bsd->template_arg_count >= 1
                            ? bsd->template_args[0] : bsd->fields[0].elem_type;
                        int isid = bsd->template_arg_count >= 1
                            ? bsd->template_arg_sids[0] : bsd->fields[0].elem_struct_id;
                        t = type(ity, isid);
                        off = 0;
                    }
                } else {
                    t = lt;
                    off = doff;
                }
            } else {
                t = lt;
                off = doff;
            }
        } else {
            Value ptr = expression(l, dt);
            if (ptr.type.kind == RS_TY_PTR)
                t = element(l, ptr.type);
            else
                t = ptr.type;
            addr = ptr.w;
            off = 0;
        }
    } else if (indirect) {
        addr = get(b).w;
        if (s->u.assign_s.field) {
            if (t.kind == RS_TY_TUPLE && t.id >= 0 &&
                (size_t)t.id < l->mod->tuple_count) {
                unsigned index = s->u.assign_s.field_index;
                off += layout(l, t).offsets[index];
                t = tuple_elem_type(&l->mod->tuples[t.id], index);
            } else {
                if (t.kind == RS_TY_PTR && t.id >= 0 &&
                    (size_t)t.id < l->mod->ptr_count &&
                    l->mod->ptrs[t.id].elem_type == RS_TY_STRUCT)
                    t = type(RS_TY_STRUCT, l->mod->ptrs[t.id].elem_struct_id);
                if (t.kind == RS_TY_STRUCT && t.id >= 0 &&
                    (size_t)t.id < l->mod->struct_count) {
                    const RsStructDef *bsd = &l->mod->structs[t.id];
                    if (bsd->name_len >= 3 && memcmp(bsd->name, "Box", 3) == 0 &&
                        bsd->field_count >= 1 &&
                        bsd->fields[0].elem_type == RS_TY_STRUCT &&
                        bsd->fields[0].elem_struct_id >= 0 &&
                        (size_t)bsd->fields[0].elem_struct_id < l->mod->struct_count) {
                        addr = load(scalar(RS_TY_PTR), offset(addr, off), 0);
                        off = 0;
                        t = type(bsd->fields[0].elem_type, bsd->fields[0].elem_struct_id);
                    }
                }
                unsigned index = s->u.assign_s.field_index;
                off += layout(l, t).offsets[index];
                t = field_type(&l->mod->structs[t.id].fields[index]);
            }
        }
        if (s->u.assign_s.index) {
            bool container_index = false;
            if (t.kind == RS_TY_PTR && t.id >= 0 &&
                (size_t)t.id < l->mod->ptr_count &&
                l->mod->ptrs[t.id].elem_type == RS_TY_STRUCT &&
                l->mod->ptrs[t.id].elem_struct_id >= 0 &&
                (size_t)l->mod->ptrs[t.id].elem_struct_id < l->mod->struct_count)
                t = type(RS_TY_STRUCT, l->mod->ptrs[t.id].elem_struct_id);
            if (t.kind == RS_TY_STRUCT && t.id >= 0 &&
                (size_t)t.id < l->mod->struct_count) {
                const RsStructDef *csd = &l->mod->structs[t.id];
                bool container =
                    lower_container_name_starts(csd->name, csd->name_len, "Vec") ||
                    lower_container_name_starts(csd->name, csd->name_len, "VecDeque") ||
                    lower_container_name_starts(csd->name, csd->name_len, "String");
                bool wrapper =
                    lower_container_name_starts(csd->name, csd->name_len, "Box") ||
                    lower_container_name_starts(csd->name, csd->name_len, "Arc") ||
                    lower_container_name_starts(csd->name, csd->name_len, "Rc") ||
                    lower_container_name_starts(csd->name, csd->name_len, "RefCell") ||
                    lower_container_name_starts(csd->name, csd->name_len, "Mutex");
                if (container && csd->template_arg_count >= 1 &&
                    !rs_type_is_unresolved(csd->template_args[0])) {
                    Wire base_ptr = num(0);
                    if (csd->field_count >= 1 && csd->fields[0].type == RS_TY_PTR)
                        base_ptr = load(scalar(RS_TY_PTR), offset(addr, off), 0);
                    t = type(csd->template_args[0], csd->template_arg_sids[0]);
                    addr = indexed(l, base_ptr, t,
                                   expression(l, s->u.assign_s.index).w);
                    off = 0;
                    container_index = true;
                } else if (wrapper && csd->template_arg_count >= 1) {
                    RsTypeKind ity = csd->template_args[0];
                    if (ity == RS_TY_ARRAY) {
                        Wire base_ptr = num(0);
                        if (csd->field_count >= 1 && csd->fields[0].type == RS_TY_PTR)
                            base_ptr = load(scalar(RS_TY_PTR), offset(addr, off), 0);
                        t = type(csd->template_arg_elem_types[0],
                                 csd->template_arg_elem_sids[0]);
                        addr = indexed(l, base_ptr, t,
                                       expression(l, s->u.assign_s.index).w);
                        off = 0;
                        container_index = true;
                    } else if (ity == RS_TY_SLICE) {
                        int ssid = csd->template_arg_sids[0];
                        if (ssid >= 0 && (size_t)ssid < l->mod->slice_count) {
                            const RsSliceDef *sl = &l->mod->slices[ssid];
                            Wire base_ptr = num(0);
                            if (csd->field_count >= 1 && csd->fields[0].type == RS_TY_PTR)
                                base_ptr = load(scalar(RS_TY_PTR), offset(addr, off), 0);
                            t = type(sl->elem_type, sl->elem_struct_id);
                            addr = indexed(l, base_ptr, t,
                                           expression(l, s->u.assign_s.index).w);
                            off = 0;
                            container_index = true;
                        }
                    }
                }
            }
            if (!container_index) {
                if (t.kind == RS_TY_STRUCT && t.id >= 0 && (size_t)t.id < l->mod->struct_count) {
                    const RsStructDef *sd = &l->mod->structs[t.id];
                    char dm[192];
                    size_t ctl = sd->name_len < 80 ? sd->name_len : 80;
                    static const char *const k_deref[2] = { "deref_mut", "deref" };
                    for (int di = 0; di < 2; di++) {
                        size_t dnl = strlen(k_deref[di]);
                        memcpy(dm, sd->name, ctl);
                        dm[ctl] = '_';
                        dm[ctl + 1] = '_';
                        memcpy(dm + ctl + 2, k_deref[di], dnl);
                        int dcid = -1;
                        for (size_t fi = 0; fi < l->mod->fn_count; fi++) {
                            if (l->mod->fns[fi].name_len == ctl + 2 + dnl &&
                                !memcmp(l->mod->fns[fi].name, dm, ctl + 2 + dnl)) {
                                dcid = (int)fi;
                                break;
                            }
                        }
                        if (dcid >= 0) {
                            const RsFn *dfn = &l->mod->fns[dcid];
                            Type dret = type(dfn->ret_type, dfn->ret_struct_id);
                            if (dret.kind == RS_TY_SLICE) {
                                Wire dst = frame(l, dret);
                                Wire args[2] = { dst, offset(addr, off) };
                                call_resolved(l, dcid, scalar(RS_TY_VOID), args, 2);
                                Value sl = fetch(l, dret, dst, 0);
                                addr = sl.w;
                                off = 0;
                                t = dret;
                                break;
                            }
                        }
                    }
                }
                t = element(l, t);
                addr = indexed(l, offset(addr, off), t,
                               expression(l, s->u.assign_s.index).w);
                off = 0;
            }
        }
    }
    Value v;
    if (s->u.assign_s.op == RS_ASSIGN_EQ) {
        if (!indirect && replace_fields(l, b, s->u.assign_s.value)) return;
        v = typed_expr(l, s->u.assign_s.value, t);
        if (!indirect) drop_one(l, b);
    } else {
        Value rhs = expression(l, s->u.assign_s.value);
        Value lhs = indirect ? fetch(l, t, addr, off) : get(b);
        RsBinaryOp op = s->u.assign_s.op - RS_ASSIGN_ADD;
        v = convert(l, t, binary(l, op, lhs, rhs));
    }
    if (indirect) put(l, addr, off, v);
    else set(l, b, v);
}

static bool flatten_int_items(const RsExpr *e, unsigned bytes, bool big_endian,
                              char *buf, size_t *index, size_t limit) {
    if (e->kind == RS_EXPR_INT) {
        if (*index >= limit) return false;
        uint64_t x = e->u.int_lit.val;
        char *dst = buf + (*index) * bytes;
        for (unsigned j = 0; j < bytes; j++) {
            unsigned k = big_endian ? bytes - j - 1 : j;
            dst[j] = (char)(x >> (8 * k));
        }
        (*index)++;
        return true;
    }
    if (e->kind != RS_EXPR_ARRAY_LIT) return false;
    for (size_t i = 0; i < e->u.array_lit.elems.count; i++)
        if (!flatten_int_items(e->u.array_lit.elems.items[i], bytes, big_endian,
                               buf, index, limit))
            return false;
    return true;
}

static bool const_scalar_value(Lower *l, Type t, const RsExpr *e, uint64_t *out) {
    if (!e) return false;
    if (e->kind == RS_EXPR_INT) { *out = e->u.int_lit.val; return true; }
    if (e->kind == RS_EXPR_BOOL) { *out = e->u.bool_val ? 1 : 0; return true; }
    if (e->kind == RS_EXPR_UNARY && e->u.unary.op == RS_UN_NEG) {
        uint64_t v = 0;
        if (!const_scalar_value(l, t, e->u.unary.operand, &v)) return false;
        *out = (uint64_t)(-(int64_t)v);
        return true;
    }
    if (e->kind == RS_EXPR_PATH && t.kind == RS_TY_ENUM &&
        t.id >= 0 && (size_t)t.id < l->mod->enum_count) {
        const RsEnumDef *ed = &l->mod->enums[t.id];
        int vid = rs_find_enum_variant(ed, e->u.path.member, e->u.path.member_len);
        if (vid >= 0) { *out = (uint64_t)(int64_t)vid; return true; }
    }
    if (e->kind == RS_EXPR_VAR && e->constant) {
        unsigned ci = e->constant - 1;
        if (ci < l->mod->const_count && !l->evaluating[ci]) {
            l->evaluating[ci] = true;
            bool ok = const_scalar_value(l, t, l->mod->consts[ci].value, out);
            l->evaluating[ci] = false;
            if (ok) return true;
        }
    }
    return false;
}

static bool const_encode(Lower *l, Type t, const RsExpr *e, char *buf) {
    if (!e) return false;
    if (t.kind == RS_TY_ARRAY) {
        Type el = element(l, t);
        unsigned size = layout(l, el).size;
        if (e->kind == RS_EXPR_ARRAY_REPEAT) {
            for (size_t i = 0; i < t.len; i++)
                if (!const_encode(l, el, e->u.array_repeat.val, buf + i * size))
                    return false;
            return true;
        }
        if (e->kind != RS_EXPR_ARRAY_LIT) return false;
        if (e->u.array_lit.elems.count != t.len) return false;
        for (size_t i = 0; i < t.len; i++)
            if (!const_encode(l, el, e->u.array_lit.elems.items[i], buf + i * size))
                return false;
        return true;
    }
    if (t.kind == RS_TY_TUPLE && t.id >= 0 &&
        (size_t)t.id < l->mod->tuple_count) {
        if (e->kind != RS_EXPR_TUPLE_LIT) return false;
        const RsTupleDef *td = &l->mod->tuples[t.id];
        if (e->u.tuple_lit.elems.count != td->count) return false;
        Layout r = layout(l, t);
        for (size_t i = 0; i < td->count; i++)
            if (!const_encode(l, tuple_elem_type(td, i),
                              e->u.tuple_lit.elems.items[i], buf + r.offsets[i]))
                return false;
        return true;
    }
    if (t.kind == RS_TY_STRUCT && t.id >= 0 &&
        (size_t)t.id < l->mod->struct_count) {
        if (e->kind != RS_EXPR_STRUCT_LIT) return false;
        const RsStructDef *sd = &l->mod->structs[t.id];
        Layout r = layout(l, t);
        for (size_t i = 0; i < e->u.struct_lit.field_count; i++) {
            const RsFieldInit *fi = &e->u.struct_lit.fields[i];
            unsigned idx = fi->index;
            if (idx >= sd->field_count) return false;
            if (!const_encode(l, field_type(&sd->fields[idx]), fi->value,
                              buf + r.offsets[idx]))
                return false;
        }
        return true;
    }
    if (t.kind == RS_TY_ENUM && t.id >= 0 &&
        (size_t)t.id < l->mod->enum_count &&
        l->mod->enums[t.id].has_any_payload)
        return false;
    uint64_t x = 0;
    if (!const_scalar_value(l, t, e, &x)) return false;
    unsigned bytes = layout(l, t).size;
    bool big = cf_target_big_endian();
    for (unsigned j = 0; j < bytes; j++) {
        unsigned k = big ? bytes - j - 1 : j;
        buf[j] = (char)(x >> (8 * k));
    }
    return true;
}

/* Constant arrays/slices of scalars or nested tuples/arrays can live directly
 * in the literal pool instead of emitting per-element netlist nodes. */
static Wire constant_literal(Lower *l, Type t, const RsExpr *e, size_t *out_count) {
    if ((g_cf.cli_flags & CLI_VERILOG) || !e) return WIRE_NONE;
    const RsExpr *arr = e;
    if (t.kind == RS_TY_SLICE) {
        if (arr->kind == RS_EXPR_BORROW) arr = arr->u.borrow.expr;
    } else if (t.kind != RS_TY_ARRAY) {
        return WIRE_NONE;
    }
    if (!arr) return WIRE_NONE;
    Type at = t;
    if (t.kind == RS_TY_SLICE) {
        if (t.id < 0 || (size_t)t.id >= l->mod->slice_count) return WIRE_NONE;
        const RsSliceDef *sd = &l->mod->slices[t.id];
        size_t count = 0;
        if (arr->kind == RS_EXPR_ARRAY_LIT) count = arr->u.array_lit.elems.count;
        else if (arr->kind == RS_EXPR_ARRAY_REPEAT) count = arr->u.array_repeat.count;
        else return WIRE_NONE;
        at = (Type){RS_TY_ARRAY, -1, sd->elem_type, sd->elem_struct_id, count};
    }
    if (at.len == 0) {
        if (out_count) *out_count = 0;
        return node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                    cf_reserve_literal(0));
    }
    Type el = element(l, at);
    Layout er = layout(l, el);
    if (!er.size) return WIRE_NONE;
    if (at.len > (size_t)INT32_MAX / er.size) return WIRE_NONE;
    size_t bytes = er.size * at.len;
    unsigned align = er.align ? er.align : 1;
    unsigned pad = (0u - g_cf.str_used) & (align - 1);
    uint32_t start = cf_reserve_literal(pad + bytes);
    char *buf = g_cf.str_pool + start;
    memset(buf, 0, pad + bytes);
    if (!const_encode(l, at, arr, buf + pad)) return WIRE_NONE;
    if (out_count) *out_count = at.len;
    return node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                start + pad);
}

/* Immutable integer tables can be addressed directly in the literal pool.
 * Encode in target byte order and keep the backing storage naturally aligned. */
static Wire constant_array(Lower *l, Type t, const RsExpr *e) {
    if (e->kind != RS_EXPR_ARRAY_LIT || t.kind != RS_TY_ARRAY ||
        t.elem < RS_TY_I8 || t.elem > RS_TY_USIZE ||
        (g_cf.cli_flags & CLI_VERILOG)) return WIRE_NONE;
    bool nested = e->u.array_lit.elems.count > 0 &&
                  e->u.array_lit.elems.items[0]->kind == RS_EXPR_ARRAY_LIT;
    if (t.len < 8 && !nested) return WIRE_NONE;
    if (!nested && t.len != e->array_len) return WIRE_NONE;
    unsigned bytes = layout(l, element(l, t)).size;
    unsigned pad = (0u - g_cf.str_used) & (bytes - 1);
    uint32_t start = cf_reserve_literal(pad + (size_t)bytes * t.len);
    char *buf = g_cf.str_pool + start;
    memset(buf, 0, pad);
    size_t index = 0;
    if (!flatten_int_items(e, bytes, cf_target_big_endian(), buf + pad, &index, t.len) ||
        index != t.len)
        return WIRE_NONE;
    return node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, start + pad);
}

static void let_statement(Lower *l, const RsStmt *s) {
    Type t = {s->u.let_s.type, s->u.let_s.struct_id, s->u.let_s.elem_type,
              s->u.let_s.elem_struct_id, s->u.let_s.array_len};
    const RsExpr *e = s->u.let_s.init;
    Binding b;
    if (!e) b = temporary(l, t);
    else if (e->type == RS_TY_VOID && named(s->u.let_s.name, s->u.let_s.name_len, "_")) {
        expression(l, e);
        b = direct(unit());
    } else {
        Wire table = s->u.let_s.is_mut ? WIRE_NONE : constant_array(l, t, e);
        Wire word = s->u.let_s.is_mut ? WIRE_NONE : contiguous_bytes(l, t, e);
        Value init;
        if (word != WIRE_NONE) {
            init = (Value){t, frame(l, t), word};
            store(scalar(t.len == 4 ? RS_TY_U32 : RS_TY_U64), init.w, 0, word);
        } else init = table == WIRE_NONE ? typed_expr(l, e, t) : value(t, table);
        /* Fresh aggregate constructors already own their frame storage.
         * Copy an existing object so reinitialization cannot alias a move. */
        bool existing = e->kind == RS_EXPR_VAR || e->kind == RS_EXPR_FIELD ||
                        e->kind == RS_EXPR_TUPLE_INDEX || e->kind == RS_EXPR_INDEX ||
                        e->kind == RS_EXPR_TRY || e->kind == RS_EXPR_UNARY;
        if (record(l, t) ? existing : s->u.let_s.is_mut) {
            b = temporary(l, t);
            set(l, b, init);
        } else b = direct(init);
    }
    if (e) {
        int fid = -1;
        if (e->kind == RS_EXPR_VAR) {
            int li = find_local_binding(l, e->u.var.name, e->u.var.len);
            if (li >= 0 && l->locals[li].fn_id > 0)
                fid = l->locals[li].fn_id - 1;
            else
                fid = find_fn_idx(l->mod, e);
        }
        if (fid >= 0) b.fn_id = fid + 1;
    }
    bind(l, b, true, e != NULL, s->u.let_s.name, s->u.let_s.name_len);
}

static void for_loop(Lower *l, const RsStmt *s, Loop *loop) {
    Type t = scalar(RS_TY_I64);
    Value start = typed_expr(l, s->u.for_s.start, t);
    Value end = typed_expr(l, s->u.for_s.end, t);
    Binding i = temporary(l, t);
    set(l, i, start);
    bind(l, i, false, true, s->u.for_s.var, s->u.for_s.var_len);
    unsigned head = label();
    unsigned lanes = l->unroll;
    l->unroll = 1;
    mark(head);
    for (unsigned lane = 0; lane < lanes; lane++) {
        Wire stop = cmp(s->u.for_s.inclusive ? CC_GT : CC_GE, get(i).w, end.w);
        branch(OP_BRNZ, stop, loop->end);
        loop->next = label();
        block(l, &s->u.for_s.body, scalar(RS_TY_VOID));
        mark(loop->next);
        Wire current = get(i).w;
        if (s->u.for_s.inclusive) branch(OP_BRNZ, cmp(CC_EQ, current, end.w), loop->end);
        write_slot(i.value.w, op2(OP_ADD, current, num(1)));
    }
    jump(head);
    l->count = loop->base;
}

static void statement(Lower *l, const RsStmt *s) {
    l->span = s->span;
    if (CF_DEBUG) CF_DEBUG->current.line = s->span.line;
    Type void_type = scalar(RS_TY_VOID);
    switch (s->kind) {
    case RS_STMT_LET: let_statement(l, s); break;
    case RS_STMT_ASSIGN: assignment(l, s); break;
    case RS_STMT_EXPR: expression(l, s->u.expr); break;
    case RS_STMT_RETURN: {
        Type ret = type(l->fn->ret_type, l->fn->ret_struct_id);
        return_value(l, s->u.ret_expr ? typed_expr(l, s->u.ret_expr, ret) : unit());
        break;
    }
    case RS_STMT_BLOCK: block(l, &s->u.block_s, void_type); break;
    case RS_STMT_IF: {
        unsigned otherwise = label();
        branch(OP_BRZ, expression(l, s->u.if_s.cond).w, otherwise);
        block(l, &s->u.if_s.then_blk, void_type);
        if (s->u.if_s.has_else) {
            unsigned end = label();
            jump(end);
            mark(otherwise);
            block(l, &s->u.if_s.else_blk, void_type);
            mark(end);
        } else mark(otherwise);
        break;
    }
    case RS_STMT_FOR:
    case RS_STMT_WHILE:
    case RS_STMT_LOOP: {
        Loop loop = {.parent = l->loop, .stmt = s, .base = l->count, .end = label()};
        l->loop = &loop;
        l->core->inline_hint = false;
        if (s->kind == RS_STMT_FOR) for_loop(l, s, &loop);
        else {
            loop.next = label();
            mark(loop.next);
            if (s->kind == RS_STMT_WHILE) {
                branch(OP_BRZ, expression(l, s->u.while_s.cond).w, loop.end);
                block(l, &s->u.while_s.body, void_type);
            } else block(l, &s->u.loop_s.body, void_type);
            jump(loop.next);
        }
        mark(loop.end);
        l->loop = loop.parent;
        break;
    }
    case RS_STMT_BREAK:
    case RS_STMT_CONTINUE: {
        Loop *to = l->loop;
        while (to && s->label && (to->stmt->label_len != s->label_len ||
               memcmp(to->stmt->label, s->label, s->label_len))) to = to->parent;
        if (!to)
            cf_micro_diag_error_at(s->span.line, s->span.col,
                                   "no matching loop for %s%s%.*s (fn=%s)",
                                   s->kind == RS_STMT_BREAK ? "break" : "continue",
                                   s->label ? " '" : "",
                                   (int)(s->label ? s->label_len : 0),
                                   s->label ? s->label : "",
                                   s_cur_fn ? s_cur_fn : "-");
        cleanup(l, to->base);
        jump(s->kind == RS_STMT_BREAK ? to->end : to->next);
        break;
    }
    }
}

static Value zero_value(Lower *l, Type t) {
    if (t.kind == RS_TY_VOID) return unit();
    if (record(l, t)) {
        Wire dest = frame(l, t);
        copy_bytes(dest, WIRE_NONE, layout(l, t).size);
        return value(t, dest);
    }
    if (pair(t)) return (Value){t, num(0), num(0)};
    return value(t, num(0));
}

static Value block(Lower *l, const RsBlock *b, Type expected) {
    unsigned base = l->count;
    for (size_t i = 0; i < b->count; i++) statement(l, b->items[i]);
    Value result = unit();
    if (b->tail) result = typed_expr(l, b->tail, expected);
    RsStmtKind last = b->count ? b->items[b->count - 1]->kind : RS_STMT_BLOCK;
    if (b->tail || (last != RS_STMT_RETURN && last != RS_STMT_BREAK && last != RS_STMT_CONTINUE)) {
        if (!b->tail && expected.kind != RS_TY_VOID)
            cf_micro_diag_error_at(l->span.line, l->span.col, "expected a value from block");
        cleanup(l, base);
    } else if (expected.kind != RS_TY_VOID) {
        result = zero_value(l, expected);
    }
    l->count = base;
    return result;
}

static void lower_function(Lower *l, unsigned fn_idx) {
    const RsFn *fn = &l->mod->fns[fn_idx];
    s_cur_fn = fn->name;
    IPCore *c = &g_cf.cores[l->fn_core[fn_idx]];
    l->fn = fn;
    l->core = c;
    l->span = fn->span;
    l->count = 0;
    l->unroll = 1;
    for (const RsAttr *a = fn->attrs; a; a = a->next)
        if (a->kind == RS_ATTR_UNROLL && (g_cf.cli_flags & CLI_VERILOG))
            l->unroll = a->arg < 2 ? 2 : a->arg > 16 ? 16 : a->arg;
    if (CF_DEBUG) CF_DEBUG->current.line = fn->span.line;
    c->start_node = g_cf.node_count;
    Type ret = type(fn->ret_type, fn->ret_struct_id);
    unsigned slot = 0;
    l->result = indirect_result(l, ret) ? read_slot(scalar(RS_TY_PTR), slot++) : WIRE_NONE;
    for (size_t j = 0; j < fn->param_count; j++) {
        const RsParam *p = &fn->params[j];
        Type t = param_type(p);
        Binding b;
        if (record(l, t) || p->is_ref) {
            Wire addr = read_slot(scalar(RS_TY_PTR), slot++);
            b = direct(fetch(l, t, addr, 0));
        } else {
            b = direct(value(t, slot++));
            if (pair(t)) b.value.hi = slot++;
            b.slots = true;
            if (!p->is_mut) b = direct(get(b));
        }
        bind(l, b, !p->is_ref, true, p->name, p->name_len);
    }
    for (size_t i = 0; i < fn->body.count; i++) statement(l, fn->body.items[i]);
    if (fn->body.tail) {
        Value v = typed_expr(l, fn->body.tail, ret);
        return_value(l, v);
    } else if (!fn->body.count || fn->body.items[fn->body.count - 1]->kind != RS_STMT_RETURN) {
        if (ret.kind == RS_TY_VOID) return_value(l, unit());
        else if (!indirect_result(l, ret)) return_value(l, value(scalar(RS_TY_I64), num(0)));
        else node(OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    }
    c->end_node = g_cf.node_count;
}

void rs_lower_module(RsModule *mod, const char *path) {
    size_t lowered_count = 0;
    for (size_t i = 0; i < mod->fn_count; i++) {
        const RsFn *fn = &mod->fns[i];
        if (!rs_module_crate_active(fn->module_id)) continue;
        if (fn->is_test && !mod->test_mode) continue;
        lowered_count++;
    }
    if (lowered_count > MAX_CORES) cf_die(0, "rust: too many functions");
    Lower l = {.mod = mod};
    l.records = rs_alloc(&mod->arena, mod->struct_count * sizeof(Layout));
    l.tuples = rs_alloc(&mod->arena, mod->tuple_count * sizeof(Layout));
    l.enums = rs_alloc(&mod->arena, mod->enum_count * sizeof(Layout));
    l.drops = rs_alloc(&mod->arena, mod->struct_count * sizeof(int));
    l.fn_core = rs_alloc(&mod->arena, mod->fn_count * sizeof(int));
    l.fn_ext = rs_alloc(&mod->arena, mod->fn_count * sizeof(int));
    l.evaluating = rs_alloc(&mod->arena, mod->const_count * sizeof(bool));
    for (size_t i = 0; i < mod->struct_count; i++) l.drops[i] = -1;
    for (size_t i = 0; i < mod->fn_count; i++) {
        l.fn_core[i] = -1;
        l.fn_ext[i] = -1;
    }
    if (CF_DEBUG) {
        CF_DEBUG->generated = false;
        cf_debug_location(path, 1);
    }
    for (size_t i = 0; i < mod->fn_count; i++) {
        const RsFn *fn = &mod->fns[i];
        if (fn->name_len > 6 && !memcmp(fn->name + fn->name_len - 6, "__drop", 6) &&
            fn->param_count == 1 && fn->params[0].is_ref &&
            fn->params[0].type == RS_TY_STRUCT &&
            fn->params[0].struct_id >= 0 &&
            (size_t)fn->params[0].struct_id < mod->struct_count &&
            l.drops[fn->params[0].struct_id] < 0)
            l.drops[fn->params[0].struct_id] = (int)i;
    }
    for (size_t i = 0; i < mod->fn_count; i++) {
        const RsFn *fn = &mod->fns[i];
        if (!rs_module_crate_active(fn->module_id)) continue;
        if (fn->is_test && !mod->test_mode) continue;
        unsigned id = declare_function(&l, fn, path);
        l.fn_core[i] = (int)id;
    }
    for (size_t i = 0; i < mod->fn_count; i++) {
        if (!rs_module_crate_active(mod->fns[i].module_id)) continue;
        if (mod->fns[i].is_test && !mod->test_mode) continue;
        lower_function(&l, (unsigned)i);
    }
    if (mod->test_mode) {
        unsigned id = g_cf.core_count++;
        if (id >= MAX_CORES) cf_die(0, "rust: too many functions");
        IPCore *c = &g_cf.cores[id];
        cf_reset_core(c);
        strcpy(c->name, "main");
        cf_core_origin(c, path, 1, "main");
        g_cf.main_core_id = id;
        c->ret_type = abi_type(scalar(RS_TY_I32));
        c->is_defined = true;
        c->num_params = 2;
        c->param_offset = cf_reserve_param_types(2);
        g_cf.param_types[c->param_offset] = abi_type(scalar(RS_TY_I32));
        g_cf.param_types[c->param_offset + 1] = abi_type(scalar(RS_TY_PTR));
        l.core = c;
        RsFn test_fn_meta;
        memset(&test_fn_meta, 0, sizeof(test_fn_meta));
        test_fn_meta.ret_type = RS_TY_I32;
        l.fn = &test_fn_meta;
        l.count = 0;
        l.unroll = 1;
        unsigned argc_slot = new_slot(&l, scalar(RS_TY_I32));
        unsigned argv_slot = new_slot(&l, scalar(RS_TY_PTR));
        unsigned name_slot = new_slot(&l, scalar(RS_TY_PTR));
        c->start_node = g_cf.node_count;

        int strcmp_id = runtime_strcmp();
        int printf_id = runtime("printf", true);

        Wire argc_w = read_slot(scalar(RS_TY_I32), argc_slot);
        unsigned list_lbl = label();
        unsigned dispatch_lbl = label();

        /* if (argc < 2) goto list; */
        branch(OP_BRNZ, cmp(CC_LT, argc_w, num(2)), list_lbl);
        /* name = argv[1] */
        Wire argv_w = read_slot(scalar(RS_TY_PTR), argv_slot);
        Wire name_init = load(scalar(RS_TY_PTR), argv_w, 8);
        write_slot(name_slot, name_init);
        Wire list_flag = node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                              cf_store_literal("--list", 7));
        Wire cmp_args[2] = {read_slot(scalar(RS_TY_PTR), name_slot), list_flag};
        Wire is_list = call(&l, true, strcmp_id, scalar(RS_TY_I32), cmp_args, 2);
        branch(OP_BRZ, is_list, list_lbl);
        jump(dispatch_lbl);

        mark(list_lbl);
        for (size_t i = 0; i < mod->fn_count; i++) {
            const RsFn *fn = &mod->fns[i];
            if (!fn->is_test) continue;
            const char *tn = fn->test_name ? fn->test_name : fn->name;
            size_t tl = fn->test_name ? fn->test_name_len : fn->name_len;
            const char *tag_s = fn->is_should_panic ? " [should_panic]" : "";
            size_t tag_l = fn->is_should_panic ? 15 : 0;
            char *line = rs_alloc(&mod->arena, tl + tag_l + 2);
            memcpy(line, tn, tl);
            if (tag_l) memcpy(line + tl, tag_s, tag_l);
            line[tl + tag_l] = '\n';
            line[tl + tag_l + 1] = '\0';
            Wire str_w = node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                              cf_store_literal(line, tl + tag_l + 2));
            call(&l, true, printf_id, scalar(RS_TY_I32), &str_w, 1);
        }
        return_value(&l, value(scalar(RS_TY_I32), num(0)));

        mark(dispatch_lbl);
        for (size_t i = 0; i < mod->fn_count; i++) {
            const RsFn *fn = &mod->fns[i];
            if (!fn->is_test) continue;
            const char *tn = fn->test_name ? fn->test_name : fn->name;
            size_t tl = fn->test_name ? fn->test_name_len : fn->name_len;
            char *zname = rs_alloc(&mod->arena, tl + 1);
            memcpy(zname, tn, tl);
            zname[tl] = '\0';
            Wire tstr = node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                             cf_store_literal(zname, tl + 1));
            Wire dargs[2] = {read_slot(scalar(RS_TY_PTR), name_slot), tstr};
            Wire eq = call(&l, true, strcmp_id, scalar(RS_TY_I32), dargs, 2);
            unsigned next_lbl = label();
            branch(OP_BRNZ, eq, next_lbl);
            call(&l, false, l.fn_core[i], scalar(RS_TY_VOID), NULL, 0);
            return_value(&l, value(scalar(RS_TY_I32), num(0)));
            mark(next_lbl);
        }
        Wire fmt = node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                        cf_store_literal("unknown test: %s\n", 18));
        Wire uargs[2] = {fmt, read_slot(scalar(RS_TY_PTR), name_slot)};
        call(&l, true, printf_id, scalar(RS_TY_I32), uargs, 2);
        return_value(&l, value(scalar(RS_TY_I32), num(2)));
        c->end_node = g_cf.node_count;
    }
}
