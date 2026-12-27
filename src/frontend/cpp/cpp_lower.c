/* C++ lowering: CppTU AST -> netlist IR (direct, per docs/cpp.md). */
#include "cpp.h"
#include <execinfo.h>
#include "frontend/diag.h"

#include <stdarg.h>

#define CPP_MAX_VARS 8192
#define CPP_MAX_TYPE_DEPTH 32

typedef struct {
    char name[192];
    CppType type;
    uint32_t off;         /* stack offset (locals) */
    uint32_t goff;        /* data offset (globals) */
    bool is_global;
    bool const_known;
    int64_t const_value;
    bool mp_const_known;
    int64_t mp_const;
} CppVar;

typedef struct {
    uint16_t wire;        /* value wire (rvalue) */
    uint16_t addr;        /* address wire (lvalue) */
    CppType type;
    bool lvalue;
} CppValue;

static CppTU *TU;
static IPCore *core;
static CppVar vars[CPP_MAX_VARS];
static int nvars;
static int lam_collect_floor; /* -1/0 = disabled; see lambda_collect_captures */
static int scope_base[128];
static int nscopes;
static CppType cur_ret;
static char fn_label_names[256][128];
static uint32_t fn_label_ids[256];
static int fn_nlabels;
static bool cur_has_out;
static bool cur_core_uses_vector;
static int cur_fn_ns;
static int cur_local_base;
static void emit_dtors_from(int var_floor, int line);
static char cur_stream_param[128];

/* active using-directives/declarations for the current function scope */
typedef struct {
    int target_ns;
    bool is_namespace;
    char qname[256];
} ActiveUsing;
static ActiveUsing active_usings[64];
static int nactive_usings;
static int using_dir_base[128];
static int cur_this_struct = -1;
static bool nsdi_mode; /* applying NSDMI: members hide outer locals */
static bool cur_ret_is_ref;
static bool cur_is_main;
static int noemit;
static int static_counter;

static uint16_t node(uint8_t op, uint8_t flags, uint8_t aux,
                     uint16_t l, uint16_t r, int32_t imm) {
    if (noemit > 0) return WIRE_NONE;
    if (g_cf.node_count >= MAX_NODES) cpp_die(0, "cpp: netlist node limit exceeded");
    return cf_ir_append(op, flags, aux, l, r, WIRE_NONE, imm);
}

static uint16_t node3(uint8_t op, uint8_t flags, uint8_t aux,
                      uint16_t l, uint16_t r, uint16_t in2, int32_t imm) {
    if (noemit > 0) return WIRE_NONE;
    uint16_t id = node(op, flags, aux, l, r, imm);
    g_cf.nodes[id].in2 = in2;
    return id;
}

static uint16_t const_int(int64_t v) {
    if (noemit > 0) return WIRE_NONE;
    return node(OP_CONST, FLAG_PURE | (v >= 0 ? FLAG_NONNEG : 0), 0,
                WIRE_NONE, WIRE_NONE, (int32_t)cf_add_const(v));
}

static uint16_t const_f64(double v) {
    if (noemit > 0) return WIRE_NONE;
    uint64_t bits;
    memcpy(&bits, &v, sizeof(bits));
    return node(OP_CONST, FLAG_PURE | FLAG_FLOAT, 0,
                WIRE_NONE, WIRE_NONE, (int32_t)cf_add_const((int64_t)bits));
}

static uint16_t const_f32(float v) {
    if (noemit > 0) return WIRE_NONE;
    uint32_t bits;
    memcpy(&bits, &v, sizeof(bits));
    uint16_t w = node(OP_CONST, FLAG_PURE | FLAG_FLOAT | FLAG_F32, 0,
                      WIRE_NONE, WIRE_NONE, (int32_t)cf_add_const((int64_t)(int32_t)bits));
    return w;
}

/* identical string literals share one address (g++ merges them) */
static char *str_lit_cache[4096];
static size_t str_lit_cache_len[4096];
static int32_t str_lit_cache_off[4096];
static int n_str_lit_cache;

static uint16_t str_addr(const char *bytes, size_t len) {
    if (noemit > 0) return WIRE_NONE;
    for (int i = 0; i < n_str_lit_cache; i++) {
        if (str_lit_cache_len[i] == len && !memcmp(str_lit_cache[i], bytes, len))
            return node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                        str_lit_cache_off[i]);
    }
    int32_t off = (int32_t)cf_store_literal(bytes, len + 1);
    if (n_str_lit_cache < 4096) {
        int i = n_str_lit_cache++;
        str_lit_cache[i] = cpp_alloc(len + 1);
        memcpy(str_lit_cache[i], bytes, len);
        str_lit_cache[i][len] = '\0';
        str_lit_cache_len[i] = len;
        str_lit_cache_off[i] = off;
    }
    return node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, off);
}

static uint8_t mem_kind_for(const CppType *t) {
    if (t->is_member_ptr)
        return cf_ptr_size() == 4 ? MEM_U32 : MEM_I64;
    if (t->ptr > 0 || t->is_ref || t->ndims > 0)
        return cf_ptr_size() == 4 ? MEM_U32 : MEM_I64;
    switch (t->base) {
    case TY_BOOL: return MEM_U8;
    case TY_I8: return MEM_I8;
    case TY_U8: return MEM_U8;
    case TY_I16: return MEM_I16;
    case TY_U16: return MEM_U16;
    case TY_I32: return MEM_I32;
    case TY_U32: return MEM_U32;
    case TY_F32: return MEM_F32;
    case TY_F64: return MEM_F64;
    default: return MEM_I64;
    }
}

static bool type_is_float(const CppType *t) {
    return t->ptr == 0 && t->ndims == 0 && !t->is_ref &&
           (t->base == TY_F32 || t->base == TY_F64);
}

static bool type_is_integral(const CppType *t) {
    if (t->ptr > 0 || t->is_ref || t->ndims > 0) return true;
    switch (t->base) {
    case TY_BOOL: case TY_I8: case TY_U8: case TY_I16: case TY_U16:
    case TY_I32: case TY_U32: case TY_I64: case TY_U64:
        return true;
    default: return false;
    }
}

static bool type_is_unsigned(const CppType *t) {
    return t->ptr > 0 || t->ndims > 0 || t->base == TY_U8 || t->base == TY_U16 ||
           t->base == TY_U32 || t->base == TY_U64 || t->base == TY_BOOL;
}

static uint16_t load_at(uint16_t addr, const CppType *t, int32_t off) {
    uint8_t flags = FLAG_PURE | (type_is_float(t) ? FLAG_FLOAT : 0) |
                    (t->base == TY_F32 && type_is_float(t) ? FLAG_F32 : 0);
    return node(OP_MEM_LD, flags, MEM_AUX(mem_kind_for(t), 0), addr, WIRE_NONE, off);
}

static void store_at(uint16_t addr, const CppType *t, int32_t off, uint16_t val) {
    node3(OP_MEM_ST, 0, MEM_AUX(mem_kind_for(t), 0), addr, WIRE_NONE, val, off);
}

static uint32_t stack_alloc(uint32_t size, uint32_t align) {
    if (!core) return 0; /* registration-time probes have no active frame */
    if (align == 0) align = 1;
    uint32_t off = (core->local_mem_bytes + align - 1) & ~(align - 1);
    core->local_mem_bytes = off + size;
    cf_record_local_object(core, off, size ? size : 1);
    return off;
}

static uint16_t stack_addr(uint32_t off) {
    return node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, (int32_t)off);
}

static uint16_t glob_addr(uint32_t off) {
    return node(OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, (int32_t)off);
}

static uint16_t add_off(uint16_t addr, int32_t off) {
    if (off == 0 || noemit > 0) return addr;
    uint16_t c = const_int(off);
    return node(OP_ADD, FLAG_PURE, 0, addr, c, 0);
}

static uint16_t alloc_slot(const CppType *t) {
    uint8_t flags = type_is_float(t) ? FLAG_FLOAT : 0;
    if (t->base == TY_F32 && type_is_float(t)) flags |= FLAG_F32;
    uint16_t slot = cf_add_core_slot(core, (FlopSlot){
        .is_fp = flags != 0, .is_f32 = (flags & FLAG_F32) != 0});
    cf_flop_count(core, flags & FLAG_FLOAT);
    return slot;
}

static CppValue make_value(uint16_t wire, CppType type) {
    CppValue v;
    memset(&v, 0, sizeof(v));
    v.wire = wire;
    v.type = type;
    return v;
}

static CppValue make_lvalue(uint16_t addr, CppType type) {
    CppValue v;
    memset(&v, 0, sizeof(v));
    v.addr = addr;
    v.type = type;
    v.lvalue = true;
    return v;
}

/* element type after one subscript / decay */
static CppType elem_type(const CppType *t) {
    CppType e = *t;
    e.is_ref = 0;
    if (e.ptr_to_array && e.ptr > 0) {
        /* pointer-to-array: peeling the pointer keeps the dimensions */
        e.ptr--;
        e.ptr_to_array = false;
        return e;
    }
    if (e.is_decayed && e.ptr > 0) {
        /* pointer-to-subarray: element is the true sub-array */
        e.ptr--;
        e.is_decayed = 0;
        return e;
    }
    if (e.ndims > 0) {
        e.ndims--;
        for (int i = 0; i < CPP_MAX_DIMS - 1; i++) e.dims[i] = t->dims[i + 1];
        e.dims[CPP_MAX_DIMS - 1] = 0;
        if (e.ndims == 0) {
            e.is_decayed = 0;
        }
    } else if (e.ptr > 0) {
        e.ptr--;
    }
    return e;
}

static CppType decay_type(const CppType *t) {
    CppType e = *t;
    e.is_ref = 0;
    if (e.ptr_to_array && e.ptr > 0) return e; /* already a pointer */
    if (e.is_decayed) return e;
    if (e.ndims > 0) {
        /* pointer to first sub-array: trailing dimensions survive */
        for (int i = 1; i < e.ndims; i++) e.dims[i - 1] = t->dims[i];
        e.ndims--;
        e.ptr = t->ptr + 1;
        e.is_decayed = 1;
        if (e.ndims == 0) e.ptr_to_array = false;
    }
    return e;
}

static CType abi_type(const CppType *t) {
    CType c;
    memset(&c, 0, sizeof(c));
    if (t->is_member_ptr) {
        c.base = TY_I64;
        return c;
    }
    if (t->struct_id >= 0 && t->struct_id < TU->nstruct && t->ptr == 0 && t->ndims == 0)
        c.base = (uint16_t)(TY_STRUCT_BASE + TU->structs[t->struct_id].ir_id);
    else
        c.base = t->base;
    c.ptr_depth = (uint16_t)(t->ptr + t->ndims > 0 ? t->ptr + 1 : t->ptr);
    c.is_array = t->ndims > 0;
    return c;
}

static uint16_t rvalue_of(CppValue v);
static bool lambda_to_fnptr_designator(const CppType *from, const CppType *to,
                                       uint16_t *out, int line);
static CppFunction *find_fn_designator(CppExpr *e);
static CppFunction *find_fn_by_qname(const char *qname);
static bool type_same_key(const CppType *a, const CppType *b);
static int arg_type_score(const CppType *param, const CppType *arg);
static uint16_t call_method_fn_sid(CppFunction *fn, uint16_t this_addr,
                                   CppExpr **args, int nargs, int line, int static_sid);
static CppValue wrap_call_result(CppFunction *fn, uint16_t w, int line);

static CppFunction *find_conversion_fn(int sid, const CppType *dst, int depth) {
    if (sid < 0 || sid >= TU->nstruct || depth > 8) return NULL;
    CppStruct *s = &TU->structs[sid];
    CppFunction *best = NULL;
    int bestscore = 1000;
    for (int i = 0; i < s->nmethods; i++) {
        CppFunction *fn = &TU->fns[s->method_ids[i]];
        if (!fn->is_conversion) continue;
        if (type_same_key(&fn->ret, dst)) return fn;
        int sc = (fn->ret.is_auto || fn->ret.dt_expr || fn->ret.is_decltype_auto)
                     ? 1
                     : arg_type_score(&fn->ret, dst);
        if (sc < bestscore) { bestscore = sc; best = fn; }
    }
    if (best && bestscore < 100) return best;
    for (int i = 0; i < s->nbases; i++) {
        CppFunction *r = find_conversion_fn(s->bases[i].struct_id, dst, depth + 1);
        if (r) return r;
    }
    return NULL;
}

static uint16_t convert_wire(uint16_t w, const CppType *from, const CppType *to, int line) {
    if (w == WIRE_NONE || noemit > 0) return w;
    {
        uint16_t dw;
        if (lambda_to_fnptr_designator(from, to, &dw, line)) return dw;
    }
    /* bitset proxy reference -> bool/scalar */
    if (from->struct_id >= 0 && TU->structs[from->struct_id].is_bitref) {
        CppType pt2 = cpp_type_scalar(TY_VOID);
        pt2.ptr = 1;
        CppType u64t = cpp_type_scalar(TY_U64);
        uint16_t wp = load_at(w, &pt2, 0);
        uint16_t mask = load_at(w, &u64t, 8);
        uint16_t word = load_at(wp, &u64t, 0);
        uint16_t bw = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                           node(OP_AND, FLAG_PURE, 0, word, mask, 0), const_int(0), 0);
        CppType boolt = cpp_type_scalar(TY_BOOL);
        if (to->base == TY_BOOL && to->ptr == 0 && to->ndims == 0)
            return bw;
        return convert_wire(bw, &boolt, to, line);
    }
    /* user-defined conversion: class -> non-class via operator T() */
    if (from->struct_id >= 0 && from->ptr == 0 && from->ndims == 0 && !from->is_ref &&
        !(to->struct_id >= 0 && to->ptr == 0 && to->ndims == 0)) {
        if (TU->structs[from->struct_id].is_node_handle && to->base == TY_BOOL &&
            to->ptr == 0 && to->ndims == 0 && !to->is_ref) {
            CppType u64z = cpp_type_scalar(TY_U64);
            CppStruct *ns9 = &TU->structs[from->struct_id];
            return node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                        load_at(add_off(w, (int32_t)ns9->fields[1].offset), &u64z, 0),
                        const_int(0), 0);
        }
        if (TU->structs[from->struct_id].is_sentry && to->base == TY_BOOL &&
            to->ptr == 0 && to->ndims == 0 && !to->is_ref) {
            CppType u64z = cpp_type_scalar(TY_U64);
            return node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                        load_at(w, &u64z, 0), const_int(0), 0);
        }
        if (TU->structs[from->struct_id].is_ios && to->base == TY_BOOL &&
            to->ptr == 0 && to->ndims == 0 && !to->is_ref) {
            CppType u64z = cpp_type_scalar(TY_U64);
            uint16_t st = load_at(add_off(w, 32), &u64z, 0);
            return node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, st, const_int(0), 0);
        }
        CppFunction *cfn = find_conversion_fn(from->struct_id, to, 0);
        if (cfn) {
            static int conv_depth;
            if (conv_depth < 8) {
                conv_depth++;
                uint16_t cw = call_method_fn_sid(cfn, w, NULL, 0, line, from->struct_id);
                CppValue cv = wrap_call_result(cfn, cw, line);
                uint16_t rw = rvalue_of(cv);
                uint16_t out = convert_wire(rw, &cfn->ret, to, line);
                conv_depth--;
                return out;
            }
        }
    }
    bool from_float = type_is_float(from);
    bool to_float = type_is_float(to);
    bool to_ptr = to->ptr > 0 || to->is_ref || to->ndims > 0;
    bool from_ptr = from->ptr > 0 || from->is_ref || from->ndims > 0;
    if (to->base == TY_BOOL && to->ptr == 0 && to->ndims == 0 && !to->is_ref) {
        if (from_float) {
            uint16_t z = from->base == TY_F32 ? const_f32(0.0f) : const_f64(0.0);
            uint8_t fl = FLAG_PURE | FLAG_FLOAT | FLAG_BOOL |
                         (from->base == TY_F32 ? FLAG_F32 : 0);
            return node(OP_FCMP, fl, CC_NE, w, z, 0);
        }
        return node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, w, const_int(0), 0);
    }
    if (to_float) {
        if (from_float) {
            if (from->base == TY_F32 && to->base == TY_F64)
                return node(OP_F32_TO_F64, FLAG_PURE | FLAG_FLOAT, 0, w, WIRE_NONE, 0);
            if (from->base == TY_F64 && to->base == TY_F32)
                return node(OP_F64_TO_F32, FLAG_PURE | FLAG_FLOAT | FLAG_F32, 0, w, WIRE_NONE, 0);
            return w;
        }
        /* narrow integers may carry garbage high bits in the wire;
         * widen (mask/extend) to 64 bits before converting */
        CppType wide9;
        const CppType *from2 = from;
        if (!from_ptr && from->base != TY_I64 && from->base != TY_U64 &&
            from->base != TY_BOOL && from->base != TY_VOID) {
            wide9 = cpp_type_scalar(type_is_unsigned(from) ? TY_U64 : TY_I64);
            wide9.template_param = -1;
            w = convert_wire(w, from, &wide9, line);
            from2 = &wide9;
        }
        uint8_t op = type_is_unsigned(from2) && !from_ptr ? OP_UTOF : OP_ITOF;
        uint8_t fl = FLAG_PURE | FLAG_FLOAT | (to->base == TY_F32 ? FLAG_F32 : 0);
        return node(op, fl, 0, w, WIRE_NONE, 0);
    }
    if (from_float) {
        uint8_t op = to->base == TY_U64 || to->base == TY_U32 || to->base == TY_U16 ||
                     to->base == TY_U8 ? OP_FTOU : OP_FTOI;
        uint8_t fl = FLAG_PURE | FLAG_FLOAT | (from->base == TY_F32 ? FLAG_F32 : 0);
        uint16_t r = node(op, fl, 0, w, WIRE_NONE, 0);
        return convert_wire(r, &(CppType){.base = TY_I64, .struct_id = -1}, to, line);
    }
    if (to_ptr || from_ptr) return w;
    if (to->base == from->base) return w;
    /* integer width adjustment */
    switch (to->base) {
    case TY_I8: return node(OP_SXTB, FLAG_PURE, 0, w, WIRE_NONE, 0);
    case TY_U8: return node(OP_UXTB, FLAG_PURE, 0, w, WIRE_NONE, 0);
    case TY_I16: return node(OP_SXTH, FLAG_PURE, 0, w, WIRE_NONE, 0);
    case TY_U16: return node(OP_UXTH, FLAG_PURE, 0, w, WIRE_NONE, 0);
    case TY_I32: return node(OP_SXTW, FLAG_PURE, 0, w, WIRE_NONE, 0);
    case TY_U32: {
        uint16_t m = const_int((int64_t)0xffffffffLL);
        return node(OP_AND, FLAG_PURE, 0, w, m, 0);
    }
    case TY_U64:
    case TY_I64:
        /* widening to 64 bits: zero-extend unsigned sources, sign-extend
         * signed ones (the wire may carry all-ones from 32-bit ops) */
        switch (from->base) {
        case TY_U32: {
            uint16_t m = const_int((int64_t)0xffffffffLL);
            return node(OP_AND, FLAG_PURE, 0, w, m, 0);
        }
        case TY_U16: return node(OP_UXTH, FLAG_PURE, 0, w, WIRE_NONE, 0);
        case TY_U8: return node(OP_UXTB, FLAG_PURE, 0, w, WIRE_NONE, 0);
        case TY_I32: return node(OP_SXTW, FLAG_PURE, 0, w, WIRE_NONE, 0);
        case TY_I16: return node(OP_SXTH, FLAG_PURE, 0, w, WIRE_NONE, 0);
        case TY_I8: return node(OP_SXTB, FLAG_PURE, 0, w, WIRE_NONE, 0);
        default: return w;
        }
    default: return w;
    }
}

/* forward */
static CppValue lower_expr(CppExpr *e);
bool cpp_const_eval_expr(CppExpr *e, int64_t *out);
static CppValue lower_call(CppExpr *e);
static CppType resolve_decltype_type(CppType t, CppExpr *init_hint, int line);
static uint32_t alloc_global_storage(const char *mangled, const CppType *type,
                                     CppExpr *init, int line, bool exported);
static int instantiate_variable_template_expr(CppExpr *e);
static void lower_stmt(CppStmt *s);
static CppValue lower_lvalue(CppExpr *e);
static CppValue probe_expr_type(CppExpr *sub);
static CppValue lower_incdec(CppExpr *e, bool prefix);
static uint16_t truth_wire(CppValue v, int line);
static bool type_is_vector(const CppType *t);
static bool type_is_string(const CppType *t);
static void str_assign_cstr(uint16_t addr, uint16_t cstr, int line);
static uint16_t call_method_fn(CppFunction *fn, uint16_t this_addr,
                               CppExpr **args, int nargs, int line);
static CppType str_elem_type(void);
static uint16_t vec_load_cap(uint16_t addr);
static uint16_t vec_load_size(uint16_t addr);
static void vec_set_size(uint16_t addr, uint16_t v);
static void vec_reserve(uint16_t addr, const CppType *elem, uint16_t need, int line);
static uint16_t vec_load_data(uint16_t addr, const CppType *elem);
static uint16_t str_ptr_of(CppValue v);
static void str_assign_cstr(uint16_t addr, uint16_t src, int line);
static bool type_is_forward_list(const CppType *t);
static bool type_is_bitset(const CppType *t);
typedef struct {
    const CppTemplate *tmpl;
    CppType types[CPP_MAX_TPL_PARAMS];
    int64_t vals[CPP_MAX_TPL_PARAMS];
    bool has_type[CPP_MAX_TPL_PARAMS];
    bool has_val[CPP_MAX_TPL_PARAMS];
    /* bound parameter pack (one pack per instantiation) */
    CppType *pack_types;
    int64_t *pack_vals;
    int pack_n;
    int pack_idx;
    char pack_fn_name[128]; /* function parameter pack being expanded,
                               empty = none (template packs use pack_types
                               for argument-list splicing only) */
} Subst;
static CppType subst_type(const CppType *t, const Subst *sb);
static CppFunction *instantiate_member_template(int tmpl_idx, int sid, Subst *sb,
                                                const CppTemplate *synth);
static CppExpr *clone_expr(CppExpr *e, const Subst *sb);
static CppFunction *resolve_ctor(int sid, CppType *argt, int nargs, CppExpr **args,
                                 int line);
static bool bind_tpl_pattern(const CppType *pattern, const CppType *actual,
                             CppType *bound, bool *has, const CppTemplate *tmpl);
static void subst_fill_defaults(const CppTemplate *tmpl, Subst *sb, int nargs_in);
static CppStmt *clone_stmt(CppStmt *s, const Subst *sb);
static uint16_t bitset_to_string_value(int sid, uint16_t addr, int line);
static bool type_is_bitref(const CppType *t);
static bool type_is_list(const CppType *t);
static bool type_is_set(const CppType *t);
static bool type_is_map(const CppType *t);
static bool type_is_seq(const CppType *t);
static uint16_t seq_elem_addr(uint16_t addr, const CppType *elem, uint16_t idx);
static uint16_t seq_materialize(const CppType *t, CppValue *v, int line);
static uint16_t seq_key_compare(uint16_t a_addr, uint16_t b_addr, const CppType *kt,
                                int op, int line);
static void seq_lower_bound(uint16_t addr, const CppType *elem, const CppType *kt,
                            uint16_t key_addr, uint32_t idx_off, int line);
static uint16_t seq_found_at(uint16_t addr, const CppType *elem, const CppType *kt,
                             uint16_t idx, uint16_t key_addr, int line);
static void materialize_initializer_list(uint16_t addr, int sid, CppExpr *init, int line);
static uint16_t seq_insert_sorted(uint16_t addr, const CppType *elem, const CppType *kt,
                                  uint16_t elem_temp_addr, uint32_t idx_off,
                                  uint32_t found_off, int line, bool allow_dup);
static bool type_is_class(const CppType *t);
static int base_offset_to(int sid, int owner, int depth);
static void mp_null_check(uint16_t val, int line);
static int vec_method_id(const char *name);
static int find_vector_struct_by_elem(const CppType *elem);
static bool try_member_ptr_value(CppExpr *operand, int64_t *out_val, CppType *out_type);
static bool type_is_reviter(const CppType *t);
static uint16_t reviter_ptr_of(CppValue v, const CppType *elem);
static CppField *lookup_field(int sid, const char *name, int *owner_out,
                              uint32_t *off_out, int depth);
static bool access_allowed(int owner, uint8_t access);
static void access_die(int line, const char *name, int owner, uint8_t access);
static CppFunction *find_method(int sid, const char *mname, CppType *argt, int nargs);
static CppValue throw_value(CppValue v, CppType tt, int line);
static void throw_std_exception(const char *tname, const char *msg, int line);
static bool has_named_struct(const char *name) {
    for (int i = 0; i < TU->nstruct; i++)
        if (!strcmp(TU->structs[i].name, name)) return true;
    return false;
}
static void throw_std_exception(const char *tname, const char *msg, int line);
static void register_function_core(CppFunction *fn);
static void sp_decref_shared_addr(uint16_t addr, const CppType *type, int line);
static void sp_decref_weak_addr(uint16_t addr, const CppType *type, int line);
static void sp_destroy_unique_addr(uint16_t addr, const CppType *type, int line);
static bool type_is_smart_ptr(const CppType *t);
static uint16_t sp_load_ctrl(uint16_t addr);
static void sp_incref(uint16_t ctrl, int off, int line);
static bool sp_rhs_is_move(CppExpr *e);
static void deep_smart_incref(const CppType *t, uint16_t addr, int line, int depth);
static void deep_smart_zero(const CppType *t, uint16_t addr, int depth);
static CppExpr *lambda_first_return_expr(CppStmt *body);
static CppType smart_elem_type(const CppType *t);
static uint16_t sp_load_ptr_field(uint16_t addr);
static void str_terminate(uint16_t addr);
static CppFunction *find_method_full(int sid, const char *mname, CppType *argt,
                                     int nargs, int depth, int *owner_out);
static uint16_t adjust_this(uint16_t addr, int sid, int owner);
static void store_init(uint16_t addr, const CppType *type, CppExpr *init, int line);
static bool type_is_pair_or_tuple(const CppType *t);
static void tuple_elementwise_init(uint16_t dst, const CppType *dtype,
                                   uint16_t src, const CppType *stype, int line);
static void smart_construct(uint16_t addr, const CppType *type, CppExpr **args, int nargs, int line);
static CppFunction *find_default_ctor(int sid);
static uint32_t typeinfo_global_for(const CppType *t, int *gv_out);
static void type_key_rec(const CppType *t, char *out, size_t cap, int depth);
static int64_t type_tag_of_fwd(const CppType *t);
static bool type_is_function_builtin(const CppType *t);
static bool type_is_packaged_task_t(const CppType *t);
static bool type_is_function_or_packaged(const CppType *t);
static void function_construct_into(uint16_t addr, const CppType *type,
                                    CppExpr **args, int nargs, int line);
static void packaged_construct_into(uint16_t addr, const CppType *type,
                                    CppExpr **args, int nargs, int line);
static CppValue function_invoke(uint16_t addr, const CppType *type,
                                CppExpr **args, int nargs, int line);
static CppValue packaged_invoke(uint16_t addr, const CppType *type,
                                CppExpr **args, int nargs, int line);
static void function_swap_blocks(uint16_t aaddr, uint16_t baddr, uint32_t sz, int line);
static bool type_is_refwrap(const CppType *t);
static void refwrap_construct_into(uint16_t addr, const CppType *type,
                                   CppExpr **args, int nargs, int line);
static bool type_is_insert_iter(const CppType *t);
static void insert_iter_construct_into(uint16_t addr, const CppType *type,
                                       CppExpr **args, int nargs, int line);
static void insert_iter_assign(uint16_t addr, const CppType *type, CppValue *rv,
                               int line);
static void istream_iter_extract(uint16_t addr, const CppType *type, int line);
static void ss_extract_value(uint16_t ss, CppValue *lv, int line);
static uint16_t ss_load_state(uint16_t ss);
static uint16_t ss_load_pos(uint16_t ss);
static uint16_t ss_data(uint16_t ss);
static void ss_insert_formatted(uint16_t ss, CppValue *v, int line);
static void vec_push_back(uint16_t addr, const CppType *elem, CppValue *val, int line);
static void seq_shift_up(uint16_t addr, const CppType *elem, uint16_t idx, int line);
static void seq_store_elem_at(uint16_t addr, const CppType *elem, uint16_t idx,
                              uint16_t temp);
static uint16_t vec_load_size(uint16_t addr);
static void vec_set_size(uint16_t addr, uint16_t w);
static void emit_function_destroy(uint16_t addr, int line);
static int build_copy_thunk(int functor_sid, int line);
static void function_deep_copy_into(uint16_t addr, uint16_t srcaddr, int line);
static int build_destroy_thunk(int functor_sid, int line);
static void register_struct_ir_lower(CppStruct *s);
static CppFunction *try_member_template(int sid, const char *mname, CppType *argt,
                                        int nargs, CppExpr **args, CppExpr *callee,
                                        int line);
static bool type_is_bind_builtin(const CppType *t);
static bool type_is_memfn_builtin(const CppType *t);
static CppValue bind_construct(CppExpr **args, int nargs, int line);
static CppValue mem_fn_construct(CppExpr **args, int nargs, int line);
static CppValue bind_invoke(uint16_t addr, const CppType *type,
                            CppExpr **args, int nargs, int line);
static CppValue mem_fn_invoke(uint16_t addr, const CppType *type,
                              CppExpr **args, int nargs, int line);
static void vec_copy_assign(uint16_t dst_addr, uint16_t src_addr, const CppType *elem, int line);
static uint16_t copy_arg_addr(const CppType *param, CppExpr *arg, int line);
static void apply_default_init(uint16_t addr, const CppType *type, CppExpr *init, int line);
static void zero_fill(uint16_t addr, uint32_t size, int line);
static uint16_t rvalue_of(CppValue v);
/* captureless lambda -> function-pointer conversion designator wire */
static bool lambda_to_fnptr_designator(const CppType *from, const CppType *to,
                                       uint16_t *out, int line);

/* Address to pass for a reference parameter: the argument's own address
 * for lvalues, or a materialized temporary for prvalues. */
static uint16_t ref_arg_addr(const CppType *param, CppExpr *arg, int line) {
    {
        int sn9 = noemit;
        noemit++;
        CppValue pv9 = lower_expr(arg);
        noemit = sn9;
        if (pv9.type.struct_id >= 0 && TU->structs[pv9.type.struct_id].is_refwrap) {
            CppValue lv9 = lower_lvalue(arg);
            CppType pt9 = cpp_type_scalar(TY_VOID);
            pt9.ptr = 1;
            return load_at(lv9.addr, &pt9, 0);
        }
    }
    int k = arg->kind;
    bool lvalue_cap = k == CE_IDENT || k == CE_SCOPE_IDENT || k == CE_INDEX ||
                      k == CE_MEMBER || k == CE_TERN ||
                      (k == CE_UN && arg->op == TOP_STAR) ||
                      (k == CE_CAST && arg->type.is_ref);
    if (lvalue_cap && arg->kind != CE_INITLIST &&
        !((arg->kind == CE_IDENT || arg->kind == CE_SCOPE_IDENT) &&
          find_fn_designator(arg))) {
        /* A ternary may still fail in lower_lvalue for non-lvalue arms;
         * that diagnostic is accurate enough. (Function designators are
         * prvalues: decay to a pointer temporary below.) */
        CppValue lv = lower_lvalue(arg);
        return lv.addr;
    }
    CppType rt = *param;
    rt.is_ref = 0;
    rt.ref_kind = 0;
    uint32_t sz = cpp_type_size(&rt);
    if (sz == 0) sz = 8;
    uint32_t off = stack_alloc(sz, cpp_type_align(&rt));
    uint16_t addr = stack_addr(off);
    if (rt.struct_id >= 0 && TU->structs[rt.struct_id].is_initializer_list &&
        arg->kind == CE_INITLIST) {
        zero_fill(addr, sz, line);
        materialize_initializer_list(addr, rt.struct_id, arg, line);
        return addr;
    }
    if (rt.struct_id >= 0 && TU->structs[rt.struct_id].is_initializer_list &&
        arg->kind == CE_INITLIST) {
        zero_fill(addr, sz, line);
        materialize_initializer_list(addr, rt.struct_id, arg, line);
        return addr;
    }
    if (arg->kind == CE_INITLIST && (rt.ndims > 0 || (rt.struct_id >= 0 && rt.ptr == 0))) {
        store_init(addr, &rt, arg, line);
        return addr;
    }
    if (arg->kind == CE_INITLIST && rt.ndims == 0 && rt.struct_id < 0) {
        /* scalar brace-init argument: {} value-initializes, {x} copies x */
        zero_fill(addr, sz, line);
        if (arg->nargs == 1) {
            CppValue v = lower_expr(arg->args[0]);
            store_at(addr, &rt, 0, convert_wire(rvalue_of(v), &v.type, &rt, line));
        }
        return addr;
    }
    {
        /* A call returning a reference (std::move, operator[], ...) is an
         * lvalue even though its syntax is not: bind to the referent
         * instead of copying into a temporary. */
        CppValue v = lower_expr(arg);
        if (v.lvalue) return v.addr;
        if (v.type.is_ref) return v.wire;
        zero_fill(addr, sz, line);
        if (rt.struct_id >= 0 && rt.ptr == 0 && rt.ndims == 0 &&
            v.type.struct_id != rt.struct_id) {
            /* converting construction into the temporary (e.g. a string
             * literal bound to const std::string&): the prvalue wire is
             * not a struct address, so a block copy would be garbage */
            if (type_is_string(&rt) &&
                ((v.type.ptr > 0 && v.type.base == TY_I8) || v.type.ndims > 0)) {
                str_assign_cstr(addr, rvalue_of(v), line);
                return addr;
            }
            if (noemit == 0) {
                CppType at1 = v.type;
                CppFunction *ctor = resolve_ctor(rt.struct_id, &at1, 1, &arg, line);
                if (ctor && ctor->defined && !ctor->defaulted) {
                    CppExpr *one[1] = {arg};
                    (void)call_method_fn(ctor, addr, one, 1, line);
                    return addr;
                }
            }
        }
        if (rt.struct_id >= 0 && rt.ptr == 0 && rt.ndims == 0) {
            node(OP_MEM_BLOCK, 0, 0, addr, v.wire, (int32_t)sz);
        } else if (rt.ndims > 0 && arg->kind == CE_INITLIST) {
            store_init(addr, &rt, arg, line);
        } else if (rt.ndims == 0) {
            store_at(addr, &rt, 0, convert_wire(rvalue_of(v), &v.type, &rt, line));
        } else {
            store_init(addr, &rt, arg, line);
        }
        return addr;
    }
}

static void collect_comma_args(CppExpr *e, CppExpr **out, int *n, int maxout) {
    if (!e || *n >= maxout) return;
    if (e->kind == CE_BIN && e->op == TOP_COMMA) {
        collect_comma_args(e->a, out, n, maxout);
        collect_comma_args(e->b, out, n, maxout);
        return;
    }
    out[(*n)++] = e;
}

static uint16_t call_method_fn(CppFunction *fn, uint16_t this_addr,
                               CppExpr **args, int nargs, int line);
static uint16_t call_method_fn_sid(CppFunction *fn, uint16_t this_addr,
                                   CppExpr **args, int nargs, int line, int static_sid);
static void emit_set_vptr(int sid, uint16_t addr, int line);
static int virtual_slot_of(CppFunction *fn);
static bool virt_dispatch_ok(CppFunction *fn, int static_sid);
static int vptr_field_offset(int sid);
static CppFunction *find_operator_free(const char *opname, CppType *argt, int nargs);
static uint16_t invoke_free_exprs(CppFunction *fn, CppExpr **args, int nargs,
                                  uint16_t first_wire, bool has_first, int line);
static void store_init(uint16_t addr, const CppType *type, CppExpr *init, int line);
static void zero_fill(uint16_t addr, uint32_t size, int line);
static uint16_t rvalue_of(CppValue v);

static uint16_t rvalue_of(CppValue v) {
    if (v.lvalue) {
        CppType t = v.type;
        if (t.ndims > 0 && v.addr == WIRE_NONE) return WIRE_NONE;
        /* array decays; structs are copied by callers that care */
        CppType dt = decay_type(&t);
        if (t.ptr_to_array) {
            if (t.ptr == 0) return v.addr; /* array lvalue behind a ref/call */
            CppType pt = t;
            pt.ndims = 0;
            pt.dims[0] = 0;
            pt.ptr_to_array = false;
            return load_at(v.addr, &pt, 0);
        }
        if (t.is_decayed)
            return load_at(v.addr, &dt, 0); /* pointer stored in the slot */
        if (t.ndims > 0 || t.struct_id >= 0)
            return v.addr; /* decayed pointer / struct address */
        return load_at(v.addr, &dt, 0);
    }
    return v.wire;
}

static uint16_t truth_wire(CppValue v, int line) {
    (void)line;
    if (v.type.struct_id >= 0 && v.type.ptr == 0 && v.type.ndims == 0) {
        CppStruct *ts9 = &TU->structs[v.type.struct_id];
        if (ts9->is_node_handle) {
            uint16_t a9 = v.lvalue ? v.addr : v.wire;
            CppType u64z = cpp_type_scalar(TY_U64);
            return node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                        load_at(add_off(a9, (int32_t)ts9->fields[1].offset), &u64z, 0),
                        const_int(0), 0);
        }
        if (ts9->is_sentry) {
            uint16_t a9 = v.lvalue ? v.addr : v.wire;
            CppType u64z = cpp_type_scalar(TY_U64);
            return node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                        load_at(a9, &u64z, 0), const_int(0), 0);
        }
        if (ts9->is_ios) {
            uint16_t a9 = v.lvalue ? v.addr : v.wire;
            CppType u64z = cpp_type_scalar(TY_U64);
            return node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                        load_at(add_off(a9, 32), &u64z, 0), const_int(0), 0);
        }
        if (ts9->is_function_builtin || ts9->is_packaged_task) {
            uint16_t a9 = v.lvalue ? v.addr : v.wire;
            CppType u64z = cpp_type_scalar(TY_U64);
            return node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                        load_at(add_off(a9, 16), &u64z, 0), const_int(0), 0);
        }
        if (ts9->is_shared_ptr || ts9->is_unique_ptr || ts9->is_weak_ptr) {
            uint16_t a9 = v.lvalue ? v.addr : v.wire;
            CppType pt9 = cpp_type_scalar(TY_VOID);
            pt9.ptr = 1;
            return node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                        load_at(a9, &pt9, 0), const_int(0), 0);
        }
    }
    if (v.lvalue) {
        if (v.type.ndims > 0 || v.type.ptr > 0) {
            uint16_t w = v.lvalue ? v.addr : v.wire;
            if (v.type.ndims == 0 && v.type.struct_id < 0)
                w = rvalue_of(v);
            return node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, w, const_int(0), 0);
        }
        v = make_value(rvalue_of(v), v.type);
    }
    CppType t = v.type;
    CppType boolt = cpp_type_scalar(TY_BOOL);
    return convert_wire(v.wire, &t, &boolt, v.lvalue ? 0 : 0);
}

/* variable table */
static CppVar *var_push(const char *name, CppType type) {
    if (nvars >= CPP_MAX_VARS) cpp_die(0, "cpp: too many variables");
    CppVar *v = &vars[nvars++];
    memset(v, 0, sizeof(*v));
    snprintf(v->name, sizeof(v->name), "%s", name);
    v->type = type;
    return v;
}

static void scope_push(void) {
    if (nscopes >= 128) cpp_die(0, "cpp: scope nesting too deep");
    scope_base[nscopes] = nvars;
    using_dir_base[nscopes] = nactive_usings;
    nscopes++;
}

static void scope_pop(void) {
    if (nscopes <= 0) return;
    nscopes--;
    emit_dtors_from(scope_base[nscopes], 0);
    nvars = scope_base[nscopes];
    nactive_usings = using_dir_base[nscopes];
}

static CppVar *var_lookup(const char *name) {
    for (int i = nvars - 1; i >= 0; i--)
        if (!strcmp(vars[i].name, name)) return &vars[i];
    /* plain name may match a namespaced global */
    if (!strstr(name, "::")) {
        for (int i = nvars - 1; i >= 0; i--) {
            const char *sep = strstr(vars[i].name, "::");
            if (sep && !strcmp(sep + 2, name)) return &vars[i];
        }
    }
    return NULL;
}

static CppVar *var_lookup_exact(const char *name) {
    for (int i = nvars - 1; i >= 0; i--)
        if (!strcmp(vars[i].name, name)) return &vars[i];
    return NULL;
}

static bool ns_in_chain(int from_ns, int target) {
    for (int id = from_ns; id >= 0; id = id > 0 ? TU->namespaces[id].parent : -1)
        if (id == target) return true;
    return false;
}


/* Resolve a textual type name (from a scoped identifier such as
 * `std::vector<int>::iterator`'s prefix) to a CppType for canonical
 * static-member lookup of class-template instantiations. */
static bool resolve_type_text(const char *text_in, CppType *out);

static bool resolve_scalar_text(const char *s, CppType *out) {
    struct { const char *n; uint16_t b; } tab[] = {
        {"void", TY_VOID}, {"bool", TY_BOOL}, {"char", TY_I8},
        {"signed char", TY_I8}, {"unsigned char", TY_U8},
        {"wchar_t", TY_I32}, {"char16_t", TY_U16}, {"char32_t", TY_U32},
        {"short", TY_I16}, {"short int", TY_I16}, {"unsigned short", TY_U16},
        {"unsigned short int", TY_U16},
        {"int", TY_I32}, {"signed", TY_I32}, {"signed int", TY_I32},
        {"unsigned", TY_U32}, {"unsigned int", TY_U32},
        {"long", TY_I64}, {"long int", TY_I64}, {"signed long", TY_I64},
        {"unsigned long", TY_U64}, {"unsigned long int", TY_U64},
        {"long long", TY_I64}, {"long long int", TY_I64},
        {"unsigned long long", TY_U64}, {"unsigned long long int", TY_U64},
        {"float", TY_F32}, {"double", TY_F64}, {"long double", TY_F64},
        {"size_t", TY_U64}, {"ssize_t", TY_I64}, {"ptrdiff_t", TY_I64},
        {"int8_t", TY_I8}, {"uint8_t", TY_U8}, {"int16_t", TY_I16},
        {"uint16_t", TY_U16}, {"int32_t", TY_I32}, {"uint32_t", TY_U32},
        {"int64_t", TY_I64}, {"uint64_t", TY_U64},
        {NULL, 0}
    };
    for (int i = 0; tab[i].n; i++)
        if (!strcmp(s, tab[i].n)) {
            *out = cpp_type_scalar(tab[i].b);
            return true;
        }
    return false;
}

static bool resolve_type_text(const char *text_in, CppType *out) {
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", text_in);
    /* trim spaces */
    char *s = buf;
    while (*s == ' ' || *s == '\t') s++;
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t')) *--e = '\0';
    if (!*s) return false;
    int ptr = 0;
    bool isref = false;
    int refkind = 0;
    for (;;) {
        size_t len = strlen(s);
        if (len > 1 && s[len - 1] == '*') { ptr++; s[--len] = '\0'; }
        else if (len > 1 && s[len - 1] == '&') {
            if (len > 2 && s[len - 2] == '&') { refkind = 2; len -= 2; }
            else { refkind = 1; len--; }
            isref = true;
            s[len] = '\0';
        } else break;
        while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t')) s[--len] = '\0';
    }
    while (!strncmp(s, "const ", 6) || !strncmp(s, "volatile ", 9)) {
        s += !strncmp(s, "const ", 6) ? 6 : 9;
        while (*s == ' ' || *s == '\t') s++;
    }
    CppType base;
    memset(&base, 0, sizeof(base));
    base = cpp_type_scalar(TY_VOID);
    bool ok = false;
    if (resolve_scalar_text(s, &base)) {
        ok = true;
    } else {
        /* template-id? */
        char *lt = strchr(s, '<');
        if (lt && lt != s && s[strlen(s) - 1] == '>') {
            char basebuf[128];
            size_t bl = (size_t)(lt - s);
            if (bl >= sizeof(basebuf)) return false;
            memcpy(basebuf, s, bl);
            basebuf[bl] = '\0';
            const char *lastseg = basebuf;
            for (const char *q = basebuf; *q; q++)
                if (q[0] == ':' && q[1] == ':') lastseg = q + 2;
            /* split args at top-level commas */
            char argsbuf[512];
            snprintf(argsbuf, sizeof(argsbuf), "%s", lt + 1);
            argsbuf[strlen(argsbuf) - 1] = '\0';
            CppType atypes[8];
            int64_t avals[8];
            int na = 0;
            char *p = argsbuf;
            while (*p && na < 8) {
                int depth = 0;
                char *q = p;
                while (*q) {
                    if (*q == '<') depth++;
                    else if (*q == '>') depth--;
                    else if (*q == ',' && depth == 0) break;
                    q++;
                }
                char saved = *q;
                *q = '\0';
                /* numeric argument? */
                char *endp = NULL;
                long long vv = strtoll(p, &endp, 0);
                while (endp && (*endp == ' ' || *endp == '\t')) endp++;
                if (endp && *endp == '\0' && endp != p) {
                    atypes[na] = cpp_type_scalar(TY_I64);
                    avals[na] = vv;
                } else {
                    if (!resolve_type_text(p, &atypes[na])) return false;
                    avals[na] = 0;
                }
                na++;
                if (saved != ',') break;
                p = q + 1;
            }
            if (!na) return false;
            int sid = -1;
            if (!strcmp(lastseg, "vector")) sid = cpp_make_vector_struct_for(atypes[0]);
            else if (!strcmp(lastseg, "list")) sid = cpp_make_seq_struct_for(atypes[0], 0);
            else if (!strcmp(lastseg, "set")) sid = cpp_make_seq_struct_for(atypes[0], 1);
            else if (!strcmp(lastseg, "forward_list")) sid = cpp_make_seq_struct_for(atypes[0], 3);
            else if (!strcmp(lastseg, "initializer_list")) sid = cpp_make_seq_struct_for(atypes[0], 4);
            else if (!strcmp(lastseg, "map")) {
                int psid = cpp_make_pair_struct_for(atypes[0], atypes[1]);
                CppType pt = cpp_type_scalar(TY_VOID);
                pt.struct_id = psid;
                sid = cpp_make_seq_struct_for(pt, 2);
            } else if (!strcmp(lastseg, "pair")) {
                sid = cpp_make_pair_struct_for(atypes[0], atypes[1]);
            } else if (!strcmp(lastseg, "array")) {
                sid = cpp_make_array_struct_for(atypes[0], avals[1]);
            } else if (!strcmp(lastseg, "bitset")) {
                sid = cpp_make_bitset_struct_for(avals[0]);
            } else if (!strcmp(lastseg, "string")) {
                sid = cpp_make_string_struct_for();
            } else {
                int tidx = cpp_find_class_template(basebuf);
                if (tidx < 0) tidx = cpp_find_class_template(lastseg);
                if (tidx >= 0) sid = cpp_instantiate_class_template(tidx, atypes, avals, na);
            }
            if (sid < 0) return false;
            base = cpp_type_scalar(TY_VOID);
            base.struct_id = sid;
            ok = true;
        } else {
            int sid = cpp_struct_find(TU, s);
            if (sid < 0) {
                const char *lastseg = s;
                for (const char *q = s; *q; q++)
                    if (q[0] == ':' && q[1] == ':') lastseg = q + 2;
                sid = cpp_struct_find(TU, lastseg);
            }
            if (sid >= 0) {
                base = cpp_type_scalar(TY_VOID);
                base.struct_id = sid;
                ok = true;
            } else {
                for (int i = 0; i < TU->ntypedef; i++) {
                    if (!strcmp(TU->typedefs[i].name, s)) {
                        base = TU->typedefs[i].type;
                        ok = true;
                        break;
                    }
                }
                if (!ok) {
                    /* last-segment typedef (e.g. "std::mt19937" for a
                     * typedef registered plainly in namespace std) */
                    const char *lastseg2 = s;
                    for (const char *q = s; *q; q++)
                        if (q[0] == ':' && q[1] == ':') lastseg2 = q + 2;
                    for (int i = TU->ntypedef - 1; i >= 0; i--) {
                        if (!strcmp(TU->typedefs[i].name, lastseg2)) {
                            base = TU->typedefs[i].type;
                            ok = true;
                            break;
                        }
                    }
                }
            }
        }
    }
    if (!ok) return false;
    base.ptr += (uint8_t)ptr;
    if (isref) {
        base.is_ref = 1;
        base.ref_kind = (uint8_t)refkind;
    }
    *out = base;
    return true;
}

static CppVar *var_lookup_template_static(const char *name) {
    /* find last "::" at angle depth 0 */
    int depth = 0;
    const char *last = NULL;
    for (const char *p = name; *p; p++) {
        if (*p == '<') depth++;
        else if (*p == '>') depth--;
        else if (*p == ':' && p[1] == ':' && depth == 0) last = p;
    }
    if (!last) return NULL;
    char prefix[384];
    size_t pl = (size_t)(last - name);
    if (pl >= sizeof(prefix)) return NULL;
    memcpy(prefix, name, pl);
    prefix[pl] = '\0';
    CppType t;
    if (!resolve_type_text(prefix, &t)) return NULL;
    if (t.struct_id < 0) return NULL;
    char full[512];
    cpp_member_name(TU, t.struct_id, last + 2, full, sizeof(full), true);
    return var_lookup_exact(full);
}

static bool global_dyn_init(CppGlobal *g) {
    if (g->init && g->init->kind == CE_LAMBDA) return true;
    /* reference globals bind to the referent's address at init-core time;
     * struct globals copy-initialized from an expression are likewise
     * constructed dynamically (constant records cannot express either) */
    if (g->type.is_ref) return true;
    if (g->init && g->type.struct_id >= 0 && g->type.ptr == 0 && g->type.ndims == 0 &&
        g->init->kind != CE_INITLIST) return true;
    if (!g->init && g->type.struct_id >= 0 && g->type.ptr == 0 && g->type.ndims == 0) {
        /* NSDMIs that cannot be recorded as constant data (reference
         * members, address-of-member, ...) need construction in the
         * init core */
        CppStruct *gs = &TU->structs[g->type.struct_id];
        for (int fi = 0; fi < gs->nfields; fi++) {
            CppField *ff = &gs->fields[fi];
            if (!ff->def_init) continue;
            if (ff->def_init->kind == CE_FLOAT || ff->def_init->kind == CE_INT ||
                ff->def_init->kind == CE_CHAR) continue;
            int64_t vv9;
            if (!cpp_const_eval_expr(ff->def_init, &vv9)) return true;
        }
    }
    if (!g->init || (g->init->kind != CE_CALL && g->init->kind != CE_CAST)) return false;
    int64_t v;
    return !cpp_const_eval_expr(g->init, &v);
}

static CppVar *lookup_template_static_expr(CppExpr *e) {
    if (!e || e->extra != 1 || e->ntpl <= 0) return NULL;
    const char *last = NULL;
    for (const char *p = e->name; *p; p++)
        if (p[0] == ':' && p[1] == ':') last = p;
    if (!last) return NULL;
    char prefix[384];
    size_t pl = (size_t)(last - e->name);
    if (pl >= sizeof(prefix)) return NULL;
    memcpy(prefix, e->name, pl);
    prefix[pl] = '\0';
    int tidx = cpp_find_class_template(prefix);
    {
        const char *lseg0 = prefix;
        for (const char *q = prefix; *q; q++)
            if (q[0] == ':' && q[1] == ':') lseg0 = q + 2;
        if (!strcmp(lseg0, "is_same") || !strcmp(lseg0, "is_base_of") ||
            !strcmp(lseg0, "is_reference") ||
            !strcmp(lseg0, "is_lvalue_reference") || !strcmp(lseg0, "is_rvalue_reference") ||
            !strcmp(lseg0, "is_const") || !strcmp(lseg0, "is_volatile")) tidx = -1; /* builtin maker handles
            decltype arguments the prelude partial specialization cannot */
    }
    if (tidx >= 0) {
        /* member variable template of a class template: delegate to
         * variable instantiation (binds class + member arguments) */
        const char *mname9 = last + 2;
        int proto9 = TU->templates[tidx].proto_struct;
        for (int ti9 = 0; ti9 < TU->ntemplate; ti9++) {
            CppTemplate *vt9 = &TU->templates[ti9];
            if (vt9->is_variable && vt9->var_owner == proto9 &&
                !strcmp(vt9->name, mname9)) {
                int vgi9 = instantiate_variable_template_expr(e);
                if (vgi9 < 0) return NULL;
                CppVar *v9 = var_push(e->name, TU->globals[vgi9].type);
                v9->is_global = true;
                v9->goff = TU->globals[vgi9].off;
                return v9;
            }
        }
    }
    if (tidx < 0) {
        /* builtin computed traits (is_integral<T>::value etc.) */
        const char *lastseg = prefix;
        for (const char *q = prefix; *q; q++)
            if (q[0] == ':' && q[1] == ':') lastseg = q + 2;
        static const char *builtin_traits[] = {
            "is_integral", "is_signed", "is_unsigned", "is_floating_point",
            "is_class", "is_union", "is_scalar", "is_object", "is_fundamental",
            "is_enum", "is_trivial", "is_standard_layout",
            "is_void", "is_array",
            "is_null_pointer", "is_member_pointer", "is_abstract",
            "is_polymorphic", "is_same", "is_reference", "is_lvalue_reference",
            "is_rvalue_reference", "is_const", "is_volatile", "is_base_of",
            "is_placeholder", "is_nothrow_default_constructible", "is_final",
            "is_assignable", "is_constructible", "is_copy_assignable",
            "is_move_assignable", "is_copy_constructible", "is_move_constructible",
            "is_default_constructible", "is_trivially_copyable", "is_pod",
            "is_literal_type", "is_empty", "is_destructible",
            "is_trivially_default_constructible", "is_trivially_copy_constructible",
            "is_trivially_move_constructible", "is_trivially_destructible",
            "is_trivially_assignable", "is_trivially_copy_assignable",
            "is_trivially_move_assignable", "is_trivially_constructible",
            "is_nothrow_constructible", "is_nothrow_copy_constructible",
            "is_nothrow_move_constructible", "is_nothrow_destructible",
            "is_nothrow_assignable", "is_nothrow_copy_assignable",
            "is_nothrow_move_assignable", "has_virtual_destructor", NULL
        };
        bool is_builtin = false;
        for (int i = 0; builtin_traits[i]; i++)
            if (!strcmp(lastseg, builtin_traits[i])) is_builtin = true;
        if (!is_builtin || e->ntpl < 1) return NULL;
        /* the trait struct was created at parse time by name; find it
         * via a fresh maker call with the parsed argument types */
        extern int cpp_make_trait_struct_for(const char *tname, CppType arg);
        extern int cpp_make_trait_struct_multi_for(const char *tname, CppType a, CppType b, int nargs);
        extern int cpp_make_is_base_of_for(CppType base, CppType derived);
        bool multi9 = e->ntpl >= 2 &&
            (!strcmp(lastseg, "is_assignable") || !strcmp(lastseg, "is_constructible") ||
             !strcmp(lastseg, "is_trivially_assignable") ||
             !strcmp(lastseg, "is_trivially_constructible") ||
             !strcmp(lastseg, "is_nothrow_assignable") ||
             !strcmp(lastseg, "is_nothrow_constructible"));
        int sid2 = (!strcmp(lastseg, "is_same") && e->ntpl >= 2)
            ? cpp_make_trait_struct_same_for(e->tpl_args[0], e->tpl_args[1])
            : (!strcmp(lastseg, "is_base_of") && e->ntpl >= 2)
            ? cpp_make_is_base_of_for(e->tpl_args[0], e->tpl_args[1])
            : multi9
            ? cpp_make_trait_struct_multi_for(lastseg, e->tpl_args[0], e->tpl_args[1], e->ntpl)
            : cpp_make_trait_struct_for(lastseg, e->tpl_args[0]);
        if (sid2 < 0) return NULL;
        char full2[512];
        cpp_member_name(TU, sid2, last + 2, full2, sizeof(full2), true);
        {
            CppVar *pv = var_lookup_exact(full2);
            CppGlobal *pg = NULL;
            for (int gi = 0; gi < TU->nglobal; gi++) {
                CppGlobal *g = &TU->globals[gi];
                if (cpp_name_matches(full2, g->ns, g->name)) { pg = g; break; }
            }
            if (pg && pg->init && pg->init->kind == CE_TRAITVAL) {
                char mangled[1024];
                cpp_mangle_global(pg, mangled, sizeof(mangled));
                for (int gi = 0; gi < TU->nglobal; gi++) {
                    CppGlobal *g = &TU->globals[gi];
                    if (g->allocated && !strcmp(g->mangled, mangled)) {
                        CppVar *v = var_push(full2, g->type);
                        v->is_global = true;
                        v->goff = g->off;
                        return v;
                    }
                }
                CppGlobal proto_g = *pg;
                if (TU->nglobal == TU->global_cap) {
                    TU->global_cap = TU->global_cap ? TU->global_cap * 2 : 32;
                    TU->globals = realloc(TU->globals, (size_t)TU->global_cap * sizeof(CppGlobal));
                }
                int ngi = TU->nglobal++;
                CppGlobal *ng = &TU->globals[ngi];
                *ng = proto_g;
                ng->init = clone_expr(proto_g.init, NULL);
                snprintf(ng->mangled, sizeof(ng->mangled), "%s", mangled);
                ng->dyn_init = global_dyn_init(ng);
                ng->off = alloc_global_storage(mangled, &ng->type,
                                               ng->dyn_init ? NULL : ng->init, 0, false);
                ng->allocated = true;
                ng->size = cpp_type_size(&ng->type);
                CppVar *v = var_push(full2, ng->type);
                v->is_global = true;
                v->goff = ng->off;
                return v;
            }
            if (!pv && pg) {
                /* concrete maker global created after this function's
                 * global vars were pushed: register its var on demand,
                 * allocating its storage first if TU allocation missed it */
                if (!pg->allocated) {
                    char mangled[1024];
                    cpp_mangle_global(pg, mangled, sizeof(mangled));
                    uint32_t found_off = 0;
                    bool found = false;
                    for (int gi = 0; gi < TU->nglobal; gi++) {
                        CppGlobal *g = &TU->globals[gi];
                        if (g->allocated && !strcmp(g->mangled, mangled)) {
                            found_off = g->off;
                            found = true;
                            break;
                        }
                    }
                    if (!found)
                        found_off = alloc_global_storage(mangled, &pg->type, pg->init, 0, false);
                    pg->off = found_off;
                    pg->allocated = true;
                    snprintf(pg->mangled, sizeof(pg->mangled), "%s", mangled);
                }
                CppVar *v = var_push(full2, pg->type);
                v->is_global = true;
                v->goff = pg->off;
                return v;
            }
            return pv;
        }
    }
    CppType targs2[16];
    int64_t vals[16];
    for (int i = 0; i < e->ntpl && i < 16; i++) {
        targs2[i] = e->tpl_args ? e->tpl_args[i] : cpp_type_scalar(TY_VOID);
        /* resolve decltype arguments when variable scopes are live so
         * partial-specialization matching sees the concrete type */
        if (nvars > 0 && targs2[i].dt_expr)
            targs2[i] = resolve_decltype_type(targs2[i], NULL, e->line);
        vals[i] = e->tpl_vals ? e->tpl_vals[i] : 0;
        if (e->tpl_is_value && e->tpl_is_value[i] && e->tpl_exprs && e->tpl_exprs[i]) {
            int64_t vv;
            if (cpp_const_eval_expr(e->tpl_exprs[i], &vv)) vals[i] = vv;
        }
    }
    int sid = cpp_instantiate_class_template(tidx, targs2, vals, e->ntpl);
    if (sid < 0) return NULL;
    char full[512];
    cpp_member_name(TU, sid, last + 2, full, sizeof(full), true);
    return var_lookup_exact(full);
}

/* For a qualified name Ns::x, find a namespace-scope using-declaration
 * recorded in Ns whose final segment is x (using A::x; inside Ns). */
static const CppUsing *find_ns_using_alias(const char *qname) {
    const char *last = qname;
    for (const char *q = qname; *q; q++)
        if (q[0] == ':' && q[1] == ':') last = q + 2;
    if (last == qname) return NULL;
    char prefix[192];
    size_t plen = (size_t)(last - qname) - 2;
    if (plen >= sizeof(prefix)) plen = sizeof(prefix) - 1;
    memcpy(prefix, qname, plen);
    prefix[plen] = '\0';
    int pns = cpp_ns_resolve(TU, prefix, cur_fn_ns);
    if (pns <= 0) return NULL;
    for (int u = 0; u < TU->nusing; u++) {
        if (TU->usings[u].in_ns != pns || TU->usings[u].is_namespace) continue;
        const char *ul = TU->usings[u].qname;
        for (const char *q = ul; *q; q++)
            if (q[0] == ':' && q[1] == ':') ul = q + 2;
        if (!strcmp(ul, last)) return &TU->usings[u];
    }
    return NULL;
}

static CppVar *var_lookup_scoped(const char *name) {
    if (name[0] == ':' && name[1] == ':') return var_lookup_exact(name + 2);
    if (strstr(name, "::")) {
        CppVar *v = var_lookup_exact(name);
        if (v) return v;
        v = var_lookup_template_static(name);
        if (v) return v;
        {
            static int depth9 = 0;
            const CppUsing *au9 = find_ns_using_alias(name);
            if (au9 && depth9 < 8) {
                char tgt[256];
                snprintf(tgt, sizeof(tgt), "%s", au9->qname);
                depth9++;
                v = var_lookup_scoped(tgt);
                depth9--;
                if (v) return v;
            }
        }
        return NULL;
    }
    CppVar *v = var_lookup_exact(name);
    if (v) return v;
    char fullname[384];
    for (int ns = cur_fn_ns; ns > 0; ns = TU->namespaces[ns].parent) {
        char path[256];
        cpp_ns_path(TU, ns, path, sizeof(path), false);
        snprintf(fullname, sizeof(fullname), "%s::%s", path, name);
        v = var_lookup_exact(fullname);
        if (v) return v;
    }
    for (int u = 0; u < nactive_usings; u++) {
        if (active_usings[u].is_namespace && active_usings[u].target_ns > 0) {
            char path[256];
            cpp_ns_path(TU, active_usings[u].target_ns, path, sizeof(path), false);
            snprintf(fullname, sizeof(fullname), "%s::%s", path, name);
            v = var_lookup_exact(fullname);
            if (v) return v;
        } else if (!active_usings[u].is_namespace) {
            const char *last = active_usings[u].qname;
            for (const char *q = last; *q; q++)
                if (q[0] == ':' && q[1] == ':') last = q + 2;
            if (!strcmp(last, name)) {
                v = var_lookup_exact(active_usings[u].qname);
                if (v) return v;
            }
        }
    }
    if (cur_this_struct >= 0 && !strstr(name, "::")) {
        cpp_member_name(TU, cur_this_struct, name, fullname, sizeof(fullname), true);
        v = var_lookup_exact(fullname);
        if (v) return v;
    }
    return var_lookup(name); /* legacy any-namespace fallback */
}

static bool const_eval_local(CppExpr *e, int64_t *out);
static bool expr_noexcept(CppExpr *e);
static int64_t const_lookup_scoped(const char *name, bool *found) {
    *found = false;
    {
        const char *nm = name[0] == ':' && name[1] == ':' ? name + 2 : name;
        const char *last = nm;
        for (const char *q = nm; *q; q++)
            if (q[0] == ':' && q[1] == ':') last = q + 2;
        for (int i = 0; i < TU->npending_const; i++) {
            CppPendingConst *pc = &TU->pending_consts[i];
            const char *plast = pc->name;
            for (const char *q = pc->name; *q; q++)
                if (q[0] == ':' && q[1] == ':') plast = q + 2;
            if (!strcmp(pc->name, nm) || !strcmp(plast, last)) {
                int64_t v;
                if (const_eval_local(pc->expr, &v)) {
                    *found = true;
                    return v;
                }
            }
        }
    }
    if (name[0] == ':' && name[1] == ':') name += 2;
    if (strstr(name, "::")) {
        static int cdepth9 = 0;
        const CppUsing *au9 = find_ns_using_alias(name);
        if (au9 && cdepth9 < 8) {
            char tgt[256];
            snprintf(tgt, sizeof(tgt), "%s", au9->qname);
            cdepth9++;
            int64_t rv9 = const_lookup_scoped(tgt, found);
            cdepth9--;
            if (*found) return rv9;
        }
    }
    if (!strstr(name, "::")) {
        for (int ns = cur_fn_ns; ns >= 0; ns = ns > 0 ? TU->namespaces[ns].parent : -1) {
            for (int i = 0; i < TU->nconst; i++)
                if (TU->consts[i].ns_id == ns && !strcmp(TU->consts[i].name, name)) {
                    *found = true;
                    return TU->consts[i].value;
                }
        }
        for (int u = 0; u < nactive_usings; u++) {
            if (active_usings[u].is_namespace && active_usings[u].target_ns >= 0) {
                for (int i = 0; i < TU->nconst; i++)
                    if (TU->consts[i].ns_id == active_usings[u].target_ns &&
                        !strcmp(TU->consts[i].name, name)) {
                        *found = true;
                        return TU->consts[i].value;
                    }
            } else if (!active_usings[u].is_namespace) {
                for (int i = 0; i < TU->nconst; i++)
                    if (!strcmp(TU->consts[i].name, active_usings[u].qname)) {
                        *found = true;
                        return TU->consts[i].value;
                    }
            }
        }
    }
    return cpp_const_lookup(TU, name, found);
}

static bool is_base_of_types(CppType base, CppType derived) {
    if (base.struct_id < 0 || derived.struct_id < 0) return false;
    if (base.ptr || derived.ptr || base.ndims || derived.ndims) return false;
    if (base.struct_id == derived.struct_id) return true;
    {
        CppStruct *ds = &TU->structs[derived.struct_id];
        CppStruct *bs = &TU->structs[base.struct_id];
        if (ds->aux_n >= 0 && strstr(ds->name, "__cf_tuple_size_") &&
            strstr(bs->name, "integral_constant") && bs->ntpl_args >= 2 &&
            bs->tpl_vals[1] == ds->aux_n)
            return true;
    }
    int seen[64];
    int stack[64];
    int nseen = 0, nstack = 0;
    stack[nstack++] = derived.struct_id;
    while (nstack > 0) {
        int sid = stack[--nstack];
        bool dup = false;
        for (int i = 0; i < nseen; i++) if (seen[i] == sid) dup = true;
        if (dup) continue;
        if (nseen < 64) seen[nseen++] = sid;
        CppStruct *s = &TU->structs[sid];
        for (int i = 0; i < s->nbases; i++) {
            int b = s->bases[i].struct_id;
            if (b == base.struct_id) return true;
            if (nstack < 64) stack[nstack++] = b;
        }
    }
    return false;
}

/* Constexpr-object member values, recorded at declaration time so
 * const evaluation can resolve sizes like `int arr[_x.i]` and
 * conversion-operator results on constexpr locals. Keyed by stack
 * offset (locals of the current function) or global offset. */
typedef struct {
    bool used;
    bool is_global;
    uint32_t off;
    int nvals;
    uint32_t field_off[16];
    int64_t vals[16];
} ConstObjRec;
static ConstObjRec const_objs[512];
static int n_const_objs;
static void const_obj_reset(void) {
    memset(const_objs, 0, sizeof(const_objs));
    n_const_objs = 0;
}
static void const_obj_record(bool is_global, uint32_t off, uint32_t field_off, int64_t v) {
    ConstObjRec *r = NULL;
    for (int i = 0; i < n_const_objs; i++)
        if (const_objs[i].used && const_objs[i].is_global == is_global &&
            const_objs[i].off == off) { r = &const_objs[i]; break; }
    if (!r) {
        if (n_const_objs >= 512) return;
        r = &const_objs[n_const_objs++];
        memset(r, 0, sizeof(*r));
        r->used = true;
        r->is_global = is_global;
        r->off = off;
    }
    for (int i = 0; i < r->nvals; i++)
        if (r->field_off[i] == field_off) { r->vals[i] = v; return; }
    if (r->nvals < 16) {
        r->field_off[r->nvals] = field_off;
        r->vals[r->nvals] = v;
        r->nvals++;
    }
}
static bool const_obj_lookup(bool is_global, uint32_t off, uint32_t field_off, int64_t *out) {
    for (int i = 0; i < n_const_objs; i++) {
        ConstObjRec *r = &const_objs[i];
        if (!r->used || r->is_global != is_global || r->off != off) continue;
        for (int j = 0; j < r->nvals; j++)
            if (r->field_off[j] == field_off) { *out = r->vals[j]; return true; }
    }
    return false;
}

static bool const_eval_local(CppExpr *e, int64_t *out) {
    /* TU consts first (handled by caller fallback), then local const vars */
    if (!e) return false;
    if (e->kind == CE_IDENT || e->kind == CE_SCOPE_IDENT) {
        bool found;
        *out = const_lookup_scoped(e->name, &found);
        if (found) return true;
        CppVar *v = (e->extra == 1 && e->ntpl > 0) ? lookup_template_static_expr(e) : NULL;
        if (!v) v = var_lookup_scoped(e->name);
        if (v && v->const_known) {
            *out = v->const_value;
            return true;
        }
        if (v && v->is_global) {
            /* template-static/trait var: evaluate its backing global's
             * initializer (e.g. deferred CE_TRAITVAL) instead of falling
             * through to a same-named prototype global below */
            for (int i = 0; i < TU->nglobal; i++) {
                CppGlobal *g = &TU->globals[i];
                if (g->allocated && g->off == v->goff && g->init &&
                    cpp_const_eval_expr(g->init, out))
                    return true;
            }
            return false;
        }
        /* global const with a constant initializer */
        for (int i = 0; i < TU->nglobal; i++) {
            CppGlobal *g = &TU->globals[i];
            if (!strcmp(g->name, e->name) || cpp_name_matches(e->name, g->ns, g->name)) {
                extern bool cpp_const_eval_expr(CppExpr *, int64_t *);
                return cpp_const_eval_expr(g->init, out);
            }
        }
        return false;
    }
    if (e->kind == CE_INT || e->kind == CE_CHAR) {
        *out = e->ival;
        return true;
    }
    if (e->kind == CE_NOEXCEPT) {
        *out = expr_noexcept(e->a) ? 1 : 0;
        return true;
    }
    if (e->kind == CE_ALIGNOF || e->kind == CE_SIZEOF) {
        CppType t;
        if (!e->a) {
            t = resolve_decltype_type(e->type, NULL, e->line);
        } else if (e->a->kind == CE_IDENT || e->a->kind == CE_SCOPE_IDENT) {
            if (!var_lookup_scoped(e->a->name)) return false;
            int sn9 = noemit;
            noemit++;
            CppValue lv = lower_lvalue(e->a);
            noemit = sn9;
            t = lv.type;
        } else {
            return false;
        }
        if (t.ndims > 0) {
            for (int i = 0; i < t.ndims; i++)
                if (t.dims[i] < 0) t.dims[i] = 1;
        }
        *out = e->kind == CE_ALIGNOF ? (int64_t)cpp_type_align(&t)
                                     : (int64_t)cpp_type_size(&t);
        return true;
    }
    if (e->kind == CE_TRAITVAL) {
        CppType at = resolve_decltype_type(e->type, NULL, e->line);
        if (!strcmp(e->name, "is_base_of")) {
            if (!e->a || e->a->kind != CE_TYPEID) return false;
            CppType bt2 = resolve_decltype_type(e->a->type, NULL, e->line);
            *out = is_base_of_types(at, bt2) ? 1 : 0;
            return true;
        }
        if (!strcmp(e->name, "is_placeholder")) {
            int64_t pv2 = 0;
            if (at.struct_id >= 0 && !at.ptr && !at.ndims) {
                CppStruct *ps2 = &TU->structs[at.struct_id];
                if (strstr(ps2->name, "integral_constant") && ps2->ntpl_args >= 2 &&
                    (ps2->tpl_args[0].base == TY_I32 || ps2->tpl_args[0].base == TY_I64) &&
                    ps2->tpl_vals[1] >= 1 && ps2->tpl_vals[1] <= 10)
                    pv2 = ps2->tpl_vals[1];
            }
            *out = pv2;
            return true;
        }
        if (!strcmp(e->name, "is_same")) {
            if (!e->a || e->a->kind != CE_TYPEID) return false;
            CppType bt = resolve_decltype_type(e->a->type, NULL, e->line);
            *out = type_same_key(&at, &bt) ? 1 : 0;
            return true;
        }
        *out = cpp_trait_compute(e->name, &at) ? 1 : 0;
        return true;
    }
    if (e->kind == CE_UN) {
        int64_t a;
        if (!const_eval_local(e->a, &a)) return false;
        switch (e->op) {
        case TOP_MINUS: *out = -a; return true;
        case TOP_PLUS: *out = a; return true;
        case TOP_BANG: *out = !a; return true;
        case TOP_TILDE: *out = ~a; return true;
        default: return false;
        }
    }
    if (e->kind == CE_CAST) return const_eval_local(e->a, out);
    if (e->kind == CE_BIN && e->op != TOP_COMMA) {
        int64_t a, b;
        if (!const_eval_local(e->a, &a) || !const_eval_local(e->b, &b)) return false;
        switch (e->op) {
        case TOP_PLUS: *out = a + b; break;
        case TOP_MINUS: *out = a - b; break;
        case TOP_STAR: *out = a * b; break;
        case TOP_SLASH: *out = b ? a / b : 0; break;
        case TOP_PERCENT: *out = b ? a % b : 0; break;
        case TOP_LSHIFT: *out = a << b; break;
        case TOP_RSHIFT: *out = a >> b; break;
        case TOP_AMP: *out = a & b; break;
        case TOP_PIPE: *out = a | b; break;
        case TOP_CARET: *out = a ^ b; break;
        case TOP_EQ: *out = a == b; break;
        case TOP_NE: *out = a != b; break;
        case TOP_LT: *out = a < b; break;
        case TOP_GT: *out = a > b; break;
        case TOP_LE: *out = a <= b; break;
        case TOP_GE: *out = a >= b; break;
        case TOP_LAND: *out = a && b; break;
        case TOP_LOR: *out = a || b; break;
        default: return false;
        }
        return true;
    }
    if (e->kind == CE_TERN) {
        int64_t c;
        if (!const_eval_local(e->a, &c)) return false;
        return const_eval_local(c ? e->b : e->c, out);
    }
    if (e->kind == CE_MEMBER && e->a &&
        (e->a->kind == CE_IDENT || e->a->kind == CE_SCOPE_IDENT)) {
        /* member of a constexpr object (tracked at its declaration) */
        const char *mn = e->name;
        if (!strncmp(mn, "->", 2)) mn += 2;
        else if (mn[0] == '.') mn += 1;
        CppVar *v = var_lookup_scoped(e->a->name);
        if (v && v->type.struct_id >= 0 && v->type.ptr == 0) {
            int fowner = -1;
            uint32_t foff = 0;
            CppField *f = lookup_field(v->type.struct_id, mn, &fowner, &foff, 0);
            if (f) {
                if (const_obj_lookup(v->is_global, v->is_global ? v->goff : v->off, foff, out))
                    return true;
                if (v->is_global) {
                    /* fall back to the global's brace initializer */
                    for (int i = 0; i < TU->nglobal; i++) {
                        CppGlobal *g = &TU->globals[i];
                        if (g->allocated && g->off == v->goff && g->init &&
                            g->init->kind == CE_INITLIST) {
                            CppStruct *s = &TU->structs[v->type.struct_id];
                            int fidx = (int)(f - s->fields);
                            if (fidx >= 0 && fidx < g->init->nargs)
                                return const_eval_local(g->init->args[fidx], out);
                        }
                    }
                }
            }
        }
        return false;
    }
    return false;
}

bool cpp_const_eval_expr(CppExpr *e, int64_t *out) {
    return const_eval_local(e, out);
}

/* const evaluation with constructor-parameter bindings (for tracking
 * constexpr object fields set from ctor-init lists) */
static bool const_eval_bound(CppExpr *e, const char **names, int64_t *vals, int nb,
                             int64_t *out, int depth) {
    if (!e || depth > 16) return false;
    if (e->kind == CE_IDENT || e->kind == CE_SCOPE_IDENT) {
        for (int i = 0; i < nb; i++)
            if (names[i] && !strcmp(names[i], e->name)) { *out = vals[i]; return true; }
        return const_eval_local(e, out);
    }
    if (e->kind == CE_UN && (e->op == TOP_MINUS || e->op == TOP_PLUS ||
                             e->op == TOP_BANG || e->op == TOP_TILDE)) {
        int64_t a;
        if (!const_eval_bound(e->a, names, vals, nb, &a, depth + 1)) return false;
        switch (e->op) {
        case TOP_MINUS: *out = -a; break;
        case TOP_PLUS: *out = a; break;
        case TOP_BANG: *out = !a; break;
        default: *out = ~a; break;
        }
        return true;
    }
    if (e->kind == CE_CAST) return const_eval_bound(e->a, names, vals, nb, out, depth + 1);
    if (e->kind == CE_TERN) {
        int64_t c;
        if (!const_eval_bound(e->a, names, vals, nb, &c, depth + 1)) return false;
        return const_eval_bound(c ? e->b : e->c, names, vals, nb, out, depth + 1);
    }
    if (e->kind == CE_BIN && e->op != TOP_COMMA) {
        int64_t a, b;
        if (!const_eval_bound(e->a, names, vals, nb, &a, depth + 1) ||
            !const_eval_bound(e->b, names, vals, nb, &b, depth + 1)) return false;
        switch (e->op) {
        case TOP_PLUS: *out = a + b; break;
        case TOP_MINUS: *out = a - b; break;
        case TOP_STAR: *out = a * b; break;
        case TOP_SLASH: *out = b ? a / b : 0; break;
        case TOP_PERCENT: *out = b ? a % b : 0; break;
        case TOP_LSHIFT: *out = a << b; break;
        case TOP_RSHIFT: *out = a >> b; break;
        case TOP_AMP: *out = a & b; break;
        case TOP_PIPE: *out = a | b; break;
        case TOP_CARET: *out = a ^ b; break;
        case TOP_EQ: *out = a == b; break;
        case TOP_NE: *out = a != b; break;
        case TOP_LT: *out = a < b; break;
        case TOP_GT: *out = a > b; break;
        case TOP_LE: *out = a <= b; break;
        case TOP_GE: *out = a >= b; break;
        case TOP_LAND: *out = a && b; break;
        case TOP_LOR: *out = a || b; break;
        default: return false;
        }
        return true;
    }
    return const_eval_local(e, out);
}

/* Record constant field values of a just-declared struct object. */
static void record_const_obj_decl(bool is_global, uint32_t off, int sid, CppDeclarator *cd) {
    if (noemit > 0 || sid < 0) return;
    CppStruct *s = &TU->structs[sid];
    int64_t v;
    if (cd->init && cd->init->kind == CE_INITLIST) {
        for (int i = 0; i < cd->init->nargs && i < s->nfields; i++)
            if (const_eval_local(cd->init->args[i], &v))
                const_obj_record(is_global, off, s->fields[i].offset, v);
        return;
    }
    if (cd->nctor_args > 0) {
        /* bind ctor parameters to constant argument values */
        const char *names[CPP_MAX_PARAMS];
        int64_t vals[CPP_MAX_PARAMS];
        int nb = 0;
        CppFunction *ctor = NULL;
        for (int i = 0; i < s->nmethods; i++) {
            CppFunction *mf = &TU->fns[s->method_ids[i]];
            if (mf->is_ctor && !mf->is_tpl_prototype &&
                mf->nparams - 1 == cd->nctor_args) { ctor = mf; break; }
        }
        if (ctor) {
            for (int i = 0; i < cd->nctor_args && i < CPP_MAX_PARAMS; i++) {
                int64_t av;
                const char *pn = (1 + i < ctor->nparams) ? ctor->params[1 + i].name : "";
                if (pn[0] && const_eval_local(cd->ctor_args[i], &av)) {
                    names[nb] = pn;
                    vals[nb++] = av;
                }
            }
            bool inited[CPP_MAX_FIELDS];
            memset(inited, 0, sizeof(inited));
            for (int ci = 0; ci < ctor->nctor_inits; ci++) {
                int fowner = -1;
                uint32_t foff = 0;
                CppField *f = lookup_field(sid, ctor->ctor_inits[ci].field, &fowner, &foff, 0);
                if (!f) continue;
                CppExpr *iexpr9 = ctor->ctor_inits[ci].expr;
                if (!iexpr9 && ctor->ctor_inits[ci].nargs >= 1)
                    iexpr9 = ctor->ctor_inits[ci].args[0];
                if (const_eval_bound(iexpr9, names, vals, nb, &v, 0)) {
                    const_obj_record(is_global, off, foff, v);
                    if (f >= s->fields && f < s->fields + s->nfields)
                        inited[f - s->fields] = true;
                }
            }
            for (int fi = 0; fi < s->nfields; fi++) {
                if (inited[fi] || !s->fields[fi].def_init) continue;
                if (const_eval_bound(s->fields[fi].def_init, names, vals, nb, &v, 0))
                    const_obj_record(is_global, off, s->fields[fi].offset, v);
            }
        } else {
            /* aggregate direct-initialization: arguments map to fields */
            for (int i = 0; i < cd->nctor_args && i < s->nfields; i++)
                if (const_eval_local(cd->ctor_args[i], &v))
                    const_obj_record(is_global, off, s->fields[i].offset, v);
        }
        return;
    }
    if (!cd->init) {
        /* default construction: NSDMIs only */
        for (int fi = 0; fi < s->nfields; fi++)
            if (s->fields[fi].def_init && const_eval_local(s->fields[fi].def_init, &v))
                const_obj_record(is_global, off, s->fields[fi].offset, v);
    }
}

static void resolve_type_dims(CppType *t, CppExpr **size_exprs, int nsize, int line) {
    for (int i = 0; i < t->ndims && i < nsize; i++) {
        if (t->dims[i] >= 0) continue;
        int64_t v;
        if (size_exprs && size_exprs[i] && const_eval_local(size_exprs[i], &v))
            t->dims[i] = (int32_t)v;
        else if (size_exprs && size_exprs[i] &&
                 (size_exprs[i]->kind == CE_IDENT || size_exprs[i]->kind == CE_SCOPE_IDENT)) {
            CppVar *dv = var_lookup_scoped(size_exprs[i]->name);
            bool done9 = false;
            if (dv && dv->type.struct_id >= 0) {
                CppType i64z = cpp_type_scalar(TY_I64);
                CppFunction *cfn = find_conversion_fn(dv->type.struct_id, &i64z, 0);
                if (cfn && cfn->body) {
                    CppExpr *rex = lambda_first_return_expr(cfn->body);
                    if (rex && const_eval_local(rex, &v)) done9 = true;
                    if (!done9 && rex &&
                        (rex->kind == CE_IDENT || rex->kind == CE_SCOPE_IDENT)) {
                        /* return expr names a member of the constexpr object */
                        int fowner9 = -1;
                        uint32_t foff9 = 0;
                        if (lookup_field(dv->type.struct_id, rex->name, &fowner9, &foff9, 0) &&
                            const_obj_lookup(dv->is_global, dv->is_global ? dv->goff : dv->off,
                                             foff9, &v))
                            done9 = true;
                    }
                }
            }
            if (done9) t->dims[i] = (int32_t)v;
            else cpp_die(line, "array size is not a compile-time constant (variable-length arrays are not supported yet)");
        }
        else if (t->dims[i] < 0)
            cpp_die(line, "array size is not a compile-time constant (variable-length arrays are not supported yet)");
    }
}

/* extern symbols */
static int extern_find(const char *name) {
    for (int i = 0; i < (int)g_cf.extern_count; i++)
        if (!strcmp(g_cf.externs[i].name, name)) return i;
    return -1;
}

typedef struct {
    const char *name;
    uint16_t ret;
    uint8_t ret_ptr;
    int fixed;
    bool variadic;
} KnownExtern;

static const KnownExtern known_externs[] = {
    {"printf", TY_I32, 0, 1, true}, {"fprintf", TY_I32, 0, 2, true},
    {"sprintf", TY_I32, 0, 2, true}, {"snprintf", TY_I32, 0, 3, true},
    {"scanf", TY_I32, 0, 1, true}, {"sscanf", TY_I32, 0, 2, true},
    {"fscanf", TY_I32, 0, 2, true}, {"puts", TY_I32, 0, 1, false},
    {"putchar", TY_I32, 0, 1, false}, {"getchar", TY_I32, 0, 0, false},
    {"malloc", TY_VOID, 1, 1, false}, {"calloc", TY_VOID, 1, 2, false},
    {"realloc", TY_VOID, 1, 2, false}, {"free", TY_VOID, 0, 1, false},
    {"exit", TY_VOID, 0, 1, false}, {"abort", TY_VOID, 0, 0, false},
    {"__builtin_popcountll", TY_I64, 0, 1, false},
    {"abs", TY_I32, 0, 1, false}, {"labs", TY_I64, 0, 1, false},
    {"atof", TY_F64, 0, 1, false}, {"atoi", TY_I32, 0, 1, false},
    {"atol", TY_I64, 0, 1, false}, {"atoll", TY_I64, 0, 1, false},
    {"strtol", TY_I64, 0, 3, false}, {"strtoul", TY_U64, 0, 3, false},
    {"strtoll", TY_I64, 0, 3, false}, {"strtoull", TY_U64, 0, 3, false},
    {"strtod", TY_F64, 0, 2, false},
    {"strlen", TY_U64, 0, 1, false}, {"strcpy", TY_I8, 1, 2, false},
    {"strncpy", TY_I8, 1, 3, false}, {"strcat", TY_I8, 1, 2, false},
    {"strcmp", TY_I32, 0, 2, false}, {"strncmp", TY_I32, 0, 3, false},
    {"strstr", TY_I8, 1, 2, false}, {"strchr", TY_I8, 1, 2, false},
    {"memcpy", TY_VOID, 1, 3, false}, {"memmove", TY_VOID, 1, 3, false},
    {"memset", TY_VOID, 1, 3, false}, {"memcmp", TY_I32, 0, 3, false},
    {"fopen", TY_VOID, 1, 2, false}, {"fclose", TY_I32, 0, 1, false},
    {"fread", TY_U64, 0, 4, false}, {"fwrite", TY_U64, 0, 4, false},
    {"fgets", TY_I8, 1, 3, false}, {"fputs", TY_I32, 0, 2, false},
    {"fgetc", TY_I32, 0, 1, false}, {"getc", TY_I32, 0, 1, false},
    {"putc", TY_I32, 0, 2, false}, {"fputc", TY_I32, 0, 2, false},
    {"feof", TY_I32, 0, 1, false}, {"ferror", TY_I32, 0, 1, false},
    {"fflush", TY_I32, 0, 1, false}, {"perror", TY_VOID, 0, 1, false},
    {"remove", TY_I32, 0, 1, false}, {"rename", TY_I32, 0, 2, false},
    {"sqrt", TY_F64, 0, 1, false}, {"pow", TY_F64, 0, 2, false},
    {"fabs", TY_F64, 0, 1, false}, {"floor", TY_F64, 0, 1, false},
    {"ceil", TY_F64, 0, 1, false}, {"fmod", TY_F64, 0, 2, false},
    {"sin", TY_F64, 0, 1, false}, {"cos", TY_F64, 0, 1, false},
    {"tan", TY_F64, 0, 1, false}, {"exp", TY_F64, 0, 1, false},
    {"log", TY_F64, 0, 1, false}, {"log10", TY_F64, 0, 1, false},
    {"lgamma", TY_F64, 0, 1, false}, {"round", TY_F64, 0, 1, false},
    {"time", TY_I64, 0, 1, false}, {"clock", TY_I64, 0, 0, false},
    {"rand", TY_I32, 0, 0, false}, {"srand", TY_VOID, 0, 1, false},
    {"qsort", TY_VOID, 0, 4, false}, {"bsearch", TY_VOID, 1, 5, false},
    {"getenv", TY_I8, 1, 1, false}, {"system", TY_I32, 0, 1, false},
    {"setjmp", TY_I32, 0, 1, false}, {"longjmp", TY_I32, 0, 2, false},
    {"isalpha", TY_I32, 0, 1, false}, {"isdigit", TY_I32, 0, 1, false},
    {"isspace", TY_I32, 0, 1, false}, {"isupper", TY_I32, 0, 1, false},
    {"islower", TY_I32, 0, 1, false}, {"toupper", TY_I32, 0, 1, false},
    {"tolower", TY_I32, 0, 1, false},
    {NULL, 0, 0, 0, false}
};

static const KnownExtern *known_find(const char *name) {
    for (int i = 0; known_externs[i].name; i++)
        if (!strcmp(known_externs[i].name, name)) return &known_externs[i];
    return NULL;
}

/* emit OP_ARGs + call. args[i] carry their CppType for gp/fp classification. */
static uint16_t emit_call(uint8_t op, int async_id, const CppType *ret_type,
                          uint16_t *arg_wires, const CppType *arg_types,
                          int nargs, int fixed, bool variadic, int line) {
    (void)line;
    uint8_t gp = 0, fp = 0;
    for (int i = 0; i < nargs; i++) {
        uint8_t flags = 0;
        uint8_t reg;
        if (type_is_float(&arg_types[i])) {
            flags = FLAG_FLOAT | (arg_types[i].base == TY_F32 ? FLAG_F32 : 0);
            reg = fp++;
        } else {
            reg = gp++;
        }
        uint16_t a = node(OP_ARG, flags, reg, arg_wires[i], WIRE_NONE,
                          (int32_t)cpp_type_size(&arg_types[i]));
        g_cf.nodes[a].next = (uint16_t)(variadic && i >= fixed ? i - fixed : UINT16_MAX);
    }
    uint8_t rflags = type_is_float(ret_type) ? FLAG_FLOAT : 0;
    if (ret_type->base == TY_F32 && type_is_float(ret_type)) rflags |= FLAG_F32;
    uint16_t call = node(op, rflags, (uint8_t)nargs, WIRE_NONE, WIRE_NONE, async_id);
    g_cf.nodes[call].next = (uint16_t)(variadic ? nargs - fixed : 0);
    if (core) core->has_calls = true;
    return call;
}

static uint16_t emit_extern_call(const char *name, uint16_t *arg_wires,
                                 const CppType *arg_types, int nargs, int line) {
    const KnownExtern *spec = known_find(name);
    int fixed = spec ? spec->fixed : 0;
    bool variadic = spec ? spec->variadic : false;
    CppType ret = cpp_type_scalar(spec ? spec->ret : TY_I64);
    ret.ptr = spec ? spec->ret_ptr : 0;
    int id = extern_find(name);
    if (id < 0) {
        if (g_cf.extern_count >= MAX_EXTERNS) cpp_die(line, "cpp: too many extern symbols");
        id = (int)g_cf.extern_count++;
        ExternFn *ex = &g_cf.externs[id];
        memset(ex, 0, sizeof(*ex));
        snprintf(ex->name, sizeof(ex->name), "%s", name);
        CType rc;
        memset(&rc, 0, sizeof(rc));
        rc.base = ret.base;
        rc.ptr_depth = ret.ptr;
        ex->ret_type = rc;
        int nfixed = spec ? spec->fixed : nargs;
        ex->num_params = (uint8_t)(nfixed > CPP_MAX_PARAMS ? CPP_MAX_PARAMS : nfixed);
        ex->is_variadic = variadic;
        ex->param_offset = cf_reserve_param_types(ex->num_params > 0 ? ex->num_params : 1);
        for (int i = 0; i < ex->num_params && i < nargs; i++) {
            CType c = abi_type(&arg_types[i]);
            g_cf.param_types[ex->param_offset + i] = c;
        }
    } else {
        ExternFn *ex = &g_cf.externs[id];
        if (!ex->is_variadic && nargs > ex->num_params) {
            ex->is_variadic = true;
            fixed = ex->num_params;
            variadic = true;
        }
        if (g_cf.externs[id].is_variadic) variadic = true;
        ret = cpp_type_scalar(ex->ret_type.base);
        ret.ptr = ex->ret_type.ptr_depth;
    }
    if (nargs < fixed) cpp_die(line, "too few arguments to '%s'", name);
    if (!variadic && nargs != (int)g_cf.externs[id].num_params && spec == NULL && nargs > 0) {
        /* unknown callee with a different arity: widen to variadic */
        g_cf.externs[id].is_variadic = true;
        variadic = true;
        fixed = g_cf.externs[id].num_params;
    }
    return emit_call(OP_EXTERN_CALL, id, &ret, arg_wires, arg_types, nargs, fixed, variadic, line);
}

/* User-defined replaceable allocation functions (global operator
 * new/delete[/[]]): find a defined core with the given plain name and
 * parameter count, or NULL. */
/* two-parameter replaceable allocation functions: the sized form's
 * second parameter is std::size_t, the aligned form's is
 * std::align_val_t (a small unsigned enum) */
static CppFunction *find_alloc_fn2(const char *name, bool want_aligned) {
    for (int i = 0; i < TU->nfn; i++) {
        CppFunction *f = &TU->fns[i];
        if (f->is_method || f->is_ctor || f->is_tpl_prototype) continue;
        if (!f->defined || f->core < 0 || f->nparams != 2) continue;
        const char *lc = f->name;
        for (const char *p = f->name; *p; p++)
            if (p[0] == ':' && p[1] == ':') lc = p + 2;
        if (strcmp(lc, name)) continue;
        bool sized = f->params[1].type.ptr == 0 && f->params[1].type.base == TY_U64;
        if (sized != want_aligned) return f;
    }
    return NULL;
}

static CppFunction *find_alloc_fn(const char *name, int nparams) {
    for (int i = 0; i < TU->nfn; i++) {
        CppFunction *f = &TU->fns[i];
        if (f->is_method || f->is_ctor || f->is_tpl_prototype) continue;
        if (!f->defined || f->core < 0 || f->nparams != nparams) continue;
        {
            const char *lc = f->name;
            for (const char *p = f->name; *p; p++)
                if (p[0] == ':' && p[1] == ':') lc = p + 2;
            if (!strcmp(lc, name)) return f;
        }
    }
    return NULL;
}
static uint16_t call_alloc_fn(CppFunction *f, uint16_t *wires, int nw, int line) {
    CppType types[4];
    for (int i = 0; i < nw; i++) types[i] = f->params[i].type;
    CppType rt = f->ret;
    if (rt.is_ref) { rt.is_ref = 0; rt.ptr++; }
    return emit_call(OP_CORE_CALL, f->core, &rt, wires, types, nw, nw, false, line);
}

/* ---- helpers shared by expr/stmt lowering ---- */
static uint16_t scale_index(uint16_t w, uint32_t elem_size) {
    if (elem_size <= 1 || noemit > 0) return w;
    if ((elem_size & (elem_size - 1)) == 0) {
        int shift = 0;
        while ((1u << shift) < elem_size) shift++;
        return node(OP_SHL_IMM, FLAG_PURE, (uint8_t)shift, w, WIRE_NONE, 0);
    }
    return node(OP_MUL, FLAG_PURE, 0, w, const_int((int64_t)elem_size), 0);
}

static const char *last_component(const char *name) {
    const char *last = name;
    for (const char *p = name; *p; p++)
        if (p[0] == ':' && p[1] == ':') last = p + 2;
    return last;
}

static void zero_fill(uint16_t addr, uint32_t size, int line) {
    (void)line;
    uint32_t off = 0;
    while (off < size) {
        uint32_t chunk = size - off >= 8 ? 8 : size - off;
        uint8_t kind = chunk == 8 ? MEM_I64 : chunk == 4 ? MEM_U32 : chunk == 2 ? MEM_U16 : MEM_U8;
        node3(OP_MEM_ST, 0, MEM_AUX(kind, 0), addr, WIRE_NONE, const_int(0), (int32_t)off);
        off += chunk;
    }
}

static CppValue lower_expr(CppExpr *e);

static void resolve_array_struct_dims(int sid, int line, bool required) {
    if (sid < 0) return;
    CppStruct *s = &TU->structs[sid];
    if (!s->is_array) return;
    CppField *f = &s->fields[0];
    if (f->type.dims[0] >= 0) return;
    int64_t v = 0;
    bool ok = f->type.size_expr && cpp_const_eval_expr(f->type.size_expr, &v);
    if (!ok) {
        if (required)
            cpp_die(line, "std::array bound is not a compile-time constant here");
        return;
    }
    f->type.dims[0] = (int32_t)v;
    uint32_t esz = cpp_type_size(&s->vec_elem);
    f->size = esz * (uint32_t)v;
    s->size = f->size;
    StructDef *def = &g_cf.structs[s->ir_id];
    def->size = s->size;
    if (def->num_fields > 0 && def->fields) {
        def->fields[0].type.array_len = (uint32_t)v;
        def->fields[0].type.is_array = 1;
        def->fields[0].offset = 0;
    }
}

/* initializer stores into established storage at addr */
static int aggregate_leaf_count(const CppType *t, int depth) {
    if (depth > 8) return 1;
    if (t->ndims > 0) {
        int n = 1;
        for (int d = 0; d < t->ndims; d++)
            n *= t->dims[d] > 0 ? t->dims[d] : 1;
        CppType e = elem_type(t);
        return n * aggregate_leaf_count(&e, depth + 1);
    }
    if (t->struct_id >= 0 && t->ptr == 0 && t->ndims == 0) {
        CppStruct *s = &TU->structs[t->struct_id];
        if (s->is_string || s->is_vector || s->is_list || s->is_set || s->is_map ||
            s->is_pair || s->is_tuple) return 1;
        int n = 0;
        for (int i = 0; i < s->nfields; i++) {
            if (s->fields[i].inherited) continue;
            n += aggregate_leaf_count(&s->fields[i].type, depth + 1);
        }
        return n > 0 ? n : 1;
    }
    return 1;
}

static bool struct_is_aggregate_like(int sid) {
    CppStruct *s = &TU->structs[sid];
    for (int i = 0; i < s->nmethods; i++) {
        CppFunction *mf = &TU->fns[s->method_ids[i]];
        if (mf->is_ctor && mf->defined && !mf->defaulted) return false;
    }
    return true;
}

static void store_init(uint16_t addr, const CppType *type, CppExpr *init, int line) {
    if (!init) return;
    if (type->struct_id >= 0 && type->ptr == 0 && type->ndims == 0) {
        CppStruct *as = &TU->structs[type->struct_id];
        if (as->is_array) {
            resolve_array_struct_dims(type->struct_id, line, true);
            CppType at = as->vec_elem;
            at.ndims = 1;
            at.dims[0] = as->fields[0].type.dims[0];
            at.size_expr = NULL;
            store_init(addr, &at, init, line);
            return;
        }
    }
    if (type->struct_id >= 0 && type->ptr == 0 && type->ndims == 0 && init->kind != CE_INITLIST) {
        CppStruct *as2 = &TU->structs[type->struct_id];
        if (as2->is_string) {
            CppValue fv = lower_expr(init);
            CppType chart = str_elem_type();
            if (fv.type.struct_id >= 0 && TU->structs[fv.type.struct_id].is_string)
                vec_copy_assign(addr, fv.lvalue ? fv.addr : fv.wire, &chart, line);
            else
                str_assign_cstr(addr, rvalue_of(fv), line);
            return;
        }
        if (type_is_insert_iter(type)) {
            CppExpr *one[1] = {init};
            insert_iter_construct_into(addr, type, one, 1, line);
            return;
        }
        if (type_is_refwrap(type)) {
            CppExpr *one[1] = {init};
            refwrap_construct_into(addr, type, one, 1, line);
            return;
        }
        if (type_is_function_or_packaged(type)) {
            CppExpr *one[1] = {init};
            if (type_is_packaged_task_t(type))
                packaged_construct_into(addr, type, one, 1, line);
            else
                function_construct_into(addr, type, one, 1, line);
            return;
        }
        if (type_is_smart_ptr(type)) {
            CppExpr *one[1] = {init};
            smart_construct(addr, type, one, 1, line);
            return;
        }
        if (as2->is_vector || as2->is_list || as2->is_set || as2->is_map ||
            as2->is_forward_list || as2->is_deque) {
            CppValue fv = lower_expr(init);
            if (fv.type.struct_id == type->struct_id)
                vec_copy_assign(addr, fv.lvalue ? fv.addr : fv.wire, &as2->vec_elem, line);
            return;
        }
    }
    if (init->kind == CE_INITLIST) {
        if (type->struct_id >= 0 && type->ptr == 0 && type->ndims == 0) {
            CppStruct *s = &TU->structs[type->struct_id];
                CppExpr shifted9;
                bool use_shifted9 = false;
                if (s->is_tuple && init->nargs >= 2) {
                    CppExpr *a09 = init->args[0];
                    const char *an9 = NULL;
                    if (a09->kind == CE_IDENT || a09->kind == CE_SCOPE_IDENT) {
                        an9 = a09->name;
                        for (const char *q9 = an9; *q9; q9++)
                            if (q9[0] == ':' && q9[1] == ':') an9 = q9 + 2;
                    }
                    if (an9 && !strcmp(an9, "allocator_arg")) {
                        shifted9 = *init;
                        shifted9.args = init->args + 2;
                        shifted9.nargs -= 2;
                        init = &shifted9;
                        use_shifted9 = true;
                    }
                }
                (void)use_shifted9;
            if (s->is_tuple && init->nargs == 1) {
                int sn9 = noemit;
                noemit++;
                CppValue pv9 = lower_expr(init->args[0]);
                noemit = sn9;
                if (type_is_pair_or_tuple(&pv9.type)) {
                    CppValue sv9 = lower_expr(init->args[0]);
                    tuple_elementwise_init(addr, type,
                                           sv9.lvalue ? sv9.addr : sv9.wire, &sv9.type, line);
                    return;
                }
            }
            if (init->nargs == 0) {
                /* value-initialization: default ctor if one exists */
                CppFunction *dctor9 = find_default_ctor(type->struct_id);
                if (dctor9) {
                    (void)call_method_fn(dctor9, addr, NULL, 0, line);
                    return;
                }
            }
            if (s->nbases > 0 && !s->is_union) {
                /* aggregate elements map to base subobjects first, then
                 * own fields; {} elements value-initialize their base */
                int ai9 = 0;
                for (int bi9 = 0; bi9 < s->nbases; bi9++) {
                    int bsid9 = s->bases[bi9].struct_id;
                    CppType bt9 = cpp_type_scalar(TY_VOID);
                    bt9.struct_id = bsid9;
                    bt9.template_param = -1;
                    uint16_t baddr9 = add_off(addr, (int32_t)s->bases[bi9].offset);
                    if (ai9 < init->nargs) {
                        CppExpr *ae9 = init->args[ai9++];
                        if (ae9->kind == CE_INITLIST) {
                            store_init(baddr9, &bt9, ae9, line);
                        } else {
                            /* brace-elided: gather up to the base's leaf
                             * field count of remaining elements */
                            int want9 = TU->structs[bsid9].nfields;
                            CppExpr *syn9 = cpp_alloc(sizeof(CppExpr));
                            memset(syn9, 0, sizeof(*syn9));
                            syn9->kind = CE_INITLIST;
                            syn9->line = line;
                            syn9->args = cpp_alloc(sizeof(CppExpr *) * (size_t)(want9 > 0 ? want9 : 1));
                            syn9->args[0] = ae9;
                            syn9->nargs = 1;
                            while (syn9->nargs < want9 && ai9 < init->nargs &&
                                   init->args[ai9]->kind != CE_INITLIST)
                                syn9->args[syn9->nargs++] = init->args[ai9++];
                            store_init(baddr9, &bt9, syn9, line);
                        }
                    } else {
                        CppExpr *empty9 = cpp_alloc(sizeof(CppExpr));
                        memset(empty9, 0, sizeof(*empty9));
                        empty9->kind = CE_INITLIST;
                        empty9->line = line;
                        store_init(baddr9, &bt9, empty9, line);
                    }
                }
                for (int i = 0; i < s->nfields; i++) {
                    CppField *f = &s->fields[i];
                    if (f->inherited) continue;
                    if (ai9 < init->nargs)
                        store_init(add_off(addr, (int32_t)f->offset), &f->type, init->args[ai9++], line);
                    else if (f->def_init) {
                        int saved_nv9 = nvars;
                        int saved_ts9 = cur_this_struct;
                        bool saved_nsdi9 = nsdi_mode;
                        cur_this_struct = type->struct_id;
                        nsdi_mode = true;
                        CppType pt9 = cpp_type_scalar(TY_VOID);
                        pt9.struct_id = type->struct_id;
                        pt9.ptr = 1;
                        pt9.template_param = -1;
                        uint32_t slot9 = stack_alloc(8, 8);
                        store_at(stack_addr(slot9), &pt9, 0, addr);
                        CppVar *tv9 = var_push("this", pt9);
                        tv9->off = slot9;
                        apply_default_init(add_off(addr, (int32_t)f->offset), &f->type, f->def_init, line);
                        nvars = saved_nv9;
                        cur_this_struct = saved_ts9;
                        nsdi_mode = saved_nsdi9;
                    }
                }
                return;
            }
            {
                int ai9 = 0;
                for (int i = 0; i < s->nfields; i++) {
                CppField *f = &s->fields[i];
                if (ai9 < init->nargs) {
                    CppExpr *ae9 = init->args[ai9];
                    bool elided9 = false;
                    if (ae9->kind != CE_INITLIST && f->type.struct_id >= 0 &&
                        f->type.ptr == 0 && f->type.ndims == 0 &&
                        struct_is_aggregate_like(f->type.struct_id)) {
                        int sn9 = noemit;
                        noemit++;
                        CppValue pv9 = lower_expr(ae9);
                        noemit = sn9;
                        int cnt9 = aggregate_leaf_count(&f->type, 0);
                        if (pv9.type.struct_id < 0 && pv9.type.ptr == 0 && cnt9 > 1 &&
                            ai9 + 1 < init->nargs) {
                            CppExpr *syn9 = cpp_alloc(sizeof(CppExpr));
                            memset(syn9, 0, sizeof(*syn9));
                            syn9->kind = CE_INITLIST;
                            syn9->line = line;
                            syn9->args = cpp_alloc(sizeof(CppExpr *) * (size_t)cnt9);
                            int got9 = 0;
                            while (got9 < cnt9 && ai9 < init->nargs &&
                                   init->args[ai9]->kind != CE_INITLIST)
                                syn9->args[got9++] = init->args[ai9++];
                            syn9->nargs = got9;
                            store_init(add_off(addr, (int32_t)f->offset), &f->type, syn9, line);
                            elided9 = true;
                        }
                    }
                    if (!elided9) {
                        store_init(add_off(addr, (int32_t)f->offset), &f->type, ae9, line);
                        ai9++;
                    }
                }
                else if (f->def_init && !(s->is_union && init->nargs > 0)) {
                    /* NSDMI may reference sibling members (not for a
                     * union member overridden by an explicit initializer) */
                    int saved_nv9 = nvars;
                    int saved_ts9 = cur_this_struct;
                    bool saved_nsdi9 = nsdi_mode;
                    cur_this_struct = type->struct_id;
                    nsdi_mode = true;
                    CppType pt9 = cpp_type_scalar(TY_VOID);
                    pt9.struct_id = type->struct_id;
                    pt9.ptr = 1;
                    pt9.template_param = -1;
                    uint32_t slot9 = stack_alloc(8, 8);
                    store_at(stack_addr(slot9), &pt9, 0, addr);
                    CppVar *tv9 = var_push("this", pt9);
                    tv9->off = slot9;
                    apply_default_init(add_off(addr, (int32_t)f->offset), &f->type, f->def_init, line);
                    nvars = saved_nv9;
                    cur_this_struct = saved_ts9;
                    nsdi_mode = saved_nsdi9;
                }
                }
            }
            return;
        }
        if (type->ndims > 0) {
            CppType sub = elem_type(type);
            uint32_t sub_size = cpp_type_size(&sub);
            int idx = 0;
            for (int i = 0; i < init->nargs; i++) {
                CppExpr *arg = init->args[i];
                if (arg->kind == CE_INITLIST && (sub.ndims > 0 || sub.struct_id >= 0)) {
                    store_init(add_off(addr, (int32_t)((uint32_t)idx * sub_size)), &sub, arg, line);
                    idx++;
                } else if (sub.ndims == 0 && sub.struct_id < 0) {
                    /* brace-elided scalars */
                    store_init(add_off(addr, (int32_t)((uint32_t)idx * sub_size)), &sub, arg, line);
                    idx++;
                } else {
                    store_init(add_off(addr, (int32_t)((uint32_t)idx * sub_size)), &sub, arg, line);
                    idx++;
                }
            }
            if (type->dims[0] > 0 && idx < (uint32_t)type->dims[0]) {
                /* remaining elements are value-initialized */
                CppExpr *empty9 = cpp_alloc(sizeof(CppExpr));
                memset(empty9, 0, sizeof(*empty9));
                empty9->kind = CE_INITLIST;
                empty9->line = line;
                for (; idx < (uint32_t)type->dims[0]; idx++)
                    store_init(add_off(addr, (int32_t)((uint32_t)idx * sub_size)), &sub, empty9, line);
            }
            return;
        }
        if (init->nargs >= 1)
            store_init(addr, type, init->args[0], line);
        return;
    }
    if (type->ndims > 0 && !type->ptr_to_array) {
        if (init->kind == CE_STR && type->base == TY_I8) {
            uint32_t total = cpp_type_size(type);
            uint32_t bytes = (uint32_t)init->slen + 1;
            if (bytes > total) bytes = total;
            uint16_t src = str_addr(init->name, init->slen);
            node(OP_MEM_BLOCK, 0, 0, addr, src, (int32_t)bytes);
            return;
        }
        {
            /* same-type array copy (e.g. structured-binding temporary
             * initialized from an array-returning call) */
            int sn9 = noemit;
            noemit++;
            CppValue pv9 = lower_expr(init);
            noemit = sn9;
            CppType pet9 = elem_type(&pv9.type);
            CppType tet9 = elem_type(type);
            if (pv9.type.ndims == type->ndims && type_same_key(&pet9, &tet9)) {
                CppValue fv9 = lower_expr(init);
                uint16_t src9 = fv9.lvalue ? fv9.addr : fv9.wire;
                if (pv9.type.is_ref) {
                    /* fv9 is the referent lvalue from wrap_call_result */
                    src9 = fv9.lvalue ? fv9.addr : fv9.wire;
                }
                node(OP_MEM_BLOCK, 0, 0, addr, src9,
                     (int32_t)cpp_type_size(type));
                return;
            }
        }
        CppType sub = elem_type(type);
        store_init(addr, &sub, init, line);
        return;
    }
    if (type->struct_id >= 0 && type->ptr == 0 && type->ndims == 0) {
        /* struct from a non-braced expression: same-type copy, converting
         * constructor, or aggregate first-field from a scalar (brace
         * elision in arrays of aggregates) */
        int sn9 = noemit;
        noemit++;
        CppValue pv9 = lower_expr(init);
        noemit = sn9;
        if (pv9.type.struct_id == type->struct_id && pv9.type.ptr == 0) {
            CppValue fv9 = lower_expr(init);
            uint16_t ssrc9 = fv9.lvalue ? fv9.addr : fv9.wire;
            node(OP_MEM_BLOCK, 0, 0, addr, ssrc9, (int32_t)cpp_type_size(type));
            return;
        }
        {
            CppType at9 = pv9.type;
            CppFunction *ctor9 = resolve_ctor(type->struct_id, &at9, 1, &init, line);
            if (ctor9 && ctor9->defined && !ctor9->defaulted &&
                ctor9->nparams >= 2) {
                (void)call_method_fn(ctor9, addr, &init, 1, line);
                return;
            }
        }
        {
            CppStruct *s9 = &TU->structs[type->struct_id];
            if (s9->nfields > 0) {
                uint32_t sz9 = cpp_type_size(type);
                zero_fill(addr, sz9, line);
                CppField *f0 = &s9->fields[0];
                store_init(add_off(addr, (int32_t)f0->offset), &f0->type, init, line);
                return;
            }
        }
        cpp_die(line, "struct initializer must be braced");
    }
    CppValue v = lower_expr(init);
    uint16_t w = rvalue_of(v);
    w = convert_wire(w, &v.type, type, line);
    store_at(addr, type, 0, w);
}

/* global storage + const initializer recording */
static void global_init_recurse(const CppType *type, CppExpr *init, uint32_t off, int line) {
    uint8_t kind = mem_kind_for(type);
    if (!init) {
        if (type->struct_id >= 0 && type->ptr == 0 && type->ndims == 0) {
            CppStruct *s = &TU->structs[type->struct_id];
            for (int i = 0; i < s->nfields; i++) {
                if (s->fields[i].type.is_ref) continue; /* bound at construction */
                if (s->fields[i].def_init &&
                    s->fields[i].def_init->kind != CE_FLOAT &&
                    s->fields[i].def_init->kind != CE_INT &&
                    s->fields[i].def_init->kind != CE_CHAR) {
                    int64_t dv9;
                    if (!cpp_const_eval_expr(s->fields[i].def_init, &dv9))
                        continue; /* applied by the init core at construction */
                }
                global_init_recurse(&s->fields[i].type, s->fields[i].def_init,
                                    off + s->fields[i].offset, line);
            }
            return;
        }
        if (type->ndims > 0) {
            CppType sub = elem_type(type);
            uint32_t n = 1;
            for (int i = 0; i < type->ndims; i++) n *= type->dims[i] > 0 ? (uint32_t)type->dims[i] : 0;
            for (uint32_t i = 0; i < n; i++)
                global_init_recurse(&sub, NULL, off + i * cpp_type_size(&sub), line);
            return;
        }
        cf_record_global_initializer((GlobalInit){off, kind, INIT_VALUE, 0, 0, 0});
        return;
    }
    if (init->kind == CE_INITLIST) {
        if (type->struct_id >= 0 && type->ptr == 0 && type->ndims == 0 &&
            TU->structs[type->struct_id].is_array) {
            resolve_array_struct_dims(type->struct_id, line, true);
            CppType at = TU->structs[type->struct_id].vec_elem;
            at.ndims = 1;
            at.dims[0] = TU->structs[type->struct_id].fields[0].type.dims[0];
            at.size_expr = NULL;
            global_init_recurse(&at, init, off, line);
            return;
        }
        if (type->struct_id >= 0 && type->ptr == 0 && type->ndims == 0) {
            CppStruct *s = &TU->structs[type->struct_id];
            for (int i = 0; i < s->nfields; i++) {
                CppExpr *sub = i < init->nargs ? init->args[i] : NULL;
                global_init_recurse(&s->fields[i].type, sub, off + s->fields[i].offset, line);
            }
            return;
        }
        if (type->ndims > 0) {
            CppType sub = elem_type(type);
            uint32_t sub_size = cpp_type_size(&sub);
            int idx = 0;
            for (int i = 0; i < init->nargs; i++) {
                /* flattened scalars and nested lists share idx over sub-elements when the
                 * argument is a list for a sub-array/struct, else one scalar element */
                if (init->args[i]->kind == CE_INITLIST && (sub.ndims > 0 || sub.struct_id >= 0)) {
                    global_init_recurse(&sub, init->args[i], off + (uint32_t)idx * sub_size, line);
                    idx++;
                } else {
                    global_init_recurse(&sub, init->args[i], off + (uint32_t)idx * sub_size, line);
                    idx++;
                }
            }
            /* zero the rest */
            uint32_t total = 1;
            for (int i = 0; i < type->ndims; i++) total *= type->dims[i] > 0 ? (uint32_t)type->dims[i] : 0;
            for (uint32_t i = (uint32_t)idx; i < total; i++)
                global_init_recurse(&sub, NULL, off + i * sub_size, line);
            return;
        }
        if (init->nargs >= 1) {
            global_init_recurse(type, init->args[0], off, line);
            return;
        }
        cf_record_global_initializer((GlobalInit){off, kind, INIT_VALUE, 0, 0, 0});
        return;
    }
    if (type->ndims > 0 && init->kind == CE_STR && type->base == TY_I8) {
        uint32_t total = cpp_type_size(type);
        uint32_t bytes = (uint32_t)init->slen + 1;
        if (bytes > total) bytes = total;
        for (uint32_t i = 0; i < bytes; i++) {
            int64_t b = i < init->slen ? (unsigned char)init->name[i] : 0;
            cf_record_global_initializer((GlobalInit){off + i, MEM_U8, INIT_VALUE, 0, b, 0});
        }
        for (uint32_t i = bytes; i < total; i++)
            cf_record_global_initializer((GlobalInit){off + i, MEM_U8, INIT_VALUE, 0, 0, 0});
        return;
    }
    if (type->struct_id >= 0 && type->ptr == 0 && type->ndims == 0)
        cpp_die(line, "struct global initializer must be braced");
    if (type_is_float(type)) {
        double dv;
        if (init->kind == CE_FLOAT) dv = init->fval;
        else {
            int64_t iv;
            if (!cpp_const_eval_expr(init, &iv))
                cpp_die(line, "global initializer is not constant");
            dv = (double)iv;
        }
        if (type->base == TY_F32) {
            float fv = (float)dv;
            uint32_t bits;
            memcpy(&bits, &fv, sizeof(bits));
            cf_record_global_initializer((GlobalInit){off, MEM_F32, INIT_VALUE, 0, (int64_t)bits, 0});
        } else {
            uint64_t bits;
            memcpy(&bits, &dv, sizeof(bits));
            cf_record_global_initializer((GlobalInit){off, MEM_F64, INIT_VALUE, 0, (int64_t)bits, 0});
        }
        return;
    }
    int64_t v;
    if (init->kind == CE_STR) {
        /* pointer-to-string global: not recorded in v1 */
        cpp_die(line, "string-pointer global initializers are not supported yet");
    }
    if (!cpp_const_eval_expr(init, &v))
        cpp_die(line, "global initializer is not constant (non-constant global initializers are not supported yet)");
    cf_record_global_initializer((GlobalInit){off, kind, INIT_VALUE, 0, v, 0});
}

static uint32_t alloc_global_storage(const char *mangled, const CppType *type,
                                     CppExpr *init, int line, bool exported) {
    uint32_t size = cpp_type_size(type);
    uint32_t align = cpp_type_align(type);
    if (size == 0) size = 8;
    uint32_t off = (g_cf.data_used + align - 1) & ~(align - 1);
    if (off + size > DATA_ARENA_SIZE) cpp_die(line, "cpp: global storage limit exceeded");
    if (g_cf.global_count >= MAX_GLOBALS) cpp_die(line, "cpp: too many globals");
    GlobalVar *gv = &g_cf.globals[g_cf.global_count++];
    memset(gv, 0, sizeof(*gv));
    snprintf(gv->name, sizeof(gv->name), "%s", mangled);
    gv->type = abi_type(type);
    if (type->ndims > 0) {
        gv->type.base = type->base;
        gv->type.ptr_depth = 1;
        gv->type.is_array = 1;
    }
    gv->data_off = off;
    gv->byte_size = size;
    gv->alignment = align;
    gv->has_init = 1;
    gv->is_static = !exported;
    g_cf.data_used = off + size;
    global_init_recurse(type, init, off, line);
    return off;
}

/* binary operator on already-lowered rvalues */
static uint16_t binop_wire(int op, uint16_t lw, const CppType *lt,
                           uint16_t rw, const CppType *rt,
                           CppType *result_type, int line) {
    CppType res = *lt;
    /* user-defined conversion of a class operand to the other's type */
    {
        bool lclass = lt->struct_id >= 0 && lt->ptr == 0 && lt->ndims == 0 && !lt->is_ref;
        bool rclass = rt->struct_id >= 0 && rt->ptr == 0 && rt->ndims == 0 && !rt->is_ref;
        if (lclass != rclass && noemit == 0) {
            if (lclass && find_conversion_fn(lt->struct_id, rt, 0)) {
                lw = convert_wire(lw, lt, rt, line);
                lt = rt;
            } else if (rclass && find_conversion_fn(rt->struct_id, lt, 0)) {
                rw = convert_wire(rw, rt, lt, line);
                rt = lt;
            }
            res = *lt;
        }
    }
    bool lptr = lt->ptr > 0 || lt->ndims > 0;
    bool rptr = rt->ptr > 0 || rt->ndims > 0;
    if (op == TOP_PLUS || op == TOP_MINUS) {
        if (lptr && !rptr) {
            CppType et = elem_type(lt);
            uint32_t esz = cpp_type_size(&et);
            uint16_t scaled = scale_index(rw, esz);
            uint16_t w = node(op == TOP_PLUS ? OP_ADD : OP_SUB, FLAG_PURE, 0, lw, scaled, 0);
            *result_type = decay_type(lt);
            return w;
        }
        if (rptr && !lptr && op == TOP_PLUS) {
            CppType et = elem_type(rt);
            uint16_t scaled = scale_index(lw, cpp_type_size(&et));
            *result_type = decay_type(rt);
            return node(OP_ADD, FLAG_PURE, 0, scaled, rw, 0);
        }
        if (lptr && rptr && op == TOP_MINUS) {
            CppType et = elem_type(lt);
            uint32_t esz = cpp_type_size(&et);
            uint16_t diff = node(OP_SUB, FLAG_PURE, 0, lw, rw, 0);
            if (esz > 1)
                diff = node(OP_SDIV, FLAG_PURE, 0, diff, const_int((int64_t)esz), 0);
            *result_type = cpp_type_scalar(TY_I64);
            return diff;
        }
    }
    bool any_float = type_is_float(lt) || type_is_float(rt);
    if (op == TOP_EQ || op == TOP_NE || op == TOP_LT || op == TOP_GT ||
        op == TOP_LE || op == TOP_GE) {
        uint8_t icc = CC_EQ, ucc = CC_EQ;
        switch (op) {
        case TOP_EQ: icc = CC_EQ; ucc = CC_EQ; break;
        case TOP_NE: icc = CC_NE; ucc = CC_NE; break;
        case TOP_LT: icc = CC_LT; ucc = CC_LO; break;
        case TOP_GT: icc = CC_GT; ucc = CC_HI; break;
        case TOP_LE: icc = CC_LE; ucc = CC_LS; break;
        case TOP_GE: icc = CC_GE; ucc = CC_HS; break;
        }
        *result_type = cpp_type_scalar(TY_BOOL);
        if (any_float) {
            CppType ft = cpp_type_scalar(TY_F64);
            uint16_t a = convert_wire(lw, lt, &ft, line);
            uint16_t b = convert_wire(rw, rt, &ft, line);
            return node(OP_FCMP, FLAG_PURE | FLAG_FLOAT | FLAG_BOOL, icc, a, b, 0);
        }
        bool uns = type_is_unsigned(lt) || type_is_unsigned(rt) || lptr || rptr;
        return node(OP_CMP, FLAG_PURE | FLAG_BOOL, uns ? ucc : icc, lw, rw, 0);
    }
    if (any_float && !lptr && !rptr) {
        bool f32 = lt->base == TY_F32 && rt->base == TY_F32;
        CppType ft = cpp_type_scalar(f32 ? TY_F32 : TY_F64);
        uint16_t a = convert_wire(lw, lt, &ft, line);
        uint16_t b = convert_wire(rw, rt, &ft, line);
        uint8_t fl = FLAG_PURE | FLAG_FLOAT | (f32 ? FLAG_F32 : 0);
        if (op == TOP_PERCENT) {
            /* floating % (e.g. duration<double>::operator%=): libm fmod */
            uint16_t fw[2] = {a, b};
            CppType fts[2] = {ft, ft};
            *result_type = ft;
            return emit_extern_call("fmod", fw, fts, 2, line);
        }
        uint8_t fop = op == TOP_PLUS ? OP_FADD : op == TOP_MINUS ? OP_FSUB :
                      op == TOP_STAR ? OP_FMUL : OP_FDIV;
        if (op != TOP_PLUS && op != TOP_MINUS && op != TOP_STAR && op != TOP_SLASH)
            cpp_die(line, "unsupported floating-point operator");
        *result_type = ft;
        return node(fop, fl, 0, a, b, 0);
    }
    if (lptr || rptr)
        cpp_die(line, "pointer arithmetic requires + or - with an integer");
    if (lt->struct_id >= 0 || rt->struct_id >= 0) {
        if (noemit > 0) {
            *result_type = cpp_type_scalar(TY_I64);
            return WIRE_NONE;
        }
        cpp_die(line, "arithmetic on structs is not supported yet");
    }
    bool uns = type_is_unsigned(lt) || type_is_unsigned(rt);
    uint8_t iop;
    switch (op) {
    case TOP_PLUS: iop = OP_ADD; break;
    case TOP_MINUS: iop = OP_SUB; break;
    case TOP_STAR: iop = OP_MUL; break;
    case TOP_SLASH: iop = uns ? OP_UDIV : OP_SDIV; break;
    case TOP_PERCENT: iop = uns ? OP_UMOD : OP_SMOD; break;
    case TOP_AMP: iop = OP_AND; break;
    case TOP_PIPE: iop = OP_OR; break;
    case TOP_CARET: iop = OP_XOR; break;
    case TOP_LSHIFT: iop = OP_SHL; break;
    case TOP_RSHIFT: iop = uns ? OP_LSR : OP_ASR; break;
    default: cpp_die(line, "unsupported binary operator"); iop = OP_NOP; break;
    }
    /* result type: wider of the two (simplified usual arithmetic conversions) */
    res = *lt;
    if (lt->base == TY_I64 || lt->base == TY_U64 || rt->base == TY_I64 || rt->base == TY_U64)
        res.base = (lt->base == TY_U64 || rt->base == TY_U64) ? TY_U64 : TY_I64;
    else if (lt->base == TY_I32 || rt->base == TY_I32 ||
             lt->base == TY_U32 || rt->base == TY_U32)
        res.base = (lt->base == TY_U32 || rt->base == TY_U32) ? TY_U32 : TY_I32;
    res.ptr = 0;
    res.ndims = 0;
    res.is_ref = 0;
    *result_type = res;
    return node(iop, FLAG_PURE, 0, lw, rw, 0);
}

static void emit_label(uint32_t label) {
    node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, (int32_t)label);
}

static void emit_jump(uint32_t label) {
    node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, (int32_t)label);
}

/* ---- lvalues ---- */
static CppGlobal *find_static_global(int sid, const char *name, int depth) {
    if (sid < 0 || sid >= TU->nstruct || depth > 8) return NULL;
    for (int i = 0; i < TU->nglobal; i++) {
        CppGlobal *g = &TU->globals[i];
        if (g->struct_id == sid && !strcmp(g->name, name)) return g;
    }
    CppStruct *s = &TU->structs[sid];
    for (int i = 0; i < s->nbases; i++) {
        CppGlobal *g = find_static_global(s->bases[i].struct_id, name, depth + 1);
        if (g) return g;
    }
    return NULL;
}

/* Function designator (&f / decayed f) for plain function pointers. */
static CppFunction *find_fn_designator(CppExpr *e) {
    if (!e || (e->kind != CE_IDENT && e->kind != CE_SCOPE_IDENT)) return NULL;
    const char *nm = e->name;
    const char *last = nm;
    for (const char *q = nm; *q; q++)
        if (q[0] == ':' && q[1] == ':') last = q + 2;
    if (e->ntpl > 0) {
        int tidx = cpp_find_function_template(last);
        if (tidx >= 0 && TU->templates[tidx].is_variable) tidx = -1;
        if (tidx >= 0 && TU->templates[tidx].member_of >= 0) {
            /* member function template designator: Class<args>::fun<args> */
            CppTemplate *mt9 = &TU->templates[tidx];
            int base9 = mt9->member_param_base;
            const CppTemplate *ct9 = NULL;
            int ctidx9 = -1;
            if (last != nm) {
                char pfx9[256];
                size_t pl9 = (size_t)(last - nm) - 2;
                if (pl9 < sizeof(pfx9)) {
                    memcpy(pfx9, nm, pl9);
                    pfx9[pl9] = '\0';
                    ctidx9 = cpp_find_class_template(pfx9[0] == ':' ? pfx9 + 2 : pfx9);
                }
            }
            if (ctidx9 >= 0) {
                ct9 = &TU->templates[ctidx9];
                int sid9 = cpp_instantiate_class_template(ctidx9, e->tpl_args, e->tpl_vals, base9);
                CppTemplate synth9;
                memset(&synth9, 0, sizeof(synth9));
                synth9.is_class = false;
                synth9.nparams = base9 + mt9->nparams;
                for (int pi9 = 0; pi9 < mt9->nparams; pi9++) {
                    int gi9 = base9 + pi9;
                    if (gi9 >= CPP_MAX_TPL_PARAMS) break;
                    synth9.param_is_value[gi9] = mt9->param_is_value[pi9];
                    synth9.param_is_tpl[gi9] = mt9->param_is_tpl[pi9];
                    synth9.param_is_pack[gi9] = mt9->param_is_pack[pi9];
                    synth9.has_param_default[gi9] = mt9->has_param_default[pi9];
                    synth9.param_defaults[gi9] = mt9->param_defaults[pi9];
                    synth9.param_value_exprs[gi9] = mt9->param_value_exprs[pi9];
                    snprintf(synth9.param_names[gi9], sizeof(synth9.param_names[0]),
                             "%s", mt9->param_names[pi9]);
                }
                Subst sb9;
                memset(&sb9, 0, sizeof(sb9));
                sb9.tmpl = &synth9;
                {
                    CppStruct *cs9 = &TU->structs[sid9];
                    for (int pi9 = 0; pi9 < base9 && pi9 < cs9->ntpl_args &&
                         pi9 < CPP_MAX_TPL_PARAMS; pi9++) {
                        if (ct9 && ct9->param_is_value[pi9]) {
                            sb9.vals[pi9] = cs9->tpl_vals[pi9];
                            sb9.has_val[pi9] = true;
                        } else {
                            sb9.types[pi9] = cs9->tpl_args[pi9];
                            sb9.has_type[pi9] = true;
                        }
                    }
                }
                for (int pi9 = 0; pi9 < mt9->nparams; pi9++) {
                    int gi9 = base9 + pi9;
                    if (gi9 >= e->ntpl || gi9 >= CPP_MAX_TPL_PARAMS) break;
                    if (synth9.param_is_value[gi9]) {
                        int64_t vv9 = e->tpl_vals ? e->tpl_vals[gi9] : 0;
                        if (e->tpl_is_value && e->tpl_is_value[gi9] && e->tpl_exprs &&
                            e->tpl_exprs[gi9])
                            const_eval_local(e->tpl_exprs[gi9], &vv9);
                        sb9.vals[gi9] = vv9;
                        sb9.has_val[gi9] = true;
                        sb9.types[gi9] = e->tpl_args ? e->tpl_args[gi9] : cpp_type_scalar(TY_VOID);
                        sb9.has_type[gi9] = true;
                    } else if (e->tpl_args) {
                        sb9.types[gi9] = e->tpl_args[gi9];
                        sb9.has_type[gi9] = true;
                    }
                }
                subst_fill_defaults(&synth9, &sb9, base9 + mt9->nparams);
                return instantiate_member_template(tidx, sid9, &sb9, &synth9);
            }
        }
        if (tidx >= 0) {
            CppType targs[16];
            int64_t vals[16] = {0};
            for (int i = 0; i < e->ntpl && i < 16; i++) {
                if (e->tpl_is_value && e->tpl_is_value[i]) {
                    int64_t vv = 0;
                    if (e->tpl_exprs && e->tpl_exprs[i])
                        const_eval_local(e->tpl_exprs[i], &vv);
                    vals[i] = vv;
                } else {
                    targs[i] = e->tpl_args ? e->tpl_args[i] : cpp_type_scalar(TY_VOID);
                }
            }
            int fidx = cpp_instantiate_function_template(tidx, targs, vals, e->ntpl);
            return &TU->fns[fidx];
        }
    }
    if (strstr(nm, "::") && e->ntpl > 0) {
        /* static member function designator: Class<args>::name */
        char pfx9[256];
        size_t pl9 = (size_t)(last - nm) - 2;
        if (pl9 < sizeof(pfx9)) {
            memcpy(pfx9, nm, pl9);
            pfx9[pl9] = '\0';
            int ctidx9 = cpp_find_class_template(pfx9[0] == ':' ? pfx9 + 2 : pfx9);
            if (ctidx9 >= 0) {
                int cn9 = TU->templates[ctidx9].nparams;
                int sid9 = cpp_instantiate_class_template(ctidx9, e->tpl_args, e->tpl_vals, cn9);
                CppFunction *sf9 = find_method_full(sid9, last, NULL, -1, 0, NULL);
                if (sf9 && sf9->is_static_member) return sf9;
            }
        }
    }
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < TU->nfn; i++) {
            CppFunction *f = &TU->fns[i];
            if (f->is_method || f->is_tpl_prototype || !f->defined) continue;
            if (strcmp(f->name, last)) continue;
            if (pass == 0 && strstr(nm, "::") && !cpp_name_matches(nm, f->ns, f->name)) continue;
            return f;
        }
    }
    return NULL;
}

/* TU fn-sig for a concrete function (deduped); 0 when the signature
 * mentions unbound template parameters. */
static int fn_sig_id_for_fn(CppFunction *fn) {
    int first9 = (fn->is_method && !fn->is_static_member) ? 1 : 0;
    int np9 = fn->nparams - first9;
    if (np9 < 0) np9 = 0;
    for (int i = first9; i < fn->nparams; i++)
        if (fn->params[i].type.template_param >= 0 || fn->params[i].type.dt_expr)
            return 0;
    if (fn->ret.template_param >= 0 || fn->ret.dt_expr) return 0;
    for (int s9 = 0; s9 < TU->nfn_sig; s9++) {
        CppFnSig *sg9 = &TU->fn_sigs[s9];
        if (sg9->nparams != np9 || sg9->variadic != fn->variadic) continue;
        if (!type_same_key(&sg9->ret, &fn->ret)) continue;
        bool same9 = true;
        for (int i = 0; i < np9; i++)
            if (!type_same_key(&sg9->params[i], &fn->params[first9 + i].type)) same9 = false;
        if (same9) return s9 + 1;
    }
    if (TU->nfn_sig == TU->fn_sig_cap) {
        TU->fn_sig_cap = TU->fn_sig_cap ? TU->fn_sig_cap * 2 : 16;
        TU->fn_sigs = realloc(TU->fn_sigs, (size_t)TU->fn_sig_cap * sizeof(CppFnSig));
    }
    int id9 = TU->nfn_sig++;
    CppFnSig *sg9 = &TU->fn_sigs[id9];
    memset(sg9, 0, sizeof(*sg9));
    sg9->ret = fn->ret;
    sg9->nparams = np9;
    sg9->variadic = fn->variadic;
    for (int i = 0; i < np9; i++) sg9->params[i] = fn->params[first9 + i].type;
    return id9 + 1;
}

static CppValue fn_designator_value(CppFunction *fn) {
    CppType pt = cpp_type_scalar(TY_VOID);
    pt.ptr = 1;
    pt.fn_sig = fn_sig_id_for_fn(fn);
    return make_value(node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                           (int32_t)fn->core), pt);
}

/* Inside a lambda with a this-capture, unqualified member names resolve
 * through the captured enclosing object (__this field of the closure). */
static CppField *lambda_this_field(const char *name, int *owner_out, uint32_t *off_out) {
    if (cur_this_struct < 0) return NULL;
    CppStruct *cs = &TU->structs[cur_this_struct];
    for (int i = 0; i < cs->nfields; i++) {
        if (strcmp(cs->fields[i].name, "__this")) continue;
        int esid = cs->fields[i].type.struct_id;
        if (esid < 0) return NULL;
        return lookup_field(esid, name, owner_out, off_out, 0);
    }
    return NULL;
}

static int subst_struct_id(int sid, const Subst *sb, int line);
static CppType resolve_depinst_type(CppType t, int line) {
    if (t.struct_id >= 0 && t.struct_id < TU->nstruct && t.ptr == 0 &&
        TU->structs[t.struct_id].tpl_template == -2)
        t.struct_id = subst_struct_id(t.struct_id, NULL, line);
    return t;
}

static CppValue lower_lvalue(CppExpr *e) {
    switch (e->kind) {
    case CE_IDENT:
    case CE_SCOPE_IDENT: {
        CppVar *v = (e->extra == 1 && e->ntpl > 0) ? lookup_template_static_expr(e) : NULL;
        if (!v && (e->ntpl > 0 || e->extra == 3)) {
            int vgi = instantiate_variable_template_expr(e);
            if (vgi >= 0) {
                CppGlobal *gg = &TU->globals[vgi];
                return make_lvalue(glob_addr(gg->off), gg->type);
            }
        }
        if (!v) v = var_lookup_scoped(e->name);
        if (v && v->is_global && (int)(v - vars) < cur_local_base &&
            cur_this_struct >= 0 && !strstr(e->name, "::") &&
            lookup_field(cur_this_struct, e->name, NULL, NULL, 0))
            v = NULL; /* class member hides the namespace-scope name;
                         handled by the this-field path below */
        if (v && nsdi_mode && cur_this_struct >= 0 && !strstr(e->name, "::") &&
            lookup_field(cur_this_struct, e->name, NULL, NULL, 0))
            v = NULL; /* NSDMI sibling member hides the outer local */
        if (v) {
            CppType t = v->type;
            uint16_t addr = v->is_global ? glob_addr(v->goff) : stack_addr(v->off);
            if (t.is_ref) {
                /* the reference slot holds the referent's address */
                CppType pt = t;
                pt.is_ref = 0;
                pt.ptr++;
                CppType lt = t;
                lt.is_ref = 0;
                lt.ndims = t.ndims;
                return make_lvalue(load_at(addr, &pt, 0), resolve_depinst_type(lt, e->line));
            }
            return make_lvalue(addr, resolve_depinst_type(t, e->line));
        }
        bool found;
        const_lookup_scoped(e->name, &found);
        if (found) cpp_die(e->line, "'%s' is a constant, not assignable", e->name);
        if (cur_this_struct >= 0 && !strstr(e->name, "::")) {
            int fowner = -1;
            uint32_t foff = 0;
            CppField *field = lookup_field(cur_this_struct, e->name, &fowner, &foff, 0);
            if (!field) field = lambda_this_field(e->name, &fowner, &foff);
            if (field) {
                if (!access_allowed(fowner, field->access))
                    access_die(e->line, e->name, fowner, field->access);
                CppVar *tv = var_lookup("this");
                if (tv && fowner == cur_this_struct) {
                    /* In a lambda closure with a __this capture, the
                     * later "this" var is the shadowed enclosing-object
                     * pointer: copy-capture fields of the closure itself
                     * must base on the original closure `this` var. */
                    bool is_lambda9 = false;
                    for (int fi9 = 0; fi9 < TU->structs[cur_this_struct].nfields; fi9++)
                        if (!strcmp(TU->structs[cur_this_struct].fields[fi9].name, "__this"))
                            is_lambda9 = true;
                    if (is_lambda9)
                        for (int vi = cur_local_base; vi < nvars; vi++)
                            if (!strcmp(vars[vi].name, "this")) { tv = &vars[vi]; break; }
                }
                if (tv) {
                    uint16_t base = load_at(stack_addr(tv->off), &tv->type, 0);
                    uint16_t faddr = add_off(base, (int32_t)foff);
                    CppStruct *own9 = &TU->structs[fowner >= 0 ? fowner : cur_this_struct];
                    if (field->type.is_ref && !own9->is_pair && !own9->is_tuple) {
                        CppType pt9 = field->type;
                        pt9.is_ref = 0;
                        pt9.ref_kind = 0;
                        pt9.ptr = 1;
                        pt9.ndims = 0;
                        pt9.dims[0] = 0;
                        uint16_t rp9 = load_at(faddr, &pt9, 0);
                        CppType ft9 = field->type;
                        ft9.is_ref = 0;
                        ft9.ref_kind = 0;
                        return make_lvalue(rp9, ft9);
                    }
                    return make_lvalue(faddr, field->type);
                }
            }
        }
        cpp_die(e->line, "undeclared identifier '%s'", e->name);
    }
    case CE_INDEX: {
        /* lvalue bases keep their true (possibly multi-dim) type;
         * lower_expr would decay them and lose a dimension */
        CppValue base;
        if (e->a->kind == CE_IDENT || e->a->kind == CE_SCOPE_IDENT ||
            e->a->kind == CE_INDEX || e->a->kind == CE_MEMBER ||
            (e->a->kind == CE_UN && e->a->op == TOP_STAR))
            base = lower_lvalue(e->a);
        else
            base = lower_expr(e->a);
        uint16_t base_addr;
        CppType base_type = base.type;
        if (type_is_bitset(&base.type)) {
            uint16_t baddr = base.lvalue ? base.addr : base.wire;
            CppValue idx = lower_expr(e->b);
            CppType u64 = cpp_type_scalar(TY_U64);
            uint16_t iw = convert_wire(rvalue_of(idx), &idx.type, &u64, e->line);
            uint16_t widx = node(OP_LSR_IMM, FLAG_PURE, 6, iw, WIRE_NONE, 0);
            uint16_t bidx = node(OP_AND, FLAG_PURE, 0, iw, const_int(63), 0);
            uint16_t wa = node(OP_ADD, FLAG_PURE, 0, baddr, scale_index(widx, 8), 0);
            uint16_t mask = node(OP_SHL, FLAG_PURE, 0, const_int(1), bidx, 0);
            uint32_t soff = stack_alloc(16, 8);
            uint16_t saddr = stack_addr(soff);
            CppType pt2 = cpp_type_scalar(TY_VOID);
            pt2.ptr = 1;
            store_at(saddr, &pt2, 0, wa);
            store_at(saddr, &u64, 8, mask);
            CppType proxy_t = cpp_type_scalar(TY_VOID);
            proxy_t.struct_id = cpp_bitref_struct_id();
            return make_lvalue(saddr, proxy_t);
        }
        if (base.type.struct_id >= 0 && TU->structs[base.type.struct_id].is_match_results) {
            CppType uchart = str_elem_type();
            CppType u64z = cpp_type_scalar(TY_U64);
            uint16_t maddr2 = base.lvalue ? base.addr : base.wire;
            CppValue idx = lower_expr(e->b);
            uint16_t iw = convert_wire(rvalue_of(idx), &idx.type, &u64z, e->line);
            uint16_t so = load_at(add_off(maddr2, 32), &u64z, 0);
            /* so/eo arrays are indexed: load via computed address */
            {
                uint16_t sobase = add_off(maddr2, 32);
                uint16_t eobase = add_off(maddr2, 160);
                so = load_at(node(OP_ADD, FLAG_PURE, 0, sobase, scale_index(iw, 8), 0), &u64z, 0);
                uint16_t eo = load_at(node(OP_ADD, FLAG_PURE, 0, eobase, scale_index(iw, 8), 0), &u64z, 0);
                uint16_t len9 = node(OP_SUB, FLAG_PURE, 0, eo, so, 0);
                uint32_t toff = stack_alloc(24, 8);
                uint16_t taddr = stack_addr(toff);
                zero_fill(taddr, 24, e->line);
                vec_reserve(taddr, &uchart, node(OP_ADD, FLAG_PURE, 0, len9, const_int(1), 0), e->line);
                uint16_t srcp = node(OP_ADD, FLAG_PURE, 0, vec_load_data(maddr2, &uchart), so, 0);
                uint16_t maws[3] = {vec_load_data(taddr, &uchart), srcp, len9};
                CppType mats[3] = {cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_VOID), u64z};
                mats[0].ptr = 1;
                mats[1].ptr = 1;
                emit_extern_call("memcpy", maws, mats, 3, e->line);
                vec_set_size(taddr, len9);
                str_terminate(taddr);
                CppType rt9 = cpp_type_scalar(TY_VOID);
                rt9.struct_id = cpp_make_string_struct_for();
                rt9.template_param = -1;
                return make_lvalue(taddr, rt9);
            }
        }
        if (type_is_smart_ptr(&base.type)) {
            CppType et2 = smart_elem_type(&base.type);
            uint16_t baddr = base.lvalue ? base.addr : base.wire;
            uint16_t paddr = sp_load_ptr_field(baddr);
            CppValue idx = lower_expr(e->b);
            CppType u64z = cpp_type_scalar(TY_U64);
            uint16_t iw = convert_wire(rvalue_of(idx), &idx.type, &u64z, e->line);
            uint16_t ea = node(OP_ADD, FLAG_PURE, 0, paddr, scale_index(iw, cpp_type_size(&et2)), 0);
            return make_lvalue(ea, et2);
        }
        if (type_is_vector(&base.type) || type_is_string(&base.type) ||
            (base.type.struct_id >= 0 && TU->structs[base.type.struct_id].is_deque)) {
            cur_core_uses_vector = true;
            CppType *elem = &TU->structs[base.type.struct_id].vec_elem;
            uint16_t vaddr = base.lvalue ? base.addr : base.wire;
            CppValue idx = lower_expr(e->b);
            CppType i64t = cpp_type_scalar(TY_I64);
            uint16_t iw = convert_wire(rvalue_of(idx), &idx.type, &i64t, e->line);
            uint16_t data = vec_load_data(vaddr, elem);
            uint16_t eaddr = node(OP_ADD, FLAG_PURE, 0, data,
                                  scale_index(iw, cpp_type_size(elem)), 0);
            return make_lvalue(eaddr, *elem);
        }
        if (base.type.struct_id >= 0 && TU->structs[base.type.struct_id].is_array &&
            base.type.ptr == 0) {
            int asid = base.type.struct_id;
            resolve_array_struct_dims(asid, e->line, true);
            CppType *elem = &TU->structs[asid].vec_elem;
            uint16_t vaddr = base.lvalue ? base.addr : base.wire;
            CppValue idx = lower_expr(e->b);
            CppType i64t = cpp_type_scalar(TY_I64);
            uint16_t iw = convert_wire(rvalue_of(idx), &idx.type, &i64t, e->line);
            uint16_t eaddr = node(OP_ADD, FLAG_PURE, 0, vaddr,
                                  scale_index(iw, cpp_type_size(elem)), 0);
            return make_lvalue(eaddr, *elem);
        }
        if (type_is_map(&base.type)) {
            cur_core_uses_vector = true;
            CppStruct *ms = &TU->structs[base.type.struct_id];
            CppType *elem = &ms->vec_elem;
            CppType kt2 = TU->structs[elem->struct_id].vec_elem;
            CppType vt2 = TU->structs[elem->struct_id].vec_elem2;
            uint16_t vaddr = base.lvalue ? base.addr : base.wire;
            CppValue kv = lower_expr(e->b);
            uint16_t ktemp = seq_materialize(&kt2, &kv, e->line);
            uint32_t idx_off = stack_alloc(8, 8);
            CppType u64m = cpp_type_scalar(TY_U64);
            seq_lower_bound(vaddr, elem, &kt2, ktemp, idx_off, e->line);
            uint16_t idx = load_at(stack_addr(idx_off), &u64m, 0);
            uint16_t found = seq_found_at(vaddr, elem, &kt2, idx, ktemp, e->line);
            uint32_t have_lbl = cf_new_label(e->line);
            node(OP_BRNZ, 0, 0, found, WIRE_NONE, (int32_t)have_lbl);
            /* insert default pair(key, value()) */
            uint32_t pesz = cpp_type_size(elem);
            uint32_t poff = stack_alloc(pesz ? pesz : 8, cpp_type_align(elem));
            uint16_t paddr = stack_addr(poff);
            zero_fill(paddr, pesz, e->line);
            node(OP_MEM_BLOCK, 0, 0, paddr, ktemp, (int32_t)cpp_type_size(&kt2));
            (void)vt2;
            (void)seq_insert_sorted(vaddr, elem, &kt2, paddr, idx_off, 0, e->line, false);
            emit_label(have_lbl);
            uint16_t fidx = load_at(stack_addr(idx_off), &u64m, 0);
            uint16_t eaddr = seq_elem_addr(vaddr, elem, fidx);
            CppStruct *ps2 = &TU->structs[elem->struct_id];
            return make_lvalue(add_off(eaddr, (int32_t)ps2->fields[1].offset), vt2);
        }
        if (type_is_class(&base.type)) {
            int saved_noemit = noemit;
            noemit++;
            CppValue pidx = lower_expr(e->b);
            noemit = saved_noemit;
            CppType argt1[1] = {pidx.type};
            int oowner = -1;
            CppFunction *method = find_method_full(base.type.struct_id, "operator[]", argt1, 1, 0, &oowner);
            if (method) {
                CppExpr *xs[1] = {e->b};
                uint16_t w = call_method_fn_sid(method,
                    adjust_this(base.lvalue ? base.addr : base.wire, base.type.struct_id, oowner),
                    xs, 1, e->line, base.type.struct_id);
                if (method->ret.is_ref) {
                    CppType lt = method->ret;
                    lt.is_ref = 0;
                    lt.ref_kind = 0;
                    if (lt.ptr > 0) lt.ptr--;
                    return make_lvalue(w, lt);
                }
                cpp_die(e->line, "operator[] must return a reference to be used as an lvalue");
            }
        }
        if (base.lvalue && base.type.ndims > 0 && !base.type.is_decayed &&
            !base.type.ptr_to_array) {
            base_addr = base.addr;
        } else if (e->a->kind == CE_STR) {
            base_addr = base.wire;
            base_type = e->a->type;
        } else {
            if (!(base_type.ptr > 0 || base_type.ndims > 0))
                cpp_die(e->line, "subscripted value is not an array or pointer");
            base_addr = rvalue_of(base);
            if (base.lvalue && base.type.ndims > 0 && !base.type.is_decayed &&
                !base.type.ptr_to_array) base_addr = base.addr;
        }
        CppType etype = elem_type(&base_type);
        CppValue idx = lower_expr(e->b);
        uint16_t iw = rvalue_of(idx);
        CppType i64t = cpp_type_scalar(TY_I64);
        iw = convert_wire(iw, &idx.type, &i64t, e->line);
        uint16_t scaled = scale_index(iw, cpp_type_size(&etype));
        uint16_t addr = node(OP_ADD, FLAG_PURE, 0, base_addr, scaled, 0);
        return make_lvalue(addr, etype);
    }
    case CE_UN:
        if (e->op == TOP_STAR) {
            CppValue p = lower_expr(e->a);
            if (type_is_smart_ptr(&p.type)) {
                CppType et = smart_elem_type(&p.type);
                return make_lvalue(sp_load_ptr_field(rvalue_of(p)), et);
            }
            if (type_is_reviter(&p.type)) {
                const CppType *elem = &TU->structs[p.type.struct_id].vec_elem;
                return make_lvalue(reviter_ptr_of(p, elem), *elem);
            }
            if (type_is_insert_iter(&p.type)) {
                CppStruct *is9 = &TU->structs[p.type.struct_id];
                uint16_t oaddr9 = p.lvalue ? p.addr : p.wire;
                if (is9->aux_int == 4) {
                    CppType vt9 = is9->fields[1].type;
                    vt9.is_ref = 0;
                    vt9.ref_kind = 0;
                    return make_lvalue(add_off(oaddr9, (int32_t)is9->fields[1].offset), vt9);
                }
                /* back/front/insert/ostream: deref is the iterator itself
                 * (assignment to it performs the insertion/write) */
                return make_lvalue(oaddr9, p.type);
            }
            if (!(p.type.ptr > 0 || p.type.ndims > 0)) {
                cpp_die(e->line, "cannot dereference a non-pointer");
            }
            CppType et = elem_type(&p.type);
            return make_lvalue(rvalue_of(p), et);
        }
        if (e->op == TOP_INC || e->op == TOP_DEC) {
            CppValue pv = probe_expr_type(e->a);
            if (type_is_class(&pv.type)) {
                /* ref-returning operator++/-- yields an lvalue */
                CppValue v = lower_expr(e);
                if (v.lvalue) return v;
                break;
            }
            (void)lower_incdec(e, true);
            return lower_lvalue(e->a);
        }
        break;
    case CE_MEMBER: {
        bool arrow = e->name[0] == '-';
        CppField *field = NULL;
        CppStruct *strct = NULL;
        uint16_t base_addr;
        CppType base_type;
        if (arrow) {
            CppValue pv = lower_expr(e->a);
            if (type_is_smart_ptr(&pv.type)) {
                base_type = smart_elem_type(&pv.type);
                base_addr = sp_load_ptr_field(rvalue_of(pv));
            } else if (type_is_reviter(&pv.type)) {
                const CppType *elem = &TU->structs[pv.type.struct_id].vec_elem;
                base_type = *elem;
                base_addr = reviter_ptr_of(pv, elem);
            } else {
            if (!(pv.type.ptr > 0))
                cpp_die(e->line, "'->' on a non-pointer");
            base_type = elem_type(&pv.type);
            base_addr = rvalue_of(pv);
            }
        } else {
            int bk = e->a->kind;
            bool base_lvalue_cap = bk == CE_IDENT || bk == CE_SCOPE_IDENT ||
                                   bk == CE_INDEX || bk == CE_MEMBER ||
                                   bk == CE_TERN ||
                                   (bk == CE_UN && e->a->op == TOP_STAR);
            CppValue bv = base_lvalue_cap ? lower_lvalue(e->a) : lower_expr(e->a);
            base_type = bv.type;
            base_addr = bv.lvalue ? bv.addr : bv.wire;
            if (base_type.is_ref) base_type.is_ref = 0;
        }
        if (base_type.struct_id < 0)
            cpp_die(e->line, "member access on a non-struct value");
        strct = &TU->structs[base_type.struct_id];
        const char *mname = e->name + (arrow ? 2 : 1);
        {
            int owner = -1;
            uint32_t foff = 0;
            field = lookup_field(base_type.struct_id, mname, &owner, &foff, 0);
            if (!field) {
                CppGlobal *sg = find_static_global(base_type.struct_id, mname, 0);
                if (sg) return make_lvalue(glob_addr(sg->off), sg->type);
                cpp_die(e->line, "struct '%s' has no member '%s'", strct->name, mname);
            }
            if (!access_allowed(owner, field->access))
                access_die(e->line, mname, owner, field->access);
            {
                CppType ft = field->type;
                /* real reference data members store a pointer in the slot;
                 * synthetic pair/tuple ref fields store values instead */
                if (ft.is_ref && !strct->is_pair && !strct->is_tuple) {
                    CppType pt9 = ft;
                    pt9.is_ref = 0;
                    pt9.ref_kind = 0;
                    pt9.ptr = 1;
                    pt9.ndims = 0;
                    pt9.dims[0] = 0;
                    uint16_t rp9 = load_at(add_off(base_addr, (int32_t)foff), &pt9, 0);
                    ft.is_ref = 0;
                    ft.ref_kind = 0;
                    return make_lvalue(rp9, ft);
                }
                if (ft.is_ref) { ft.is_ref = 0; ft.ref_kind = 0; }
                return make_lvalue(add_off(base_addr, (int32_t)foff), ft);
            }
        }
    }
    case CE_MEMBERPTR: {
        bool arrow = e->name[0] == '-';
        CppValue mpv = lower_expr(e->b);
        if (mpv.type.is_member_ptr != 1)
            cpp_die(e->line, ".* applied to a function member pointer");
        uint16_t base_addr;
        int osid;
        if (arrow) {
            CppValue pv = lower_expr(e->a);
            if (!(pv.type.ptr > 0))
                cpp_die(e->line, "->* on a non-pointer");
            CppType et = elem_type(&pv.type);
            osid = et.struct_id;
            base_addr = rvalue_of(pv);
        } else {
            CppValue lv = lower_lvalue(e->a);
            osid = lv.type.struct_id;
            base_addr = lv.addr;
        }
        if (osid < 0)
            cpp_die(e->line, "member pointer applied to a non-struct value");
        int adj = base_offset_to(osid, mpv.type.member_class, 0);
        if (adj < 0)
            cpp_die(e->line, "member pointer class does not match the object type");
        uint16_t val = rvalue_of(mpv);
        if (noemit == 0) mp_null_check(val, e->line);
        uint16_t a1 = add_off(base_addr, adj);
        uint16_t a2 = node(OP_SUB, FLAG_PURE, 0, a1, const_int(1), 0);
        uint16_t addr = node(OP_ADD, FLAG_PURE, 0, a2, val, 0);
        CppType rt = mpv.type;
        rt.is_member_ptr = 0;
        rt.member_class = -1;
        return make_lvalue(addr, rt);
    }
    case CE_THIS: {
        CppVar *v = var_lookup("this");
        if (!v || v->is_global) cpp_die(e->line, "'this' outside a member function");
        CppType st = v->type;
        st.ptr = 0;
        return make_lvalue(load_at(stack_addr(v->off), &v->type, 0), st);
    }
    case CE_CAST:
        if (e->type.is_ref) {
            CppValue lv = lower_lvalue(e->a);
            CppType t = e->type;
            t.is_ref = 0;
            lv.type = t;
            return lv;
        }
        break;
    case CE_TERN: {
        CppValue cond = lower_expr(e->a);
        uint16_t cw = truth_wire(cond, e->line);
        uint32_t tmp_off = stack_alloc(8, 8);
        CppType pt = cpp_type_scalar(TY_VOID);
        pt.ptr = 1;
        uint32_t else_label = cf_new_label(e->line);
        uint32_t end_label = cf_new_label(e->line);
        node(OP_BRZ, 0, 0, cw, WIRE_NONE, (int32_t)else_label);
        CppValue bv = lower_lvalue(e->b);
        store_at(stack_addr(tmp_off), &pt, 0, bv.addr);
        emit_jump(end_label);
        emit_label(else_label);
        CppValue cv = lower_lvalue(e->c);
        store_at(stack_addr(tmp_off), &pt, 0, cv.addr);
        emit_label(end_label);
        CppType rt = bv.type;
        rt.is_ref = 0;
        rt.ref_kind = 0;
        (void)cv;
        return make_lvalue(load_at(stack_addr(tmp_off), &pt, 0), rt);
    }
    case CE_FOLD:
        cpp_die(e->line, "fold expression outside a parameter-pack expansion");
        return make_value(WIRE_NONE, cpp_type_scalar(TY_VOID));
    case CE_CALL: {
        /* calls returning lvalues (std::get<I>, operator[], ...) */
        CppValue v = lower_call(e);
        if (v.lvalue) return v;
        /* struct-by-value results live in a caller out-slot temporary:
         * addressable for this-adjustment (operator== on prvalues etc.) */
        if (v.type.struct_id >= 0 && v.type.ptr == 0 && v.type.ndims == 0 &&
            !v.type.is_ref && v.wire != WIRE_NONE)
            return make_lvalue(v.wire, v.type);
        break;
    }
    default:
        break;
    }
    cpp_die(e->line, "expression is not assignable");
    return make_value(WIRE_NONE, cpp_type_scalar(TY_VOID));
}

/* extern for an undefined (declared-only) user function, by mangled name */
static int extern_for_function(CppFunction *fn) {
    int id = extern_find(fn->mangled);
    if (id >= 0) return id;
    if (g_cf.extern_count >= MAX_EXTERNS) cpp_die(0, "cpp: too many extern symbols");
    id = (int)g_cf.extern_count++;
    ExternFn *ex = &g_cf.externs[id];
    memset(ex, 0, sizeof(*ex));
    snprintf(ex->name, sizeof(ex->name), "%s", fn->mangled);
    CType rc;
    memset(&rc, 0, sizeof(rc));
    if (fn->ret.struct_id >= 0 && fn->ret.ptr == 0 && !fn->ret.is_ref)
        cpp_die(0, "functions returning structs by value are not supported yet");
    rc.base = fn->ret.base;
    rc.ptr_depth = (uint16_t)(fn->ret.ptr + (fn->ret.is_ref ? 1 : 0));
    ex->ret_type = rc;
    ex->num_params = (uint8_t)fn->nparams;
    ex->is_variadic = fn->variadic;
    ex->param_offset = cf_reserve_param_types(fn->nparams > 0 ? fn->nparams : 1);
    for (int i = 0; i < fn->nparams; i++) {
        CppType pt = fn->params[i].type;
        if (pt.base == 0xFFFE)
            cpp_die(0, "cpp: function '%s' uses an unsupported std type (mini-STL types arrive in a later phase)", fn->name);
        if (pt.is_ref) { pt.is_ref = 0; pt.ptr++; }
        else if (pt.ndims > 0) { pt.ndims = 0; pt.ptr++; }
        g_cf.param_types[ex->param_offset + i] = abi_type(&pt);
    }
    return id;
}

static int arg_type_score(const CppType *param, const CppType *arg) {
    if (param->is_member_ptr || arg->is_member_ptr) {
        if (param->is_member_ptr == arg->is_member_ptr &&
            param->member_class == arg->member_class && param->base == arg->base)
            return 0;
        return 100;
    }
    CppType ap = decay_type(arg);
    CppType pp = *param;
    if (pp.ndims > 0) { pp.ndims = 0; pp.ptr++; }
    if (pp.is_ref) pp.is_ref = 0;
    if (pp.struct_id == ap.struct_id && pp.struct_id >= 0 && pp.ptr == ap.ptr) return 0;
    if (pp.struct_id >= 0 && ap.struct_id >= 0 && pp.struct_id != ap.struct_id &&
        pp.ptr == ap.ptr)
        return 100; /* unrelated structs share base TY_VOID: never exact */
    if (pp.base == ap.base && pp.ptr == ap.ptr) return 0;
    if (pp.ptr > 0 && ap.ptr > 0) return 2;
    if (type_is_integral(&pp) && type_is_integral(&ap) && pp.ptr == 0 && ap.ptr == 0) return 1;
    if (type_is_float(&pp) && (type_is_float(&ap) || type_is_integral(&ap))) return 1;
    if (pp.base == TY_BOOL && type_is_integral(&ap)) return 1;
    return 100;
}

/* iostream chains */
static bool stream_last(const char *name, const char *want) {
    return !strcmp(last_component(name), want);
}

static const char *io_format_for(const CppType *t, bool is_input, CppType *promoted);

/* std::cout/cerr/cin streambuf slots for rdbuf() swap semantics: output
 * chains redirect into the buffer at io_redir_buf when it is set to a
 * non-default streambuf by rdbuf(other) */
static void str_append_cstr(uint16_t addr, uint16_t cstr, int line);
static int32_t io_slot_off[3] = {-1, -1, -1}; /* cout, cerr/clog, cin */
static int32_t io_defbuf_off = -1;
static uint16_t io_redir_buf;
static bool io_redir_active;

static uint16_t io_default_buf_addr(int line) {
    if (io_defbuf_off < 0) {
        extern int cpp_make_streambuf_struct_for(CppType elem);
        int sid9 = cpp_make_streambuf_struct_for(cpp_type_scalar(TY_I8));
        CppType st9 = cpp_type_scalar(TY_VOID);
        st9.struct_id = sid9;
        st9.template_param = -1;
        io_defbuf_off = (int32_t)alloc_global_storage("__cf_std_streambuf", &st9, NULL, line, false);
    }
    return glob_addr((uint32_t)io_defbuf_off);
}

static uint16_t io_rdbuf_slot_addr(const char *sname, int line) {
    int idx9 = !strcmp(sname, "cin") ? 2 : (!strcmp(sname, "cout") ? 0 : 1);
    if (io_slot_off[idx9] < 0) {
        CppType pt9 = cpp_type_scalar(TY_VOID);
        pt9.ptr = 1;
        char nm9[64];
        snprintf(nm9, sizeof(nm9), "__cf_%s_rdbuf", idx9 == 0 ? "cout" : idx9 == 2 ? "cin" : "cerr");
        io_slot_off[idx9] = (int32_t)alloc_global_storage(nm9, &pt9, NULL, line, false);
    }
    return glob_addr((uint32_t)io_slot_off[idx9]);
}

static void io_printf(uint16_t *aws, CppType *ats, int n, int line) {
    if (!io_redir_active || (g_cf.cli_flags & (CLI_VERILOG | CLI_BARE_METAL))) {
        emit_extern_call("printf", aws, ats, n, line);
        return;
    }
    uint32_t done_lbl = cf_new_label(line);
    uint32_t tf_lbl = cf_new_label(line);
    uint16_t nz9 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, io_redir_buf, const_int(0), 0);
    node(OP_BRZ, 0, 0, nz9, WIRE_NONE, (int32_t)tf_lbl);
    {
        CppType cpt9 = cpp_type_scalar(TY_I8);
        cpt9.ptr = 1;
        CppType u64z9 = cpp_type_scalar(TY_U64);
        uint32_t off9 = stack_alloc(1024, 1);
        uint16_t tmp9 = stack_addr(off9);
        uint16_t wires[132];
        CppType types[132];
        wires[0] = tmp9; types[0] = cpt9;
        wires[1] = const_int(1024); types[1] = u64z9;
        for (int i9 = 0; i9 < n && i9 + 2 < 132; i9++) {
            wires[i9 + 2] = aws[i9];
            types[i9 + 2] = ats[i9];
        }
        emit_extern_call("snprintf", wires, types, n + 2, line);
        str_append_cstr(io_redir_buf, tmp9, line);
    }
    emit_jump(done_lbl);
    emit_label(tf_lbl);
    emit_extern_call("printf", aws, ats, n, line);
    emit_label(done_lbl);
}

static void print_operand(CppExpr *e) {
    if ((e->kind == CE_IDENT || e->kind == CE_SCOPE_IDENT) && stream_last(e->name, "endl")) {
        uint16_t fmt = str_addr("\n", 1);
        uint16_t aws[1] = {fmt};
        CppType ats[1];
        ats[0] = cpp_type_scalar(TY_I8);
        ats[0].ptr = 1;
        io_printf(aws, ats, 1, e->line);
        return;
    }
    CppValue v = lower_expr(e);
    CppType t = decay_type(&v.type);
    uint16_t w = rvalue_of(v);
    if (type_is_string(&t)) {
        CppType chart = str_elem_type();
        CppType cpt = chart;
        cpt.ptr = 1;
        uint16_t fmtw = str_addr("%s", 2);
        uint16_t aws[2] = {fmtw, vec_load_data(w, &chart)};
        CppType ats[2];
        ats[0] = cpp_type_scalar(TY_I8);
        ats[0].ptr = 1;
        ats[1] = cpt;
        io_printf(aws, ats, 2, e->line);
        return;
    }
    if (type_is_bitset(&t)) {
        CppType chart = str_elem_type();
        CppType cpt = chart;
        cpt.ptr = 1;
        uint16_t sa = bitset_to_string_value(t.struct_id, w, e->line);
        uint16_t fmtw = str_addr("%s", 2);
        uint16_t aws[2] = {fmtw, vec_load_data(sa, &chart)};
        CppType ats[2];
        ats[0] = cpp_type_scalar(TY_I8);
        ats[0].ptr = 1;
        ats[1] = cpt;
        io_printf(aws, ats, 2, e->line);
        return;
    }
    if (type_is_smart_ptr(&t)) {
        CppType pt = cpp_type_scalar(TY_VOID);
        pt.ptr = 1;
        uint16_t ssrc = v.lvalue ? v.addr : v.wire;
        uint16_t fmtw = str_addr("%p", 2);
        uint16_t aws[2] = {fmtw, load_at(ssrc, &pt, 0)};
        CppType ats[2] = {cpp_type_scalar(TY_I8), pt};
        ats[0].ptr = 1;
        io_printf(aws, ats, 2, e->line);
        return;
    }
    if (e->kind == CE_STR) t = e->type;
    CppType promoted;
    const char *fmt = io_format_for(&t, false, &promoted);
    if (!fmt && type_is_class(&t)) {
        CppType argt2[2];
        argt2[0] = cpp_type_scalar(TY_VOID);
        argt2[0].ptr = 1;
        argt2[1] = t;
        CppFunction *opfn = find_operator_free("operator<<", argt2, 2);
        if (opfn && opfn->nparams >= 2) {
            uint16_t wires[2];
            CppType types[2];
            wires[0] = const_int(0);
            types[0] = opfn->params[0].type;
            if (opfn->params[1].type.is_ref) {
                wires[1] = w;
                types[1] = opfn->params[1].type;
                types[1].is_ref = 0;
                types[1].ref_kind = 0;
                types[1].ptr++;
            } else {
                cpp_die(e->line, "stream operator<< taking the value by copy is not supported yet");
            }
            if (opfn->defined && opfn->core >= 0 && !opfn->defaulted)
                emit_call(OP_CORE_CALL, opfn->core, &opfn->ret, wires, types, 2, 2, false, e->line);
            else {
                int ext = extern_for_function(opfn);
                emit_call(OP_EXTERN_CALL, ext, &opfn->ret, wires, types, 2,
                          opfn->nparams, opfn->variadic, e->line);
            }
            return;
        }
    }
    if (!fmt) cpp_die(e->line, "stream output of this type is not supported yet");
    uint16_t fw = convert_wire(w, &t, &promoted, e->line);
    /* a string literal prints through %s with the pointer itself */
    if (promoted.ptr > 0 && promoted.base == TY_I8) fw = w;
    uint16_t fmtw = str_addr(fmt, strlen(fmt));
    uint16_t aws[2] = {fmtw, fw};
    CppType ats[2];
    ats[0] = cpp_type_scalar(TY_I8);
    ats[0].ptr = 1;
    ats[1] = promoted;
    io_printf(aws, ats, 2, e->line);
}

static const char *io_format_for(const CppType *t, bool is_input, CppType *promoted) {
    (void)is_input;
    if (t->struct_id >= 0 && t->ptr == 0) return NULL;
    if (t->ptr > 0) {
        if (t->base == TY_I8 || t->base == TY_U8) {
            *promoted = *t;
            return "%s";
        }
        if (t->base == TY_VOID) {
            *promoted = *t;
            return "%p";
        }
        *promoted = *t;
        return "%p";
    }
    switch (t->base) {
    case TY_BOOL:
        *promoted = cpp_type_scalar(TY_I32);
        return "%d";
    case TY_I8:
        *promoted = cpp_type_scalar(TY_I32);
        return "%c";
    case TY_I16: case TY_I32:
        *promoted = cpp_type_scalar(TY_I32);
        return "%d";
    case TY_I64:
        *promoted = *t;
        return "%lld";
    case TY_U8:
        *promoted = cpp_type_scalar(TY_I32);
        return "%c";
    case TY_U16: case TY_U32:
        *promoted = cpp_type_scalar(TY_U32);
        return "%u";
    case TY_U64:
        *promoted = *t;
        return "%llu";
    case TY_F32: case TY_F64:
        *promoted = cpp_type_scalar(TY_F64);
        return "%g";
    default:
        return NULL;
    }
}

static void scan_operand(CppExpr *e) {
    {
        int saved_noemit0 = noemit;
        noemit++;
        CppValue pv0 = lower_expr(e);
        noemit = saved_noemit0;
        if (type_is_string(&pv0.type)) {
            CppValue lv0 = lower_lvalue(e);
            CppType chart = str_elem_type();
            CppType u64t = cpp_type_scalar(TY_U64);
            uint16_t need = node(OP_ADD, FLAG_PURE, 0, vec_load_cap(lv0.addr), const_int(64), 0);
            vec_reserve(lv0.addr, &chart, need, e->line);
            uint16_t fmtw = str_addr("%s", 2);
            uint16_t aws[2] = {fmtw, vec_load_data(lv0.addr, &chart)};
            CppType ats[2];
            ats[0] = cpp_type_scalar(TY_I8);
            ats[0].ptr = 1;
            ats[1] = ats[0];
            emit_extern_call("scanf", aws, ats, 2, e->line);
            uint16_t one[1] = {vec_load_data(lv0.addr, &chart)};
            CppType at1[1] = {ats[0]};
            uint16_t len = emit_extern_call("strlen", one, at1, 1, e->line);
            vec_set_size(lv0.addr, convert_wire(len, &u64t, &u64t, e->line));
            return;
        }
    }
    {
        int saved_noemit = noemit;
        noemit++;
        CppValue pv = lower_expr(e);
        noemit = saved_noemit;
        if (type_is_class(&pv.type)) {
            CppType argt2[2];
            argt2[0] = cpp_type_scalar(TY_VOID);
            argt2[0].ptr = 1;
            argt2[1] = pv.type;
            CppFunction *opfn = find_operator_free("operator>>", argt2, 2);
            if (!opfn || opfn->nparams < 2)
                cpp_die(e->line, "no viable operator>> for this type");
            CppValue lv0 = lower_lvalue(e);
            uint16_t wires[2];
            CppType types[2];
            wires[0] = const_int(0);
            types[0] = opfn->params[0].type;
            wires[1] = lv0.addr;
            types[1] = opfn->params[1].type;
            if (types[1].is_ref) {
                types[1].is_ref = 0;
                types[1].ref_kind = 0;
                types[1].ptr++;
            } else {
                cpp_die(e->line, "stream operator>> must take the value by reference");
            }
            if (opfn->defined && opfn->core >= 0 && !opfn->defaulted)
                emit_call(OP_CORE_CALL, opfn->core, &opfn->ret, wires, types, 2, 2, false, e->line);
            else {
                int ext = extern_for_function(opfn);
                emit_call(OP_EXTERN_CALL, ext, &opfn->ret, wires, types, 2,
                          opfn->nparams, opfn->variadic, e->line);
            }
            return;
        }
    }
    CppValue lv = lower_lvalue(e);
    CppType t = lv.type;
    CppType promoted;
    const char *fmt;
    uint16_t arg;
    if (t.ptr > 0 && t.base == TY_I8) {
        /* char* target: scanf needs the pointer value */
        fmt = "%s";
        promoted = t;
        arg = load_at(lv.addr, &t, 0);
        uint16_t fmtw = str_addr(fmt, 2);
        uint16_t aws[2] = {fmtw, arg};
        CppType ats[2];
        ats[0] = cpp_type_scalar(TY_I8);
        ats[0].ptr = 1;
        ats[1] = promoted;
        emit_extern_call("scanf", aws, ats, 2, e->line);
        return;
    }
    if (t.ndims > 0 && t.base == TY_I8) {
        fmt = "%s";
        arg = lv.addr;
    } else if (t.base == TY_I8 || t.base == TY_U8) {
        /* char extraction reads one character (cin >> c semantics) */
        fmt = "%c";
        arg = lv.addr;
    } else {
        fmt = io_format_for(&t, true, &promoted);
        if (!fmt) cpp_die(e->line, "stream input of this type is not supported yet");
        if (t.base == TY_F32) fmt = "%f";
        else if (t.base == TY_F64) fmt = "%lf";
        arg = lv.addr;
    }
    uint16_t fmtw = str_addr(fmt, strlen(fmt));
    uint16_t aws[2] = {fmtw, arg};
    CppType ats[2];
    ats[0] = cpp_type_scalar(TY_I8);
    ats[0].ptr = 1;
    ats[1] = cpp_type_scalar(TY_I8);
    ats[1].ptr = 1;
    emit_extern_call("scanf", aws, ats, 2, e->line);
}

static bool lower_io_chain(CppExpr *e) {
    if (e->kind != CE_BIN || (e->op != TOP_LSHIFT && e->op != TOP_RSHIFT)) return false;
    bool out = e->op == TOP_LSHIFT;
    /* walk to the stream head */
    CppExpr *head = e;
    while (head->kind == CE_BIN && head->op == e->op) head = head->a;
    if (head->kind != CE_IDENT && head->kind != CE_SCOPE_IDENT) return false;
    const char *lname = last_component(head->name);
    bool is_out_stream = !strcmp(lname, "cout") || !strcmp(lname, "cerr") || !strcmp(lname, "clog") ||
                         (cur_stream_param[0] && !strcmp(lname, cur_stream_param));
    bool is_in_stream = !strcmp(lname, "cin") ||
                        (cur_stream_param[0] && !strcmp(lname, cur_stream_param));
    if (out && !is_out_stream) return false;
    if (!out && !is_in_stream) return false;
    /* emit left-to-right */
    CppExpr *chain[128];
    int n = 0;
    CppExpr *c = e;
    while (c->kind == CE_BIN && c->op == e->op) {
        if (n >= 128) cpp_die(e->line, "iostream chain too long");
        chain[n++] = c->b;
        c = c->a;
    }
    {
        uint16_t saved_redir9 = io_redir_buf;
        bool saved_active9 = io_redir_active;
        io_redir_buf = WIRE_NONE;
        io_redir_active = false;
        if (out && noemit == 0 &&
            (!strcmp(lname, "cout") || !strcmp(lname, "cerr") || !strcmp(lname, "clog"))) {
            uint16_t slot9 = io_rdbuf_slot_addr(lname, e->line);
            CppType pt9 = cpp_type_scalar(TY_VOID);
            pt9.ptr = 1;
            uint16_t cur9 = load_at(slot9, &pt9, 0);
            uint16_t def9 = io_default_buf_addr(e->line);
            uint16_t eq0 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, cur9, const_int(0), 0);
            uint16_t eqd = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, cur9, def9, 0);
            uint16_t isdef9 = node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, eq0, eqd, 0);
            io_redir_buf = node3(OP_MUX, FLAG_PURE, 0, const_int(0), cur9, isdef9, 0);
            io_redir_active = true;
        }
        for (int i = n - 1; i >= 0; i--) {
            if (out) print_operand(chain[i]);
            else scan_operand(chain[i]);
        }
        io_redir_buf = saved_redir9;
        io_redir_active = saved_active9;
    }
    return true;
}

static CppFunction *find_method_own(int sid, const char *mname, CppType *argt, int nargs) {
    if (sid < 0) return NULL;
    CppStruct *s = &TU->structs[sid];
    CppFunction *best = NULL;
    int best_score = 1 << 28;
    /* instantiated class names carry <args>: ctor lookups by the
     * instantiated name should match the plain template name */
    char plain_name[256];
    snprintf(plain_name, sizeof(plain_name), "%s", mname);
    {
        char *lt = strchr(plain_name, '<');
        if (lt) *lt = '\0';
    }
    for (int i = 0; i < s->nmethods; i++) {
        CppFunction *fn = &TU->fns[s->method_ids[i]];
        if (strcmp(fn->name, mname) && strcmp(fn->name, plain_name)) continue;
        int poff9 = fn->is_static_member ? 0 : 1; /* skip this (non-static) */
        int explicit_params = fn->nparams - poff9;
        int min_args = explicit_params;
        while (min_args > 0 && fn->params[min_args - 1 + poff9].deflt) min_args--;
        if (nargs >= 0 && !fn->variadic && (nargs < min_args || nargs > explicit_params)) continue;
        int score = 0;
        if (argt) {
            for (int a = 0; a < nargs && a < explicit_params; a++)
                score += arg_type_score(&fn->params[a + poff9].type, &argt[a]);
        }
        if (score < best_score ||
            (score == best_score && best && best->is_inherited_ctor &&
             !fn->is_inherited_ctor)) {
            best_score = score;
            best = fn;
        }
    }
    return best;
}

/* ---- inheritance-aware lookup ---- */
static CppFunction *cur_fn;
static CppFunction *find_method_own(int sid, const char *mname, CppType *argt, int nargs);

static int base_offset_to(int sid, int owner, int depth) {
    if (sid == owner) return 0;
    if (sid < 0 || depth > 8) return -1;
    CppStruct *s = &TU->structs[sid];
    for (int i = 0; i < s->nbases; i++) {
        int bid = s->bases[i].struct_id;
        if (bid == owner) return (int)s->bases[i].offset;
        int sub = base_offset_to(bid, owner, depth + 1);
        if (sub >= 0) return (int)s->bases[i].offset + sub;
    }
    return -1;
}

static CppFunction *find_method_full(int sid, const char *mname, CppType *argt,
                                     int nargs, int depth, int *owner_out) {
    if (sid < 0 || depth > 8) return NULL;
    CppFunction *fn = find_method_own(sid, mname, argt, nargs);
    if (fn) {
        if (owner_out) *owner_out = sid;
        return fn;
    }
    CppStruct *s = &TU->structs[sid];
    for (int i = 0; i < s->nbases; i++) {
        CppFunction *r = find_method_full(s->bases[i].struct_id, mname, argt, nargs,
                                          depth + 1, owner_out);
        if (r) return r;
    }
    /* static member functions are not cloned per instantiation;
     * fall back to the prototype's own static (e.g. engine min/max) */
    if (s->tpl_template >= 0 && s->tpl_template < TU->ntemplate) {
        int proto9 = TU->templates[s->tpl_template].proto_struct;
        if (proto9 >= 0 && proto9 != sid) {
            CppFunction *pf9 = find_method_own(proto9, mname, argt, nargs);
            if (pf9 && pf9->is_static_member) {
                if (owner_out) *owner_out = proto9;
                return pf9;
            }
        }
    }
    return NULL;
}

static bool struct_derives_from(int sid, int ancestor, int depth) {
    if (sid < 0 || depth > 8) return false;
    CppStruct *s = &TU->structs[sid];
    for (int i = 0; i < s->nbases; i++) {
        int bid = s->bases[i].struct_id;
        if (bid == ancestor) return true;
        if (struct_derives_from(bid, ancestor, depth + 1)) return true;
    }
    return false;
}

static bool access_allowed(int owner, uint8_t access) {
    if (access == CPP_ACC_PUBLIC || owner < 0) return true;
    if (cur_fn) {
        CppStruct *os = &TU->structs[owner];
        for (int i = 0; i < os->nfriends; i++) {
            if (!strcmp(os->friends[i], cur_fn->name)) return true;
            if (cur_this_struct >= 0 &&
                !strcmp(os->friends[i], TU->structs[cur_this_struct].name)) return true;
        }
    }
    if (cur_this_struct == owner) return true;
    if (access == CPP_ACC_PROTECTED && cur_this_struct >= 0 &&
        struct_derives_from(cur_this_struct, owner, 0)) return true;
    return false;
}

static void access_die(int line, const char *name, int owner, uint8_t access) {
    cpp_die(line, "'%s' is %s in '%s'", name,
            access == CPP_ACC_PRIVATE ? "private" : "protected",
            owner >= 0 ? TU->structs[owner].name : "?");
}

static CppField *lookup_field(int sid, const char *name, int *owner_out,
                              uint32_t *off_out, int depth) {
    if (sid < 0 || depth > 8) return NULL;
    CppStruct *s = &TU->structs[sid];
    for (int i = 0; i < s->nfields; i++) {
        if (!s->fields[i].inherited && !strcmp(s->fields[i].name, name)) {
            if (owner_out) *owner_out = sid;
            if (off_out) *off_out = s->fields[i].offset;
            return &s->fields[i];
        }
    }
    for (int bi = 0; bi < s->nbases; bi++) {
        uint32_t sub = 0;
        CppField *f = lookup_field(s->bases[bi].struct_id, name, owner_out, &sub, depth + 1);
        if (f) {
            if (off_out) *off_out = s->bases[bi].offset + sub;
            return f;
        }
    }
    for (int i = 0; i < s->nfields; i++) {
        if (!strcmp(s->fields[i].name, name)) {
            if (owner_out) *owner_out = sid;
            if (off_out) *off_out = s->fields[i].offset;
            return &s->fields[i];
        }
    }
    return NULL;
}

static uint16_t adjust_this(uint16_t addr, int sid, int owner) {
    if (owner < 0 || owner == sid) return addr;
    int off = base_offset_to(sid, owner, 0);
    return off > 0 ? add_off(addr, off) : addr;
}


/* ---- RAII: destructor calls at scope exit ---- */
static bool struct_has_dtor(int sid, int depth) {
    if (sid < 0 || depth > 8) return false;
    CppStruct *s = &TU->structs[sid];
    if (s->is_shared_ptr || s->is_unique_ptr || s->is_weak_ptr) return true;
    if (s->is_function_builtin || s->is_packaged_task) return true;
    if (s->dtor_fn >= 0 && TU->fns[s->dtor_fn].defined) return true;
    for (int i = 0; i < s->nbases; i++)
        if (struct_has_dtor(s->bases[i].struct_id, depth + 1)) return true;
    for (int i = 0; i < s->nfields; i++)
        if (s->fields[i].type.struct_id >= 0 && s->fields[i].type.ptr == 0 &&
            s->fields[i].type.ndims == 0 &&
            struct_has_dtor(s->fields[i].type.struct_id, depth + 1)) return true;
    return false;
}

static void emit_dtor_chain(int sid, uint16_t addr, int line, int depth) {
    if (sid < 0 || sid >= TU->nstruct || depth > 8) return;
    CppStruct *s = &TU->structs[sid];
    if (s->is_function_builtin || s->is_bind_builtin) {
        emit_function_destroy(addr, line);
        return;
    }
    if (s->is_packaged_task) {
        emit_function_destroy(addr, line);
        if (s->nfields > 1 && s->fields[1].type.struct_id >= 0 &&
            struct_has_dtor(s->fields[1].type.struct_id, 0))
            emit_dtor_chain(s->fields[1].type.struct_id, add_off(addr, 48), line, depth + 1);
        return;
    }
    if (s->is_shared_ptr) {
        CppType tt = cpp_type_scalar(TY_VOID);
        tt.struct_id = sid;
        tt.template_param = -1;
        sp_decref_shared_addr(addr, &tt, line);
        return;
    }
    if (s->is_unique_ptr) {
        CppType tt = cpp_type_scalar(TY_VOID);
        tt.struct_id = sid;
        tt.template_param = -1;
        sp_destroy_unique_addr(addr, &tt, line);
        return;
    }
    if (s->is_weak_ptr) {
        CppType tt = cpp_type_scalar(TY_VOID);
        tt.struct_id = sid;
        tt.template_param = -1;
        sp_decref_weak_addr(addr, &tt, line);
        return;
    }
    if (s->dtor_fn >= 0 && TU->fns[s->dtor_fn].defined) {
        /* the dtor body self-chains members/bases at its end (see
         * lower_function), so emit only the call itself */
        CppFunction *dfn = &TU->fns[s->dtor_fn];
        (void)call_method_fn(dfn, addr, NULL, 0, line);
        return;
    }
    s = &TU->structs[sid];
    for (int i = s->nfields - 1; i >= 0; i--) {
        CppField *f = &s->fields[i];
        if (f->type.struct_id >= 0 && f->type.ptr == 0 && f->type.ndims == 0 &&
            struct_has_dtor(f->type.struct_id, 0)) {
            emit_dtor_chain(f->type.struct_id, add_off(addr, (int32_t)f->offset),
                            line, depth + 1);
        }
    }
    for (int i = s->nbases - 1; i >= 0; i--) {
        int bid = s->bases[i].struct_id;
        if (struct_has_dtor(bid, 0)) {
            uint16_t baddr = adjust_this(addr, sid, bid);
            emit_set_vptr(bid, baddr, line);
            emit_dtor_chain(bid, baddr, line, depth + 1);
        }
    }
}

static void emit_dtor_for_var(CppVar *v, int line) {
    if (v->type.is_ref || v->type.is_member_ptr) return;
    if (v->type.ndims > 0) {
        CppType et = elem_type(&v->type);
        if (et.struct_id < 0 || et.ptr > 0) return;
        if (!struct_has_dtor(et.struct_id, 0)) return;
        uint32_t esz = cpp_type_size(&et);
        uint32_t total = cpp_type_size(&v->type);
        if (esz == 0) return;
        uint32_t count = total / esz;
        for (uint32_t i = count; i-- > 0;)
            emit_dtor_chain(et.struct_id,
                            add_off(stack_addr(v->off), (int32_t)(i * esz)), line, 0);
        return;
    }
    if (v->type.struct_id < 0 || v->type.ptr > 0) return;
    if (!struct_has_dtor(v->type.struct_id, 0)) return;
    emit_dtor_chain(v->type.struct_id, stack_addr(v->off), line, 0);
}

static void emit_dtors_from(int var_floor, int line) {
    for (int i = nvars - 1; i >= var_floor; i--)
        emit_dtor_for_var(&vars[i], line);
}

static CppFunction *find_method(int sid, const char *mname, CppType *argt, int nargs) {
    return find_method_full(sid, mname, argt, nargs, 0, NULL);
}


/* ---- struct-by-value ABI (internal convention) ----
 * Returns: hidden first parameter is a pointer to caller storage the
 * callee copies its result into. Parameters: caller passes a pointer
 * to a copy; callee copies in. Only for cores defined in this TU. */
static bool ret_by_value_struct(const CppFunction *fn) {
    return fn->ret.struct_id >= 0 && fn->ret.ptr == 0 && fn->ret.ndims == 0 &&
           !fn->ret.is_ref;
}

static bool param_by_value_struct(const CppType *t) {
    return t->struct_id >= 0 && t->ptr == 0 && t->ndims == 0 && !t->is_ref;
}

static uint16_t copy_arg_addr(const CppType *param, CppExpr *arg, int line) {
    CppType rt = *param;
    rt.is_ref = 0;
    rt.ref_kind = 0;
    uint32_t sz = cpp_type_size(&rt);
    /* converting constructor for a different struct type */
    if (rt.struct_id >= 0 && rt.ptr == 0 && rt.ndims == 0 && arg->kind != CE_INITLIST) {
        noemit++;
        CppValue pv0 = lower_expr(arg);
        noemit--;
        if (pv0.type.struct_id >= 0 && pv0.type.struct_id != rt.struct_id &&
            pv0.type.ptr == 0) {
            CppType at1 = pv0.type;
            CppFunction *ctor = resolve_ctor(rt.struct_id, &at1, 1, &arg, line);
            if (ctor) {
                uint32_t off = stack_alloc(sz ? sz : 8, cpp_type_align(&rt));
                uint16_t addr = stack_addr(off);
                zero_fill(addr, sz, line);
                CppExpr *one[1] = {arg};
                (void)call_method_fn(ctor, addr, one, 1, line);
                return addr;
            }
        }
    }
    if (sz == 0) sz = 8;
    uint32_t off = stack_alloc(sz, cpp_type_align(&rt));
    uint16_t addr = stack_addr(off);
    if (arg->kind == CE_INITLIST) {
        zero_fill(addr, sz, line);
        if (rt.struct_id >= 0 && TU->structs[rt.struct_id].is_initializer_list)
            materialize_initializer_list(addr, rt.struct_id, arg, line);
        else
            store_init(addr, &rt, arg, line);
        /* fresh temp + copy: reusing the store-base wire as the call
         * argument misallocates in PnR (arg never reaches its register) */
        {
            uint32_t off2 = stack_alloc(sz, cpp_type_align(&rt));
            uint16_t addr2 = stack_addr(off2);
            node(OP_MEM_BLOCK, 0, 0, addr2, addr, (int32_t)sz);
            uint32_t poff = stack_alloc(8, 8);
            CppType vpt = cpp_type_scalar(TY_VOID);
            vpt.ptr = 1;
            store_at(stack_addr(poff), &vpt, 0, addr2);
            return load_at(stack_addr(poff), &vpt, 0);
        }
    }
    CppValue v = lower_expr(arg);
    if (rt.struct_id >= 0 && rt.ptr == 0 && rt.ndims == 0 && v.type.struct_id < 0 &&
        !TU->structs[rt.struct_id].is_string && sz <= 8) {
        /* scalar/enum passed to a small struct-by-value parameter
         * (e.g. syntax_option_type): store the scalar bits */
        CppType st9 = v.type;
        if (st9.ptr > 0) st9.ptr = 0;
        store_at(addr, &st9, 0, convert_wire(rvalue_of(v), &v.type, &st9, line));
        {
            uint32_t off2 = stack_alloc(sz, cpp_type_align(&rt));
            uint16_t addr2 = stack_addr(off2);
            node(OP_MEM_BLOCK, 0, 0, addr2, addr, (int32_t)sz);
            uint32_t poff = stack_alloc(8, 8);
            CppType vpt = cpp_type_scalar(TY_VOID);
            vpt.ptr = 1;
            store_at(stack_addr(poff), &vpt, 0, addr2);
            return load_at(stack_addr(poff), &vpt, 0);
        }
    }
    if (rt.struct_id >= 0 && rt.ptr == 0 && rt.ndims == 0 &&
        TU->structs[rt.struct_id].is_string &&
        ((v.type.ptr > 0 && v.type.base == TY_I8) || v.type.ndims > 0)) {
        /* by-value std::string parameter from a C string: construct
         * the string in the temp instead of block-copying the literal */
        zero_fill(addr, sz, line);
        str_assign_cstr(addr, rvalue_of(v), line);
    } else if (rt.struct_id >= 0 && rt.ptr == 0 && rt.ndims == 0) {
        uint16_t src = v.lvalue ? v.addr : v.wire;
        node(OP_MEM_BLOCK, 0, 0, addr, src, (int32_t)sz);
    } else if (rt.ndims == 0) {
        store_at(addr, &rt, 0, convert_wire(rvalue_of(v), &v.type, &rt, line));
    } else {
        store_init(addr, &rt, arg, line);
    }
    /* fresh temp + copy: reusing the store-base wire as the call
     * argument misallocates in PnR (arg never reaches its register) */
    {
        uint32_t off2 = stack_alloc(sz, cpp_type_align(&rt));
        uint16_t addr2 = stack_addr(off2);
        node(OP_MEM_BLOCK, 0, 0, addr2, addr, (int32_t)sz);
        /* a by-value copy owns its nested smart pointers: incref them
         * (or, for std::move, transfer and zero the source) so the
         * parameter destructor does not decref the caller's share */
        if (sp_rhs_is_move(arg) && arg->nargs == 1) {
            CppValue sv9 = lower_expr(arg->args[0]);
            uint16_t ssrc9 = sv9.lvalue ? sv9.addr : sv9.wire;
            deep_smart_zero(&rt, ssrc9, 0);
        } else {
            deep_smart_incref(&rt, addr2, line, 0);
        }
        uint32_t poff = stack_alloc(8, 8);
        CppType vpt = cpp_type_scalar(TY_VOID);
        vpt.ptr = 1;
        store_at(stack_addr(poff), &vpt, 0, addr2);
        return load_at(stack_addr(poff), &vpt, 0);
    }
}

static bool fn_has_va_hidden(const CppFunction *fn) {
    return fn->variadic && fn->defined && !fn->defaulted;
}

typedef struct { uint16_t wire; CppType type; } VaTail;

static void build_va_areas(VaTail *tails, int ntails, int line,
                           uint16_t *gp_out, uint16_t *fp_out) {
    CppType u64t = cpp_type_scalar(TY_U64);
    CppType f64t = cpp_type_scalar(TY_F64);
    int ngp = 0, nfp = 0;
    for (int i = 0; i < ntails; i++) {
        CppType pt = tails[i].type;
        if (type_is_float(&pt)) nfp++;
        else ngp++;
    }
    uint32_t gp_off = stack_alloc((uint32_t)(ngp > 0 ? ngp : 1) * 8, 8);
    uint32_t fp_off = stack_alloc((uint32_t)(nfp > 0 ? nfp : 1) * 8, 8);
    uint16_t gp_area = stack_addr(gp_off);
    uint16_t fp_area = stack_addr(fp_off);
    int gi = 0, fi = 0;
    for (int i = 0; i < ntails; i++) {
        CppType pt = tails[i].type;
        uint16_t w = tails[i].wire;
        if (type_is_float(&pt)) {
            store_at(add_off(fp_area, fi * 8), &f64t, 0,
                     convert_wire(w, &pt, &f64t, line));
            fi++;
        } else {
            store_at(add_off(gp_area, gi * 8), &u64t, 0,
                     convert_wire(w, &pt, &u64t, line));
            gi++;
        }
    }
    *gp_out = gp_area;
    *fp_out = fp_area;
}

static uint16_t call_method_fn_sid(CppFunction *fn, uint16_t this_addr,
                                   CppExpr **args, int nargs, int line, int static_sid) {
    uint16_t wires[128];
    CppType types[128];
    int nw = 0;
    uint16_t out_addr = WIRE_NONE;
    if (ret_by_value_struct(fn)) {
        uint32_t sz = cpp_type_size(&fn->ret);
        uint32_t ooff = stack_alloc(sz, cpp_type_align(&fn->ret));
        out_addr = stack_addr(ooff);
        wires[nw] = out_addr;
        types[nw] = cpp_type_scalar(TY_VOID);
        types[nw].ptr = 1;
        nw++;
    }
    wires[nw] = this_addr;
    types[nw] = fn->params[0].type;
    nw++;
    for (int i = 1; i < fn->nparams; i++) {
        CppParam *p = &fn->params[i];
        int ai = i - 1;
        if (ai < nargs) {
            if (p->type.is_ref) {
                wires[nw] = ref_arg_addr(&p->type, args[ai], line);
                types[nw] = p->type;
                types[nw].is_ref = 0;
                types[nw].ptr++;
            } else if (param_by_value_struct(&p->type)) {
                wires[nw] = copy_arg_addr(&p->type, args[ai], line);
                types[nw] = p->type;
                types[nw].ptr = 1;
            } else if (p->type.ndims > 0) {
                CppValue lv = lower_lvalue(args[ai]);
                wires[nw] = lv.addr;
                types[nw] = decay_type(&p->type);
            } else {
                CppValue v = lower_expr(args[ai]);
                CppType pt = p->type;
                uint16_t w = rvalue_of(v);
                if (pt.ptr == 0 && pt.ndims == 0)
                    w = convert_wire(w, &v.type, &pt, line);
                wires[nw] = w;
                types[nw] = pt;
            }
        } else if (p->deflt) {
            CppValue v = lower_expr(p->deflt);
            wires[nw] = convert_wire(rvalue_of(v), &v.type, &p->type, line);
            types[nw] = p->type;
        } else {
            wires[nw] = const_int(0);
            types[nw] = p->type;
        }
        nw++;
    }
    {
        VaTail tails[128];
        int ntails = 0;
        bool vah = fn_has_va_hidden(fn);
        for (int i = fn->nparams - 1; i < nargs; i++) {
            if (vah) {
                CppValue v = lower_expr(args[i]);
                uint16_t tw = v.lvalue ? v.addr : v.wire;
                if (v.type.struct_id >= 0 && v.type.ptr == 0 && v.type.ndims == 0 && !v.lvalue) tw = v.wire;
                tails[ntails].wire = tw;
                tails[ntails].type = v.type;
                ntails++;
            } else {
                CppValue v = lower_expr(args[i]);
                wires[nw] = rvalue_of(v);
                types[nw] = v.type;
                nw++;
            }
        }
        if (vah) {
            uint16_t gpa, fpa;
            build_va_areas(tails, ntails, line, &gpa, &fpa);
            CppType vpt = cpp_type_scalar(TY_VOID);
            vpt.ptr = 1;
            wires[nw] = gpa; types[nw] = vpt; nw++;
            wires[nw] = fpa; types[nw] = vpt; nw++;
        }
    }
    CppType ret = fn->ret;
    if (fn->is_ctor) ret = cpp_type_scalar(TY_VOID);
    /* virtual dispatch: load the slot from the object's vtable */
    if (noemit == 0 && !fn->defaulted && virt_dispatch_ok(fn, static_sid)) {
        int slot = virtual_slot_of(fn);
        CppType pt2 = cpp_type_scalar(TY_VOID);
        pt2.ptr = 1;
        int voff = vptr_field_offset(fn->this_struct);
        uint16_t vt = load_at(add_off(this_addr, voff), &pt2, 0);
        uint16_t fnw = load_at(vt, &pt2, slot * 8);
        uint8_t gp = 0, fp = 0;
        for (int i = 0; i < nw; i++) {
            uint8_t fl = 0;
            uint8_t rg;
            if (type_is_float(&types[i])) {
                fl = FLAG_FLOAT | (types[i].base == TY_F32 ? FLAG_F32 : 0);
                rg = fp++;
            } else {
                rg = gp++;
            }
            node(OP_ARG, fl, rg, wires[i], WIRE_NONE,
                 (int32_t)cpp_type_size(&types[i]));
        }
        CppType rt2 = ret;
        if (ret_by_value_struct(fn)) rt2 = cpp_type_scalar(TY_VOID);
        uint8_t rflags = type_is_float(&rt2) ? FLAG_FLOAT : 0;
        if (rt2.base == TY_F32 && type_is_float(&rt2)) rflags |= FLAG_F32;
        int ret_id = (rt2.base == TY_VOID && rt2.ptr == 0 && !rt2.is_ref)
                         ? 0
                         : type_is_float(&rt2) ? (rt2.base == TY_F32 ? 3 : 2) : 1;
        uint16_t cw = node(OP_CALL_IND, rflags, (uint8_t)nw, fnw, WIRE_NONE, ret_id);
        g_cf.nodes[cw].next = 0;
        if (core) core->has_calls = true;
        return out_addr != WIRE_NONE ? out_addr : cw;
    }
    if (fn->defined && fn->core >= 0 && !fn->defaulted) {
        CppType rt = ret;
        if (ret_by_value_struct(fn)) rt = cpp_type_scalar(TY_VOID);
        uint16_t cw = emit_call(OP_CORE_CALL, fn->core, &rt, wires, types, nw, nw, false, line);
        return out_addr != WIRE_NONE ? out_addr : cw;
    }
    if (fn->defaulted) {
        if (fn->is_ctor) emit_set_vptr(fn->this_struct, this_addr, line);
        if (out_addr != WIRE_NONE) zero_fill(out_addr, cpp_type_size(&ret), line);
        return out_addr != WIRE_NONE ? out_addr : const_int(0);
    }
    int ext = extern_for_function(fn);
    return emit_call(OP_EXTERN_CALL, ext, &ret, wires, types, nw, fn->nparams, fn->variadic, line);
}

static uint16_t call_method_fn(CppFunction *fn, uint16_t this_addr,
                               CppExpr **args, int nargs, int line) {
    return call_method_fn_sid(fn, this_addr, args, nargs, line, -1);
}

static CppValue wrap_call_result(CppFunction *fn, uint16_t w, int line) {
    (void)line;
    CppType ret = fn->ret;
    if (ret.is_ref) {
        /* referred type as written: for `int*&` the result is an
         * lvalue of type int* (stripping the written pointer would
         * truncate the loaded value to int) */
        CppType lt = ret;
        lt.is_ref = 0;
        lt.ref_kind = 0;
        return make_lvalue(w, lt);
    }
    if (ret.struct_id >= 0 && ret.ptr == 0 && ret.ndims == 0)
        return make_value(w, ret); /* w is the caller's out-slot address */
    return make_value(w, ret);
}

/* ---- builtin std::vector<T> ---- */
static bool type_is_vector(const CppType *t) {
    return t->struct_id >= 0 && t->ptr == 0 && t->ndims == 0 &&
           TU->structs[t->struct_id].is_vector;
}

static CppType vec_data_type(const CppType *elem) {
    CppType t = *elem;
    t.is_ref = 0;
    t.ndims = 0;
    t.ptr++;
    return t;
}

static uint16_t vec_field_load(uint16_t addr, int32_t off, const CppType *t) {
    return load_at(addr, t, off);
}

static void vec_field_store(uint16_t addr, int32_t off, const CppType *t, uint16_t val) {
    store_at(addr, t, off, val);
}

static uint16_t vec_load_data(uint16_t addr, const CppType *elem) {
    CppType dt = vec_data_type(elem);
    return vec_field_load(addr, 0, &dt);
}

static uint16_t vec_load_size(uint16_t addr) {
    CppType t = cpp_type_scalar(TY_U64);
    return vec_field_load(addr, 8, &t);
}

static uint16_t vec_load_cap(uint16_t addr) {
    CppType t = cpp_type_scalar(TY_U64);
    return vec_field_load(addr, 16, &t);
}

static void vec_set_size(uint16_t addr, uint16_t v) {
    CppType t = cpp_type_scalar(TY_U64);
    vec_field_store(addr, 8, &t, v);
}

static void vec_set_cap(uint16_t addr, uint16_t v) {
    CppType t = cpp_type_scalar(TY_U64);
    vec_field_store(addr, 16, &t, v);
}

static void vec_set_data(uint16_t addr, const CppType *elem, uint16_t v) {
    CppType dt = vec_data_type(elem);
    vec_field_store(addr, 0, &dt, v);
}

static void vec_reserve(uint16_t addr, const CppType *elem, uint16_t need, int line) {
    uint16_t cap = vec_load_cap(addr);
    uint32_t done = cf_new_label(line);
    uint16_t ge = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HS, cap, need, 0);
    node(OP_BRNZ, 0, 0, ge, WIRE_NONE, (int32_t)done);
    /* nc = max(max(cap * 2, 4), need), computed branchlessly with MUXes
     * (no flop temp with conditional writes across forward labels) */
    uint16_t dbl = node(OP_ADD, FLAG_PURE, 0, cap, cap, 0);
    uint16_t lt4 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, dbl, const_int(4), 0);
    uint16_t nc = node3(OP_MUX, FLAG_PURE, 0, const_int(4), dbl, lt4, 0);
    uint16_t ltneed = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, nc, need, 0);
    nc = node3(OP_MUX, FLAG_PURE, 0, need, nc, ltneed, 0);
    uint16_t bytes = node(OP_MUL, FLAG_PURE, 0, nc, const_int((int64_t)cpp_type_size(elem)), 0);
    uint16_t aws[2] = {vec_load_data(addr, elem), bytes};
    CppType ats[2] = {cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_U64)};
    ats[0].ptr = 1;
    uint16_t nd = emit_extern_call("realloc", aws, ats, 2, line);
    vec_set_data(addr, elem, nd);
    vec_set_cap(addr, nc);
    emit_label(done);
}

static void vec_store_elem(uint16_t addr, const CppType *elem, uint16_t idx,
                           CppValue *val, int line) {
    uint16_t data = vec_load_data(addr, elem);
    uint16_t dst = node(OP_ADD, FLAG_PURE, 0, data, scale_index(idx, cpp_type_size(elem)), 0);
    if (elem->struct_id >= 0 && elem->ptr == 0) {
        uint16_t src = val->lvalue ? val->addr : val->wire;
        node(OP_MEM_BLOCK, 0, 0, dst, src, (int32_t)cpp_type_size(elem));
        return;
    }
    uint16_t w = convert_wire(rvalue_of(*val), &val->type, elem, line);
    store_at(dst, elem, 0, w);
}

static void vec_push_back(uint16_t addr, const CppType *elem, CppValue *val, int line) {
    uint16_t sz = vec_load_size(addr);
    uint16_t need = node(OP_ADD, FLAG_PURE, 0, sz, const_int(1), 0);
    vec_reserve(addr, elem, need, line);
    vec_store_elem(addr, elem, sz, val, line);
    vec_set_size(addr, need);
}

static void vec_copy_assign(uint16_t dst_addr, uint16_t src_addr,
                            const CppType *elem, int line) {
    uint16_t sz = vec_load_size(src_addr);
    uint32_t done_all = cf_new_label(line);
    uint16_t selfeq = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, dst_addr, src_addr, 0);
    node(OP_BRNZ, 0, 0, selfeq, WIRE_NONE, (int32_t)done_all);
    /* reuse the existing buffer when capacity suffices (keeps raw
     * iterators into it valid, like libstdc++ copy assignment) */
    uint16_t fits = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HS,
                         vec_load_cap(dst_addr), sz, 0);
    uint32_t have_cap = cf_new_label(line);
    node(OP_BRNZ, 0, 0, fits, WIRE_NONE, (int32_t)have_cap);
    {
        uint16_t aws[1] = {vec_load_data(dst_addr, elem)};
        CppType ats[1];
        ats[0] = cpp_type_scalar(TY_VOID);
        ats[0].ptr = 1;
        emit_extern_call("free", ats[0].ptr ? aws : aws, ats, 1, line);
    }
    vec_set_data(dst_addr, elem, const_int(0));
    vec_set_size(dst_addr, const_int(0));
    vec_set_cap(dst_addr, const_int(0));
    vec_reserve(dst_addr, elem, sz, line);
    emit_label(have_cap);
    uint16_t nz = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, sz, const_int(0), 0);
    uint32_t done = cf_new_label(line);
    node(OP_BRZ, 0, 0, nz, WIRE_NONE, (int32_t)done);
    uint16_t bytes = node(OP_MUL, FLAG_PURE, 0, sz, const_int((int64_t)cpp_type_size(elem)), 0);
    uint16_t maws[3] = {vec_load_data(dst_addr, elem), vec_load_data(src_addr, elem), bytes};
    CppType mats[3] = {cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_U64)};
    mats[0].ptr = 1;
    mats[1].ptr = 1;
    emit_extern_call("memcpy", maws, mats, 3, line);
    emit_label(done);
    vec_set_size(dst_addr, sz);
    if (elem->base == TY_I8 && elem->ptr == 0 && elem->struct_id < 0 && elem->ndims == 0) {
        /* string copies stay NUL-terminated */
        uint16_t d2 = vec_load_data(dst_addr, elem);
        uint32_t dn = cf_new_label(line);
        uint16_t isn = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, d2, const_int(0), 0);
        node(OP_BRNZ, 0, 0, isn, WIRE_NONE, (int32_t)dn);
        store_at(node(OP_ADD, FLAG_PURE, 0, d2, sz, 0), elem, 0, const_int(0));
        emit_label(dn);
    }
    emit_label(done_all);
}

/* move assignment for array-backed containers: steal the buffer and
 * leave the source empty (std::valarray semantics) */
static void vec_move_assign(uint16_t dst_addr, uint16_t src_addr,
                            const CppType *elem, int line) {
    uint16_t sdata = vec_load_data(src_addr, elem);
    uint16_t ssize = vec_load_size(src_addr);
    uint16_t scap = vec_load_cap(src_addr);
    uint16_t selfeq = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, dst_addr, src_addr, 0);
    uint32_t done = cf_new_label(line);
    node(OP_BRNZ, 0, 0, selfeq, WIRE_NONE, (int32_t)done);
    {
        uint16_t aws[1] = {vec_load_data(dst_addr, elem)};
        CppType ats[1];
        ats[0] = cpp_type_scalar(TY_VOID);
        ats[0].ptr = 1;
        emit_extern_call("free", aws, ats, 1, line);
    }
    vec_set_data(dst_addr, elem, sdata);
    vec_set_size(dst_addr, ssize);
    vec_set_cap(dst_addr, scap);
    vec_set_data(src_addr, elem, const_int(0));
    vec_set_size(src_addr, const_int(0));
    vec_set_cap(src_addr, const_int(0));
    emit_label(done);
}


/* ---- builtin smart pointers ---- */
static bool type_is_smart_ptr(const CppType *t) {
    return t->struct_id >= 0 && t->ptr == 0 && t->ndims == 0 &&
           (TU->structs[t->struct_id].is_shared_ptr ||
            TU->structs[t->struct_id].is_unique_ptr ||
            TU->structs[t->struct_id].is_weak_ptr);
}

static CppType smart_elem_type(const CppType *t) {
    CppType e = TU->structs[t->struct_id].vec_elem;
    e.ndims = 0;
    e.dims[0] = 0;
    return e;
}

static uint16_t sp_load_ptr_field(uint16_t addr) {
    CppType pt = cpp_type_scalar(TY_VOID);
    pt.ptr = 1;
    return load_at(addr, &pt, 0);
}

static uint16_t sp_load_ctrl(uint16_t addr) {
    CppType pt = cpp_type_scalar(TY_VOID);
    pt.ptr = 1;
    return load_at(add_off(addr, 8), &pt, 0);
}

static void sp_store_ptr_field(uint16_t addr, uint16_t v) {
    CppType pt = cpp_type_scalar(TY_VOID);
    pt.ptr = 1;
    store_at(addr, &pt, 0, v);
}

static void sp_store_ctrl(uint16_t addr, uint16_t v) {
    CppType pt = cpp_type_scalar(TY_VOID);
    pt.ptr = 1;
    store_at(add_off(addr, 8), &pt, 0, v);
}

static void sp_free_ptr(uint16_t p, int line) {
    uint16_t aws[1] = {p};
    CppType ats[1];
    ats[0] = cpp_type_scalar(TY_VOID);
    ats[0].ptr = 1;
    emit_extern_call("free", aws, ats, 1, line);
}

static void sp_destroy_obj(uint16_t obj, const CppType *elem_full, uint16_t countw, int line) {
    if (obj == WIRE_NONE) return;
    CppType elem = *elem_full;
    bool is_array = elem.ndims > 0;
    elem.ndims = 0;
    elem.dims[0] = 0;
    uint32_t done = cf_new_label(line);
    uint16_t isnull = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, obj, const_int(0), 0);
    node(OP_BRNZ, 0, 0, isnull, WIRE_NONE, (int32_t)done);
    if (elem.struct_id >= 0 && struct_has_dtor(elem.struct_id, 0)) {
        if (is_array) {
            uint32_t esz = cpp_type_size(&elem);
            uint32_t idxoff = stack_alloc(8, 8);
            CppType u64z = cpp_type_scalar(TY_U64);
            store_at(stack_addr(idxoff), &u64z, 0, const_int(0));
            uint32_t loop = cf_new_label(line);
            uint32_t exits = cf_new_label(line);
            emit_label(loop);
            uint16_t idx = load_at(stack_addr(idxoff), &u64z, 0);
            uint16_t lt = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, idx, countw, 0);
            node(OP_BRZ, 0, 0, lt, WIRE_NONE, (int32_t)exits);
            emit_dtor_chain(elem.struct_id, add_off(obj, (int32_t)(idx * esz)), line, 0);
            store_at(stack_addr(idxoff), &u64z, 0, node(OP_ADD, FLAG_PURE, 0, idx, const_int(1), 0));
            emit_jump(loop);
            emit_label(exits);
        } else {
            emit_dtor_chain(elem.struct_id, obj, line, 0);
        }
    }
    sp_free_ptr(obj, line);
    emit_label(done);
}

static uint16_t sp_ctrl_new(uint16_t obj, int line) {
    CppType u64z = cpp_type_scalar(TY_U64);
    uint16_t aws[1] = {const_int(24)};
    CppType ats[1] = {u64z};
    uint16_t blk = emit_extern_call("malloc", aws, ats, 1, line);
    store_at(blk, &u64z, 0, const_int(1));
    store_at(add_off(blk, 8), &u64z, 0, const_int(1));
    CppType pt = cpp_type_scalar(TY_VOID);
    pt.ptr = 1;
    store_at(add_off(blk, 16), &pt, 0, obj);
    return blk;
}

static void sp_incref(uint16_t ctrl, int off, int line) {
    (void)line;
    if (ctrl == WIRE_NONE) return;
    CppType u64z = cpp_type_scalar(TY_U64);
    uint32_t done = cf_new_label(line);
    uint16_t isnull = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, ctrl, const_int(0), 0);
    node(OP_BRNZ, 0, 0, isnull, WIRE_NONE, (int32_t)done);
    uint16_t cur = load_at(add_off(ctrl, off), &u64z, 0);
    store_at(add_off(ctrl, off), &u64z, 0, node(OP_ADD, FLAG_PURE, 0, cur, const_int(1), 0));
    emit_label(done);
}

/* Byte copies of structs containing shared/weak pointers must incref
 * (or, for moves, zero) the nested pointers: the copy's destructor will
 * decref them. Mirrors the member-wise walk in emit_dtor_chain. */
static void deep_smart_incref(const CppType *t, uint16_t addr, int line, int depth) {
    if (!t || depth > 8 || addr == WIRE_NONE) return;
    if (t->ndims > 0) {
        CppType et = elem_type(t);
        uint32_t esz = cpp_type_size(&et);
        uint32_t total = cpp_type_size(t);
        if (esz == 0) return;
        for (uint32_t i = 0; i < total / esz; i++)
            deep_smart_incref(&et, add_off(addr, (int32_t)(i * esz)), line, depth + 1);
        return;
    }
    if (t->struct_id < 0 || t->ptr > 0 || t->is_ref) return;
    CppStruct *s = &TU->structs[t->struct_id];
    if (s->is_shared_ptr) { sp_incref(sp_load_ctrl(addr), 0, line); return; }
    if (s->is_weak_ptr) { sp_incref(sp_load_ctrl(addr), 8, line); return; }
    if (s->is_unique_ptr) return;
    for (int i = 0; i < s->nfields; i++) {
        CppField *f = &s->fields[i];
        if (f->inherited) continue;
        deep_smart_incref(&f->type, add_off(addr, (int32_t)f->offset), line, depth + 1);
    }
    for (int i = 0; i < s->nbases; i++)
        deep_smart_incref(&((CppType){.base = TY_VOID, .struct_id = s->bases[i].struct_id,
                                       .template_param = -1}),
                          adjust_this(addr, t->struct_id, s->bases[i].struct_id),
                          line, depth + 1);
}

static void deep_smart_zero(const CppType *t, uint16_t addr, int depth) {
    if (!t || depth > 8 || addr == WIRE_NONE) return;
    if (t->ndims > 0) {
        CppType et = elem_type(t);
        uint32_t esz = cpp_type_size(&et);
        uint32_t total = cpp_type_size(t);
        if (esz == 0) return;
        for (uint32_t i = 0; i < total / esz; i++)
            deep_smart_zero(&et, add_off(addr, (int32_t)(i * esz)), depth + 1);
        return;
    }
    if (t->struct_id < 0 || t->ptr > 0 || t->is_ref) return;
    CppStruct *s = &TU->structs[t->struct_id];
    if (s->is_shared_ptr || s->is_weak_ptr || s->is_unique_ptr) {
        CppType pt = cpp_type_scalar(TY_VOID);
        pt.ptr = 1;
        store_at(addr, &pt, 0, const_int(0));
        store_at(add_off(addr, 8), &pt, 0, const_int(0));
        return;
    }
    for (int i = 0; i < s->nfields; i++) {
        CppField *f = &s->fields[i];
        if (f->inherited) continue;
        deep_smart_zero(&f->type, add_off(addr, (int32_t)f->offset), depth + 1);
    }
    for (int i = 0; i < s->nbases; i++)
        deep_smart_zero(&((CppType){.base = TY_VOID, .struct_id = s->bases[i].struct_id,
                                     .template_param = -1}),
                        adjust_this(addr, t->struct_id, s->bases[i].struct_id),
                        depth + 1);
}

static void sp_decref_shared_addr(uint16_t addr, const CppType *type, int line) {
    CppStruct *s = &TU->structs[type->struct_id];
    CppType *elem_full = &s->vec_elem;
    CppType u64z = cpp_type_scalar(TY_U64);
    uint16_t ctrl = sp_load_ctrl(addr);
    uint32_t done = cf_new_label(line);
    uint16_t isnull = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, ctrl, const_int(0), 0);
    node(OP_BRNZ, 0, 0, isnull, WIRE_NONE, (int32_t)done);
    uint16_t strong = node(OP_SUB, FLAG_PURE, 0, load_at(ctrl, &u64z, 0), const_int(1), 0);
    store_at(ctrl, &u64z, 0, strong);
    uint32_t skip = cf_new_label(line);
    uint16_t nz = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, strong, const_int(0), 0);
    node(OP_BRNZ, 0, 0, nz, WIRE_NONE, (int32_t)skip);
    sp_destroy_obj(sp_load_ptr_field(addr), elem_full, const_int(1), line);
    {
        uint16_t weak = node(OP_SUB, FLAG_PURE, 0, load_at(add_off(ctrl, 8), &u64z, 0), const_int(1), 0);
        store_at(add_off(ctrl, 8), &u64z, 0, weak);
        uint32_t keep = cf_new_label(line);
        uint16_t wnz = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, weak, const_int(0), 0);
        node(OP_BRNZ, 0, 0, wnz, WIRE_NONE, (int32_t)keep);
        sp_free_ptr(ctrl, line);
        emit_label(keep);
    }
    emit_label(skip);
    emit_label(done);
}

static void sp_decref_weak_addr(uint16_t addr, const CppType *type, int line) {
    (void)type;
    CppType u64z = cpp_type_scalar(TY_U64);
    uint16_t ctrl = sp_load_ctrl(addr);
    uint32_t done = cf_new_label(line);
    uint16_t isnull = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, ctrl, const_int(0), 0);
    node(OP_BRNZ, 0, 0, isnull, WIRE_NONE, (int32_t)done);
    uint16_t weak = node(OP_SUB, FLAG_PURE, 0, load_at(add_off(ctrl, 8), &u64z, 0), const_int(1), 0);
    store_at(add_off(ctrl, 8), &u64z, 0, weak);
    uint32_t keep = cf_new_label(line);
    uint16_t wnz = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, weak, const_int(0), 0);
    node(OP_BRNZ, 0, 0, wnz, WIRE_NONE, (int32_t)keep);
    uint16_t strong = load_at(ctrl, &u64z, 0);
    uint16_t snz = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, strong, const_int(0), 0);
    node(OP_BRNZ, 0, 0, snz, WIRE_NONE, (int32_t)keep);
    sp_free_ptr(ctrl, line);
    emit_label(keep);
    emit_label(done);
}

static void sp_destroy_unique_addr(uint16_t addr, const CppType *type, int line) {
    CppStruct *s = &TU->structs[type->struct_id];
    CppType u64z = cpp_type_scalar(TY_U64);
    uint16_t cnt = load_at(add_off(addr, 8), &u64z, 0);
    sp_destroy_obj(sp_load_ptr_field(addr), &s->vec_elem, cnt, line);
}

static bool sp_rhs_is_move(CppExpr *e) {
    if (!e || e->kind != CE_CALL || !e->a) return false;
    CppExpr *callee = e->a;
    if (callee->kind != CE_IDENT && callee->kind != CE_SCOPE_IDENT) return false;
    const char *last = callee->name;
    for (const char *q = callee->name; *q; q++)
        if (q[0] == ':' && q[1] == ':') last = q + 2;
    return !strcmp(last, "move");
}

static void smart_adopt_ptr(uint16_t addr, const CppType *type, uint16_t p, int line) {
    sp_store_ptr_field(addr, p);
    if (TU->structs[type->struct_id].is_shared_ptr) {
        uint32_t done = cf_new_label(line);
        uint16_t isnull = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, p, const_int(0), 0);
        node(OP_BRNZ, 0, 0, isnull, WIRE_NONE, (int32_t)done);
        sp_store_ctrl(addr, sp_ctrl_new(p, line));
        emit_label(done);
    } else if (TU->structs[type->struct_id].is_unique_ptr) {
        CppType u64z = cpp_type_scalar(TY_U64);
        store_at(add_off(addr, 8), &u64z, 0, const_int(1));
    }
}

static void smart_construct(uint16_t addr, const CppType *type, CppExpr **args, int nargs, int line) {
    CppStruct *s = &TU->structs[type->struct_id];
    if (nargs == 0 || !args || !args[0]) return;
    bool is_move = sp_rhs_is_move(args[0]);
    int saved_noemit = noemit;
    noemit++;
    CppValue probe = lower_expr(args[0]);
    noemit = saved_noemit;
    if (probe.type.struct_id >= 0 && type_is_smart_ptr(&probe.type)) {
        CppValue sv = lower_expr(args[0]);
        uint16_t saddr = sv.lvalue ? sv.addr : sv.wire;
        CppStruct *ss = &TU->structs[probe.type.struct_id];
        if (s->is_shared_ptr) {
            if (ss->is_shared_ptr) {
                sp_store_ptr_field(addr, sp_load_ptr_field(saddr));
                sp_store_ctrl(addr, sp_load_ctrl(saddr));
                if (is_move) {
                    sp_store_ptr_field(saddr, const_int(0));
                    sp_store_ctrl(saddr, const_int(0));
                } else {
                    sp_incref(sp_load_ctrl(addr), 0, line);
                }
            } else if (ss->is_weak_ptr) {
                uint16_t ctrl = sp_load_ctrl(saddr);
                CppType u64z = cpp_type_scalar(TY_U64);
                uint16_t strong = load_at(ctrl, &u64z, 0);
                uint32_t done = cf_new_label(line);
                uint16_t dead = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, ctrl, const_int(0), 0);
                dead = node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, dead,
                            node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, strong, const_int(0), 0), 0);
                node(OP_BRNZ, 0, 0, dead, WIRE_NONE, (int32_t)done);
                sp_store_ptr_field(addr, sp_load_ptr_field(saddr));
                sp_store_ctrl(addr, ctrl);
                sp_incref(ctrl, 0, line);
                emit_label(done);
            } else if (ss->is_unique_ptr) {
                uint16_t p = sp_load_ptr_field(saddr);
                sp_store_ptr_field(addr, p);
                if (p != WIRE_NONE) {
                    uint32_t done = cf_new_label(line);
                    uint16_t isnull = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, p, const_int(0), 0);
                    node(OP_BRNZ, 0, 0, isnull, WIRE_NONE, (int32_t)done);
                    sp_store_ctrl(addr, sp_ctrl_new(p, line));
                    emit_label(done);
                }
                sp_store_ptr_field(saddr, const_int(0));
            }
            return;
        }
        if (s->is_unique_ptr && ss->is_unique_ptr) {
            sp_store_ptr_field(addr, sp_load_ptr_field(saddr));
            {
                CppType u64z = cpp_type_scalar(TY_U64);
                store_at(add_off(addr, 8), &u64z, 0, load_at(add_off(saddr, 8), &u64z, 0));
            }
            sp_store_ptr_field(saddr, const_int(0));
            return;
        }
        if (s->is_weak_ptr && (ss->is_shared_ptr || ss->is_weak_ptr)) {
            sp_store_ptr_field(addr, sp_load_ptr_field(saddr));
            sp_store_ctrl(addr, sp_load_ctrl(saddr));
            if (is_move) {
                sp_store_ptr_field(saddr, const_int(0));
                sp_store_ctrl(saddr, const_int(0));
            } else {
                sp_incref(sp_load_ctrl(addr), 8, line);
            }
            return;
        }
        cpp_die(line, "unsupported smart pointer construction");
    }
    if (probe.type.ptr > 0 || probe.type.ndims > 0 || probe.type.is_nullptr_t) {
        if (s->is_weak_ptr) cpp_die(line, "weak_ptr cannot be constructed from a raw pointer");
        CppValue pv = lower_expr(args[0]);
        smart_adopt_ptr(addr, type, rvalue_of(pv), line);
        return;
    }
    if (nargs >= 2 && probe.type.struct_id >= 0 && type_is_smart_ptr(&probe.type)) {
        /* aliasing constructor */
        CppValue sv = lower_expr(args[0]);
        uint16_t saddr = sv.lvalue ? sv.addr : sv.wire;
        CppValue pv = lower_expr(args[1]);
        sp_store_ptr_field(addr, rvalue_of(pv));
        sp_store_ctrl(addr, sp_load_ctrl(saddr));
        if (s->is_shared_ptr) sp_incref(sp_load_ctrl(addr), 0, line);
        else if (s->is_weak_ptr) sp_incref(sp_load_ctrl(addr), 8, line);
        return;
    }
    cpp_die(line, "unsupported smart pointer constructor argument");
}

static void smart_assign(uint16_t addr, const CppType *type, CppValue rv, CppExpr *rhs, int line) {
    CppStruct *s = &TU->structs[type->struct_id];
    uint16_t saddr = rv.lvalue ? rv.addr : rv.wire;
    if (type_is_smart_ptr(&rv.type)) {
        bool is_move = sp_rhs_is_move(rhs);
        CppStruct *ss = &TU->structs[rv.type.struct_id];
        if (s->is_shared_ptr && ss->is_shared_ptr) {
            if (is_move) {
                sp_decref_shared_addr(addr, type, line);
                sp_store_ptr_field(addr, sp_load_ptr_field(saddr));
                sp_store_ctrl(addr, sp_load_ctrl(saddr));
                sp_store_ptr_field(saddr, const_int(0));
                sp_store_ctrl(saddr, const_int(0));
            } else {
                sp_incref(sp_load_ctrl(saddr), 0, line);
                sp_decref_shared_addr(addr, type, line);
                sp_store_ptr_field(addr, sp_load_ptr_field(saddr));
                sp_store_ctrl(addr, sp_load_ctrl(saddr));
            }
            return;
        }
        if (s->is_shared_ptr && ss->is_unique_ptr) {
            sp_decref_shared_addr(addr, type, line);
            uint16_t p = sp_load_ptr_field(saddr);
            sp_store_ptr_field(addr, p);
            uint32_t done = cf_new_label(line);
            uint16_t isnull = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, p, const_int(0), 0);
            node(OP_BRNZ, 0, 0, isnull, WIRE_NONE, (int32_t)done);
            sp_store_ctrl(addr, sp_ctrl_new(p, line));
            emit_label(done);
            sp_store_ptr_field(saddr, const_int(0));
            return;
        }
        if (s->is_unique_ptr && ss->is_unique_ptr) {
            sp_destroy_unique_addr(addr, type, line);
            sp_store_ptr_field(addr, sp_load_ptr_field(saddr));
            {
                CppType u64z = cpp_type_scalar(TY_U64);
                store_at(add_off(addr, 8), &u64z, 0, load_at(add_off(saddr, 8), &u64z, 0));
            }
            sp_store_ptr_field(saddr, const_int(0));
            CppType u64z = cpp_type_scalar(TY_U64);
            store_at(add_off(saddr, 8), &u64z, 0, const_int(0));
            return;
        }
        if (s->is_weak_ptr && (ss->is_shared_ptr || ss->is_weak_ptr)) {
            if (is_move) {
                sp_decref_weak_addr(addr, type, line);
                sp_store_ptr_field(addr, sp_load_ptr_field(saddr));
                sp_store_ctrl(addr, sp_load_ctrl(saddr));
                sp_store_ptr_field(saddr, const_int(0));
                sp_store_ctrl(saddr, const_int(0));
            } else {
                sp_incref(sp_load_ctrl(saddr), 8, line);
                sp_decref_weak_addr(addr, type, line);
                sp_store_ptr_field(addr, sp_load_ptr_field(saddr));
                sp_store_ctrl(addr, sp_load_ctrl(saddr));
            }
            return;
        }
        if (s->is_shared_ptr && ss->is_weak_ptr) {
            CppType stmp = *type;
            smart_construct(addr, &stmp, &rhs, 1, line);
            return;
        }
        cpp_die(line, "unsupported smart pointer assignment");
    }
    if (rv.type.ptr > 0 || rv.type.ndims > 0 || rv.type.is_nullptr_t) {
        if (s->is_weak_ptr) cpp_die(line, "weak_ptr cannot be assigned from a raw pointer");
        if (s->is_shared_ptr) sp_decref_shared_addr(addr, type, line);
        else sp_destroy_unique_addr(addr, type, line);
        sp_store_ptr_field(addr, const_int(0));
        sp_store_ctrl(addr, const_int(0));
        smart_adopt_ptr(addr, type, rvalue_of(rv), line);
        return;
    }
    cpp_die(line, "unsupported smart pointer assignment");
}



/* ---- builtin std::function / std::packaged_task ----
 * function maker layout: {_M_data@0, _M_invoker@8, _M_kind@16, _M_size@24,
 * _M_target@32 (typeinfo addr), _M_tag@40}; kind 0=empty, 1=functor copy
 * (data=malloc'd copy, invoker=thunk designator), 2=function pointer
 * (data=fnptr). Functor storage is intentionally never freed (leaked):
 * byte copies of function objects alias the storage, and a free in the
 * destructor would double-free. packaged_task layout: {_M_fn@0 (48B),
 * _M_promise@48}. */
static bool type_is_function_builtin(const CppType *t) {
    return t->struct_id >= 0 && t->struct_id < TU->nstruct &&
           TU->structs[t->struct_id].is_function_builtin;
}
static bool type_is_packaged_task_t(const CppType *t) {
    return t->struct_id >= 0 && t->struct_id < TU->nstruct &&
           TU->structs[t->struct_id].is_packaged_task;
}
static bool type_is_function_or_packaged(const CppType *t) {
    return type_is_function_builtin(t) || type_is_packaged_task_t(t);
}

static CppExpr *fn_mk_expr(int kind, int line) {
    CppExpr *e = cpp_alloc(sizeof(CppExpr));
    memset(e, 0, sizeof(*e));
    e->kind = kind;
    e->line = line;
    e->type.template_param = -1;
    return e;
}

/* thunk: R __cf_fninv_<sid>_<sig>(void *erased, Args...) {
 *   return ((F*)erased)->operator()(args...); } */
static int build_invoker_thunk(int functor_sid, int fn_sig_id, int line) {
    CppFnSig *sig = &TU->fn_sigs[fn_sig_id - 1];
    CppType ret = sig->ret;
    CppType params[CPP_MAX_PARAMS];
    int np = sig->nparams;
    for (int i = 0; i < np; i++) params[i] = sig->params[i];
    char want[256];
    snprintf(want, sizeof(want), "__cf_fninv_%d_%d", functor_sid, fn_sig_id);
    for (int i = 0; i < TU->nfn; i++)
        if (!strcmp(TU->fns[i].mangled, want)) return i;
    if (TU->nfn == TU->fn_cap) {
        TU->fn_cap = TU->fn_cap ? TU->fn_cap * 2 : 32;
        TU->fns = realloc(TU->fns, (size_t)TU->fn_cap * sizeof(CppFunction));
    }
    int idx = TU->nfn++;
    CppFunction *nf = &TU->fns[idx];
    memset(nf, 0, sizeof(*nf));
    nf->core = -1;
    nf->extern_id = -1;
    nf->tpl_template = -1;
    nf->this_struct = -1;
    nf->defined = true;
    nf->ret = ret;
    nf->nparams = np + 1;
    {
        CppType vp = cpp_type_scalar(TY_VOID);
        vp.ptr = 1;
        vp.template_param = -1;
        nf->params[0].type = vp;
        snprintf(nf->params[0].name, sizeof(nf->params[0].name), "%s", "__cf_erased");
    }
    for (int i = 0; i < np; i++) {
        nf->params[i + 1].type = params[i];
        snprintf(nf->params[i + 1].name, sizeof(nf->params[i + 1].name), "__cf_a%d", i);
    }
    /* body AST */
    CppExpr *erased = fn_mk_expr(CE_IDENT, line);
    snprintf(erased->name, sizeof(erased->name), "%s", "__cf_erased");
    CppType ft = cpp_type_scalar(TY_VOID);
    ft.struct_id = functor_sid;
    ft.ptr = 1;
    ft.template_param = -1;
    CppExpr *cast = fn_mk_expr(CE_CAST, line);
    cast->type = ft;
    cast->a = erased;
    CppExpr *mem = fn_mk_expr(CE_MEMBER, line);
    mem->a = cast;
    snprintf(mem->name, sizeof(mem->name), "%s", "->operator()");
    CppExpr *call = fn_mk_expr(CE_CALL, line);
    call->a = mem;
    call->nargs = np;
    if (np > 0) {
        call->args = cpp_alloc(sizeof(CppExpr *) * (size_t)np);
        for (int i = 0; i < np; i++) {
            CppExpr *ae = fn_mk_expr(CE_IDENT, line);
            snprintf(ae->name, sizeof(ae->name), "__cf_a%d", i);
            call->args[i] = ae;
        }
    }
    CppStmt *inner = cpp_alloc(sizeof(CppStmt));
    memset(inner, 0, sizeof(*inner));
    inner->kind = (ret.base == TY_VOID && ret.ptr == 0 && ret.struct_id < 0 && !ret.is_ref)
                      ? CS_EXPR : CS_RETURN;
    inner->expr = call;
    CppStmt *blk = cpp_alloc(sizeof(CppStmt));
    memset(blk, 0, sizeof(*blk));
    blk->kind = CS_BLOCK;
    blk->body = cpp_alloc(sizeof(CppStmt *));
    blk->body[0] = inner;
    blk->nbody = 1;
    nf->body = blk;
    snprintf(nf->mangled, sizeof(nf->mangled), "%s", want);
    register_function_core(nf);
    return idx;
}

static uint32_t fninfo_global_for(const CppType *t) {
    return typeinfo_global_for(t, NULL);
}

/* conversion thunk for a function pointer whose signature differs from
 * the std::function signature: R thunk(void *erased, Args...) {
 *   FPtr fp = *(FPtr *)erased; return fp(args...); } */
static int build_fnptr_thunk(CppType fnptr_type, int fn_sig_id, int line) {
    CppFnSig *sig = &TU->fn_sigs[fn_sig_id - 1];
    CppType ret = sig->ret;
    CppType params[CPP_MAX_PARAMS];
    int np = sig->nparams;
    for (int i = 0; i < np; i++) params[i] = sig->params[i];
    CppType fpt = fnptr_type;
    fpt.is_ref = 0;
    fpt.ref_kind = 0;
    char key[512];
    key[0] = '\0';
    type_key_rec(&fpt, key, sizeof(key), 0);
    char want[768];
    snprintf(want, sizeof(want), "__cf_fpinv_%d_%s", fn_sig_id, key);
    for (int i = 0; i < TU->nfn; i++)
        if (!strcmp(TU->fns[i].mangled, want)) return i;
    if (TU->nfn == TU->fn_cap) {
        TU->fn_cap = TU->fn_cap ? TU->fn_cap * 2 : 32;
        TU->fns = realloc(TU->fns, (size_t)TU->fn_cap * sizeof(CppFunction));
    }
    int idx = TU->nfn++;
    CppFunction *nf = &TU->fns[idx];
    memset(nf, 0, sizeof(*nf));
    nf->core = -1;
    nf->extern_id = -1;
    nf->tpl_template = -1;
    nf->this_struct = -1;
    nf->defined = true;
    nf->ret = ret;
    nf->nparams = np + 1;
    {
        CppType vp = cpp_type_scalar(TY_VOID);
        vp.ptr = 1;
        vp.template_param = -1;
        nf->params[0].type = vp;
        snprintf(nf->params[0].name, sizeof(nf->params[0].name), "%s", "__cf_erased");
    }
    for (int i = 0; i < np; i++) {
        nf->params[i + 1].type = params[i];
        snprintf(nf->params[i + 1].name, sizeof(nf->params[i + 1].name), "__cf_a%d", i);
    }
    /* decl: FPtr __cf_fp = *(FPtr *)__cf_erased; */
    CppExpr *erased = fn_mk_expr(CE_IDENT, line);
    snprintf(erased->name, sizeof(erased->name), "%s", "__cf_erased");
    CppType fpp = fpt;
    fpp.ptr++;
    CppExpr *cast = fn_mk_expr(CE_CAST, line);
    cast->type = fpp;
    cast->a = erased;
    CppExpr *deref = fn_mk_expr(CE_UN, line);
    deref->op = TOP_STAR;
    deref->a = cast;
    CppStmt *decls = cpp_alloc(sizeof(CppStmt));
    memset(decls, 0, sizeof(*decls));
    decls->kind = CS_DECL;
    decls->decls = cpp_alloc(sizeof(CppDeclarator));
    memset(decls->decls, 0, sizeof(CppDeclarator));
    decls->ndecls = 1;
    CppDeclarator *cd = decls->decls;
    snprintf(cd->name, sizeof(cd->name), "%s", "__cf_fp");
    cd->type = fpt;
    cd->init = deref;
    cd->nctor_args = -1;
    /* return __cf_fp(args...); */
    CppExpr *cid = fn_mk_expr(CE_IDENT, line);
    snprintf(cid->name, sizeof(cid->name), "%s", "__cf_fp");
    CppExpr *call = fn_mk_expr(CE_CALL, line);
    call->a = cid;
    call->nargs = np;
    if (np > 0) {
        call->args = cpp_alloc(sizeof(CppExpr *) * (size_t)np);
        for (int i = 0; i < np; i++) {
            CppExpr *ae = fn_mk_expr(CE_IDENT, line);
            snprintf(ae->name, sizeof(ae->name), "__cf_a%d", i);
            call->args[i] = ae;
        }
    }
    CppStmt *inner = cpp_alloc(sizeof(CppStmt));
    memset(inner, 0, sizeof(*inner));
    inner->kind = (ret.base == TY_VOID && ret.ptr == 0 && ret.struct_id < 0 && !ret.is_ref)
                      ? CS_EXPR : CS_RETURN;
    inner->expr = call;
    CppStmt *blk = cpp_alloc(sizeof(CppStmt));
    memset(blk, 0, sizeof(*blk));
    blk->kind = CS_BLOCK;
    blk->body = cpp_alloc(sizeof(CppStmt *) * 2);
    blk->body[0] = decls;
    blk->body[1] = inner;
    blk->nbody = 2;
    nf->body = blk;
    snprintf(nf->mangled, sizeof(nf->mangled), "%s", want);
    register_function_core(nf);
    return idx;
}

static bool fn_sigs_equal_lower(int a, int b) {
    if (a == b) return true;
    if (a <= 0 || b <= 0 || a > TU->nfn_sig || b > TU->nfn_sig) return false;
    CppFnSig *sa = &TU->fn_sigs[a - 1], *sb = &TU->fn_sigs[b - 1];
    if (sa->nparams != sb->nparams || sa->variadic != sb->variadic ||
        sa->is_noexcept != sb->is_noexcept) return false;
    if (!type_same_key(&sa->ret, &sb->ret)) return false;
    for (int i = 0; i < sa->nparams; i++)
        if (!type_same_key(&sa->params[i], &sb->params[i])) return false;
    return true;
}

static void function_construct_into(uint16_t addr, const CppType *type,
                                    CppExpr **args, int nargs, int line) {
    CppStruct *s = &TU->structs[type->struct_id];
    CppType u64z = cpp_type_scalar(TY_U64);
    CppType pt = cpp_type_scalar(TY_VOID);
    pt.ptr = 1;
    emit_function_destroy(addr, line);
    zero_fill(addr, 48, line);
    {
        CppType vt9 = cpp_type_scalar(TY_VOID);
        vt9.template_param = -1;
        store_at(add_off(addr, 32), &pt, 0, glob_addr(fninfo_global_for(&vt9)));
    }
    if (nargs == 0 || !args || !args[0]) return;
    int saved_noemit = noemit;
    noemit++;
    CppValue probe = lower_expr(args[0]);
    noemit = saved_noemit;
    if (probe.type.is_nullptr_t) return;
    if (type_is_function_builtin(&probe.type) && type_is_function_builtin(type)) {
        /* copy construction from another std::function: deep-copy the
         * stored functor so both objects can be destroyed safely */
        CppValue sv = lower_expr(args[0]);
        uint16_t saddr = sv.lvalue ? sv.addr : sv.wire;
        function_deep_copy_into(addr, saddr, line);
        return;
    }
    if (probe.type.fn_sig > 0 && probe.type.struct_id < 0) {
        /* function designator or function pointer */
        CppValue fv = lower_expr(args[0]);
        CppType ft = probe.type;
        ft.is_ref = 0;
        ft.ref_kind = 0;
        if (!fn_sigs_equal_lower(ft.fn_sig, s->builtin_fn_sig)) {
            /* conversion thunk: store the fnptr in malloc'd storage */
            uint16_t aws[1] = {const_int(8)};
            CppType ats[1] = {u64z};
            uint16_t blk = emit_extern_call("malloc", aws, ats, 1, line);
            store_at(blk, &pt, 0, rvalue_of(fv));
            int tidx = build_fnptr_thunk(ft, s->builtin_fn_sig, line);
            CppFunction *th = &TU->fns[tidx];
            uint16_t inv = node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                                (int32_t)th->core);
            store_at(addr, &pt, 0, blk);
            store_at(add_off(addr, 8), &pt, 0, inv);
            store_at(add_off(addr, 16), &u64z, 0, const_int(1));
            store_at(add_off(addr, 24), &u64z, 0, const_int(8));
            store_at(add_off(addr, 32), &pt, 0, glob_addr(fninfo_global_for(&ft)));
            store_at(add_off(addr, 40), &u64z, 0, const_int(type_tag_of_fwd(&ft)));
            return;
        }
        store_at(addr, &pt, 0, rvalue_of(fv));
        store_at(add_off(addr, 16), &u64z, 0, const_int(2));
        store_at(add_off(addr, 24), &u64z, 0, const_int(8));
        store_at(add_off(addr, 32), &pt, 0, glob_addr(fninfo_global_for(&ft)));
        store_at(add_off(addr, 40), &u64z, 0, const_int(type_tag_of_fwd(&ft)));
        return;
    }
    {
        CppType ft = probe.type;
        ft.is_ref = 0;
        ft.ref_kind = 0;
        if (ft.struct_id >= 0 && ft.ptr == 0 && ft.ndims == 0 && !ft.is_member_ptr) {
            /* decay-copy the functor/lambda into malloc'd storage */
            CppValue sv = lower_expr(args[0]);
            uint16_t saddr = sv.lvalue ? sv.addr : sv.wire;
            uint32_t sz = cpp_type_size(&ft);
            uint16_t aws[1] = {const_int((int64_t)(sz ? sz : 8))};
            CppType ats[1] = {u64z};
            uint16_t blk = emit_extern_call("malloc", aws, ats, 1, line);
            if (sz) node(OP_MEM_BLOCK, 0, 0, blk, saddr, (int32_t)sz);
            int tidx = build_invoker_thunk(ft.struct_id, s->builtin_fn_sig, line);
            if (struct_has_dtor(ft.struct_id, 0))
                (void)build_destroy_thunk(ft.struct_id, line);
            (void)build_copy_thunk(ft.struct_id, line);
            CppFunction *th = &TU->fns[tidx];
            uint16_t inv = node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                                (int32_t)th->core);
            store_at(addr, &pt, 0, blk);
            store_at(add_off(addr, 8), &pt, 0, inv);
            store_at(add_off(addr, 16), &u64z, 0, const_int(1));
            store_at(add_off(addr, 24), &u64z, 0, const_int((int64_t)sz));
            store_at(add_off(addr, 32), &pt, 0, glob_addr(fninfo_global_for(&ft)));
            store_at(add_off(addr, 40), &u64z, 0, const_int(type_tag_of_fwd(&ft)));
            return;
        }
    }
    cpp_die(line, "unsupported std::function construction argument");
}

static void packaged_construct_into(uint16_t addr, const CppType *type,
                                    CppExpr **args, int nargs, int line) {
    CppStruct *s = &TU->structs[type->struct_id];
    uint32_t sz = cpp_type_size(type);
    emit_function_destroy(addr, line);
    if (s->nfields > 1 && s->fields[1].type.struct_id >= 0 &&
        struct_has_dtor(s->fields[1].type.struct_id, 0))
        emit_dtor_chain(s->fields[1].type.struct_id, add_off(addr, 48), line, 0);
    zero_fill(addr, sz, line);
    /* fresh promise */
    CppField *pf = &s->fields[1];
    if (pf->type.struct_id >= 0 && pf->type.ptr == 0) {
        CppFunction *dctor = find_default_ctor(pf->type.struct_id);
        if (dctor && dctor->defined)
            (void)call_method_fn(dctor, add_off(addr, 48), NULL, 0, line);
    }
    if (nargs == 0 || !args || !args[0]) return;
    int saved_noemit = noemit;
    noemit++;
    CppValue probe = lower_expr(args[0]);
    noemit = saved_noemit;
    if (type_is_packaged_task_t(&probe.type)) {
        CppValue sv = lower_expr(args[0]);
        uint16_t saddr = sv.lvalue ? sv.addr : sv.wire;
        node(OP_MEM_BLOCK, 0, 0, addr, saddr, (int32_t)sz);
        function_deep_copy_into(addr, addr, line);
        deep_smart_incref(type, addr, line, 0);
        if (sp_rhs_is_move(args[0]))
            deep_smart_zero(type, saddr, 0);
        return;
    }
    if (probe.type.is_nullptr_t) return;
    /* decay-copy the callable into the embedded std::function */
    CppType fnt = s->fields[0].type;
    function_construct_into(addr, &fnt, args, 1, line);
}

/* emit one indirect call for function_invoke; fnw is the callable wire,
 * datawire (or WIRE_NONE) is prepended for thunk calls. Result (scalar)
 * is stored to res_slot when non-WIRE_NONE slots are used. */
/* prepare call-argument wires/types from expressions (no out-slot or
 * data prepend: fn_emit_call_prepared adds those) */
static int fn_prep_expr_args(CppFnSig *sig, CppExpr **args, int nargs, int line,
                             uint16_t *wires, CppType *types) {
    int nw = 0;
    for (int i = 0; i < nargs; i++) {
        CppValue av = lower_expr(args[i]);
        if (i < sig->nparams) {
            CppType pt2 = sig->params[i];
            if (pt2.is_ref) {
                wires[nw] = ref_arg_addr(&pt2, args[i], line);
                types[nw] = pt2;
                types[nw].is_ref = 0;
                types[nw].ref_kind = 0;
                types[nw].ptr++;
            } else if (pt2.struct_id >= 0 && pt2.ptr == 0 && pt2.ndims == 0) {
                wires[nw] = copy_arg_addr(&pt2, args[i], line);
                types[nw] = pt2;
                types[nw].ptr = 1;
            } else {
                wires[nw] = convert_wire(rvalue_of(av), &av.type, &pt2, line);
                types[nw] = pt2;
            }
        } else {
            wires[nw] = rvalue_of(av);
            types[nw] = av.type;
        }
        nw++;
    }
    return nw;
}

static uint16_t fn_emit_tail(CppFnSig *sig, uint16_t fnw, uint16_t *wires,
                             CppType *types, int nw, uint16_t out_addr,
                             uint32_t res_off) {
    (void)out_addr;
    uint8_t gp = 0, fp = 0;
    for (int i = 0; i < nw; i++) {
        uint8_t fl = 0;
        uint8_t rg;
        if (type_is_float(&types[i])) {
            fl = FLAG_FLOAT | (types[i].base == TY_F32 ? FLAG_F32 : 0);
            rg = fp++;
        } else {
            rg = gp++;
        }
        node(OP_ARG, fl, rg, wires[i], WIRE_NONE, (int32_t)cpp_type_size(&types[i]));
    }
    bool ret_struct = sig->ret.struct_id >= 0 && sig->ret.ptr == 0 &&
                      sig->ret.ndims == 0 && !sig->ret.is_ref;
    CppType rt2 = ret_struct ? cpp_type_scalar(TY_VOID) : sig->ret;
    uint8_t rflags = type_is_float(&rt2) ? FLAG_FLOAT : 0;
    if (rt2.base == TY_F32 && type_is_float(&rt2)) rflags |= FLAG_F32;
    uint8_t ret_id = (rt2.base == TY_VOID && rt2.ptr == 0 && !rt2.is_ref)
                         ? 0
                         : type_is_float(&rt2) ? (rt2.base == TY_F32 ? 3 : 2) : 1;
    uint16_t cw = node(OP_CALL_IND, rflags, (uint8_t)nw, fnw, WIRE_NONE, ret_id);
    g_cf.nodes[cw].next = 0;
    if (core) core->has_calls = true;
    if (res_off != 0 && !ret_struct) {
        CppType rt3 = sig->ret;
        rt3.is_ref = 0;
        rt3.ref_kind = 0;
        store_at(stack_addr(res_off), &rt3, 0, cw);
    }
    return cw;
}

static uint16_t fn_emit_call_prepared(CppFnSig *sig, uint16_t fnw, uint16_t datawire,
                                      uint16_t *pwires, CppType *ptypes, int np,
                                      int line, uint16_t out_addr, uint32_t res_off) {
    (void)line;
    uint16_t wires[130];
    CppType types[130];
    int nw = 0;
    if (out_addr != WIRE_NONE) {
        wires[nw] = out_addr;
        types[nw] = cpp_type_scalar(TY_VOID);
        types[nw].ptr = 1;
        nw++;
    }
    if (datawire != WIRE_NONE) {
        wires[nw] = datawire;
        types[nw] = cpp_type_scalar(TY_VOID);
        types[nw].ptr = 1;
        nw++;
    }
    for (int i = 0; i < np && nw < 129; i++) {
        wires[nw] = pwires[i];
        types[nw] = ptypes[i];
        nw++;
    }
    return fn_emit_tail(sig, fnw, wires, types, nw, out_addr, res_off);
}


static CppValue function_invoke_prepared(uint16_t addr, const CppType *type,
                                         uint16_t *pwires, CppType *ptypes, int np,
                                         int line) {
    CppStruct *s = &TU->structs[type->struct_id];
    CppFnSig sigs;
    memset(&sigs, 0, sizeof(sigs));
    {
        CppFnSig *src = &TU->fn_sigs[s->builtin_fn_sig - 1];
        sigs = *src;
    }
    CppType u64z = cpp_type_scalar(TY_U64);
    CppType pt = cpp_type_scalar(TY_VOID);
    pt.ptr = 1;
    uint16_t kind = load_at(add_off(addr, 16), &u64z, 0);
    uint16_t data = load_at(addr, &pt, 0);
    uint16_t invoker = load_at(add_off(addr, 8), &pt, 0);
    uint32_t res_off = stack_alloc(8, 8);
    bool ret_struct = sigs.ret.struct_id >= 0 && sigs.ret.ptr == 0 &&
                      sigs.ret.ndims == 0 && !sigs.ret.is_ref;
    uint16_t out_addr = WIRE_NONE;
    if (ret_struct) {
        uint32_t rsz = cpp_type_size(&sigs.ret);
        uint32_t ooff = stack_alloc(rsz ? rsz : 8, cpp_type_align(&sigs.ret));
        out_addr = stack_addr(ooff);
    }
    /* empty -> bad_function_call */
    uint32_t ok_lbl = cf_new_label(line);
    uint16_t isnull = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, kind, const_int(0), 0);
    node(OP_BRZ, 0, 0, isnull, WIRE_NONE, (int32_t)ok_lbl);
    throw_std_exception("bad_function_call", "bad_function_call", line);
    emit_label(ok_lbl);
    /* kind==1 thunk path, kind==2 fnptr path */
    uint32_t thunk_lbl = cf_new_label(line);
    uint32_t done_lbl = cf_new_label(line);
    uint16_t isthunk = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, kind, const_int(1), 0);
    node(OP_BRNZ, 0, 0, isthunk, WIRE_NONE, (int32_t)thunk_lbl);
    fn_emit_call_prepared(&sigs, data, WIRE_NONE, pwires, ptypes, np, line, out_addr, res_off);
    emit_jump(done_lbl);
    emit_label(thunk_lbl);
    fn_emit_call_prepared(&sigs, invoker, data, pwires, ptypes, np, line, out_addr, res_off);
    emit_label(done_lbl);
    if (ret_struct)
        return make_value(out_addr, sigs.ret);
    if (sigs.ret.base == TY_VOID && sigs.ret.ptr == 0 && !sigs.ret.is_ref)
        return make_value(const_int(0), sigs.ret);
    {
        CppType rt3 = sigs.ret;
        rt3.is_ref = 0;
        rt3.ref_kind = 0;
        return make_value(load_at(stack_addr(res_off), &rt3, 0), sigs.ret);
    }
}

static CppValue function_invoke(uint16_t addr, const CppType *type,
                                CppExpr **args, int nargs, int line) {
    CppStruct *s = &TU->structs[type->struct_id];
    CppFnSig sigs = TU->fn_sigs[s->builtin_fn_sig - 1];
    uint16_t pwires[128];
    CppType ptypes[128];
    int np = fn_prep_expr_args(&sigs, args, nargs, line, pwires, ptypes);
    return function_invoke_prepared(addr, type, pwires, ptypes, np, line);
}

static CppValue packaged_invoke(uint16_t addr, const CppType *type,
                                CppExpr **args, int nargs, int line) {
    CppStruct *s = &TU->structs[type->struct_id];
    CppFnSig sigs;
    memset(&sigs, 0, sizeof(sigs));
    sigs = TU->fn_sigs[s->builtin_fn_sig - 1];
    CppType u64z = cpp_type_scalar(TY_U64);
    uint16_t kind = load_at(add_off(addr, 16), &u64z, 0);
    uint32_t ok_lbl = cf_new_label(line);
    uint16_t isnull = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, kind, const_int(0), 0);
    node(OP_BRZ, 0, 0, isnull, WIRE_NONE, (int32_t)ok_lbl);
    throw_std_exception("bad_function_call", "bad_function_call", line);
    emit_label(ok_lbl);
    /* already-satisfied check: promise state ready flag */
    CppField *pf = &s->fields[1];
    uint16_t paddr = add_off(addr, 48);
    int state_sid = -1;
    uint32_t value_off = 0;
    if (pf->type.struct_id >= 0) {
        CppStruct *ps = &TU->structs[pf->type.struct_id];
        if (ps->nfields > 0 && ps->fields[0].type.struct_id >= 0) {
            CppStruct *shs = &TU->structs[ps->fields[0].type.struct_id];
            if (shs->vec_elem.struct_id >= 0) {
                state_sid = shs->vec_elem.struct_id;
                CppField *vf = lookup_field(state_sid, "value", NULL, NULL, 0);
                if (vf) value_off = vf->offset;
            }
        }
    }
    CppValue rv = function_invoke(addr, &s->fields[0].type, args, nargs, line);
    if (state_sid >= 0) {
        CppType pt = cpp_type_scalar(TY_VOID);
        pt.ptr = 1;
        uint16_t state = load_at(paddr, &pt, 0);
        uint32_t cont_lbl = cf_new_label(line);
        uint16_t snull = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, state, const_int(0), 0);
        node(OP_BRNZ, 0, 0, snull, WIRE_NONE, (int32_t)cont_lbl);
        if (value_off > 0 || sigs.ret.base != TY_VOID || sigs.ret.struct_id >= 0) {
            if (rv.lvalue) {
                node(OP_MEM_BLOCK, 0, 0, add_off(state, (int32_t)value_off),
                     rv.addr, (int32_t)cpp_type_size(&sigs.ret));
            } else if (!(sigs.ret.base == TY_VOID && sigs.ret.ptr == 0 && sigs.ret.struct_id < 0)) {
                store_at(add_off(state, (int32_t)value_off), &sigs.ret, 0, rv.wire);
            }
        }
        CppType b1 = cpp_type_scalar(TY_BOOL);
        store_at(state, &b1, 0, const_int(1));
        emit_label(cont_lbl);
    }
    return rv;
}

/* functor-type -> destroy-thunk registry, built at std::function
 * construction time; tags stored in _M_tag dispatch at destruction */
static int fn_destroy_sids[64];
static int fn_destroy_thunks[64];
static int n_fn_destroy;

static int build_destroy_thunk(int functor_sid, int line) {
    for (int i = 0; i < n_fn_destroy; i++)
        if (fn_destroy_sids[i] == functor_sid) return fn_destroy_thunks[i];
    if (TU->nfn == TU->fn_cap) {
        TU->fn_cap = TU->fn_cap ? TU->fn_cap * 2 : 32;
        TU->fns = realloc(TU->fns, (size_t)TU->fn_cap * sizeof(CppFunction));
    }
    int idx = TU->nfn++;
    CppFunction *nf = &TU->fns[idx];
    memset(nf, 0, sizeof(*nf));
    nf->core = -1;
    nf->extern_id = -1;
    nf->tpl_template = -1;
    nf->this_struct = -1;
    nf->defined = true;
    nf->ret = cpp_type_scalar(TY_VOID);
    nf->nparams = 1;
    {
        CppType vp = cpp_type_scalar(TY_VOID);
        vp.ptr = 1;
        vp.template_param = -1;
        nf->params[0].type = vp;
        snprintf(nf->params[0].name, sizeof(nf->params[0].name), "%s", "__cf_erased");
    }
    CppExpr *erased = fn_mk_expr(CE_IDENT, line);
    snprintf(erased->name, sizeof(erased->name), "%s", "__cf_erased");
    CppType ft = cpp_type_scalar(TY_VOID);
    ft.struct_id = functor_sid;
    ft.ptr = 1;
    ft.template_param = -1;
    CppExpr *cast = fn_mk_expr(CE_CAST, line);
    cast->type = ft;
    cast->a = erased;
    CppExpr *del = fn_mk_expr(CE_DELETE, line);
    del->a = cast;
    del->extra = (int64_t)cpp_type_size(&ft);
    CppStmt *inner = cpp_alloc(sizeof(CppStmt));
    memset(inner, 0, sizeof(*inner));
    inner->kind = CS_EXPR;
    inner->expr = del;
    CppStmt *blk = cpp_alloc(sizeof(CppStmt));
    memset(blk, 0, sizeof(*blk));
    blk->kind = CS_BLOCK;
    blk->body = cpp_alloc(sizeof(CppStmt *));
    blk->body[0] = inner;
    blk->nbody = 1;
    nf->body = blk;
    char want[128];
    snprintf(want, sizeof(want), "__cf_fndestroy_%d", functor_sid);
    snprintf(nf->mangled, sizeof(nf->mangled), "%s", want);
    register_function_core(nf);
    if (n_fn_destroy < 64) {
        fn_destroy_sids[n_fn_destroy] = functor_sid;
        fn_destroy_thunks[n_fn_destroy] = idx;
        n_fn_destroy++;
    }
    return idx;
}

static void emit_function_destroy(uint16_t addr, int line) {
    CppType u64z = cpp_type_scalar(TY_U64);
    CppType pt = cpp_type_scalar(TY_VOID);
    pt.ptr = 1;
    uint16_t kind = load_at(add_off(addr, 16), &u64z, 0);
    uint32_t done = cf_new_label(line);
    uint16_t isthunk = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, kind, const_int(1), 0);
    node(OP_BRZ, 0, 0, isthunk, WIRE_NONE, (int32_t)done);
    uint16_t data = load_at(addr, &pt, 0);
    uint16_t tag = load_at(add_off(addr, 40), &u64z, 0);
    for (int i = 0; i < n_fn_destroy; i++) {
        uint32_t next = cf_new_label(line);
        uint16_t eq = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, tag,
                           const_int((int64_t)fn_destroy_sids[i] + 1), 0);
        node(OP_BRZ, 0, 0, eq, WIRE_NONE, (int32_t)next);
        CppFunction *th = &TU->fns[fn_destroy_thunks[i]];
        uint16_t fnw = node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                            (int32_t)th->core);
        node(OP_ARG, 0, 0, data, WIRE_NONE, 8);
        uint16_t cw = node(OP_CALL_IND, 0, 1, fnw, WIRE_NONE, 0);
        g_cf.nodes[cw].next = 0;
        if (core) core->has_calls = true;
        /* the destroy thunk's delete frees the storage */
        emit_jump(done);
        emit_label(next);
    }
    emit_label(done);
}

static void function_swap_blocks(uint16_t aaddr, uint16_t baddr, uint32_t sz, int line) {
    uint32_t toff = stack_alloc(sz ? sz : 8, 8);
    uint16_t taddr = stack_addr(toff);
    node(OP_MEM_BLOCK, 0, 0, taddr, aaddr, (int32_t)sz);
    node(OP_MEM_BLOCK, 0, 0, aaddr, baddr, (int32_t)sz);
    node(OP_MEM_BLOCK, 0, 0, baddr, taddr, (int32_t)sz);
    (void)line;
}


/* functor-type -> deep-copy thunk registry (copy-construct into dst) */
static int fn_copy_sids[64];
static int fn_copy_thunks[64];
static int n_fn_copy;

static int build_copy_thunk(int functor_sid, int line) {
    for (int i = 0; i < n_fn_copy; i++)
        if (fn_copy_sids[i] == functor_sid) return fn_copy_thunks[i];
    if (TU->nfn == TU->fn_cap) {
        TU->fn_cap = TU->fn_cap ? TU->fn_cap * 2 : 32;
        TU->fns = realloc(TU->fns, (size_t)TU->fn_cap * sizeof(CppFunction));
    }
    int idx = TU->nfn++;
    CppFunction *nf = &TU->fns[idx];
    memset(nf, 0, sizeof(*nf));
    nf->core = -1;
    nf->extern_id = -1;
    nf->tpl_template = -1;
    nf->this_struct = -1;
    nf->defined = true;
    nf->ret = cpp_type_scalar(TY_VOID);
    nf->nparams = 2;
    {
        CppType vp = cpp_type_scalar(TY_VOID);
        vp.ptr = 1;
        vp.template_param = -1;
        nf->params[0].type = vp;
        snprintf(nf->params[0].name, sizeof(nf->params[0].name), "%s", "__cf_dst");
        nf->params[1].type = vp;
        snprintf(nf->params[1].name, sizeof(nf->params[1].name), "%s", "__cf_src");
    }
    CppType ft = cpp_type_scalar(TY_VOID);
    ft.struct_id = functor_sid;
    ft.template_param = -1;
    CppType fpt = ft;
    fpt.ptr = 1;
    /* F __cf_tmp = *(F *)__cf_src; */
    CppExpr *srcid = fn_mk_expr(CE_IDENT, line);
    snprintf(srcid->name, sizeof(srcid->name), "%s", "__cf_src");
    CppExpr *cast1 = fn_mk_expr(CE_CAST, line);
    cast1->type = fpt;
    cast1->a = srcid;
    CppExpr *deref1 = fn_mk_expr(CE_UN, line);
    deref1->op = TOP_STAR;
    deref1->a = cast1;
    CppStmt *decls = cpp_alloc(sizeof(CppStmt));
    memset(decls, 0, sizeof(*decls));
    decls->kind = CS_DECL;
    decls->decls = cpp_alloc(sizeof(CppDeclarator));
    memset(decls->decls, 0, sizeof(CppDeclarator));
    decls->ndecls = 1;
    snprintf(decls->decls->name, sizeof(decls->decls->name), "%s", "__cf_tmp");
    decls->decls->type = ft;
    decls->decls->init = deref1;
    decls->decls->nctor_args = -1;
    /* *(F *)__cf_dst = __cf_tmp; */
    CppExpr *dstid = fn_mk_expr(CE_IDENT, line);
    snprintf(dstid->name, sizeof(dstid->name), "%s", "__cf_dst");
    CppExpr *cast2 = fn_mk_expr(CE_CAST, line);
    cast2->type = fpt;
    cast2->a = dstid;
    CppExpr *deref2 = fn_mk_expr(CE_UN, line);
    deref2->op = TOP_STAR;
    deref2->a = cast2;
    CppExpr *tmpid = fn_mk_expr(CE_IDENT, line);
    snprintf(tmpid->name, sizeof(tmpid->name), "%s", "__cf_tmp");
    CppExpr *assign = fn_mk_expr(CE_ASSIGN, line);
    assign->op = TOP_ASSIGN;
    assign->a = deref2;
    assign->b = tmpid;
    CppStmt *exprs = cpp_alloc(sizeof(CppStmt));
    memset(exprs, 0, sizeof(*exprs));
    exprs->kind = CS_EXPR;
    exprs->expr = assign;
    CppStmt *blk = cpp_alloc(sizeof(CppStmt));
    memset(blk, 0, sizeof(*blk));
    blk->kind = CS_BLOCK;
    blk->body = cpp_alloc(sizeof(CppStmt *) * 2);
    blk->body[0] = decls;
    blk->body[1] = exprs;
    blk->nbody = 2;
    nf->body = blk;
    char want[128];
    snprintf(want, sizeof(want), "__cf_fncopy_%d", functor_sid);
    snprintf(nf->mangled, sizeof(nf->mangled), "%s", want);
    register_function_core(nf);
    if (n_fn_copy < 64) {
        fn_copy_sids[n_fn_copy] = functor_sid;
        fn_copy_thunks[n_fn_copy] = idx;
        n_fn_copy++;
    }
    return idx;
}

/* deep-copy a std::function object (48B block at srcaddr) into addr,
 * copying the stored functor storage when kind==1 */
static void function_deep_copy_into(uint16_t addr, uint16_t srcaddr, int line) {
    CppType u64z = cpp_type_scalar(TY_U64);
    CppType pt = cpp_type_scalar(TY_VOID);
    pt.ptr = 1;
    node(OP_MEM_BLOCK, 0, 0, addr, srcaddr, 48);
    uint16_t kind = load_at(add_off(srcaddr, 16), &u64z, 0);
    uint32_t plain = cf_new_label(line);
    uint32_t store_blk = cf_new_label(line);
    uint16_t isthunk = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, kind, const_int(1), 0);
    node(OP_BRZ, 0, 0, isthunk, WIRE_NONE, (int32_t)plain);
    uint16_t sdata = load_at(srcaddr, &pt, 0);
    uint16_t sz = load_at(add_off(srcaddr, 24), &u64z, 0);
    uint16_t tag = load_at(add_off(srcaddr, 40), &u64z, 0);
    uint16_t aws0[1] = {sz};
    CppType ats0[1] = {u64z};
    uint16_t blk = emit_extern_call("malloc", aws0, ats0, 1, line);
    for (int i = 0; i < n_fn_copy; i++) {
        uint32_t next = cf_new_label(line);
        uint16_t eq = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, tag,
                           const_int((int64_t)fn_copy_sids[i] + 1), 0);
        node(OP_BRZ, 0, 0, eq, WIRE_NONE, (int32_t)next);
        CppFunction *th = &TU->fns[fn_copy_thunks[i]];
        uint16_t fnw = node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                            (int32_t)th->core);
        node(OP_ARG, 0, 0, blk, WIRE_NONE, 8);
        node(OP_ARG, 0, 1, sdata, WIRE_NONE, 8);
        uint16_t cw = node(OP_CALL_IND, 0, 2, fnw, WIRE_NONE, 0);
        g_cf.nodes[cw].next = 0;
        if (core) core->has_calls = true;
        emit_jump(store_blk);
        emit_label(next);
    }
    {
        uint16_t aws[3] = {blk, sdata, sz};
        CppType ats[3] = {pt, pt, u64z};
        (void)emit_extern_call("memcpy", aws, ats, 3, line);
    }
    emit_label(store_blk);
    store_at(addr, &pt, 0, blk);
    uint32_t after = cf_new_label(line);
    emit_jump(after);
    emit_label(plain);
    emit_label(after);
}



/* ---- builtin std::bind / std::mem_fn ----
 * bind maker layout: {_M_fn@0 (48B std::function object),
 * _M_bound<i> slots..., _M_ph<i> i64 fields...}; the placeholder
 * pattern is packed into aux_int (4 bits per bound arg). The maker
 * builtin_fn_sig is the wrapped callable's signature.
 * mem_fn maker: {_M_mp@0 i64}; aux_int holds the compile-time member
 * pointer value (offset+1 for data, fn index+1 for functions) when
 * constructed from a designator, else -1. */
static bool type_is_bind_builtin(const CppType *t) {
    return t->struct_id >= 0 && t->struct_id < TU->nstruct &&
           TU->structs[t->struct_id].is_bind_builtin;
}
static bool type_is_memfn_builtin(const CppType *t) {
    return t->struct_id >= 0 && t->struct_id < TU->nstruct &&
           TU->structs[t->struct_id].is_memfn_builtin;
}

static int bind_placeholder_index(const CppType *t) {
    CppType tt = *t;
    tt.is_ref = 0;
    tt.ref_kind = 0;
    if (tt.struct_id < 0 || tt.ptr > 0 || tt.ndims > 0) return 0;
    CppStruct *s = &TU->structs[tt.struct_id];
    if (!strstr(s->name, "integral_constant")) return 0;
    if (s->ntpl_args < 2) return 0;
    if (s->tpl_args[0].base != TY_I32 && s->tpl_args[0].base != TY_I64) return 0;
    int64_t k = s->tpl_vals[1];
    return (k >= 1 && k <= 10) ? (int)k : 0;
}

static int make_bind_struct_in_lower(int fn_sig_id, CppType *bound_types,
                                     int *ph, int nbound) {
    /* dedup key in the maker name */
    char key[512];
    key[0] = '\0';
    {
        char one[128];
        CppFnSig *sg = &TU->fn_sigs[fn_sig_id - 1];
        type_key_rec(&sg->ret, one, sizeof(one), 0);
        strncat(key, one, sizeof(key) - strlen(key) - 1);
        for (int i = 0; i < sg->nparams; i++) {
            type_key_rec(&sg->params[i], one, sizeof(one), 0);
            strncat(key, ";", sizeof(key) - strlen(key) - 1);
            strncat(key, one, sizeof(key) - strlen(key) - 1);
        }
    }
    for (int i = 0; i < nbound; i++) {
        char one[128];
        type_key_rec(&bound_types[i], one, sizeof(one), 0);
        strncat(key, ";", sizeof(key) - strlen(key) - 1);
        strncat(key, one, sizeof(key) - strlen(key) - 1);
        char pb[8];
        snprintf(pb, sizeof(pb), "#%d", ph[i]);
        strncat(key, pb, sizeof(key) - strlen(key) - 1);
    }
    char name[640];
    snprintf(name, sizeof(name), "__cf_bind_%s", key);
    for (int i = 0; i < TU->nstruct; i++)
        if (!strcmp(TU->structs[i].name, name)) return i;
    if (TU->nstruct == TU->struct_cap) {
        TU->struct_cap = TU->struct_cap ? TU->struct_cap * 2 : 32;
        TU->structs = realloc(TU->structs, (size_t)TU->struct_cap * sizeof(CppStruct));
    }
    int id = TU->nstruct++;
    CppStruct *s = &TU->structs[id];
    memset(s, 0, sizeof(*s));
    cf_str_copy(s->name, sizeof(s->name), name);
    s->is_bind_builtin = true;
    s->builtin_fn_sig = fn_sig_id;
    s->vtable_off = -1;
    s->dtor_fn = -1;
    s->dep_proto = -1;
    s->dep_tmpl_param = -1;
    s->parent_struct = -1;
    s->tpl_template = -1;
    s->ir_id = (int)g_cf.struct_count++;
    if (s->ir_id >= MAX_STRUCTS) cpp_die(0, "cpp: too many structs");
    StructDef *def = &g_cf.structs[s->ir_id];
    memset(def, 0, sizeof(*def));
    snprintf(def->name, sizeof(def->name), "%s", s->name);
    /* field 0: the embedded std::function object */
    extern int cpp_make_function_struct_for(int fn_sig_id, bool packaged);
    int fn_sid = cpp_make_function_struct_for(fn_sig_id, false);
    CppType fnt = cpp_type_scalar(TY_VOID);
    fnt.struct_id = fn_sid;
    fnt.template_param = -1;
    s->nfields = 0;
    s->align = 8;
    s->size = 0;
    {
        CppField *f = &s->fields[s->nfields++];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", "_M_fn");
        f->type = fnt;
        f->offset = 0;
        f->size = 48;
        s->size = 48;
    }
    int phmask = 0;
    for (int i = 0; i < nbound; i++) {
        CppField *f = &s->fields[s->nfields++];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "_M_bound%d", i);
        CppType bt = bound_types[i];
        bt.is_ref = 0;
        bt.ref_kind = 0;
        if (ph[i]) bt = cpp_type_scalar(TY_I64);
        f->type = bt;
        f->size = cpp_type_size(&bt);
        if (f->size == 0) f->size = 8;
        uint32_t al = cpp_type_align(&bt);
        if (al == 0) al = 1;
        s->size = (s->size + al - 1) & ~(al - 1);
        f->offset = s->size;
        s->size += f->size;
        if (al > s->align) s->align = al;
        phmask |= (ph[i] & 0xF) << (4 * i);
        CppField *pf2 = &s->fields[s->nfields++];
        memset(pf2, 0, sizeof(*pf2));
        snprintf(pf2->name, sizeof(pf2->name), "_M_ph%d", i);
        pf2->type = cpp_type_scalar(TY_I64);
        pf2->size = 8;
        s->size = (s->size + 7) & ~7u;
        pf2->offset = s->size;
        s->size += 8;
    }
    s->size = (s->size + s->align - 1) & ~(s->align - 1);
    s->aux_int = phmask;
    register_struct_ir_lower(s);
    return id;
}

static int bind_ph_of(CppStruct *s, int i) {
    return (s->aux_int >> (4 * i)) & 0xF;
}

/* effective arg type for signature deduction: bind expressions
 * contribute their wrapped callable's result type */
static CppType bind_effective_type(CppType t) {
    t.is_ref = 0;
    t.ref_kind = 0;
    if (type_is_bind_builtin(&t)) {
        CppStruct *s = &TU->structs[t.struct_id];
        CppFnSig *sg = &TU->fn_sigs[s->builtin_fn_sig - 1];
        CppType r = sg->ret;
        r.is_ref = 0;
        r.ref_kind = 0;
        return r;
    }
    return t;
}

static CppValue bind_invoke(uint16_t addr, const CppType *type,
                            CppExpr **args, int nargs, int line);

static CppValue bind_construct(CppExpr **args, int nargs, int line) {
    if (nargs < 1) cpp_die(line, "std::bind requires a callable");
    int saved_noemit = noemit;
    noemit++;
    CppValue fprobe = lower_expr(args[0]);
    CppType bound_types[16];
    int ph[16];
    int nbound = nargs - 1;
    for (int i = 0; i < nbound; i++) {
        CppValue bv = lower_expr(args[1 + i]);
        bound_types[i] = bv.type;
        ph[i] = bind_placeholder_index(&bv.type);
    }
    noemit = saved_noemit;
    CppType ft = fprobe.type;
    ft.is_ref = 0;
    ft.ref_kind = 0;
    int sig_id = 0;
    if (type_is_function_builtin(&ft)) {
        sig_id = TU->structs[ft.struct_id].builtin_fn_sig;
    } else if (type_is_bind_builtin(&ft)) {
        sig_id = TU->structs[ft.struct_id].builtin_fn_sig;
    } else if (ft.fn_sig > 0 && ft.struct_id < 0) {
        sig_id = ft.fn_sig;
    } else if (ft.struct_id >= 0 && ft.ptr == 0) {
        /* functor: deduce the signature from operator() */
        CppType argt[16];
        for (int i = 0; i < nbound; i++)
            argt[i] = ph[i] ? cpp_type_scalar(TY_I64)
                            : bind_effective_type(bound_types[i]);
        CppFunction *method = find_method_full(ft.struct_id, "operator()",
                                               argt, nbound, 0, NULL);
        if (!method)
            method = try_member_template(ft.struct_id, "operator()", argt,
                                         nbound, args + 1, NULL, line);
        if (!method)
            cpp_die(line, "std::bind: callable has no viable operator()");
        CppFnSig nsig;
        memset(&nsig, 0, sizeof(nsig));
        nsig.ret = method->ret;
        int off = method->is_static_member ? 0 : 1;
        nsig.nparams = method->nparams - off;
        if (nsig.nparams < 0) nsig.nparams = 0;
        for (int i = 0; i < nsig.nparams && i < CPP_MAX_PARAMS; i++)
            nsig.params[i] = method->params[i + off].type;
        nsig.variadic = method->variadic;
        if (TU->nfn_sig == TU->fn_sig_cap) {
            TU->fn_sig_cap = TU->fn_sig_cap ? TU->fn_sig_cap * 2 : 16;
            TU->fn_sigs = realloc(TU->fn_sigs, (size_t)TU->fn_sig_cap * sizeof(CppFnSig));
        }
        sig_id = TU->nfn_sig + 1;
        TU->fn_sigs[TU->nfn_sig++] = nsig;
    } else {
        cpp_die(line, "std::bind: unsupported callable");
    }
    int msid = make_bind_struct_in_lower(sig_id, bound_types, ph, nbound);
    CppStruct *ms = &TU->structs[msid];
    CppType mtype = cpp_type_scalar(TY_VOID);
    mtype.struct_id = msid;
    mtype.template_param = -1;
    uint32_t sz = cpp_type_size(&mtype);
    uint32_t off = stack_alloc(sz ? sz : 8, cpp_type_align(&mtype));
    uint16_t addr = stack_addr(off);
    zero_fill(addr, sz, line);
    /* embedded std::function<F-sig> constructed from F */
    {
        extern int cpp_make_function_struct_for(int fn_sig_id, bool packaged);
        CppType fnt = cpp_type_scalar(TY_VOID);
        fnt.struct_id = cpp_make_function_struct_for(sig_id, false);
        fnt.template_param = -1;
        CppExpr *one[1] = {args[0]};
        function_construct_into(addr, &fnt, one, 1, line);
    }
    for (int i = 0; i < nbound && i < 16; i++) {
        if (ph[i]) continue;
        uint16_t slot = add_off(addr, (int32_t)ms->fields[1 + 2 * i].offset);
        CppValue bv = lower_expr(args[1 + i]);
        CppType bt = bound_types[i];
        bt.is_ref = 0;
        bt.ref_kind = 0;
        uint32_t bsz = cpp_type_size(&bt);
        if (bt.struct_id >= 0 && bt.ptr == 0 && bsz > 0) {
            uint16_t ssrc = bv.lvalue ? bv.addr : bv.wire;
            node(OP_MEM_BLOCK, 0, 0, slot, ssrc, (int32_t)bsz);
        } else {
            store_at(slot, &bt, 0, convert_wire(rvalue_of(bv), &bv.type, &bt, line));
        }
    }
    return make_value(addr, mtype);
}

static CppValue bind_invoke(uint16_t addr, const CppType *type,
                            CppExpr **args, int nargs, int line) {
    CppStruct *s = &TU->structs[type->struct_id];
    CppFnSig sigs = TU->fn_sigs[s->builtin_fn_sig - 1];
    uint16_t pwires[128];
    CppType ptypes[128];
    int np = 0;
    for (int i = 0; i < sigs.nparams; i++) {
        CppType pt2 = sigs.params[i];
        int phi = (i < 16) ? bind_ph_of(s, i) : 0;
        if (phi > 0) {
            if (phi > nargs)
                cpp_die(line, "std::bind placeholder argument missing");
            CppExpr *ae = args[phi - 1];
            if (pt2.is_ref) {
                pwires[np] = ref_arg_addr(&pt2, ae, line);
                ptypes[np] = pt2;
                ptypes[np].is_ref = 0;
                ptypes[np].ref_kind = 0;
                ptypes[np].ptr++;
            } else if (pt2.struct_id >= 0 && pt2.ptr == 0 && pt2.ndims == 0) {
                pwires[np] = copy_arg_addr(&pt2, ae, line);
                ptypes[np] = pt2;
                ptypes[np].ptr = 1;
            } else {
                CppValue av = lower_expr(ae);
                pwires[np] = convert_wire(rvalue_of(av), &av.type, &pt2, line);
                ptypes[np] = pt2;
            }
            np++;
            continue;
        }
        /* stored bound argument (or nested bind expression) */
        s = &TU->structs[type->struct_id];
        CppField *bf = &s->fields[1 + 2 * i];
        uint16_t slot = add_off(addr, (int32_t)bf->offset);
        CppType bt = bf->type;
        CppValue bv;
        if (type_is_refwrap(&bt)) {
            CppType pt9 = cpp_type_scalar(TY_VOID);
            pt9.ptr = 1;
            uint16_t pw9 = load_at(slot, &pt9, 0);
            CppType et9 = TU->structs[bt.struct_id].vec_elem;
            et9.is_ref = 0;
            et9.ref_kind = 0;
            bv = make_lvalue(pw9, et9);
            bt = et9;
        } else if (type_is_bind_builtin(&bt)) {
            bv = bind_invoke(slot, &bt, args, nargs, line);
        } else {
            bv = make_value(load_at(slot, &bt, 0), bt);
            bv.lvalue = true;
            bv.addr = slot;
        }
        if (pt2.is_ref) {
            if (bv.lvalue) {
                pwires[np] = bv.addr;
            } else {
                uint32_t tsz = cpp_type_size(&pt2);
                uint32_t toff = stack_alloc(tsz ? tsz : 8, cpp_type_align(&pt2));
                uint16_t ta = stack_addr(toff);
                if (pt2.struct_id >= 0 && pt2.ptr == 0 && bv.type.struct_id >= 0)
                    node(OP_MEM_BLOCK, 0, 0, ta, bv.wire, (int32_t)tsz);
                else
                    store_at(ta, &pt2, 0, convert_wire(bv.wire, &bv.type, &pt2, line));
                pwires[np] = ta;
            }
            ptypes[np] = pt2;
            ptypes[np].is_ref = 0;
            ptypes[np].ref_kind = 0;
            ptypes[np].ptr++;
        } else if (pt2.struct_id >= 0 && pt2.ptr == 0 && pt2.ndims == 0) {
            if (bv.lvalue) {
                pwires[np] = bv.addr;
            } else {
                pwires[np] = bv.wire;
            }
            ptypes[np] = pt2;
            ptypes[np].ptr = 1;
        } else {
            uint16_t w = bv.lvalue ? load_at(bv.addr, &bv.type, 0) : bv.wire;
            pwires[np] = convert_wire(w, &bv.type, &pt2, line);
            ptypes[np] = pt2;
        }
        np++;
    }
    s = &TU->structs[type->struct_id];
    CppType fnt = s->fields[0].type;
    return function_invoke_prepared(addr, &fnt, pwires, ptypes, np, line);
}

/* ---- std::mem_fn ---- */
static int make_memfn_struct_in_lower(int class_sid, int aux_val) {
    char name[256];
    snprintf(name, sizeof(name), "__cf_memfn_%d_%d", class_sid, aux_val);
    for (int i = 0; i < TU->nstruct; i++)
        if (!strcmp(TU->structs[i].name, name)) return i;
    if (TU->nstruct == TU->struct_cap) {
        TU->struct_cap = TU->struct_cap ? TU->struct_cap * 2 : 32;
        TU->structs = realloc(TU->structs, (size_t)TU->struct_cap * sizeof(CppStruct));
    }
    int id = TU->nstruct++;
    CppStruct *s = &TU->structs[id];
    memset(s, 0, sizeof(*s));
    snprintf(s->name, sizeof(s->name), "%s", name);
    s->is_memfn_builtin = true;
    s->aux_int = aux_val;
    s->vtable_off = -1;
    s->dtor_fn = -1;
    s->dep_proto = -1;
    s->dep_tmpl_param = -1;
    s->parent_struct = -1;
    s->tpl_template = -1;
    CppType ct = cpp_type_scalar(TY_VOID);
    ct.struct_id = class_sid;
    ct.template_param = -1;
    s->vec_elem = ct;
    s->ir_id = (int)g_cf.struct_count++;
    if (s->ir_id >= MAX_STRUCTS) cpp_die(0, "cpp: too many structs");
    StructDef *def = &g_cf.structs[s->ir_id];
    memset(def, 0, sizeof(*def));
    snprintf(def->name, sizeof(def->name), "%s", s->name);
    s->nfields = 1;
    CppField *f = &s->fields[0];
    memset(f, 0, sizeof(*f));
    snprintf(f->name, sizeof(f->name), "%s", "_M_mp");
    f->type = cpp_type_scalar(TY_I64);
    f->size = 8;
    f->offset = 0;
    s->align = 8;
    s->size = 8;
    register_struct_ir_lower(s);
    return id;
}

static CppValue mem_fn_construct(CppExpr **args, int nargs, int line) {
    if (nargs != 1) cpp_die(line, "std::mem_fn requires one argument");
    int64_t val = 0;
    CppType mpt;
    memset(&mpt, 0, sizeof(mpt));
    bool have = false;
    if (args[0]->kind == CE_UN && args[0]->op == TOP_AMP)
        have = try_member_ptr_value(args[0]->a, &val, &mpt);
    if (!have) {
        int sn = noemit;
        noemit++;
        CppValue pv = lower_expr(args[0]);
        noemit = sn;
        if (pv.type.is_member_ptr) {
            CppValue fv = lower_expr(args[0]);
            val = 0;
            (void)fv;
            /* runtime member-pointer value: maker encodes class only */
            int msid0 = make_memfn_struct_in_lower(pv.type.member_class, -1);
            CppType mt0 = cpp_type_scalar(TY_VOID);
            mt0.struct_id = msid0;
            mt0.template_param = -1;
            uint32_t off0 = stack_alloc(8, 8);
            uint16_t addr0 = stack_addr(off0);
            CppType i64t = cpp_type_scalar(TY_I64);
            store_at(addr0, &i64t, 0, rvalue_of(fv));
            return make_value(addr0, mt0);
        }
        cpp_die(line, "std::mem_fn requires a member pointer");
    }
    int enc = (mpt.is_member_ptr == 2) ? ((int)val | 0x40000000) : (int)val;
    int msid = make_memfn_struct_in_lower(mpt.member_class, enc);
    CppType mt = cpp_type_scalar(TY_VOID);
    mt.struct_id = msid;
    mt.template_param = -1;
    uint32_t off = stack_alloc(8, 8);
    uint16_t addr = stack_addr(off);
    CppType i64t = cpp_type_scalar(TY_I64);
    store_at(addr, &i64t, 0, const_int(val));
    return make_value(addr, mt);
}

static CppValue mem_fn_invoke(uint16_t addr, const CppType *type,
                              CppExpr **args, int nargs, int line) {
    (void)addr;
    CppStruct *s = &TU->structs[type->struct_id];
    int class_sid = s->vec_elem.struct_id;
    int aux = s->aux_int;
    if (aux < 0 || nargs < 1)
        cpp_die(line, "std::mem_fn on a runtime member pointer is not supported yet");
    if (nargs < 1) cpp_die(line, "std::mem_fn requires an object argument");
    CppValue ov = lower_expr(args[0]);
    uint16_t objaddr;
    if (ov.type.ptr > 0 && ov.type.struct_id == class_sid)
        objaddr = rvalue_of(ov);
    else
        objaddr = ov.lvalue ? ov.addr : ov.wire;
    if (aux & 0x40000000) {
        int fnidx = (aux & 0x3fffffff) - 1;
        if (fnidx >= 0 && fnidx < TU->nfn && TU->fns[fnidx].is_method) {
            CppFunction *method = &TU->fns[fnidx];
            uint16_t w = call_method_fn_sid(method,
                                            adjust_this(objaddr, class_sid, method->this_struct),
                                            args + 1, nargs - 1, line, class_sid);
            return wrap_call_result(method, w, line);
        }
    }
    /* data member: aux = offset + 1 */
    {
        uint32_t foff = (uint32_t)(aux - 1);
        CppStruct *cs = &TU->structs[class_sid];
        for (int i = 0; i < cs->nfields; i++) {
            if (cs->fields[i].offset == foff) {
                CppType ft2 = cs->fields[i].type;
                uint16_t fa = add_off(objaddr, (int32_t)foff);
                if (ft2.is_ref) {
                    CppType pt2 = ft2;
                    pt2.is_ref = 0;
                    pt2.ref_kind = 0;
                    pt2.ptr++;
                    return make_lvalue(load_at(fa, &pt2, 0), ft2);
                }
                return make_lvalue(fa, ft2);
            }
        }
    }
    cpp_die(line, "std::mem_fn: member not found");
    return make_value(WIRE_NONE, cpp_type_scalar(TY_VOID));
}

static bool type_is_refwrap(const CppType *t) {
    return t->struct_id >= 0 && t->struct_id < TU->nstruct &&
           TU->structs[t->struct_id].is_refwrap;
}

static void refwrap_construct_into(uint16_t addr, const CppType *type,
                                   CppExpr **args, int nargs, int line) {
    (void)type;
    CppType pt = cpp_type_scalar(TY_VOID);
    pt.ptr = 1;
    zero_fill(addr, 8, line);
    if (nargs == 0 || !args || !args[0]) return;
    int saved_noemit = noemit;
    noemit++;
    CppValue probe = lower_expr(args[0]);
    noemit = saved_noemit;
    if (type_is_refwrap(&probe.type)) {
        CppValue sv = lower_expr(args[0]);
        uint16_t saddr = sv.lvalue ? sv.addr : sv.wire;
        store_at(addr, &pt, 0, load_at(saddr, &pt, 0));
        return;
    }
    CppValue v = lower_expr(args[0]);
    uint16_t p;
    int k9 = args[0]->kind;
    bool lval_form = k9 == CE_IDENT || k9 == CE_SCOPE_IDENT || k9 == CE_MEMBER ||
                     k9 == CE_INDEX || k9 == CE_TERN ||
                     (k9 == CE_UN && args[0]->op == TOP_STAR);
    if (v.lvalue)
        p = v.addr;
    else if ((k9 == CE_IDENT || k9 == CE_SCOPE_IDENT) && find_fn_designator(args[0]))
        p = rvalue_of(v);
    else if (lval_form)
        p = lower_lvalue(args[0]).addr;
    else if (v.type.struct_id >= 0 && v.type.ptr == 0 && v.wire != WIRE_NONE)
        p = v.wire; /* struct prvalue: wire holds the temp address */
    else
        p = rvalue_of(v); /* designator / function pointer value */
    store_at(addr, &pt, 0, p);
}


/* ---- builtin insert iterators (back/front/insert/istream/ostream) ---- */
static bool type_is_insert_iter(const CppType *t) {
    return t->struct_id >= 0 && t->struct_id < TU->nstruct &&
           TU->structs[t->struct_id].is_insert_iter;
}

static void istream_iter_extract(uint16_t addr, const CppType *type, int line);

static void insert_iter_construct_into(uint16_t addr, const CppType *type,
                                       CppExpr **args, int nargs, int line) {
    CppStruct *s = &TU->structs[type->struct_id];
    int kind = s->aux_int;
    uint32_t sz = cpp_type_size(type);
    zero_fill(addr, sz, line);
    CppType pt = cpp_type_scalar(TY_VOID);
    pt.ptr = 1;
    if (nargs >= 1 && args[0]) {
        int sn9 = noemit;
        noemit++;
        CppValue pv9 = lower_expr(args[0]);
        noemit = sn9;
        if (type_is_insert_iter(&pv9.type) && pv9.type.struct_id == type->struct_id) {
            CppValue sv9 = lower_expr(args[0]);
            uint16_t sa9 = sv9.lvalue ? sv9.addr : sv9.wire;
            node(OP_MEM_BLOCK, 0, 0, addr, sa9, (int32_t)sz);
            return;
        }
    }
    if (kind == 4) {
        /* istream_iterator: default is the EOF iterator */
        CppType i64t = cpp_type_scalar(TY_I64);
        store_at(add_off(addr, (int32_t)s->fields[2].offset), &i64t, 0, const_int(1));
        if (nargs >= 1 && args[0]) {
            CppValue sv = lower_expr(args[0]);
            uint16_t saddr = sv.lvalue ? sv.addr : sv.wire;
            store_at(addr, &pt, 0, saddr);
            store_at(add_off(addr, (int32_t)s->fields[2].offset), &i64t, 0, const_int(0));
            istream_iter_extract(addr, type, line);
        }
        return;
    }
    if (kind == 5) {
        if (nargs >= 1 && args[0]) {
            CppValue sv = lower_expr(args[0]);
            uint16_t saddr = sv.lvalue ? sv.addr : sv.wire;
            store_at(addr, &pt, 0, saddr);
        }
        if (nargs >= 2 && args[1]) {
            CppValue dv = lower_expr(args[1]);
            store_at(add_off(addr, (int32_t)s->fields[1].offset), &pt, 0, rvalue_of(dv));
        }
        return;
    }
    /* back/front/insert: first argument is the container (by ref) */
    if (nargs >= 1 && args[0]) {
        CppValue cv = lower_lvalue(args[0]);
        store_at(addr, &pt, 0, cv.addr);
    }
    if (kind == 3 && nargs >= 2 && args[1]) {
        CppValue iv = lower_expr(args[1]);
        CppField *f1 = &s->fields[1];
        store_at(add_off(addr, (int32_t)f1->offset), &f1->type, 0, rvalue_of(iv));
    }
}

static void istream_iter_extract(uint16_t addr, const CppType *type, int line) {
    CppStruct *s = &TU->structs[type->struct_id];
    CppType pt = cpp_type_scalar(TY_VOID);
    pt.ptr = 1;
    CppType i64t = cpp_type_scalar(TY_I64);
    uint16_t stream = load_at(addr, &pt, 0);
    uint32_t done = cf_new_label(line);
    uint16_t isnull = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, stream, const_int(0), 0);
    node(OP_BRNZ, 0, 0, isnull, WIRE_NONE, (int32_t)done);
    /* already at end (pos past buffer or failed state): mark EOF and
     * keep the previous value, like libstdc++'s sentry-failed extract */
    {
        uint16_t pos9 = ss_load_pos(stream);
        uint16_t sz9 = vec_load_size(stream);
        uint16_t atend = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GE, pos9, sz9, 0);
        uint16_t st9 = ss_load_state(stream);
        uint16_t failed9 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                                node(OP_AND, FLAG_PURE, 0, st9, const_int(4), 0),
                                const_int(0), 0);
        uint16_t skip9 = node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, atend, failed9, 0);
        uint32_t doext = cf_new_label(line);
        node(OP_BRZ, 0, 0, skip9, WIRE_NONE, (int32_t)doext);
        store_at(add_off(addr, (int32_t)s->fields[2].offset), &i64t, 0, const_int(1));
        emit_jump(done);
        emit_label(doext);
    }
    {
        CppType vt = s->fields[1].type;
        CppValue lv = make_lvalue(add_off(addr, (int32_t)s->fields[1].offset), vt);
        ss_extract_value(stream, &lv, line);
        uint16_t state = ss_load_state(stream);
        uint16_t fail = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                             node(OP_AND, FLAG_PURE, 0, state, const_int(4), 0),
                             const_int(0), 0);
        CppType boolt = cpp_type_scalar(TY_BOOL);
        uint16_t fv = convert_wire(fail, &boolt, &i64t, line);
        store_at(add_off(addr, (int32_t)s->fields[2].offset), &i64t, 0, fv);
    }
    emit_label(done);
}

static void insert_iter_assign(uint16_t addr, const CppType *type, CppValue *rv,
                               int line) {
    CppStruct *s = &TU->structs[type->struct_id];
    int kind = s->aux_int;
    CppType pt = cpp_type_scalar(TY_VOID);
    pt.ptr = 1;
    if (kind == 5) {
        uint16_t stream = load_at(addr, &pt, 0);
        ss_insert_formatted(stream, rv, line);
        uint16_t delim = load_at(add_off(addr, (int32_t)s->fields[1].offset), &pt, 0);
        uint32_t done = cf_new_label(line);
        uint16_t isn = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, delim, const_int(0), 0);
        node(OP_BRZ, 0, 0, isn, WIRE_NONE, (int32_t)done);
        CppType ct = cpp_type_scalar(TY_I8);
        ct.ptr = 1;
        ct.template_param = -1;
        CppValue dv = make_value(delim, ct);
        ss_insert_formatted(stream, &dv, line);
        emit_label(done);
        return;
    }
    uint16_t cont = load_at(addr, &pt, 0);
    CppType cont_t = s->vec_elem;
    CppStruct *cs = &TU->structs[cont_t.struct_id];
    CppType *elem = &cs->vec_elem;
    cur_core_uses_vector = true;
    if (kind == 1) {
        vec_push_back(cont, elem, rv, line);
        return;
    }
    if (kind == 2) {
        uint16_t temp = seq_materialize(elem, rv, line);
        uint16_t sz = vec_load_size(cont);
        vec_reserve(cont, elem, node(OP_ADD, FLAG_PURE, 0, sz, const_int(1), 0), line);
        seq_shift_up(cont, elem, const_int(0), line);
        seq_store_elem_at(cont, elem, const_int(0), temp);
        vec_set_size(cont, node(OP_ADD, FLAG_PURE, 0, sz, const_int(1), 0));
        return;
    }
    if (kind == 3) {
        CppField *f1 = &s->fields[1];
        uint16_t pos = load_at(add_off(addr, (int32_t)f1->offset), &f1->type, 0);
        uint16_t temp = seq_materialize(elem, rv, line);
        uint16_t diff = node(OP_SUB, FLAG_PURE, 0, pos, vec_load_data(cont, elem), 0);
        uint16_t idx = cpp_type_size(elem) > 1
                           ? node(OP_SDIV, FLAG_PURE, 0, diff,
                                  const_int((int64_t)cpp_type_size(elem)), 0)
                           : diff;
        uint16_t sz = vec_load_size(cont);
        vec_reserve(cont, elem, node(OP_ADD, FLAG_PURE, 0, sz, const_int(1), 0), line);
        seq_shift_up(cont, elem, idx, line);
        seq_store_elem_at(cont, elem, idx, temp);
        vec_set_size(cont, node(OP_ADD, FLAG_PURE, 0, sz, const_int(1), 0));
        return;
    }
    cpp_die(line, "unsupported insert-iterator assignment");
}

/* ---- builtin std::regex (POSIX regcomp/regexec) ---- */
extern int cpp_make_regex_struct_for(void);
extern int cpp_make_match_results_for(CppType iter);

static void regex_count_marks(uint16_t saddr, CppType *chart, uint16_t *out_marks, int line) {
    /* count capturing groups: '(' outside classes, honoring escapes */
    CppType u64z = cpp_type_scalar(TY_U64);
    CppType i64z = cpp_type_scalar(TY_I64);
    uint16_t data = vec_load_data(saddr, chart);
    uint16_t sz = vec_load_size(saddr);
    uint32_t idxoff = stack_alloc(8, 8);
    uint32_t cntoff = stack_alloc(8, 8);
    uint32_t intoff = stack_alloc(8, 8);
    store_at(stack_addr(idxoff), &u64z, 0, const_int(0));
    store_at(stack_addr(cntoff), &u64z, 0, const_int(0));
    store_at(stack_addr(intoff), &u64z, 0, const_int(0));
    uint32_t loop = cf_new_label(line);
    uint32_t done = cf_new_label(line);
    emit_label(loop);
    uint16_t idx = load_at(stack_addr(idxoff), &u64z, 0);
    uint16_t lt = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, idx, sz, 0);
    node(OP_BRZ, 0, 0, lt, WIRE_NONE, (int32_t)done);
    uint16_t ch = load_at(node(OP_ADD, FLAG_PURE, 0, data, idx, 0), chart, 0);
    uint16_t inch = load_at(stack_addr(intoff), &u64z, 0);
    uint16_t is_bs = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, ch, const_int('\\'), 0);
    uint16_t is_lb = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, ch, const_int('['), 0);
    uint16_t is_rb = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, ch, const_int(']'), 0);
    uint16_t is_lp = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, ch, const_int('('), 0);
    /* if backslash: skip next char (idx += 2) */
    uint32_t skip2 = cf_new_label(line);
    uint32_t normal = cf_new_label(line);
    uint16_t inclass = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, inch, const_int(0), 0);
    uint16_t do_bs = node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, is_bs,
                          node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, inch, const_int(0), 0), 0);
    node(OP_BRNZ, 0, 0, do_bs, WIRE_NONE, (int32_t)skip2);
    /* '[' enters class when not in class */
    uint16_t do_lb = node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, is_lb,
                          node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, inch, const_int(0), 0), 0);
    uint32_t setin = cf_new_label(line);
    node(OP_BRNZ, 0, 0, do_lb, WIRE_NONE, (int32_t)setin);
    emit_jump(normal);
    emit_label(setin);
    store_at(stack_addr(intoff), &u64z, 0, const_int(1));
    emit_jump(normal);
    emit_label(skip2);
    store_at(stack_addr(idxoff), &u64z, 0, node(OP_ADD, FLAG_PURE, 0, idx, const_int(2), 0));
    emit_jump(loop);
    emit_label(normal);
    /* ']' exits class */
    uint32_t after_rb = cf_new_label(line);
    uint16_t do_rb = node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, is_rb, inclass, 0);
    node(OP_BRNZ, 0, 0, do_rb, WIRE_NONE, (int32_t)after_rb);
    /* '(' counts when not in class */
    uint32_t cntlbl = cf_new_label(line);
    uint16_t do_lp = node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, is_lp,
                          node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, inch, const_int(0), 0), 0);
    node(OP_BRNZ, 0, 0, do_lp, WIRE_NONE, (int32_t)cntlbl);
    emit_jump(after_rb);
    emit_label(cntlbl);
    {
        uint16_t cur = load_at(stack_addr(cntoff), &u64z, 0);
        store_at(stack_addr(cntoff), &u64z, 0, node(OP_ADD, FLAG_PURE, 0, cur, const_int(1), 0));
    }
    emit_label(after_rb);
    {
        uint16_t cur2 = load_at(stack_addr(idxoff), &u64z, 0);
        store_at(stack_addr(idxoff), &u64z, 0, node(OP_ADD, FLAG_PURE, 0, cur2, const_int(1), 0));
    }
    emit_jump(loop);
    emit_label(done);
    *out_marks = load_at(stack_addr(cntoff), &u64z, 0);
    (void)i64z;
}

static void regex_construct_into(uint16_t addr, CppExpr **args, int nargs, int line) {
    CppType chart = str_elem_type();
    CppType u64z = cpp_type_scalar(TY_U64);
    store_at(add_off(addr, 24), &u64z, 0, const_int(16)); /* ECMAScript */
    if (nargs >= 1 && args[0]) {
        int saved_noemit = noemit;
        noemit++;
        CppValue probe = lower_expr(args[0]);
        noemit = saved_noemit;
        if (type_is_string(&probe.type)) {
            CppValue sv = lower_expr(args[0]);
            vec_copy_assign(addr, sv.lvalue ? sv.addr : sv.wire, &chart, line);
        } else {
            CppValue pv = lower_expr(args[0]);
            str_assign_cstr(addr, rvalue_of(pv), line);
        }
    }
    if (nargs >= 2 && args[1]) {
        CppValue fv = lower_expr(args[1]);
        store_at(add_off(addr, 24), &u64z, 0, convert_wire(rvalue_of(fv), &fv.type, &u64z, line));
    }
    uint16_t marks;
    regex_count_marks(addr, &chart, &marks, line);
    store_at(add_off(addr, 32), &u64z, 0, marks);
}

static uint16_t regex_exec_common(uint16_t sptr, uint16_t maddr, uint16_t readdr,
                                  bool full_match, int line) {
    CppType chart = str_elem_type();
    CppType cpt = chart;
    cpt.ptr = 1;
    CppType pt2 = cpp_type_scalar(TY_VOID);
    pt2.ptr = 1;
    CppType u64z = cpp_type_scalar(TY_U64);
    CppType i32z = cpp_type_scalar(TY_I32);
    uint16_t pat = vec_load_data(readdr, &chart);
    uint16_t flags = load_at(add_off(readdr, 24), &u64z, 0);
    uint16_t cflags = const_int(1); /* REG_EXTENDED */
    uint16_t is_icase = node(OP_AND, FLAG_PURE | FLAG_BOOL, 0,
                             node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, flags, const_int(0), 0),
                             node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                                  node(OP_AND, FLAG_PURE, 0, flags, const_int(1), 0), const_int(0), 0), 0);
    /* icase bit (1) overlaps ECMAScript(16) check below instead: use bit 1 value */
    (void)is_icase;
    uint16_t aws0[2] = {const_int(1), const_int(128)};
    CppType ats0[2] = {u64z, u64z};
    uint16_t buf = emit_extern_call("calloc", aws0, ats0, 2, line);
    uint16_t aws[3] = {buf, pat, cflags};
    CppType ats[3] = {pt2, cpt, i32z};
    uint16_t rc = emit_extern_call("regcomp", aws, ats, 3, line);
    uint16_t pm;
    {
        uint16_t aws1[2] = {const_int(1), const_int(128)};
        pm = emit_extern_call("calloc", aws1, ats0, 2, line);
    }
    uint16_t aws2[5] = {buf, sptr, const_int(16), pm, const_int(0)};
    CppType ats2[5] = {pt2, cpt, i32z, pt2, i32z};
    uint16_t rc2 = emit_extern_call("regexec", aws2, ats2, 5, line);
    uint16_t matched = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, rc2, const_int(0), 0);
    matched = node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, matched,
                   node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, rc, const_int(0), 0), 0);
    if (full_match) {
        uint16_t aws3[1] = {sptr};
        CppType ats3[1] = {cpt};
        uint16_t slen = emit_extern_call("strlen", aws3, ats3, 1, line);
        uint16_t so0 = load_at(pm, &i32z, 0);
        uint16_t eo0 = load_at(add_off(pm, 4), &i32z, 0);
        uint16_t full2 = node(OP_AND, FLAG_PURE | FLAG_BOOL, 0,
            node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, so0, const_int(0), 0),
            node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, eo0,
                  convert_wire(slen, &u64z, &i32z, line), 0), 0);
        matched = node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, matched, full2, 0);
    }
    if (maddr != WIRE_NONE) {
        /* fill subject + count + so/eo arrays */
        str_assign_cstr(maddr, sptr, line);
        uint32_t cntoff = stack_alloc(8, 8);
        store_at(stack_addr(cntoff), &u64z, 0, const_int(0));
        for (int gi = 0; gi < 16; gi++) {
            uint16_t so = load_at(add_off(pm, gi * 8), &i32z, 0);
            uint16_t eo = load_at(add_off(pm, gi * 8 + 4), &i32z, 0);
            store_at(add_off(maddr, 32 + gi * 8), &u64z, 0,
                     convert_wire(so, &i32z, &u64z, line));
            store_at(add_off(maddr, 160 + gi * 8), &u64z, 0,
                     convert_wire(eo, &i32z, &u64z, line));
            uint32_t isn = cf_new_label(line);
            uint16_t n56 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, so, const_int(-1), 0);
            node(OP_BRNZ, 0, 0, n56, WIRE_NONE, (int32_t)isn);
            store_at(stack_addr(cntoff), &u64z, 0, const_int(gi + 1));
            emit_label(isn);
        }
        {
            uint16_t cntw = load_at(stack_addr(cntoff), &u64z, 0);
            uint32_t usem = cf_new_label(line);
            uint32_t done2 = cf_new_label(line);
            node(OP_BRNZ, 0, 0, matched, WIRE_NONE, (int32_t)usem);
            emit_jump(done2);
            emit_label(usem);
            store_at(add_off(maddr, 24), &u64z, 0, cntw);
            emit_jump(done2);
            emit_label(done2);
        }
        /* no-match: count stays whatever it was; libstdc++ leaves the
         * match_results empty-sized (size() of a failed search is 0
         * only if it was freshly default-constructed or reset) */
    }
    return matched;
}

static void vec_resize(uint16_t addr, const CppType *elem, uint16_t nwire,
                       CppValue *val, int line) {
    vec_reserve(addr, elem, nwire, line);
    uint16_t data = vec_load_data(addr, elem);
    uint32_t idxoff = stack_alloc(8, 8);
    uint16_t idxaddr = stack_addr(idxoff);
    CppType u64 = cpp_type_scalar(TY_U64);
    store_at(idxaddr, &u64, 0, vec_load_size(addr));
    uint32_t loop_label = cf_new_label(line);
    uint32_t end_label = cf_new_label(line);
    emit_label(loop_label);
    uint16_t idx = load_at(idxaddr, &u64, 0);
    uint16_t lt = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, idx, nwire, 0);
    node(OP_BRZ, 0, 0, lt, WIRE_NONE, (int32_t)end_label);
    uint16_t dst = node(OP_ADD, FLAG_PURE, 0, data, scale_index(idx, cpp_type_size(elem)), 0);
    if (val) {
        if (elem->struct_id >= 0 && elem->ptr == 0) {
            uint16_t src = val->lvalue ? val->addr : val->wire;
            node(OP_MEM_BLOCK, 0, 0, dst, src, (int32_t)cpp_type_size(elem));
        } else {
            store_at(dst, elem, 0, convert_wire(rvalue_of(*val), &val->type, elem, line));
        }
    } else {
        store_at(dst, elem, 0, convert_wire(const_int(0), &u64, elem, line));
    }
    uint16_t nidx = node(OP_ADD, FLAG_PURE, 0, idx, const_int(1), 0);
    store_at(idxaddr, &u64, 0, nidx);
    emit_jump(loop_label);
    emit_label(end_label);
    vec_set_size(addr, nwire);
}

static uint16_t vec_elem_addr_at(uint16_t addr, const CppType *elem, uint16_t idx) {
    uint16_t data = vec_load_data(addr, elem);
    return node(OP_ADD, FLAG_PURE, 0, data, scale_index(idx, cpp_type_size(elem)), 0);
}

static void vec_check_index(uint16_t addr, uint16_t idx, int line) {
    uint16_t sz = vec_load_size(addr);
    uint16_t bad = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HS, idx, sz, 0);
    uint32_t ok = cf_new_label(line);
    node(OP_BRZ, 0, 0, bad, WIRE_NONE, (int32_t)ok);
    emit_extern_call("abort", NULL, NULL, 0, line);
    node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, 0);
    emit_label(ok);
}

static void collect_type_ns(const CppType *t, int *out, int *n, int maxout) {
    if (*n >= maxout) return;
    if (t->struct_id >= 0 && t->struct_id < TU->nstruct) {
        int ns = TU->structs[t->struct_id].ns_id;
        for (int i = 0; i < *n; i++)
            if (out[i] == ns) return;
        out[(*n)++] = ns;
    }
    if (t->ptr > 0) {
        CppType e = *t;
        e.ptr--;
        collect_type_ns(&e, out, n, maxout);
    } else if (t->ndims > 0) {
        CppType e = elem_type(t);
        collect_type_ns(&e, out, n, maxout);
    }
}

/* ---- operator-function invocation (free functions) ---- */
static CppFunction *find_operator_free(const char *opname, CppType *argt, int nargs) {
    CppFunction *best = NULL;
    int best_score = 1 << 28;
    for (int i = 0; i < TU->nfn; i++) {
        CppFunction *fn = &TU->fns[i];
        if (fn->is_method || strcmp(fn->name, opname)) continue;
        int min_args = fn->nparams;
        while (min_args > 0 && fn->params[min_args - 1].deflt) min_args--;
        if (!fn->variadic && (nargs < min_args || nargs > fn->nparams)) continue;
        int score = 0;
        for (int a = 0; a < nargs && a < fn->nparams; a++)
            score += arg_type_score(&fn->params[a].type, &argt[a]);
        if (score < best_score) {
            best_score = score;
            best = fn;
        }
    }
    return best;
}

/* Invoke a free function with already-parsed argument expressions.
 * When has_first is set, args[0] is skipped and first_wire is passed
 * instead (used for stream operators, whose stream argument is fake). */
static uint16_t invoke_free_exprs(CppFunction *fn, CppExpr **args, int nargs,
                                  uint16_t first_wire, bool has_first, int line) {
    uint16_t wires[128];
    CppType types[128];
    int nw = 0;
    int argi = 0;
    uint16_t out_addr = WIRE_NONE;
    if (ret_by_value_struct(fn) && !has_first) {
        uint32_t sz = cpp_type_size(&fn->ret);
        uint32_t ooff = stack_alloc(sz, cpp_type_align(&fn->ret));
        out_addr = stack_addr(ooff);
        wires[nw] = out_addr;
        types[nw] = cpp_type_scalar(TY_VOID);
        types[nw].ptr = 1;
        nw++;
    }
    for (int i = 0; i < fn->nparams; i++) {
        CppParam *p = &fn->params[i];
        if (has_first && i == 0) {
            wires[nw] = first_wire;
            types[nw] = p->type;
            nw++;
            continue;
        }
        int ai = has_first ? argi + 1 : argi;
        if (ai < nargs) {
            argi++;
            if (p->type.is_ref) {
                wires[nw] = ref_arg_addr(&p->type, args[ai], line);
                types[nw] = p->type;
                types[nw].is_ref = 0;
                types[nw].ptr++;
                nw++;
            } else if (param_by_value_struct(&p->type)) {
                wires[nw] = copy_arg_addr(&p->type, args[ai], line);
                types[nw] = p->type;
                types[nw].ptr = 1;
                nw++;
            } else if (p->type.ndims > 0) {
                CppValue lv = lower_lvalue(args[ai]);
                wires[nw] = lv.addr;
                types[nw] = decay_type(&p->type);
                nw++;
            } else {
                CppValue v = lower_expr(args[ai]);
                uint16_t w = rvalue_of(v);
                CppType pt = p->type;
                {
                    uint16_t dw;
                    if (lambda_to_fnptr_designator(&v.type, &pt, &dw, line)) w = dw;
                    else if (pt.ptr == 0 && pt.ndims == 0)
                        w = convert_wire(w, &v.type, &pt, line);
                }
                wires[nw] = w;
                types[nw] = pt;
                nw++;
            }
        } else if (p->deflt) {
            CppValue v = lower_expr(p->deflt);
            wires[nw] = convert_wire(rvalue_of(v), &v.type, &p->type, line);
            types[nw] = p->type;
            nw++;
        } else {
            wires[nw] = const_int(0);
            types[nw] = p->type;
            nw++;
        }
    }
    {
        VaTail tails[128];
        int ntails = 0;
        bool vah = fn_has_va_hidden(fn);
        for (int i = (has_first ? argi + 1 : fn->nparams); i < nargs; i++) {
            if (vah) {
                CppValue v = lower_expr(args[i]);
                uint16_t tw = v.lvalue ? v.addr : v.wire;
                if (v.type.struct_id >= 0 && v.type.ptr == 0 && v.type.ndims == 0 && !v.lvalue) tw = v.wire;
                tails[ntails].wire = tw;
                tails[ntails].type = v.type;
                ntails++;
            } else {
                CppValue v = lower_expr(args[i]);
                wires[nw] = rvalue_of(v);
                types[nw] = v.type;
                nw++;
            }
        }
        if (vah) {
            uint16_t gpa, fpa;
            build_va_areas(tails, ntails, line, &gpa, &fpa);
            CppType vpt = cpp_type_scalar(TY_VOID);
            vpt.ptr = 1;
            wires[nw] = gpa; types[nw] = vpt; nw++;
            wires[nw] = fpa; types[nw] = vpt; nw++;
        }
    }
    CppType ret = fn->ret;
    if (fn->is_ctor) ret = cpp_type_scalar(TY_VOID);
    if (fn->defined && fn->core >= 0 && !fn->defaulted) {
        CppType rt = ret;
        if (ret.is_ref) { rt.is_ref = 0; rt.ptr++; }
        if (ret_by_value_struct(fn)) rt = cpp_type_scalar(TY_VOID);
        uint16_t cw = emit_call(OP_CORE_CALL, fn->core, &rt, wires, types, nw, nw, false, line);
        return out_addr != WIRE_NONE ? out_addr : cw;
    }
    if (fn->defaulted) {
        if (out_addr != WIRE_NONE) zero_fill(out_addr, cpp_type_size(&ret), line);
        return out_addr != WIRE_NONE ? out_addr : const_int(0);
    }
    int ext = extern_for_function(fn);
    return emit_call(OP_EXTERN_CALL, ext, &ret, wires, types, nw, fn->nparams, fn->variadic, line);
}

static const char *binop_symbol(int op) {
    switch (op) {
    case TOP_PLUS: return "+";
    case TOP_MINUS: return "-";
    case TOP_STAR: return "*";
    case TOP_SLASH: return "/";
    case TOP_PERCENT: return "%";
    case TOP_EQ: return "==";
    case TOP_NE: return "!=";
    case TOP_LT: return "<";
    case TOP_GT: return ">";
    case TOP_LE: return "<=";
    case TOP_GE: return ">=";
    case TOP_LSHIFT: return "<<";
    case TOP_RSHIFT: return ">>";
    case TOP_AMP: return "&";
    case TOP_PIPE: return "|";
    case TOP_CARET: return "^";
    default: return NULL;
    }
}

static CppType approx_ret_type(CppFunction *fn) {
    CppType t = fn->ret;
    if (t.is_ref) {
        t.is_ref = 0;
        t.ref_kind = 0;
        if (t.ptr > 0 && fn->is_method == false) { /* ref return: referred type */
            /* ret encoding for refs from free functions keeps ptr as-is;
             * strip one level only when the reference was to a value */
        }
    }
    return t;
}

static bool type_is_class(const CppType *t) {
    return t->struct_id >= 0 && t->ptr == 0 && t->ndims == 0 && !t->is_ref &&
           !t->is_member_ptr;
}


/* ---- builtin reverse iterators ---- */
static int find_reviter_struct(const CppType *elem) {
    for (int i = 0; i < TU->nstruct; i++) {
        if (!TU->structs[i].is_reviter) continue;
        CppType *re = &TU->structs[i].vec_elem;
        if (re->base == elem->base && re->ptr == elem->ptr && re->ndims == elem->ndims &&
            re->struct_id == elem->struct_id && re->is_ref == elem->is_ref)
            return i;
    }
    return -1;
}

static CppValue make_reviter_value(uint16_t ptr_wire, const CppType *elem, int line) {
    (void)line;
    int sid = find_reviter_struct(elem);
    if (sid < 0) cpp_die(line, "internal: reverse iterator type not found");
    uint32_t off = stack_alloc(8, 8);
    uint16_t addr = stack_addr(off);
    CppType pt = vec_data_type(elem);
    store_at(addr, &pt, 0, ptr_wire);
    CppType rt = cpp_type_scalar(TY_VOID);
    rt.struct_id = sid;
    return make_value(addr, rt);
}

static bool type_is_reviter(const CppType *t) {
    return t->struct_id >= 0 && t->ptr == 0 && t->ndims == 0 &&
           TU->structs[t->struct_id].is_reviter;
}

static uint16_t reviter_ptr_of(CppValue v, const CppType *elem) {
    uint16_t addr = v.lvalue ? v.addr : v.wire;
    CppType pt = vec_data_type(elem);
    return load_at(addr, &pt, 0);
}


/* ---- builtin std::list/set/map (array-backed storage) ----
 * list keeps insertion order; set/map keep elements sorted by key
 * (binary search + memmove insert). Storage layout matches vector
 * (data/size/capacity) so the vec_* helpers apply. */
static bool type_is_list(const CppType *t) {
    return t->struct_id >= 0 && t->ptr == 0 && t->ndims == 0 &&
           TU->structs[t->struct_id].is_list;
}
static bool type_is_set(const CppType *t) {
    return t->struct_id >= 0 && t->ptr == 0 && t->ndims == 0 &&
           TU->structs[t->struct_id].is_set;
}
static bool type_is_map(const CppType *t) {
    return t->struct_id >= 0 && t->ptr == 0 && t->ndims == 0 &&
           TU->structs[t->struct_id].is_map;
}
static bool type_is_forward_list(const CppType *t) {
    return t->struct_id >= 0 && t->ptr == 0 && t->ndims == 0 &&
           TU->structs[t->struct_id].is_forward_list;
}
static bool type_is_deque(const CppType *t) {
    return t->struct_id >= 0 && t->ptr == 0 && t->ndims == 0 &&
           TU->structs[t->struct_id].is_deque;
}
static bool type_is_seq(const CppType *t) {
    return type_is_list(t) || type_is_set(t) || type_is_map(t) ||
           type_is_forward_list(t) || type_is_deque(t) ||
           (t->struct_id >= 0 && t->ptr == 0 && t->ndims == 0 &&
            (TU->structs[t->struct_id].is_queue || TU->structs[t->struct_id].is_stack ||
             TU->structs[t->struct_id].is_priority_queue));
}

static uint16_t seq_elem_addr(uint16_t addr, const CppType *elem, uint16_t idx) {
    return node(OP_ADD, FLAG_PURE, 0, vec_load_data(addr, elem),
                scale_index(idx, cpp_type_size(elem)), 0);
}

static uint16_t seq_materialize(const CppType *t, CppValue *v, int line) {
    uint32_t sz = cpp_type_size(t);
    if (sz == 0) sz = 8;
    uint32_t off = stack_alloc(sz, cpp_type_align(t));
    uint16_t a = stack_addr(off);
    if (t->struct_id >= 0 && t->ptr == 0 && t->ndims == 0) {
        if (TU->structs[t->struct_id].is_string &&
            !(v->type.struct_id >= 0 && TU->structs[v->type.struct_id].is_string)) {
            if ((v->type.ptr > 0 && v->type.base == TY_I8) || v->type.ndims > 0) {
                zero_fill(a, sz, line);
                str_assign_cstr(a, rvalue_of(*v), line);
                return a;
            }
            cpp_die(line, "string keys must be std::string values here");
        }
        uint16_t src = v->lvalue ? v->addr : v->wire;
        node(OP_MEM_BLOCK, 0, 0, a, src, (int32_t)sz);
    } else {
        store_at(a, t, 0, convert_wire(rvalue_of(*v), &v->type, t, line));
    }
    return a;
}

/* compare key stored at addr_a (as *kt) with key at addr_b; returns
 * wire for `a < b` (TOP_LT) or `a == b` (TOP_EQ) */
static uint16_t seq_key_compare(uint16_t a_addr, uint16_t b_addr, const CppType *kt,
                                int op, int line) {
    if (kt->struct_id >= 0 && kt->ptr == 0 && kt->ndims == 0 &&
        TU->structs[kt->struct_id].is_string) {
        CppValue av = make_lvalue(a_addr, *kt);
        CppValue bv = make_lvalue(b_addr, *kt);
        CppType cpt = str_elem_type();
        cpt.ptr = 1;
        uint16_t aws[2] = {str_ptr_of(av), str_ptr_of(bv)};
        CppType ats[2] = {cpt, cpt};
        uint16_t r = emit_extern_call("strcmp", aws, ats, 2, line);
        {
            CppType i32t = cpp_type_scalar(TY_I32);
            CppType i64t = cpp_type_scalar(TY_I64);
            r = convert_wire(r, &i32t, &i64t, line);
        }
        uint8_t cc = op == TOP_LT ? CC_LT : CC_EQ;
        return node(OP_CMP, FLAG_PURE | FLAG_BOOL, cc, r, const_int(0), 0);
    }
    if (kt->struct_id >= 0 && kt->ptr == 0 && !kt->is_ref)
        cpp_die(line, "ordering on struct keys is not supported yet for set/map");
    uint16_t lw = load_at(a_addr, kt, 0);
    uint16_t rw = load_at(b_addr, kt, 0);
    CppType res;
    return binop_wire(op, lw, kt, rw, kt, &res, line);
}

/* binary search: stores lower_bound index of key (at key_addr) into
 * the stack slot at idx_off */
static void seq_lower_bound(uint16_t addr, const CppType *elem, const CppType *kt,
                            uint16_t key_addr, uint32_t idx_off, int line) {
    CppType u64 = cpp_type_scalar(TY_U64);
    uint32_t lo_off = stack_alloc(8, 8), hi_off = stack_alloc(8, 8),
             mid_off = stack_alloc(8, 8);
    store_at(stack_addr(lo_off), &u64, 0, const_int(0));
    store_at(stack_addr(hi_off), &u64, 0, vec_load_size(addr));
    uint32_t loop_lbl = cf_new_label(line), done_lbl = cf_new_label(line);
    emit_label(loop_lbl);
    uint16_t lo = load_at(stack_addr(lo_off), &u64, 0);
    uint16_t hi = load_at(stack_addr(hi_off), &u64, 0);
    uint16_t lt = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, lo, hi, 0);
    node(OP_BRZ, 0, 0, lt, WIRE_NONE, (int32_t)done_lbl);
    uint16_t mid = node(OP_SDIV, FLAG_PURE, 0, node(OP_ADD, FLAG_PURE, 0, lo, hi, 0),
                        const_int(2), 0);
    store_at(stack_addr(mid_off), &u64, 0, mid);
    uint16_t eaddr = seq_elem_addr(addr, elem, mid);
    /* for maps the key (pair.first) sits at offset 0 of the element */
    uint16_t cmpw = seq_key_compare(eaddr, key_addr, kt, TOP_LT, line);
    uint32_t else_lbl = cf_new_label(line);
    node(OP_BRZ, 0, 0, cmpw, WIRE_NONE, (int32_t)else_lbl);
    store_at(stack_addr(lo_off), &u64, 0, node(OP_ADD, FLAG_PURE, 0, mid, const_int(1), 0));
    emit_jump(loop_lbl);
    emit_label(else_lbl);
    store_at(stack_addr(hi_off), &u64, 0, mid);
    emit_jump(loop_lbl);
    emit_label(done_lbl);
    store_at(stack_addr(idx_off), &u64, 0, load_at(stack_addr(lo_off), &u64, 0));
}

/* memmove elements [idx, size) one slot up; caller reserved capacity */
static void seq_shift_up_n(uint16_t addr, const CppType *elem, uint16_t idx,
                           uint16_t nshift, int line) {
    CppType u64 = cpp_type_scalar(TY_U64);
    uint32_t esz = cpp_type_size(elem);
    uint16_t sz = vec_load_size(addr);
    uint16_t cnt = node(OP_SUB, FLAG_PURE, 0, sz, idx, 0);
    uint32_t done = cf_new_label(line);
    uint16_t nz = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, cnt, const_int(0), 0);
    node(OP_BRZ, 0, 0, nz, WIRE_NONE, (int32_t)done);
    uint16_t dst = node(OP_ADD, FLAG_PURE, 0, vec_load_data(addr, elem),
                        scale_index(node(OP_ADD, FLAG_PURE, 0, idx, nshift, 0), esz), 0);
    uint16_t src = seq_elem_addr(addr, elem, idx);
    uint16_t bytes = node(OP_MUL, FLAG_PURE, 0, cnt, const_int((int64_t)esz), 0);
    uint16_t aws[3] = {dst, src, bytes};
    CppType ats[3] = {cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_VOID), u64};
    ats[0].ptr = 1;
    ats[1].ptr = 1;
    emit_extern_call("memmove", aws, ats, 3, line);
    emit_label(done);
}

static void seq_shift_up(uint16_t addr, const CppType *elem, uint16_t idx, int line) {
    seq_shift_up_n(addr, elem, idx, const_int(1), line);
}

static void seq_store_elem_at(uint16_t addr, const CppType *elem, uint16_t idx,
                              uint16_t elem_temp_addr) {
    uint16_t dst = seq_elem_addr(addr, elem, idx);
    if (elem->struct_id >= 0 && elem->ptr == 0 && elem->ndims == 0) {
        node(OP_MEM_BLOCK, 0, 0, dst, elem_temp_addr, (int32_t)cpp_type_size(elem));
    } else {
        store_at(dst, elem, 0, load_at(elem_temp_addr, elem, 0));
    }
}

/* store one pair/product field, handling std::string fields */
static bool type_is_pair_or_tuple(const CppType *t) {
    return t->struct_id >= 0 && t->ptr == 0 &&
           (TU->structs[t->struct_id].is_pair || TU->structs[t->struct_id].is_tuple);
}

/* copy one pair/tuple field with conversion to the destination type */
static void tuple_copy_field(uint16_t dst_field, const CppType *df_type,
                             uint16_t src_field, const CppType *sf_type, int line) {
    CppType de = *df_type;
    de.is_ref = 0;
    de.ref_kind = 0;
    if (de.struct_id >= 0 && de.ptr == 0 && de.ndims == 0 &&
        sf_type->struct_id == de.struct_id && sf_type->ptr == 0) {
        node(OP_MEM_BLOCK, 0, 0, dst_field, src_field, (int32_t)cpp_type_size(&de));
        return;
    }
    if (de.struct_id >= 0 && de.ptr == 0 && de.ndims == 0 &&
        TU->structs[de.struct_id].is_string && type_is_string(sf_type)) {
        CppType chart = str_elem_type();
        vec_copy_assign(dst_field, src_field, &chart, line);
        return;
    }
    uint16_t vw = load_at(src_field, sf_type, 0);
    store_at(dst_field, &de, 0, convert_wire(vw, sf_type, &de, line));
}

/* elementwise converting construction pair/tuple -> pair/tuple */
static void tuple_elementwise_init(uint16_t dst, const CppType *dt,
                                   uint16_t src, const CppType *st, int line) {
    CppStruct *ds = &TU->structs[dt->struct_id];
    CppStruct *ss = &TU->structs[st->struct_id];
    int n = ds->nfields < ss->nfields ? ds->nfields : ss->nfields;
    for (int i = 0; i < n; i++) {
        CppField *df = &ds->fields[i];
        CppField *sf = &ss->fields[i];
        tuple_copy_field(add_off(dst, (int32_t)df->offset), &df->type,
                         add_off(src, (int32_t)sf->offset), &sf->type, line);
    }
}

static void seq_store_field_init(uint16_t dest, const CppType *ft, CppExpr *expr, int line) {
    if (ft->struct_id >= 0 && ft->ptr == 0 && ft->ndims == 0 &&
        TU->structs[ft->struct_id].is_string) {
        CppValue fv = lower_expr(expr);
        if (fv.type.struct_id >= 0 && TU->structs[fv.type.struct_id].is_string) {
            CppType chart = str_elem_type();
            vec_copy_assign(dest, fv.lvalue ? fv.addr : fv.wire, &chart, line);
        } else {
            str_assign_cstr(dest, rvalue_of(fv), line);
        }
        return;
    }
    store_init(dest, ft, expr, line);
}

/* 1 iff idx is in bounds and elem[idx]'s key equals the key at
 * key_addr. Short-circuits so empty containers never dereference. */
static uint16_t seq_found_at(uint16_t addr, const CppType *elem, const CppType *kt,
                             uint16_t idx, uint16_t key_addr, int line) {
    CppType u64 = cpp_type_scalar(TY_U64);
    uint32_t slot = stack_alloc(8, 8);
    store_at(stack_addr(slot), &u64, 0, const_int(0));
    uint16_t inb = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, idx,
                        vec_load_size(addr), 0);
    uint32_t done = cf_new_label(line);
    node(OP_BRZ, 0, 0, inb, WIRE_NONE, (int32_t)done);
    uint16_t eaddr = seq_elem_addr(addr, elem, idx);
    uint16_t eqw = seq_key_compare(eaddr, key_addr, kt, TOP_EQ, line);
    store_at(stack_addr(slot), &u64, 0, eqw);
    emit_label(done);
    return load_at(stack_addr(slot), &u64, 0);
}

/* Insert *elem_temp (a full element) keeping sorted order. Stores the
 * final index into idx_off and whether it was inserted into found_off
 * (either may be 0 to skip). Returns iterator wire to the element. */
static uint16_t seq_insert_sorted(uint16_t addr, const CppType *elem, const CppType *kt,
                                  uint16_t elem_temp_addr, uint32_t idx_off,
                                  uint32_t found_off, int line, bool allow_dup) {
    CppType u64 = cpp_type_scalar(TY_U64);
    uint32_t my_idx = idx_off ? idx_off : stack_alloc(8, 8);
    seq_lower_bound(addr, elem, kt, elem_temp_addr, my_idx, line);
    uint16_t idx = load_at(stack_addr(my_idx), &u64, 0);
    uint16_t sz = vec_load_size(addr);
    uint16_t found = seq_found_at(addr, elem, kt, idx, elem_temp_addr, line);
    if (found_off) store_at(stack_addr(found_off), &u64, 0, found);
    uint32_t have_lbl = cf_new_label(line);
    if (allow_dup) {
        /* advance past existing equal keys (upper bound insertion) */
        uint32_t loop_lbl = cf_new_label(line);
        uint32_t done_lbl = cf_new_label(line);
        emit_label(loop_lbl);
        uint16_t idx2 = load_at(stack_addr(my_idx), &u64, 0);
        uint16_t sz2 = vec_load_size(addr);
        uint16_t inb = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, idx2, sz2, 0);
        node(OP_BRZ, 0, 0, inb, WIRE_NONE, (int32_t)done_lbl);
        uint16_t f2 = seq_found_at(addr, elem, kt, idx2, elem_temp_addr, line);
        node(OP_BRZ, 0, 0, f2, WIRE_NONE, (int32_t)done_lbl);
        store_at(stack_addr(my_idx), &u64, 0,
                 node(OP_ADD, FLAG_PURE, 0, idx2, const_int(1), 0));
        emit_jump(loop_lbl);
        emit_label(done_lbl);
    } else {
        node(OP_BRNZ, 0, 0, found, WIRE_NONE, (int32_t)have_lbl);
    }
    vec_reserve(addr, elem, node(OP_ADD, FLAG_PURE, 0, sz, const_int(1), 0), line);
    idx = load_at(stack_addr(my_idx), &u64, 0);
    seq_shift_up(addr, elem, idx, line);
    seq_store_elem_at(addr, elem, idx, elem_temp_addr);
    vec_set_size(addr, node(OP_ADD, FLAG_PURE, 0, sz, const_int(1), 0));
    emit_label(have_lbl);
    /* recompute the index slot in case the caller passed its own */
    if (idx_off) store_at(stack_addr(idx_off), &u64, 0, load_at(stack_addr(my_idx), &u64, 0));
    return seq_elem_addr(addr, elem, load_at(stack_addr(my_idx), &u64, 0));
}

static uint16_t seq_erase_at(uint16_t addr, const CppType *elem, uint16_t idx, int line) {
    CppType u64 = cpp_type_scalar(TY_U64);
    uint32_t esz = cpp_type_size(elem);
    uint16_t sz = vec_load_size(addr);
    uint16_t tail = node(OP_SUB, FLAG_PURE, 0, sz, node(OP_ADD, FLAG_PURE, 0, idx, const_int(1), 0), 0);
    uint32_t done = cf_new_label(line);
    uint16_t nz = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, tail, const_int(0), 0);
    node(OP_BRZ, 0, 0, nz, WIRE_NONE, (int32_t)done);
    uint16_t dst = seq_elem_addr(addr, elem, idx);
    uint16_t src = node(OP_ADD, FLAG_PURE, 0, vec_load_data(addr, elem),
                        scale_index(node(OP_ADD, FLAG_PURE, 0, idx, const_int(1), 0), esz), 0);
    uint16_t bytes = node(OP_MUL, FLAG_PURE, 0, tail, const_int((int64_t)esz), 0);
    uint16_t aws[3] = {dst, src, bytes};
    CppType ats[3] = {cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_VOID), u64};
    ats[0].ptr = 1;
    ats[1].ptr = 1;
    emit_extern_call("memmove", aws, ats, 3, line);
    emit_label(done);
    vec_set_size(addr, node(OP_SUB, FLAG_PURE, 0, sz, const_int(1), 0));
    return seq_elem_addr(addr, elem, idx);
}



static void materialize_initializer_list(uint16_t addr, int sid, CppExpr *init, int line) {
    CppType *elem = &TU->structs[sid].vec_elem;
    uint32_t esz = cpp_type_size(elem);
    int n = init && init->kind == CE_INITLIST ? init->nargs : 0;
    uint32_t aoff = stack_alloc((uint32_t)(n > 0 ? n : 1) * (esz ? esz : 8),
                                cpp_type_align(elem));
    uint16_t aaddr = stack_addr(aoff);
    if (n > 0) {
        zero_fill(aaddr, (uint32_t)n * (esz ? esz : 8), line);
        for (int i = 0; i < n; i++)
            store_init(add_off(aaddr, (int32_t)((uint32_t)i * esz)), elem,
                       init->args[i], line);
    }
    CppType pt = *elem;
    pt.is_ref = 0;
    pt.ptr++;
    pt.ndims = 0;
    pt.is_decayed = 0;
    store_at(addr, &pt, 0, aaddr);
    CppType u64 = cpp_type_scalar(TY_U64);
    store_at(addr, &u64, 8, const_int(n));
    store_at(addr, &u64, 16, const_int(n));
}

static uint16_t seq_equals(uint16_t aaddr, uint16_t baddr, const CppType *elem, int line) {
    CppType u64 = cpp_type_scalar(TY_U64);
    uint32_t res_off = stack_alloc(8, 8), i_off = stack_alloc(8, 8);
    store_at(stack_addr(res_off), &u64, 0, const_int(1));
    store_at(stack_addr(i_off), &u64, 0, const_int(0));
    uint32_t loop_lbl = cf_new_label(line), done_lbl = cf_new_label(line),
             fail_lbl = cf_new_label(line);
    uint16_t szsame = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                           vec_load_size(aaddr), vec_load_size(baddr), 0);
    node(OP_BRZ, 0, 0, szsame, WIRE_NONE, (int32_t)fail_lbl);
    emit_jump(loop_lbl);
    emit_label(loop_lbl);
    uint16_t iw = load_at(stack_addr(i_off), &u64, 0);
    uint16_t cnd = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, iw, vec_load_size(aaddr), 0);
    node(OP_BRZ, 0, 0, cnd, WIRE_NONE, (int32_t)done_lbl);
    uint16_t ea = seq_elem_addr(aaddr, elem, iw);
    uint16_t eb = seq_elem_addr(baddr, elem, iw);
    uint16_t eqw;
    if (elem->struct_id >= 0 && TU->structs[elem->struct_id].is_pair) {
        CppStruct *ps = &TU->structs[elem->struct_id];
        CppType *kfirst = &ps->vec_elem;
        CppType *ksecond = &ps->vec_elem2;
        uint16_t eqk = seq_key_compare(ea, eb, kfirst, TOP_EQ, line);
        uint16_t eqv = seq_key_compare(add_off(ea, (int32_t)ps->fields[1].offset),
                                       add_off(eb, (int32_t)ps->fields[1].offset),
                                       ksecond, TOP_EQ, line);
        eqw = node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, eqk, eqv, 0);
    } else {
        eqw = seq_key_compare(ea, eb, elem, TOP_EQ, line);
    }
    node(OP_BRZ, 0, 0, eqw, WIRE_NONE, (int32_t)fail_lbl);
    store_at(stack_addr(i_off), &u64, 0, node(OP_ADD, FLAG_PURE, 0, iw, const_int(1), 0));
    emit_jump(loop_lbl);
    emit_label(fail_lbl);
    store_at(stack_addr(res_off), &u64, 0, const_int(0));
    emit_label(done_lbl);
    uint16_t rv = load_at(stack_addr(res_off), &u64, 0);
    return node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, rv, const_int(1), 0);
}

static uint16_t seq_call_cmp2(CppFunction *fn, uint16_t this_addr, uint16_t a_addr,
                              uint16_t b_addr, const CppType *elem, int line) {
    uint16_t wires[4];
    CppType types[4];
    int nw = 0;
    uint16_t out_addr = WIRE_NONE;
    if (ret_by_value_struct(fn)) {
        uint32_t sz = cpp_type_size(&fn->ret);
        uint32_t ooff = stack_alloc(sz, cpp_type_align(&fn->ret));
        out_addr = stack_addr(ooff);
        wires[nw] = out_addr;
        types[nw] = cpp_type_scalar(TY_VOID);
        types[nw].ptr = 1;
        nw++;
    }
    wires[nw] = this_addr;
    types[nw] = fn->params[0].type;
    nw++;
    uint16_t addrs[2] = {a_addr, b_addr};
    for (int i = 1; i < fn->nparams && nw < 4; i++) {
        CppParam *p = &fn->params[i];
        uint16_t ea = addrs[i - 1 < 2 ? i - 1 : 0];
        (void)elem;
        if (p->type.is_ref) {
            wires[nw] = ea;
            types[nw] = p->type;
            types[nw].is_ref = 0;
            types[nw].ref_kind = 0;
            types[nw].ptr++;
        } else if (param_by_value_struct(&p->type)) {
            wires[nw] = ea;
            types[nw] = p->type;
            types[nw].ptr = 1;
        } else {
            wires[nw] = load_at(ea, &p->type, 0);
            types[nw] = p->type;
        }
        nw++;
    }
    CppType rt = fn->ret;
    if (ret_by_value_struct(fn)) rt = cpp_type_scalar(TY_VOID);
    uint16_t cw;
    if (fn->defined && fn->core >= 0 && !fn->defaulted) {
        cw = emit_call(OP_CORE_CALL, fn->core, &rt, wires, types, nw, nw, false, line);
    } else {
        int ext = extern_for_function(fn);
        cw = emit_call(OP_EXTERN_CALL, ext, &fn->ret, wires, types, nw, fn->nparams, fn->variadic, line);
    }
    return out_addr != WIRE_NONE ? out_addr : cw;
}


/* ---- builtin std::bitset<N> ---- */
static bool type_is_bitset(const CppType *t) {
    return t->struct_id >= 0 && t->ptr == 0 && t->ndims == 0 &&
           TU->structs[t->struct_id].is_bitset;
}
static bool type_is_bitref(const CppType *t) {
    return t->struct_id >= 0 && t->ptr == 0 && t->ndims == 0 &&
           TU->structs[t->struct_id].is_bitref;
}

static int bitset_words(int sid) {
    CppStruct *s = &TU->structs[sid];
    int w = s->fields[0].type.dims[0];
    if (w < 0) {
        int64_t n = s->aux_n;
        if (n < 0 && s->fields[0].type.size_expr) {
            int64_t v;
            if (cpp_const_eval_expr(s->fields[0].type.size_expr, &v)) n = v;
        }
        w = (int)((n + 63) / 64);
        if (w < 1) w = 1;
        s->fields[0].type.dims[0] = w;
        if (s->aux_n < 0) s->aux_n = n;
    }
    return w;
}

static uint64_t bitset_lastmask(int sid) {
    int64_t n = TU->structs[sid].aux_n;
    if (n < 0) return ~0ULL;
    if (n == 0) return 0;
    int r = (int)(n % 64);
    return r == 0 ? ~0ULL : ((1ULL << r) - 1ULL);
}

static uint16_t bitset_popcount64(uint16_t x) {
    CppType u64 = cpp_type_scalar(TY_U64);
    uint32_t tmp_off = stack_alloc(8, 8), cnt_off = stack_alloc(8, 8),
             i_off = stack_alloc(8, 8);
    store_at(stack_addr(tmp_off), &u64, 0, x);
    store_at(stack_addr(cnt_off), &u64, 0, const_int(0));
    store_at(stack_addr(i_off), &u64, 0, const_int(0));
    uint32_t loop_lbl = cf_new_label(0), done_lbl = cf_new_label(0);
    emit_label(loop_lbl);
    uint16_t iw = load_at(stack_addr(i_off), &u64, 0);
    uint16_t cnd = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, iw, const_int(64), 0);
    node(OP_BRZ, 0, 0, cnd, WIRE_NONE, (int32_t)done_lbl);
    uint16_t tmp = load_at(stack_addr(tmp_off), &u64, 0);
    uint16_t bit = node(OP_AND, FLAG_PURE, 0, tmp, const_int(1), 0);
    uint16_t cnt = load_at(stack_addr(cnt_off), &u64, 0);
    store_at(stack_addr(cnt_off), &u64, 0, node(OP_ADD, FLAG_PURE, 0, cnt, bit, 0));
    store_at(stack_addr(tmp_off), &u64, 0,
             node(OP_LSR_IMM, FLAG_PURE, 1, tmp, WIRE_NONE, 0));
    store_at(stack_addr(i_off), &u64, 0, node(OP_ADD, FLAG_PURE, 0, iw, const_int(1), 0));
    emit_jump(loop_lbl);
    emit_label(done_lbl);
    return load_at(stack_addr(cnt_off), &u64, 0);
}

static uint16_t bitset_word_load(uint16_t addr, int w) {
    CppType u64 = cpp_type_scalar(TY_U64);
    return load_at(add_off(addr, w * 8), &u64, 0);
}
static void bitset_word_store(uint16_t addr, int w, uint16_t v) {
    CppType u64 = cpp_type_scalar(TY_U64);
    store_at(add_off(addr, w * 8), &u64, 0, v);
}

/* test bit at runtime position posw; returns 0/1 wire */
static uint16_t bitset_test_bit_w(uint16_t addr, uint16_t posw) {
    CppType u64 = cpp_type_scalar(TY_U64);
    uint16_t widx = node(OP_LSR_IMM, FLAG_PURE, 6, posw, WIRE_NONE, 0);
    uint16_t bidx = node(OP_AND, FLAG_PURE, 0, posw, const_int(63), 0);
    uint16_t wa = node(OP_ADD, FLAG_PURE, 0, addr, scale_index(widx, 8), 0);
    uint16_t word = load_at(wa, &u64, 0);
    uint16_t sh = node(OP_LSR, FLAG_PURE, 0, word, bidx, 0);
    return node(OP_AND, FLAG_PURE, 0, sh, const_int(1), 0);
}

/* set/clear bit at runtime position posw by valw (0/1 wire) */
static void bitset_set_bit_w(uint16_t addr, uint16_t posw, uint16_t valw) {
    CppType u64 = cpp_type_scalar(TY_U64);
    uint16_t widx = node(OP_LSR_IMM, FLAG_PURE, 6, posw, WIRE_NONE, 0);
    uint16_t bidx = node(OP_AND, FLAG_PURE, 0, posw, const_int(63), 0);
    uint16_t wa = node(OP_ADD, FLAG_PURE, 0, addr, scale_index(widx, 8), 0);
    uint16_t mask = node(OP_SHL, FLAG_PURE, 0, const_int(1), bidx, 0);
    uint16_t word = load_at(wa, &u64, 0);
    uint16_t setv = node(OP_OR, FLAG_PURE, 0, word, mask, 0);
    uint16_t clrv = node(OP_AND, FLAG_PURE, 0, word,
                         node(OP_BITNOT, FLAG_PURE, 0, mask, WIRE_NONE, 0), 0);
    uint16_t nw = node3(OP_MUX, FLAG_PURE, 0, setv, clrv, valw, 0);
    store_at(wa, &u64, 0, nw);
}

static uint16_t bitset_to_string_value(int sid, uint16_t addr, int line) {
    CppType chart = str_elem_type();
    uint32_t soff = stack_alloc(24, 8);
    uint16_t saddr = stack_addr(soff);
    zero_fill(saddr, 24, line);
    int64_t n = TU->structs[sid].aux_n;
    CppType i64 = cpp_type_scalar(TY_I64);
    uint32_t i_off = stack_alloc(8, 8);
    store_at(stack_addr(i_off), &i64, 0, const_int(n - 1));
    uint32_t loop_lbl = cf_new_label(line), done_lbl = cf_new_label(line);
    emit_label(loop_lbl);
    uint16_t iw = load_at(stack_addr(i_off), &i64, 0);
    uint16_t cnd = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GE, iw, const_int(0), 0);
    node(OP_BRZ, 0, 0, cnd, WIRE_NONE, (int32_t)done_lbl);
    uint16_t bit = bitset_test_bit_w(addr, iw);
    uint16_t cw = node3(OP_MUX, FLAG_PURE, 0, const_int('1'), const_int('0'), bit, 0);
    CppValue cv = make_value(cw, chart);
    vec_push_back(saddr, &chart, &cv, line);
    store_at(stack_addr(i_off), &i64, 0, node(OP_SUB, FLAG_PURE, 0, iw, const_int(1), 0));
    emit_jump(loop_lbl);
    emit_label(done_lbl);
    store_at(node(OP_ADD, FLAG_PURE, 0, vec_load_data(saddr, &chart),
                  vec_load_size(saddr), 0),
             &chart, 0, const_int(0));
    return saddr;
}

static void bitset_construct(uint16_t addr, int sid, CppExpr **args, int nargs, int line) {
    CppStruct *s = &TU->structs[sid];
    int W = bitset_words(sid);
    zero_fill(addr, (uint32_t)s->size, line);
    if (nargs < 1) return;
    CppType u64 = cpp_type_scalar(TY_U64);
    if (args[0]->kind == CE_STR && nargs < 2) {
        const char *str = args[0]->name;
        int64_t len = (int64_t)args[0]->slen;
        int64_t n = s->aux_n;
        int64_t lim = len < n ? len : n;
        bool bad = false;
        for (int64_t pos = 0; pos < lim; pos++) {
            char c = str[len - 1 - pos];
            if (c != '0' && c != '1') bad = true;
        }
        if (bad && has_named_struct("runtime_error"))
            throw_std_exception("runtime_error", "bitset::bitset: bad character", line);
        for (int w = 0; w < W; w++) {
            uint64_t m = 0;
            for (int64_t pos = (int64_t)w * 64; pos < lim && pos < (int64_t)(w + 1) * 64; pos++)
                if (str[len - 1 - pos] == '1') m |= 1ULL << (pos % 64);
            if (m) bitset_word_store(addr, w, const_int((int64_t)m));
        }
        return;
    }
    noemit++;
    CppValue probe = lower_expr(args[0]);
    noemit--;
    bool isstr = type_is_string(&probe.type) ||
                 (probe.type.ptr > 0 && probe.type.base == TY_I8) ||
                 probe.type.ndims > 0;
    if (!isstr) {
        CppValue v = lower_expr(args[0]);
        if (probe.type.struct_id >= 0 && probe.type.ptr == 0) {
            uint16_t ssrc = v.lvalue ? v.addr : v.wire;
            node(OP_MEM_BLOCK, 0, 0, addr, ssrc, (int32_t)s->size);
            return;
        }
        store_at(addr, &u64, 0, convert_wire(rvalue_of(v), &v.type, &u64, line));
        return;
    }
    CppValue v = lower_expr(args[0]);
    uint16_t lenw, dataw;
    if (type_is_string(&v.type)) {
        uint16_t sa = v.lvalue ? v.addr : v.wire;
        CppType chart = str_elem_type();
        lenw = vec_load_size(sa);
        dataw = vec_load_data(sa, &chart);
    } else {
        CppType cpt = cpp_type_scalar(TY_I8);
        cpt.ptr = 1;
        uint16_t vw = rvalue_of(v);
        uint16_t aws[1] = {vw};
        CppType ats[1] = {cpt};
        lenw = emit_extern_call("strlen", aws, ats, 1, line);
        dataw = vw;
    }
    CppType i64 = cpp_type_scalar(TY_I64);
    /* optional pos/count/zero/one arguments */
    uint16_t pos0w = const_int(0), cntw = lenw;
    uint16_t zerow = const_int('0'), onew = const_int('1');
    if (nargs >= 2) {
        CppValue pv2 = lower_expr(args[1]);
        pos0w = convert_wire(rvalue_of(pv2), &pv2.type, &i64, line);
    }
    if (has_named_struct("out_of_range")) {
        uint32_t ok_lbl = cf_new_label(line);
        uint16_t oor = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HI, pos0w, lenw, 0);
        node(OP_BRZ, 0, 0, oor, WIRE_NONE, (int32_t)ok_lbl);
        throw_std_exception("out_of_range", "bitset::bitset: pos > size", line);
        emit_label(ok_lbl);
    }
    {
        uint16_t remain = node(OP_SUB, FLAG_PURE, 0, lenw, pos0w, 0);
        uint16_t rng = (nargs >= 3) ? remain : remain;
        if (nargs >= 3) {
            CppValue cv2 = lower_expr(args[2]);
            uint16_t want = convert_wire(rvalue_of(cv2), &cv2.type, &i64, line);
            uint16_t lt3 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, want, rng, 0);
            rng = node3(OP_MUX, FLAG_PURE, 0, want, rng, lt3, 0);
        }
        uint16_t neg3 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, rng, const_int(0), 0);
        cntw = node3(OP_MUX, FLAG_PURE, 0, const_int(0), rng, neg3, 0);
    }
    if (nargs >= 4) {
        CppValue zv = lower_expr(args[3]);
        zerow = convert_wire(rvalue_of(zv), &zv.type, &i64, line);
    }
    if (nargs >= 5) {
        CppValue ov2 = lower_expr(args[4]);
        onew = convert_wire(rvalue_of(ov2), &ov2.type, &i64, line);
    }
    uint32_t pos_off = stack_alloc(8, 8);
    store_at(stack_addr(pos_off), &i64, 0, const_int(0));
    uint32_t loop_lbl = cf_new_label(line), done_lbl = cf_new_label(line);
    emit_label(loop_lbl);
    uint16_t posw = load_at(stack_addr(pos_off), &i64, 0);
    uint16_t c1 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, posw, const_int(s->aux_n), 0);
    uint16_t c2 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, posw, cntw, 0);
    uint16_t both = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                         node(OP_MUL, FLAG_PURE, 0, c1, c2, 0), const_int(0), 0);
    node(OP_BRZ, 0, 0, both, WIRE_NONE, (int32_t)done_lbl);
    uint16_t idx = node(OP_SUB, FLAG_PURE, 0,
                        node(OP_SUB, FLAG_PURE, 0, lenw, pos0w, 0), node(OP_ADD, FLAG_PURE, 0, posw, const_int(1), 0), 0);
    CppType chart = cpp_type_scalar(TY_I8);
    uint16_t caddr = node(OP_ADD, FLAG_PURE, 0, dataw, idx, 0);
    uint16_t cw = load_at(caddr, &chart, 0);
    uint16_t isone = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, cw, onew, 0);
    uint16_t iszero = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, cw, zerow, 0);
    uint16_t badc = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                         node(OP_OR, FLAG_PURE, 0, isone, iszero, 0), const_int(0), 0);
    {
        uint32_t ok_lbl = cf_new_label(line);
        node(OP_BRZ, 0, 0, badc, WIRE_NONE, (int32_t)ok_lbl);
        if (has_named_struct("runtime_error"))
            throw_std_exception("runtime_error", "bitset::bitset: bad character", line);
        emit_label(ok_lbl);
    }
    bitset_set_bit_w(addr, posw, isone);
    store_at(stack_addr(pos_off), &i64, 0, node(OP_ADD, FLAG_PURE, 0, posw, const_int(1), 0));
    emit_jump(loop_lbl);
    emit_label(done_lbl);
}

/* shift src bitset by posw bits into dst (left when dir>0, right when <0);
 * dst must not alias src; caller zeroes dst first */
static void bitset_shift_into(uint16_t dst, uint16_t src, int sid, uint16_t posw,
                              int dir, int line) {
    (void)line;
    CppType u64 = cpp_type_scalar(TY_U64);
    CppType i64 = cpp_type_scalar(TY_I64);
    int W = bitset_words(sid);
    uint32_t ws_off = stack_alloc(8, 8), bs_off = stack_alloc(8, 8),
             i_off = stack_alloc(8, 8), acc_off = stack_alloc(8, 8);
    store_at(stack_addr(ws_off), &u64, 0, node(OP_LSR_IMM, FLAG_PURE, 6, posw, WIRE_NONE, 0));
    store_at(stack_addr(bs_off), &u64, 0, node(OP_AND, FLAG_PURE, 0, posw, const_int(63), 0));
    store_at(stack_addr(i_off), &u64, 0, const_int(0));
    uint32_t loop_lbl = cf_new_label(line), done_lbl = cf_new_label(line);
    emit_label(loop_lbl);
    uint16_t iw = load_at(stack_addr(i_off), &u64, 0);
    uint16_t cnd = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, iw, const_int(W), 0);
    node(OP_BRZ, 0, 0, cnd, WIRE_NONE, (int32_t)done_lbl);
    uint16_t ws = load_at(stack_addr(ws_off), &u64, 0);
    uint16_t bs = load_at(stack_addr(bs_off), &u64, 0);
    store_at(stack_addr(acc_off), &u64, 0, const_int(0));
    /* source index for the aligned part */
    uint16_t sidx = dir > 0 ? node(OP_SUB, FLAG_PURE, 0, iw, ws, 0)
                            : node(OP_ADD, FLAG_PURE, 0, iw, ws, 0);
    uint16_t valid = node3(OP_MUX, FLAG_PURE, 0,
                           node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, sidx, const_int(W), 0),
                           const_int(0),
                           node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HS, sidx, const_int(0), 0), 0);
    /* sidx is unsigned arithmetic here: negative wraps huge, so the
     * HS check on the raw wire would pass; use signed compares by
     * reinterpreting through i64 slots instead */
    valid = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                 node(OP_MUL, FLAG_PURE, 0,
                      node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, sidx, const_int(W), 0),
                      node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GE, sidx, const_int(0), 0), 0),
                 const_int(0), 0);
    uint32_t skip_lbl = cf_new_label(line);
    node(OP_BRZ, 0, 0, valid, WIRE_NONE, (int32_t)skip_lbl);
    {
        uint16_t wa = node(OP_ADD, FLAG_PURE, 0, src, scale_index(sidx, 8), 0);
        uint16_t word = load_at(wa, &u64, 0);
        uint16_t sh = dir > 0 ? node(OP_SHL, FLAG_PURE, 0, word, bs, 0)
                              : node(OP_LSR, FLAG_PURE, 0, word, bs, 0);
        uint16_t acc = load_at(stack_addr(acc_off), &u64, 0);
        store_at(stack_addr(acc_off), &u64, 0, node(OP_OR, FLAG_PURE, 0, acc, sh, 0));
    }
    emit_label(skip_lbl);
    /* spill part from neighbour word when bs != 0 */
    {
        uint16_t bs_nz = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, bs, const_int(0), 0);
        uint32_t skip2 = cf_new_label(line);
        node(OP_BRZ, 0, 0, bs_nz, WIRE_NONE, (int32_t)skip2);
        uint16_t sidx2 = dir > 0 ? node(OP_SUB, FLAG_PURE, 0, sidx, const_int(1), 0)
                                 : node(OP_ADD, FLAG_PURE, 0, sidx, const_int(1), 0);
        uint16_t valid2 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                               node(OP_MUL, FLAG_PURE, 0,
                                    node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, sidx2, const_int(W), 0),
                                    node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GE, sidx2, const_int(0), 0), 0),
                               const_int(0), 0);
        uint32_t skip3 = cf_new_label(line);
        node(OP_BRZ, 0, 0, valid2, WIRE_NONE, (int32_t)skip3);
        uint16_t wa = node(OP_ADD, FLAG_PURE, 0, src, scale_index(sidx2, 8), 0);
        uint16_t word = load_at(wa, &u64, 0);
        uint16_t rev = node(OP_SUB, FLAG_PURE, 0, const_int(64), bs, 0);
        uint16_t sh = dir > 0 ? node(OP_LSR, FLAG_PURE, 0, word, rev, 0)
                              : node(OP_SHL, FLAG_PURE, 0, word, rev, 0);
        uint16_t acc = load_at(stack_addr(acc_off), &u64, 0);
        store_at(stack_addr(acc_off), &u64, 0, node(OP_OR, FLAG_PURE, 0, acc, sh, 0));
        emit_label(skip3);
        emit_label(skip2);
    }
    store_at(node(OP_ADD, FLAG_PURE, 0, dst, scale_index(iw, 8), 0), &u64, 0,
             load_at(stack_addr(acc_off), &u64, 0));
    store_at(stack_addr(i_off), &i64, 0, node(OP_ADD, FLAG_PURE, 0, iw, const_int(1), 0));
    emit_jump(loop_lbl);
    emit_label(done_lbl);
    /* mask excess bits in the last word */
    if (W > 0) {
        uint64_t lm = bitset_lastmask(sid);
        if (lm != ~0ULL) {
            uint16_t wa = add_off(dst, (W - 1) * 8);
            uint16_t word = load_at(wa, &u64, 0);
            store_at(wa, &u64, 0, node(OP_AND, FLAG_PURE, 0, word, const_int((int64_t)lm), 0));
        }
    }
}



static uint16_t bitset_op_temp(int sid, uint16_t aaddr, uint16_t baddr, int op, int line) {
    int W = bitset_words(sid);
    uint32_t tsz = (uint32_t)TU->structs[sid].size;
    uint32_t toff = stack_alloc(tsz ? tsz : 8, 8);
    uint16_t taddr = stack_addr(toff);
    zero_fill(taddr, tsz, line);
    CppType u64 = cpp_type_scalar(TY_U64);
    for (int w = 0; w < W; w++) {
        uint16_t x = bitset_word_load(aaddr, w);
        uint16_t y = bitset_word_load(baddr, w);
        uint16_t r = node(op == TOP_AMP ? OP_AND : op == TOP_PIPE ? OP_OR : OP_XOR,
                          FLAG_PURE, 0, x, y, 0);
        bitset_word_store(taddr, w, r);
    }
    if (W > 0) {
        uint64_t lm = bitset_lastmask(sid);
        if (lm != ~0ULL) {
            uint16_t wa = add_off(taddr, (W - 1) * 8);
            uint16_t word = load_at(wa, &u64, 0);
            store_at(wa, &u64, 0, node(OP_AND, FLAG_PURE, 0, word, const_int((int64_t)lm), 0));
        }
    }
    return taddr;
}

static CppValue lower_bitset_method_call(int sid, uint16_t addr, const char *mname,
                                         CppExpr **args, int nargs, int line) {
    CppStruct *cs = &TU->structs[sid];
    int W = bitset_words(sid);
    int64_t N = cs->aux_n;
    CppType u64 = cpp_type_scalar(TY_U64);
    CppType boolt = cpp_type_scalar(TY_BOOL);
    if (!strcmp(mname, "size")) return make_value(const_int(N), u64);
    if (!strcmp(mname, "empty")) return make_value(const_int(N == 0), boolt);
    if (!strcmp(mname, "count") && nargs == 0) {
        uint16_t acc = const_int(0);
        for (int w = 0; w < W; w++) {
            uint16_t word = bitset_word_load(addr, w);
            if (w == W - 1) {
                uint64_t lm = bitset_lastmask(sid);
                if (lm != ~0ULL)
                    word = node(OP_AND, FLAG_PURE, 0, word, const_int((int64_t)lm), 0);
            }
            uint16_t pc = bitset_popcount64(word);
            acc = node(OP_ADD, FLAG_PURE, 0, acc, pc, 0);
        }
        return make_value(acc, u64);
    }
    if ((!strcmp(mname, "all") || !strcmp(mname, "any") || !strcmp(mname, "none")) && nargs == 0) {
        if (N == 0)
            return make_value(const_int(!strcmp(mname, "any") ? 0 : 1), boolt);
        bool is_all = !strcmp(mname, "all");
        uint16_t res;
        if (is_all) {
            uint16_t eq = const_int(1);
            for (int w = 0; w < W; w++) {
                uint16_t word = bitset_word_load(addr, w);
                uint64_t expect = (w == W - 1) ? bitset_lastmask(sid) : ~0ULL;
                if (w == W - 1 && expect != ~0ULL)
                    word = node(OP_AND, FLAG_PURE, 0, word, const_int((int64_t)expect), 0);
                uint16_t cw = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, word,
                                   const_int((int64_t)expect), 0);
                eq = node(OP_AND, FLAG_PURE, 0, eq, cw, 0);
            }
            res = eq;
        } else {
            uint16_t acc = const_int(0);
            for (int w = 0; w < W; w++) {
                uint16_t word = bitset_word_load(addr, w);
                if (w == W - 1) {
                    uint64_t lm = bitset_lastmask(sid);
                    if (lm != ~0ULL)
                        word = node(OP_AND, FLAG_PURE, 0, word, const_int((int64_t)lm), 0);
                }
                acc = node(OP_OR, FLAG_PURE, 0, acc, word, 0);
            }
            res = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, acc, const_int(0), 0);
        }
        if (!strcmp(mname, "none"))
            res = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, res, const_int(0), 0);
        return make_value(res, boolt);
    }
    if (!strcmp(mname, "set") && nargs == 0) {
        for (int w = 0; w < W; w++) {
            uint64_t v = (w == W - 1) ? bitset_lastmask(sid) : ~0ULL;
            bitset_word_store(addr, w, const_int((int64_t)v));
        }
        {
            CppType bt = cpp_type_scalar(TY_VOID);
            bt.struct_id = sid;
            return make_value(addr, bt);
        }
    }
    if (!strcmp(mname, "reset") && nargs == 0) {
        for (int w = 0; w < W; w++) bitset_word_store(addr, w, const_int(0));
        CppType bt = cpp_type_scalar(TY_VOID);
        bt.struct_id = sid;
        return make_value(addr, bt);
    }
    if (!strcmp(mname, "flip") && nargs == 0) {
        for (int w = 0; w < W; w++) {
            uint16_t word = bitset_word_load(addr, w);
            uint16_t nw = node(OP_BITNOT, FLAG_PURE, 0, word, WIRE_NONE, 0);
            if (w == W - 1) {
                uint64_t lm = bitset_lastmask(sid);
                if (lm != ~0ULL)
                    nw = node(OP_AND, FLAG_PURE, 0, nw, const_int((int64_t)lm), 0);
            }
            bitset_word_store(addr, w, nw);
        }
        CppType bt = cpp_type_scalar(TY_VOID);
        bt.struct_id = sid;
        return make_value(addr, bt);
    }
    if ((!strcmp(mname, "set") || !strcmp(mname, "reset") || !strcmp(mname, "flip")) && nargs >= 1) {
        CppValue pv = lower_expr(args[0]);
        uint16_t posw = convert_wire(rvalue_of(pv), &pv.type, &u64, line);
        if (!strcmp(mname, "reset")) {
            bitset_set_bit_w(addr, posw, const_int(0));
        } else if (!strcmp(mname, "flip")) {
            uint16_t cur = bitset_test_bit_w(addr, posw);
            uint16_t flipped = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, cur, const_int(0), 0);
            bitset_set_bit_w(addr, posw, flipped);
        } else {
            uint16_t valw = const_int(1);
            if (nargs >= 2) {
                CppValue vv = lower_expr(args[1]);
                valw = truth_wire(vv, line);
            }
            bitset_set_bit_w(addr, posw, valw);
        }
        CppType bt = cpp_type_scalar(TY_VOID);
        bt.struct_id = sid;
        return make_value(addr, bt);
    }
    if (!strcmp(mname, "test") && nargs == 1) {
        CppValue pv = lower_expr(args[0]);
        uint16_t posw = convert_wire(rvalue_of(pv), &pv.type, &u64, line);
        uint16_t bit = bitset_test_bit_w(addr, posw);
        return make_value(node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, bit, const_int(0), 0), boolt);
    }
    if (!strcmp(mname, "to_string") && nargs == 0) {
        uint16_t sa = bitset_to_string_value(sid, addr, line);
        CppType st = cpp_type_scalar(TY_VOID);
        st.struct_id = cpp_make_string_struct_for();
        return make_value(sa, st);
    }
    if ((!strcmp(mname, "to_ullong") || !strcmp(mname, "to_ulong") ||
         !strcmp(mname, "to_ull") || !strcmp(mname, "to_ustring")) && nargs == 0) {
        return make_value(bitset_word_load(addr, 0), u64);
    }
    if ((!strcmp(mname, "operator&") || !strcmp(mname, "operator|") ||
         !strcmp(mname, "operator^")) && nargs == 1) {
        CppValue ov = lower_expr(args[0]);
        uint16_t oaddr = ov.lvalue ? ov.addr : ov.wire;
        int op = !strcmp(mname, "operator&") ? TOP_AMP : !strcmp(mname, "operator|") ? TOP_PIPE : TOP_CARET;
        CppType bt = cpp_type_scalar(TY_VOID);
        bt.struct_id = sid;
        return make_value(bitset_op_temp(sid, addr, oaddr, op, line), bt);
    }
    if ((!strcmp(mname, "operator<<") || !strcmp(mname, "operator>>")) && nargs == 1) {
        CppValue pv = lower_expr(args[0]);
        uint16_t posw = convert_wire(rvalue_of(pv), &pv.type, &u64, line);
        uint32_t tsz = (uint32_t)cs->size;
        uint32_t toff = stack_alloc(tsz ? tsz : 8, 8);
        uint16_t taddr = stack_addr(toff);
        zero_fill(taddr, tsz, line);
        bitset_shift_into(taddr, addr, sid, posw, !strcmp(mname, "operator<<") ? 1 : -1, line);
        CppType bt = cpp_type_scalar(TY_VOID);
        bt.struct_id = sid;
        return make_value(taddr, bt);
    }
    if ((!strcmp(mname, "operator&=") || !strcmp(mname, "operator|=") ||
         !strcmp(mname, "operator^=")) && nargs == 1) {
        CppValue ov = lower_expr(args[0]);
        uint16_t oaddr = ov.lvalue ? ov.addr : ov.wire;
        int op = !strcmp(mname, "operator&=") ? TOP_AMP : !strcmp(mname, "operator|=") ? TOP_PIPE : TOP_CARET;
        for (int w = 0; w < W; w++) {
            uint16_t x = bitset_word_load(addr, w);
            uint16_t y = bitset_word_load(oaddr, w);
            uint16_t r = node(op == TOP_AMP ? OP_AND : op == TOP_PIPE ? OP_OR : OP_XOR,
                              FLAG_PURE, 0, x, y, 0);
            bitset_word_store(addr, w, r);
        }
        CppType bt = cpp_type_scalar(TY_VOID);
        bt.struct_id = sid;
        return make_lvalue(addr, bt);
    }
    if ((!strcmp(mname, "operator<<=") || !strcmp(mname, "operator>>=")) && nargs == 1) {
        CppValue pv = lower_expr(args[0]);
        uint16_t posw = convert_wire(rvalue_of(pv), &pv.type, &u64, line);
        uint32_t tsz = (uint32_t)cs->size;
        uint32_t toff = stack_alloc(tsz ? tsz : 8, 8);
        uint16_t taddr = stack_addr(toff);
        zero_fill(taddr, tsz, line);
        bitset_shift_into(taddr, addr, sid, posw, !strcmp(mname, "operator<<=") ? 1 : -1, line);
        node(OP_MEM_BLOCK, 0, 0, addr, taddr, (int32_t)tsz);
        CppType bt = cpp_type_scalar(TY_VOID);
        bt.struct_id = sid;
        return make_lvalue(addr, bt);
    }
    if (!strcmp(mname, "operator~") && nargs == 0) {
        uint32_t tsz = (uint32_t)cs->size;
        uint32_t toff = stack_alloc(tsz ? tsz : 8, 8);
        uint16_t taddr = stack_addr(toff);
        zero_fill(taddr, tsz, line);
        for (int w = 0; w < W; w++) {
            uint16_t word = bitset_word_load(addr, w);
            uint16_t nw = node(OP_BITNOT, FLAG_PURE, 0, word, WIRE_NONE, 0);
            if (w == W - 1) {
                uint64_t lm = bitset_lastmask(sid);
                if (lm != ~0ULL)
                    nw = node(OP_AND, FLAG_PURE, 0, nw, const_int((int64_t)lm), 0);
            }
            bitset_word_store(taddr, w, nw);
        }
        CppType bt = cpp_type_scalar(TY_VOID);
        bt.struct_id = sid;
        return make_value(taddr, bt);
    }
    cpp_die(line, "unsupported bitset method '%s'", mname);
    return make_value(const_int(0), u64);
}



static CppType narrow_literal_type(CppType t, CppExpr *rex);
static CppType lambda_strip_ref_type(CppType t);

/* ---- member template instantiation ---- */
static CppFunction *instantiate_member_template(int tmpl_idx, int sid, Subst *sb,
                                                const CppTemplate *synth) {
    CppFunction proto = TU->templates[tmpl_idx].proto_fn;
    /* dedup on the concrete struct: same name + substituted params.
     * Params alone are not the identity (get<int>() vs get<double>()
     * differ only in the return type, and a value param may occur only
     * in the body), so key on the full member-template substitution
     * recorded on earlier clones when available, else params+return. */
    if (sb->pack_fn_name[0] && sb->pack_types) {
        int off9 = proto.is_static_member ? 0 : 1;
        /* expected expanded parameter types */
        CppType expt9[64];
        int nexp9 = 0;
        if (off9) expt9[nexp9++] = proto.params[0].type;
        for (int pi9 = off9; pi9 < proto.nparams && nexp9 < 64; pi9++) {
            CppParam *pp9 = &proto.params[pi9];
            if (pp9->type.template_param == sb->pack_idx &&
                !strcmp(pp9->name, sb->pack_fn_name)) {
                for (int pj9 = 0; pj9 < sb->pack_n && nexp9 < 64; pj9++) {
                    Subst tb9 = *sb;
                    tb9.types[sb->pack_idx] = sb->pack_types[pj9];
                    tb9.has_type[sb->pack_idx] = true;
                    expt9[nexp9++] = subst_type(&pp9->type, &tb9);
                }
            } else {
                expt9[nexp9++] = subst_type(&pp9->type, sb);
            }
        }
        CppType expret9 = subst_type(&proto.ret, sb);
        for (int i = 0; i < TU->structs[sid].nmethods; i++) {
            CppFunction *ef = &TU->fns[TU->structs[sid].method_ids[i]];
            if (ef->is_tpl_prototype) continue;
            if (strcmp(ef->name, proto.name) || ef->is_ctor != proto.is_ctor) continue;
            if (ef->nparams != nexp9) continue;
            if (!type_same_key(&ef->ret, &expret9)) continue;
            bool same9 = true;
            for (int pi9 = off9; pi9 < nexp9; pi9++)
                if (!type_same_key(&ef->params[pi9].type, &expt9[pi9])) same9 = false;
            if (same9) return ef;
        }
    }
    {
        int mbase = TU->templates[tmpl_idx].member_param_base;
        for (int i = 0; i < TU->structs[sid].nmethods; i++) {
            CppFunction *ef = &TU->fns[TU->structs[sid].method_ids[i]];
            if (ef->is_tpl_prototype) continue;
            if (strcmp(ef->name, proto.name) || ef->is_ctor != proto.is_ctor) continue;
            if (ef->tpl_template == tmpl_idx && ef->ntpl_args == synth->nparams) {
                bool same = true;
                for (int k = 0; k < synth->nparams && k < 8; k++) {
                    if (synth->param_is_value[k]) {
                        if (ef->tpl_vals[k] != sb->vals[mbase + k]) same = false;
                    } else if (!type_same_key(&ef->tpl_args[k], &sb->types[mbase + k])) {
                        same = false;
                    }
                }
                if (same) return ef;
                continue;
            }
            if (ef->nparams != proto.nparams) continue;
            bool same = true;
            {
                CppType srt = subst_type(&proto.ret, sb);
                if (!type_same_key(&ef->ret, &srt)) same = false;
            }
            for (int pi = 1; pi < proto.nparams && same; pi++) {
                CppType spt = subst_type(&proto.params[pi].type, sb);
                if (!type_same_key(&ef->params[pi].type, &spt))
                    same = false;
            }
            if (same) return ef;
        }
    }
    if (TU->nfn == TU->fn_cap) {
        TU->fn_cap = TU->fn_cap ? TU->fn_cap * 2 : 32;
        TU->fns = realloc(TU->fns, (size_t)TU->fn_cap * sizeof(CppFunction));
    }
    int new_idx = TU->nfn++;
    CppFunction *nf = &TU->fns[new_idx];
    *nf = proto;
    nf->core = -1;
    nf->extern_id = -1;
    nf->is_tpl_prototype = false;
    nf->tpl_template = tmpl_idx;
    nf->ntpl_args = synth->nparams;
    for (int k = 0; k < synth->nparams && k < 8; k++) {
        int mbase = TU->templates[tmpl_idx].member_param_base;
        nf->tpl_args[k] = sb->types[mbase + k];
        nf->tpl_vals[k] = sb->vals[mbase + k];
    }
    nf->ret = subst_type(&proto.ret, sb);
    if (sb->pack_fn_name[0] && sb->pack_types) {
        int off9 = proto.is_static_member ? 0 : 1;
        int out9 = 0;
        if (off9 && proto.nparams > 0) {
            nf->params[out9] = proto.params[0];
            out9++;
        }
        for (int pi = off9; pi < proto.nparams; pi++) {
            CppParam *pp9 = &proto.params[pi];
            if (pp9->type.template_param == sb->pack_idx &&
                !strcmp(pp9->name, sb->pack_fn_name)) {
                for (int pj9 = 0; pj9 < sb->pack_n; pj9++) {
                    Subst tb9 = *sb;
                    tb9.types[sb->pack_idx] = sb->pack_types[pj9];
                    tb9.has_type[sb->pack_idx] = true;
                    nf->params[out9].type = subst_type(&pp9->type, &tb9);
                    if (pj9 == 0)
                        snprintf(nf->params[out9].name, sizeof(nf->params[out9].name),
                                 "%s", pp9->name);
                    else
                        snprintf(nf->params[out9].name, sizeof(nf->params[out9].name),
                                 "%s__pack_%d", pp9->name, pj9);
                    nf->params[out9].deflt = NULL;
                    out9++;
                }
            } else {
                nf->params[out9].type = subst_type(&pp9->type, sb);
                snprintf(nf->params[out9].name, sizeof(nf->params[out9].name),
                         "%s", pp9->name);
                nf->params[out9].deflt = clone_expr(pp9->deflt, sb);
                out9++;
            }
        }
        nf->nparams = out9;
        nf->variadic = false;
        if (sb->pack_n > 1) {
            nf->ntpl_args = synth->nparams + sb->pack_n - 1;
            for (int pj9 = 1; pj9 < sb->pack_n; pj9++) {
                int slot9 = synth->nparams + pj9 - 1;
                if (slot9 < 16) {
                    nf->tpl_args[slot9] = sb->pack_types[pj9];
                    nf->tpl_vals[slot9] = 0;
                }
            }
        }
    } else {
        for (int pi = 0; pi < proto.nparams; pi++) {
            nf->params[pi].type = subst_type(&proto.params[pi].type, sb);
            nf->params[pi].deflt = clone_expr(proto.params[pi].deflt, sb);
        }
    }
    if (!proto.is_static_member && nf->nparams > 0) {
        nf->params[0].type = cpp_type_scalar(TY_VOID);
        nf->params[0].type.struct_id = sid;
        nf->params[0].type.ptr = 1;
    }
    nf->this_struct = sid;
    nf->body = clone_stmt(proto.body, sb);
    nf = &TU->fns[new_idx];
    if (proto.is_lambda_op &&
        (proto.ret.template_param >= 0 || proto.ret.is_auto)) {
        /* generic lambda: deduce the return type from the cloned body
         * (the prototype ret is a placeholder parameter type) */
        CppExpr *rex9 = lambda_first_return_expr(nf->body);
        if (rex9) {
            int saved_nv9 = nvars;
            int saved_ts9 = cur_this_struct;
            cur_this_struct = sid;
            for (int pi9 = 0; pi9 < nf->nparams; pi9++) {
                if (!nf->params[pi9].name[0]) continue;
                CppVar *dv9 = var_push(nf->params[pi9].name, nf->params[pi9].type);
                dv9->off = 0;
            }
            if (nf->lam_caps) {
                for (int c9 = 0; c9 < nf->nlam_caps; c9++) {
                    CppLambdaCapture *cap9 = &nf->lam_caps[c9];
                    if (cap9->mode != 1) continue;
                    CppField *f9 = lookup_field(sid, cap9->name, NULL, NULL, 0);
                    if (!f9) continue;
                    CppType rt9 = f9->type;
                    rt9.ptr--;
                    rt9.is_ref = 1;
                    rt9.ref_kind = 1;
                    CppVar *v9 = var_push(cap9->name, rt9);
                    v9->off = 0;
                }
            }
            int sn9 = noemit;
            int saved_floor9 = lam_collect_floor;
            lam_collect_floor = saved_nv9;
            noemit++;
            CppValue pv9 = lower_expr(rex9);
            lam_collect_floor = saved_floor9;
            noemit = sn9;
            nvars = saved_nv9;
            cur_this_struct = saved_ts9;
            nf = &TU->fns[new_idx];
            CppType drt9 = narrow_literal_type(lambda_strip_ref_type(pv9.type), rex9);
            if (drt9.ndims > 0) drt9 = decay_type(&drt9);
            nf->ret = drt9;
        }
    }
    for (int ci = 0; ci < proto.nctor_inits; ci++) {
        nf->ctor_inits[ci] = proto.ctor_inits[ci];
        nf->ctor_inits[ci].expr = clone_expr(proto.ctor_inits[ci].expr, sb);
        if (proto.ctor_inits[ci].nargs > 0) {
            nf->ctor_inits[ci].args = cpp_alloc(sizeof(CppExpr *) *
                                                (size_t)proto.ctor_inits[ci].nargs);
            for (int k = 0; k < proto.ctor_inits[ci].nargs; k++)
                nf->ctor_inits[ci].args[k] = clone_expr(proto.ctor_inits[ci].args[k], sb);
        }
    }
    cpp_ns_name(TU, TU->structs[sid].ns_id, TU->structs[sid].name, nf->ns, sizeof(nf->ns));
    nf->ns_id = TU->structs[sid].ns_id;
    cpp_mangle_function(nf, nf->mangled, sizeof(nf->mangled));
    register_function_core(nf);
    if (TU->structs[sid].nmethods < 64) {
        TU->structs[sid].method_ids[TU->structs[sid].nmethods++] = new_idx;
        if (nf->name[0] == '~') TU->structs[sid].dtor_fn = new_idx;
    }
    (void)synth;
    return &TU->fns[new_idx];
}

/* Try to resolve a member template of sid by name for a call with the
 * given argument types (and explicit template arguments from the
 * callee expression, if any). Returns the instantiated function or NULL. */
static CppFunction *try_member_template(int sid, const char *mname, CppType *argt,
                                        int nargs, CppExpr **args, CppExpr *callee,
                                        int line) {
    (void)line;
    int best_tidx = -1;
    int best_score = 1 << 28;
    Subst best_sb;
    memset(&best_sb, 0, sizeof(best_sb));
    CppTemplate best_synth;
    memset(&best_synth, 0, sizeof(best_synth));
    int nt0 = TU->ntemplate;
    for (int ti = 0; ti < nt0; ti++) {
        CppTemplate *mt = &TU->templates[ti];
        if (mt->member_of != sid || mt->is_class) continue;
        if (strcmp(mt->name, mname)) continue;
        CppFunction *proto = &mt->proto_fn;
        int off = proto->is_static_member ? 0 : 1;
        int explicit_params = proto->nparams - off;
        int min_req = explicit_params;
        while (min_req > 0 && proto->params[min_req - 1 + off].deflt) min_req--;
        bool has_explicit = callee && callee->ntpl > 0;
        if (!proto->variadic && (nargs < min_req || nargs > explicit_params)) {
            if (!has_explicit) continue;
        }
        int base = mt->member_param_base;
        CppTemplate synth;
        memset(&synth, 0, sizeof(synth));
        synth.is_class = false;
        synth.nparams = base + mt->nparams;
        for (int pi = 0; pi < base && pi < CPP_MAX_TPL_PARAMS; pi++)
            synth.param_is_value[pi] = 0;
        for (int pi = 0; pi < mt->nparams; pi++) {
            int gi = base + pi;
            if (gi >= CPP_MAX_TPL_PARAMS) break;
            synth.param_is_value[gi] = mt->param_is_value[pi];
            synth.param_is_tpl[gi] = mt->param_is_tpl[pi];
            synth.param_is_pack[gi] = mt->param_is_pack[pi];
            synth.has_param_default[gi] = mt->has_param_default[pi];
            synth.param_defaults[gi] = mt->param_defaults[pi];
            synth.param_value_exprs[gi] = mt->param_value_exprs[pi];
            snprintf(synth.param_names[gi], sizeof(synth.param_names[0]),
                     "%s", mt->param_names[pi]);
        }
        Subst sb;
        memset(&sb, 0, sizeof(sb));
        sb.tmpl = &synth;
        /* bind enclosing class template parameters from the instance */
        {
            CppStruct *cs9 = &TU->structs[sid];
            const CppTemplate *ct9 = (cs9->tpl_template >= 0 &&
                                      cs9->tpl_template < TU->ntemplate)
                ? &TU->templates[cs9->tpl_template] : NULL;
            for (int pi = 0; pi < base && pi < cs9->ntpl_args &&
                 pi < CPP_MAX_TPL_PARAMS; pi++) {
                if (ct9 && ct9->param_is_value[pi]) {
                    sb.vals[pi] = cs9->tpl_vals[pi];
                    sb.has_val[pi] = true;
                } else {
                    sb.types[pi] = cs9->tpl_args[pi];
                    sb.has_type[pi] = true;
                }
            }
        }
        bool ok = true;
        /* explicit template arguments from the call expression */
        if (has_explicit) {
            for (int pi = 0; pi < callee->ntpl && pi < mt->nparams && ok; pi++) {
                int gi = base + pi;
                if (callee->tpl_is_value && callee->tpl_is_value[pi]) {
                    int64_t vv;
                    CppExpr *ve = callee->tpl_exprs ? callee->tpl_exprs[pi] : NULL;
                    if (!ve || !const_eval_local(ve, &vv)) { ok = false; break; }
                    sb.vals[gi] = vv;
                    sb.has_val[gi] = true;
                } else {
                    sb.types[gi] = callee->tpl_args[pi];
                    sb.has_type[gi] = true;
                }
            }
            if (!ok) continue;
        }
        for (int i = 0; i < explicit_params && ok; i++) {
            if (i >= nargs) break;
            const CppType *pat = &proto->params[i + off].type;
            if (pat->template_param >= 0 && synth.param_is_value[pat->template_param]) {
                int gi = pat->template_param;
                if (sb.has_val[gi]) continue;
                int64_t vv;
                if (!const_eval_local(args[i], &vv)) { ok = false; break; }
                sb.vals[gi] = vv;
                sb.has_val[gi] = true;
                continue;
            }
            {
                /* a non-dependent parameter (e.g. the explicit `int` in
                 * [](int i, auto a)) is a viability check, not a deduction:
                 * literals are I64 here, so exact key equality would
                 * wrongly reject convertible arguments */
                bool has_tpl = pat->template_param >= 0;
                if (!has_tpl && pat->struct_id >= 0 && pat->ptr == 0) {
                    CppStruct *ps9 = &TU->structs[pat->struct_id];
                    for (int ai9 = 0; ai9 < ps9->ntpl_args; ai9++)
                        if (ps9->tpl_args[ai9].template_param >= 0) has_tpl = true;
                }
                if (has_tpl)
                    ok = bind_tpl_pattern(pat, &argt[i], sb.types, sb.has_type, &synth);
                else
                    ok = arg_type_score(pat, &argt[i]) < 100;
            }
        }
        if (!ok) continue;
        /* record a function parameter pack (thread(F, Args...) style):
         * pack elements are the call arguments from the pack parameter
         * position on; instantiate_member_template expands them into
         * concrete parameters and clone_expr splices `args...` */
        for (int gi9 = base; gi9 < synth.nparams; gi9++) {
            if (!synth.param_is_pack[gi9]) continue;
            int pp9 = -1;
            for (int i9 = 0; i9 < explicit_params; i9++)
                if (proto->params[i9 + off].type.template_param == gi9) { pp9 = i9; break; }
            if (pp9 < 0) continue;
            CppType *pbuf9 = cpp_alloc(sizeof(CppType) * 16);
            int pn9 = 0;
            if (has_explicit && callee->tpl_args && (gi9 - base) < callee->ntpl) {
                for (int ai9 = gi9 - base; ai9 < callee->ntpl && pn9 < 16; ai9++)
                    pbuf9[pn9++] = callee->tpl_args[ai9];
            } else {
                for (int ai9 = pp9; ai9 < nargs && pn9 < 16; ai9++)
                    pbuf9[pn9++] = argt[ai9];
            }
            sb.pack_types = pbuf9;
            sb.pack_n = pn9;
            sb.pack_idx = gi9;
            snprintf(sb.pack_fn_name, sizeof(sb.pack_fn_name), "%s",
                     proto->params[pp9 + off].name);
            if (pn9 == 0 && !sb.has_type[gi9]) {
                sb.types[gi9] = cpp_type_scalar(TY_VOID);
                sb.has_type[gi9] = true;
            }
            break;
        }
        /* a generic-lambda parameter pack may bind zero arguments */
        if (proto->variadic && proto->is_lambda_op && explicit_params > 0 && ok) {
            const CppType *lpat = &proto->params[off + explicit_params - 1].type;
            if (lpat->template_param >= 0) {
                int gi = lpat->template_param;
                if (!sb.has_type[gi]) {
                    sb.types[gi] = nargs > 0 ? argt[explicit_params - 1]
                                             : cpp_type_scalar(TY_VOID);
                    sb.has_type[gi] = true;
                }
            }
        }
        subst_fill_defaults(&synth, &sb, mt->nparams + base);
        for (int pi = base; pi < synth.nparams && ok; pi++) {
            if (synth.param_is_value[pi]) {
                if (!sb.has_val[pi]) ok = false;
            } else if (!sb.has_type[pi]) {
                /* a param referenced by no signature type (e.g. an
                 * inherited template ctor whose parameter was made
                 * concrete by the enclosing class substitution) does
                 * not block instantiation */
                bool refs9 = proto->ret.template_param == pi;
                for (int i9 = 0; i9 < proto->nparams && !refs9; i9++)
                    if (proto->params[i9].type.template_param == pi) refs9 = true;
                if (refs9) ok = false;
                else {
                    sb.types[pi] = cpp_type_scalar(TY_VOID);
                    sb.has_type[pi] = true;
                }
            }
        }
        if (!ok) continue;
        int score = 0;
        for (int i = 0; i < nargs && i < explicit_params; i++) {
            CppType sp = subst_type(&proto->params[i + off].type, &sb);
            score += arg_type_score(&sp, &argt[i]);
        }
        if (score < best_score) {
            best_score = score;
            best_tidx = ti;
            best_sb = sb;
            best_synth = synth;
        }
    }
    if (best_tidx < 0) return NULL;
    best_sb.tmpl = &best_synth;
    return instantiate_member_template(best_tidx, sid, &best_sb, &best_synth);
}

/* Captureless lambda -> function pointer: the closure's operator()
 * takes a hidden this the function-pointer call cannot supply, so
 * register a thunk clone of it with the this parameter removed and
 * return its designator. */
static bool lambda_to_fnptr_designator(const CppType *from, const CppType *to,
                                       uint16_t *out, int line) {
    if (!to || to->fn_sig <= 0 || to->ptr < 1) return false;
    if (!from || from->struct_id < 0 || from->ptr != 0 || from->is_ref) return false;
    CppStruct *cs = &TU->structs[from->struct_id];
    if (strncmp(cs->name, "__cf_lambda_", 12)) return false;
    if (noemit > 0) { *out = const_int(0); return true; }
    if (cs->nfields > 0)
        cpp_die(line, "capturing lambda cannot convert to a function pointer");
    int sid = from->struct_id;
    CppFnSig *sig = &TU->fn_sigs[to->fn_sig - 1];
    CppFunction *opfn = NULL;
    for (int i = 0; i < cs->nmethods; i++) {
        CppFunction *mf = &TU->fns[cs->method_ids[i]];
        if (!mf->is_tpl_prototype && !strcmp(mf->name, "operator()")) { opfn = mf; break; }
    }
    if (!opfn) {
        CppType argt9[CPP_MAX_PARAMS];
        for (int i = 0; i < sig->nparams; i++) argt9[i] = sig->params[i];
        opfn = try_member_template(sid, "operator()", argt9, sig->nparams, NULL, NULL, line);
    }
    if (!opfn)
        cpp_die(line, "no viable operator() for lambda-to-function-pointer conversion");
    CppFunction snap = *opfn;
    if (snap.nparams - 1 != sig->nparams)
        cpp_die(line, "lambda signature does not match the function pointer type");
    for (int i = 0; i < sig->nparams; i++)
        if (arg_type_score(&snap.params[i + 1].type, &sig->params[i]) >= 100)
            cpp_die(line, "lambda signature does not match the function pointer type");
    char want[sizeof(snap.mangled)];
    if (strlen(snap.mangled) + sizeof("_fp") > sizeof(want))
        cpp_die(line, "lambda function pointer name too long");
    cf_str_concat(want, sizeof(want), snap.mangled, "_fp");
    for (int i = 0; i < TU->nfn; i++)
        if (!strcmp(TU->fns[i].mangled, want)) {
            *out = rvalue_of(fn_designator_value(&TU->fns[i]));
            return true;
        }
    if (TU->nfn == TU->fn_cap) {
        TU->fn_cap = TU->fn_cap ? TU->fn_cap * 2 : 32;
        TU->fns = realloc(TU->fns, (size_t)TU->fn_cap * sizeof(CppFunction));
    }
    int idx = TU->nfn++;
    CppFunction *nf = &TU->fns[idx];
    *nf = snap;
    nf->core = -1;
    nf->extern_id = -1;
    nf->is_method = false;
    nf->is_lambda_op = false;
    nf->lam_caps = NULL;
    nf->nlam_caps = 0;
    nf->this_struct = -1;
    nf->tpl_template = -1;
    for (int i = 0; i + 1 < snap.nparams; i++) nf->params[i] = snap.params[i + 1];
    nf->nparams = snap.nparams - 1;
    nf->ret = sig->ret;
    snprintf(nf->mangled, sizeof(nf->mangled), "%s", want);
    register_function_core(nf);
    *out = rvalue_of(fn_designator_value(&TU->fns[idx]));
    return true;
}

static CppFunction *resolve_ctor(int sid, CppType *argt, int nargs, CppExpr **args,
                                 int line) {
    if (sid < 0) return NULL;
    /* same-type argument: the implicit copy/move ctor wins over any
     * converting or template ctor (templates are never copy ctors) */
    bool same_type_arg = nargs == 1 && argt && argt[0].struct_id == sid &&
                         argt[0].ptr == 0 && argt[0].ndims == 0;
    CppFunction *f = find_method(sid, TU->structs[sid].name, argt, nargs);
    if (f && f->is_ctor) {
        /* an arity-matching but non-viable ctor (score >= 100, e.g. the
         * Rep ctor for a duration converting argument) must not shadow
         * a member-template converting ctor */
        int poff9 = f->is_static_member ? 0 : 1;
        int score9 = 0;
        if (argt)
            for (int a = 0; a < nargs && a + poff9 < f->nparams; a++)
                score9 += arg_type_score(&f->params[a + poff9].type, &argt[a]);
        if (score9 < 100) {
            bool is_copy9 = f->nparams == 2 &&
                            f->params[1].type.struct_id == sid &&
                            f->params[1].type.ptr == 0 &&
                            f->params[1].type.ndims == 0;
            if (!(same_type_arg && !is_copy9)) return f;
            f = NULL; /* implicit copy construction */
        }
    }
    char base[128];
    cf_str_copy(base, sizeof(base), TU->structs[sid].name);
    char *lt = strchr(base, '<');
    if (lt) *lt = '\0';
    /* strip namespace path for proto-name match */
    const char *last = base;
    for (const char *q = base; *q; q++)
        if (q[0] == ':' && q[1] == ':') last = q + 2;
    CppFunction *mf = try_member_template(sid, last, argt, nargs, args, NULL, line);
    if (mf && mf->is_ctor) {
        /* a member-template ctor is never the copy ctor: the implicit
         * copy wins for same-type arguments */
        if (same_type_arg) return NULL;
        return mf;
    }
    if (same_type_arg) return NULL;
    return f && f->is_ctor ? f : NULL;
}


static CppValue lower_seq_method_call(int sid, uint16_t addr, const char *mname,
                                      CppExpr **args, int nargs, int line) {
    CppStruct *cs = &TU->structs[sid];
    CppType *elem = &cs->vec_elem;
    CppType u64t = cpp_type_scalar(TY_U64);
    CppType ept = vec_data_type(elem);
    bool ismap = cs->is_map;
    CppType kt = ismap ? TU->structs[elem->struct_id].vec_elem : *elem;
    cur_core_uses_vector = true;
    if (!strcmp(mname, "size") && nargs == 0)
        return make_value(vec_load_size(addr), u64t);
    if (!strcmp(mname, "empty") && nargs == 0) {
        uint16_t eq = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                           vec_load_size(addr), const_int(0), 0);
        return make_value(eq, cpp_type_scalar(TY_BOOL));
    }
    if (!strcmp(mname, "clear") && nargs == 0) {
        vec_set_size(addr, const_int(0));
        return make_value(const_int(0), cpp_type_scalar(TY_VOID));
    }
    if (!strcmp(mname, "capacity") && nargs == 0)
        return make_value(vec_load_cap(addr), u64t);
    if (!strcmp(mname, "data") && nargs == 0)
        return make_value(vec_load_data(addr, elem), ept);
    if ((!strcmp(mname, "begin") || !strcmp(mname, "cbegin")) && nargs == 0)
        return make_value(vec_load_data(addr, elem), ept);
    if ((!strcmp(mname, "end") || !strcmp(mname, "cend")) && nargs == 0) {
        uint16_t off = scale_index(vec_load_size(addr), cpp_type_size(elem));
        return make_value(node(OP_ADD, FLAG_PURE, 0, vec_load_data(addr, elem), off, 0), ept);
    }
    if ((!strcmp(mname, "rbegin") || !strcmp(mname, "crbegin")) && nargs == 0) {
        uint16_t esz = const_int((int64_t)cpp_type_size(elem));
        uint16_t endp = node(OP_ADD, FLAG_PURE, 0, vec_load_data(addr, elem),
                             scale_index(vec_load_size(addr), cpp_type_size(elem)), 0);
        return make_reviter_value(node(OP_SUB, FLAG_PURE, 0, endp, esz, 0), elem, line);
    }
    if ((!strcmp(mname, "rend") || !strcmp(mname, "crend")) && nargs == 0) {
        uint16_t esz = const_int((int64_t)cpp_type_size(elem));
        return make_reviter_value(node(OP_SUB, FLAG_PURE, 0, vec_load_data(addr, elem), esz, 0), elem, line);
    }
    if (!strcmp(mname, "front") && nargs == 0)
        return make_lvalue(vec_load_data(addr, elem), *elem);
    if (!strcmp(mname, "back") && nargs == 0) {
        uint16_t idx = node(OP_SUB, FLAG_PURE, 0, vec_load_size(addr), const_int(1), 0);
        return make_lvalue(seq_elem_addr(addr, elem, idx), *elem);
    }
    if (!strcmp(mname, "push_back") && nargs == 1 && (cs->is_list || cs->is_deque)) {
        CppValue v = lower_expr(args[0]);
        vec_push_back(addr, elem, &v, line);
        return make_value(const_int(0), cpp_type_scalar(TY_VOID));
    }
    if (!strcmp(mname, "emplace_back") && nargs >= 1 && (cs->is_list || cs->is_deque)) {
        if (elem->struct_id >= 0 && TU->structs[elem->struct_id].is_pair && nargs >= 2) {
            CppStruct *ps = &TU->structs[elem->struct_id];
            uint32_t sz = cpp_type_size(elem);
            uint32_t toff = stack_alloc(sz ? sz : 8, cpp_type_align(elem));
            uint16_t taddr = stack_addr(toff);
            zero_fill(taddr, sz, line);
            for (int i = 0; i < nargs && i < ps->nfields; i++)
                store_init(add_off(taddr, (int32_t)ps->fields[i].offset),
                           &ps->fields[i].type, args[i], line);
            CppValue tv = make_value(taddr, *elem);
            vec_push_back(addr, elem, &tv, line);
        } else {
            CppValue v = lower_expr(args[0]);
            vec_push_back(addr, elem, &v, line);
        }
        return make_value(const_int(0), cpp_type_scalar(TY_VOID));
    }
    if (!strcmp(mname, "extract") && nargs == 1 && (cs->is_set || cs->is_map)) {
        extern int cpp_make_node_type_struct_for(CppType elem);
        int nsid9 = cpp_make_node_type_struct_for(*elem);
        CppType nt9 = cpp_type_scalar(TY_VOID);
        nt9.struct_id = nsid9;
        nt9.template_param = -1;
        uint32_t nsz9 = cpp_type_size(&nt9);
        uint32_t noff9 = stack_alloc(nsz9 ? nsz9 : 8, cpp_type_align(&nt9));
        uint16_t naddr9 = stack_addr(noff9);
        zero_fill(naddr9, nsz9, line);
        {
            CppType i64t9 = cpp_type_scalar(TY_I64);
            store_at(add_off(naddr9, (int32_t)TU->structs[nsid9].fields[1].offset),
                     &i64t9, 0, const_int(1));
        }
        uint32_t idx_off9 = stack_alloc(8, 8);
        CppType u64z9 = cpp_type_scalar(TY_U64);
        int sn9 = noemit;
        noemit++;
        CppValue pv9 = lower_expr(args[0]);
        noemit = sn9;
        bool by_key9 = true;
        if (pv9.type.ptr > 0) {
            CppType pet9 = elem_type(&pv9.type);
            if (type_same_key(&pet9, elem)) by_key9 = false;
        }
        uint16_t found9;
        if (by_key9) {
            CppValue kv9 = lower_expr(args[0]);
            uint16_t ktemp9 = seq_materialize(&kt, &kv9, line);
            seq_lower_bound(addr, elem, &kt, ktemp9, idx_off9, line);
            uint16_t idx9 = load_at(stack_addr(idx_off9), &u64z9, 0);
            found9 = seq_found_at(addr, elem, &kt, idx9, ktemp9, line);
        } else {
            CppValue pv2 = lower_expr(args[0]);
            uint16_t pos9 = rvalue_of(pv2);
            uint16_t diff9 = node(OP_SUB, FLAG_PURE, 0, pos9, vec_load_data(addr, elem), 0);
            uint16_t idx9 = cpp_type_size(elem) > 1
                                ? node(OP_SDIV, FLAG_PURE, 0, diff9,
                                       const_int((int64_t)cpp_type_size(elem)), 0)
                                : diff9;
            store_at(stack_addr(idx_off9), &u64z9, 0, idx9);
            found9 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, idx9, vec_load_size(addr), 0);
        }
        uint32_t done9 = cf_new_label(line);
        node(OP_BRZ, 0, 0, found9, WIRE_NONE, (int32_t)done9);
        {
            uint16_t idx9 = load_at(stack_addr(idx_off9), &u64z9, 0);
            uint16_t eaddr9 = seq_elem_addr(addr, elem, idx9);
            node(OP_MEM_BLOCK, 0, 0, naddr9, eaddr9, (int32_t)cpp_type_size(elem));
            CppType i64t9 = cpp_type_scalar(TY_I64);
            store_at(add_off(naddr9, (int32_t)TU->structs[nsid9].fields[1].offset),
                     &i64t9, 0, const_int(0));
            (void)seq_erase_at(addr, elem, idx9, line);
        }
        emit_label(done9);
        return make_value(naddr9, nt9);
    }
    if (!strcmp(mname, "insert") && (cs->is_set || cs->is_map)) {
        int ai = (nargs == 2) ? 1 : 0; /* (hint, value) or (value) */
        if (nargs != 1 && nargs != 2)
            cpp_die(line, "unsupported insert form for set/map");
        {
            int sn9 = noemit;
            noemit++;
            CppValue pv9 = lower_expr(args[ai]);
            noemit = sn9;
            if (pv9.type.struct_id >= 0 && TU->structs[pv9.type.struct_id].is_node_handle) {
                /* insert(node_type) -> insert_return_type{position, inserted, node}.
                 * One result temp; empty and non-empty paths converge on done9. */
                extern int cpp_make_insert_return_struct_for(CppType elem);
                int rsid9 = cpp_make_insert_return_struct_for(*elem);
                CppType rt9 = cpp_type_scalar(TY_VOID);
                rt9.struct_id = rsid9;
                rt9.template_param = -1;
                uint32_t rsz9 = cpp_type_size(&rt9);
                uint32_t roff9 = stack_alloc(rsz9 ? rsz9 : 8, cpp_type_align(&rt9));
                uint16_t raddr9 = stack_addr(roff9);
                zero_fill(raddr9, rsz9 ? rsz9 : 8, line);
                CppValue nv9 = lower_expr(args[ai]);
                uint16_t naddr9 = nv9.lvalue ? nv9.addr : nv9.wire;
                CppType u64z9 = cpp_type_scalar(TY_U64);
                CppType pt9 = cpp_type_scalar(TY_VOID);
                pt9.ptr = 1;
                int eoff9 = (int)TU->structs[pv9.type.struct_id].fields[1].offset;
                int noff9 = (int)TU->structs[rsid9].fields[2].offset;
                int ioff9 = (int)TU->structs[rsid9].fields[1].offset;
                uint16_t nempty9 = load_at(add_off(naddr9, eoff9), &u64z9, 0);
                uint32_t nonempty9 = cf_new_label(line), done9 = cf_new_label(line);
                node(OP_BRZ, 0, 0, nempty9, WIRE_NONE, (int32_t)nonempty9);
                {
                    uint16_t endw9 = node(OP_ADD, FLAG_PURE, 0, vec_load_data(addr, elem),
                                          scale_index(vec_load_size(addr), cpp_type_size(elem)), 0);
                    store_at(raddr9, &pt9, 0, endw9);
                    node(OP_MEM_BLOCK, 0, 0, add_off(raddr9, noff9), naddr9,
                         (int32_t)cpp_type_size(&rt9) - noff9);
                }
                emit_jump(done9);
                emit_label(nonempty9);
                {
                    uint32_t fidx9 = stack_alloc(8, 8);
                    uint32_t fnd9 = stack_alloc(8, 8);
                    uint16_t it9 = seq_insert_sorted(addr, elem, &kt, naddr9, fidx9, fnd9, line, cs->is_multi);
                    store_at(raddr9, &pt9, 0, it9);
                    uint16_t wasf9 = load_at(stack_addr(fnd9), &u64z9, 0);
                    uint16_t ins9 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, wasf9, const_int(0), 0);
                    uint16_t insw9 = convert_wire(ins9, &u64z9, &u64z9, line);
                    store_at(add_off(raddr9, ioff9), &u64z9, 0, insw9);
                    node(OP_MEM_BLOCK, 0, 0, add_off(raddr9, noff9), naddr9,
                         (int32_t)cpp_type_size(&rt9) - noff9);
                    /* returned node is empty iff the node was inserted;
                     * on duplicate key it keeps the pair (empty=0) */
                    store_at(add_off(raddr9, noff9 + eoff9), &u64z9, 0, insw9);
                    store_at(add_off(naddr9, eoff9), &u64z9, 0, const_int(1));
                }
                emit_label(done9);
                /* multi containers and the hint form return an iterator */
                if (cs->is_multi || nargs == 2)
                    return make_value(load_at(raddr9, &pt9, 0), ept);
                return make_value(raddr9, rt9);
            }
        }
        uint16_t temp;
        if (args[ai]->kind == CE_INITLIST) {
            uint32_t tsz9 = cpp_type_size(elem);
            uint32_t toff9 = stack_alloc(tsz9 ? tsz9 : 8, cpp_type_align(elem));
            temp = stack_addr(toff9);
            zero_fill(temp, tsz9, line);
            store_init(temp, elem, args[ai], line);
        } else {
            CppValue v = lower_expr(args[ai]);
            temp = seq_materialize(elem, &v, line);
        }
        uint16_t it = seq_insert_sorted(addr, elem, &kt, temp, 0, 0, line, cs->is_multi);
        return make_value(it, ept);
    }
    if (!strcmp(mname, "insert") && (cs->is_list || cs->is_deque)) {
        if (nargs == 2) {
            noemit++;
            CppValue pv = lower_expr(args[0]);
            noemit--;
            if (pv.type.ptr == 0 && pv.type.ndims == 0)
                cpp_die(line, "list::insert first argument must be an iterator");
            CppValue pv2 = lower_expr(args[0]);
            uint16_t pos = rvalue_of(pv2);
            CppValue v = lower_expr(args[1]);
            uint16_t temp = seq_materialize(elem, &v, line);
            uint16_t diff = node(OP_SUB, FLAG_PURE, 0, pos, vec_load_data(addr, elem), 0);
            uint16_t idx = cpp_type_size(elem) > 1
                               ? node(OP_SDIV, FLAG_PURE, 0, diff,
                                      const_int((int64_t)cpp_type_size(elem)), 0)
                               : diff;
            uint16_t sz = vec_load_size(addr);
            vec_reserve(addr, elem, node(OP_ADD, FLAG_PURE, 0, sz, const_int(1), 0), line);
            seq_shift_up(addr, elem, idx, line);
            seq_store_elem_at(addr, elem, idx, temp);
            vec_set_size(addr, node(OP_ADD, FLAG_PURE, 0, sz, const_int(1), 0));
            return make_value(seq_elem_addr(addr, elem, idx), ept);
        }
        cpp_die(line, "unsupported list::insert form");
    }
    if (!strcmp(mname, "erase") && nargs >= 1) {
        noemit++;
        CppValue probe = lower_expr(args[0]);
        noemit--;
        bool iter_form = probe.type.ptr > 0 || probe.type.ndims > 0;
        if (nargs == 1 && iter_form) {
            CppValue pv = lower_expr(args[0]);
            uint16_t pos = rvalue_of(pv);
            uint16_t diff = node(OP_SUB, FLAG_PURE, 0, pos, vec_load_data(addr, elem), 0);
            uint16_t idx = cpp_type_size(elem) > 1
                               ? node(OP_SDIV, FLAG_PURE, 0, diff,
                                      const_int((int64_t)cpp_type_size(elem)), 0)
                               : diff;
            uint16_t it = seq_erase_at(addr, elem, idx, line);
            return make_value(it, ept);
        }
        if (nargs == 2 && iter_form) {
            CppValue fv = lower_expr(args[0]);
            CppValue lv2 = lower_expr(args[1]);
            uint16_t diff = node(OP_SUB, FLAG_PURE, 0, rvalue_of(fv), vec_load_data(addr, elem), 0);
            uint16_t lastd = node(OP_SUB, FLAG_PURE, 0, rvalue_of(lv2), vec_load_data(addr, elem), 0);
            uint32_t esz = cpp_type_size(elem);
            uint16_t idx = esz > 1 ? node(OP_SDIV, FLAG_PURE, 0, diff, const_int((int64_t)esz), 0) : diff;
            uint16_t cntb = node(OP_SUB, FLAG_PURE, 0, lastd, diff, 0);
            uint16_t cnt = esz > 1 ? node(OP_SDIV, FLAG_PURE, 0, cntb, const_int((int64_t)esz), 0) : cntb;
            uint16_t sz = vec_load_size(addr);
            uint32_t done = cf_new_label(line);
            uint16_t nz = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, cnt, const_int(0), 0);
            node(OP_BRZ, 0, 0, nz, WIRE_NONE, (int32_t)done);
            uint16_t dst = seq_elem_addr(addr, elem, idx);
            uint16_t src = node(OP_ADD, FLAG_PURE, 0, vec_load_data(addr, elem),
                                scale_index(node(OP_ADD, FLAG_PURE, 0, idx, cnt, 0), esz), 0);
            uint16_t tail = node(OP_SUB, FLAG_PURE, 0, sz, node(OP_ADD, FLAG_PURE, 0, idx, cnt, 0), 0);
            uint16_t bytes = node(OP_MUL, FLAG_PURE, 0, tail, const_int((int64_t)esz), 0);
            uint16_t aws[3] = {dst, src, bytes};
            CppType ats[3] = {cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_VOID), u64t};
            ats[0].ptr = 1; ats[1].ptr = 1;
            emit_extern_call("memmove", aws, ats, 3, line);
            vec_set_size(addr, node(OP_SUB, FLAG_PURE, 0, sz, cnt, 0));
            emit_label(done);
            return make_value(seq_elem_addr(addr, elem, idx), ept);
        }
        if (nargs == 1 && (cs->is_set || cs->is_map)) {
            CppValue kv = lower_expr(args[0]);
            uint16_t ktemp = seq_materialize(&kt, &kv, line);
            uint32_t idx_off = stack_alloc(8, 8);
            seq_lower_bound(addr, elem, &kt, ktemp, idx_off, line);
            uint16_t idx = load_at(stack_addr(idx_off), &u64t, 0);
            uint16_t found = seq_found_at(addr, elem, &kt, idx, ktemp, line);
            uint32_t done = cf_new_label(line);
            node(OP_BRZ, 0, 0, found, WIRE_NONE, (int32_t)done);
            (void)seq_erase_at(addr, elem, idx, line);
            emit_label(done);
            return make_value(found, u64t);
        }
        cpp_die(line, "unsupported erase form for this container");
    }
    if (!strcmp(mname, "find") && nargs == 1 && (cs->is_set || cs->is_map)) {
        CppValue kv = lower_expr(args[0]);
        uint16_t ktemp = seq_materialize(&kt, &kv, line);
        uint32_t idx_off = stack_alloc(8, 8);
        seq_lower_bound(addr, elem, &kt, ktemp, idx_off, line);
        uint16_t idx = load_at(stack_addr(idx_off), &u64t, 0);
        uint16_t found = seq_found_at(addr, elem, &kt, idx, ktemp, line);
        uint16_t endw = node(OP_ADD, FLAG_PURE, 0, vec_load_data(addr, elem),
                             scale_index(vec_load_size(addr), cpp_type_size(elem)), 0);
        uint16_t it = node3(OP_MUX, FLAG_PURE, 0, seq_elem_addr(addr, elem, idx), endw, found, 0);
        return make_value(it, ept);
    }
    if ((!strcmp(mname, "count") || !strcmp(mname, "contains")) && nargs == 1 &&
        (cs->is_set || cs->is_map)) {
        CppValue kv = lower_expr(args[0]);
        uint16_t ktemp = seq_materialize(&kt, &kv, line);
        uint32_t idx_off = stack_alloc(8, 8);
        seq_lower_bound(addr, elem, &kt, ktemp, idx_off, line);
        uint16_t idx = load_at(stack_addr(idx_off), &u64t, 0);
        uint16_t found = seq_found_at(addr, elem, &kt, idx, ktemp, line);
        if (!strcmp(mname, "count") && cs->is_multi) {
            /* count all equal keys from the lower bound */
            uint32_t cnt_off = stack_alloc(8, 8);
            store_at(stack_addr(cnt_off), &u64t, 0, const_int(0));
            uint32_t loop_lbl = cf_new_label(line), done_lbl = cf_new_label(line);
            emit_label(loop_lbl);
            uint16_t ci = load_at(stack_addr(idx_off), &u64t, 0);
            uint16_t inset = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, ci, vec_load_size(addr), 0);
            node(OP_BRZ, 0, 0, inset, WIRE_NONE, (int32_t)done_lbl);
            uint16_t feq = seq_found_at(addr, elem, &kt, ci, ktemp, line);
            node(OP_BRZ, 0, 0, feq, WIRE_NONE, (int32_t)done_lbl);
            uint16_t cv = load_at(stack_addr(cnt_off), &u64t, 0);
            store_at(stack_addr(cnt_off), &u64t, 0, node(OP_ADD, FLAG_PURE, 0, cv, const_int(1), 0));
            store_at(stack_addr(idx_off), &u64t, 0, node(OP_ADD, FLAG_PURE, 0, ci, const_int(1), 0));
            emit_jump(loop_lbl);
            emit_label(done_lbl);
            return make_value(load_at(stack_addr(cnt_off), &u64t, 0), u64t);
        }
        return make_value(found, !strcmp(mname, "contains") ? cpp_type_scalar(TY_BOOL) : u64t);
    }
    if (!strcmp(mname, "at") && nargs == 1 && cs->is_map) {
        CppValue kv = lower_expr(args[0]);
        uint16_t ktemp = seq_materialize(&kt, &kv, line);
        uint32_t idx_off = stack_alloc(8, 8);
        seq_lower_bound(addr, elem, &kt, ktemp, idx_off, line);
        uint16_t idx = load_at(stack_addr(idx_off), &u64t, 0);
        uint16_t found = seq_found_at(addr, elem, &kt, idx, ktemp, line);
        uint32_t done = cf_new_label(line);
        node(OP_BRNZ, 0, 0, found, WIRE_NONE, (int32_t)done);
        throw_std_exception("out_of_range", "map::at: key not found", line);
        emit_label(done);
        uint16_t eaddr = seq_elem_addr(addr, elem, idx);
        CppStruct *ps = &TU->structs[elem->struct_id];
        return make_lvalue(add_off(eaddr, (int32_t)ps->fields[1].offset), ps->fields[1].type);
    }
    if (!strcmp(mname, "at") && nargs == 1 && (cs->is_list || cs->is_deque)) {
        CppValue iv = lower_expr(args[0]);
        uint16_t iw = convert_wire(rvalue_of(iv), &iv.type, &u64t, line);
        return make_lvalue(seq_elem_addr(addr, elem, iw), *elem);
    }
    if (!strcmp(mname, "swap") && nargs == 1) {
        CppValue ov = lower_lvalue(args[0]);
        uint16_t oaddr = ov.addr;
        uint16_t d = vec_load_data(addr, elem), s2 = vec_load_size(addr), c2 = vec_load_cap(addr);
        uint16_t od = vec_load_data(oaddr, elem), os = vec_load_size(oaddr), oc = vec_load_cap(oaddr);
        vec_set_data(addr, elem, od);
        vec_set_size(addr, os);
        vec_set_cap(addr, oc);
        vec_set_data(oaddr, elem, d);
        vec_set_size(oaddr, s2);
        vec_set_cap(oaddr, c2);
        return make_value(const_int(0), cpp_type_scalar(TY_VOID));
    }
    /* ---- std::deque (deque-specific front operations) ---- */
    if (cs->is_deque) {
        uint32_t desz9 = cpp_type_size(elem);
        if (!strcmp(mname, "push_front") && nargs == 1) {
            CppValue v = lower_expr(args[0]);
            uint16_t temp = seq_materialize(elem, &v, line);
            uint16_t sz = vec_load_size(addr);
            vec_reserve(addr, elem, node(OP_ADD, FLAG_PURE, 0, sz, const_int(1), 0), line);
            seq_shift_up(addr, elem, const_int(0), line);
            seq_store_elem_at(addr, elem, const_int(0), temp);
            vec_set_size(addr, node(OP_ADD, FLAG_PURE, 0, sz, const_int(1), 0));
            return make_value(const_int(0), cpp_type_scalar(TY_VOID));
        }
        if (!strcmp(mname, "emplace_front") && nargs >= 1) {
            uint16_t temp;
            if (elem->struct_id >= 0 && TU->structs[elem->struct_id].is_pair && nargs >= 2) {
                CppStruct *ps = &TU->structs[elem->struct_id];
                uint32_t pesz = cpp_type_size(elem);
                uint32_t toff = stack_alloc(pesz ? pesz : 8, cpp_type_align(elem));
                temp = stack_addr(toff);
                zero_fill(temp, pesz, line);
                for (int i = 0; i < nargs && i < ps->nfields; i++)
                    seq_store_field_init(add_off(temp, (int32_t)ps->fields[i].offset),
                                         &ps->fields[i].type, args[i], line);
            } else {
                CppValue v = lower_expr(args[0]);
                temp = seq_materialize(elem, &v, line);
            }
            uint16_t sz = vec_load_size(addr);
            vec_reserve(addr, elem, node(OP_ADD, FLAG_PURE, 0, sz, const_int(1), 0), line);
            seq_shift_up(addr, elem, const_int(0), line);
            seq_store_elem_at(addr, elem, const_int(0), temp);
            vec_set_size(addr, node(OP_ADD, FLAG_PURE, 0, sz, const_int(1), 0));
            return make_value(seq_elem_addr(addr, elem, const_int(0)), ept);
        }
        if (!strcmp(mname, "pop_front") && nargs == 0) {
            (void)seq_erase_at(addr, elem, const_int(0), line);
            return make_value(const_int(0), cpp_type_scalar(TY_VOID));
        }
        if (!strcmp(mname, "pop_back") && nargs == 0) {
            uint16_t sz = vec_load_size(addr);
            vec_set_size(addr, node(OP_SUB, FLAG_PURE, 0, sz, const_int(1), 0));
            return make_value(const_int(0), cpp_type_scalar(TY_VOID));
        }
        if (!strcmp(mname, "assign") && nargs >= 1) {
            vec_set_size(addr, const_int(0));
            if (nargs == 2) {
                noemit++;
                CppValue cv0 = lower_expr(args[0]);
                noemit--;
                if (cv0.type.ptr > 0 || cv0.type.struct_id >= 0) {
                    /* range form: append *it for it in [first,last) */
                    CppValue fv = lower_expr(args[0]);
                    CppValue lv2 = lower_expr(args[1]);
                    uint16_t itp = rvalue_of(fv);
                    uint16_t ite = rvalue_of(lv2);
                    uint32_t ioff = stack_alloc(8, 8);
                    store_at(stack_addr(ioff), &u64t, 0, itp);
                    uint32_t llbl9 = cf_new_label(line), dlbl9 = cf_new_label(line);
                    emit_label(llbl9);
                    uint16_t cur9 = load_at(stack_addr(ioff), &u64t, 0);
                    uint16_t cnd9 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, cur9, ite, 0);
                    node(OP_BRZ, 0, 0, cnd9, WIRE_NONE, (int32_t)dlbl9);
                    CppValue ev9 = make_value(load_at(cur9, elem, 0), *elem);
                    vec_push_back(addr, elem, &ev9, line);
                    store_at(stack_addr(ioff), &u64t, 0,
                             node(OP_ADD, FLAG_PURE, 0, cur9,
                                  const_int((int64_t)desz9), 0));
                    emit_jump(llbl9);
                    emit_label(dlbl9);
                } else {
                    CppValue cntv = lower_expr(args[0]);
                    uint16_t cnt = convert_wire(rvalue_of(cntv), &cntv.type, &u64t, line);
                    CppValue vv = lower_expr(args[1]);
                    uint16_t temp = seq_materialize(elem, &vv, line);
                    uint32_t ioff = stack_alloc(8, 8);
                    store_at(stack_addr(ioff), &u64t, 0, const_int(0));
                    uint32_t llbl9 = cf_new_label(line), dlbl9 = cf_new_label(line);
                    emit_label(llbl9);
                    uint16_t iv9 = load_at(stack_addr(ioff), &u64t, 0);
                    uint16_t cnd9 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, iv9, cnt, 0);
                    node(OP_BRZ, 0, 0, cnd9, WIRE_NONE, (int32_t)dlbl9);
                    CppValue ev9 = make_value(temp, *elem);
                    ev9.lvalue = true;
                    ev9.addr = temp;
                    vec_push_back(addr, elem, &ev9, line);
                    store_at(stack_addr(ioff), &u64t, 0,
                             node(OP_ADD, FLAG_PURE, 0, iv9, const_int(1), 0));
                    emit_jump(llbl9);
                    emit_label(dlbl9);
                }
            } else if (nargs == 1) {
                CppValue iv9 = lower_expr(args[0]);
                if (iv9.type.struct_id >= 0 && TU->structs[iv9.type.struct_id].is_initializer_list)
                    vec_copy_assign(addr, iv9.lvalue ? iv9.addr : iv9.wire, elem, line);
                else
                    cpp_die(line, "unsupported deque::assign form");
            }
            return make_value(const_int(0), cpp_type_scalar(TY_VOID));
        }
    }
    /* ---- std::queue / std::stack / std::priority_queue ---- */
    if (cs->is_queue || cs->is_stack || cs->is_priority_queue) {
        if (!strcmp(mname, "push") && nargs == 1) {
            CppValue v = lower_expr(args[0]);
            if (cs->is_priority_queue) {
                uint16_t temp = seq_materialize(elem, &v, line);
                uint16_t szq = vec_load_size(addr);
                uint32_t ioffq = stack_alloc(8, 8);
                store_at(stack_addr(ioffq), &u64t, 0, const_int(0));
                uint32_t ll9 = cf_new_label(line), dl9 = cf_new_label(line), fd9 = cf_new_label(line);
                emit_label(ll9);
                uint16_t iv9 = load_at(stack_addr(ioffq), &u64t, 0);
                uint16_t cnd9 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, iv9, szq, 0);
                node(OP_BRZ, 0, 0, cnd9, WIRE_NONE, (int32_t)fd9);
                uint16_t ea9 = seq_elem_addr(addr, elem, iv9);
                uint16_t less9 = seq_key_compare(ea9, temp, elem, TOP_LT, line);
                node(OP_BRZ, 0, 0, less9, WIRE_NONE, (int32_t)dl9);
                emit_jump(fd9);
                emit_label(dl9);
                store_at(stack_addr(ioffq), &u64t, 0, node(OP_ADD, FLAG_PURE, 0, iv9, const_int(1), 0));
                emit_jump(ll9);
                emit_label(fd9);
                uint16_t idxq = load_at(stack_addr(ioffq), &u64t, 0);
                vec_reserve(addr, elem, node(OP_ADD, FLAG_PURE, 0, szq, const_int(1), 0), line);
                seq_shift_up(addr, elem, idxq, line);
                seq_store_elem_at(addr, elem, idxq, temp);
                vec_set_size(addr, node(OP_ADD, FLAG_PURE, 0, szq, const_int(1), 0));
            } else {
                vec_push_back(addr, elem, &v, line);
            }
            return make_value(const_int(0), cpp_type_scalar(TY_VOID));
        }
        if (!strcmp(mname, "emplace") && nargs >= 1) {
            uint16_t temp;
            if (elem->struct_id >= 0 && TU->structs[elem->struct_id].is_pair && nargs >= 2) {
                CppStruct *ps = &TU->structs[elem->struct_id];
                uint32_t pesz = cpp_type_size(elem);
                uint32_t toff = stack_alloc(pesz ? pesz : 8, cpp_type_align(elem));
                temp = stack_addr(toff);
                zero_fill(temp, pesz, line);
                for (int i = 0; i < nargs && i < ps->nfields; i++)
                    seq_store_field_init(add_off(temp, (int32_t)ps->fields[i].offset),
                                         &ps->fields[i].type, args[i], line);
            } else {
                CppValue v = lower_expr(args[0]);
                temp = seq_materialize(elem, &v, line);
            }
            if (cs->is_priority_queue) {
                uint16_t szq = vec_load_size(addr);
                uint32_t ioffq = stack_alloc(8, 8);
                store_at(stack_addr(ioffq), &u64t, 0, const_int(0));
                uint32_t ll9 = cf_new_label(line), dl9 = cf_new_label(line), fd9 = cf_new_label(line);
                emit_label(ll9);
                uint16_t iv9 = load_at(stack_addr(ioffq), &u64t, 0);
                uint16_t cnd9 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, iv9, szq, 0);
                node(OP_BRZ, 0, 0, cnd9, WIRE_NONE, (int32_t)fd9);
                uint16_t ea9 = seq_elem_addr(addr, elem, iv9);
                uint16_t less9 = seq_key_compare(ea9, temp, elem, TOP_LT, line);
                node(OP_BRZ, 0, 0, less9, WIRE_NONE, (int32_t)dl9);
                emit_jump(fd9);
                emit_label(dl9);
                store_at(stack_addr(ioffq), &u64t, 0, node(OP_ADD, FLAG_PURE, 0, iv9, const_int(1), 0));
                emit_jump(ll9);
                emit_label(fd9);
                uint16_t idxq = load_at(stack_addr(ioffq), &u64t, 0);
                vec_reserve(addr, elem, node(OP_ADD, FLAG_PURE, 0, szq, const_int(1), 0), line);
                seq_shift_up(addr, elem, idxq, line);
                seq_store_elem_at(addr, elem, idxq, temp);
                vec_set_size(addr, node(OP_ADD, FLAG_PURE, 0, szq, const_int(1), 0));
                return make_value(seq_elem_addr(addr, elem, idxq), ept);
            }
            {
                CppValue ev9 = make_value(temp, *elem);
                ev9.lvalue = true;
                ev9.addr = temp;
                vec_push_back(addr, elem, &ev9, line);
                uint16_t szq = vec_load_size(addr);
                return make_value(seq_elem_addr(addr, elem,
                                                node(OP_SUB, FLAG_PURE, 0, szq, const_int(1), 0)), ept);
            }
        }
        if (!strcmp(mname, "pop") && nargs == 0) {
            if (cs->is_queue || cs->is_priority_queue)
                (void)seq_erase_at(addr, elem, const_int(0), line);
            else {
                uint16_t szq = vec_load_size(addr);
                vec_set_size(addr, node(OP_SUB, FLAG_PURE, 0, szq, const_int(1), 0));
            }
            return make_value(const_int(0), cpp_type_scalar(TY_VOID));
        }
        if (!strcmp(mname, "top") && nargs == 0) {
            if (cs->is_stack) {
                uint16_t idxq = node(OP_SUB, FLAG_PURE, 0, vec_load_size(addr), const_int(1), 0);
                return make_lvalue(seq_elem_addr(addr, elem, idxq), *elem);
            }
            return make_lvalue(vec_load_data(addr, elem), *elem);
        }
        if (!strcmp(mname, "front") && nargs == 0 && cs->is_queue)
            return make_lvalue(vec_load_data(addr, elem), *elem);
        if (!strcmp(mname, "back") && nargs == 0 && cs->is_queue) {
            uint16_t idxq = node(OP_SUB, FLAG_PURE, 0, vec_load_size(addr), const_int(1), 0);
            return make_lvalue(seq_elem_addr(addr, elem, idxq), *elem);
        }
    }
    /* ---- std::forward_list ---- */
    if (cs->is_forward_list) {
        uint32_t esz = cpp_type_size(elem);
        if ((!strcmp(mname, "before_begin") || !strcmp(mname, "cbefore_begin")) && nargs == 0) {
            uint16_t w = node(OP_SUB, FLAG_PURE, 0, vec_load_data(addr, elem),
                              const_int((int64_t)esz), 0);
            return make_value(w, ept);
        }
        if (!strcmp(mname, "push_front") && nargs == 1) {
            CppValue v = lower_expr(args[0]);
            uint16_t temp = seq_materialize(elem, &v, line);
            uint16_t sz = vec_load_size(addr);
            vec_reserve(addr, elem, node(OP_ADD, FLAG_PURE, 0, sz, const_int(1), 0), line);
            seq_shift_up(addr, elem, const_int(0), line);
            seq_store_elem_at(addr, elem, const_int(0), temp);
            vec_set_size(addr, node(OP_ADD, FLAG_PURE, 0, sz, const_int(1), 0));
            return make_value(const_int(0), cpp_type_scalar(TY_VOID));
        }
        if (!strcmp(mname, "emplace_front") && nargs >= 1) {
            uint16_t temp;
            if (elem->struct_id >= 0 && TU->structs[elem->struct_id].is_pair && nargs >= 2) {
                CppStruct *ps = &TU->structs[elem->struct_id];
                uint32_t pesz = cpp_type_size(elem);
                uint32_t toff = stack_alloc(pesz ? pesz : 8, cpp_type_align(elem));
                temp = stack_addr(toff);
                zero_fill(temp, pesz, line);
                for (int i = 0; i < nargs && i < ps->nfields; i++)
                    seq_store_field_init(add_off(temp, (int32_t)ps->fields[i].offset),
                                         &ps->fields[i].type, args[i], line);
            } else {
                CppValue v = lower_expr(args[0]);
                temp = seq_materialize(elem, &v, line);
            }
            uint16_t sz = vec_load_size(addr);
            vec_reserve(addr, elem, node(OP_ADD, FLAG_PURE, 0, sz, const_int(1), 0), line);
            seq_shift_up(addr, elem, const_int(0), line);
            seq_store_elem_at(addr, elem, const_int(0), temp);
            vec_set_size(addr, node(OP_ADD, FLAG_PURE, 0, sz, const_int(1), 0));
            return make_value(seq_elem_addr(addr, elem, const_int(0)), ept);
        }
        if (!strcmp(mname, "pop_front") && nargs == 0) {
            (void)seq_erase_at(addr, elem, const_int(0), line);
            return make_value(const_int(0), cpp_type_scalar(TY_VOID));
        }
        if (!strcmp(mname, "insert_after") && nargs == 2) {
            CppValue pv = lower_expr(args[0]);
            uint16_t pos = rvalue_of(pv);
            CppValue v = lower_expr(args[1]);
            uint16_t temp = seq_materialize(elem, &v, line);
            uint16_t diff = node(OP_SUB, FLAG_PURE, 0, pos, vec_load_data(addr, elem), 0);
            uint16_t pidx = esz > 1 ? node(OP_SDIV, FLAG_PURE, 0, diff, const_int((int64_t)esz), 0) : diff;
            uint16_t idx = node(OP_ADD, FLAG_PURE, 0, pidx, const_int(1), 0);
            uint16_t sz = vec_load_size(addr);
            vec_reserve(addr, elem, node(OP_ADD, FLAG_PURE, 0, sz, const_int(1), 0), line);
            seq_shift_up(addr, elem, idx, line);
            seq_store_elem_at(addr, elem, idx, temp);
            vec_set_size(addr, node(OP_ADD, FLAG_PURE, 0, sz, const_int(1), 0));
            return make_value(seq_elem_addr(addr, elem, idx), ept);
        }
        if (!strcmp(mname, "erase_after") && nargs >= 1) {
            CppValue pv = lower_expr(args[0]);
            uint16_t pos = rvalue_of(pv);
            uint16_t diff = node(OP_SUB, FLAG_PURE, 0, pos, vec_load_data(addr, elem), 0);
            uint16_t pidx = esz > 1 ? node(OP_SDIV, FLAG_PURE, 0, diff, const_int((int64_t)esz), 0) : diff;
            uint16_t idx = node(OP_ADD, FLAG_PURE, 0, pidx, const_int(1), 0);
            if (nargs == 1) {
                (void)seq_erase_at(addr, elem, idx, line);
                return make_value(seq_elem_addr(addr, elem, idx), ept);
            }
            CppValue lv2 = lower_expr(args[1]);
            uint16_t lastd = node(OP_SUB, FLAG_PURE, 0, rvalue_of(lv2), vec_load_data(addr, elem), 0);
            uint16_t cntb = node(OP_SUB, FLAG_PURE, 0, lastd, diff, 0);
            uint16_t cnt = esz > 1 ? node(OP_SDIV, FLAG_PURE, 0, cntb, const_int((int64_t)esz), 0) : cntb;
            uint16_t sz = vec_load_size(addr);
            uint32_t done = cf_new_label(line);
            uint16_t nz = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, cnt, const_int(0), 0);
            node(OP_BRZ, 0, 0, nz, WIRE_NONE, (int32_t)done);
            uint16_t dst = seq_elem_addr(addr, elem, idx);
            uint16_t src = node(OP_ADD, FLAG_PURE, 0, vec_load_data(addr, elem),
                                scale_index(node(OP_ADD, FLAG_PURE, 0, idx, cnt, 0), esz), 0);
            uint16_t tail = node(OP_SUB, FLAG_PURE, 0, sz, node(OP_ADD, FLAG_PURE, 0, idx, cnt, 0), 0);
            uint16_t bytes = node(OP_MUL, FLAG_PURE, 0, tail, const_int((int64_t)esz), 0);
            uint16_t aws[3] = {dst, src, bytes};
            CppType ats[3] = {cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_VOID), u64t};
            ats[0].ptr = 1; ats[1].ptr = 1;
            emit_extern_call("memmove", aws, ats, 3, line);
            vec_set_size(addr, node(OP_SUB, FLAG_PURE, 0, sz, cnt, 0));
            emit_label(done);
            return make_value(seq_elem_addr(addr, elem, idx), ept);
        }
        if (!strcmp(mname, "splice_after") && nargs >= 2) {
            CppValue pv = lower_expr(args[0]);
            uint16_t pos = rvalue_of(pv);
            CppValue ov = lower_expr(args[1]);
            uint16_t oaddr = ov.lvalue ? ov.addr : ov.wire;
            uint16_t first = vec_load_data(oaddr, elem);
            uint16_t last = 0;
            uint16_t cnt = vec_load_size(oaddr);
            if (nargs == 3) {
                /* splice_after(pos, x, it): moves the element after it */
                CppValue fv = lower_expr(args[2]);
                first = rvalue_of(fv);
                cnt = const_int(1);
                last = node(OP_ADD, FLAG_PURE, 0, first, const_int((int64_t)esz), 0);
                first = node(OP_ADD, FLAG_PURE, 0, first, const_int((int64_t)esz), 0);
            } else if (nargs == 4) {
                /* splice_after(pos, x, first, last): moves (first, last) */
                CppValue fv = lower_expr(args[2]);
                CppValue lv3 = lower_expr(args[3]);
                first = rvalue_of(fv);
                last = rvalue_of(lv3);
                uint16_t diff = node(OP_SUB, FLAG_PURE, 0, last, first, 0);
                cnt = esz > 1 ? node(OP_SDIV, FLAG_PURE, 0, diff, const_int((int64_t)esz), 0) : diff;
                cnt = node(OP_SUB, FLAG_PURE, 0, cnt, const_int(1), 0);
                first = node(OP_ADD, FLAG_PURE, 0, first, const_int((int64_t)esz), 0);
            }
            (void)last;
            /* copy the moved range to a temp heap buffer */
            uint16_t bytes = node(OP_MUL, FLAG_PURE, 0, cnt, const_int((int64_t)esz), 0);
            uint16_t maws[2] = {bytes, const_int(1)};
            CppType mats[2] = {cpp_type_scalar(TY_U64), cpp_type_scalar(TY_U64)};
            uint16_t temp = emit_extern_call("calloc", maws, mats, 2, line);
            {
                uint16_t caws[3] = {temp, first, bytes};
                CppType cats[3] = {cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_VOID), u64t};
                cats[0].ptr = 1; cats[1].ptr = 1;
                emit_extern_call("memcpy", caws, cats, 3, line);
            }
            /* erase the range from the source */
            {
                uint16_t odiff = node(OP_SUB, FLAG_PURE, 0, first, vec_load_data(oaddr, elem), 0);
                uint16_t oidx = esz > 1 ? node(OP_SDIV, FLAG_PURE, 0, odiff, const_int((int64_t)esz), 0) : odiff;
                uint16_t osz = vec_load_size(oaddr);
                uint16_t dst = seq_elem_addr(oaddr, elem, oidx);
                uint16_t src = node(OP_ADD, FLAG_PURE, 0, vec_load_data(oaddr, elem),
                                    scale_index(node(OP_ADD, FLAG_PURE, 0, oidx, cnt, 0), esz), 0);
                uint16_t tail = node(OP_SUB, FLAG_PURE, 0, osz, node(OP_ADD, FLAG_PURE, 0, oidx, cnt, 0), 0);
                uint16_t tbytes = node(OP_MUL, FLAG_PURE, 0, tail, const_int((int64_t)esz), 0);
                uint32_t done = cf_new_label(line);
                uint16_t nz = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, tail, const_int(0), 0);
                node(OP_BRZ, 0, 0, nz, WIRE_NONE, (int32_t)done);
                uint16_t eaws[3] = {dst, src, tbytes};
                CppType eats[3] = {cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_VOID), u64t};
                eats[0].ptr = 1; eats[1].ptr = 1;
                emit_extern_call("memmove", eaws, eats, 3, line);
                emit_label(done);
                vec_set_size(oaddr, node(OP_SUB, FLAG_PURE, 0, osz, cnt, 0));
            }
            /* insert temp range after pos in this list */
            {
                uint16_t diff = node(OP_SUB, FLAG_PURE, 0, pos, vec_load_data(addr, elem), 0);
                uint16_t pidx = esz > 1 ? node(OP_SDIV, FLAG_PURE, 0, diff, const_int((int64_t)esz), 0) : diff;
                uint16_t idx = node(OP_ADD, FLAG_PURE, 0, pidx, const_int(1), 0);
                uint16_t sz = vec_load_size(addr);
                vec_reserve(addr, elem, node(OP_ADD, FLAG_PURE, 0, sz, cnt, 0), line);
                /* (same-list splice with source before pos shifts the
                 * insert index; recompute from the temp copy is not
                 * possible here, so same-list backward splices keep the
                 * pre-erase index -- documented simplification) */
                seq_shift_up_n(addr, elem, idx, cnt, line);
                uint16_t dst = seq_elem_addr(addr, elem, idx);
                uint16_t caws[3] = {dst, temp, bytes};
                CppType cats[3] = {cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_VOID), u64t};
                cats[0].ptr = 1; cats[1].ptr = 1;
                emit_extern_call("memcpy", caws, cats, 3, line);
                vec_set_size(addr, node(OP_ADD, FLAG_PURE, 0, sz, cnt, 0));
            }
            {
                uint16_t faws[1] = {temp};
                CppType fats[1] = {cpp_type_scalar(TY_VOID)};
                fats[0].ptr = 1;
                emit_extern_call("free", faws, fats, 1, line);
            }
            return make_value(const_int(0), cpp_type_scalar(TY_VOID));
        }
        if (!strcmp(mname, "merge") && nargs >= 1) {
            CppFunction *cmpfn = NULL;
            uint16_t cmp_this = WIRE_NONE;
            if (nargs > 1) {
                noemit++;
                CppValue ctp = lower_expr(args[1]);
                noemit--;
                if (!type_is_class(&ctp.type))
                    cpp_die(line, "forward_list::merge comparator must be a functor object");
                CppType cargt[2] = {*elem, *elem};
                int cowner = -1;
                cmpfn = find_method_full(ctp.type.struct_id, "operator()", cargt, 2, 0, &cowner);
                if (!cmpfn)
                    cpp_die(line, "merge comparator has no viable operator()");
                CppValue cvv = lower_expr(args[1]);
                cmp_this = adjust_this(cvv.lvalue ? cvv.addr : cvv.wire,
                                       ctp.type.struct_id, cowner);
            }
            CppValue ov = lower_expr(args[0]);
            uint16_t oaddr = ov.lvalue ? ov.addr : ov.wire;
            uint16_t sz1 = vec_load_size(addr);
            uint16_t sz2 = vec_load_size(oaddr);
            uint16_t total = node(OP_ADD, FLAG_PURE, 0, sz1, sz2, 0);
            uint16_t bytes = node(OP_MUL, FLAG_PURE, 0, total, const_int((int64_t)esz), 0);
            uint16_t maws[2] = {bytes, const_int(1)};
            CppType mats[2] = {cpp_type_scalar(TY_U64), cpp_type_scalar(TY_U64)};
            uint16_t temp = emit_extern_call("calloc", maws, mats, 2, line);
            uint32_t i_off = stack_alloc(8, 8), j_off = stack_alloc(8, 8), k_off = stack_alloc(8, 8);
            store_at(stack_addr(i_off), &u64t, 0, const_int(0));
            store_at(stack_addr(j_off), &u64t, 0, const_int(0));
            store_at(stack_addr(k_off), &u64t, 0, const_int(0));
            uint32_t loop_lbl = cf_new_label(line), done_lbl = cf_new_label(line);
            emit_label(loop_lbl);
            uint16_t iw = load_at(stack_addr(i_off), &u64t, 0);
            uint16_t jw = load_at(stack_addr(j_off), &u64t, 0);
            uint16_t kw = load_at(stack_addr(k_off), &u64t, 0);
            /* while i<sz1 && j<sz2 */
            uint16_t c1 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, iw, sz1, 0);
            uint16_t c2 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, jw, sz2, 0);
            uint16_t both = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                                 node(OP_MUL, FLAG_PURE, 0, c1, c2, 0), const_int(0), 0);
            node(OP_BRZ, 0, 0, both, WIRE_NONE, (int32_t)done_lbl);
            uint16_t ea = seq_elem_addr(addr, elem, iw);
            uint16_t eb = seq_elem_addr(oaddr, elem, jw);
            uint16_t take_b = cmpfn ? seq_call_cmp2(cmpfn, cmp_this, eb, ea, elem, line)
                                     : seq_key_compare(eb, ea, elem, TOP_LT, line);
            uint32_t take_a_lbl = cf_new_label(line);
            node(OP_BRZ, 0, 0, take_b, WIRE_NONE, (int32_t)take_a_lbl);
            /* take from other (j) */
            {
                uint16_t dst = node(OP_ADD, FLAG_PURE, 0, temp, scale_index(kw, esz), 0);
                node(OP_MEM_BLOCK, 0, 0, dst, eb, (int32_t)esz);
                store_at(stack_addr(j_off), &u64t, 0, node(OP_ADD, FLAG_PURE, 0, jw, const_int(1), 0));
                store_at(stack_addr(k_off), &u64t, 0, node(OP_ADD, FLAG_PURE, 0, kw, const_int(1), 0));
                emit_jump(loop_lbl);
            }
            emit_label(take_a_lbl);
            {
                uint16_t dst = node(OP_ADD, FLAG_PURE, 0, temp, scale_index(kw, esz), 0);
                node(OP_MEM_BLOCK, 0, 0, dst, ea, (int32_t)esz);
                store_at(stack_addr(i_off), &u64t, 0, node(OP_ADD, FLAG_PURE, 0, iw, const_int(1), 0));
                store_at(stack_addr(k_off), &u64t, 0, node(OP_ADD, FLAG_PURE, 0, kw, const_int(1), 0));
                emit_jump(loop_lbl);
            }
            emit_label(done_lbl);
            /* tail of a */
            {
                uint32_t tl = cf_new_label(line), td = cf_new_label(line);
                emit_label(tl);
                uint16_t iw2 = load_at(stack_addr(i_off), &u64t, 0);
                uint16_t kw2 = load_at(stack_addr(k_off), &u64t, 0);
                uint16_t cnd = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, iw2, sz1, 0);
                node(OP_BRZ, 0, 0, cnd, WIRE_NONE, (int32_t)td);
                uint16_t src = seq_elem_addr(addr, elem, iw2);
                uint16_t dst = node(OP_ADD, FLAG_PURE, 0, temp, scale_index(kw2, esz), 0);
                node(OP_MEM_BLOCK, 0, 0, dst, src, (int32_t)esz);
                store_at(stack_addr(i_off), &u64t, 0, node(OP_ADD, FLAG_PURE, 0, iw2, const_int(1), 0));
                store_at(stack_addr(k_off), &u64t, 0, node(OP_ADD, FLAG_PURE, 0, kw2, const_int(1), 0));
                emit_jump(tl);
                emit_label(td);
            }
            /* tail of b */
            {
                uint32_t tl = cf_new_label(line), td = cf_new_label(line);
                emit_label(tl);
                uint16_t jw2 = load_at(stack_addr(j_off), &u64t, 0);
                uint16_t kw2 = load_at(stack_addr(k_off), &u64t, 0);
                uint16_t cnd = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, jw2, sz2, 0);
                node(OP_BRZ, 0, 0, cnd, WIRE_NONE, (int32_t)td);
                uint16_t src = seq_elem_addr(oaddr, elem, jw2);
                uint16_t dst = node(OP_ADD, FLAG_PURE, 0, temp, scale_index(kw2, esz), 0);
                node(OP_MEM_BLOCK, 0, 0, dst, src, (int32_t)esz);
                store_at(stack_addr(j_off), &u64t, 0, node(OP_ADD, FLAG_PURE, 0, jw2, const_int(1), 0));
                store_at(stack_addr(k_off), &u64t, 0, node(OP_ADD, FLAG_PURE, 0, kw2, const_int(1), 0));
                emit_jump(tl);
                emit_label(td);
            }
            vec_reserve(addr, elem, total, line);
            {
                uint16_t caws[3] = {vec_load_data(addr, elem), temp, bytes};
                CppType cats[3] = {cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_VOID), u64t};
                cats[0].ptr = 1; cats[1].ptr = 1;
                emit_extern_call("memcpy", caws, cats, 3, line);
            }
            vec_set_size(addr, total);
            vec_set_size(oaddr, const_int(0));
            {
                uint16_t faws[1] = {temp};
                CppType fats[1] = {cpp_type_scalar(TY_VOID)};
                fats[0].ptr = 1;
                emit_extern_call("free", faws, fats, 1, line);
            }
            return make_value(const_int(0), cpp_type_scalar(TY_VOID));
        }
    }


    if (!strcmp(mname, "get_allocator") && nargs == 0) {
        CppType vt = cpp_type_scalar(TY_VOID);
        vt.ptr = 1;
        return make_value(const_int(0), vt);
    }
    cpp_die(line, "unsupported %s method '%s' for this container",
            cs->is_list ? "list" : cs->is_set ? "set" : cs->is_deque ? "deque" : cs->is_queue ? "queue" : cs->is_stack ? "stack" : cs->is_priority_queue ? "priority_queue" : "map", mname);
    return make_value(const_int(0), cpp_type_scalar(TY_VOID));
}


static CppValue lower_vector_method_call(int sid, uint16_t addr, const char *mname,
                                         CppExpr **args, int nargs, int line) {
    if (TU->structs[sid].is_vector) {
        cur_core_uses_vector = true;
        CppType *elem = &TU->structs[sid].vec_elem;
        CppType u64t = cpp_type_scalar(TY_U64);
        CppType ept = vec_data_type(elem);
        if (!strcmp(mname, "push_back") && nargs == 1) {
            CppValue v = lower_expr(args[0]);
            vec_push_back(addr, elem, &v, line);
            return make_value(const_int(0), cpp_type_scalar(TY_VOID));
        }
        if (!strcmp(mname, "size") && nargs == 0)
            return make_value(vec_load_size(addr), u64t);
        if (!strcmp(mname, "capacity") && nargs == 0)
            return make_value(vec_load_cap(addr), u64t);
        if (!strcmp(mname, "empty") && nargs == 0) {
            uint16_t eq = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                               vec_load_size(addr), const_int(0), 0);
            return make_value(eq, cpp_type_scalar(TY_BOOL));
        }
        if (!strcmp(mname, "max_size") && nargs == 0)
            return make_value(const_int(INT64_MAX / 8), u64t);
        if (!strcmp(mname, "reserve") && nargs == 1) {
            CppValue v = lower_expr(args[0]);
            vec_reserve(addr, elem, convert_wire(rvalue_of(v), &v.type, &u64t, line), line);
            return make_value(const_int(0), cpp_type_scalar(TY_VOID));
        }
        if (!strcmp(mname, "resize") && (nargs == 1 || nargs == 2)) {
            CppValue nv = lower_expr(args[0]);
            uint16_t nw = convert_wire(rvalue_of(nv), &nv.type, &u64t, line);
            CppValue *vp = NULL;
            CppValue vv;
            if (nargs == 2) {
                vv = lower_expr(args[1]);
                vp = &vv;
            }
            vec_resize(addr, elem, nw, vp, line);
            return make_value(const_int(0), cpp_type_scalar(TY_VOID));
        }
        if (!strcmp(mname, "clear") && nargs == 0) {
            vec_set_size(addr, const_int(0));
            return make_value(const_int(0), cpp_type_scalar(TY_VOID));
        }
        if (!strcmp(mname, "shrink_to_fit") && nargs == 0) {
            uint16_t bytes = node(OP_MUL, FLAG_PURE, 0, vec_load_size(addr),
                                  const_int((int64_t)cpp_type_size(elem)), 0);
            uint16_t aws[2] = {vec_load_data(addr, elem), bytes};
            CppType ats[2] = {cpp_type_scalar(TY_VOID), u64t};
            ats[0].ptr = 1;
            vec_set_data(addr, elem, emit_extern_call("realloc", aws, ats, 2, line));
            vec_set_cap(addr, vec_load_size(addr));
            return make_value(const_int(0), cpp_type_scalar(TY_VOID));
        }
        if (!strcmp(mname, "data") && nargs == 0)
            return make_value(vec_load_data(addr, elem), ept);
        if ((!strcmp(mname, "begin") || !strcmp(mname, "cbegin")) && nargs == 0)
            return make_value(vec_load_data(addr, elem), ept);
        if ((!strcmp(mname, "end") || !strcmp(mname, "cend")) && nargs == 0) {
            uint16_t off = scale_index(vec_load_size(addr), cpp_type_size(elem));
            uint16_t w = node(OP_ADD, FLAG_PURE, 0, vec_load_data(addr, elem), off, 0);
            return make_value(w, ept);
        }
        if ((!strcmp(mname, "rbegin") || !strcmp(mname, "crbegin")) && nargs == 0) {
            uint16_t off = const_int((int64_t)cpp_type_size(elem));
            uint16_t endp = node(OP_ADD, FLAG_PURE, 0, vec_load_data(addr, elem),
                                 scale_index(vec_load_size(addr), cpp_type_size(elem)), 0);
            uint16_t rp = node(OP_SUB, FLAG_PURE, 0, endp, off, 0);
            return make_reviter_value(rp, elem, line);
        }
        if ((!strcmp(mname, "rend") || !strcmp(mname, "crend")) && nargs == 0) {
            uint16_t off = const_int((int64_t)cpp_type_size(elem));
            uint16_t rp = node(OP_SUB, FLAG_PURE, 0, vec_load_data(addr, elem), off, 0);
            return make_reviter_value(rp, elem, line);
        }
        if (!strcmp(mname, "front") && nargs == 0)
            return make_lvalue(vec_load_data(addr, elem), *elem);
        if (!strcmp(mname, "back") && nargs == 0) {
            uint16_t idx = node(OP_SUB, FLAG_PURE, 0, vec_load_size(addr), const_int(1), 0);
            return make_lvalue(vec_elem_addr_at(addr, elem, idx), *elem);
        }
        if (!strcmp(mname, "at") && nargs == 1) {
            CppValue v = lower_expr(args[0]);
            uint16_t iw = convert_wire(rvalue_of(v), &v.type, &u64t, line);
            vec_check_index(addr, iw, line);
            return make_lvalue(vec_elem_addr_at(addr, elem, iw), *elem);
        }
        if (!strcmp(mname, "pop_back") && nargs == 0) {
            uint16_t sz = node(OP_SUB, FLAG_PURE, 0, vec_load_size(addr), const_int(1), 0);
            vec_set_size(addr, sz);
            return make_value(const_int(0), cpp_type_scalar(TY_VOID));
        }
        if (!strcmp(mname, "swap") && nargs == 1) {
            CppValue ov = lower_expr(args[0]);
            uint16_t oaddr = ov.lvalue ? ov.addr : ov.wire;
            if (!type_is_vector(&ov.type))
                cpp_die(line, "vector::swap requires another vector");
            uint32_t tmpoff = stack_alloc(24, 8);
            uint16_t tmp = stack_addr(tmpoff);
            node(OP_MEM_BLOCK, 0, 0, tmp, addr, 24);
            node(OP_MEM_BLOCK, 0, 0, addr, oaddr, 24);
            node(OP_MEM_BLOCK, 0, 0, oaddr, tmp, 24);
            return make_value(const_int(0), cpp_type_scalar(TY_VOID));
        }
        if (!strcmp(mname, "assign") && nargs == 2) {
            /* (count, value) or (first, last) -- distinguished by the
             * second argument being a pointer into a range */
            noemit++;
            CppValue probe1 = lower_expr(args[0]);
            CppValue probe2 = lower_expr(args[1]);
            noemit--;
            vec_set_size(addr, const_int(0));
            if ((probe1.type.ptr > 0 || probe1.type.ndims > 0) &&
                probe2.type.ptr > 0) {
                CppValue b = lower_expr(args[0]);
                CppValue en = lower_expr(args[1]);
                uint16_t bw = rvalue_of(b);
                uint16_t ew = rvalue_of(en);
                uint16_t cntb = node(OP_SUB, FLAG_PURE, 0, ew, bw, 0);
                uint16_t cnt = cpp_type_size(elem) > 1
                    ? node(OP_SDIV, FLAG_PURE, 0, cntb, const_int((int64_t)cpp_type_size(elem)), 0)
                    : cntb;
                vec_reserve(addr, elem, cnt, line);
                uint16_t bytes = node(OP_MUL, FLAG_PURE, 0, cnt,
                                      const_int((int64_t)cpp_type_size(elem)), 0);
                uint16_t aws[3] = {vec_load_data(addr, elem), bw, bytes};
                CppType ats[3] = {cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_VOID), u64t};
                ats[0].ptr = 1;
                ats[1].ptr = 1;
                if (cpp_type_size(elem) > 0)
                    emit_extern_call("memcpy", aws, ats, 3, line);
                vec_set_size(addr, cnt);
            } else {
                CppValue nv = lower_expr(args[0]);
                CppValue vv = lower_expr(args[1]);
                vec_resize(addr, elem, convert_wire(rvalue_of(nv), &nv.type, &u64t, line),
                           &vv, line);
            }
            return make_value(const_int(0), cpp_type_scalar(TY_VOID));
        }
        if (!strcmp(mname, "insert") && nargs >= 2) {
            CppValue pv = lower_expr(args[0]);
            uint16_t pw = rvalue_of(pv);
            uint16_t data0 = vec_load_data(addr, elem);
            uint16_t idxb = node(OP_SUB, FLAG_PURE, 0, pw, data0, 0);
            uint16_t idx = cpp_type_size(elem) > 1
                ? node(OP_SDIV, FLAG_PURE, 0, idxb, const_int((int64_t)cpp_type_size(elem)), 0)
                : idxb;
            if (nargs == 2) {
                CppValue v = lower_expr(args[1]);
                uint16_t sz = vec_load_size(addr);
                uint16_t need = node(OP_ADD, FLAG_PURE, 0, sz, const_int(1), 0);
                vec_reserve(addr, elem, need, line);
                uint16_t tailbytes = node(OP_MUL, FLAG_PURE, 0,
                    node(OP_SUB, FLAG_PURE, 0, sz, idx, 0),
                    const_int((int64_t)cpp_type_size(elem)), 0);
                uint16_t aws[3] = {vec_elem_addr_at(addr, elem,
                    node(OP_ADD, FLAG_PURE, 0, idx, const_int(1), 0)),
                    vec_elem_addr_at(addr, elem, idx), tailbytes};
                CppType ats[3] = {cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_VOID), u64t};
                ats[0].ptr = 1;
                ats[1].ptr = 1;
                emit_extern_call("memmove", aws, ats, 3, line);
                vec_store_elem(addr, elem, idx, &v, line);
                vec_set_size(addr, need);
                return make_value(vec_elem_addr_at(addr, elem, idx), ept);
            }
            if (nargs == 3) {
                noemit++;
                CppValue probe = lower_expr(args[2]);
                noemit--;
                if (probe.type.ptr > 0) {
                    /* (pos, first, last) range insert */
                    CppValue b = lower_expr(args[1]);
                    CppValue en = lower_expr(args[2]);
                    uint16_t bw = rvalue_of(b);
                    uint16_t ew = rvalue_of(en);
                    uint16_t cntb = node(OP_SUB, FLAG_PURE, 0, ew, bw, 0);
                    uint16_t cnt = cpp_type_size(elem) > 1
                        ? node(OP_SDIV, FLAG_PURE, 0, cntb, const_int((int64_t)cpp_type_size(elem)), 0)
                        : cntb;
                    uint16_t sz = vec_load_size(addr);
                    uint16_t need = node(OP_ADD, FLAG_PURE, 0, sz, cnt, 0);
                    vec_reserve(addr, elem, need, line);
                    uint16_t tailbytes = node(OP_MUL, FLAG_PURE, 0,
                        node(OP_SUB, FLAG_PURE, 0, sz, idx, 0),
                        const_int((int64_t)cpp_type_size(elem)), 0);
                    uint16_t aws[3] = {vec_elem_addr_at(addr, elem,
                        node(OP_ADD, FLAG_PURE, 0, idx, cnt, 0)),
                        vec_elem_addr_at(addr, elem, idx), tailbytes};
                    CppType ats[3] = {cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_VOID), u64t};
                    ats[0].ptr = 1;
                    ats[1].ptr = 1;
                    emit_extern_call("memmove", aws, ats, 3, line);
                    uint16_t caws[3] = {vec_elem_addr_at(addr, elem, idx), bw,
                                        node(OP_MUL, FLAG_PURE, 0, cnt,
                                             const_int((int64_t)cpp_type_size(elem)), 0)};
                    emit_extern_call("memcpy", caws, ats, 3, line);
                    vec_set_size(addr, need);
                    return make_value(vec_elem_addr_at(addr, elem, idx), ept);
                }
                /* (pos, count, value): insert count copies */
                CppValue cv = lower_expr(args[1]);
                CppValue v = lower_expr(args[2]);
                uint16_t cnt = convert_wire(rvalue_of(cv), &cv.type, &u64t, line);
                uint32_t cntoff = stack_alloc(8, 8);
                uint16_t cntaddr = stack_addr(cntoff);
                store_at(cntaddr, &u64t, 0, const_int(0));
                uint32_t iloop = cf_new_label(line);
                uint32_t idone = cf_new_label(line);
                emit_label(iloop);
                uint16_t done_cnt = load_at(cntaddr, &u64t, 0);
                uint16_t ge = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HS, done_cnt, cnt, 0);
                node(OP_BRNZ, 0, 0, ge, WIRE_NONE, (int32_t)idone);
                uint16_t curidx = node(OP_ADD, FLAG_PURE, 0, idx, done_cnt, 0);
                uint16_t sz = vec_load_size(addr);
                uint16_t need = node(OP_ADD, FLAG_PURE, 0, sz, const_int(1), 0);
                vec_reserve(addr, elem, need, line);
                uint16_t tailbytes = node(OP_MUL, FLAG_PURE, 0,
                    node(OP_SUB, FLAG_PURE, 0, sz, idx, 0),
                    const_int((int64_t)cpp_type_size(elem)), 0);
                uint16_t aws[3] = {vec_elem_addr_at(addr, elem,
                    node(OP_ADD, FLAG_PURE, 0, curidx, const_int(1), 0)),
                    vec_elem_addr_at(addr, elem, curidx), tailbytes};
                CppType ats[3] = {cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_VOID), u64t};
                ats[0].ptr = 1;
                ats[1].ptr = 1;
                emit_extern_call("memmove", aws, ats, 3, line);
                vec_store_elem(addr, elem, curidx, &v, line);
                vec_set_size(addr, need);
                uint16_t ncnt = node(OP_ADD, FLAG_PURE, 0, done_cnt, const_int(1), 0);
                store_at(cntaddr, &u64t, 0, ncnt);
                emit_jump(iloop);
                emit_label(idone);
                return make_value(vec_elem_addr_at(addr, elem, idx), ept);
            }
            cpp_die(line, "this vector::insert form is not supported yet");
        }
        if (!strcmp(mname, "erase") && (nargs == 1 || nargs == 2)) {
            CppValue pv = lower_expr(args[0]);
            uint16_t pw = rvalue_of(pv);
            uint16_t data0 = vec_load_data(addr, elem);
            uint16_t idxb = node(OP_SUB, FLAG_PURE, 0, pw, data0, 0);
            uint16_t idx = cpp_type_size(elem) > 1
                ? node(OP_SDIV, FLAG_PURE, 0, idxb, const_int((int64_t)cpp_type_size(elem)), 0)
                : idxb;
            uint16_t cnt = const_int(1);
            uint16_t sz = vec_load_size(addr);
            if (nargs == 2) {
                CppValue ev = lower_expr(args[1]);
                uint16_t ew = rvalue_of(ev);
                uint16_t cntb = node(OP_SUB, FLAG_PURE, 0, ew, pw, 0);
                cnt = cpp_type_size(elem) > 1
                    ? node(OP_SDIV, FLAG_PURE, 0, cntb, const_int((int64_t)cpp_type_size(elem)), 0)
                    : cntb;
            }
            uint16_t tail_start = node(OP_ADD, FLAG_PURE, 0, idx, cnt, 0);
            uint16_t tailbytes = node(OP_MUL, FLAG_PURE, 0,
                node(OP_SUB, FLAG_PURE, 0, sz, tail_start, 0),
                const_int((int64_t)cpp_type_size(elem)), 0);
            uint16_t aws[3] = {vec_elem_addr_at(addr, elem, idx),
                               vec_elem_addr_at(addr, elem, tail_start), tailbytes};
            CppType ats[3] = {cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_VOID), u64t};
            ats[0].ptr = 1;
            ats[1].ptr = 1;
            emit_extern_call("memmove", aws, ats, 3, line);
            uint16_t nsz = node(OP_SUB, FLAG_PURE, 0, sz, cnt, 0);
            vec_set_size(addr, nsz);
            return make_value(vec_elem_addr_at(addr, elem, idx), ept);
        }
        if (!strcmp(mname, "emplace_back")) {
            uint16_t sz = vec_load_size(addr);
            uint16_t need = node(OP_ADD, FLAG_PURE, 0, sz, const_int(1), 0);
            vec_reserve(addr, elem, need, line);
            uint16_t dest = vec_elem_addr_at(addr, elem, sz);
            if (elem->struct_id >= 0 && elem->ptr == 0) {
                CppType argt5[128];
                for (int i = 0; i < nargs; i++) {
                    noemit++;
                    CppValue av = lower_expr(args[i]);
                    noemit--;
                    argt5[i] = av.type;
                }
                CppFunction *ctor = find_method(elem->struct_id,
                    TU->structs[elem->struct_id].name, argt5, nargs);
                if (ctor && ctor->is_ctor) {
                    zero_fill(dest, cpp_type_size(elem), line);
                    (void)call_method_fn(ctor, dest, args, nargs, line);
                } else if (nargs == 0) {
                    zero_fill(dest, cpp_type_size(elem), line);
                } else if (nargs == 1) {
                    CppValue av = lower_expr(args[0]);
                    vec_store_elem(addr, elem, sz, &av, line);
                } else {
                    cpp_die(line, "vector::emplace_back with multiple arguments requires a matching constructor");
                }
            } else if (nargs == 1) {
                CppValue av = lower_expr(args[0]);
                vec_store_elem(addr, elem, sz, &av, line);
            } else if (nargs == 0) {
                store_at(dest, elem, 0, convert_wire(const_int(0),
                    &(CppType){.base = TY_I64, .struct_id = -1}, elem, line));
            } else {
                cpp_die(line, "vector::emplace_back with multiple arguments is not supported yet");
            }
            vec_set_size(addr, need);
            return make_value(vec_elem_addr_at(addr, elem, sz), *elem);
        }
        if (!strcmp(mname, "emplace") && nargs >= 1) {
            CppValue pv = lower_expr(args[0]);
            uint16_t pw = rvalue_of(pv);
            uint16_t data0 = vec_load_data(addr, elem);
            uint16_t idxb = node(OP_SUB, FLAG_PURE, 0, pw, data0, 0);
            uint16_t idx = cpp_type_size(elem) > 1
                ? node(OP_SDIV, FLAG_PURE, 0, idxb, const_int((int64_t)cpp_type_size(elem)), 0)
                : idxb;
            uint16_t sz = vec_load_size(addr);
            uint16_t need = node(OP_ADD, FLAG_PURE, 0, sz, const_int(1), 0);
            vec_reserve(addr, elem, need, line);
            uint16_t tailbytes = node(OP_MUL, FLAG_PURE, 0,
                node(OP_SUB, FLAG_PURE, 0, sz, idx, 0),
                const_int((int64_t)cpp_type_size(elem)), 0);
            uint16_t aws[3] = {vec_elem_addr_at(addr, elem,
                node(OP_ADD, FLAG_PURE, 0, idx, const_int(1), 0)),
                vec_elem_addr_at(addr, elem, idx), tailbytes};
            CppType ats[3] = {cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_VOID), u64t};
            ats[0].ptr = 1;
            ats[1].ptr = 1;
            emit_extern_call("memmove", aws, ats, 3, line);
            uint16_t dest = vec_elem_addr_at(addr, elem, idx);
            int cargs_n = nargs - 1;
            if (elem->struct_id >= 0 && elem->ptr == 0) {
                CppType argt6[128];
                for (int i = 0; i < cargs_n; i++) {
                    noemit++;
                    CppValue av = lower_expr(args[i + 1]);
                    noemit--;
                    argt6[i] = av.type;
                }
                CppFunction *ctor = find_method(elem->struct_id,
                    TU->structs[elem->struct_id].name, argt6, cargs_n);
                if (ctor && ctor->is_ctor) {
                    zero_fill(dest, cpp_type_size(elem), line);
                    (void)call_method_fn(ctor, dest, args + 1, cargs_n, line);
                } else if (cargs_n == 0) {
                    zero_fill(dest, cpp_type_size(elem), line);
                } else if (cargs_n == 1) {
                    CppValue av = lower_expr(args[1]);
                    if (av.lvalue || av.type.struct_id >= 0) {
                        uint16_t src = av.lvalue ? av.addr : av.wire;
                        node(OP_MEM_BLOCK, 0, 0, dest, src, (int32_t)cpp_type_size(elem));
                    } else {
                        store_at(dest, elem, 0,
                                   convert_wire(rvalue_of(av), &av.type, elem, line));
                    }
                } else {
                    cpp_die(line, "vector::emplace with multiple arguments requires a matching constructor");
                }
            } else if (cargs_n == 1) {
                CppValue av = lower_expr(args[1]);
                vec_store_elem(addr, elem, idx, &av, line);
            } else if (cargs_n == 0) {
                store_at(dest, elem, 0, convert_wire(const_int(0),
                    &(CppType){.base = TY_I64, .struct_id = -1}, elem, line));
            } else {
                cpp_die(line, "vector::emplace with multiple arguments is not supported yet");
            }
            vec_set_size(addr, need);
            return make_value(dest, *elem);
        }
        cpp_die(line, "vector member '%s' is not supported yet", mname);
    }
    return make_value(WIRE_NONE, cpp_type_scalar(TY_VOID));
}


/* ---- member pointers ---- */
static const char *vec_method_names[] = {
    "push_back", "emplace_back", "emplace", "size", "capacity", "empty",
    "max_size", "reserve", "resize", "clear", "shrink_to_fit", "data",
    "begin", "cbegin", "end", "cend", "rbegin", "rend", "front", "back",
    "at", "pop_back", "swap", "assign", "insert", "erase", NULL
};

static int vec_method_id(const char *name) {
    for (int i = 0; vec_method_names[i]; i++)
        if (!strcmp(vec_method_names[i], name)) return i;
    return -1;
}

static bool type_equal_for_vec(const CppType *a, const CppType *b) {
    if (a->base != b->base || a->ptr != b->ptr || a->ndims != b->ndims ||
        a->struct_id != b->struct_id || a->is_ref != b->is_ref)
        return false;
    for (int i = 0; i < a->ndims; i++)
        if (a->dims[i] != b->dims[i]) return false;
    return true;
}

static int find_vector_struct_by_elem(const CppType *elem) {
    for (int i = 0; i < TU->nstruct; i++)
        if (TU->structs[i].is_vector && type_equal_for_vec(&TU->structs[i].vec_elem, elem))
            return i;
    return -1;
}

static int find_struct_by_qname_local(const char *qname) {
    const char *qn = qname;
    if (qn[0] == ':' && qn[1] == ':') qn += 2;
    for (int i = 0; i < TU->nstruct; i++) {
        char full[512];
        cpp_ns_name(TU, TU->structs[i].ns_id, TU->structs[i].name, full, sizeof(full));
        if (!strcmp(full, qn)) return i;
    }
    return -1;
}

static CppType make_member_ptr_type(CppType base, int sid, int kind) {
    CppType t = base;
    t.member_class = sid;
    t.is_member_ptr = (uint8_t)kind;
    t.ptr = 0;
    t.ndims = 0;
    t.is_ref = 0;
    t.ref_kind = 0;
    return t;
}

static bool try_member_ptr_value(CppExpr *operand, int64_t *out_val, CppType *out_type) {
    if (!operand || operand->kind != CE_SCOPE_IDENT || !strstr(operand->name, "::"))
        return false;
    const char *full = operand->name;
    const char *qn = full;
    if (qn[0] == ':' && qn[1] == ':') qn += 2;
    const char *last = qn;
    for (const char *q = qn; *q; q++)
        if (q[0] == ':' && q[1] == ':') last = q + 2;
    if (last == qn) return false;
    char classpart[256];
    size_t clen = (size_t)(last - qn) - 2;
    if (clen >= sizeof(classpart)) clen = sizeof(classpart) - 1;
    memcpy(classpart, qn, clen);
    classpart[clen] = '\0';
    if (operand->extra == 1 &&
        (!strcmp(classpart, "vector") ||
         (strlen(classpart) > 8 && !strcmp(classpart + strlen(classpart) - 8, "::vector")))) {
        int vsid = find_vector_struct_by_elem(&operand->type);
        if (vsid < 0) return false;
        int mid = vec_method_id(last);
        if (mid >= 0) {
            *out_type = make_member_ptr_type(cpp_type_scalar(TY_VOID), vsid, 2);
            *out_val = -(int64_t)(mid + 1);
            return true;
        }
        int fowner = -1;
        uint32_t foff = 0;
        CppField *field = lookup_field(vsid, last, &fowner, &foff, 0);
        if (!field) return false;
        *out_type = make_member_ptr_type(field->type, vsid, 1);
        *out_val = (int64_t)foff + 1;
        return true;
    }
    int sid = find_struct_by_qname_local(classpart);
    if (sid < 0) return false;
    int mowner = -1;
    CppFunction *mfn = find_method_full(sid, last, NULL, -1, 0, &mowner);
    if (mfn && mfn->is_method) {
        *out_type = make_member_ptr_type(mfn->ret, sid, 2);
        *out_val = (int64_t)(mfn - TU->fns) + 1;
        return true;
    }
    int fowner = -1;
    uint32_t foff = 0;
    CppField *field = lookup_field(sid, last, &fowner, &foff, 0);
    if (!field) return false;
    *out_type = make_member_ptr_type(field->type, sid, 1);
    *out_val = (int64_t)foff + 1;
    return true;
}

static void mp_null_check(uint16_t val, int line) {
    uint32_t ok_label = cf_new_label(line);
    node(OP_BRNZ, 0, 0, val, WIRE_NONE, (int32_t)ok_label);
    emit_extern_call("abort", NULL, NULL, 0, line);
    node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, 0);
    emit_label(ok_label);
}


/* ---- builtin std::string ---- */
static bool type_is_string(const CppType *t) {
    return t->struct_id >= 0 && t->ptr == 0 && t->ndims == 0 &&
           TU->structs[t->struct_id].is_string;
}

static CppType str_elem_type(void) {
    return cpp_type_scalar(TY_I8);
}

static void str_append_cstr(uint16_t addr, uint16_t cstr, int line);
static void str_append_string(uint16_t addr, uint16_t src_addr, int line);
static void str_terminate(uint16_t addr);

/* ---- builtin std::stringstream / std::quoted ---- */
static bool type_is_stringstream(const CppType *t) {
    return t->struct_id >= 0 && t->ptr == 0 && t->ndims == 0 &&
           TU->structs[t->struct_id].is_stringstream;
}

static bool type_is_quoted(const CppType *t) {
    return t->struct_id >= 0 && t->ptr == 0 && t->ndims == 0 &&
           TU->structs[t->struct_id].is_quoted;
}

#define SS_POS_OFF 24
#define SS_WS " \t\n\v\f\r"

static uint16_t ss_load_pos(uint16_t ss) {
    CppType u = cpp_type_scalar(TY_U64);
    return load_at(add_off(ss, SS_POS_OFF), &u, 0);
}

static void ss_store_pos(uint16_t ss, uint16_t w) {
    CppType u = cpp_type_scalar(TY_U64);
    store_at(add_off(ss, SS_POS_OFF), &u, 0, w);
}

#define SS_STATE_OFF 32
static uint16_t ss_load_state(uint16_t ss) {
    CppType u = cpp_type_scalar(TY_U64);
    return load_at(add_off(ss, SS_STATE_OFF), &u, 0);
}
static void ss_store_state(uint16_t ss, uint16_t w) {
    CppType u = cpp_type_scalar(TY_U64);
    store_at(add_off(ss, SS_STATE_OFF), &u, 0, w);
}
#define SS_PUT_OFF 48
static uint16_t ss_load_putpos(uint16_t ss) {
    CppType u = cpp_type_scalar(TY_U64);
    return load_at(add_off(ss, SS_PUT_OFF), &u, 0);
}
static void ss_store_putpos(uint16_t ss, uint16_t w) {
    CppType u = cpp_type_scalar(TY_U64);
    store_at(add_off(ss, SS_PUT_OFF), &u, 0, w);
}
/* after an append-style insertion at the buffer end, move the inserted
 * segment to the put position (stringbuf put-pointer semantics) */
static void ss_put_finish(uint16_t ss, uint16_t put0, uint16_t size0, int line) {
    CppType chart = str_elem_type();
    CppType u64t = cpp_type_scalar(TY_U64);
    uint16_t newsize = vec_load_size(ss);
    uint16_t len = node(OP_SUB, FLAG_PURE, 0, newsize, size0, 0);
    uint32_t done = cf_new_label(line);
    uint16_t iszero = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, len, const_int(0), 0);
    node(OP_BRNZ, 0, 0, iszero, WIRE_NONE, (int32_t)done);
    uint16_t past_end = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT, put0, size0, 0);
    uint32_t resized = cf_new_label(line);
    node(OP_BRZ, 0, 0, past_end, WIRE_NONE, (int32_t)resized);
    vec_resize(ss, &chart, put0, NULL, line);
    emit_label(resized);
    {
        uint16_t data = ss_data(ss);
        uint16_t dst = node(OP_ADD, FLAG_PURE, 0, data, put0, 0);
        uint16_t srcp = node(OP_ADD, FLAG_PURE, 0, data, size0, 0);
        uint16_t aws[3] = {dst, srcp, len};
        CppType ats[3] = {cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_VOID), u64t};
        ats[0].ptr = 1;
        ats[1].ptr = 1;
        emit_extern_call("memmove", aws, ats, 3, line);
    }
    {
        uint16_t endpos = node(OP_ADD, FLAG_PURE, 0, put0, len, 0);
        uint16_t isbig = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT, endpos, size0, 0);
        uint16_t target = node3(OP_MUX, FLAG_PURE, 0, endpos, size0, isbig, 0);
        vec_set_size(ss, target);
        ss_store_putpos(ss, endpos);
    }
    str_terminate(ss);
    emit_label(done);
}

static void ss_set_state_bits(uint16_t ss, uint16_t bits) {
    uint16_t cur = ss_load_state(ss);
    ss_store_state(ss, node(OP_OR, FLAG_PURE, 0, cur, bits, 0));
}

static uint16_t ss_data(uint16_t ss) {
    CppType chart = str_elem_type();
    return vec_load_data(ss, &chart); /* buffer string at offset 0 */
}

static uint16_t ss_libc(const char *name, uint16_t *aws, CppType *ats, int n, int line) {
    return emit_extern_call(name, aws, ats, n, line);
}

/* advance pos past whitespace; returns wire for data+pos after skipping */
static uint16_t ss_skip_ws(uint16_t ss, int line) {
    CppType chart = str_elem_type();
    CppType cpt = chart;
    cpt.ptr = 1;
    uint16_t data = ss_data(ss);
    uint16_t p = node(OP_ADD, FLAG_PURE, 0, data, ss_load_pos(ss), 0);
    uint16_t aws[2] = {p, str_addr(SS_WS, sizeof(SS_WS) - 1)};
    CppType ats[2] = {cpt, cpt};
    uint16_t n = ss_libc("strspn", aws, ats, 2, line);
    uint16_t npos = node(OP_ADD, FLAG_PURE, 0, ss_load_pos(ss), n, 0);
    ss_store_pos(ss, npos);
    return node(OP_ADD, FLAG_PURE, 0, data, npos, 0);
}

static void ss_append_fmt(uint16_t ss, const char *fmt, uint16_t val,
                          CppType vt, int line) {
    uint32_t off = stack_alloc(64, 8);
    uint16_t buf = stack_addr(off);
    CppType ct = cpp_type_scalar(TY_I8);
    ct.ptr = 1;
    CppType it = cpp_type_scalar(TY_I32);
    uint16_t aws[4] = {buf, const_int(64), str_addr(fmt, strlen(fmt)), val};
    CppType ats[4] = {ct, it, ct, vt};
    ss_libc("snprintf", aws, ats, 4, line);
    str_append_cstr(ss, buf, line);
}

static void ss_push_byte(uint16_t ss, uint16_t byte_wire, int line);

/* Generic recursive field serialization for streamable structs
 * (random engines/distributions): scalars space-separated in field
 * order; containers length-prefixed. Round-trip self-consistent. */
static bool ss_is_seq_struct(const CppStruct *s) {
    return s->is_vector || s->is_list || s->is_set || s->is_map ||
           s->is_deque || s->is_forward_list;
}

static void ss_write_rec(uint16_t ss, uint16_t addr, const CppType *t,
                         int line, int depth) {
    if (depth > 12) return;
    CppType chart = str_elem_type();
    CppType u64t = cpp_type_scalar(TY_U64);
    CppType i64t = cpp_type_scalar(TY_I64);
    if (t->struct_id >= 0 && t->ptr == 0 && t->ndims == 0) {
        CppStruct *s = &TU->structs[t->struct_id];
        if (type_is_string(t)) {
            ss_append_fmt(ss, "%llu", vec_load_size(addr), u64t, line);
            ss_push_byte(ss, const_int(' '), line);
            str_append_string(ss, addr, line);
            ss_push_byte(ss, const_int(' '), line);
            return;
        }
        if (ss_is_seq_struct(s)) {
            CppType *elem = &s->vec_elem;
            uint16_t n = vec_load_size(addr);
            ss_append_fmt(ss, "%llu", n, u64t, line);
            ss_push_byte(ss, const_int(' '), line);
            uint32_t idxoff = stack_alloc(8, 8);
            store_at(stack_addr(idxoff), &u64t, 0, const_int(0));
            uint32_t loop_l = cf_new_label(line), done_l = cf_new_label(line);
            emit_label(loop_l);
            uint16_t iv = load_at(stack_addr(idxoff), &u64t, 0);
            uint16_t cnd = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, iv, n, 0);
            node(OP_BRZ, 0, 0, cnd, WIRE_NONE, (int32_t)done_l);
            ss_write_rec(ss, seq_elem_addr(addr, elem, iv), elem, line, depth + 1);
            store_at(stack_addr(idxoff), &u64t, 0,
                     node(OP_ADD, FLAG_PURE, 0, iv, const_int(1), 0));
            emit_jump(loop_l);
            emit_label(done_l);
            return;
        }
        for (int i = 0; i < s->nfields; i++) {
            CppField *f = &s->fields[i];
            if (!strcmp(f->name, "__vptr")) continue;
            ss_write_rec(ss, add_off(addr, (int32_t)f->offset), &f->type, line, depth + 1);
        }
        return;
    }
    if (t->ndims > 0 && t->struct_id < 0) {
        /* C array member (engine state): elementwise */
        CppType et = *t;
        et.ndims--;
        for (int di = 0; di < et.ndims; di++) et.dims[di] = t->dims[di + 1];
        if (et.ndims == 0) et.dims[0] = 0;
        int64_t total = 1;
        for (int di = 0; di < t->ndims; di++)
            total *= t->dims[di] > 0 ? t->dims[di] : 1;
        uint32_t esz = cpp_type_size(&et);
        {
            CppType u64t2 = cpp_type_scalar(TY_U64);
            uint32_t idxoff = stack_alloc(8, 8);
            store_at(stack_addr(idxoff), &u64t2, 0, const_int(0));
            uint32_t loop_l = cf_new_label(line), done_l = cf_new_label(line);
            emit_label(loop_l);
            uint16_t iv = load_at(stack_addr(idxoff), &u64t2, 0);
            uint16_t cnd = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, iv,
                                const_int(total), 0);
            node(OP_BRZ, 0, 0, cnd, WIRE_NONE, (int32_t)done_l);
            uint16_t eaddr = node(OP_ADD, FLAG_PURE, 0, addr,
                                  scale_index(iv, esz), 0);
            ss_write_rec(ss, eaddr, &et, line, depth + 1);
            store_at(stack_addr(idxoff), &u64t2, 0,
                     node(OP_ADD, FLAG_PURE, 0, iv, const_int(1), 0));
            emit_jump(loop_l);
            emit_label(done_l);
        }
        return;
    }
    if (t->ptr > 0) {
        CppType pt = cpp_type_scalar(TY_VOID);
        pt.ptr = 1;
        ss_append_fmt(ss, "%p", load_at(addr, &pt, 0), pt, line);
        ss_push_byte(ss, const_int(' '), line);
        return;
    }
    if (type_is_float(t)) {
        CppType f64t = cpp_type_scalar(TY_F64);
        uint16_t w = convert_wire(load_at(addr, t, 0), t, &f64t, line);
        ss_append_fmt(ss, "%.17g", w, f64t, line);
    } else if (type_is_unsigned(t) || t->base == TY_BOOL) {
        uint16_t w = convert_wire(load_at(addr, t, 0), t, &u64t, line);
        ss_append_fmt(ss, "%llu", w, u64t, line);
    } else {
        uint16_t w = convert_wire(load_at(addr, t, 0), t, &i64t, line);
        ss_append_fmt(ss, "%lld", w, i64t, line);
    }
    ss_push_byte(ss, const_int(' '), line);
    (void)chart;
}

static uint16_t ss_read_number_raw(uint16_t ss, int is_float, int is_unsigned, int line) {
    CppType chart = str_elem_type();
    CppType cpt = chart;
    cpt.ptr = 1;
    CppType ppt = cpp_type_scalar(TY_VOID);
    ppt.ptr = 2;
    uint16_t p = ss_skip_ws(ss, line);
    uint32_t eoff = stack_alloc(8, 8);
    uint16_t eaddr = stack_addr(eoff);
    uint16_t raw;
    if (is_float) {
        uint16_t aws[2] = {p, eaddr};
        CppType ats[2] = {cpt, ppt};
        raw = ss_libc("strtod", aws, ats, 2, line);
    } else {
        const char *fn = is_unsigned ? "strtoul" : "strtol";
        uint16_t aws[3] = {p, eaddr, const_int(10)};
        CppType ats[3] = {cpt, ppt, cpp_type_scalar(TY_I32)};
        raw = ss_libc(fn, aws, ats, 3, line);
    }
    uint16_t endp = load_at(eaddr, &cpt, 0);
    uint16_t npos = node(OP_SUB, FLAG_PURE, 0, endp, ss_data(ss), 0);
    ss_store_pos(ss, npos);
    return raw;
}

static void ss_read_rec(uint16_t ss, uint16_t addr, const CppType *t,
                        int line, int depth) {
    if (depth > 12) return;
    CppType chart = str_elem_type();
    CppType u64t = cpp_type_scalar(TY_U64);
    CppType i64t = cpp_type_scalar(TY_I64);
    if (t->struct_id >= 0 && t->ptr == 0 && t->ndims == 0) {
        CppStruct *s = &TU->structs[t->struct_id];
        if (type_is_string(t)) {
            uint16_t len = ss_read_number_raw(ss, 0, 1, line);
            uint16_t p = ss_load_pos(ss);
            /* serialized form stores the length then a space */
            uint16_t after = node(OP_ADD, FLAG_PURE, 0, ss_load_pos(ss), const_int(1), 0);
            ss_store_pos(ss, after);
            vec_resize(addr, &chart, len, NULL, line);
            uint16_t dst = vec_load_data(addr, &chart);
            uint16_t srcp = node(OP_ADD, FLAG_PURE, 0, ss_data(ss), after, 0);
            uint16_t maws[3] = {dst, srcp, len};
            CppType mats[3] = {chart.ptr ? chart : chart, chart, u64t};
            mats[0].ptr = 1;
            mats[1].ptr = 1;
            ss_libc("memcpy", maws, mats, 3, line);
            str_terminate(addr);
            ss_store_pos(ss, node(OP_ADD, FLAG_PURE, 0, after, len, 0));
            (void)p;
            return;
        }
        if (ss_is_seq_struct(s)) {
            CppType *elem = &s->vec_elem;
            uint16_t n = ss_read_number_raw(ss, 0, 1, line);
            vec_resize(addr, elem, n, NULL, line);
            uint32_t idxoff = stack_alloc(8, 8);
            store_at(stack_addr(idxoff), &u64t, 0, const_int(0));
            uint32_t loop_l = cf_new_label(line), done_l = cf_new_label(line);
            emit_label(loop_l);
            uint16_t iv = load_at(stack_addr(idxoff), &u64t, 0);
            uint16_t cnd = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, iv, n, 0);
            node(OP_BRZ, 0, 0, cnd, WIRE_NONE, (int32_t)done_l);
            ss_read_rec(ss, seq_elem_addr(addr, elem, iv), elem, line, depth + 1);
            store_at(stack_addr(idxoff), &u64t, 0,
                     node(OP_ADD, FLAG_PURE, 0, iv, const_int(1), 0));
            emit_jump(loop_l);
            emit_label(done_l);
            return;
        }
        for (int i = 0; i < s->nfields; i++) {
            CppField *f = &s->fields[i];
            if (!strcmp(f->name, "__vptr")) continue;
            ss_read_rec(ss, add_off(addr, (int32_t)f->offset), &f->type, line, depth + 1);
        }
        return;
    }
    if (t->ndims > 0 && t->struct_id < 0) {
        CppType et = *t;
        et.ndims--;
        for (int di = 0; di < et.ndims; di++) et.dims[di] = t->dims[di + 1];
        if (et.ndims == 0) et.dims[0] = 0;
        int64_t total = 1;
        for (int di = 0; di < t->ndims; di++)
            total *= t->dims[di] > 0 ? t->dims[di] : 1;
        uint32_t esz = cpp_type_size(&et);
        {
            CppType u64t2 = cpp_type_scalar(TY_U64);
            uint32_t idxoff = stack_alloc(8, 8);
            store_at(stack_addr(idxoff), &u64t2, 0, const_int(0));
            uint32_t loop_l = cf_new_label(line), done_l = cf_new_label(line);
            emit_label(loop_l);
            uint16_t iv = load_at(stack_addr(idxoff), &u64t2, 0);
            uint16_t cnd = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, iv,
                                const_int(total), 0);
            node(OP_BRZ, 0, 0, cnd, WIRE_NONE, (int32_t)done_l);
            uint16_t eaddr = node(OP_ADD, FLAG_PURE, 0, addr,
                                  scale_index(iv, esz), 0);
            ss_read_rec(ss, eaddr, &et, line, depth + 1);
            store_at(stack_addr(idxoff), &u64t2, 0,
                     node(OP_ADD, FLAG_PURE, 0, iv, const_int(1), 0));
            emit_jump(loop_l);
            emit_label(done_l);
        }
        return;
    }
    if (t->ptr > 0) {
        uint16_t raw = ss_read_number_raw(ss, 0, 1, line);
        CppType pt = cpp_type_scalar(TY_VOID);
        pt.ptr = 1;
        store_at(addr, &pt, 0, convert_wire(raw, &u64t, &pt, line));
        return;
    }
    if (type_is_float(t)) {
        CppType f64t = cpp_type_scalar(TY_F64);
        uint16_t raw = ss_read_number_raw(ss, 1, 0, line);
        store_at(addr, t, 0, convert_wire(raw, &f64t, t, line));
    } else if (t->base == TY_BOOL) {
        uint16_t raw = ss_read_number_raw(ss, 0, 0, line);
        uint16_t nz = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, raw, const_int(0), 0);
        store_at(addr, t, 0, convert_wire(nz, &i64t, t, line));
    } else if (type_is_unsigned(t)) {
        uint16_t raw = ss_read_number_raw(ss, 0, 1, line);
        store_at(addr, t, 0, convert_wire(raw, &u64t, t, line));
    } else {
        uint16_t raw = ss_read_number_raw(ss, 0, 0, line);
        store_at(addr, t, 0, convert_wire(raw, &i64t, t, line));
    }
}
static void ss_insert_append_impl(uint16_t ss, CppValue *v, int line) {
    CppType chart = str_elem_type();
    CppType i64t = cpp_type_scalar(TY_I64);
    CppType u64t = cpp_type_scalar(TY_U64);
    if (type_is_string(&v->type)) {
        str_append_string(ss, v->lvalue ? v->addr : v->wire, line);
    } else if ((v->type.ptr > 0 && v->type.base == TY_I8) ||
               (v->type.ndims > 0 && decay_type(&v->type).base == TY_I8)) {
        str_append_cstr(ss, rvalue_of(*v), line);
    } else if (v->type.base == TY_I8 && v->type.ptr == 0 && v->type.ndims == 0 &&
               v->type.struct_id < 0) {
        vec_push_back(ss, &chart, v, line);
    } else if (type_is_bitset(&v->type)) {
        int bsid = v->type.struct_id;
        int64_t nn = TU->structs[bsid].aux_n;
        uint16_t src = v->lvalue ? v->addr : v->wire;
        for (int64_t i = nn - 1; i >= 0; i--) {
            uint16_t word = bitset_word_load(src, (int)(i / 64));
            uint16_t bit = node(OP_AND, FLAG_PURE, 0,
                                node(OP_LSR, FLAG_PURE, 0, word, const_int((int64_t)(i % 64)), 0),
                                const_int(1), 0);
            uint16_t ch = node3(OP_MUX, FLAG_PURE, 0, const_int('1'), const_int('0'), bit, 0);
            ss_push_byte(ss, ch, line);
        }
    } else if (type_is_smart_ptr(&v->type)) {
        CppType pt = cpp_type_scalar(TY_VOID);
        pt.ptr = 1;
        uint16_t ssrc = v->lvalue ? v->addr : v->wire;
        ss_append_fmt(ss, "%p", load_at(ssrc, &pt, 0), pt, line);
    } else if (type_is_float(&v->type)) {
        CppType f64t = cpp_type_scalar(TY_F64);
        uint16_t w = convert_wire(rvalue_of(*v), &v->type, &f64t, line);
        ss_append_fmt(ss, "%g", w, f64t, line);
    } else if (v->type.ptr > 0) {
        CppType pt = cpp_type_scalar(TY_VOID);
        pt.ptr = 1;
        ss_append_fmt(ss, "%p", rvalue_of(*v), pt, line);
    } else if (v->type.base == TY_BOOL) {
        CppType it = cpp_type_scalar(TY_I32);
        uint16_t w = convert_wire(rvalue_of(*v), &v->type, &it, line);
        ss_append_fmt(ss, "%d", w, it, line);
    } else if (type_is_unsigned(&v->type)) {
        uint16_t w = convert_wire(rvalue_of(*v), &v->type, &u64t, line);
        ss_append_fmt(ss, "%llu", w, u64t, line);
    } else if (type_is_integral(&v->type)) {
        uint16_t w = convert_wire(rvalue_of(*v), &v->type, &i64t, line);
        ss_append_fmt(ss, "%lld", w, i64t, line);
    } else if (v->type.struct_id >= 0 && v->type.ptr == 0 && v->type.ndims == 0) {
        uint16_t ssrc = v->lvalue ? v->addr : v->wire;
        ss_write_rec(ss, ssrc, &v->type, line, 0);
    } else {
        cpp_die(line, "unsupported stringstream insertion type");
    }
}

static void ss_push_byte(uint16_t ss, uint16_t byte_wire, int line) {
    CppType chart = str_elem_type();
    CppValue cv = make_value(byte_wire, cpp_type_scalar(TY_I64));
    vec_push_back(ss, &chart, &cv, line);
}

/* quoted inserter: delim, escaped content, delim */
static void ss_insert_formatted(uint16_t ss, CppValue *v, int line) {
    uint16_t put0 = ss_load_putpos(ss);
    uint16_t size0 = vec_load_size(ss);
    ss_insert_append_impl(ss, v, line);
    ss_put_finish(ss, put0, size0, line);
}

static void ss_insert_quoted(uint16_t ss, uint16_t proxy, int line) {
    CppType i64t = cpp_type_scalar(TY_I64);
    CppType pt = cpp_type_scalar(TY_VOID);
    pt.ptr = 1;
    CppType chart = str_elem_type();
    CppType cpt = chart;
    cpt.ptr = 1;
    uint16_t target = load_at(proxy, &pt, 0);
    uint16_t delim = load_at(add_off(proxy, 8), &i64t, 0);
    uint16_t esc = load_at(add_off(proxy, 16), &i64t, 0);
    uint16_t kind = load_at(add_off(proxy, 24), &i64t, 0);
    ss_push_byte(ss, delim, line);
    uint16_t data, len;
    {
        uint16_t is0 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, kind, const_int(0), 0);
        uint32_t l0 = cf_new_label(line), l1 = cf_new_label(line);
        node(OP_BRNZ, 0, 0, is0, WIRE_NONE, (int32_t)l0);
        emit_jump(l1);
        emit_label(l0);
        data = vec_load_data(target, &chart);
        len = vec_load_size(target);
        emit_jump(l1);
        emit_label(l1);
        /* kind 1: data = *target (char*), len = strlen — handled by
         * muxing after the fact is complex; instead recompute below via
         * a second branchless select using OP_MUX on pointers/lengths */
        uint16_t aws[1] = {load_at(target, &cpt, 0)};
        CppType ats[1] = {cpt};
        uint16_t d1 = aws[0];
        uint16_t l1v = ss_libc("strlen", aws, ats, 1, line);
        uint16_t is1 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, kind, const_int(0), 0);
        data = node3(OP_MUX, FLAG_PURE, 0, d1, data, is1, 0);
        len = node3(OP_MUX, FLAG_PURE, 0, l1v, len, is1, 0);
        (void)l0;
    }
    uint32_t idxoff = stack_alloc(8, 8);
    uint16_t idxaddr = stack_addr(idxoff);
    store_at(idxaddr, &i64t, 0, const_int(0));
    uint32_t loop_lbl = cf_new_label(line), end_lbl = cf_new_label(line);
    emit_label(loop_lbl);
    uint16_t idx = load_at(idxaddr, &i64t, 0);
    uint16_t lt = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, idx, len, 0);
    node(OP_BRZ, 0, 0, lt, WIRE_NONE, (int32_t)end_lbl);
    uint16_t c = load_at(node(OP_ADD, FLAG_PURE, 0, data, idx, 0), &chart, 0);
    uint16_t c64 = convert_wire(c, &chart, &i64t, line);
    uint16_t eqd = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, c64, delim, 0);
    uint16_t eqe = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, c64, esc, 0);
    uint16_t either = node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, eqd, eqe, 0);
    uint32_t noesc = cf_new_label(line);
    node(OP_BRZ, 0, 0, either, WIRE_NONE, (int32_t)noesc);
    ss_push_byte(ss, esc, line);
    emit_label(noesc);
    ss_push_byte(ss, c64, line);
    store_at(idxaddr, &i64t, 0, node(OP_ADD, FLAG_PURE, 0, idx, const_int(1), 0));
    emit_jump(loop_lbl);
    emit_label(end_lbl);
    ss_push_byte(ss, delim, line);
}

/* quoted extractor: delim, escaped content, delim -> target */
static void ss_extract_quoted(uint16_t ss, uint16_t proxy, int line) {
    CppType i64t = cpp_type_scalar(TY_I64);
    CppType pt = cpp_type_scalar(TY_VOID);
    pt.ptr = 1;
    CppType chart = str_elem_type();
    CppType cpt = chart;
    cpt.ptr = 1;
    uint16_t target = load_at(proxy, &pt, 0);
    uint16_t delim = load_at(add_off(proxy, 8), &i64t, 0);
    uint16_t esc = load_at(add_off(proxy, 16), &i64t, 0);
    uint16_t kind = load_at(add_off(proxy, 24), &i64t, 0);
    uint32_t done0 = cf_new_label(line);
    {
        uint16_t sz0 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, vec_load_size(ss), const_int(0), 0);
        node(OP_BRNZ, 0, 0, sz0, WIRE_NONE, (int32_t)done0);
    }
    uint16_t data = ss_skip_ws(ss, line);
    uint16_t pos = ss_load_pos(ss);
    uint16_t c0 = convert_wire(load_at(node(OP_ADD, FLAG_PURE, 0, data, pos, 0),
                                       &chart, 0), &chart, &i64t, line);
    uint32_t done = cf_new_label(line);
    /* destination string: the target itself for kind 0; a temp for kind 1 */
    uint32_t toff = stack_alloc(24, 8);
    uint16_t tmpaddr = stack_addr(toff);
    uint16_t is1k = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, kind, const_int(0), 0);
    {
        uint32_t lend = cf_new_label(line);
        node(OP_BRZ, 0, 0, is1k, WIRE_NONE, (int32_t)lend); /* kind 0: use target */
        zero_fill(tmpaddr, 24, line);
        emit_label(lend);
    }
    uint16_t taddr = node3(OP_MUX, FLAG_PURE, 0, tmpaddr, target, is1k, 0);
    {
        /* no opening delimiter: libstdc++ falls back to a plain
         * whitespace-delimited token read */
        uint32_t quoted_lbl = cf_new_label(line);
        uint16_t bad = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, c0, delim, 0);
        node(OP_BRZ, 0, 0, bad, WIRE_NONE, (int32_t)quoted_lbl);
        uint16_t p = node(OP_ADD, FLAG_PURE, 0, data, pos, 0);
        uint16_t aws[2] = {p, str_addr(SS_WS, sizeof(SS_WS) - 1)};
        uint16_t len = ss_libc("strcspn", aws, (CppType[]){cpt, cpt}, 2, line);
        vec_resize(taddr, &chart, len, NULL, line);
        uint16_t dst = vec_load_data(taddr, &chart);
        uint16_t maws[3] = {dst, p, len};
        CppType mats[3] = {cpt, cpt, cpp_type_scalar(TY_U64)};
        ss_libc("memcpy", maws, mats, 3, line);
        str_terminate(taddr);
        ss_store_pos(ss, node(OP_ADD, FLAG_PURE, 0, pos, len, 0));
        emit_jump(done);
        emit_label(quoted_lbl);
    }
    pos = node(OP_ADD, FLAG_PURE, 0, pos, const_int(1), 0);
    ss_store_pos(ss, pos);
    vec_set_size(taddr, const_int(0));
    uint32_t loop_lbl = cf_new_label(line), end_lbl = cf_new_label(line);
    uint32_t finish_lbl = cf_new_label(line);
    emit_label(loop_lbl);
    pos = ss_load_pos(ss);
    {
        /* EOF: pos at/past buffer size ends extraction (no closing delim) */
        uint16_t sz = vec_load_size(ss);
        uint16_t eof = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HS, pos, sz, 0);
        node(OP_BRNZ, 0, 0, eof, WIRE_NONE, (int32_t)finish_lbl);
    }
    data = ss_data(ss);
    uint16_t c = convert_wire(load_at(node(OP_ADD, FLAG_PURE, 0, data, pos, 0),
                                      &chart, 0), &chart, &i64t, line);
    uint16_t isdelim = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, c, delim, 0);
    node(OP_BRNZ, 0, 0, isdelim, WIRE_NONE, (int32_t)end_lbl);
    uint16_t isesc = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, c, esc, 0);
    uint32_t noskip = cf_new_label(line);
    node(OP_BRZ, 0, 0, isesc, WIRE_NONE, (int32_t)noskip);
    pos = node(OP_ADD, FLAG_PURE, 0, pos, const_int(1), 0);
    ss_store_pos(ss, pos);
    data = ss_data(ss);
    {
        uint16_t c2 = convert_wire(load_at(node(OP_ADD, FLAG_PURE, 0, data, pos, 0),
                                           &chart, 0), &chart, &i64t, line);
        emit_label(noskip);
        /* on the non-escape path c2's node never executes: select */
        c = node3(OP_MUX, FLAG_PURE, 0, c2, c, isesc, 0);
    }
    {
        CppValue cv = make_value(c, i64t);
        vec_push_back(taddr, &chart, &cv, line);
    }
    pos = node(OP_ADD, FLAG_PURE, 0, ss_load_pos(ss), const_int(1), 0);
    ss_store_pos(ss, pos);
    emit_jump(loop_lbl);
    emit_label(end_lbl);
    pos = node(OP_ADD, FLAG_PURE, 0, ss_load_pos(ss), const_int(1), 0);
    ss_store_pos(ss, pos);
    emit_label(finish_lbl);
    str_terminate(taddr);
    emit_label(done);
    {
        /* kind 1: *target = strdup(temp) */
        uint16_t is1 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, kind, const_int(0), 0);
        uint32_t lok = cf_new_label(line);
        node(OP_BRZ, 0, 0, is1, WIRE_NONE, (int32_t)lok);
        uint16_t aws2[1] = {vec_load_data(taddr, &chart)};
        CppType ats2[1] = {cpt};
        uint16_t dup = ss_libc("strdup", aws2, ats2, 1, line);
        store_at(target, &cpt, 0, dup);
        emit_label(lok);
    }
    emit_label(done0);
    (void)toff;
}

static void ss_extract_value(uint16_t ss, CppValue *lv, int line) {
    /* empty stream: extraction fails, target untouched */
    uint32_t lend = cf_new_label(line);
    {
        uint16_t is0 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, vec_load_size(ss), const_int(0), 0);
        node(OP_BRNZ, 0, 0, is0, WIRE_NONE, (int32_t)lend);
    }
    CppType chart = str_elem_type();
    CppType cpt = chart;
    cpt.ptr = 1;
    CppType i64t = cpp_type_scalar(TY_I64);
    if (type_is_string(&lv->type)) {
        uint16_t p = ss_skip_ws(ss, line);
        uint16_t aws[2] = {p, str_addr(SS_WS, sizeof(SS_WS) - 1)};
        uint16_t len = ss_libc("strcspn", aws, (CppType[]){cpt, cpt}, 2, line);
        vec_resize(lv->addr, &chart, len, NULL, line);
        uint16_t dst = vec_load_data(lv->addr, &chart);
        uint16_t maws[3] = {dst, p, len};
        CppType mats[3] = {cpt, cpt, cpp_type_scalar(TY_U64)};
        ss_libc("memcpy", maws, mats, 3, line);
        str_terminate(lv->addr);
        uint16_t npos = node(OP_ADD, FLAG_PURE, 0, ss_load_pos(ss), len, 0);
        ss_store_pos(ss, npos);
        return;
    }
    if (lv->type.base == TY_I8 && lv->type.ptr == 0 && lv->type.ndims == 0 &&
        lv->type.struct_id < 0) {
        uint16_t p = ss_skip_ws(ss, line);
        uint16_t c = load_at(p, &chart, 0);
        store_at(lv->addr, &lv->type, 0, convert_wire(c, &chart, &lv->type, line));
        ss_store_pos(ss, node(OP_ADD, FLAG_PURE, 0, ss_load_pos(ss), const_int(1), 0));
        return;
    }
    if (type_is_bitset(&lv->type)) {
        int bsid = lv->type.struct_id;
        int64_t nn = TU->structs[bsid].aux_n;
        uint16_t p = ss_skip_ws(ss, line);
        uint16_t total = vec_load_size(ss);
        uint16_t startpos = ss_load_pos(ss);
        for (int w = 0; w < bitset_words(bsid); w++)
            bitset_word_store(lv->addr, w, const_int(0));
        uint32_t cnt_off = stack_alloc(8, 8);
        store_at(stack_addr(cnt_off), &i64t, 0, const_int(0));
        uint32_t done_lbl = cf_new_label(line);
        uint32_t bad_lbl = cf_new_label(line);
        for (int64_t i = 0; i < nn; i++) {
            uint16_t at = node(OP_ADD, FLAG_PURE, 0, p, const_int(i), 0);
            uint16_t inb = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO,
                                node(OP_ADD, FLAG_PURE, 0, startpos, const_int(i), 0), total, 0);
            node(OP_BRZ, 0, 0, inb, WIRE_NONE, (int32_t)bad_lbl);
            uint16_t cw = load_at(at, &chart, 0);
            uint16_t is0 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, cw, const_int('0'), 0);
            uint16_t is1 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, cw, const_int('1'), 0);
            uint16_t okc = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                                node(OP_OR, FLAG_PURE, 0, is0, is1, 0), const_int(0), 0);
            node(OP_BRZ, 0, 0, okc, WIRE_NONE, (int32_t)bad_lbl);
            int64_t bitpos = nn - 1 - i;
            uint16_t word = bitset_word_load(lv->addr, (int)(bitpos / 64));
            uint16_t nword = node(OP_OR, FLAG_PURE, 0, word,
                                  node(OP_SHL, FLAG_PURE, 0, is1, const_int((int64_t)(bitpos % 64)), 0), 0);
            bitset_word_store(lv->addr, (int)(bitpos / 64), nword);
            uint16_t cur = load_at(stack_addr(cnt_off), &i64t, 0);
            store_at(stack_addr(cnt_off), &i64t, 0, node(OP_ADD, FLAG_PURE, 0, cur, const_int(1), 0));
        }
        emit_jump(done_lbl);
        emit_label(bad_lbl);
        ss_set_state_bits(ss, const_int(4));
        emit_label(done_lbl);
        {
            uint16_t consumed = load_at(stack_addr(cnt_off), &i64t, 0);
            ss_store_pos(ss, node(OP_ADD, FLAG_PURE, 0, startpos, consumed, 0));
        }
        return;
    }
    if (type_is_float(&lv->type) || type_is_integral(&lv->type)) {
        uint16_t p = ss_skip_ws(ss, line);
        uint32_t eoff = stack_alloc(8, 8);
        uint16_t eaddr = stack_addr(eoff);
        CppType ppt = cpp_type_scalar(TY_VOID);
        ppt.ptr = 2;
        uint16_t aws[3] = {p, eaddr, const_int(10)};
        CppType its[3] = {cpt, ppt, cpp_type_scalar(TY_I32)};
        uint16_t raw;
        if (type_is_float(&lv->type)) {
            CppType f64t = cpp_type_scalar(TY_F64);
            uint16_t aws2[2] = {p, eaddr};
            CppType ats2[2] = {cpt, ppt};
            raw = ss_libc("strtod", aws2, ats2, 2, line);
            store_at(lv->addr, &lv->type, 0,
                     convert_wire(raw, &f64t, &lv->type, line));
        } else {
            const char *fn = type_is_unsigned(&lv->type) ? "strtoul" : "strtol";
            CppType rt = type_is_unsigned(&lv->type) ? cpp_type_scalar(TY_U64) : i64t;
            raw = ss_libc(fn, aws, its, 3, line);
            if (lv->type.base == TY_BOOL) {
                uint16_t nz = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, raw, const_int(0), 0);
                store_at(lv->addr, &lv->type, 0,
                         convert_wire(nz, &i64t, &lv->type, line));
            } else {
                store_at(lv->addr, &lv->type, 0,
                         convert_wire(raw, &rt, &lv->type, line));
            }
            (void)raw;
        }
        uint16_t endp = load_at(eaddr, &cpt, 0);
        uint16_t npos = node(OP_SUB, FLAG_PURE, 0, endp, ss_data(ss), 0);
        ss_store_pos(ss, npos);
        return;
    }
    if (lv->type.struct_id >= 0 && lv->type.ptr == 0 && lv->type.ndims == 0) {
        ss_read_rec(ss, lv->addr, &lv->type, line, 0);
        return;
    }
    emit_label(lend);
    cpp_die(line, "unsupported stringstream extraction target");
}

static void str_terminate(uint16_t addr) {
    CppType chart = str_elem_type();
    uint16_t data = vec_load_data(addr, &chart);
    uint32_t done = cf_new_label(0);
    uint16_t isnull = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, data, const_int(0), 0);
    node(OP_BRNZ, 0, 0, isnull, WIRE_NONE, (int32_t)done);
    uint16_t at = node(OP_ADD, FLAG_PURE, 0, data, vec_load_size(addr), 0);
    store_at(at, &chart, 0, const_int(0));
    emit_label(done);
}

static void str_assign_cstr(uint16_t addr, uint16_t cstr, int line) {
    CppType chart = str_elem_type();
    CppType cpt = chart;
    cpt.ptr = 1;
    uint16_t aws[1] = {cstr};
    CppType ats[1] = {cpt};
    uint16_t len = emit_extern_call("strlen", aws, ats, 1, line);
    uint16_t need = node(OP_ADD, FLAG_PURE, 0, len, const_int(1), 0);
    vec_reserve(addr, &chart, need, line);
    uint16_t data = vec_load_data(addr, &chart);
    uint16_t maws[3] = {data, cstr, len};
    CppType mats[3] = {cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_U64)};
    mats[0].ptr = 1;
    mats[1].ptr = 1;
    emit_extern_call("memcpy", maws, mats, 3, line);
    vec_set_size(addr, len);
    str_terminate(addr);
}

static void str_append_cstr(uint16_t addr, uint16_t cstr, int line) {
    CppType chart = str_elem_type();
    CppType cpt = chart;
    cpt.ptr = 1;
    uint16_t aws[1] = {cstr};
    CppType ats[1] = {cpt};
    uint16_t len = emit_extern_call("strlen", aws, ats, 1, line);
    uint16_t sz = vec_load_size(addr);
    uint16_t need = node(OP_ADD, FLAG_PURE, 0, node(OP_ADD, FLAG_PURE, 0, sz, len, 0),
                         const_int(1), 0);
    vec_reserve(addr, &chart, need, line);
    uint16_t dst = node(OP_ADD, FLAG_PURE, 0, vec_load_data(addr, &chart), sz, 0);
    uint16_t maws[3] = {dst, cstr, len};
    CppType mats[3] = {cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_U64)};
    mats[0].ptr = 1;
    mats[1].ptr = 1;
    emit_extern_call("memcpy", maws, mats, 3, line);
    uint16_t nsz = node(OP_ADD, FLAG_PURE, 0, sz, len, 0);
    vec_set_size(addr, nsz);
    str_terminate(addr);
}

static void str_append_string(uint16_t addr, uint16_t src_addr, int line) {
    CppType chart = str_elem_type();
    uint16_t slen = vec_load_size(src_addr);
    uint16_t sz = vec_load_size(addr);
    uint16_t need = node(OP_ADD, FLAG_PURE, 0, node(OP_ADD, FLAG_PURE, 0, sz, slen, 0),
                         const_int(1), 0);
    vec_reserve(addr, &chart, need, line);
    uint16_t src_data = vec_load_data(src_addr, &chart);
    uint16_t dst = node(OP_ADD, FLAG_PURE, 0, vec_load_data(addr, &chart), sz, 0);
    uint16_t maws[3] = {dst, src_data, slen};
    CppType mats[3] = {cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_U64)};
    mats[0].ptr = 1;
    mats[1].ptr = 1;
    emit_extern_call("memcpy", maws, mats, 3, line);
    uint16_t nsz = node(OP_ADD, FLAG_PURE, 0, sz, slen, 0);
    vec_set_size(addr, nsz);
    str_terminate(addr);
}

/* string data pointer, "" instead of NULL for empty strings (libstdc++
 * guarantees c_str() is never null; strcmp/printf would crash on NULL) */
static uint16_t str_data_nonnull(uint16_t addr) {
    CppType chart = str_elem_type();
    uint16_t d = vec_load_data(addr, &chart);
    uint16_t isnull = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, d, const_int(0), 0);
    return node3(OP_MUX, FLAG_PURE, 0, str_addr("", 1), d, isnull, 0);
}

static uint16_t str_ptr_of(CppValue v) {
    uint16_t addr = v.lvalue ? v.addr : v.wire;
    if (v.type.ndims > 0) return addr;
    if (v.type.ptr > 0) return v.wire;
    return str_data_nonnull(addr);
}

static CppValue lower_string_method_call(int sid, uint16_t addr, const char *mname,
                                         CppExpr **args, int nargs, int line) {
    CppType chart = str_elem_type();
    CppType u64t = cpp_type_scalar(TY_U64);
    CppType cpt = chart;
    cpt.ptr = 1;
    if (!strcmp(mname, "size") && nargs == 0)
        return make_value(vec_load_size(addr), u64t);
    if (!strcmp(mname, "length") && nargs == 0)
        return make_value(vec_load_size(addr), u64t);
    if (!strcmp(mname, "capacity") && nargs == 0)
        return make_value(vec_load_cap(addr), u64t);
    if (!strcmp(mname, "empty") && nargs == 0) {
        uint16_t eq = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, vec_load_size(addr),
                           const_int(0), 0);
        return make_value(eq, cpp_type_scalar(TY_BOOL));
    }
    if (!strcmp(mname, "data") && nargs == 0)
        return make_value(str_data_nonnull(addr), cpt);
    if (!strcmp(mname, "c_str") && nargs == 0)
        return make_value(str_data_nonnull(addr), cpt);
    if (!strcmp(mname, "at") && nargs == 1) {
        CppValue v = lower_expr(args[0]);
        uint16_t iw = convert_wire(rvalue_of(v), &v.type, &u64t, line);
        vec_check_index(addr, iw, line);
        return make_lvalue(vec_elem_addr_at(addr, &chart, iw), chart);
    }
    if (!strcmp(mname, "front") && nargs == 0)
        return make_lvalue(vec_load_data(addr, &chart), chart);
    if (!strcmp(mname, "back") && nargs == 0) {
        uint16_t idx = node(OP_SUB, FLAG_PURE, 0, vec_load_size(addr), const_int(1), 0);
        return make_lvalue(vec_elem_addr_at(addr, &chart, idx), chart);
    }
    if (!strcmp(mname, "push_back") && nargs == 1) {
        CppValue v = lower_expr(args[0]);
        vec_push_back(addr, &chart, &v, line);
        return make_value(const_int(0), cpp_type_scalar(TY_VOID));
    }
    if (!strcmp(mname, "pop_back") && nargs == 0) {
        uint16_t sz = node(OP_SUB, FLAG_PURE, 0, vec_load_size(addr), const_int(1), 0);
        vec_set_size(addr, sz);
        return make_value(const_int(0), cpp_type_scalar(TY_VOID));
    }
    if (!strcmp(mname, "clear") && nargs == 0) {
        vec_set_size(addr, const_int(0));
        return make_value(const_int(0), cpp_type_scalar(TY_VOID));
    }
    if (!strcmp(mname, "reserve") && nargs == 1) {
        CppValue v = lower_expr(args[0]);
        vec_reserve(addr, &chart, convert_wire(rvalue_of(v), &v.type, &u64t, line), line);
        return make_value(const_int(0), cpp_type_scalar(TY_VOID));
    }
    if (!strcmp(mname, "resize") && (nargs == 1 || nargs == 2)) {
        CppValue nv = lower_expr(args[0]);
        uint16_t nw = convert_wire(rvalue_of(nv), &nv.type, &u64t, line);
        CppValue *vp = NULL;
        CppValue vv;
        if (nargs == 2) {
            vv = lower_expr(args[1]);
            vp = &vv;
        }
        vec_resize(addr, &chart, nw, vp, line);
        return make_value(const_int(0), cpp_type_scalar(TY_VOID));
    }
    if (!strcmp(mname, "append") && nargs >= 1) {
        int saved_noemit = noemit;
        noemit++;
        CppValue probe = lower_expr(args[0]);
        noemit = saved_noemit;
        if (type_is_string(&probe.type)) {
            CppValue sv = lower_expr(args[0]);
            uint16_t saddr = sv.lvalue ? sv.addr : sv.wire;
            if (nargs >= 2) {
                /* append(str, pos) or append(str, pos, count) */
                CppValue pv = lower_expr(args[1]);
                uint16_t pos = convert_wire(rvalue_of(pv), &pv.type, &u64t, line);
                uint16_t slen = vec_load_size(saddr);
                uint16_t avail = node(OP_SUB, FLAG_PURE, 0, slen, pos, 0);
                uint16_t cnt = avail;
                if (nargs >= 3) {
                    CppValue cv = lower_expr(args[2]);
                    cnt = convert_wire(rvalue_of(cv), &cv.type, &u64t, line);
                }
                uint16_t lt = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, cnt, avail, 0);
                uint16_t use = node3(OP_MUX, FLAG_PURE, 0, cnt, avail, lt, 0);
                uint16_t sz = vec_load_size(addr);
                uint16_t need = node(OP_ADD, FLAG_PURE, 0,
                                     node(OP_ADD, FLAG_PURE, 0, sz, use, 0), const_int(1), 0);
                vec_reserve(addr, &chart, need, line);
                uint16_t srcp = node(OP_ADD, FLAG_PURE, 0, vec_load_data(saddr, &chart),
                                     scale_index(pos, 1), 0);
                uint16_t dst = node(OP_ADD, FLAG_PURE, 0, vec_load_data(addr, &chart), sz, 0);
                uint16_t maws[3] = {dst, srcp, use};
                CppType mats[3] = {cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_VOID), u64t};
                mats[0].ptr = 1;
                mats[1].ptr = 1;
                emit_extern_call("memcpy", maws, mats, 3, line);
                vec_set_size(addr, node(OP_ADD, FLAG_PURE, 0, sz, use, 0));
            } else {
                str_append_string(addr, saddr, line);
            }
        } else if (probe.type.ptr > 0 && probe.type.base == TY_I8) {
            CppValue pv = lower_expr(args[0]);
            str_append_cstr(addr, rvalue_of(pv), line);
        } else if (probe.type.ptr == 0 && probe.type.base == TY_I8) {
            CppValue pv = lower_expr(args[0]);
            vec_push_back(addr, &chart, &pv, line);
        } else {
            cpp_die(line, "string::append with this argument type is not supported yet");
        }
        {
            CppType st = cpp_type_scalar(TY_VOID);
            st.struct_id = sid;
            return make_lvalue(addr, st);
        }
    }
    if (!strcmp(mname, "assign") && nargs >= 1) {
        int saved_noemit = noemit;
        noemit++;
        CppValue probe = lower_expr(args[0]);
        noemit = saved_noemit;
        if (type_is_string(&probe.type)) {
            CppValue sv = lower_expr(args[0]);
            uint16_t saddr = sv.lvalue ? sv.addr : sv.wire;
            if (nargs >= 2) {
                vec_set_size(addr, const_int(0));
                /* append(str, pos[, count]) via a temp copy of the head */
                CppValue pv = lower_expr(args[1]);
                uint16_t pos = convert_wire(rvalue_of(pv), &pv.type, &u64t, line);
                uint16_t slen = vec_load_size(saddr);
                uint16_t avail = node(OP_SUB, FLAG_PURE, 0, slen, pos, 0);
                uint16_t cnt = avail;
                if (nargs >= 3) {
                    CppValue cv = lower_expr(args[2]);
                    cnt = convert_wire(rvalue_of(cv), &cv.type, &u64t, line);
                }
                uint16_t lt = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, cnt, avail, 0);
                uint16_t use = node3(OP_MUX, FLAG_PURE, 0, cnt, avail, lt, 0);
                vec_reserve(addr, &chart, node(OP_ADD, FLAG_PURE, 0, use, const_int(1), 0), line);
                uint16_t srcp = node(OP_ADD, FLAG_PURE, 0, vec_load_data(saddr, &chart), pos, 0);
                uint16_t maws[3] = {vec_load_data(addr, &chart), srcp, use};
                CppType mats[3] = {cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_VOID), u64t};
                mats[0].ptr = 1;
                mats[1].ptr = 1;
                emit_extern_call("memcpy", maws, mats, 3, line);
                vec_set_size(addr, use);
                str_terminate(addr);
            } else {
                vec_copy_assign(addr, saddr, &chart, line);
            }
        } else if (probe.type.ptr > 0 && probe.type.base == TY_I8) {
            CppValue pv = lower_expr(args[0]);
            str_assign_cstr(addr, rvalue_of(pv), line);
        } else if (nargs == 2) {
            CppValue nv = lower_expr(args[0]);
            CppValue vv = lower_expr(args[1]);
            vec_resize(addr, &chart, convert_wire(rvalue_of(nv), &nv.type, &u64t, line),
                       &vv, line);
        } else {
            cpp_die(line, "string::assign with this argument type is not supported yet");
        }
        {
            CppType st = cpp_type_scalar(TY_VOID);
            st.struct_id = sid;
            return make_lvalue(addr, st);
        }
    }
    if (!strcmp(mname, "compare") && nargs >= 3) {
        /* compare(pos1, count1, str[, pos2[, count2]]) / (pos1, count1, cstr[, count2]) */
        CppValue pv1 = lower_expr(args[0]);
        CppValue cv1 = lower_expr(args[1]);
        uint16_t pos1 = convert_wire(rvalue_of(pv1), &pv1.type, &u64t, line);
        uint16_t cnt1w = convert_wire(rvalue_of(cv1), &cv1.type, &u64t, line);
        uint16_t sz1 = vec_load_size(addr);
        uint16_t avail1 = node(OP_SUB, FLAG_PURE, 0, sz1, pos1, 0);
        uint16_t lt1 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, cnt1w, avail1, 0);
        uint16_t use1 = node3(OP_MUX, FLAG_PURE, 0, cnt1w, avail1, lt1, 0);
        uint16_t lptr = node(OP_ADD, FLAG_PURE, 0, vec_load_data(addr, &chart), pos1, 0);
        int saved_noemit5 = noemit;
        noemit++;
        CppValue probe2 = lower_expr(args[2]);
        noemit = saved_noemit5;
        uint16_t rptr, use2;
        if (type_is_string(&probe2.type)) {
            CppValue sv = lower_expr(args[2]);
            uint16_t saddr = sv.lvalue ? sv.addr : sv.wire;
            uint16_t pos2 = const_int(0);
            uint16_t cnt2w = WIRE_NONE;
            if (nargs >= 4) {
                CppValue pv2 = lower_expr(args[3]);
                pos2 = convert_wire(rvalue_of(pv2), &pv2.type, &u64t, line);
            }
            if (nargs >= 5) {
                CppValue cv2 = lower_expr(args[4]);
                cnt2w = convert_wire(rvalue_of(cv2), &cv2.type, &u64t, line);
            }
            uint16_t sz2 = vec_load_size(saddr);
            uint16_t avail2 = node(OP_SUB, FLAG_PURE, 0, sz2, pos2, 0);
            uint16_t want2 = cnt2w != WIRE_NONE ? cnt2w : avail2;
            uint16_t lt2 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, want2, avail2, 0);
            use2 = node3(OP_MUX, FLAG_PURE, 0, want2, avail2, lt2, 0);
            rptr = node(OP_ADD, FLAG_PURE, 0, vec_load_data(saddr, &chart), pos2, 0);
        } else {
            CppValue sv = lower_expr(args[2]);
            rptr = rvalue_of(sv);
            if (nargs >= 4) {
                CppValue cv2 = lower_expr(args[3]);
                use2 = convert_wire(rvalue_of(cv2), &cv2.type, &u64t, line);
            } else {
                CppType ats1[1] = {cpt};
                uint16_t aw1[1] = {rptr};
                use2 = emit_extern_call("strlen", aw1, ats1, 1, line);
            }
        }
        uint16_t lt3 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, use1, use2, 0);
        uint16_t ncmp = node3(OP_MUX, FLAG_PURE, 0, use1, use2, lt3, 0);
        uint16_t aws[3] = {lptr, rptr, ncmp};
        CppType ats[3] = {cpt, cpt, u64t};
        uint16_t r = emit_extern_call("strncmp", aws, ats, 3, line);
        uint16_t isne = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, r, const_int(0), 0);
        uint16_t diff = node(OP_SUB, FLAG_PURE, 0, use1, use2, 0);
        CppType i32t = cpp_type_scalar(TY_I32);
        uint16_t outv = node3(OP_MUX, FLAG_PURE, 0, r, diff, isne, 0);
        return make_value(convert_wire(outv, &u64t, &i32t, line), i32t);
    }
    if ((!strcmp(mname, "insert") && nargs >= 2) ||
        (!strcmp(mname, "replace") && nargs >= 3)) {
        bool is_insert = !strcmp(mname, "insert");
        CppValue pv1 = lower_expr(args[0]);
        uint16_t pos = convert_wire(rvalue_of(pv1), &pv1.type, &u64t, line);
        uint16_t del = const_int(0);
        int src_arg = is_insert ? 1 : 2;
        if (!is_insert) {
            CppValue cv1 = lower_expr(args[1]);
            uint16_t cntw = convert_wire(rvalue_of(cv1), &cv1.type, &u64t, line);
            uint16_t avail = node(OP_SUB, FLAG_PURE, 0, vec_load_size(addr), pos, 0);
            uint16_t lt4 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, cntw, avail, 0);
            del = node3(OP_MUX, FLAG_PURE, 0, cntw, avail, lt4, 0);
        }
        if (src_arg >= nargs) cpp_die(line, "string insert/replace: missing source argument");
        /* resolve the inserted sequence: ptr+len, or fill char */
        uint16_t ins_ptr = WIRE_NONE, ins_len = const_int(0), ins_ch = WIRE_NONE, ins_chcnt = const_int(0);
        bool fill_form = false;
        bool src_is_obj = false; /* ins_ptr holds a string object address */
        {
            int saved_noemit6 = noemit;
            noemit++;
            CppValue probe3 = lower_expr(args[src_arg]);
            noemit = saved_noemit6;
            if (type_is_string(&probe3.type)) {
                CppValue sv = lower_expr(args[src_arg]);
                uint16_t saddr = sv.lvalue ? sv.addr : sv.wire;
                /* note: for self-insert the data pointer is reloaded
                 * after reserve below via saddr (object address) */
                uint16_t pos2 = const_int(0);
                uint16_t cnt2w = WIRE_NONE;
                int extra = nargs - src_arg - 1;
                if (extra >= 1) {
                    CppValue pv2 = lower_expr(args[src_arg + 1]);
                    pos2 = convert_wire(rvalue_of(pv2), &pv2.type, &u64t, line);
                }
                if (extra >= 2) {
                    CppValue cv2 = lower_expr(args[src_arg + 2]);
                    cnt2w = convert_wire(rvalue_of(cv2), &cv2.type, &u64t, line);
                }
                uint16_t sz2 = vec_load_size(saddr);
                uint16_t avail2 = node(OP_SUB, FLAG_PURE, 0, sz2, pos2, 0);
                uint16_t want2 = cnt2w != WIRE_NONE ? cnt2w : avail2;
                uint16_t lt5 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, want2, avail2, 0);
                ins_len = node3(OP_MUX, FLAG_PURE, 0, want2, avail2, lt5, 0);
                ins_ptr = saddr;
                ins_ch = pos2; /* carries pos2; resolved after reserve */
                src_is_obj = true;
            } else if (probe3.type.ptr > 0 && probe3.type.base == TY_I8) {
                CppValue sv = lower_expr(args[src_arg]);
                ins_ptr = rvalue_of(sv);
                ins_ch = const_int(0);
                if (nargs > src_arg + 1) {
                    CppValue cv2 = lower_expr(args[src_arg + 1]);
                    ins_len = convert_wire(rvalue_of(cv2), &cv2.type, &u64t, line);
                } else {
                    CppType ats1[1] = {cpt};
                    uint16_t aw1[1] = {ins_ptr};
                    ins_len = emit_extern_call("strlen", aw1, ats1, 1, line);
                }
            } else if (!is_insert && nargs >= src_arg + 2 &&
                       probe3.type.ptr == 0 && probe3.type.base != TY_VOID) {
                /* replace(pos, count, count2, ch): char fill */
                CppValue nv2 = lower_expr(args[src_arg]);
                ins_chcnt = convert_wire(rvalue_of(nv2), &nv2.type, &u64t, line);
                CppValue chv = lower_expr(args[src_arg + 1]);
                ins_ch = rvalue_of(chv);
                ins_len = ins_chcnt;
                fill_form = true;
            } else if (is_insert && nargs == 3 && probe3.type.base == TY_I8 && probe3.type.ptr == 0) {
                /* insert(pos, count, ch) */
                CppValue nv2 = lower_expr(args[src_arg]);
                ins_chcnt = convert_wire(rvalue_of(nv2), &nv2.type, &u64t, line);
                CppValue chv = lower_expr(args[src_arg + 1]);
                ins_ch = rvalue_of(chv);
                ins_len = ins_chcnt;
                fill_form = true;
            } else {
                cpp_die(line, "string insert/replace with this argument type is not supported yet");
            }
        }
        uint16_t oldsz = vec_load_size(addr);
        uint16_t newsz = node(OP_ADD, FLAG_PURE, 0,
                              node(OP_SUB, FLAG_PURE, 0, oldsz, del, 0), ins_len, 0);
        vec_reserve(addr, &chart, node(OP_ADD, FLAG_PURE, 0, newsz, const_int(1), 0), line);
        uint16_t data = vec_load_data(addr, &chart);
        uint16_t tail_src = node(OP_ADD, FLAG_PURE, 0, data,
                                 node(OP_ADD, FLAG_PURE, 0, pos, del, 0), 0);
        uint16_t ins_dst = node(OP_ADD, FLAG_PURE, 0, data, pos, 0);
        uint16_t tail_dst = node(OP_ADD, FLAG_PURE, 0, ins_dst, ins_len, 0);
        uint16_t tail_len = node(OP_SUB, FLAG_PURE, 0,
                                 node(OP_SUB, FLAG_PURE, 0, oldsz, pos, 0), del, 0);
        {
            uint16_t maws[3] = {tail_dst, tail_src, tail_len};
            CppType mats[3] = {cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_VOID), u64t};
            mats[0].ptr = 1;
            mats[1].ptr = 1;
            emit_extern_call("memmove", maws, mats, 3, line);
        }
        if (fill_form) {
            uint16_t maws[3] = {ins_dst, ins_ch, ins_len};
            CppType mats[3] = {cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_I32), u64t};
            mats[0].ptr = 1;
            emit_extern_call("memset", maws, mats, 3, line);
        } else {
            uint16_t sp = src_is_obj
                ? node(OP_ADD, FLAG_PURE, 0, vec_load_data(ins_ptr, &chart), ins_ch, 0)
                : ins_ptr;
            uint16_t maws[3] = {ins_dst, sp, ins_len};
            CppType mats[3] = {cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_VOID), u64t};
            mats[0].ptr = 1;
            mats[1].ptr = 1;
            emit_extern_call("memcpy", maws, mats, 3, line);
        }
        vec_set_size(addr, newsz);
        str_terminate(addr);
        CppType st = cpp_type_scalar(TY_VOID);
        st.struct_id = sid;
        return make_lvalue(addr, st);
    }
    if (!strcmp(mname, "compare") && nargs == 1) {
        CppValue ov = lower_expr(args[0]);
        uint16_t aws[2] = {vec_load_data(addr, &chart), str_ptr_of(ov)};
        CppType ats[2] = {cpt, cpt};
        uint16_t r = emit_extern_call("strcmp", aws, ats, 2, line);
        return make_value(convert_wire(r, &(CppType){.base = TY_I32, .struct_id = -1},
                                       &(CppType){.base = TY_I32, .struct_id = -1}, line),
                          cpp_type_scalar(TY_I32));
    }
    if (!strcmp(mname, "substr") && (nargs == 1 || nargs == 2)) {
        CppValue pv = lower_expr(args[0]);
        uint16_t pos = convert_wire(rvalue_of(pv), &pv.type, &u64t, line);
        uint16_t sz = vec_load_size(addr);
        uint16_t avail = node(OP_SUB, FLAG_PURE, 0, sz, pos, 0);
        uint16_t cnt = avail;
        if (nargs == 2) {
            CppValue cv = lower_expr(args[1]);
            uint16_t want = convert_wire(rvalue_of(cv), &cv.type, &u64t, line);
            uint16_t lt = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, want, avail, 0);
            cnt = node3(OP_MUX, FLAG_PURE, 0, want, avail, lt, 0);
        }
        uint32_t toff = stack_alloc(24, 8);
        uint16_t taddr = stack_addr(toff);
        zero_fill(taddr, 24, line);
        vec_reserve(taddr, &chart, node(OP_ADD, FLAG_PURE, 0, cnt, const_int(1), 0), line);
        uint16_t srcp = node(OP_ADD, FLAG_PURE, 0, vec_load_data(addr, &chart), pos, 0);
        uint16_t maws[3] = {vec_load_data(taddr, &chart), srcp, cnt};
        CppType mats[3] = {cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_VOID), u64t};
        mats[0].ptr = 1;
        mats[1].ptr = 1;
        emit_extern_call("memcpy", maws, mats, 3, line);
        vec_set_size(taddr, cnt);
        str_terminate(taddr);
        CppType st = cpp_type_scalar(TY_VOID);
        st.struct_id = sid;
        return make_value(taddr, st);
    }
    if (!strcmp(mname, "find") && nargs >= 1) {
        CppValue ov = lower_expr(args[0]);
        uint16_t needle = str_ptr_of(ov);
        uint16_t start = const_int(0);
        if (nargs >= 2) {
            CppValue pv = lower_expr(args[1]);
            start = convert_wire(rvalue_of(pv), &pv.type, &u64t, line);
        }
        uint16_t hay = node(OP_ADD, FLAG_PURE, 0, vec_load_data(addr, &chart), start, 0);
        uint16_t aws[2] = {hay, needle};
        CppType ats[2] = {cpt, cpt};
        uint16_t found = emit_extern_call("strstr", aws, ats, 2, line);
        uint16_t isnull = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, found, const_int(0), 0);
        uint16_t diff = node(OP_SUB, FLAG_PURE, 0, found, vec_load_data(addr, &chart), 0);
        uint16_t prior = node(OP_SUB, FLAG_PURE, 0, diff, start, 0);
        (void)prior;
        uint16_t res = node3(OP_MUX, FLAG_PURE, 0,
                              const_int(-1), diff, isnull, 0);
        return make_value(res, u64t);
    }
    if ((!strcmp(mname, "begin") || !strcmp(mname, "cbegin")) && nargs == 0)
        return make_value(vec_load_data(addr, &chart), cpt);
    if ((!strcmp(mname, "end") || !strcmp(mname, "cend")) && nargs == 0) {
        uint16_t off = scale_index(vec_load_size(addr), 1);
        uint16_t w = node(OP_ADD, FLAG_PURE, 0, vec_load_data(addr, &chart), off, 0);
        return make_value(w, cpt);
    }
    cpp_die(line, "string member '%s' is not supported yet", mname);
    return make_value(WIRE_NONE, cpp_type_scalar(TY_VOID));
}



/* ---- template instantiation (monomorphization by AST cloning) ---- */


static void type_key_rec(const CppType *t, char *out, size_t cap, int depth) {
    if (depth > 8) {
        strncat(out, "?", cap - strlen(out) - 1);
        return;
    }
    if (t->is_nullptr_t) { strncat(out, "Dn", cap - strlen(out) - 1); return; }
    if (t->is_const) strncat(out, "K", cap - strlen(out) - 1);
    if (t->is_volatile) strncat(out, "V", cap - strlen(out) - 1);
    if (t->template_param >= 0) {
        char buf[32];
        snprintf(buf, sizeof(buf), "T%d", (int)t->template_param);
        strncat(out, buf, cap - strlen(out) - 1);
        return;
    }
    if (t->is_member_ptr) {
        char buf[64];
        snprintf(buf, sizeof(buf), "M%d_", (int)t->member_class);
        strncat(out, buf, cap - strlen(out) - 1);
        CppType inner = *t;
        inner.is_member_ptr = 0;
        inner.member_class = -1;
        type_key_rec(&inner, out, cap, depth + 1);
        return;
    }
    if (t->fn_sig > 0 && TU && t->fn_sig <= TU->nfn_sig) {
        CppFnSig *sig = &TU->fn_sigs[t->fn_sig - 1];
        if (t->ptr > 0) strncat(out, "P", cap - strlen(out) - 1);
        strncat(out, sig->is_noexcept ? "Do" : "F", cap - strlen(out) - 1);
        type_key_rec(&sig->ret, out, cap, depth + 1);
        if (sig->nparams == 0) strncat(out, "v", cap - strlen(out) - 1);
        for (int i = 0; i < sig->nparams && i < CPP_MAX_PARAMS; i++)
            type_key_rec(&sig->params[i], out, cap, depth + 1);
        if (sig->variadic) strncat(out, "z", cap - strlen(out) - 1);
        strncat(out, "E", cap - strlen(out) - 1);
        return;
    }
    if (t->ptr > 0 || t->ndims > 0) {
        CppType inner = *t;
        if (t->ptr > 0) inner.ptr--;
        inner.ndims = 0;
        strncat(out, "P", cap - strlen(out) - 1);
        type_key_rec(&inner, out, cap, depth + 1);
        return;
    }
    if (t->is_ref) strncat(out, "R", cap - strlen(out) - 1);
    if (t->struct_id >= 0 && t->struct_id < TU->nstruct) {
        CppStruct *s = &TU->structs[t->struct_id];
        char path[256];
        cpp_ns_path(TU, s->ns_id, path, sizeof(path), false);
        if (path[0]) {
            strncat(out, path, cap - strlen(out) - 1);
            strncat(out, "::", cap - strlen(out) - 1);
        }
        {
            /* enclosing-class chain: same-named nested types of
             * different enclosing classes must key distinctly */
            int chain9[16];
            int n9 = 0;
            for (int ps9 = s->parent_struct; ps9 >= 0 && n9 < 16;
                 ps9 = TU->structs[ps9].parent_struct)
                chain9[n9++] = ps9;
            for (int ci9 = n9 - 1; ci9 >= 0; ci9--) {
                strncat(out, TU->structs[chain9[ci9]].name, cap - strlen(out) - 1);
                strncat(out, "::", cap - strlen(out) - 1);
            }
        }
        strncat(out, s->name, cap - strlen(out) - 1);
        return;
    }
    char code = '?';
    switch (t->base) {
    case TY_VOID: code = 'v'; break;
    case TY_BOOL: code = 'b'; break;
    case TY_I8: code = 'c'; break;
    case TY_U8: code = 'h'; break;
    case TY_I16: code = 's'; break;
    case TY_U16: code = 't'; break;
    case TY_I32: code = 'i'; break;
    case TY_U32: code = 'j'; break;
    case TY_I64: code = 'l'; break;
    case TY_U64: code = 'm'; break;
    case TY_F32: code = 'f'; break;
    case TY_F64: code = 'd'; break;
    default: break;
    }
    char tmp[2] = {code, '\0'};
    strncat(out, tmp, cap - strlen(out) - 1);
}

static bool type_same_key(const CppType *a, const CppType *b) {
    char ka[512], kb[512];
    ka[0] = kb[0] = '\0';
    type_key_rec(a, ka, sizeof(ka), 0);
    type_key_rec(b, kb, sizeof(kb), 0);
    return !strcmp(ka, kb);
}

static bool eval_subst_expr(CppExpr *e, const Subst *sb, int64_t *out) {
    if (!e) return false;
    if (e->kind == CE_IDENT || e->kind == CE_SCOPE_IDENT) {
        const char *nm = last_component(e->name);
        (void)nm;
        if (sb && sb->tmpl) {
            for (int i = 0; i < sb->tmpl->nparams; i++) {
                if (!strcmp(e->name, sb->tmpl->param_names[i]) && sb->has_val[i]) {
                    *out = sb->vals[i];
                    return true;
                }
            }
        }
        return cpp_const_eval_expr(e, out);
    }
    if (e->kind == CE_BIN && e->op != TOP_COMMA) {
        int64_t a, b;
        if (eval_subst_expr(e->a, sb, &a) && eval_subst_expr(e->b, sb, &b)) {
            switch (e->op) {
            case TOP_PLUS: *out = a + b; return true;
            case TOP_MINUS: *out = a - b; return true;
            case TOP_STAR: *out = a * b; return true;
            case TOP_SLASH: *out = b ? a / b : 0; return true;
            case TOP_PERCENT: *out = b ? a % b : 0; return true;
            case TOP_LSHIFT: *out = a << b; return true;
            case TOP_RSHIFT: *out = a >> b; return true;
            case TOP_AMP: *out = a & b; return true;
            case TOP_PIPE: *out = a | b; return true;
            case TOP_CARET: *out = a ^ b; return true;
            default: break;
            }
        }
        return false;
    }
    if (e->kind == CE_UN) {
        int64_t a;
        if (!eval_subst_expr(e->a, sb, &a)) return false;
        switch (e->op) {
        case TOP_MINUS: *out = -a; return true;
        case TOP_PLUS: *out = a; return true;
        case TOP_BANG: *out = !a; return true;
        case TOP_TILDE: *out = ~a; return true;
        default: return false;
        }
    }
    if (e->kind == CE_CAST) return eval_subst_expr(e->a, sb, out);
    if (e->kind == CE_TERN) {
        int64_t c;
        if (!eval_subst_expr(e->a, sb, &c)) return false;
        return eval_subst_expr(c ? e->b : e->c, sb, out);
    }
    return cpp_const_eval_expr(e, out);
}

static CppType subst_type(const CppType *t, const Subst *sb);

static int subst_struct_id(int sid, const Subst *sb, int line);


/* Dependent member type lookup on a concrete base type (for
 * Param::member types resolved at instantiation). */
static bool member_type_of(CppType base, const char *mname, CppType *out) {
    if (base.ptr > 0) {
        CppType inner = base;
        inner.ptr--;
        return member_type_of(inner, mname, out);
    }
    if (base.struct_id < 0) return false;
    CppStruct *s = &TU->structs[base.struct_id];
    CppType elem = s->vec_elem;
    bool is_seq = s->is_vector || s->is_list || s->is_set || s->is_map ||
                  s->is_forward_list || s->is_deque || s->is_queue ||
                  s->is_stack || s->is_priority_queue || s->is_initializer_list || s->is_string ||
                  s->is_array || s->is_valarray;
    if (is_seq) {
        CppType e2 = elem;
        e2.ptr = 0;
        e2.ndims = 0;
        e2.is_ref = 0;
        e2.ref_kind = 0;
        e2.template_param = -1;
        if (!strcmp(mname, "value_type")) { *out = e2; return true; }
        if (!strcmp(mname, "reference")) { e2.is_ref = 1; e2.ref_kind = 1; *out = e2; return true; }
        if (!strcmp(mname, "const_reference")) { e2.is_const = 1; e2.is_ref = 1; e2.ref_kind = 1; *out = e2; return true; }
        if (!strcmp(mname, "pointer")) { e2.ptr = 1; *out = e2; return true; }
        if (!strcmp(mname, "const_pointer")) { e2.is_const = 1; e2.ptr = 1; *out = e2; return true; }
        if (!strcmp(mname, "iterator") || !strcmp(mname, "reverse_iterator")) { e2.ptr = 1; *out = e2; return true; }
        if (!strcmp(mname, "const_iterator") || !strcmp(mname, "const_reverse_iterator")) { e2.is_const = 1; e2.ptr = 1; *out = e2; return true; }
        if (!strcmp(mname, "size_type")) { *out = cpp_type_scalar(TY_U64); return true; }
        if (!strcmp(mname, "difference_type")) { *out = cpp_type_scalar(TY_I64); return true; }
        if (!strcmp(mname, "key_type")) {
            if (s->is_map) *out = TU->structs[elem.struct_id].vec_elem;
            else *out = e2;
            return true;
        }
        if (!strcmp(mname, "mapped_type") && s->is_map) { *out = s->vec_elem2; return true; }
        if (!strcmp(mname, "allocator_type")) { *out = e2; return true; }
    }
    if (s->is_pair) {
        if (!strcmp(mname, "first_type")) { *out = s->vec_elem; return true; }
        if (!strcmp(mname, "second_type")) { *out = s->vec_elem2; return true; }
    }
    if (s->is_complex && !strcmp(mname, "value_type")) { *out = elem; return true; }
    /* nested typedef registered as Struct::member */
    {
        char qn[384];
        char sname9[256];
        snprintf(sname9, sizeof(sname9), "%s", s->name);
        {
            char *lt9 = strchr(sname9, '<');
            if (lt9) *lt9 = '\0';
        }
        snprintf(qn, sizeof(qn), "%s::%s", sname9, mname);
        for (int i = 0; i < TU->ntypedef; i++) {
            if (!strcmp(TU->typedefs[i].name, qn)) {
                CppType tt = TU->typedefs[i].type;
                CppExpr *dte9 = tt.dt_expr;
                if (tt.template_param >= 0 && tt.template_param < s->ntpl_args) {
                    CppType sub = s->tpl_args[tt.template_param];
                    sub.ptr += tt.ptr;
                    if (tt.is_ref) { sub.is_ref = 1; sub.ref_kind = tt.ref_kind; }
                    tt = sub;
                }
                if (dte9 && dte9->kind == CE_MEMBER) {
                    const char *chain9[8];
                    int nch9 = 0;
                    CppExpr *ce9 = dte9;
                    while (ce9 && ce9->kind == CE_MEMBER && nch9 < 8) {
                        chain9[nch9++] = ce9->name;
                        ce9 = ce9->a;
                    }
                    for (int ci9 = nch9 - 1; ci9 >= 0; ci9--) {
                        const char *mn9 = chain9[ci9];
                        if (mn9[0] == '-') mn9 += 2;
                        else if (mn9[0] == '.') mn9 += 1;
                        CppType nxt9;
                        if (!member_type_of(tt, mn9, &nxt9)) return false;
                        tt = nxt9;
                    }
                }
                *out = tt;
                return true;
            }
        }
    }
    return false;
}

static bool dep_member_resolve(CppType base, CppExpr *dt, CppType *out) {
    const char *chain[8];
    int nch = 0;
    CppExpr *ce = dt;
    while (ce && ce->kind == CE_MEMBER && nch < 8) {
        chain[nch++] = ce->name;
        ce = ce->a;
    }
    if (nch == 0) return false;
    CppType cur = base;
    cur.ptr = 0;
    cur.is_ref = 0;
    cur.ref_kind = 0;
    for (int ci = nch - 1; ci >= 0; ci--) {
        const char *mn = chain[ci];
        if (mn[0] == '-') mn += 2;
        else if (mn[0] == '.') mn += 1;
        CppType nxt;
        if (!member_type_of(cur, mn, &nxt)) {
            /* dependent static-call type (Duration::min()): the member
             * named by the chain is a method, so the resolved type is
             * its return type on the concrete base */
            if (cur.struct_id < 0) return false;
            CppFunction *mf = find_method_full(cur.struct_id, mn, NULL, -1, 0, NULL);
            if (!mf) return false;
            nxt = mf->ret;
        }
        cur = nxt;
    }
    *out = cur;
    return true;
}

static CppType subst_type(const CppType *t, const Subst *sb) {
    CppType r = *t;
    if (r.template_param >= 0) {
        int idx = r.template_param;
        if (!sb || idx >= sb->tmpl->nparams || !sb->has_type[idx]) {
            cpp_die(0, "cpp: unsubstituted template parameter in type");
        }
        CppType base = sb->types[idx];
        int32_t save_mc = r.member_class;
        if (r.dt_expr && r.dt_expr->kind == CE_MEMBER) {
            if (base.template_param >= 0) {
                /* bound to another unbound parameter: stay dependent */
                base.dt_expr = r.dt_expr;
                base.ptr += r.ptr;
                if (r.is_ref) base.is_ref = 1;
                if (r.ref_kind) base.ref_kind = r.ref_kind;
                return base;
            }
            CppType resolved;
            if (!dep_member_resolve(base, r.dt_expr, &resolved)) {
                cpp_die(0, "cpp: unsupported dependent member type");
            }
            base = resolved;
            r.dt_expr = NULL;
        }
        base.ptr += r.ptr;
        if (r.is_ref) base.is_ref = 1;
        if (r.ref_kind) base.ref_kind = r.ref_kind;
        base.ndims = r.ndims;
        memcpy(base.dims, r.dims, sizeof(base.dims));
        base.size_expr = r.size_expr;
        /* bound to another unbound parameter: stay dependent (only a
         * memset-zeroed slot masquerades as parameter 0) */
        if (base.template_param == 0 && base.struct_id == 0)
            base.template_param = -1;
        if (r.member_class >= 0 && save_mc >= 0) {
            CppType fake = cpp_type_scalar(TY_VOID);
            fake.struct_id = save_mc;
            CppType mapped = subst_type(&fake, sb);
            base.member_class = mapped.struct_id;
        }
        r = base;
    } else if (r.struct_id >= 0) {
        r.struct_id = subst_struct_id(r.struct_id, sb, 0);
    }
    if (r.member_class >= 0) {
        CppType fake = cpp_type_scalar(TY_VOID);
        fake.struct_id = r.member_class;
        r.member_class = subst_type(&fake, sb).struct_id;
    }
    if (r.size_expr && r.ndims > 0) {
        int64_t v;
        if (eval_subst_expr(r.size_expr, sb, &v)) {
            r.dims[0] = (int32_t)v;
            r.size_expr = NULL;
        }
    }
    if (r.dt_expr && sb && r.template_param < 0)
        r.dt_expr = clone_expr(r.dt_expr, sb);
    return r;
}


CppType cpp_subst_template_type(CppType t, int tmpl_idx, CppType *args, int64_t *vals, int nargs) {
    const CppTemplate *tmpl = &TU->templates[tmpl_idx];
    Subst sb;
    memset(&sb, 0, sizeof(sb));
    sb.tmpl = tmpl;
    for (int i = 0; i < nargs && i < tmpl->nparams; i++) {
        sb.types[i] = args[i];
        sb.vals[i] = vals[i];
        sb.has_type[i] = !tmpl->param_is_value[i];
        sb.has_val[i] = tmpl->param_is_value[i];
    }
    subst_fill_defaults(tmpl, &sb, nargs);
    return subst_type(&t, &sb);
}

static int subst_struct_id(int sid, const Subst *sb, int line) {
    (void)line;
    if (sid < 0 || sid >= TU->nstruct) return sid;
    CppStruct *s = &TU->structs[sid];
    if (s->is_vector) {
        CppType ne = subst_type(&s->vec_elem, sb);
        return cpp_make_vector_struct_for(ne);
    }
    if (s->is_reviter) {
        CppType ne = subst_type(&s->vec_elem, sb);
        return cpp_make_reviter_struct_for(ne);
    }
    if (s->is_insert_iter) {
        extern int cpp_make_insert_iter_struct_for(int kind, CppType main_type, CppType iter_type);
        CppType nm9 = subst_type(&s->vec_elem, sb);
        CppType ni9 = cpp_type_scalar(TY_VOID);
        ni9.template_param = -1;
        if (s->aux_int == 3 && s->nfields > 1)
            ni9 = subst_type(&s->fields[1].type, sb);
        return cpp_make_insert_iter_struct_for(s->aux_int, nm9, ni9);
    }
    if (s->is_function_builtin || s->is_packaged_task) {
        extern int cpp_make_function_struct_for(int fn_sig_id, bool packaged);
        CppFnSig os9 = TU->fn_sigs[s->builtin_fn_sig - 1];
        CppFnSig ns9;
        memset(&ns9, 0, sizeof(ns9));
        ns9.ret = subst_type(&os9.ret, sb);
        ns9.nparams = os9.nparams;
        ns9.variadic = os9.variadic;
        for (int i9 = 0; i9 < os9.nparams && i9 < CPP_MAX_PARAMS; i9++)
            ns9.params[i9] = subst_type(&os9.params[i9], sb);
        if (TU->nfn_sig == TU->fn_sig_cap) {
            TU->fn_sig_cap = TU->fn_sig_cap ? TU->fn_sig_cap * 2 : 16;
            TU->fn_sigs = realloc(TU->fn_sigs, (size_t)TU->fn_sig_cap * sizeof(CppFnSig));
        }
        int nid9 = TU->nfn_sig++;
        TU->fn_sigs[nid9] = ns9;
        return cpp_make_function_struct_for(nid9 + 1, s->is_packaged_task);
    }
    if (s->is_refwrap) {
        extern int cpp_make_refwrap_struct_for(CppType elem);
        CppType ne = subst_type(&s->vec_elem, sb);
        return cpp_make_refwrap_struct_for(ne);
    }
    if (s->is_shared_ptr || s->is_unique_ptr || s->is_weak_ptr) {
        extern int cpp_make_smart_ptr_for(const char *kind, CppType elem);
        CppType ne = subst_type(&s->vec_elem, sb);
        const char *kind9 = s->is_shared_ptr ? "shared_ptr"
                          : s->is_unique_ptr ? "unique_ptr" : "weak_ptr";
        return cpp_make_smart_ptr_for(kind9, ne);
    }
    if (s->tpl_template == -2) {
        int tmpl_idx = -1;
        if (s->dep_tmpl_param >= 0) {
            /* headed by a template-template parameter: the bound
             * argument type names the class template to instantiate */
            int pi9 = s->dep_tmpl_param;
            if (!sb || pi9 >= sb->tmpl->nparams || !sb->has_type[pi9]) return sid;
            CppType bound9 = sb->types[pi9];
            if (bound9.struct_id >= 0 && bound9.struct_id < TU->nstruct &&
                TU->structs[bound9.struct_id].tpl_template == -2)
                bound9 = subst_type(&bound9, sb);
            if (bound9.struct_id < 0) return sid;
            CppStruct *bs9 = &TU->structs[bound9.struct_id];
            tmpl_idx = bs9->tpl_template;
            if (tmpl_idx < 0)
                for (int i = 0; i < TU->ntemplate; i++)
                    if (TU->templates[i].is_class &&
                        TU->templates[i].proto_struct == bound9.struct_id) {
                        tmpl_idx = i;
                        break;
                    }
            if (tmpl_idx < 0) return sid;
        } else {
            for (int i = 0; i < TU->ntemplate; i++)
                if (TU->templates[i].is_class && TU->templates[i].proto_struct == s->dep_proto) {
                    tmpl_idx = i;
                    break;
                }
            if (tmpl_idx < 0) return sid;
        }
        CppType at[16];
        int64_t av[16] = {0};
        bool still_dep = false;
        int oi = 0;
        for (int i = 0; i < s->ndep && i < 8; i++) {
            /* pack expansion: Types... splices the bound pack in place */
            if (s->tpl_args[i].is_pack_expansion && sb && sb->pack_types &&
                s->tpl_args[i].template_param == sb->pack_idx) {
                for (int pi9 = 0; pi9 < sb->pack_n && oi < 16; pi9++) {
                    at[oi] = sb->pack_types[pi9];
                    at[oi].ptr += s->tpl_args[i].ptr;
                    if (s->tpl_args[i].is_ref) { at[oi].is_ref = 1; at[oi].ref_kind = s->tpl_args[i].ref_kind; }
                    av[oi] = sb->pack_vals ? sb->pack_vals[pi9] : 0;
                    oi++;
                }
                continue;
            }
            int64_t v;
            if (s->dep_exprs[i]) {
                if (eval_subst_expr(s->dep_exprs[i], sb, &v)) {
                    at[oi] = cpp_type_scalar(TY_I64);
                    av[oi] = v;
                    oi++;
                } else still_dep = true;
            } else if (s->tpl_args[i].template_param >= 0 &&
                       sb && !sb->has_type[s->tpl_args[i].template_param]) {
                still_dep = true;
            } else if (oi < 16) {
                at[oi] = subst_type(&s->tpl_args[i], sb);
                oi++;
            }
        }
        if (still_dep) return sid;
        { int r9 = cpp_instantiate_class_template(tmpl_idx, at, av, oi);
          return r9; }
    }
    if (s->is_bitset) {
        int64_t n = s->aux_n;
        if (n < 0) {
            if (!eval_subst_expr(s->fields[0].type.size_expr, sb, &n))
                cpp_die(0, "cpp: bitset size is not a compile-time constant after substitution");
        }
        return cpp_make_bitset_struct_for(n);
    }
    if (s->is_pair) {
        CppType nf = subst_type(&s->vec_elem, sb);
        CppType ns2 = subst_type(&s->vec_elem2, sb);
        return cpp_make_pair_struct_for(nf, ns2);
    }
    if (s->is_tuple) {
        CppType ne[64];
        int n = s->nfields < 64 ? s->nfields : 64;
        for (int i = 0; i < n; i++) ne[i] = subst_type(&s->fields[i].type, sb);
        return cpp_make_tuple_struct_for(ne, n);
    }
    if (s->is_list || s->is_set || s->is_map || s->is_forward_list ||
        s->is_deque || s->is_initializer_list) {
        CppType ne = subst_type(&s->vec_elem, sb);
        int kind = s->is_list ? 0 : s->is_set ? 1 : s->is_forward_list ? 3
                   : s->is_deque ? 5 : s->is_initializer_list ? 4 : 2;
        return cpp_make_seq_struct_for(ne, kind);
    }
    if (s->is_array) {
        CppType ne = subst_type(&s->vec_elem, sb);
        int64_t n = s->fields[0].type.dims[0];
        if (n < 0) {
            if (!eval_subst_expr(s->fields[0].type.size_expr, sb, &n))
                cpp_die(0, "cpp: array bound is not a compile-time constant after substitution");
        }
        return cpp_make_array_struct_for(ne, n);
    }
    /* nested type defined inside a class template (synthetic
     * dependent template registered at parse): instantiate it with
     * the enclosing substitution */
    if (s->is_tpl_prototype && s->tpl_template >= 0 && sb && sb->tmpl &&
        sb->tmpl->is_class && sb->tmpl->nparams ==
        TU->templates[s->tpl_template].nparams &&
        TU->templates[s->tpl_template].member_of >= 0 &&
        TU->templates[s->tpl_template].proto_struct == sid) {
        return cpp_instantiate_class_template(s->tpl_template, (CppType *)sb->types,
                                              (int64_t *)sb->vals, sb->tmpl->nparams);
    }
    if (s->tpl_template >= 0 && !s->is_tpl_prototype) {
        CppType na[16];
        int64_t nv[16];
        for (int i = 0; i < s->ntpl_args && i < 16; i++) {
            na[i] = subst_type(&s->tpl_args[i], sb);
            nv[i] = s->tpl_vals[i];
        }
        return cpp_instantiate_class_template(s->tpl_template, na, nv, s->ntpl_args);
    }
    if (s->is_tpl_prototype && sb && sb->tmpl && sb->tmpl->is_class &&
        sb->tmpl->proto_struct == sid) {
        /* self-reference to the class being instantiated (e.g. a copy
         * ctor parameter `W2 &o`): map the prototype to the concrete
         * instantiation for the current substitution */
        CppType na[16];
        int64_t nv[16] = {0};
        for (int k = 0; k < sb->tmpl->nparams && k < 16; k++) {
            if (sb->tmpl->param_is_value[k]) nv[k] = sb->vals[k];
            else na[k] = sb->types[k];
        }
        return cpp_instantiate_class_template(
            (int)(sb->tmpl - TU->templates), na, nv, sb->tmpl->nparams);
    }
    return sid;
}

static bool type_has_unbound_param(const CppType *t, const Subst *sb) {
    if (!sb || !sb->tmpl) return false;
    if (t->template_param >= sb->tmpl->nparams) return true;
    if (t->ptr > 0) {
        CppType in = *t;
        in.ptr--;
        return type_has_unbound_param(&in, sb);
    }
    return false;
}

static bool expr_contains_named_ident(CppExpr *e, const char *name) {
    if (!e) return false;
    if ((e->kind == CE_IDENT || e->kind == CE_SCOPE_IDENT) && !strcmp(e->name, name))
        return true;
    if (expr_contains_named_ident(e->a, name)) return true;
    if (expr_contains_named_ident(e->b, name)) return true;
    if (expr_contains_named_ident(e->c, name)) return true;
    for (int i = 0; i < e->nargs; i++)
        if (expr_contains_named_ident(e->args[i], name)) return true;
    for (int i = 0; i < e->ntpl; i++)
        if (e->tpl_exprs && expr_contains_named_ident(e->tpl_exprs[i], name)) return true;
    return false;
}

static void rename_named_ident(CppExpr *e, const char *from, const char *to) {
    if (!e) return;
    if ((e->kind == CE_IDENT || e->kind == CE_SCOPE_IDENT) && !strcmp(e->name, from)) {
        snprintf(e->name, sizeof(e->name), "%s", to);
        return;
    }
    rename_named_ident(e->a, from, to);
    rename_named_ident(e->b, from, to);
    rename_named_ident(e->c, from, to);
    for (int i = 0; i < e->nargs; i++) rename_named_ident(e->args[i], from, to);
    for (int i = 0; i < e->ntpl; i++)
        if (e->tpl_exprs) rename_named_ident(e->tpl_exprs[i], from, to);
}

static CppExpr *fold_make_binop(int op, CppExpr *a, CppExpr *b, int line) {
    CppExpr *e = cpp_alloc(sizeof(CppExpr));
    memset(e, 0, sizeof(*e));
    if (op == TOP_DOT || op == TOP_ARROW) {
        e->kind = CE_MEMBERPTR;
        e->op = op;
        e->line = line;
        e->a = a;
        e->b = b;
        snprintf(e->name, sizeof(e->name), "%s", op == TOP_DOT ? ".*" : "->*");
        e->type.template_param = -1;
        return e;
    }
    e->kind = (op == TOP_PLUSEQ || op == TOP_MINUSEQ || op == TOP_STAREQ ||
               op == TOP_SLASHEQ || op == TOP_PERCENTEQ || op == TOP_AMPEQ ||
               op == TOP_PIPEEQ || op == TOP_CARETEQ || op == TOP_LSHIFTEQ ||
               op == TOP_RSHIFTEQ || op == TOP_ASSIGN)
                  ? CE_ASSIGN
                  : CE_BIN;
    e->op = op;
    e->line = line;
    e->a = a;
    e->b = b;
    e->type.template_param = -1;
    return e;
}

static CppExpr *fold_identity(int op, int line) {
    CppExpr *e = cpp_alloc(sizeof(CppExpr));
    memset(e, 0, sizeof(*e));
    e->kind = CE_INT;
    e->line = line;
    e->type = cpp_type_scalar(TY_I64);
    switch (op) {
    case TOP_LAND: e->ival = 1; break;
    case TOP_STAR: e->ival = 1; break;
    case TOP_AMP: e->ival = -1; break;
    default: e->ival = 0; break;
    }
    return e;
}

/* Build the tree in fold order, starting at the initializer or the first operand. */
static CppExpr *expand_fold(CppExpr *e, const Subst *sb) {
    bool binary = e->extra == 2;
    bool right = binary ? expr_contains_named_ident(e->a, sb->pack_fn_name) : e->extra == 1;
    CppExpr *pattern = binary && !right ? e->b : e->a;
    CppExpr *acc = binary ? clone_expr(right ? e->b : e->a, sb) : NULL;
    for (int i = 0; i < sb->pack_n; i++) {
        int index = right ? sb->pack_n - 1 - i : i;
        CppExpr *item = clone_expr(pattern, sb);
        if (index) {
            char name[160];
            snprintf(name, sizeof(name), "%s__pack_%d", sb->pack_fn_name, index);
            rename_named_ident(item, sb->pack_fn_name, name);
        }
        if (!acc) acc = item;
        else if (right) acc = fold_make_binop(e->op, item, acc, e->line);
        else acc = fold_make_binop(e->op, acc, item, e->line);
    }
    return acc ? acc : fold_identity(e->op, e->line);
}

static CppExpr *clone_expr(CppExpr *e, const Subst *sb) {
    if (!e) return NULL;
    if (e->kind == CE_FOLD && sb && sb->pack_fn_name[0] && sb->pack_types)
        return expand_fold(e, sb);
    CppExpr *c = cpp_alloc(sizeof(*c));
    *c = *e;
    c->probe_cached = false; /* types change under substitution */
    c->type = type_has_unbound_param(&e->type, sb) ? e->type : subst_type(&e->type, sb);
    c->a = clone_expr(e->a, sb);
    c->b = clone_expr(e->b, sb);
    c->c = clone_expr(e->c, sb);
    if (e->nargs > 0) {
        int total9 = 0;
        for (int i = 0; i < e->nargs; i++) {
            CppExpr *ai9 = e->args[i];
            if (ai9->pack_expansion && sb && sb->pack_fn_name[0] && sb->pack_types &&
                (ai9->kind == CE_IDENT || ai9->kind == CE_SCOPE_IDENT) &&
                !strcmp(ai9->name, sb->pack_fn_name))
                total9 += sb->pack_n;
            else
                total9++;
        }
        c->args = cpp_alloc(sizeof(CppExpr *) * (size_t)(total9 ? total9 : 1));
        c->nargs = 0;
        for (int i = 0; i < e->nargs; i++) {
            CppExpr *ai9 = e->args[i];
            if (ai9->pack_expansion && sb && sb->pack_fn_name[0] && sb->pack_types &&
                (ai9->kind == CE_IDENT || ai9->kind == CE_SCOPE_IDENT) &&
                !strcmp(ai9->name, sb->pack_fn_name)) {
                for (int pj9 = 0; pj9 < sb->pack_n; pj9++) {
                    CppExpr *ce9 = clone_expr(ai9, sb);
                    ce9->pack_expansion = false;
                    if (pj9 > 0)
                        snprintf(ce9->name, sizeof(ce9->name), "%s__pack_%d",
                                 sb->pack_fn_name, pj9);
                    if (ai9->type.template_param == sb->pack_idx) {
                        CppType et9 = sb->pack_types[pj9];
                        et9.is_ref = ai9->type.is_ref;
                        et9.ref_kind = ai9->type.ref_kind;
                        et9.ptr = (uint8_t)(sb->pack_types[pj9].ptr + ai9->type.ptr);
                        et9.template_param = -1;
                        ce9->type = et9;
                    }
                    c->args[c->nargs++] = ce9;
                }
            } else {
                c->args[c->nargs++] = clone_expr(ai9, sb);
            }
        }
    }
    if (e->ntpl > 0 && e->tpl_exprs) {
        c->tpl_exprs = cpp_alloc(sizeof(CppExpr *) * (size_t)e->ntpl);
        for (int i = 0; i < e->ntpl; i++)
            c->tpl_exprs[i] = e->tpl_exprs[i] ? clone_expr(e->tpl_exprs[i], sb) : NULL;
    }
    if (e->ntpl > 0) {
        c->tpl_args = cpp_alloc(sizeof(CppType) * (size_t)e->ntpl);
        c->tpl_vals = cpp_alloc(sizeof(int64_t) * (size_t)e->ntpl);
        c->tpl_is_value = cpp_alloc(sizeof(uint8_t) * (size_t)e->ntpl);
        for (int i = 0; i < e->ntpl; i++) {
            c->tpl_is_value[i] = e->tpl_is_value ? e->tpl_is_value[i] : 0;
            c->tpl_vals[i] = e->tpl_vals ? e->tpl_vals[i] : 0;
            c->tpl_args[i] = e->tpl_args
                ? (type_has_unbound_param(&e->tpl_args[i], sb)
                       ? e->tpl_args[i]
                       : subst_type(&e->tpl_args[i], sb))
                : cpp_type_scalar(TY_VOID);
        }
    }
    if ((c->kind == CE_SCOPE_IDENT || c->kind == CE_IDENT) && sb && sb->tmpl) {
        /* value template parameter used as a constant */
        for (int i = 0; i < sb->tmpl->nparams; i++) {
            if (sb->has_val[i] && !strcmp(c->name, sb->tmpl->param_names[i])) {
                c->kind = CE_INT;
                c->parenthesized = true; /* marker: type already deduced downstream */
                c->ival = sb->vals[i];
                {
                    CppType pt9 = sb->tmpl->param_defaults[i];
                    if (pt9.is_auto || pt9.is_decltype_auto || pt9.dt_expr) {
                        /* deduced type carried by the instantiation */
                        if (sb->has_type[i] &&
                            (sb->types[i].base != TY_VOID || sb->types[i].fn_sig > 0 ||
                             sb->types[i].struct_id >= 0 || sb->types[i].is_nullptr_t)) {
                            c->type = sb->types[i].dt_expr
                                          ? resolve_decltype_type(sb->types[i], NULL, c->line)
                                          : sb->types[i];
                            break;
                        }
                        /* deduced from the argument literal: narrow like
                         * auto deduction (literals are I64/U64 here) */
                        int64_t v9 = sb->vals[i];
                        if (sb->has_type[i] && sb->types[i].base == TY_U64 &&
                            sb->types[i].struct_id < 0 && !sb->types[i].ptr &&
                            v9 >= 0 && v9 <= 4294967295LL)
                            c->type = cpp_type_scalar(TY_U32);
                        else if (v9 >= -2147483648LL && v9 <= 2147483647LL)
                            c->type = cpp_type_scalar(TY_I32);
                        else if (v9 >= 0 && v9 <= 4294967295LL)
                            c->type = cpp_type_scalar(TY_U32);
                        else
                            c->type = cpp_type_scalar(TY_I64);
                    } else if (pt9.base != TY_VOID || pt9.struct_id >= 0 ||
                               pt9.ptr || pt9.ndims || pt9.is_nullptr_t) {
                        c->type = pt9;
                    } else {
                        c->type = cpp_type_scalar(TY_I64);
                    }
                }
                break;
            }
        }
        /* dependent qualified name: Param::member -> Concrete::member */
        const char *nm = c->name;
        if (nm[0] == ':' && nm[1] == ':') nm += 2;
        for (int i = 0; i < sb->tmpl->nparams; i++) {
            size_t pl = strlen(sb->tmpl->param_names[i]);
            if (!strncmp(nm, sb->tmpl->param_names[i], pl) && nm[pl] == ':' && nm[pl + 1] == ':') {
                if (sb->has_type[i] && sb->types[i].struct_id >= 0) {
                    char full[sizeof(c->name)];
                    cpp_member_name(TU, sb->types[i].struct_id, nm + pl + 2, full, sizeof(full), true);
                    cf_str_copy(c->name, sizeof(c->name), full);
                }
                break;
            }
        }
    }
    return c;
}

static CppStmt *clone_stmt(CppStmt *s, const Subst *sb) {
    if (!s) return NULL;
    CppStmt *c = cpp_alloc(sizeof(*c));
    *c = *s;
    c->expr = clone_expr(s->expr, sb);
    c->expr2 = clone_expr(s->expr2, sb);
    c->s1 = clone_stmt(s->s1, sb);
    c->s2 = clone_stmt(s->s2, sb);
    c->s3 = clone_stmt(s->s3, sb);
    if (s->nbody > 0) {
        c->body = cpp_alloc(sizeof(CppStmt *) * (size_t)s->nbody);
        for (int i = 0; i < s->nbody; i++) c->body[i] = clone_stmt(s->body[i], sb);
    }
    if (s->ndecls > 0) {
        c->decls = cpp_alloc(sizeof(CppDeclarator) * (size_t)s->ndecls);
        for (int i = 0; i < s->ndecls; i++) {
            c->decls[i] = s->decls[i];
            c->decls[i].type = type_has_unbound_param(&s->decls[i].type, sb)
                                   ? s->decls[i].type
                                   : subst_type(&s->decls[i].type, sb);
            c->decls[i].init = clone_expr(s->decls[i].init, sb);
            if (s->decls[i].nctor_args > 0) {
                c->decls[i].ctor_args = cpp_alloc(sizeof(CppExpr *) * (size_t)s->decls[i].nctor_args);
                for (int k = 0; k < s->decls[i].nctor_args; k++)
                    c->decls[i].ctor_args[k] = clone_expr(s->decls[i].ctor_args[k], sb);
            }
        }
    }
    return c;
}

static void subst_fill_defaults(const CppTemplate *tmpl, Subst *sb, int nargs_in) {
    for (int i = nargs_in; i < tmpl->nparams; i++) {
        if (tmpl->param_is_value[i] && sb->has_val[i]) continue;
        if (!tmpl->param_is_value[i] && sb->has_type[i]) continue;
        if (tmpl->param_is_value[i]) {
            if (tmpl->param_value_exprs[i] && eval_subst_expr(tmpl->param_value_exprs[i], sb, &sb->vals[i]))
                sb->has_val[i] = true;
            else if (tmpl->has_param_default[i])
                sb->has_val[i] = true; /* recorded literal in param_defaults via base */
        } else if (tmpl->has_param_default[i]) {
            sb->types[i] = subst_type(&tmpl->param_defaults[i], sb);
            sb->has_type[i] = true;
        }
    }
}

static void register_struct_ir_lower(CppStruct *s) {
    StructDef *def = &g_cf.structs[s->ir_id];
    def->size = s->size;
    def->align = s->align;
    def->num_fields = (uint16_t)s->nfields;
    def->defined = 1;
    def->is_union = s->is_union;
    def->fields = calloc(s->nfields ? (size_t)s->nfields : 1, sizeof(StructField));
    snprintf(def->name, sizeof(def->name), "%s", s->name);
    for (int i = 0; i < s->nfields; i++) {
        StructField *f = &def->fields[i];
        CppField *cf = &s->fields[i];
        f->name = (CfStr){cpp_strdup_range(cf->name, strlen(cf->name)), strlen(cf->name)};
        f->offset = cf->offset;
        f->alignment = cpp_type_align(&cf->type);
        f->type.base = cf->type.struct_id >= 0 && cf->type.ptr == 0 && cf->type.ndims == 0 &&
                               !cf->type.is_member_ptr
                           ? (uint16_t)(TY_STRUCT_BASE + TU->structs[cf->type.struct_id].ir_id)
                           : cf->type.base;
        if (cf->type.is_member_ptr) f->type.base = TY_I64;
        f->type.ptr_depth = (uint16_t)(cf->type.ptr + (cf->type.ndims > 0 ? 1 : 0));
        f->type.is_array = cf->type.ndims > 0;
        f->type.array_len = cf->type.ndims > 0 ? (uint32_t)cf->type.dims[0] : 0;
    }
}

static bool unify_pattern(const CppType *pat, const CppType *act, Subst *sb2,
                          const CppTemplate *spec_tmpl) {
    if (pat->ptr > 0 && act->ptr > 0) {
        CppType pp = *pat, ap = *act;
        pp.ptr--;
        ap.ptr--;
        pp.is_ref = 0;
        ap.is_ref = 0;
        return unify_pattern(&pp, &ap, sb2, spec_tmpl);
    }
    if (pat->is_ref && act->is_ref) {
        CppType pp = *pat, ap = *act;
        pp.is_ref = 0;
        pp.ref_kind = 0;
        ap.is_ref = 0;
        ap.ref_kind = 0;
        return unify_pattern(&pp, &ap, sb2, spec_tmpl);
    }
    if (pat->template_param >= 0) {
        int idx = pat->template_param;
        if (idx >= spec_tmpl->nparams || spec_tmpl->param_is_value[idx]) return false;
        if (pat->ptr > 0 || pat->is_ref) return false;
        if (pat->is_const && !act->is_const) return false;
        if (pat->is_volatile && !act->is_volatile) return false;
        if (sb2->has_type[idx]) return type_same_key(&sb2->types[idx], act);
        sb2->types[idx] = *act;
        sb2->has_type[idx] = true;
        return true;
    }
    if (pat->struct_id >= 0 && act->struct_id >= 0) {
        CppStruct *ps = &TU->structs[pat->struct_id];
        CppStruct *as = &TU->structs[act->struct_id];
        if (ps->tpl_template == -2) {
            int dtmpl = -1;
            for (int i = 0; i < TU->ntemplate; i++)
                if (TU->templates[i].is_class &&
                    TU->templates[i].proto_struct == ps->dep_proto) { dtmpl = i; break; }
            if (dtmpl < 0 || as->tpl_template != dtmpl) return false;
            for (int i = 0; i < ps->ndep; i++) {
                if (ps->dep_exprs[i]) {
                    CppExpr *ve = ps->dep_exprs[i];
                    if (ve->kind == CE_IDENT) {
                        int pidx = -1;
                        for (int pi = 0; pi < spec_tmpl->nparams; pi++)
                            if (!strcmp(spec_tmpl->param_names[pi], ve->name)) pidx = pi;
                        if (pidx < 0 || !spec_tmpl->param_is_value[pidx]) return false;
                        if (sb2->has_val[pidx]) {
                            if (sb2->vals[pidx] != as->tpl_vals[i]) return false;
                        } else {
                            sb2->vals[pidx] = as->tpl_vals[i];
                            sb2->has_val[pidx] = true;
                        }
                    } else {
                        int64_t vv;
                        if (!eval_subst_expr(ve, sb2, &vv) || vv != as->tpl_vals[i])
                            return false;
                    }
                } else if (!unify_pattern(&ps->tpl_args[i], &as->tpl_args[i], sb2, spec_tmpl)) {
                    return false;
                }
            }
            return true;
        }
        if (ps->tpl_template >= 0 && as->tpl_template == ps->tpl_template) {
            if (ps->ntpl_args != as->ntpl_args) return false;
            for (int i = 0; i < ps->ntpl_args; i++)
                if (!unify_pattern(&ps->tpl_args[i], &as->tpl_args[i], sb2, spec_tmpl))
                    return false;
            return true;
        }
        if ((ps->is_vector && as->is_vector) || (ps->is_deque && as->is_deque) || (ps->is_list && as->is_list) ||
            (ps->is_set && as->is_set) || (ps->is_map && as->is_map) ||
            (ps->is_forward_list && as->is_forward_list) ||
            (ps->is_initializer_list && as->is_initializer_list) ||
            (ps->is_array && as->is_array) || (ps->is_pair && as->is_pair)) {
            if (!unify_pattern(&ps->vec_elem, &as->vec_elem, sb2, spec_tmpl)) return false;
            if (ps->is_pair)
                return unify_pattern(&ps->vec_elem2, &as->vec_elem2, sb2, spec_tmpl);
            return true;
        }
        return pat->struct_id == act->struct_id;
    }
    return type_same_key(pat, act);
}

/* Resolve `name<args>` in an identifier expression to a variable-template
 * instantiation global (cloned per substitution, like static members).
 * Returns the global index or -1 when `e` is not a variable template use. */
static int instantiate_variable_template_expr(CppExpr *e) {
    if (!e) return -1;
    const char *nm = e->name;
    const char *last = nm;
    for (const char *q = nm; *q; q++)
        if (q[0] == ':' && q[1] == ':') last = q + 2;
    for (int ti = 0; ti < TU->ntemplate; ti++) {
        CppTemplate *tmpl = &TU->templates[ti];
        if (!tmpl->is_variable || strcmp(tmpl->name, last)) continue;
        if (tmpl->var_owner >= 0) {
            char want[768];
            cpp_member_name(TU, tmpl->var_owner, tmpl->name, want, sizeof(want), true);
            if (strcmp(want, nm)) {
                if (!ns_in_chain(cur_fn_ns, TU->structs[tmpl->var_owner].ns_id)) continue;
                cpp_member_name(TU, tmpl->var_owner, tmpl->name, want, sizeof(want), false);
                if (strcmp(want, nm)) continue;
            }
        } else if (strstr(nm, "::")) {
            char want[384];
            cpp_ns_name(TU, tmpl->ns_id, tmpl->name, want, sizeof(want));
            if (strcmp(want, nm)) continue;
        } else {
            if (!ns_in_chain(cur_fn_ns, tmpl->ns_id)) continue;
        }
        /* bind arguments (class-template owners: the first
         * member_param_base arguments belong to the enclosing class) */
        int vbase = tmpl->var_owner >= 0 ? tmpl->member_param_base : 0;
        CppTemplate synth;
        const CppTemplate *bind_tmpl = tmpl;
        if (vbase > 0) {
            const char *plast9 = NULL;
            for (const char *qq = nm; *qq; qq++)
                if (qq[0] == ':' && qq[1] == ':') plast9 = qq;
            char prefix9[384];
            int idx29 = -1;
            if (plast9) {
                size_t ppl = (size_t)(plast9 - nm);
                if (ppl < sizeof(prefix9)) {
                    memcpy(prefix9, nm, ppl);
                    prefix9[ppl] = '\0';
                    idx29 = cpp_find_class_template(prefix9);
                }
            }
            if (idx29 < 0) {
                /* the class template may be an enclosing struct
                 * (member of a nested class inside a class template) */
                for (int s9 = TU->structs[tmpl->var_owner].parent_struct; s9 >= 0 && idx29 < 0;
                     s9 = TU->structs[s9].parent_struct)
                    for (int ti9 = 0; ti9 < TU->ntemplate; ti9++)
                        if (TU->templates[ti9].is_class &&
                            TU->templates[ti9].proto_struct == s9) { idx29 = ti9; break; }
            }
            if (idx29 >= 0) {
                const CppTemplate *ct9 = &TU->templates[idx29];
                memset(&synth, 0, sizeof(synth));
                synth.nparams = vbase + tmpl->nparams;
                for (int pi9 = 0; pi9 < vbase && pi9 < ct9->nparams && pi9 < CPP_MAX_TPL_PARAMS; pi9++) {
                    synth.param_is_value[pi9] = ct9->param_is_value[pi9];
                    synth.param_is_tpl[pi9] = ct9->param_is_tpl[pi9];
                    synth.param_is_pack[pi9] = ct9->param_is_pack[pi9];
                    synth.param_defaults[pi9] = ct9->param_defaults[pi9];
                    synth.has_param_default[pi9] = ct9->has_param_default[pi9];
                    synth.param_value_exprs[pi9] = ct9->param_value_exprs[pi9];
                    snprintf(synth.param_names[pi9], sizeof(synth.param_names[0]), "%s", ct9->param_names[pi9]);
                }
                for (int pi9 = 0; pi9 < tmpl->nparams; pi9++) {
                    int gi9 = vbase + pi9;
                    if (gi9 >= CPP_MAX_TPL_PARAMS) break;
                    synth.param_is_value[gi9] = tmpl->param_is_value[pi9];
                    synth.param_is_tpl[gi9] = tmpl->param_is_tpl[pi9];
                    synth.param_is_pack[gi9] = tmpl->param_is_pack[pi9];
                    synth.param_defaults[gi9] = tmpl->param_defaults[pi9];
                    synth.has_param_default[gi9] = tmpl->has_param_default[pi9];
                    synth.param_value_exprs[gi9] = tmpl->param_value_exprs[pi9];
                    snprintf(synth.param_names[gi9], sizeof(synth.param_names[0]), "%s", tmpl->param_names[pi9]);
                }
                bind_tmpl = &synth;
            } else vbase = 0;
        }
        Subst sb;
        memset(&sb, 0, sizeof(sb));
        sb.tmpl = bind_tmpl;
        CppType packbuf[16];
        int64_t packvbuf[16];
        int packn = 0;
        bool pack_bound = false;
        for (int i = 0; i < e->ntpl && i < bind_tmpl->nparams; i++) {
            if (bind_tmpl->param_is_pack[i]) {
                /* collect the remaining use arguments as the pack */
                pack_bound = true;
                sb.pack_idx = i;
                bool pack_is_value9 = false;
                for (int ai = i; ai < e->ntpl && packn < 16; ai++) {
                    if (bind_tmpl->param_is_value[i]) {
                        int64_t vv = 0;
                        bool okv = true;
                        if (e->tpl_is_value && e->tpl_is_value[ai]) {
                            if (!e->tpl_exprs || !e->tpl_exprs[ai] ||
                                !const_eval_local(e->tpl_exprs[ai], &vv)) okv = false;
                        } else vv = e->tpl_vals ? e->tpl_vals[ai] : 0;
                        if (!okv) continue;
                        packbuf[packn] = cpp_type_scalar(TY_I64);
                        packvbuf[packn] = vv;
                        pack_is_value9 = true;
                    } else {
                        packbuf[packn] = e->tpl_args ? e->tpl_args[ai] : cpp_type_scalar(TY_VOID);
                        packvbuf[packn] = e->tpl_vals ? e->tpl_vals[ai] : 0;
                    }
                    packn++;
                }
                sb.pack_types = packbuf;
                sb.pack_vals = pack_is_value9 ? packvbuf : NULL;
                sb.pack_n = packn;
                if (bind_tmpl->param_is_value[i]) {
                    sb.vals[i] = packn ? packvbuf[0] : 0;
                    sb.has_val[i] = true;
                } else {
                    sb.types[i] = packn ? packbuf[0] : cpp_type_scalar(TY_VOID);
                    sb.has_type[i] = true;
                }
                break;
            }
            if (bind_tmpl->param_is_value[i]) {
                int64_t vv = 0;
                if (e->tpl_is_value && e->tpl_is_value[i]) {
                    if (!e->tpl_exprs || !e->tpl_exprs[i] ||
                        !const_eval_local(e->tpl_exprs[i], &vv))
                        continue;
                } else {
                    vv = e->tpl_vals ? e->tpl_vals[i] : 0;
                }
                sb.vals[i] = vv;
                sb.has_val[i] = true;
            } else {
                sb.types[i] = e->tpl_args ? e->tpl_args[i] : cpp_type_scalar(TY_VOID);
                sb.has_type[i] = true;
            }
        }
        if (!pack_bound) {
            /* empty pack: no use arguments reached the pack parameter */
            for (int i = 0; i < bind_tmpl->nparams; i++)
                if (bind_tmpl->param_is_pack[i]) {
                    pack_bound = true;
                    sb.pack_idx = i;
                    sb.pack_types = packbuf;
                    sb.pack_vals = NULL;
                    sb.pack_n = 0;
                    if (bind_tmpl->param_is_value[i]) { sb.vals[i] = 0; sb.has_val[i] = true; }
                    else { sb.types[i] = cpp_type_scalar(TY_VOID); sb.has_type[i] = true; }
                    break;
                }
        }
        subst_fill_defaults(bind_tmpl, &sb, e->ntpl);
        for (int i = 0; i < bind_tmpl->nparams; i++)
            if (!bind_tmpl->param_is_value[i] && !bind_tmpl->param_is_pack[i] && !sb.has_type[i])
                cpp_die(e->line, "cpp: missing template argument for '%s'", tmpl->name);
        int total_args9 = bind_tmpl->nparams + (pack_bound && packn > 0 ? packn - 1 : 0);
        /* dedup (prefer a global carrying an initializer: an explicit
         * specialization definition over a bare declaration) */
        int found_gi = -1;
        for (int gi = 0; gi < TU->nglobal; gi++) {
            CppGlobal *g = &TU->globals[gi];
            if (g->var_tmpl != ti || g->var_owner != tmpl->var_owner) continue;
            if (gi == tmpl->proto_global) continue;
            if (g->var_nargs != total_args9) continue;
            bool same = true;
            for (int i = 0; i < bind_tmpl->nparams; i++) {
                if (bind_tmpl->param_is_value[i]) {
                    if (g->var_vals[i] != sb.vals[i]) same = false;
                } else if (!type_same_key(&g->var_args[i], &sb.types[i])) {
                    same = false;
                }
            }
            if (same && pack_bound)
                for (int ai = 1; ai < packn; ai++) {
                    int idx9 = bind_tmpl->nparams + ai - 1;
                    if (bind_tmpl->param_is_value[sb.pack_idx]) {
                        if (g->var_vals[idx9] != packvbuf[ai]) same = false;
                    } else if (!type_same_key(&g->var_args[idx9], &packbuf[ai])) {
                        same = false;
                    }
                }
            if (same) {
                if (g->init) return gi;
                if (found_gi < 0) found_gi = gi;
            }
        }
        /* partial specializations: unify patterns against use args */
        for (int si9 = 0; si9 < tmpl->var_nspecs; si9++) {
            CppTemplate ssynth;
            memset(&ssynth, 0, sizeof(ssynth));
            ssynth.nparams = tmpl->spec_nparams[si9];
            for (int pi9 = 0; pi9 < ssynth.nparams && pi9 < 4; pi9++) {
                ssynth.param_is_value[pi9] = tmpl->spec_is_value[si9][pi9] ? 1 : 0;
                ssynth.param_defaults[pi9] = tmpl->var_spec_defaults[si9][pi9];
                ssynth.has_param_default[pi9] = tmpl->var_spec_hasdef[si9][pi9];
                snprintf(ssynth.param_names[pi9], sizeof(ssynth.param_names[0]), "%s",
                         tmpl->spec_param_names[si9][pi9]);
            }
            Subst ssb;
            memset(&ssb, 0, sizeof(ssb));
            ssb.tmpl = &ssynth;
            bool ok9 = true;
            bool class_spec9 = tmpl->var_spec_class_nargs[si9] > 0;
            if (class_spec9) {
                /* fixed enclosing-class arguments must match exactly */
                for (int ai = 0; ai < tmpl->var_spec_class_nargs[si9] && ok9; ai++) {
                    if (tmpl->var_spec_class_isval[si9][ai]) {
                        if (sb.vals[ai] != tmpl->var_spec_class_vals[si9][ai]) ok9 = false;
                    } else if (!type_same_key(&tmpl->var_spec_class_args[si9][ai], &sb.types[ai])) {
                        ok9 = false;
                    }
                }
                if (!ok9) continue;
            }
            for (int ai = 0; ai < tmpl->spec_npatterns[si9] && ok9; ai++) {
                int uidx = vbase + ai;
                if (uidx >= bind_tmpl->nparams) { ok9 = false; break; }
                if (tmpl->var_spec_pat_isval[si9][ai]) {
                    int64_t pv9;
                    CppExpr *pe9 = tmpl->var_spec_pat_exprs[si9][ai];
                    if (!pe9 || !eval_subst_expr(pe9, &ssb, &pv9) ||
                        pv9 != sb.vals[uidx]) ok9 = false;
                } else {
                    ok9 = unify_pattern(&tmpl->spec_patterns[si9][ai],
                                        &sb.types[uidx], &ssb, &ssynth);
                }
            }
            if (!ok9) continue;
            if (!class_spec9) {
                subst_fill_defaults(&ssynth, &ssb, 0);
                for (int pi9 = 0; pi9 < ssynth.nparams && ok9; pi9++) {
                    if (ssynth.param_is_value[pi9]) { if (!ssb.has_val[pi9]) ok9 = false; }
                    else if (!ssb.has_type[pi9]) ok9 = false;
                }
                if (!ok9) continue;
            }
            CppGlobal sproto9 = TU->globals[tmpl->spec_protos[si9]];
            if (TU->nglobal == TU->global_cap) {
                TU->global_cap = TU->global_cap ? TU->global_cap * 2 : 32;
                TU->globals = realloc(TU->globals, (size_t)TU->global_cap * sizeof(CppGlobal));
            }
            int ngi9 = TU->nglobal++;
            CppGlobal *ng9 = &TU->globals[ngi9];
            *ng9 = sproto9;
            ng9->type = subst_type(&sproto9.type, class_spec9 ? &sb : &ssb);
            ng9->init = clone_expr(sproto9.init, class_spec9 ? &sb : &ssb);
            ng9->var_tmpl = ti;
            ng9->var_owner = tmpl->var_owner;
            ng9->var_nargs = bind_tmpl->nparams;
            for (int i = 0; i < bind_tmpl->nparams && i < 8; i++) {
                ng9->var_args[i] = sb.types[i];
                ng9->var_vals[i] = sb.vals[i];
            }
            {
                char key[512];
                snprintf(key, sizeof(key), "%s", "__cf_vartpl");
                for (int i = 0; i < bind_tmpl->nparams; i++) {
                    char one[256];
                    if (bind_tmpl->param_is_value[i]) snprintf(one, sizeof(one), "%lld", (long long)sb.vals[i]);
                    else type_key_rec(&sb.types[i], one, sizeof(one), 0);
                    strncat(key, "_", sizeof(key) - strlen(key) - 1);
                    strncat(key, one, sizeof(key) - strlen(key) - 1);
                }
                ng9->mangled[0] = '\0';
                snprintf(ng9->mangled, sizeof(ng9->mangled), "%s_%d_%s", key, tmpl->var_owner, ng9->name);
            }
            ng9->dyn_init = global_dyn_init(ng9);
            ng9->off = alloc_global_storage(ng9->mangled, &ng9->type,
                                            ng9->dyn_init ? NULL : ng9->init, 0, false);
            ng9->allocated = true;
            ng9->size = cpp_type_size(&ng9->type);
            return ngi9;
        }
        if (found_gi >= 0) return found_gi;
        CppGlobal proto = TU->globals[tmpl->proto_global];
        if (TU->nglobal == TU->global_cap) {
            TU->global_cap = TU->global_cap ? TU->global_cap * 2 : 32;
            TU->globals = realloc(TU->globals, (size_t)TU->global_cap * sizeof(CppGlobal));
        }
        int ngi = TU->nglobal++;
        CppGlobal *ng = &TU->globals[ngi];
        *ng = proto;
        ng->type = subst_type(&proto.type, &sb);
        ng->init = clone_expr(proto.init, &sb);
        ng->var_tmpl = ti;
        ng->var_owner = tmpl->var_owner;
        ng->var_nargs = total_args9;
        for (int i = 0; i < bind_tmpl->nparams && i < 8; i++) {
            ng->var_args[i] = sb.types[i];
            ng->var_vals[i] = sb.vals[i];
        }
        if (pack_bound)
            for (int ai = 1; ai < packn && bind_tmpl->nparams + ai - 1 < 8; ai++) {
                ng->var_args[bind_tmpl->nparams + ai - 1] = packbuf[ai];
                ng->var_vals[bind_tmpl->nparams + ai - 1] = packvbuf[ai];
            }
        {
            char key[512];
            snprintf(key, sizeof(key), "%s", "__cf_vartpl");
            for (int i = 0; i < bind_tmpl->nparams; i++) {
                char one[256];
                if (bind_tmpl->param_is_value[i]) snprintf(one, sizeof(one), "%lld", (long long)sb.vals[i]);
                else type_key_rec(&sb.types[i], one, sizeof(one), 0);
                strncat(key, "_", sizeof(key) - strlen(key) - 1);
                strncat(key, one, sizeof(key) - strlen(key) - 1);
            }
            ng->mangled[0] = '\0';
            snprintf(ng->mangled, sizeof(ng->mangled), "%s_%d_%s", key, tmpl->var_owner, ng->name);
        }
        ng->dyn_init = global_dyn_init(ng);
        ng->off = alloc_global_storage(ng->mangled, &ng->type,
                                       ng->dyn_init ? NULL : ng->init, 0, false);
        ng->allocated = true;
        ng->size = cpp_type_size(&ng->type);
        return ngi;
    }
    return -1;
}

int cpp_instantiate_class_template(int tmpl_idx, CppType *args, int64_t *vals, int nargs) {
    const CppTemplate *tmpl = &TU->templates[tmpl_idx];
    Subst sb;
    memset(&sb, 0, sizeof(sb));
    sb.tmpl = tmpl;
    for (int i = 0; i < nargs && i < tmpl->nparams; i++) {
        if (tmpl->param_is_value[i]) {
            sb.vals[i] = vals ? vals[i] : 0;
            sb.has_val[i] = true;
            if (args) { sb.types[i] = args[i]; sb.has_type[i] = true; }
        } else {
            /* callers pass nparams-sized arrays with zero-filled slots
             * for parameters they did not bind; a memset-zero CppType
             * (template_param==0) is never a concrete bound type */
            const CppType *at9 = &args[i];
            bool zeroed9 = at9->base == TY_VOID && at9->struct_id == 0 &&
                           at9->template_param == 0 && at9->ptr == 0 &&
                           at9->ndims == 0 && !at9->is_ref && !at9->is_auto &&
                           !at9->dt_expr && at9->fn_sig == 0 && !at9->is_member_ptr;
            if (!zeroed9) {
                sb.types[i] = args[i];
                sb.has_type[i] = true;
            }
        }
    }
    subst_fill_defaults(tmpl, &sb, 0);
    for (int i = 0; i < tmpl->nparams; i++)
        if (!tmpl->param_is_value[i] && !tmpl->param_is_pack[i] && !sb.has_type[i]) {
            cpp_die(0, "cpp: missing template argument for '%s'", tmpl->name);
        }
    /* dedup */
    for (int i = 0; i < TU->nstruct; i++) {
        CppStruct *s = &TU->structs[i];
        if (s->tpl_template != tmpl_idx || s->ntpl_args != tmpl->nparams) continue;
        if (s->from_incomplete_proto) {
            bool complete_now9 = false;
            if (tmpl->proto_struct >= 0 &&
                (TU->structs[tmpl->proto_struct].nfields > 0 ||
                 TU->structs[tmpl->proto_struct].nmethods > 0))
                complete_now9 = true;
            for (int si9 = 0; si9 < tmpl->nspecs && !complete_now9; si9++)
                if (tmpl->spec_protos[si9] >= 0 &&
                    (TU->structs[tmpl->spec_protos[si9]].nfields > 0 ||
                     TU->structs[tmpl->spec_protos[si9]].nmethods > 0))
                    complete_now9 = true;
            if (complete_now9) continue;
        }
        bool same = true;
        for (int k = 0; k < tmpl->nparams; k++) {
            if (tmpl->param_is_value[k]) {
                if (s->tpl_vals[k] != sb.vals[k]) same = false;
            } else if (!type_same_key(&s->tpl_args[k], &sb.types[k])) {
                same = false;
            }
        }
        if (same) return i;
    }
    /* partial/explicit specialization selection */
    int use_proto = tmpl->proto_struct;
    CppTemplate spec_tmpl;
    Subst sb_use = sb;
    bool have_spec_tmpl = false;
    for (int si = 0; si < tmpl->nspecs; si++) {
        if (tmpl->spec_npatterns[si] != tmpl->nparams) continue;
        memset(&spec_tmpl, 0, sizeof(spec_tmpl));
        snprintf(spec_tmpl.name, sizeof(spec_tmpl.name), "%s", tmpl->name);
        spec_tmpl.is_class = true;
        spec_tmpl.nparams = tmpl->spec_nparams[si];
        for (int pi = 0; pi < spec_tmpl.nparams && pi < 4; pi++) {
            spec_tmpl.param_is_value[pi] = tmpl->spec_is_value[si][pi];
            snprintf(spec_tmpl.param_names[pi], sizeof(spec_tmpl.param_names[0]),
                     "%s", tmpl->spec_param_names[si][pi]);
        }
        Subst sb2;
        memset(&sb2, 0, sizeof(sb2));
        sb2.tmpl = &spec_tmpl;
        bool ok = true;
        for (int pi = 0; pi < tmpl->nparams && ok; pi++) {
            if (tmpl->param_is_value[pi]) {
                ok = false; /* value patterns unsupported */
                break;
            }
            ok = unify_pattern(&tmpl->spec_patterns[si][pi], &args[pi], &sb2, &spec_tmpl);
        }
        if (!ok) continue;
        for (int pi = 0; pi < spec_tmpl.nparams; pi++)
            if (!spec_tmpl.param_is_value[pi] && !sb2.has_type[pi]) ok = false;
        if (!ok) continue;
        use_proto = tmpl->spec_protos[si];
        sb_use = sb2;
        have_spec_tmpl = true;
        break;
    }
    (void)have_spec_tmpl;
    /* snapshot prototype (TU arrays may realloc during instantiation) */
    CppStruct proto = TU->structs[use_proto];
    int proto_method_ids[64];
    int nproto_methods = proto.nmethods;
    for (int i = 0; i < nproto_methods; i++) proto_method_ids[i] = proto.method_ids[i];
    /* append new struct */
    if (TU->nstruct == TU->struct_cap) {
        TU->struct_cap = TU->struct_cap ? TU->struct_cap * 2 : 32;
        TU->structs = realloc(TU->structs, (size_t)TU->struct_cap * sizeof(CppStruct));
    }
    int new_id = TU->nstruct++;
    CppStruct *ns = &TU->structs[new_id];
    memset(ns, 0, sizeof(*ns));
    {
        char key[512] = "";
        for (int i = 0; i < tmpl->nparams; i++) {
            char one[256] = "";
            if (tmpl->param_is_value[i]) snprintf(one, sizeof(one), "%lld", (long long)sb.vals[i]);
            else type_key_rec(&sb.types[i], one, sizeof(one), 0);
            if (i) strncat(key, ",", sizeof(key) - strlen(key) - 1);
            strncat(key, one, sizeof(key) - strlen(key) - 1);
        }
        snprintf(ns->name, sizeof(ns->name), "%s<%s>", tmpl->name, key);
    }
    ns->vtable_off = -1;
    ns->vtable_gv = -1;
    ns->dtor_fn = -1; /* memset-to-zero would fake a destructor at fn 0 */
    ns->dep_proto = -1;
    ns->dep_tmpl_param = -1;
    ns->parent_struct = proto.parent_struct;
    ns->ns_id = proto.ns_id;
    ns->is_union = proto.is_union;
    ns->is_class = proto.is_class;
    ns->has_virtual = proto.has_virtual;
    ns->tpl_template = tmpl_idx;
    /* instantiation with unbound (dependent) arguments: a placeholder
     * instance whose clones must never be lowered concretely */
    for (int i = 0; i < tmpl->nparams; i++)
        if (!tmpl->param_is_value[i] && sb.has_type[i] &&
            (sb.types[i].template_param >= 0 || sb.types[i].dt_expr))
            ns->is_tpl_prototype = true;
    if (proto.nfields == 0 && proto.nmethods == 0)
        ns->from_incomplete_proto = true;
    ns->ntpl_args = tmpl->nparams;
    for (int i = 0; i < tmpl->nparams && i < 16; i++) {
        ns->tpl_args[i] = sb.types[i];
        ns->tpl_vals[i] = sb.vals[i];
    }
    ns->ir_id = (int)g_cf.struct_count++;
    if (ns->ir_id >= MAX_STRUCTS) cpp_die(0, "cpp: too many structs");
    StructDef *def = &g_cf.structs[ns->ir_id];
    memset(def, 0, sizeof(*def));
    snprintf(def->name, sizeof(def->name), "%s", ns->name);
    /* fields with layout */
    ns->align = 1;
    ns->size = 0;
    ns->nfields = 0;
    for (int i = 0; i < proto.nfields; i++) {
        CppField *pf = &proto.fields[i];
        CppField local_f;
        memset(&local_f, 0, sizeof(local_f));
        snprintf(local_f.name, sizeof(local_f.name), "%s", pf->name);
        local_f.type = subst_type(&pf->type, &sb_use);
        local_f.def_init = pf->def_init;
        ns = &TU->structs[new_id];
        CppField *f = &ns->fields[ns->nfields++];
        *f = local_f;
        f->access = pf->access;
        f->inherited = pf->inherited;
        f->size = cpp_type_size(&f->type);
        uint32_t al = cpp_type_align(&f->type);
        if (!ns->is_union) {
            ns->size = (ns->size + al - 1) & ~(al - 1);
            f->offset = ns->size;
            ns->size += f->size;
        } else {
            f->offset = 0;
            if (f->size > ns->size) ns->size = f->size;
        }
        if (al > ns->align) ns->align = al;
    }
    /* bases (offsets recomputed from substituted base sizes) */
    ns = &TU->structs[new_id];
    ns->nbases = 0;
    {
        uint32_t running = 0;
        for (int i = 0; i < proto.nbases; i++) {
            CppType bt = cpp_type_scalar(TY_VOID);
            bt.struct_id = proto.bases[i].struct_id;
            CppType mapped = subst_type(&bt, &sb_use);
            ns = &TU->structs[new_id];
            if (ns->nbases < 16) {
                CppBase *b = &ns->bases[ns->nbases++];
                CppStruct *bs = &TU->structs[mapped.struct_id];
                b->struct_id = mapped.struct_id;
                b->access = proto.bases[i].access;
                b->is_virtual = proto.bases[i].is_virtual;
                uint32_t bal = bs->align ? bs->align : 1;
                running = ns->is_union ? 0 : (running + bal - 1) & ~(bal - 1);
                b->offset = running;
                running += bs->size;
                (void)proto;
            }
        }
    }
    ns = &TU->structs[new_id];
    register_struct_ir_lower(ns);
    /* methods: clone each prototype method */
    for (int mi = 0; mi < nproto_methods; mi++) {
        CppFunction proto_fn = TU->fns[proto_method_ids[mi]];
        if (TU->nfn == TU->fn_cap) {
            TU->fn_cap = TU->fn_cap ? TU->fn_cap * 2 : 32;
            TU->fns = realloc(TU->fns, (size_t)TU->fn_cap * sizeof(CppFunction));
        }
        int new_fn_idx = TU->nfn++;
        CppFunction *nf = &TU->fns[new_fn_idx];
        *nf = proto_fn;
        nf->core = -1;
        nf->extern_id = -1;
        nf->is_tpl_prototype = false;
        nf->tpl_template = tmpl_idx;
        nf->ntpl_args = tmpl->nparams;
        for (int i = 0; i < tmpl->nparams && i < 8; i++) {
            nf->tpl_args[i] = sb.types[i];
            nf->tpl_vals[i] = sb.vals[i];
        }
        nf->ret = subst_type(&proto_fn.ret, &sb_use);
        for (int pi = 0; pi < proto_fn.nparams; pi++) {
            nf->params[pi].type = subst_type(&proto_fn.params[pi].type, &sb_use);
            nf->params[pi].deflt = clone_expr(proto_fn.params[pi].deflt, &sb_use);
        }
        /* this parameter must point at the new struct */
        if (nf->nparams > 0) {
            nf->params[0].type = cpp_type_scalar(TY_VOID);
            nf->params[0].type.struct_id = new_id;
            nf->params[0].type.ptr = 1;
        }
        nf->this_struct = new_id;
        nf->body = clone_stmt(proto_fn.body, &sb_use);
        nf = &TU->fns[new_fn_idx];
        for (int ci = 0; ci < proto_fn.nctor_inits; ci++) {
            nf->ctor_inits[ci] = proto_fn.ctor_inits[ci];
            nf->ctor_inits[ci].expr = clone_expr(proto_fn.ctor_inits[ci].expr, &sb_use);
            if (proto_fn.ctor_inits[ci].nargs > 0) {
                nf->ctor_inits[ci].args = cpp_alloc(sizeof(CppExpr *) * (size_t)proto_fn.ctor_inits[ci].nargs);
                for (int k = 0; k < proto_fn.ctor_inits[ci].nargs; k++)
                    nf->ctor_inits[ci].args[k] = clone_expr(proto_fn.ctor_inits[ci].args[k], &sb_use);
            }
        }
        cpp_ns_name(TU, TU->structs[new_id].ns_id, TU->structs[new_id].name, nf->ns, sizeof(nf->ns));
        cpp_mangle_function(nf, nf->mangled, sizeof(nf->mangled));
        register_function_core(&TU->fns[new_fn_idx]);
        TU->structs[new_id].method_ids[TU->structs[new_id].nmethods++] = new_fn_idx;
        if (nf->name[0] == '~') TU->structs[new_id].dtor_fn = new_fn_idx;
    }
    /* clone member template registrations for this instantiation */
    {
        int nt0 = TU->ntemplate;
        for (int ti = 0; ti < nt0; ti++) {
            if (TU->templates[ti].member_of != use_proto) continue;
            CppTemplate entry0 = TU->templates[ti];
            CppFunction proto_fn = entry0.proto_fn;
            CppFunction cloned = proto_fn;
            cloned.ret = type_has_unbound_param(&proto_fn.ret, &sb_use)
                             ? proto_fn.ret
                             : subst_type(&proto_fn.ret, &sb_use);
            for (int pi = 0; pi < proto_fn.nparams; pi++) {
                cloned.params[pi].type = type_has_unbound_param(&proto_fn.params[pi].type, &sb_use)
                                             ? proto_fn.params[pi].type
                                             : subst_type(&proto_fn.params[pi].type, &sb_use);
                cloned.params[pi].deflt = clone_expr(proto_fn.params[pi].deflt, &sb_use);
            }
            if (cloned.nparams > 0 && !proto_fn.is_static_member) {
                cloned.params[0].type = cpp_type_scalar(TY_VOID);
                cloned.params[0].type.struct_id = new_id;
                cloned.params[0].type.ptr = 1;
            }
            cloned.this_struct = new_id;
            cloned.body = clone_stmt(proto_fn.body, &sb_use);
            for (int ci = 0; ci < proto_fn.nctor_inits; ci++) {
                cloned.ctor_inits[ci] = proto_fn.ctor_inits[ci];
                cloned.ctor_inits[ci].expr = clone_expr(proto_fn.ctor_inits[ci].expr, &sb_use);
                if (proto_fn.ctor_inits[ci].nargs > 0) {
                    cloned.ctor_inits[ci].args = cpp_alloc(sizeof(CppExpr *) *
                                                            (size_t)proto_fn.ctor_inits[ci].nargs);
                    for (int k = 0; k < proto_fn.ctor_inits[ci].nargs; k++)
                        cloned.ctor_inits[ci].args[k] =
                            clone_expr(proto_fn.ctor_inits[ci].args[k], &sb_use);
                }
            }
            if (TU->ntemplate == TU->template_cap) {
                TU->template_cap = TU->template_cap ? TU->template_cap * 2 : 16;
                TU->templates = realloc(TU->templates, (size_t)TU->template_cap * sizeof(CppTemplate));
            }
            CppTemplate *ne = &TU->templates[TU->ntemplate++];
            *ne = entry0;
            ne->member_of = new_id;
            ne->proto_fn = cloned;
        }
    }
    /* clone static data members for this instantiation */
    {
        int ng0 = TU->nglobal;
        for (int gi = 0; gi < ng0; gi++) {
            CppGlobal proto_g = TU->globals[gi];
            if (proto_g.struct_id != use_proto) continue;
            /* variable-template prototypes are instantiated with their
             * member arguments separately, not cloned per class args */
            if (proto_g.var_tmpl >= 0 && proto_g.var_nargs < 0) continue;
            if (TU->nglobal == TU->global_cap) {
                TU->global_cap = TU->global_cap ? TU->global_cap * 2 : 32;
                TU->globals = realloc(TU->globals, (size_t)TU->global_cap * sizeof(CppGlobal));
            }
            int ngi = TU->nglobal++;
            CppGlobal *ng = &TU->globals[ngi];
            *ng = proto_g;
            ng->struct_id = new_id;
            ng->type = subst_type(&proto_g.type, &sb_use);
            ng->init = clone_expr(proto_g.init, &sb_use);
            ng->ctor_args = NULL;
            ng->nctor_args = -1;
            cpp_ns_name(TU, TU->structs[new_id].ns_id, TU->structs[new_id].name, ng->ns, sizeof(ng->ns));
            char mangled[1024];
            cpp_mangle_global(ng, mangled, sizeof(mangled));
            snprintf(ng->mangled, sizeof(ng->mangled), "%s", mangled);
            bool exported2 = !ng->is_static &&
                !(ng->ns_id > 0 && TU->namespaces[ng->ns_id].is_anonymous);
            ng->dyn_init = global_dyn_init(ng);
            ng->off = alloc_global_storage(mangled, &ng->type,
                                           ng->dyn_init ? NULL : ng->init, 0, exported2);
            ng->allocated = true;
            ng->size = cpp_type_size(&ng->type);
            if (core) {
                char full[384];
                cpp_qualify(full, sizeof(full), ng->ns, ng->name);
                CppVar *v = var_push(full, ng->type);
                v->is_global = true;
                v->goff = ng->off;
                int64_t cv2;
                if (ng->init && ng->type.ptr == 0 && ng->type.ndims == 0 &&
                    ng->type.struct_id < 0 && cpp_const_eval_expr(ng->init, &cv2)) {
                    v->const_known = true;
                    v->const_value = cv2;
                }
            }
        }
    }
    return new_id;
}

int cpp_instantiate_function_template_ex(int tmpl_idx, CppType *args, int64_t *vals, int nargs,
                                         CppType *pack_types, int pack_idx, int pack_n,
                                         const char *pack_fn_name) {
    const CppTemplate *tmpl = &TU->templates[tmpl_idx];
    Subst sb;
    memset(&sb, 0, sizeof(sb));
    sb.tmpl = tmpl;
    if (pack_types && pack_idx >= 0) {
        sb.pack_types = pack_types;
        sb.pack_n = pack_n;
        sb.pack_idx = pack_idx;
        snprintf(sb.pack_fn_name, sizeof(sb.pack_fn_name), "%s", pack_fn_name ? pack_fn_name : "");
    }
    for (int i = 0; i < nargs && i < tmpl->nparams; i++) {
        if (tmpl->param_is_value[i]) {
            sb.vals[i] = vals ? vals[i] : 0;
            sb.has_val[i] = true;
            if (args) { sb.types[i] = args[i]; sb.has_type[i] = true; }
        } else {
            /* callers pass nparams-sized arrays with zero-filled slots
             * for parameters they did not bind; a memset-zero CppType
             * (template_param==0) is never a concrete bound type */
            const CppType *at9 = &args[i];
            bool zeroed9 = at9->base == TY_VOID && at9->struct_id == 0 &&
                           at9->template_param == 0 && at9->ptr == 0 &&
                           at9->ndims == 0 && !at9->is_ref && !at9->is_auto &&
                           !at9->dt_expr && at9->fn_sig == 0 && !at9->is_member_ptr;
            if (!zeroed9) {
                sb.types[i] = args[i];
                sb.has_type[i] = true;
            }
        }
    }
    subst_fill_defaults(tmpl, &sb, 0);
    for (int i = 0; i < tmpl->nparams; i++)
        if (!tmpl->param_is_value[i] && !tmpl->param_is_pack[i] && !sb.has_type[i])
            cpp_die(0, "cpp: missing template argument for '%s'", tmpl->name);
    /* dedup among concrete instantiations */
    {
        int expect_ntpl = tmpl->nparams + (pack_types && pack_n > 1 ? pack_n - 1 : 0);
        for (int i = 0; i < TU->nfn; i++) {
            CppFunction *f = &TU->fns[i];
            if (f->tpl_template != tmpl_idx || f->is_tpl_prototype) continue;
            if (f->ntpl_args != expect_ntpl) continue;
            bool same = true;
            for (int k = 0; k < tmpl->nparams; k++) {
                if (tmpl->param_is_value[k]) {
                    if (f->tpl_vals[k] != sb.vals[k]) same = false;
                } else if (!type_same_key(&f->tpl_args[k], &sb.types[k])) same = false;
            }
            if (same && pack_types && pack_n > 1)
                for (int j9 = 1; j9 < pack_n; j9++) {
                    int slot9 = tmpl->nparams + j9 - 1;
                    if (slot9 >= 16 || !type_same_key(&f->tpl_args[slot9], &pack_types[j9]))
                        same = false;
                }
            if (same) return i;
        }
    }
    CppFunction proto_fn = tmpl->proto_fn;
    if (TU->nfn == TU->fn_cap) {
        TU->fn_cap = TU->fn_cap ? TU->fn_cap * 2 : 32;
        TU->fns = realloc(TU->fns, (size_t)TU->fn_cap * sizeof(CppFunction));
    }
    int new_idx = TU->nfn++;
    CppFunction *nf = &TU->fns[new_idx];
    *nf = proto_fn;
    nf->core = -1;
    nf->extern_id = -1;
    nf->is_tpl_prototype = false;
    nf->tpl_template = tmpl_idx;
    nf->ntpl_args = tmpl->nparams + (pack_types && pack_n > 1 ? pack_n - 1 : 0);
    for (int i = 0; i < tmpl->nparams && i < 16; i++) {
        nf->tpl_args[i] = sb.types[i];
        nf->tpl_vals[i] = sb.vals[i];
    }
    if (pack_types && pack_n > 1)
        for (int j9 = 1; j9 < pack_n; j9++) {
            int slot9 = tmpl->nparams + j9 - 1;
            if (slot9 < 16) nf->tpl_args[slot9] = pack_types[j9];
        }
    nf->ret = subst_type(&proto_fn.ret, &sb);
    if (pack_types && pack_idx >= 0) {
        int out9 = 0;
        nf->variadic = false;
        for (int pi = 0; pi < proto_fn.nparams; pi++) {
            CppParam *pp9 = &proto_fn.params[pi];
            if (pp9->type.template_param == pack_idx &&
                !strcmp(pp9->name, sb.pack_fn_name)) {
                for (int pj9 = 0; pj9 < pack_n; pj9++) {
                    Subst tb9 = sb;
                    tb9.types[pack_idx] = pack_types[pj9];
                    tb9.has_type[pack_idx] = true;
                    nf->params[out9].type = subst_type(&pp9->type, &tb9);
                    if (pj9 == 0)
                        snprintf(nf->params[out9].name, sizeof(nf->params[out9].name), "%s", pp9->name);
                    else
                        snprintf(nf->params[out9].name, sizeof(nf->params[out9].name), "%s__pack_%d", pp9->name, pj9);
                    nf->params[out9].deflt = NULL;
                    out9++;
                }
            } else {
                nf->params[out9].type = subst_type(&pp9->type, &sb);
                snprintf(nf->params[out9].name, sizeof(nf->params[out9].name), "%s", pp9->name);
                nf->params[out9].deflt = clone_expr(pp9->deflt, &sb);
                out9++;
            }
        }
        nf->nparams = out9;
    } else {
        for (int pi = 0; pi < proto_fn.nparams; pi++) {
            nf->params[pi].type = subst_type(&proto_fn.params[pi].type, &sb);
            nf->params[pi].deflt = clone_expr(proto_fn.params[pi].deflt, &sb);
        }
    }
    nf->body = clone_stmt(proto_fn.body, &sb);
    nf = &TU->fns[new_idx];
    cpp_mangle_function(nf, nf->mangled, sizeof(nf->mangled));
    register_function_core(nf);
    return new_idx;
}



int cpp_instantiate_function_template(int tmpl_idx, CppType *args, int64_t *vals, int nargs) {
    return cpp_instantiate_function_template_ex(tmpl_idx, args, vals, nargs, NULL, -1, -1, NULL);
}

/* ---- function-template call support ---- */
static bool bind_tpl_pattern(const CppType *pattern, const CppType *actual,
                             CppType *bound, bool *has, const CppTemplate *tmpl);
static bool bind_tpl_pattern_v(const CppType *pattern, const CppType *actual,
                               CppType *bound, bool *has, const CppTemplate *tmpl,
                               int64_t *bvals, bool *bound_val) {
    if (pattern->template_param >= 0) {
        int idx = pattern->template_param;
        if (idx >= tmpl->nparams || tmpl->param_is_value[idx]) return false;
        if (pattern->dt_expr && pattern->dt_expr->kind == CE_MEMBER) {
            /* dependent member type Param::member: verify against the
             * already-bound base, or defer to other parameters */
            if (!has[idx]) return true;
            CppType want;
            if (!dep_member_resolve(bound[idx], pattern->dt_expr, &want)) return false;
            CppType awant = *actual;
            awant.ptr -= pattern->ptr;
            if (pattern->is_ref && awant.is_ref) { awant.is_ref = 0; awant.ref_kind = 0; }
            /* the dependent type is a non-deduced context: arguments only
             * need to be convertible to it (literals are I64 here) */
            return arg_type_score(&want, &awant) < 100;
        }
        {
            CppType actual2 = *actual;
            if (pattern->ndims > 0 && actual->ndims > 0) {
                if (pattern->size_expr && pattern->size_expr->kind == CE_IDENT && bvals) {
                    for (int pi2 = 0; pi2 < tmpl->nparams; pi2++) {
                        if (tmpl->param_is_value[pi2] &&
                            !strcmp(tmpl->param_names[pi2], pattern->size_expr->name)) {
                            if (bound_val[pi2] && bvals[pi2] != actual->dims[0]) return false;
                            bvals[pi2] = actual->dims[0];
                            bound_val[pi2] = true;
                        }
                    }
                }
                int strip = pattern->ndims < actual->ndims ? pattern->ndims : actual->ndims;
                actual2.ndims -= strip;
                for (int di = 0; di < actual2.ndims; di++)
                    actual2.dims[di] = actual->dims[di + strip];
                if (actual2.ndims == 0) actual2.dims[0] = 0;
            }
            if (pattern->ndims == 0 && !pattern->is_ref && actual2.ndims > 0 &&
                actual2.struct_id < 0) {
                /* by-value parameter: array argument decays to pointer */
                actual2.ndims = 0;
                actual2.dims[0] = 0;
                actual2.ptr++;
                actual2.is_decayed = 1;
            }
            if (has[idx] && arg_type_score(&bound[idx], &actual2) >= 100) return false;
            bound[idx] = actual2;
            has[idx] = true;
            return true;
        }
    }
    if (pattern->ptr > 0 && actual->ptr > 0) {
        CppType pp = *pattern;
        CppType ap = *actual;
        pp.ptr--;
        ap.ptr--;
        pp.is_ref = 0;
        ap.is_ref = 0;
        return bind_tpl_pattern_v(&pp, &ap, bound, has, tmpl, bvals, bound_val);
    }
    if (pattern->struct_id >= 0 && actual->struct_id >= 0) {
        CppStruct *ps = &TU->structs[pattern->struct_id];
        CppStruct *as = &TU->structs[actual->struct_id];
        if ((ps->is_vector && as->is_vector) || (ps->is_reviter && as->is_reviter) ||
            (ps->is_array && as->is_array) ||
            (ps->is_initializer_list && as->is_initializer_list) ||
            (ps->is_list && as->is_list) || (ps->is_set && as->is_set) ||
            (ps->is_forward_list && as->is_forward_list)) {
            return bind_tpl_pattern_v(&ps->vec_elem, &as->vec_elem, bound, has, tmpl, bvals, bound_val);
        }
        if (ps->is_map && as->is_map) {
            return bind_tpl_pattern_v(&ps->vec_elem, &as->vec_elem, bound, has, tmpl, bvals, bound_val);
        }
        if (ps->tpl_template == -2) {
            /* dependent instantiation pattern (Box<T> in a template
             * signature): match against the actual instantiation's
             * template and bind its arguments */
            int dtmpl = -1;
            for (int i = 0; i < TU->ntemplate; i++)
                if (TU->templates[i].is_class &&
                    TU->templates[i].proto_struct == ps->dep_proto) { dtmpl = i; break; }
            if (dtmpl < 0 || as->tpl_template != dtmpl) return false;
            for (int i = 0; i < ps->ndep; i++) {
                if (ps->dep_exprs[i]) {
                    CppExpr *ve = ps->dep_exprs[i];
                    if (ve->kind == CE_IDENT && bvals && bound_val) {
                        int pidx = -1;
                        for (int pi = 0; pi < tmpl->nparams; pi++)
                            if (!strcmp(tmpl->param_names[pi], ve->name)) pidx = pi;
                        if (pidx < 0 || !tmpl->param_is_value[pidx]) return false;
                        if (bound_val[pidx]) {
                            if (bvals[pidx] != as->tpl_vals[i]) return false;
                        } else {
                            bvals[pidx] = as->tpl_vals[i];
                            bound_val[pidx] = true;
                        }
                    } else {
                        return false;
                    }
                } else if (!bind_tpl_pattern_v(&ps->tpl_args[i], &as->tpl_args[i],
                                               bound, has, tmpl, bvals, bound_val)) {
                    return false;
                }
            }
            return true;
        }
        if (ps->tpl_template >= 0 && as->tpl_template == ps->tpl_template) {
            for (int i = 0; i < ps->ntpl_args; i++) {
                CppType *pa = &ps->tpl_args[i];
                CppType *aa = &as->tpl_args[i];
                if (pa->template_param >= 0) {
                    if (!bind_tpl_pattern_v(pa, aa, bound, has, tmpl, bvals, bound_val)) return false;
                }
            }
            return true;
        }
        return pattern->struct_id == actual->struct_id;
    }
    if (pattern->struct_id < 0 && actual->struct_id < 0)
        return arg_type_score(pattern, actual) < 100;
    return type_same_key(pattern, actual);
}



static bool bind_tpl_pattern(const CppType *pattern, const CppType *actual,
                             CppType *bound, bool *has, const CppTemplate *tmpl) {
    return bind_tpl_pattern_v(pattern, actual, bound, has, tmpl, NULL, NULL);
}

/* Default-construct bases and members that have no explicit initializer. */
/* apply a default member initializer at addr (storage already zeroed
 * by the caller where applicable) */
static void apply_default_init(uint16_t addr, const CppType *type, CppExpr *init, int line) {
    if (!init) return;
    if (type->is_ref) {
        CppValue lv = lower_lvalue(init);
        CppType pt9 = *type;
        pt9.is_ref = 0;
        pt9.ref_kind = 0;
        pt9.ptr++;
        if (pt9.ndims) { pt9.ndims = 0; pt9.dims[0] = 0; }
        store_at(addr, &pt9, 0, lv.addr);
        return;
    }
    if (type->struct_id >= 0 && type->ptr == 0 && type->ndims == 0) {
        CppStruct *fs = &TU->structs[type->struct_id];
        if (fs->is_string) {
            cur_core_uses_vector = true;
            CppType chart = str_elem_type();
            noemit++;
            CppValue probe = lower_expr(init);
            noemit--;
            if (type_is_string(&probe.type)) {
                CppValue sv = lower_expr(init);
                vec_copy_assign(addr, sv.lvalue ? sv.addr : sv.wire, &chart, line);
            } else {
                CppValue v = lower_expr(init);
                str_assign_cstr(addr, rvalue_of(v), line);
            }
            return;
        }
        if (fs->is_vector || fs->is_list || fs->is_set || fs->is_map || fs->is_deque) {
            cur_core_uses_vector = true;
            CppType *elem = &fs->vec_elem;
            if (init->kind == CE_INITLIST) {
                for (int i = 0; i < init->nargs; i++) {
                    CppValue av = lower_expr(init->args[i]);
                    vec_push_back(addr, elem, &av, line);
                }
            } else {
                CppValue sv = lower_expr(init);
                vec_copy_assign(addr, sv.lvalue ? sv.addr : sv.wire, elem, line);
            }
            return;
        }
        if (init->kind != CE_INITLIST && type->struct_id >= 0) {
            /* struct field copy-init from another struct value */
            noemit++;
            CppValue probe = lower_expr(init);
            noemit--;
            if (probe.type.struct_id == type->struct_id) {
                CppValue sv = lower_expr(init);
                uint16_t ssrc = sv.lvalue ? sv.addr : sv.wire;
                node(OP_MEM_BLOCK, 0, 0, addr, ssrc, (int32_t)cpp_type_size(type));
                return;
            }
        }
    }
    store_init(addr, type, init, line);
}

static void emit_default_construct_members(int sid, uint16_t addr, int line, int depth) {
    if (sid < 0 || depth > 8) return;
    emit_set_vptr(sid, addr, line); /* overwritten by a real ctor below if one runs */
    CppStruct *s = &TU->structs[sid];
    for (int bi = 0; bi < s->nbases; bi++) {
        int bs = s->bases[bi].struct_id;
        uint16_t baddr = add_off(addr, (int32_t)s->bases[bi].offset);
        CppFunction *bfn = find_method_full(bs, TU->structs[bs].name, NULL, 0, 0, NULL);
        if (bfn && bfn->is_ctor && (bfn->defined || bfn->defaulted)) {
            (void)call_method_fn(bfn, adjust_this(baddr, bs, bs), NULL, 0, line);
        } else {
            emit_default_construct_members(bs, baddr, line, depth + 1);
        }
    }
    s = &TU->structs[sid];
    for (int i = 0; i < s->nfields; i++) {
        CppField *f = &s->fields[i];
        if (f->inherited) continue;
        if (f->def_init) {
            /* NSDMI may reference sibling members: provide `this` */
            int saved_nv9 = nvars;
            int saved_ts9 = cur_this_struct;
            cur_this_struct = sid;
            CppType pt9 = cpp_type_scalar(TY_VOID);
            pt9.struct_id = sid;
            pt9.ptr = 1;
            pt9.template_param = -1;
            uint32_t slot9 = stack_alloc(8, 8);
            store_at(stack_addr(slot9), &pt9, 0, addr);
            CppVar *tv9 = var_push("this", pt9);
            tv9->off = slot9;
            {
                bool saved_nsdi = nsdi_mode;
                nsdi_mode = true;
                apply_default_init(add_off(addr, (int32_t)f->offset), &f->type, f->def_init, line);
                nsdi_mode = saved_nsdi;
            }
            nvars = saved_nv9;
            cur_this_struct = saved_ts9;
            continue;
        }
        if (f->type.struct_id < 0 || f->type.ptr > 0 || f->type.ndims > 0) continue;
        int fsid = f->type.struct_id;
        CppFunction *ffn = find_method_full(fsid, TU->structs[fsid].name, NULL, 0, 0, NULL);
        uint16_t faddr = add_off(addr, (int32_t)f->offset);
        if (ffn && ffn->is_ctor && (ffn->defined || ffn->defaulted)) {
            (void)call_method_fn(ffn, adjust_this(faddr, fsid, fsid), NULL, 0, line);
        } else {
            emit_default_construct_members(fsid, faddr, line, depth + 1);
        }
    }
}


/* ---- virtual dispatch: vtable generation and slot resolution ---- */
static int vptr_field_offset(int sid) {
    if (sid < 0 || sid >= TU->nstruct) return -1;
    CppStruct *s = &TU->structs[sid];
    for (int i = 0; i < s->nfields; i++)
        if (!strcmp(s->fields[i].name, "__vptr")) return (int)s->fields[i].offset;
    return -1;
}

static bool fn_sig_match(const CppFunction *a, const CppFunction *b) {
    bool ad = a->name[0] == '~', bd = b->name[0] == '~';
    if (ad || bd) return ad && bd; /* any derived dtor overrides the dtor slot */
    if (strcmp(a->name, b->name)) return false;
    if (a->nparams != b->nparams) return false;
    for (int i = 1; i < a->nparams; i++)
        if (!type_same_key(&a->params[i].type, &b->params[i].type)) return false;
    return true;
}

static void compute_vslots(int sid) {
    if (sid < 0 || sid >= TU->nstruct) return;
    if (TU->structs[sid].vslots_done) return;
    TU->structs[sid].vslots_done = true; /* early: guards cyclic fwd bases */
    CppStruct *s = &TU->structs[sid];
    if (s->nbases > 0) {
        int bid = s->bases[0].struct_id; /* primary base carries the slots */
        compute_vslots(bid);
        s = &TU->structs[sid];
        CppStruct *bs = &TU->structs[bid];
        s->nvslot = bs->nvslot;
        memcpy(s->vslot_fn, bs->vslot_fn, sizeof(int) * (size_t)bs->nvslot);
    }
    s = &TU->structs[sid];
    for (int mi = 0; mi < s->nmethods; mi++) {
        int fidx = s->method_ids[mi];
        CppFunction *fn = &TU->fns[fidx];
        if (fn->is_ctor || fn->is_static_member) continue;
        int slot = -1;
        for (int j = 0; j < s->nvslot; j++)
            if (fn_sig_match(&TU->fns[s->vslot_fn[j]], fn)) { slot = j; break; }
        if (slot >= 0) {
            s->vslot_fn[slot] = fidx; /* override (virtual keyword optional) */
            continue;
        }
        if (fn->is_virtual && s->nvslot < 64) s->vslot_fn[s->nvslot++] = fidx;
    }
}

static int virtual_slot_of(CppFunction *fn) {
    if (!fn || fn->is_ctor || fn->is_static_member || fn->this_struct < 0)
        return -1;
    int owner = fn->this_struct;
    compute_vslots(owner);
    CppStruct *s = &TU->structs[owner];
    for (int j = 0; j < s->nvslot; j++)
        if (fn_sig_match(&TU->fns[s->vslot_fn[j]], fn)) return j;
    return -1;
}

/* static type reaches owner purely via first-base links at offset 0, so
 * the adjusted `this` (owner subobject) coincides with the pointer the
 * most-derived overrider expects (its own class subobject at offset 0) */
static bool virt_primary_path(int static_sid, int owner) {
    int cur = static_sid;
    for (int depth = 0; cur >= 0 && depth < 16; depth++) {
        if (cur == owner) return true;
        CppStruct *s = &TU->structs[cur];
        if (s->nbases == 0 || s->bases[0].offset != 0) return false;
        cur = s->bases[0].struct_id;
    }
    return false;
}

static bool virt_owner_secondary_somewhere(int owner) {
    for (int i = 0; i < TU->nstruct; i++)
        for (int b = 1; b < TU->structs[i].nbases; b++)
            if (TU->structs[i].bases[b].struct_id == owner) return true;
    return false;
}

static bool virt_dispatch_ok(CppFunction *fn, int static_sid) {
    if (static_sid < 0 || !fn || fn->this_struct < 0) return false;
    if (virtual_slot_of(fn) < 0) return false;
    if (vptr_field_offset(fn->this_struct) < 0) return false;
    if (!virt_primary_path(static_sid, fn->this_struct)) return false;
    if (virt_owner_secondary_somewhere(fn->this_struct)) return false;
    return true;
}

static int abort_extern_id(void) {
    int id = extern_find("abort");
    if (id >= 0) return id;
    if (g_cf.extern_count >= MAX_EXTERNS) cpp_die(0, "cpp: too many extern symbols");
    id = (int)g_cf.extern_count++;
    ExternFn *ex = &g_cf.externs[id];
    memset(ex, 0, sizeof(*ex));
    snprintf(ex->name, sizeof(ex->name), "%s", "abort");
    ex->ret_type = (CType){.base = TY_VOID};
    ex->num_params = 0;
    ex->param_offset = cf_reserve_param_types(1);
    return id;
}


/* ---- RTTI: typeinfo globals ---- */
typedef struct {
    char key[256];
    uint32_t off;
    int gv;
} TypeinfoCacheEnt;
static TypeinfoCacheEnt typeinfo_cache[512];
static int n_typeinfo_cache;

static bool type_is_typeinfo(const CppType *t) {
    return t->struct_id >= 0 && t->ptr == 0 && t->ndims == 0 &&
           TU->structs[t->struct_id].is_typeinfo;
}

static void mangle_type_name_rec(const CppType *t, char *out, size_t cap, int depth) {
    if (depth > 8) { strncat(out, "v", cap - strlen(out) - 1); return; }
    CppType tt = *t;
    if (tt.is_ref) {
        strncat(out, tt.ref_kind == 2 ? "O" : "R", cap - strlen(out) - 1);
        tt.is_ref = 0;
        tt.ref_kind = 0;
        mangle_type_name_rec(&tt, out, cap, depth + 1);
        return;
    }
    if (tt.ptr > 0) {
        strncat(out, "P", cap - strlen(out) - 1);
        tt.ptr--;
        mangle_type_name_rec(&tt, out, cap, depth + 1);
        return;
    }
    if (tt.ndims > 0) {
        char dim[32];
        snprintf(dim, sizeof(dim), "A%lld_", (long long)(tt.dims[0] > 0 ? tt.dims[0] : 0));
        strncat(out, dim, cap - strlen(out) - 1);
        CppType et = tt;
        et.ndims--;
        for (int i = 0; i < CPP_MAX_DIMS - 1; i++) et.dims[i] = tt.dims[i + 1];
        mangle_type_name_rec(&et, out, cap, depth + 1);
        return;
    }
    if (tt.struct_id >= 0) {
        CppStruct *s = &TU->structs[tt.struct_id];
        const char *synth = NULL;
        CppType elem = s->vec_elem;
        if (s->is_vector) synth = "vector";
        else if (s->is_list) synth = "list";
        else if (s->is_set) synth = "set";
        else if (s->is_map) synth = "map";
        else if (s->is_forward_list) synth = "forward_list";
        else if (s->is_pair) synth = "pair";
        else if (s->is_string) synth = "basic_string";
        else if (s->is_bitset) synth = "bitset";
        else if (s->is_initializer_list) synth = "initializer_list";
        if (synth) {
            char tmp[64];
            snprintf(tmp, sizeof(tmp), "N3std%zu%sI", strlen(synth), synth);
            strncat(out, tmp, cap - strlen(out) - 1);
            if (s->is_bitset) {
                char vb[64];
                snprintf(vb, sizeof(vb), "Lm%lldE", (long long)s->aux_n);
                strncat(out, vb, cap - strlen(out) - 1);
            } else if (s->is_pair) {
                mangle_type_name_rec(&s->vec_elem, out, cap, depth + 1);
                mangle_type_name_rec(&s->vec_elem2, out, cap, depth + 1);
            } else if (s->is_string) {
                strncat(out, "IcSt11char_traitsIcESaIcE", cap - strlen(out) - 1);
            } else {
                mangle_type_name_rec(&elem, out, cap, depth + 1);
            }
            strncat(out, "EE", cap - strlen(out) - 1);
            return;
        }
        if (s->is_array) {
            strncat(out, "N3std5arrayI", cap - strlen(out) - 1);
            mangle_type_name_rec(&elem, out, cap, depth + 1);
            char vb[64];
            snprintf(vb, sizeof(vb), "Lm%lld", (long long)s->fields[0].type.dims[0]);
            strncat(out, vb, cap - strlen(out) - 1);
            strncat(out, "EE", cap - strlen(out) - 1);
            return;
        }
        /* user class: strip template args from stored name for base */
        char base[192];
        cf_str_copy(base, sizeof(base), s->name);
        char *lt = strchr(base, '<');
        bool hastpl = lt != NULL;
        if (lt) *lt = '\0';
        char path[256];
        cpp_ns_path(TU, s->ns_id, path, sizeof(path), false);
        bool nested = path[0] != '\0' || hastpl;
        if (nested) strncat(out, "N", cap - strlen(out) - 1);
        if (path[0]) {
            char pbuf[256];
            snprintf(pbuf, sizeof(pbuf), "%s", path);
            for (char *seg = strtok(pbuf, "::"); seg; seg = strtok(NULL, "::")) {
                char lb[32];
                snprintf(lb, sizeof(lb), "%zu%s", strlen(seg), seg);
                strncat(out, lb, cap - strlen(out) - 1);
            }
        }
        {
            char lb[256];
            snprintf(lb, sizeof(lb), "%zu%s", strlen(base), base);
            strncat(out, lb, cap - strlen(out) - 1);
        }
        if (hastpl) {
            strncat(out, "I", cap - strlen(out) - 1);
            for (int i = 0; i < s->ntpl_args; i++) {
                if (s->tpl_template >= 0 && TU->templates[s->tpl_template].param_is_value[i]) {
                    char vb[64];
                    snprintf(vb, sizeof(vb), "L%lldE", (long long)s->tpl_vals[i]);
                    strncat(out, vb, cap - strlen(out) - 1);
                } else {
                    mangle_type_name_rec(&s->tpl_args[i], out, cap, depth + 1);
                }
            }
            strncat(out, "E", cap - strlen(out) - 1);
        }
        if (nested) strncat(out, "E", cap - strlen(out) - 1);
        return;
    }
    const char *code = "?";
    switch (tt.base) {
    case TY_VOID: code = "v"; break;
    case TY_BOOL: code = "b"; break;
    case TY_I8: code = "c"; break;
    case TY_U8: code = "h"; break;
    case TY_I16: code = "s"; break;
    case TY_U16: code = "t"; break;
    case TY_I32: code = "i"; break;
    case TY_U32: code = "j"; break;
    case TY_I64: code = "l"; break;
    case TY_U64: code = "m"; break;
    case TY_F32: code = "f"; break;
    case TY_F64: code = "d"; break;
    default: break;
    }
    strncat(out, code, cap - strlen(out) - 1);
}

static int64_t type_tag_of_fwd(const CppType *t);

static uint32_t typeinfo_global_for(const CppType *t, int *gv_out) {
    CppType st = *t;
    st.is_ref = 0;
    st.ref_kind = 0;
    /* top-level cv is ignored; pointee/element cv is part of the type */
    if (st.ptr == 0 && st.ndims == 0) {
        st.is_const = 0;
        st.is_volatile = 0;
    }
    st.is_decayed = 0;
    char key[512];
    key[0] = '\0';
    type_key_rec(&st, key, sizeof(key), 0);
    for (int i = 0; i < n_typeinfo_cache; i++)
        if (!strcmp(typeinfo_cache[i].key, key)) {
            if (gv_out) *gv_out = typeinfo_cache[i].gv;
            return typeinfo_cache[i].off;
        }
    if (n_typeinfo_cache >= 512) cpp_die(0, "cpp: too many typeinfo objects");
    char display[512];
    display[0] = '\0';
    mangle_type_name_rec(&st, display, sizeof(display), 0);
    /* name string global */
    CppType arr_t = cpp_type_scalar(TY_I8);
    arr_t.ndims = 1;
    arr_t.dims[0] = (int32_t)strlen(display) + 1;
    CppExpr *sinit = cpp_alloc(sizeof(CppExpr));
    memset(sinit, 0, sizeof(*sinit));
    sinit->kind = CE_STR;
    {
        size_t dl = strlen(display);
        if (dl >= sizeof(sinit->name)) dl = sizeof(sinit->name) - 1;
        memcpy(sinit->name, display, dl);
        sinit->slen = dl;
    }
    char gname[128];
    snprintf(gname, sizeof(gname), "__cf_tiname_%d", n_typeinfo_cache);
    int name_gv = (int)g_cf.global_count;
    (void)alloc_global_storage(gname, &arr_t, sinit, 0, false);
    /* typeinfo object global: { const char *name; int64_t tag; } */
    if (g_cf.global_count >= MAX_GLOBALS) cpp_die(0, "cpp: too many globals");
    uint32_t off = (g_cf.data_used + 7) & ~7u;
    if (off + 16 > DATA_ARENA_SIZE) cpp_die(0, "cpp: global storage limit exceeded");
    int gi = (int)g_cf.global_count++;
    GlobalVar *gv = &g_cf.globals[gi];
    memset(gv, 0, sizeof(*gv));
    snprintf(gv->name, sizeof(gv->name), "__cf_tinfo_%d", n_typeinfo_cache);
    {
        CppType at = cpp_type_scalar(TY_VOID);
        at.ptr = 1;
        at.ndims = 1;
        at.dims[0] = 2;
        gv->type = abi_type(&at);
        gv->type.base = at.base;
        gv->type.ptr_depth = 1;
        gv->type.is_array = 1;
    }
    gv->data_off = off;
    gv->byte_size = 16;
    gv->alignment = 8;
    gv->has_init = 1;
    gv->is_static = true;
    g_cf.data_used = off + 16;
    cf_record_global_initializer((GlobalInit){off, MEM_I64, INIT_GLOBAL,
                                              (uint32_t)name_gv, 0, 0});
    cf_record_global_initializer((GlobalInit){off + 8, MEM_I64, INIT_VALUE, 0,
                                              type_tag_of_fwd(&st), 0});
    TypeinfoCacheEnt *ce = &typeinfo_cache[n_typeinfo_cache++];
    snprintf(ce->key, sizeof(ce->key), "%s", key);
    ce->off = off;
    ce->gv = gi;
    if (gv_out) *gv_out = gi;
    return off;
}

static int64_t type_tag_of_fwd(const CppType *t) {
    if (t->struct_id >= 0 && t->ptr == 0 && t->ndims == 0 && !t->is_member_ptr)
        return (int64_t)t->struct_id + 1;
    int base = t->is_member_ptr ? TY_I64 : t->base;
    return -(int64_t)(1 + base + t->ptr * 32 + (t->ndims ? 1024 : 0));
}


static uint32_t ensure_vtable(int sid) {
    compute_vslots(sid);
    CppStruct *s = &TU->structs[sid];
    if (s->nvslot == 0) return UINT32_MAX;
    if (s->vtable_off >= 0) return (uint32_t)s->vtable_off;
    uint32_t size = (uint32_t)(s->nvslot + 1) * 8; /* + RTTI header word */
    uint32_t off = (g_cf.data_used + 7) & ~7u;
    if (off + size > DATA_ARENA_SIZE) cpp_die(0, "cpp: global storage limit exceeded");
    if (g_cf.global_count >= MAX_GLOBALS) cpp_die(0, "cpp: too many globals");
    int gi = (int)g_cf.global_count++;
    GlobalVar *gv = &g_cf.globals[gi];
    memset(gv, 0, sizeof(*gv));
    snprintf(gv->name, sizeof(gv->name), "__cf_vtable_%d", sid);
    {
        CppType at = cpp_type_scalar(TY_VOID);
        at.ptr = 1;
        at.ndims = 1;
        at.dims[0] = s->nvslot;
        gv->type = abi_type(&at);
        gv->type.base = at.base;
        gv->type.ptr_depth = 1;
        gv->type.is_array = 1;
    }
    gv->data_off = off;
    gv->byte_size = size;
    gv->alignment = 8;
    gv->has_init = 1;
    gv->is_static = true;
    g_cf.data_used = off + size;
    s = &TU->structs[sid];
    s->vtable_off = (int)(off + 8); /* vptr points at slot 0; header at -8 */
    s->vtable_gv = gi;
    {
        /* RTTI header: typeinfo pointer for this struct */
        CppType stt = cpp_type_scalar(TY_VOID);
        stt.struct_id = sid;
        int tgv = -1;
        (void)typeinfo_global_for(&stt, &tgv);
        if (tgv >= 0)
            cf_record_global_initializer((GlobalInit){off, MEM_I64, INIT_GLOBAL,
                                                      (uint32_t)tgv, 0, 0});
    }
    for (int j = 0; j < s->nvslot; j++) {
        CppFunction *fn = &TU->fns[s->vslot_fn[j]];
        uint32_t soff = off + 8 + (uint32_t)j * 8;
        if (fn->defined && !fn->defaulted) {
            if (fn->core < 0) register_function_core(fn);
            cf_record_global_initializer((GlobalInit){soff, MEM_I64, INIT_CORE,
                                                      (uint32_t)fn->core, 0, 0});
        } else {
            /* pure virtual / declared-only: trap slot */
            cf_record_global_initializer((GlobalInit){soff, MEM_I64, INIT_EXTERN,
                                                      (uint32_t)abort_extern_id(), 0, 0});
        }
    }
    return off + 8; /* slot 0; RTTI header word sits at -8 */
}

static void emit_set_vptr(int sid, uint16_t addr, int line) {
    (void)line;
    if (sid < 0 || sid >= TU->nstruct || addr == WIRE_NONE || noemit > 0) return;
    int voff = vptr_field_offset(sid);
    if (voff < 0) return;
    uint32_t vt = ensure_vtable(sid);
    if (vt == UINT32_MAX) return;
    CppType pt = cpp_type_scalar(TY_VOID);
    pt.ptr = 1;
    store_at(add_off(addr, voff), &pt, 0, glob_addr(vt));
}

static void emit_dtor_members_bases(int sid, uint16_t addr, int line, int depth) {
    if (sid < 0 || sid >= TU->nstruct || depth > 8) return;
    CppStruct *s = &TU->structs[sid];
    for (int i = s->nfields - 1; i >= 0; i--) {
        CppField *f = &s->fields[i];
        if (f->type.struct_id >= 0 && f->type.ptr == 0 && f->type.ndims == 0 &&
            struct_has_dtor(f->type.struct_id, 0)) {
            emit_dtor_chain(f->type.struct_id, add_off(addr, (int32_t)f->offset),
                            line, depth + 1);
        }
    }
    s = &TU->structs[sid];
    for (int i = s->nbases - 1; i >= 0; i--) {
        int bid = s->bases[i].struct_id;
        if (struct_has_dtor(bid, 0)) {
            uint16_t baddr = adjust_this(addr, sid, bid);
            emit_set_vptr(bid, baddr, line);
            emit_dtor_chain(bid, baddr, line, depth + 1);
        }
    }
}


static bool cur_fn_is_dtor;
static bool cur_fn_tpl_clone; /* lowering a template-instantiation clone: missing operators yield dummies instead of dying (unused clones are lowered eagerly) */

static void emit_dtor_self_chain(int line) {
    if (!cur_fn_is_dtor || !cur_fn) return;
    CppVar *tv = var_lookup("this");
    if (!tv) return;
    emit_dtor_members_bases(cur_fn->this_struct,
                            load_at(stack_addr(tv->off), &tv->type, 0), line, 0);
}

static void emit_return_dtors(int line) {
    emit_dtors_from(cur_local_base, line);
    emit_dtor_self_chain(line);
}

static CppFunction *find_default_ctor(int sid) {
    if (sid < 0) return NULL;
    CppFunction *fn = find_method_full(sid, TU->structs[sid].name, NULL, 0, 0, NULL);
    if (fn && fn->is_ctor && (fn->defined || fn->defaulted) && !fn->is_deleted)
        return fn;
    return NULL;
}

/* An existing member-template clone with inexact argument types must
 * not shadow a fresh deduction for different template arguments:
 * prefer try_member_template's result when the found clone (itself a
 * member-template instantiation) scores > 0. */
static CppFunction *prefer_member_template(int sid, const char *mname, CppType *argt,
                                           int nargs, CppExpr **args, CppExpr *callee,
                                           int line, CppFunction *found) {
    if (!found || found->tpl_template < 0 || found->tpl_template >= TU->ntemplate)
        return found;
    if (TU->templates[found->tpl_template].member_of < 0) return found;
    int poff = found->is_static_member ? 0 : 1;
    int score = 0;
    if (argt)
        for (int a = 0; a < nargs && a + poff < found->nparams; a++)
            score += arg_type_score(&found->params[a + poff].type, &argt[a]);
    if (score == 0) return found;
    CppFunction *alt = try_member_template(sid, mname, argt, nargs, args, callee, line);
    return alt ? alt : found;
}

static void exc_terminate(int line);
static CppType narrow_literal_type(CppType t, CppExpr *rex);
static CppValue make_exception_ptr_value(CppExpr *arg, int line);
static CppValue current_exception_value(int line);
static CppValue rethrow_exception_value(CppValue v, int line);
static CppValue lower_call(CppExpr *e) {
    CppExpr *callee = e->a;
    if ((callee->kind == CE_IDENT || callee->kind == CE_SCOPE_IDENT) &&
        e->nargs >= 1 && e->nargs <= 3) {
        const char *nm = callee->name;
        const char *qlast = nm;
        for (const char *q = nm; *q; q++)
            if (q[0] == ':' && q[1] == ':') qlast = q + 2;
        bool user_quoted = false;
        if (!strstr(nm, "::"))
            for (int i = 0; i < TU->nfn; i++)
                if (!strcmp(TU->fns[i].name, "quoted") && TU->fns[i].defined)
                    user_quoted = true;
        if (!strcmp(qlast, "quoted") && !user_quoted &&
            (!strstr(nm, "::") || !strncmp(nm, "std::", 5))) {
            /* std::quoted proxy construction */
            CppType i64t = cpp_type_scalar(TY_I64);
            CppType pt = cpp_type_scalar(TY_VOID);
            pt.ptr = 1;
            uint32_t off = stack_alloc(32, 8);
            uint16_t addr = stack_addr(off);
            zero_fill(addr, 32, e->line);
            CppValue tv = lower_expr(e->args[0]);
            uint16_t taddr;
            uint16_t kind;
            if (type_is_string(&tv.type)) {
                kind = const_int(0);
                taddr = tv.lvalue ? tv.addr : tv.wire;
            } else if (tv.type.ptr > 0 && tv.type.struct_id < 0 &&
                       !type_is_float(&tv.type)) {
                kind = const_int(1);
                CppValue lv = lower_lvalue(e->args[0]);
                taddr = lv.addr;
            } else {
                cpp_die(e->line, "std::quoted target must be a string or char*");
                taddr = const_int(0);
                kind = const_int(0);
            }
            uint16_t delim = const_int('"'), esc = const_int('\\');
            if (e->nargs > 1) {
                CppValue dv = lower_expr(e->args[1]);
                delim = convert_wire(rvalue_of(dv), &dv.type, &i64t, e->line);
            }
            if (e->nargs > 2) {
                CppValue ev = lower_expr(e->args[2]);
                esc = convert_wire(rvalue_of(ev), &ev.type, &i64t, e->line);
            }
            store_at(addr, &pt, 0, taddr);
            store_at(add_off(addr, 8), &i64t, 0, delim);
            store_at(add_off(addr, 16), &i64t, 0, esc);
            store_at(add_off(addr, 24), &i64t, 0, kind);
            CppType qt = cpp_type_scalar(TY_VOID);
            qt.struct_id = cpp_make_quoted_struct_for();
            return make_value(addr, qt);
        }
    }
    if ((callee->kind == CE_IDENT || callee->kind == CE_SCOPE_IDENT)) {
        const char *nmq = callee->name;
        const char *ql = nmq;
        for (const char *q = nmq; *q; q++)
            if (q[0] == ':' && q[1] == ':') ql = q + 2;
        bool std_ok = !strstr(nmq, "::") || !strncmp(nmq, "std::", 5);
        if (std_ok && (!strcmp(ql, "make_error_code") || !strcmp(ql, "make_error_condition")) && e->nargs == 1) {
            /* future_errc overloads (enum-typed overloads collapse to
             * int in this frontend, so route by the enumerator name) */
            CppExpr *a0 = e->args[0];
            const char *anm = NULL;
            if (a0 && (a0->kind == CE_SCOPE_IDENT || a0->kind == CE_IDENT)) anm = a0->name;
            else if (a0 && a0->kind == CE_CAST && a0->a &&
                     (a0->a->kind == CE_SCOPE_IDENT || a0->a->kind == CE_IDENT)) anm = a0->a->name;
            if (anm && (strstr(anm, "future_errc") || strstr(anm, "io_errc"))) {
                const char *tn9 = !strcmp(ql, "make_error_code") ? "error_code" : "error_condition";
                int sid9 = -1;
                for (int i9 = 0; i9 < TU->nstruct; i9++)
                    if (!strcmp(TU->structs[i9].name, tn9)) { sid9 = i9; break; }
                if (sid9 >= 0 && noemit == 0) {
                    CppExpr *catcall = cpp_alloc(sizeof(CppExpr));
                    memset(catcall, 0, sizeof(*catcall));
                    catcall->kind = CE_CALL;
                    catcall->line = e->line;
                    CppExpr *cid9 = cpp_alloc(sizeof(CppExpr));
                    memset(cid9, 0, sizeof(*cid9));
                    cid9->kind = CE_SCOPE_IDENT;
                    cid9->line = e->line;
                    snprintf(cid9->name, sizeof(cid9->name), "%s",
                             strstr(anm, "io_errc") && !strstr(anm, "future_errc")
                                 ? "std::iostream_category"
                                 : "std::future_category");
                    catcall->a = cid9;
                    int saved_ne9 = noemit;
                    noemit++;
                    CppValue catv9 = lower_expr(catcall);
                    noemit = saved_ne9;
                    CppValue av9 = lower_expr(a0);
                    CppType at9[2] = {av9.type, catv9.type};
                    CppExpr *xargs9[2] = {a0, catcall};
                    CppFunction *ctor9 = resolve_ctor(sid9, at9, 2, xargs9, e->line);
                    if (ctor9) {
                        CppType et9 = cpp_type_scalar(TY_VOID);
                        et9.struct_id = sid9;
                        et9.template_param = -1;
                        uint32_t sz9 = cpp_type_size(&et9);
                        uint32_t off9 = stack_alloc(sz9 ? sz9 : 8, cpp_type_align(&et9));
                        uint16_t addr9 = stack_addr(off9);
                        zero_fill(addr9, sz9 ? sz9 : 8, e->line);
                        (void)call_method_fn(ctor9, addr9, xargs9, 2, e->line);
                        return make_value(addr9, et9);
                    }
                }
            }
        }
        if (std_ok && (!strcmp(ql, "ref") || !strcmp(ql, "cref")) && e->nargs == 1) {
            extern int cpp_make_refwrap_struct_for(CppType elem);
            int sn9 = noemit;
            noemit++;
            CppValue pv9 = lower_expr(e->args[0]);
            noemit = sn9;
            CppType elem9 = pv9.type;
            elem9.is_ref = 0;
            elem9.ref_kind = 0;
            if (elem9.fn_sig > 0) elem9.ptr = 0;
            CppType mt9 = cpp_type_scalar(TY_VOID);
            mt9.struct_id = cpp_make_refwrap_struct_for(elem9);
            mt9.template_param = -1;
            uint32_t off9 = stack_alloc(8, 8);
            uint16_t addr9 = stack_addr(off9);
            refwrap_construct_into(addr9, &mt9, e->args, 1, e->line);
            return make_value(addr9, mt9);
        }
        if (std_ok && !strcmp(ql, "bind") && e->nargs >= 1) {
            return bind_construct(e->args, e->nargs, e->line);
        }
        if (std_ok && !strcmp(ql, "mem_fn") && e->nargs == 1) {
            return mem_fn_construct(e->args, e->nargs, e->line);
        }
        if (!strcmp(ql, "swap") && e->nargs == 2 && noemit == 0 &&
            (!strstr(callee->name, "::") || std_ok)) {
            int sn0 = noemit;
            noemit++;
            CppValue av0 = lower_expr(e->args[0]);
            CppValue av1 = lower_expr(e->args[1]);
            noemit = sn0;
            if (type_is_function_or_packaged(&av0.type) &&
                av0.type.struct_id == av1.type.struct_id && av0.type.ptr == 0) {
                CppValue lv0 = lower_expr(e->args[0]);
                CppValue lv1 = lower_expr(e->args[1]);
                uint16_t a0 = lv0.lvalue ? lv0.addr : lv0.wire;
                uint16_t a1 = lv1.lvalue ? lv1.addr : lv1.wire;
                function_swap_blocks(a0, a1, cpp_type_size(&av0.type), e->line);
                return make_value(const_int(0), cpp_type_scalar(TY_VOID));
            }
        }
        if (std_ok && !strcmp(ql, "make_exception_ptr") && e->nargs == 1) {
            CppValue av = lower_expr(e->args[0]);
            (void)av;
            /* integer literals are I64 here; narrow like auto deduction
             * so catch(int) tags match */
            if (noemit > 0) {
                CppType et9 = cpp_type_scalar(TY_VOID);
                et9.struct_id = -1;
                for (int i9 = 0; i9 < TU->nstruct; i9++)
                    if (!strcmp(TU->structs[i9].name, "exception_ptr")) { et9.struct_id = i9; break; }
                return make_value(WIRE_NONE, et9);
            }
            return make_exception_ptr_value(e->args[0], e->line);
        }
        if (std_ok && !strcmp(ql, "current_exception") && e->nargs == 0)
            return current_exception_value(e->line);
        if (std_ok && !strcmp(ql, "rethrow_exception") && e->nargs == 1) {
            CppValue ev9 = lower_expr(e->args[0]);
            return rethrow_exception_value(ev9, e->line);
        }
        if (std_ok && !strcmp(ql, "terminate") && e->nargs == 0) {
            exc_terminate(e->line);
            return make_value(const_int(0), cpp_type_scalar(TY_VOID));
        }
        if (std_ok && e->nargs >= 2 &&
            (!strcmp(ql, "regex_search") || !strcmp(ql, "regex_match"))) {
            bool full_match = !strcmp(ql, "regex_match");
            CppValue sv0 = lower_expr(e->args[0]);
            uint16_t sptr;
            if (type_is_string(&sv0.type)) {
                CppType chart9 = str_elem_type();
                sptr = vec_load_data(sv0.lvalue ? sv0.addr : sv0.wire, &chart9);
                /* empty string data is NULL in our layout: use "" */
                uint32_t done9 = cf_new_label(e->line);
                uint16_t isn9 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, sptr, const_int(0), 0);
                node(OP_BRZ, 0, 0, isn9, WIRE_NONE, (int32_t)done9);
                uint16_t empty9 = str_addr("", 0);
                uint32_t al9 = cf_new_label(e->line);
                emit_jump(al9);
                emit_label(done9);
                uint32_t keep9 = cf_new_label(e->line);
                emit_jump(keep9);
                emit_label(al9);
                sptr = empty9;
                emit_label(keep9);
            } else {
                sptr = rvalue_of(sv0);
            }
            uint16_t maddr = WIRE_NONE;
            CppValue rv9;
            bool have_re = false;
            if (e->nargs >= 3) {
                CppValue mv = lower_expr(e->args[1]);
                if (mv.type.struct_id >= 0 && TU->structs[mv.type.struct_id].is_match_results) {
                    CppValue mlv = lower_lvalue(e->args[1]);
                    maddr = mlv.lvalue ? mlv.addr : mlv.wire;
                    rv9 = lower_expr(e->args[2]);
                    have_re = true;
                }
            }
            if (!have_re) {
                rv9 = lower_expr(e->args[1]);
            }
            uint16_t readdr = rv9.lvalue ? rv9.addr : rv9.wire;
            uint16_t matched = regex_exec_common(sptr, maddr, readdr, full_match, e->line);
            return make_value(matched, cpp_type_scalar(TY_BOOL));
        }
        if (std_ok && e->nargs >= 1 &&
            (!strcmp(ql, "isfinite") || !strcmp(ql, "isinf") || !strcmp(ql, "isnan") ||
             !strcmp(ql, "isnormal") || !strcmp(ql, "signbit") || !strcmp(ql, "fpclassify") ||
             !strcmp(ql, "isgreater") || !strcmp(ql, "isgreaterequal") ||
             !strcmp(ql, "isless") || !strcmp(ql, "islessequal") ||
             !strcmp(ql, "islessgreater") || !strcmp(ql, "isunordered"))) {
            CppValue av0 = lower_expr(e->args[0]);
            uint16_t xw = convert_wire(rvalue_of(av0), &av0.type,
                                        &((CppType){.base = TY_F64, .struct_id = -1}), e->line);
            CppType f64t = cpp_type_scalar(TY_F64);
            CppType bt2 = cpp_type_scalar(TY_BOOL);
            CppType dt9;
            uint16_t isnan_w = binop_wire(TOP_NE, xw, &f64t, xw, &f64t, &dt9, e->line);
            double infd;
            { uint64_t ib = 0x7FF0000000000000ULL; memcpy(&infd, &ib, 8); }
            uint16_t isinf_w = node(OP_OR, FLAG_PURE | FLAG_BOOL, 0,
                binop_wire(TOP_EQ, xw, &f64t, const_f64(infd), &f64t, &dt9, e->line),
                binop_wire(TOP_EQ, xw, &f64t, const_f64(-infd), &f64t, &dt9, e->line), 0);
            uint16_t fin_w = node(OP_AND, FLAG_PURE | FLAG_BOOL, 0,
                node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, isnan_w, const_int(0), 0),
                node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, isinf_w, const_int(0), 0), 0);
            if (!strcmp(ql, "isnan")) return make_value(isnan_w, bt2);
            if (!strcmp(ql, "isinf")) return make_value(isinf_w, bt2);
            if (!strcmp(ql, "isfinite")) return make_value(fin_w, bt2);
            if (!strcmp(ql, "signbit")) {
                uint32_t soff9 = stack_alloc(8, 8);
                store_at(stack_addr(soff9), &f64t, 0, xw);
                CppType i64z = cpp_type_scalar(TY_I64);
                uint16_t bits = load_at(stack_addr(soff9), &i64z, 0);
                return make_value(node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, bits, const_int(0), 0), bt2);
            }
            if (!strcmp(ql, "isnormal") || !strcmp(ql, "fpclassify")) {
                uint16_t iszero = binop_wire(TOP_EQ, xw, &f64t, const_f64(0.0), &f64t, &dt9, e->line);
                uint16_t ge_min = node(OP_OR, FLAG_PURE | FLAG_BOOL, 0,
                    binop_wire(TOP_GE, xw, &f64t, const_f64(2.2250738585072014e-308), &f64t, &dt9, e->line),
                    binop_wire(TOP_LE, xw, &f64t, const_f64(-2.2250738585072014e-308), &f64t, &dt9, e->line), 0);
                uint16_t norm_w = node(OP_AND, FLAG_PURE | FLAG_BOOL, 0,
                    node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, iszero, const_int(0), 0),
                    node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, fin_w, ge_min, 0), 0);
                uint16_t sub_w = node(OP_AND, FLAG_PURE | FLAG_BOOL, 0,
                    node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, iszero, const_int(0), 0),
                    node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, fin_w,
                         node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, ge_min, const_int(0), 0), 0), 0);
                if (!strcmp(ql, "isnormal")) return make_value(norm_w, bt2);
                /* glibc: FP_INFINITE=1 FP_ZERO=2 FP_SUBNORMAL=3 FP_NORMAL=4 FP_NAN=0 */
                uint16_t cls = const_int(4);
                cls = node3(OP_MUX, FLAG_PURE, 0, const_int(3), cls, sub_w, 0);
                cls = node3(OP_MUX, FLAG_PURE, 0, const_int(2), cls, iszero, 0);
                cls = node3(OP_MUX, FLAG_PURE, 0, const_int(1), cls, isinf_w, 0);
                cls = node3(OP_MUX, FLAG_PURE, 0, const_int(0), cls, isnan_w, 0);
                return make_value(cls, cpp_type_scalar(TY_I32));
            }
            /* comparisons */
            CppValue av1 = lower_expr(e->args[1]);
            uint16_t yw = convert_wire(rvalue_of(av1), &av1.type, &f64t, e->line);
            int cmpop = !strcmp(ql, "isgreater") ? TOP_GT
                : !strcmp(ql, "isgreaterequal") ? TOP_GE
                : !strcmp(ql, "isless") ? TOP_LT
                : !strcmp(ql, "islessequal") ? TOP_LE
                : !strcmp(ql, "islessgreater") ? -1 : -2;
            if (cmpop == -2) {
                /* isunordered: either nan */
                uint16_t yn = binop_wire(TOP_NE, yw, &f64t, yw, &f64t, &dt9, e->line);
                return make_value(node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, isnan_w, yn, 0), bt2);
            }
            uint16_t cw;
            if (cmpop == -1) {
                /* islessgreater: (x<y) || (x>y) */
                uint16_t lt2 = binop_wire(TOP_LT, xw, &f64t, yw, &f64t, &dt9, e->line);
                uint16_t gt2 = binop_wire(TOP_GT, xw, &f64t, yw, &f64t, &dt9, e->line);
                cw = node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, lt2, gt2, 0);
            } else {
                cw = binop_wire(cmpop, xw, &f64t, yw, &f64t, &dt9, e->line);
            }
            return make_value(cw, bt2);
        }
        if (std_ok && callee->ntpl >= 1 &&
            (!strcmp(ql, "make_shared") || !strcmp(ql, "make_unique"))) {
            bool mk_shared = !strcmp(ql, "make_shared");
            CppType elem_full = callee->tpl_args[0];
            bool is_array_elem = elem_full.ndims > 0;
            CppType elem = elem_full;
            elem.ndims = 0;
            elem.dims[0] = 0;
            uint32_t esz = cpp_type_size(&elem);
            uint16_t countw = const_int(1);
            int ctor_off = 0;
            if (is_array_elem && e->nargs >= 1) {
                CppValue cv9 = lower_expr(e->args[0]);
                CppType u64z = cpp_type_scalar(TY_U64);
                countw = convert_wire(rvalue_of(cv9), &cv9.type, &u64z, e->line);
                ctor_off = 1;
            }
            uint16_t total9 = node(OP_MUL, FLAG_PURE, 0, countw, const_int((int64_t)(esz ? esz : 8)), 0);
            uint16_t aws9[2] = {const_int(1), total9};
            CppType ats9[2] = {cpp_type_scalar(TY_U64), cpp_type_scalar(TY_U64)};
            uint16_t obj9 = emit_extern_call("calloc", aws9, ats9, 2, e->line);
            if (elem.struct_id >= 0) {
                int nc9 = e->nargs - ctor_off;
                CppType argt9[16];
                for (int ai = 0; ai < nc9 && ai < 16; ai++) {
                    noemit++;
                    CppValue av9 = lower_expr(e->args[ctor_off + ai]);
                    noemit--;
                    argt9[ai] = av9.type;
                }
                CppFunction *ctor9 = resolve_ctor(elem.struct_id, argt9, nc9,
                                                   &e->args[ctor_off], e->line);
                if (ctor9 && ctor9->is_ctor && ctor9->defined) {
                    if (is_array_elem) {
                        /* default-construct each element */
                        uint32_t idxo9 = stack_alloc(8, 8);
                        CppType u64z2 = cpp_type_scalar(TY_U64);
                        store_at(stack_addr(idxo9), &u64z2, 0, const_int(0));
                        uint32_t loop9 = cf_new_label(e->line);
                        uint32_t exit9 = cf_new_label(e->line);
                        emit_label(loop9);
                        uint16_t idx9 = load_at(stack_addr(idxo9), &u64z2, 0);
                        uint16_t lt9 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, idx9, countw, 0);
                        node(OP_BRZ, 0, 0, lt9, WIRE_NONE, (int32_t)exit9);
                        uint16_t eo9 = node(OP_ADD, FLAG_PURE, 0, obj9, scale_index(idx9, esz), 0);
                        (void)call_method_fn(ctor9, eo9, NULL, 0, e->line);
                        store_at(stack_addr(idxo9), &u64z2, 0, node(OP_ADD, FLAG_PURE, 0, idx9, const_int(1), 0));
                        emit_jump(loop9);
                        emit_label(exit9);
                    } else {
                        (void)call_method_fn(ctor9, obj9, &e->args[ctor_off], nc9, e->line);
                    }
                } else if (!is_array_elem && nc9 >= 1) {
                    /* scalar or aggregate field init from first arg */
                    if (elem.struct_id >= 0) {
                        CppStruct *es9 = &TU->structs[elem.struct_id];
                        for (int fi = 0; fi < nc9 && fi < es9->nfields; fi++)
                            seq_store_field_init(add_off(obj9, (int32_t)es9->fields[fi].offset),
                                                 &es9->fields[fi].type, e->args[ctor_off + fi], e->line);
                    }
                }
            } else if (!is_array_elem && e->nargs >= 1) {
                CppValue av9 = lower_expr(e->args[0]);
                store_at(obj9, &elem, 0, convert_wire(rvalue_of(av9), &av9.type, &elem, e->line));
            }
            extern int cpp_make_smart_ptr_for(const char *kind, CppType elem);
            uint32_t soff9 = stack_alloc(16, 8);
            uint16_t saddr9 = stack_addr(soff9);
            zero_fill(saddr9, 16, e->line);
            CppType stt9 = cpp_type_scalar(TY_VOID);
            stt9.struct_id = cpp_make_smart_ptr_for(mk_shared ? "shared_ptr" : "unique_ptr", elem_full);
            stt9.template_param = -1;
            sp_store_ptr_field(saddr9, obj9);
            if (mk_shared) {
                sp_store_ctrl(saddr9, sp_ctrl_new(obj9, e->line));
            } else {
                CppType u64z = cpp_type_scalar(TY_U64);
                store_at(add_off(saddr9, 8), &u64z, 0, is_array_elem ? countw : const_int(1));
            }
            return make_value(saddr9, stt9);
        }
        if (std_ok && e->nargs >= 3 &&
            (!strncmp(ql, "atomic_compare_exchange", 23))) {
            /* atomic_compare_exchange_weak[explicit](shared_ptr<T>* p,
             * shared_ptr<T>* expected, shared_ptr<T> desired[, orders]) */
            CppValue pv9 = lower_expr(e->args[0]);
            CppValue ev9 = lower_expr(e->args[1]);
            CppValue dv9 = lower_expr(e->args[2]);
            uint16_t paddr9 = rvalue_of(pv9);
            uint16_t eaddr9 = rvalue_of(ev9);
            uint16_t daddr9 = dv9.lvalue ? dv9.addr : dv9.wire;
            CppType pt9 = cpp_type_scalar(TY_VOID);
            pt9.ptr = 1;
            uint16_t eq9 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                                load_at(paddr9, &pt9, 0), load_at(eaddr9, &pt9, 0), 0);
            uint16_t eqc9 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                                 load_at(add_off(paddr9, 8), &pt9, 0),
                                 load_at(add_off(eaddr9, 8), &pt9, 0), 0);
            uint16_t alleq9 = node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, eq9, eqc9, 0);
            uint32_t else9 = cf_new_label(e->line);
            uint32_t done9 = cf_new_label(e->line);
            node(OP_BRZ, 0, 0, alleq9, WIRE_NONE, (int32_t)else9);
            {
                CppType stt9 = dv9.type;
                CppValue dv9c = dv9;
                smart_assign(paddr9, &stt9, dv9c, e->args[2], e->line);
            }
            emit_jump(done9);
            emit_label(else9);
            {
                CppType stt9 = dv9.type;
                CppValue pv9c = make_lvalue(paddr9, stt9);
                smart_assign(eaddr9, &stt9, pv9c, e->args[0], e->line);
            }
            emit_label(done9);
            (void)daddr9;
            return make_value(alleq9, cpp_type_scalar(TY_BOOL));
        }
        if (std_ok && e->nargs >= 1 &&
            (!strcmp(ql, "stod") || !strcmp(ql, "stof") || !strcmp(ql, "stold") ||
             !strcmp(ql, "stoi") || !strcmp(ql, "stol") || !strcmp(ql, "stoll") ||
             !strcmp(ql, "stoul") || !strcmp(ql, "stoull"))) {
            /* std::stod/stoi/... family over C strto* (wide literals are
             * stored as narrow bytes in this frontend) */
            bool is_float_fn = !strcmp(ql, "stod") || !strcmp(ql, "stof") || !strcmp(ql, "stold");
            bool is_unsigned_fn = !strcmp(ql, "stoul") || !strcmp(ql, "stoull");
            const char *cfn = is_float_fn ? (!strcmp(ql, "stof") ? "strtof" : "strtod")
                : !strcmp(ql, "stoi") || !strcmp(ql, "stol") ? "strtol"
                : !strcmp(ql, "stoll") ? "strtoll"
                : !strcmp(ql, "stoul") ? "strtoul" : "strtoull";
            CppType cpt = cpp_type_scalar(TY_I8);
            cpt.ptr = 1;
            CppValue sv = lower_expr(e->args[0]);
            uint16_t sptr = type_is_string(&sv.type)
                ? str_data_nonnull(sv.lvalue ? sv.addr : sv.wire)
                : rvalue_of(sv);
            uint32_t eoff = stack_alloc(8, 8);
            uint16_t eaddr = stack_addr(eoff);
            {
                CppType u64z = cpp_type_scalar(TY_U64);
                store_at(eaddr, &u64z, 0, const_int(0));
                store_at(add_off(eaddr, 0), &u64z, 0, const_int(0));
            }
            uint16_t raw;
            CppType rett;
            CppType ppt2 = cpp_type_scalar(TY_VOID);
            ppt2.ptr = 1;
            ppt2.ptr++;
            if (is_float_fn) {
                uint16_t aws[2] = {sptr, eaddr};
                CppType ats[2] = {cpt, ppt2};
                raw = emit_extern_call(cfn, aws, ats, 2, e->line);
                rett = cpp_type_scalar(!strcmp(ql, "stof") ? TY_F32 : TY_F64);
            } else {
                uint16_t aws[3] = {sptr, eaddr, const_int(10)};
                CppType ats[3] = {cpt, ppt2, cpp_type_scalar(TY_I32)};
                raw = emit_extern_call(cfn, aws, ats, 3, e->line);
                rett = cpp_type_scalar(is_unsigned_fn ? TY_U64 : TY_I64);
            }
            uint16_t endp = load_at(eaddr, &ppt2, 0);
            if (noemit == 0) {
                /* no conversion -> invalid_argument */
                uint16_t noconv = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, endp, sptr, 0);
                uint32_t bad_lbl = cf_new_label(e->line);
                uint32_t ok_lbl = cf_new_label(e->line);
                node(OP_BRNZ, 0, 0, noconv, WIRE_NONE, (int32_t)bad_lbl);
                emit_jump(ok_lbl);
                emit_label(bad_lbl);
                throw_std_exception("invalid_argument", "stod", e->line);
                emit_label(ok_lbl);
                /* range: errno == ERANGE or value outside target range */
                {
                    CppType i32t = cpp_type_scalar(TY_I32);
                    uint16_t elptr = emit_extern_call("__errno_location", NULL, NULL, 0, e->line);
                    uint16_t eptr = elptr;
                    uint16_t eval8 = load_at(eptr, &i32t, 0);
                    uint16_t is_er = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, eval8, const_int(34), 0);
                    uint16_t oor = is_er;
                    if (!strcmp(ql, "stoi")) {
                        uint16_t lo = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, raw, const_int(-2147483648LL), 0);
                        uint16_t hi = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT, raw, const_int(2147483647LL), 0);
                        oor = node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, is_er,
                                   node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, lo, hi, 0), 0);
                    } else if (!strcmp(ql, "stof")) {
                        CppType f64z = cpp_type_scalar(TY_F64);
                        uint16_t hi = node(OP_CMP, FLAG_PURE | FLAG_FLOAT | FLAG_BOOL, CC_GT, raw,
                                           const_f64(3.4028234663852886e38), 0);
                        uint16_t lo = node(OP_CMP, FLAG_PURE | FLAG_FLOAT | FLAG_BOOL, CC_LT, raw,
                                           const_f64(-3.4028234663852886e38), 0);
                        oor = node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, is_er,
                                   node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, lo, hi, 0), 0);
                        (void)f64z;
                    }
                    uint32_t bad2 = cf_new_label(e->line);
                    uint32_t ok2 = cf_new_label(e->line);
                    node(OP_BRNZ, 0, 0, oor, WIRE_NONE, (int32_t)bad2);
                    emit_jump(ok2);
                    emit_label(bad2);
                    throw_std_exception("out_of_range", "stod", e->line);
                    emit_label(ok2);
                }
            }
            /* idx out-param: stored only on success (libstdc++ leaves
             * it untouched when throwing) */
            if (e->nargs >= 2) {
                CppValue iv = lower_expr(e->args[1]);
                if (iv.type.ptr > 0) {
                    uint16_t diff = node(OP_SUB, FLAG_PURE, 0, endp, sptr, 0);
                    CppType u64z = cpp_type_scalar(TY_U64);
                    store_at(rvalue_of(iv), &u64z, 0, diff);
                }
            }
            return make_value(convert_wire(raw, &rett, &rett, e->line), rett);
        }
        if (std_ok && !strcmp(ql, "get") && callee->ntpl >= 1) {
            int saved_noemit3 = noemit;
            noemit++;
            CppValue pv = lower_expr(e->args[0]);
            noemit = saved_noemit3;
            if (type_is_pair_or_tuple(&pv.type)) {
                CppStruct *ts = &TU->structs[pv.type.struct_id];
                int idx = -1;
                if (callee->tpl_is_value && callee->tpl_is_value[0]) {
                    int64_t vv;
                    if (callee->tpl_exprs && callee->tpl_exprs[0] &&
                        const_eval_local(callee->tpl_exprs[0], &vv))
                        idx = (int)vv;
                } else if (callee->tpl_args) {
                    for (int i = 0; i < ts->nfields; i++) {
                        CppType ft = ts->fields[i].type;
                        CppType tt = callee->tpl_args[0];
                        ft.is_ref = 0;
                        tt.is_ref = 0;
                        if (type_same_key(&ft, &tt)) { idx = i; break; }
                    }
                }
                if (idx < 0 || idx >= ts->nfields)
                    cpp_die(e->line, "std::get index/type out of range for tuple");
                CppValue av = lower_expr(e->args[0]);
                uint16_t base = av.lvalue ? av.addr : av.wire;
                {
                    CppType ft = ts->fields[idx].type;
                    /* rvalue overloads: get<T>(tuple&&) returns T&& */
                    bool xvalue = false;
                    CppExpr *aa = e->args[0];
                    if (aa->kind == CE_CALL && aa->a &&
                        (aa->a->kind == CE_IDENT || aa->a->kind == CE_SCOPE_IDENT)) {
                        const char *mn3 = aa->a->name;
                        const char *ls3 = mn3;
                        for (const char *q = mn3; *q; q++)
                            if (q[0] == ':' && q[1] == ':') ls3 = q + 2;
                        xvalue = !strcmp(ls3, "move") || !strcmp(ls3, "forward");
                    } else if (aa->kind == CE_CAST && aa->type.is_ref && aa->type.ref_kind == 2) {
                        xvalue = true;
                    } else if (aa->kind == CE_CALL) {
                        xvalue = true; /* prvalue tuple temporary */
                    }
                    if (pv.type.is_const && !ft.is_ref) ft.is_const = 1;
                    if (xvalue && !ft.is_ref) { ft.is_ref = 1; ft.ref_kind = 2; }
                    else if (!xvalue && pv.type.is_const && !ft.is_ref) {
                        ft.is_const = 1;
                        ft.is_ref = 1;
                        ft.ref_kind = 1;
                    }
                    return make_lvalue(add_off(base, (int32_t)ts->fields[idx].offset), ft);
                }
            }
        } else if (std_ok && (!strcmp(ql, "make_tuple") ||
                              !strcmp(ql, "forward_as_tuple") || !strcmp(ql, "tie"))) {
            bool fwd = !strcmp(ql, "forward_as_tuple") || !strcmp(ql, "tie");
            CppType elems[16];
            int ne = e->nargs < 16 ? e->nargs : 16;
            for (int i = 0; i < ne; i++) {
                int saved_noemit4 = noemit;
                noemit++;
                CppValue pv = lower_expr(e->args[i]);
                noemit = saved_noemit4;
                CppType et = decay_type(&pv.type);
                et.is_ref = 0;
                et.template_param = -1;
                if (fwd) { et.is_ref = 1; et.ref_kind = 1; }
                elems[i] = et;
            }
            int sid2 = cpp_make_tuple_struct_for(elems, ne);
            CppStruct *ts = &TU->structs[sid2];
            CppType tt = cpp_type_scalar(TY_VOID);
            tt.struct_id = sid2;
            uint32_t tsz = cpp_type_size(&tt);
            uint32_t toff = stack_alloc(tsz ? tsz : 8, cpp_type_align(&tt));
            uint16_t taddr = stack_addr(toff);
            zero_fill(taddr, tsz, e->line);
            for (int i = 0; i < ne; i++) {
                CppType *fti = &ts->fields[i].type;
                if (fti->is_ref && fti->struct_id >= 0 &&
                    TU->structs[fti->struct_id].nfields == 0)
                    continue; /* std::ignore placeholder */
                seq_store_field_init(add_off(taddr, (int32_t)ts->fields[i].offset),
                                     fti, e->args[i], e->line);
            }
            return make_value(taddr, tt);
        } else if (std_ok && !strcmp(ql, "tuple_cat") && e->nargs >= 1) {
            CppType elems[32];
            int ne = 0;
            bool okall = true;
            for (int a = 0; a < e->nargs && okall; a++) {
                int saved_noemit5 = noemit;
                noemit++;
                CppValue pv = lower_expr(e->args[a]);
                noemit = saved_noemit5;
                if (!type_is_pair_or_tuple(&pv.type)) { okall = false; break; }
                CppStruct *ss2 = &TU->structs[pv.type.struct_id];
                for (int i = 0; i < ss2->nfields && ne < 32; i++)
                    elems[ne++] = ss2->fields[i].type;
            }
            if (okall) {
                int sid2 = cpp_make_tuple_struct_for(elems, ne);
                CppStruct *ts = &TU->structs[sid2];
                CppType tt = cpp_type_scalar(TY_VOID);
                tt.struct_id = sid2;
                uint32_t tsz = cpp_type_size(&tt);
                uint32_t toff = stack_alloc(tsz ? tsz : 8, cpp_type_align(&tt));
                uint16_t taddr = stack_addr(toff);
                zero_fill(taddr, tsz, e->line);
                int di = 0;
                for (int a = 0; a < e->nargs; a++) {
                    CppValue av = lower_expr(e->args[a]);
                    uint16_t sbase = av.lvalue ? av.addr : av.wire;
                    CppStruct *ss2 = &TU->structs[av.type.struct_id];
                    for (int i = 0; i < ss2->nfields; i++, di++)
                        tuple_copy_field(add_off(taddr, (int32_t)ts->fields[di].offset),
                                         &ts->fields[di].type,
                                         add_off(sbase, (int32_t)ss2->fields[i].offset),
                                         &ss2->fields[i].type, e->line);
                }
                return make_value(taddr, tt);
            }
        }
    }
    if (callee->kind == CE_MEMBER) {
        bool arrow = callee->name[0] == '-';
        const char *mname = callee->name + (arrow ? 2 : 1);
        CppType argt2[128];
        for (int i = 0; i < e->nargs; i++) {
            noemit++;
            CppValue v = lower_expr(e->args[i]);
            noemit--;
            argt2[i] = v.type;
        }
        uint16_t addr;
        int sid;
        if (!arrow && (callee->a->kind == CE_IDENT || callee->a->kind == CE_SCOPE_IDENT) &&
            !var_lookup_scoped(callee->a->name)) {
            /* static call through a type name (Alias::fn(), Clock::now()) */
            CppType ct9;
            const char *nmq9 = callee->a->name;
            if (nmq9[0] == ':' && nmq9[1] == ':') nmq9 += 2;
            if (resolve_type_text(nmq9, &ct9) && ct9.struct_id >= 0 && ct9.ptr == 0) {
                CppFunction *sm9 = find_method_full(ct9.struct_id, mname, argt2, e->nargs, 0, NULL);
                if (sm9 && sm9->is_static_member) {
                    if (noemit > 0) return make_value(WIRE_NONE, sm9->ret);
                    uint16_t w9 = invoke_free_exprs(sm9, e->args, e->nargs, 0, false, e->line);
                    return wrap_call_result(sm9, w9, e->line);
                }
            }
        }
        if (!arrow && (callee->a->kind == CE_IDENT || callee->a->kind == CE_SCOPE_IDENT)) {
            const char *bn9 = last_component(callee->a->name);
            if ((!strcmp(bn9, "cout") || !strcmp(bn9, "cerr") ||
                 !strcmp(bn9, "clog") || !strcmp(bn9, "cin")) &&
                !var_lookup_scoped(callee->a->name)) {
                CppType pt9 = cpp_type_scalar(TY_VOID);
                pt9.ptr = 1;
                if (!strcmp(mname, "rdbuf")) {
                    if (noemit > 0) return make_value(WIRE_NONE, pt9);
                    uint16_t slot9 = io_rdbuf_slot_addr(bn9, e->line);
                    uint16_t cur9 = load_at(slot9, &pt9, 0);
                    uint16_t def9 = io_default_buf_addr(e->line);
                    uint16_t is0 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, cur9, const_int(0), 0);
                    uint16_t old9 = node3(OP_MUX, FLAG_PURE, 0, def9, cur9, is0, 0);
                    if (e->nargs == 1) {
                        CppValue av9 = lower_expr(e->args[0]);
                        store_at(slot9, &pt9, 0, rvalue_of(av9));
                    }
                    return make_value(old9, pt9);
                }
                if (!strcmp(mname, "flush") && e->nargs == 0) {
                    if (noemit > 0) return make_value(WIRE_NONE, pt9);
                    uint16_t aws9[1] = {const_int(0)};
                    CppType ats9[1] = {pt9};
                    emit_extern_call("fflush", aws9, ats9, 1, e->line);
                    return make_value(io_default_buf_addr(e->line), pt9);
                }
            }
        }
        if (arrow) {
            CppValue pv = lower_expr(callee->a);
            if (type_is_smart_ptr(&pv.type) &&
                strcmp(mname, "get") && strcmp(mname, "use_count") &&
                strcmp(mname, "reset") && strcmp(mname, "release") &&
                strcmp(mname, "lock") && strcmp(mname, "expired")) {
                /* pointee member call: this = stored pointer */
                CppType et = smart_elem_type(&pv.type);
                sid = et.struct_id;
                addr = sp_load_ptr_field(rvalue_of(pv));
            } else {
                CppType et = elem_type(&pv.type);
                sid = et.struct_id;
                addr = rvalue_of(pv);
            }
        } else if (callee->a->kind == CE_IDENT || callee->a->kind == CE_SCOPE_IDENT ||
                   callee->a->kind == CE_INDEX || callee->a->kind == CE_MEMBER ||
                   callee->a->kind == CE_TERN ||
                   (callee->a->kind == CE_UN && callee->a->op == TOP_STAR)) {
            CppValue lv = lower_lvalue(callee->a);
            sid = lv.type.struct_id;
            addr = lv.addr;
        } else {
            /* prvalue base (e.g. a temporary): its wire is its address */
            CppValue ev = lower_expr(callee->a);
            sid = ev.type.struct_id;
            addr = ev.lvalue ? ev.addr : ev.wire;
        }
        if (sid < 0) {
            cpp_die(e->line, "member call on a non-struct value");
        }
        if (TU->structs[sid].is_stringstream) {
            CppType chart2 = str_elem_type();
            CppType u64z9 = cpp_type_scalar(TY_U64);
            if (!strcmp(mname, "tellp") && e->nargs == 0)
                return make_value(ss_load_putpos(addr), u64z9);
            if (!strcmp(mname, "tellg") && e->nargs == 0)
                return make_value(ss_load_pos(addr), u64z9);
            if ((!strcmp(mname, "seekp") || !strcmp(mname, "seekg")) && e->nargs >= 1) {
                bool is_put = !strcmp(mname, "seekp");
                CppValue pv9 = lower_expr(e->args[0]);
                uint16_t pos9 = convert_wire(rvalue_of(pv9), &pv9.type, &u64z9, e->line);
                uint16_t target9 = pos9;
                if (e->nargs >= 2) {
                    CppValue dv9 = lower_expr(e->args[1]);
                    uint16_t dir9 = convert_wire(rvalue_of(dv9), &dv9.type, &u64z9, e->line);
                    uint16_t cur9 = is_put ? ss_load_putpos(addr) : ss_load_pos(addr);
                    uint16_t from_cur = node(OP_ADD, FLAG_PURE, 0, cur9, pos9, 0);
                    uint16_t from_end = node(OP_ADD, FLAG_PURE, 0, vec_load_size(addr), pos9, 0);
                    uint16_t is_cur = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, dir9, const_int(1), 0);
                    uint16_t is_end = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, dir9, const_int(2), 0);
                    target9 = node3(OP_MUX, FLAG_PURE, 0, from_end, pos9, is_end, 0);
                    target9 = node3(OP_MUX, FLAG_PURE, 0, from_cur, target9, is_cur, 0);
                }
                if (is_put)
                    ss_store_putpos(addr, target9);
                else
                    ss_store_pos(addr, target9);
                CppType rt9 = cpp_type_scalar(TY_VOID);
                rt9.struct_id = sid;
                rt9.template_param = -1;
                return make_value(addr, rt9);
            }
            if (!strcmp(mname, "rdstate") && e->nargs == 0)
                return make_value(ss_load_state(addr), cpp_type_scalar(TY_I32));
            if (!strcmp(mname, "good") && e->nargs == 0)
                return make_value(node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, ss_load_state(addr), const_int(0), 0), cpp_type_scalar(TY_BOOL));
            if (!strcmp(mname, "eof") && e->nargs == 0)
                return make_value(node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, node(OP_AND, FLAG_PURE, 0, ss_load_state(addr), const_int(2), 0), const_int(0), 0), cpp_type_scalar(TY_BOOL));
            if (!strcmp(mname, "fail") && e->nargs == 0)
                return make_value(node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, node(OP_AND, FLAG_PURE, 0, ss_load_state(addr), const_int(5), 0), const_int(0), 0), cpp_type_scalar(TY_BOOL));
            if (!strcmp(mname, "bad") && e->nargs == 0)
                return make_value(node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, node(OP_AND, FLAG_PURE, 0, ss_load_state(addr), const_int(1), 0), const_int(0), 0), cpp_type_scalar(TY_BOOL));
            if ((!strcmp(mname, "clear") && e->nargs <= 1) || (!strcmp(mname, "setstate") && e->nargs == 1)) {
                uint16_t nv9 = const_int(0);
                if (e->nargs == 1) {
                    CppValue av9 = lower_expr(e->args[0]);
                    nv9 = convert_wire(rvalue_of(av9), &av9.type, &u64z9, e->line);
                }
                if (!strcmp(mname, "setstate"))
                    ss_set_state_bits(addr, nv9);
                else
                    ss_store_state(addr, nv9);
                return make_value(addr, TU->structs[sid].is_stringstream ? cpp_type_scalar(TY_VOID) : u64z9);
            }
            if (!strcmp(mname, "rdbuf") && e->nargs == 0) {
                CppType rtp = cpp_type_scalar(TY_VOID);
                rtp.struct_id = sid;
                rtp.ptr = 1;
                rtp.template_param = -1;
                CppType pt9 = cpp_type_scalar(TY_VOID);
                pt9.ptr = 1;
                uint16_t stored9 = load_at(add_off(addr, 40), &pt9, 0);
                uint32_t done9 = cf_new_label(e->line);
                uint16_t isn9 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, stored9, const_int(0), 0);
                node(OP_BRNZ, 0, 0, isn9, WIRE_NONE, (int32_t)done9);
                stored9 = addr;
                emit_label(done9);
                return make_value(stored9, rtp);
            }
            if (!strcmp(mname, "set_rdbuf") && e->nargs == 1) {
                CppType pt9 = cpp_type_scalar(TY_VOID);
                pt9.ptr = 1;
                CppValue av9 = lower_expr(e->args[0]);
                store_at(add_off(addr, 40), &pt9, 0, rvalue_of(av9));
                return make_value(addr, TU->structs[sid].is_stringstream ? cpp_type_scalar(TY_VOID) : cpp_type_scalar(TY_U64));
            }
            if (!strcmp(mname, "imbue") && e->nargs == 1) {
                (void)lower_expr(e->args[0]);
                return make_value(addr, cpp_type_scalar(TY_VOID));
            }
            if (!strcmp(mname, "str") && e->nargs == 0) {
                uint32_t tsz = 24; /* string layout */
                uint32_t toff = stack_alloc(tsz ? tsz : 24, 8);
                uint16_t taddr = stack_addr(toff);
                zero_fill(taddr, tsz ? tsz : 24, e->line);
                vec_copy_assign(taddr, addr, &chart2, e->line);
                CppType rt = cpp_type_scalar(TY_VOID);
                rt.struct_id = cpp_make_string_struct_for();
                return make_value(taddr, rt);
            }
            if (!strcmp(mname, "str") && e->nargs == 1) {
                CppValue av = lower_expr(e->args[0]);
                if (av.type.ptr > 0 && av.type.base == TY_I8)
                    str_assign_cstr(addr, rvalue_of(av), e->line);
                else
                    vec_copy_assign(addr, av.lvalue ? av.addr : av.wire, &chart2, e->line);
                ss_store_pos(addr, const_int(0));
                {
                    CppType rt = cpp_type_scalar(TY_VOID);
                    rt.struct_id = sid;
                    return make_value(addr, rt);
                }
            }
        }
        if (TU->structs[sid].is_bitref) {
            if (!strcmp(mname, "flip") && e->nargs == 0) {
                CppType pt2 = cpp_type_scalar(TY_VOID);
                pt2.ptr = 1;
                CppType u64t = cpp_type_scalar(TY_U64);
                uint16_t wp = load_at(addr, &pt2, 0);
                uint16_t mask = load_at(addr, &u64t, 8);
                uint16_t word = load_at(wp, &u64t, 0);
                store_at(wp, &u64t, 0, node(OP_XOR, FLAG_PURE, 0, word, mask, 0));
                CppType prt = cpp_type_scalar(TY_VOID);
                prt.struct_id = sid;
                return make_lvalue(addr, prt);
            }
            cpp_die(e->line, "unsupported bitset proxy method '%s'", mname);
        }
        if (TU->structs[sid].is_string) {
            cur_core_uses_vector = true;
            return lower_string_method_call(sid, addr, mname, e->args, e->nargs, e->line);
        }
        if (TU->structs[sid].is_vector) {
            cur_core_uses_vector = true;
            return lower_vector_method_call(sid, addr, mname, e->args, e->nargs, e->line);
        }
        if (TU->structs[sid].is_wconv) {
            CppType u64z = cpp_type_scalar(TY_U64);
            if (!strcmp(mname, "rdbuf") && e->nargs == 1) {
                CppType pt9 = cpp_type_scalar(TY_VOID);
                pt9.ptr = 1;
                CppValue av9 = lower_expr(e->args[0]);
                store_at(add_off(addr, 8), &pt9, 0, rvalue_of(av9));
                return make_value(const_int(0), cpp_type_scalar(TY_VOID));
            }
            if (!strcmp(mname, "rdbuf") && e->nargs == 0) {
                CppType pt9 = cpp_type_scalar(TY_VOID);
                pt9.ptr = 1;
                pt9.template_param = -1;
                return make_value(load_at(add_off(addr, 8), &pt9, 0), pt9);
            }
            if (!strcmp(mname, "state") && e->nargs == 0) {
                int msid9 = -1;
                for (int i9 = 0; i9 < TU->nstruct; i9++)
                    if (strstr(TU->structs[i9].name, "mbstate_t")) { msid9 = i9; break; }
                if (msid9 < 0) cpp_die(e->line, "std::mbstate_t type not available");
                CppType mt9 = cpp_type_scalar(TY_VOID);
                mt9.struct_id = msid9;
                mt9.template_param = -1;
                uint32_t sz9 = cpp_type_size(&mt9);
                uint32_t off9 = stack_alloc(sz9 ? sz9 : 8, cpp_type_align(&mt9));
                uint16_t a9 = stack_addr(off9);
                zero_fill(a9, sz9 ? sz9 : 8, e->line);
                return make_value(a9, mt9);
            }
            if (!strcmp(mname, "converted") && e->nargs == 0)
                return make_value(load_at(addr, &u64z, 0), u64z);
            if ((!strcmp(mname, "to_bytes") || !strcmp(mname, "from_bytes") ||
                 !strcmp(mname, "convert")) && e->nargs >= 1) {
                CppValue sv = lower_expr(e->args[0]);
                uint32_t tsz = 24;
                uint32_t toff = stack_alloc(tsz, 8);
                uint16_t taddr = stack_addr(toff);
                zero_fill(taddr, tsz, e->line);
                uint16_t inlen9 = const_int(1);
                if (e->args[0]->kind == CE_STR) {
                    /* literal: wire is the data pointer, not a string object */
                    inlen9 = const_int((int64_t)e->args[0]->slen);
                    if (type_is_string(&sv.type))
                        str_assign_cstr(taddr, sv.wire, e->line);
                } else if (type_is_string(&sv.type)) {
                    CppType chart9 = str_elem_type();
                    uint16_t ssrc9 = sv.lvalue ? sv.addr : sv.wire;
                    vec_copy_assign(taddr, ssrc9, &chart9, e->line);
                    inlen9 = vec_load_size(ssrc9);
                }
                /* converted(): input element count of the last call */
                store_at(addr, &u64z, 0, inlen9);
                CppType rt9 = type_is_string(&sv.type) ? sv.type : cpp_type_scalar(TY_VOID);
                if (!type_is_string(&sv.type)) rt9.struct_id = cpp_make_string_struct_for();
                rt9.template_param = -1;
                return make_value(taddr, rt9);
            }
            cpp_die(e->line, "unsupported wstring_convert member '%s'", mname);
        }
        if (TU->structs[sid].is_shared_ptr || TU->structs[sid].is_unique_ptr ||
            TU->structs[sid].is_weak_ptr) {
            CppStruct *ss9 = &TU->structs[sid];
            CppType et9 = ss9->vec_elem;
            et9.ndims = 0;
            et9.dims[0] = 0;
            CppType pt9 = et9;
            pt9.is_ref = 0;
            pt9.ref_kind = 0;
            pt9.ptr = 1;
            CppType u64z = cpp_type_scalar(TY_U64);
            uint16_t p9 = sp_load_ptr_field(addr);
            if (!strcmp(mname, "get") && e->nargs == 0)
                return make_value(p9, pt9);
            if (!strcmp(mname, "use_count") && e->nargs == 0) {
                if (ss9->is_unique_ptr)
                    return make_value(node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, p9, const_int(0), 0), u64z);
                uint16_t ctrl9 = sp_load_ctrl(addr);
                uint32_t scslot = stack_alloc(8, 8);
                store_at(stack_addr(scslot), &u64z, 0, const_int(0));
                uint32_t done9 = cf_new_label(e->line);
                uint16_t isn9 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, ctrl9, const_int(0), 0);
                node(OP_BRNZ, 0, 0, isn9, WIRE_NONE, (int32_t)done9);
                store_at(stack_addr(scslot), &u64z, 0, load_at(ctrl9, &u64z, 0));
                emit_label(done9);
                return make_value(load_at(stack_addr(scslot), &u64z, 0), u64z);
            }
            if (!strcmp(mname, "reset") && e->nargs == 0) {
                CppType tt9 = cpp_type_scalar(TY_VOID);
                tt9.struct_id = sid;
                tt9.template_param = -1;
                if (ss9->is_shared_ptr) sp_decref_shared_addr(addr, &tt9, e->line);
                else if (ss9->is_weak_ptr) sp_decref_weak_addr(addr, &tt9, e->line);
                else sp_destroy_unique_addr(addr, &tt9, e->line);
                sp_store_ptr_field(addr, const_int(0));
                sp_store_ctrl(addr, const_int(0));
                return make_value(const_int(0), cpp_type_scalar(TY_VOID));
            }
            if (!strcmp(mname, "reset") && e->nargs == 1) {
                CppType tt9 = cpp_type_scalar(TY_VOID);
                tt9.struct_id = sid;
                tt9.template_param = -1;
                if (ss9->is_shared_ptr) sp_decref_shared_addr(addr, &tt9, e->line);
                else if (ss9->is_weak_ptr) sp_decref_weak_addr(addr, &tt9, e->line);
                else sp_destroy_unique_addr(addr, &tt9, e->line);
                sp_store_ptr_field(addr, const_int(0));
                sp_store_ctrl(addr, const_int(0));
                CppValue av9 = lower_expr(e->args[0]);
                smart_adopt_ptr(addr, &tt9, rvalue_of(av9), e->line);
                return make_value(const_int(0), cpp_type_scalar(TY_VOID));
            }
            if (!strcmp(mname, "release") && ss9->is_unique_ptr && e->nargs == 0) {
                store_at(add_off(addr, 8), &u64z, 0, const_int(0));
                uint16_t rv9 = p9;
                sp_store_ptr_field(addr, const_int(0));
                return make_value(rv9, pt9);
            }
            if (!strcmp(mname, "expired") && ss9->is_weak_ptr && e->nargs == 0) {
                uint16_t ctrl9 = sp_load_ctrl(addr);
                uint16_t sc9 = load_at(ctrl9, &u64z, 0);
                uint16_t dead9 = node(OP_OR, FLAG_PURE | FLAG_BOOL, 0,
                    node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, ctrl9, const_int(0), 0),
                    node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, sc9, const_int(0), 0), 0);
                return make_value(dead9, cpp_type_scalar(TY_BOOL));
            }
            if (!strcmp(mname, "lock") && ss9->is_weak_ptr && e->nargs == 0) {
                extern int cpp_make_smart_ptr_for(const char *kind, CppType elem);
                uint32_t toff9 = stack_alloc(16, 8);
                uint16_t taddr9 = stack_addr(toff9);
                zero_fill(taddr9, 16, e->line);
                CppType st9 = cpp_type_scalar(TY_VOID);
                st9.struct_id = cpp_make_smart_ptr_for("shared_ptr", ss9->vec_elem);
                st9.template_param = -1;
                uint16_t ctrl9 = sp_load_ctrl(addr);
                CppType u64q = cpp_type_scalar(TY_U64);
                uint16_t strong9 = load_at(ctrl9, &u64q, 0);
                uint32_t done9 = cf_new_label(e->line);
                uint16_t dead9 = node(OP_OR, FLAG_PURE | FLAG_BOOL, 0,
                    node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, ctrl9, const_int(0), 0),
                    node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, strong9, const_int(0), 0), 0);
                node(OP_BRNZ, 0, 0, dead9, WIRE_NONE, (int32_t)done9);
                sp_incref(ctrl9, 0, e->line);
                sp_store_ptr_field(taddr9, p9);
                sp_store_ctrl(taddr9, ctrl9);
                emit_label(done9);
                return make_value(taddr9, st9);
            }
            cpp_die(e->line, "unsupported smart pointer member '%s'", mname);
        }
        if (TU->structs[sid].is_regex) {
            CppType u64z = cpp_type_scalar(TY_U64);
            if (!strcmp(mname, "flags") && e->nargs == 0)
                return make_value(load_at(add_off(addr, 24), &u64z, 0), cpp_type_scalar(TY_I32));
            if (!strcmp(mname, "mark_count") && e->nargs == 0)
                return make_value(load_at(add_off(addr, 32), &u64z, 0), cpp_type_scalar(TY_I32));
            if (!strcmp(mname, "swap") && e->nargs == 1) {
                CppValue ov = lower_expr(e->args[0]);
                uint16_t oa = ov.lvalue ? ov.addr : ov.wire;
                uint32_t toff = stack_alloc(48, 8);
                uint16_t ta = stack_addr(toff);
                node(OP_MEM_BLOCK, 0, 0, ta, addr, 48);
                node(OP_MEM_BLOCK, 0, 0, addr, oa, 48);
                node(OP_MEM_BLOCK, 0, 0, oa, ta, 48);
                return make_value(const_int(0), cpp_type_scalar(TY_VOID));
            }
            if (!strcmp(mname, "assign") && e->nargs >= 1) {
                zero_fill(addr, 48, e->line);
                regex_construct_into(addr, e->args, e->nargs, e->line);
                CppType rt2 = cpp_type_scalar(TY_VOID);
                rt2.struct_id = sid;
                rt2.template_param = -1;
                return make_lvalue(addr, rt2);
            }
            cpp_die(e->line, "unsupported regex member '%s'", mname);
        }
        if (TU->structs[sid].is_match_results) {
            CppType u64z = cpp_type_scalar(TY_U64);
            if (!strcmp(mname, "size") && e->nargs == 0)
                return make_value(load_at(add_off(addr, 24), &u64z, 0), u64z);
            if (!strcmp(mname, "empty") && e->nargs == 0) {
                uint16_t eqw = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                                    load_at(add_off(addr, 24), &u64z, 0), const_int(0), 0);
                return make_value(eqw, cpp_type_scalar(TY_BOOL));
            }
            if (!strcmp(mname, "swap") && e->nargs == 1) {
                CppValue ov = lower_expr(e->args[0]);
                uint16_t oa = ov.lvalue ? ov.addr : ov.wire;
                uint32_t toff = stack_alloc(288, 8);
                uint16_t ta = stack_addr(toff);
                node(OP_MEM_BLOCK, 0, 0, ta, addr, 288);
                node(OP_MEM_BLOCK, 0, 0, addr, oa, 288);
                node(OP_MEM_BLOCK, 0, 0, oa, ta, 288);
                return make_value(const_int(0), cpp_type_scalar(TY_VOID));
            }
            if ((!strcmp(mname, "str") || !strcmp(mname, "operator[]")) && e->nargs >= 1) {
                /* handled in CE_INDEX / below via index arg forms */
                cpp_die(e->line, "match_results::str(i) is not supported yet");
            }
            cpp_die(e->line, "unsupported match_results member '%s'", mname);
        }
        if (TU->structs[sid].is_typeinfo) {
            CppType u64t = cpp_type_scalar(TY_U64);
            if (!strcmp(mname, "name") && e->nargs == 0) {
                CppType cpt = cpp_type_scalar(TY_I8);
                cpt.ptr = 1;
                return make_value(load_at(addr, &cpt, 0), cpt);
            }
            if (!strcmp(mname, "hash_code") && e->nargs == 0) {
                return make_value(load_at(addr, &u64t, 8), u64t);
            }
            cpp_die(e->line, "unsupported type_info method '%s'", mname);
        }
        if (TU->structs[sid].is_bitset) {
            return lower_bitset_method_call(sid, addr, mname, e->args, e->nargs, e->line);
        }
        if (TU->structs[sid].is_initializer_list) {
            CppType *elem = &TU->structs[sid].vec_elem;
            CppType ept = vec_data_type(elem);
            if ((!strcmp(mname, "begin") || !strcmp(mname, "cbegin")) && e->nargs == 0)
                return make_value(vec_load_data(addr, elem), ept);
            if ((!strcmp(mname, "end") || !strcmp(mname, "cend")) && e->nargs == 0) {
                uint16_t off = scale_index(vec_load_size(addr), cpp_type_size(elem));
                return make_value(node(OP_ADD, FLAG_PURE, 0, vec_load_data(addr, elem), off, 0), ept);
            }
            if (!strcmp(mname, "size") && e->nargs == 0)
                return make_value(vec_load_size(addr), cpp_type_scalar(TY_U64));
            cpp_die(e->line, "unsupported initializer_list method '%s'", mname);
        }
        if (TU->structs[sid].is_list || TU->structs[sid].is_set ||
            TU->structs[sid].is_map || TU->structs[sid].is_forward_list ||
            TU->structs[sid].is_deque || TU->structs[sid].is_queue ||
            TU->structs[sid].is_stack || TU->structs[sid].is_priority_queue) {
            return lower_seq_method_call(sid, addr, mname, e->args, e->nargs, e->line);
        }
        if (TU->structs[sid].is_complex) {
            CppStruct *csx = &TU->structs[sid];
            CppType elem = csx->vec_elem;
            if ((!strcmp(mname, "real") || !strcmp(mname, "imag")) && e->nargs == 0) {
                uint32_t foff = csx->fields[!strcmp(mname, "real") ? 0 : 1].offset;
                return make_lvalue(add_off(addr, (int32_t)foff), elem);
            }
            if (!strcmp(mname, "conj") && e->nargs == 0) {
                uint32_t sz = cpp_type_size(&elem) * 2;
                uint32_t toff = stack_alloc(sz ? sz : 16, cpp_type_align(&elem));
                uint16_t taddr = stack_addr(toff);
                zero_fill(taddr, sz, e->line);
                store_at(add_off(taddr, (int32_t)csx->fields[0].offset), &elem, 0,
                         load_at(add_off(addr, (int32_t)csx->fields[0].offset), &elem, 0));
                CppType dt4;
                uint16_t imw = load_at(add_off(addr, (int32_t)csx->fields[1].offset), &elem, 0);
                uint16_t nim = type_is_float(&elem)
                    ? binop_wire(TOP_MINUS, elem.base == TY_F32 ? const_f32(0.0f) : const_f64(0.0),
                                 &elem, imw, &elem, &dt4, e->line)
                    : binop_wire(TOP_MINUS, const_int(0), &elem, imw, &elem, &dt4, e->line);
                store_at(add_off(taddr, (int32_t)csx->fields[1].offset), &elem, 0, nim);
                CppType rt4 = cpp_type_scalar(TY_VOID);
                rt4.struct_id = sid;
                rt4.template_param = -1;
                return make_value(taddr, rt4);
            }
            if (!strcmp(mname, "norm") && e->nargs == 0) {
                CppType dt5;
                uint16_t rw = load_at(add_off(addr, (int32_t)csx->fields[0].offset), &elem, 0);
                uint16_t iw = load_at(add_off(addr, (int32_t)csx->fields[1].offset), &elem, 0);
                uint16_t rr = binop_wire(TOP_STAR, rw, &elem, rw, &elem, &dt5, e->line);
                uint16_t ii = binop_wire(TOP_STAR, iw, &elem, iw, &elem, &dt5, e->line);
                CppType rt5;
                uint16_t sw = binop_wire(TOP_PLUS, rr, &elem, ii, &elem, &rt5, e->line);
                return make_value(sw, elem);
            }
            cpp_die(e->line, "unsupported complex member '%s'", mname);
        }
        if (TU->structs[sid].is_array) {
            resolve_array_struct_dims(sid, e->line, true);
            CppType *elem = &TU->structs[sid].vec_elem;
            if (!strcmp(mname, "size") && e->nargs == 0)
                return make_value(const_int(TU->structs[sid].fields[0].type.dims[0]),
                                  cpp_type_scalar(TY_U64));
            if (!strcmp(mname, "empty") && e->nargs == 0)
                return make_value(const_int(TU->structs[sid].fields[0].type.dims[0] == 0),
                                  cpp_type_scalar(TY_BOOL));
            if (!strcmp(mname, "data") && e->nargs == 0)
                return make_value(addr, vec_data_type(elem));
            if ((!strcmp(mname, "begin") || !strcmp(mname, "cbegin")) && e->nargs == 0)
                return make_value(addr, vec_data_type(elem));
            if ((!strcmp(mname, "end") || !strcmp(mname, "cend")) && e->nargs == 0) {
                uint32_t bytes = cpp_type_size(elem) *
                    (uint32_t)TU->structs[sid].fields[0].type.dims[0];
                return make_value(add_off(addr, (int32_t)bytes), vec_data_type(elem));
            }
            if ((!strcmp(mname, "rbegin") || !strcmp(mname, "crbegin")) && e->nargs == 0) {
                uint32_t bytes = cpp_type_size(elem) *
                    (uint32_t)TU->structs[sid].fields[0].type.dims[0];
                uint16_t rp = add_off(addr, (int32_t)bytes - (int32_t)cpp_type_size(elem));
                return make_reviter_value(rp, elem, e->line);
            }
            if ((!strcmp(mname, "rend") || !strcmp(mname, "crend")) && e->nargs == 0) {
                uint16_t rp = add_off(addr, -(int32_t)cpp_type_size(elem));
                return make_reviter_value(rp, elem, e->line);
            }
            if (!strcmp(mname, "swap") && e->nargs == 1) {
                CppValue ov = lower_expr(e->args[0]);
                uint16_t oaddr = ov.lvalue ? ov.addr : ov.wire;
                if (ov.type.struct_id != sid)
                    cpp_die(e->line, "array::swap argument type mismatch");
                int64_t nn = TU->structs[sid].fields[0].type.dims[0];
                uint32_t esz = cpp_type_size(elem);
                uint32_t toff2 = stack_alloc(esz ? esz : 8, cpp_type_align(elem));
                uint16_t taddr2 = stack_addr(toff2);
                for (int64_t ii = 0; ii < nn; ii++) {
                    uint16_t a1 = add_off(addr, (int32_t)(ii * (int64_t)esz));
                    uint16_t a2 = add_off(oaddr, (int32_t)(ii * (int64_t)esz));
                    store_at(taddr2, elem, 0, load_at(a1, elem, 0));
                    store_at(a1, elem, 0, load_at(a2, elem, 0));
                    store_at(a2, elem, 0, load_at(taddr2, elem, 0));
                }
                return make_value(const_int(0), cpp_type_scalar(TY_VOID));
            }
            cpp_die(e->line, "array member '%s' is not supported yet", mname);
        }
        if (TU->structs[sid].is_function_builtin || TU->structs[sid].is_packaged_task ||
            TU->structs[sid].is_bind_builtin || TU->structs[sid].is_memfn_builtin ||
            TU->structs[sid].is_refwrap) {
            CppStruct *ms9 = &TU->structs[sid];
            CppType bt9 = cpp_type_scalar(TY_VOID);
            bt9.struct_id = sid;
            bt9.template_param = -1;
            CppType u64z9 = cpp_type_scalar(TY_U64);
            CppType pt9 = cpp_type_scalar(TY_VOID);
            pt9.ptr = 1;
            if (ms9->is_refwrap && !strcmp(mname, "get")) {
                /* lvalue of the referred-to type (ref stripped, as with
                 * all lvalue results: addr is the referent address) */
                CppType rt9 = ms9->vec_elem;
                rt9.is_ref = 0;
                rt9.ref_kind = 0;
                uint16_t pw9 = load_at(addr, &pt9, 0);
                return make_lvalue(pw9, rt9);
            }
            if (!strcmp(mname, "operator()")) {
                if (ms9->is_refwrap) {
                    CppType et9 = ms9->vec_elem;
                    et9.is_ref = 0;
                    et9.ref_kind = 0;
                    uint16_t pw9 = load_at(addr, &pt9, 0);
                    if (et9.fn_sig > 0) {
                        CppFnSig sig9 = TU->fn_sigs[et9.fn_sig - 1];
                        uint16_t pw2[128];
                        CppType pt2[128];
                        int np9 = fn_prep_expr_args(&sig9, e->args, e->nargs, e->line, pw2, pt2);
                        bool rs9 = sig9.ret.struct_id >= 0 && sig9.ret.ptr == 0 &&
                                   sig9.ret.ndims == 0 && !sig9.ret.is_ref;
                        uint16_t out9 = WIRE_NONE;
                        uint32_t res9 = stack_alloc(8, 8);
                        if (rs9) {
                            uint32_t rsz9 = cpp_type_size(&sig9.ret);
                            uint32_t ooff9 = stack_alloc(rsz9 ? rsz9 : 8, cpp_type_align(&sig9.ret));
                            out9 = stack_addr(ooff9);
                        }
                        fn_emit_call_prepared(&sig9, pw9, WIRE_NONE, pw2, pt2, np9,
                                              e->line, out9, res9);
                        if (rs9) return make_value(out9, sig9.ret);
                        CppType rt9 = sig9.ret;
                        rt9.is_ref = 0;
                        rt9.ref_kind = 0;
                        return make_value(load_at(stack_addr(res9), &rt9, 0), sig9.ret);
                    }
                    CppType argt9[128];
                    for (int ai9 = 0; ai9 < e->nargs && ai9 < 128; ai9++) {
                        int sn9 = noemit;
                        noemit++;
                        CppValue av9 = lower_expr(e->args[ai9]);
                        noemit = sn9;
                        argt9[ai9] = av9.type;
                    }
                    int fowner9 = -1;
                    CppFunction *method9 = find_method_full(et9.struct_id, "operator()",
                                                            argt9, e->nargs, 0, &fowner9);
                    if (!method9)
                        method9 = try_member_template(et9.struct_id, "operator()", argt9,
                                                      e->nargs, e->args, callee, e->line);
                    if (!method9)
                        cpp_die(e->line, "reference_wrapper: no viable operator()");
                    uint16_t w9 = call_method_fn_sid(method9,
                        adjust_this(pw9, et9.struct_id, fowner9 >= 0 ? fowner9 : et9.struct_id),
                        e->args, e->nargs, e->line, et9.struct_id);
                    return wrap_call_result(method9, w9, e->line);
                }
                if (ms9->is_bind_builtin)
                    return bind_invoke(addr, &bt9, e->args, e->nargs, e->line);
                if (ms9->is_memfn_builtin)
                    return mem_fn_invoke(addr, &bt9, e->args, e->nargs, e->line);
                if (ms9->is_packaged_task)
                    return packaged_invoke(addr, &bt9, e->args, e->nargs, e->line);
                return function_invoke(addr, &bt9, e->args, e->nargs, e->line);
            }
            if (!strcmp(mname, "valid") && ms9->is_packaged_task && e->nargs == 0) {
                return make_value(node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                                        load_at(add_off(addr, 16), &u64z9, 0), const_int(0), 0),
                                  cpp_type_scalar(TY_BOOL));
            }
            if (!strcmp(mname, "get_future") && ms9->is_packaged_task && e->nargs == 0) {
                int psid9 = ms9->fields[1].type.struct_id;
                CppFunction *gm9 = psid9 >= 0 ? find_method_full(psid9, "get_future", NULL, 0, 0, NULL) : NULL;
                if (!gm9) cpp_die(e->line, "packaged_task::get_future: no promise");
                uint16_t w9 = call_method_fn_sid(gm9, add_off(addr, 48), NULL, 0, e->line, psid9);
                return wrap_call_result(gm9, w9, e->line);
            }
            if (!strcmp(mname, "reset") && e->nargs == 0) {
                if (ms9->is_packaged_task) {
                    int psid9 = ms9->fields[1].type.struct_id;
                    if (psid9 >= 0 && struct_has_dtor(psid9, 0))
                        emit_dtor_chain(psid9, add_off(addr, 48), e->line, 0);
                    zero_fill(addr, cpp_type_size(&bt9), e->line);
                    if (psid9 >= 0) {
                        CppFunction *dctor9 = find_default_ctor(psid9);
                        if (dctor9 && dctor9->defined)
                            (void)call_method_fn(dctor9, add_off(addr, 48), NULL, 0, e->line);
                    }
                } else {
                    zero_fill(addr, 48, e->line);
                }
                return make_value(const_int(0), cpp_type_scalar(TY_VOID));
            }
            if (!strcmp(mname, "swap") && e->nargs == 1) {
                CppValue ov9 = lower_expr(e->args[0]);
                uint16_t oaddr9 = ov9.lvalue ? ov9.addr : ov9.wire;
                function_swap_blocks(addr, oaddr9, cpp_type_size(&bt9), e->line);
                return make_value(const_int(0), cpp_type_scalar(TY_VOID));
            }
            if (!strcmp(mname, "target_type") && !ms9->is_packaged_task && e->nargs == 0) {
                CppType tt9 = cpp_type_scalar(TY_VOID);
                tt9.struct_id = cpp_make_typeinfo_struct_for();
                tt9.ptr = 1;
                tt9.template_param = -1;
                uint16_t tw9 = load_at(add_off(addr, 32), &pt9, 0);
                if (noemit > 0) tw9 = const_int(0);
                return make_value(tw9, tt9);
            }
            if (!strcmp(mname, "target") && !ms9->is_packaged_task && callee->ntpl > 0) {
                CppType want9 = callee->tpl_args[0];
                uint16_t tag9 = load_at(add_off(addr, 40), &u64z9, 0);
                uint16_t data9 = load_at(addr, &pt9, 0);
                uint16_t eq9 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, tag9,
                                    const_int(type_tag_of_fwd(&want9)), 0);
                uint16_t w9 = node(OP_MUL, FLAG_PURE, 0, data9, eq9, 0);
                CppType rt9 = want9;
                rt9.is_ref = 0;
                rt9.ref_kind = 0;
                rt9.ptr++;
                return make_value(w9, rt9);
            }
            cpp_die(e->line, "unsupported std::function/packaged_task member '%s'", mname);
        }
        if (TU->structs[sid].is_node_handle) {
            CppStruct *ns9 = &TU->structs[sid];
            CppType et9 = ns9->vec_elem;
            CppType u64z9 = cpp_type_scalar(TY_U64);
            if (!strcmp(mname, "empty") && e->nargs == 0) {
                return make_value(node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                                        load_at(add_off(addr, (int32_t)ns9->fields[1].offset), &u64z9, 0),
                                        const_int(0), 0),
                                  cpp_type_scalar(TY_BOOL));
            }
            if (!strcmp(mname, "key") && e->nargs == 0) {
                if (et9.struct_id >= 0 && TU->structs[et9.struct_id].is_pair) {
                    CppField *pf9 = &TU->structs[et9.struct_id].fields[0];
                    return make_lvalue(add_off(addr, (int32_t)pf9->offset), pf9->type);
                }
                return make_lvalue(addr, et9);
            }
            if (!strcmp(mname, "mapped") && e->nargs == 0) {
                if (et9.struct_id >= 0 && TU->structs[et9.struct_id].is_pair) {
                    CppField *pf9 = &TU->structs[et9.struct_id].fields[1];
                    return make_lvalue(add_off(addr, (int32_t)pf9->offset), pf9->type);
                }
                cpp_die(e->line, "node_type::mapped() on a set node");
            }
            if (!strcmp(mname, "value") && e->nargs == 0) {
                return make_lvalue(addr, et9);
            }
            cpp_die(e->line, "unsupported node_type member '%s'", mname);
        }
        int mowner = -1;
        CppFunction *method = NULL;
        /* Explicit template arguments (obj.f<double>()) can only be
         * satisfied by instantiating the member template with those
         * arguments; an existing concrete instantiation with the same
         * name/params but a different return type must not shadow it. */
        if (callee->ntpl > 0) {
            method = try_member_template(sid, mname, argt2, e->nargs, e->args,
                                         callee, e->line);
            if (method) mowner = sid;
        }
        if (!method)
            method = find_method_full(sid, mname, argt2, e->nargs, 0, &mowner);
        if (!method) {
            method = try_member_template(sid, mname, argt2, e->nargs, e->args,
                                         callee, e->line);
            if (method) mowner = sid;
        }
        if (method) {
            CppFunction *alt9 = prefer_member_template(sid, mname, argt2, e->nargs,
                                                       e->args, callee, e->line, method);
            if (alt9 && alt9 != method) { method = alt9; mowner = sid; }
        }
        if (!method) {
            if (cur_fn_tpl_clone) {
                /* unused instantiation clone: the missing member makes
                 * this body ill-formed only if actually instantiated in
                 * a viable overload set; emit a dummy aborting body
                 * (dead-code elimination prunes it when unused) */
                emit_extern_call("abort", NULL, NULL, 0, e->line);
                return make_value(const_int(0), cpp_type_scalar(TY_I64));
            }
            cpp_die(e->line, "no member function '%s' in struct '%s'", mname,
                    TU->structs[sid].name);
        }
        if (!access_allowed(mowner, method->access))
            access_die(e->line, mname, mowner, method->access);
        if (method->is_static_member) {
            uint16_t w = invoke_free_exprs(method, e->args, e->nargs, 0, false, e->line);
            return wrap_call_result(method, w, e->line);
        }
        uint16_t w = call_method_fn_sid(method, adjust_this(addr, sid, mowner), e->args, e->nargs, e->line, sid);
        return wrap_call_result(method, w, e->line);
    }
    if (callee->kind == CE_MEMBERPTR) {
        bool arrow = callee->name[0] == '-';
        CppValue mpv = lower_expr(callee->b);
        if (mpv.type.is_member_ptr != 2)
            cpp_die(e->line, "calling a data member pointer");
        if (noemit > 0) {
            CppType rt = mpv.type;
            rt.is_member_ptr = 0;
            rt.member_class = -1;
            return make_value(WIRE_NONE, rt);
        }
        uint16_t oaddr;
        int osid;
        if (arrow) {
            CppValue pv = lower_expr(callee->a);
            if (!(pv.type.ptr > 0))
                cpp_die(e->line, "->* on a non-pointer");
            CppType et = elem_type(&pv.type);
            osid = et.struct_id;
            oaddr = rvalue_of(pv);
        } else {
            CppValue lv = lower_lvalue(callee->a);
            osid = lv.type.struct_id;
            oaddr = lv.addr;
        }
        if (osid < 0)
            cpp_die(e->line, "member pointer call on a non-struct value");
        uint16_t val = rvalue_of(mpv);
        /* compile-time constant dispatch when the value is a literal */
        uint16_t cw = val;
        while (cw != WIRE_NONE && g_cf.nodes[cw].op == OP_COPY) cw = g_cf.nodes[cw].in0;
        const Node *vn = cw != WIRE_NONE ? &g_cf.nodes[cw] : NULL;
        if (vn && vn->op == OP_CONST && !(vn->flags & FLAG_FLOAT)) {
            int64_t cv = g_cf.consts[vn->imm];
            if (cv == 0)
                cpp_die(e->line, "call through a null member pointer");
            if (cv < 0) {
                int mid = (int)(-cv - 1);
                if (mid < 0 || !vec_method_names[mid])
                    cpp_die(e->line, "invalid builtin vector member pointer");
                cur_core_uses_vector = true;
                return lower_vector_method_call(osid, oaddr, vec_method_names[mid],
                                                 e->args, e->nargs, e->line);
            }
            int fidx = (int)(cv - 1);
            if (fidx < 0 || fidx >= TU->nfn)
                cpp_die(e->line, "invalid member function pointer value");
            CppFunction *mfn = &TU->fns[fidx];
            if (!mfn->is_method)
                cpp_die(e->line, "member pointer does not name a member function");
            if (!access_allowed(mfn->this_struct, mfn->access))
                access_die(e->line, mfn->name, mfn->this_struct, mfn->access);
            uint16_t w = call_method_fn_sid(mfn, adjust_this(oaddr, osid, mfn->this_struct),
                                        e->args, e->nargs, e->line, osid);
            return wrap_call_result(mfn, w, e->line);
        }
        cpp_die(e->line, "calls through runtime-valued member function pointers are not supported yet");
    }
    {
        bool functor_candidate =
            callee->kind == CE_INDEX || callee->kind == CE_CAST ||
            callee->kind == CE_LAMBDA || callee->kind == CE_MEMBER ||
            callee->kind == CE_CALL || callee->kind == CE_TERN ||
            (callee->kind == CE_UN && callee->op == TOP_STAR) ||
            ((callee->kind == CE_IDENT || callee->kind == CE_SCOPE_IDENT) &&
             (var_lookup_scoped(callee->name) != NULL ||
              (cur_this_struct >= 0 && !strstr(callee->name, "::") &&
               lookup_field(cur_this_struct, callee->name, NULL, NULL, 0))));
        if (functor_candidate) {
            int saved_noemit = noemit;
            noemit++;
            CppValue pv = lower_expr(callee);
            noemit = saved_noemit;
            if (type_is_class(&pv.type)) {
                if (type_is_refwrap(&pv.type)) {
                    /* call through the referenced callable */
                    CppValue fv = lower_expr(callee);
                    uint16_t faddr = fv.lvalue ? fv.addr : fv.wire;
                    CppType pt9 = cpp_type_scalar(TY_VOID);
                    pt9.ptr = 1;
                    uint16_t pw9 = load_at(faddr, &pt9, 0);
                    CppType et9 = TU->structs[pv.type.struct_id].vec_elem;
                    et9.is_ref = 0;
                    et9.ref_kind = 0;
                    if (et9.fn_sig > 0) {
                        CppFnSig sig9 = TU->fn_sigs[et9.fn_sig - 1];
                        uint16_t pw2[128];
                        CppType pt2[128];
                        int np9 = fn_prep_expr_args(&sig9, e->args, e->nargs, e->line, pw2, pt2);
                        bool rs9 = sig9.ret.struct_id >= 0 && sig9.ret.ptr == 0 &&
                                   sig9.ret.ndims == 0 && !sig9.ret.is_ref;
                        uint16_t out9 = WIRE_NONE;
                        uint32_t res9 = stack_alloc(8, 8);
                        if (rs9) {
                            uint32_t rsz9 = cpp_type_size(&sig9.ret);
                            uint32_t ooff9 = stack_alloc(rsz9 ? rsz9 : 8, cpp_type_align(&sig9.ret));
                            out9 = stack_addr(ooff9);
                        }
                        fn_emit_call_prepared(&sig9, pw9, WIRE_NONE, pw2, pt2, np9,
                                              e->line, out9, res9);
                        if (rs9) return make_value(out9, sig9.ret);
                        CppType rt9 = sig9.ret;
                        rt9.is_ref = 0;
                        rt9.ref_kind = 0;
                        return make_value(load_at(stack_addr(res9), &rt9, 0), sig9.ret);
                    }
                    CppType argt9[128];
                    for (int ai9 = 0; ai9 < e->nargs && ai9 < 128; ai9++) {
                        int sn9 = noemit;
                        noemit++;
                        CppValue av9 = lower_expr(e->args[ai9]);
                        noemit = sn9;
                        argt9[ai9] = av9.type;
                    }
                    int fowner9 = -1;
                    CppFunction *method9 = find_method_full(et9.struct_id, "operator()",
                                                            argt9, e->nargs, 0, &fowner9);
                    if (!method9)
                        method9 = try_member_template(et9.struct_id, "operator()", argt9,
                                                      e->nargs, e->args, callee, e->line);
                    if (!method9)
                        cpp_die(e->line, "reference_wrapper: no viable operator()");
                    uint16_t w9 = call_method_fn_sid(method9,
                        adjust_this(pw9, et9.struct_id, fowner9 >= 0 ? fowner9 : et9.struct_id),
                        e->args, e->nargs, e->line, et9.struct_id);
                    return wrap_call_result(method9, w9, e->line);
                }
                if (type_is_bind_builtin(&pv.type) || type_is_memfn_builtin(&pv.type)) {
                    CppValue fv = lower_expr(callee);
                    uint16_t faddr = fv.lvalue ? fv.addr : fv.wire;
                    if (type_is_bind_builtin(&pv.type))
                        return bind_invoke(faddr, &pv.type, e->args, e->nargs, e->line);
                    return mem_fn_invoke(faddr, &pv.type, e->args, e->nargs, e->line);
                }
                if (type_is_function_or_packaged(&pv.type)) {
                    CppValue fv = lower_expr(callee);
                    uint16_t faddr = fv.lvalue ? fv.addr : fv.wire;
                    if (type_is_packaged_task_t(&pv.type))
                        return packaged_invoke(faddr, &pv.type, e->args, e->nargs, e->line);
                    return function_invoke(faddr, &pv.type, e->args, e->nargs, e->line);
                }
                CppType argt9[128];
                for (int i = 0; i < e->nargs; i++) {
                    noemit++;
                    CppValue av = lower_expr(e->args[i]);
                    noemit--;
                    argt9[i] = av.type;
                }
                int fowner = -1;
                CppFunction *method = find_method_full(pv.type.struct_id, "operator()", argt9, e->nargs, 0, &fowner);
                if (!method || (method->tpl_template >= 0 &&
                                TU->templates[method->tpl_template].member_of >= 0)) {
                    /* a member-template operator() (generic lambda) shadows
                     * a previously instantiated clone with another signature */
                    CppFunction *tm = try_member_template(pv.type.struct_id, "operator()", argt9,
                                                          e->nargs, e->args, callee, e->line);
                    if (tm) { method = tm; fowner = pv.type.struct_id; }
                }
                if (!method) {
                    if (cur_fn_tpl_clone) {
                        emit_extern_call("abort", NULL, NULL, 0, e->line);
                        return make_value(const_int(0), cpp_type_scalar(TY_I64));
                    }
                    cpp_die(e->line, "no viable operator() for this object type");
                }
                CppValue fv = lower_expr(callee);
                uint16_t faddr = fv.lvalue ? fv.addr : fv.wire;
                uint16_t w = call_method_fn_sid(method,
                    adjust_this(faddr, pv.type.struct_id, fowner),
                    e->args, e->nargs, e->line, pv.type.struct_id);
                return wrap_call_result(method, w, e->line);
            }
        }
    }
    if (((callee->kind == CE_IDENT || callee->kind == CE_SCOPE_IDENT) &&
         var_lookup_scoped(callee->name)) ||
        callee->kind == CE_INDEX ||
        (callee->kind == CE_UN && callee->op == TOP_STAR)) {
        /* call through a function-pointer variable */
        int saved_noemit8 = noemit;
        noemit++;
        CppValue pv0 = lower_expr(callee);
        noemit = saved_noemit8;
        if (pv0.type.fn_sig) {
            CppFnSig *sig = &TU->fn_sigs[pv0.type.fn_sig - 1];
            CppValue fv = (callee->kind == CE_UN && callee->op == TOP_STAR)
                              ? lower_expr(callee->a)
                              : lower_expr(callee);
            uint16_t fnw = rvalue_of(fv);
            uint16_t wires[128];
            CppType types[128];
            int nw = 0;
            uint16_t out_addr = WIRE_NONE;
            bool ret_struct = sig->ret.struct_id >= 0 && sig->ret.ptr == 0 &&
                              sig->ret.ndims == 0 && !sig->ret.is_ref;
            if (ret_struct) {
                uint32_t rsz = cpp_type_size(&sig->ret);
                uint32_t ooff = stack_alloc(rsz ? rsz : 8, cpp_type_align(&sig->ret));
                out_addr = stack_addr(ooff);
                wires[nw] = out_addr;
                types[nw] = cpp_type_scalar(TY_VOID);
                types[nw].ptr = 1;
                nw++;
            }
            for (int i = 0; i < e->nargs; i++) {
                CppValue av = lower_expr(e->args[i]);
                if (i < sig->nparams) {
                    CppType pt = sig->params[i];
                    if (pt.is_ref) {
                        wires[nw] = ref_arg_addr(&pt, e->args[i], e->line);
                        types[nw] = pt;
                        types[nw].is_ref = 0;
                        types[nw].ref_kind = 0;
                        types[nw].ptr++;
                    } else if (pt.struct_id >= 0 && pt.ptr == 0 && pt.ndims == 0) {
                        wires[nw] = copy_arg_addr(&pt, e->args[i], e->line);
                        types[nw] = pt;
                        types[nw].ptr = 1;
                    } else {
                        wires[nw] = convert_wire(rvalue_of(av), &av.type, &pt, e->line);
                        types[nw] = pt;
                    }
                } else {
                    wires[nw] = rvalue_of(av);
                    types[nw] = av.type;
                }
                nw++;
            }
            uint8_t gp = 0, fp = 0;
            for (int i = 0; i < nw; i++) {
                uint8_t fl = 0;
                uint8_t rg;
                if (type_is_float(&types[i])) {
                    fl = FLAG_FLOAT | (types[i].base == TY_F32 ? FLAG_F32 : 0);
                    rg = fp++;
                } else {
                    rg = gp++;
                }
                node(OP_ARG, fl, rg, wires[i], WIRE_NONE,
                     (int32_t)cpp_type_size(&types[i]));
            }
            CppType rt2 = sig->ret;
            if (ret_struct) rt2 = cpp_type_scalar(TY_VOID);
            uint8_t rflags = type_is_float(&rt2) ? FLAG_FLOAT : 0;
            if (rt2.base == TY_F32 && type_is_float(&rt2)) rflags |= FLAG_F32;
            uint8_t ret_id = (rt2.base == TY_VOID && rt2.ptr == 0 && !rt2.is_ref)
                                 ? 0
                                 : type_is_float(&rt2) ? (rt2.base == TY_F32 ? 3 : 2) : 1;
            uint16_t cw = node(OP_CALL_IND, rflags, (uint8_t)nw, fnw, WIRE_NONE, ret_id);
            g_cf.nodes[cw].next = 0;
            if (core) core->has_calls = true;
            return make_value(out_addr != WIRE_NONE ? out_addr : cw, sig->ret);
        }
    }
    if (callee->kind != CE_IDENT && callee->kind != CE_SCOPE_IDENT) {
        /* computed callee: lambda closure prvalue (immediately-invoked
         * lambda chains like (lambda(1))(2)) */
        int saved_noemit8 = noemit;
        noemit++;
        CppValue pv0 = lower_expr(callee);
        noemit = saved_noemit8;
        if (pv0.type.struct_id >= 0 && pv0.type.ptr == 0 && pv0.type.ndims == 0 &&
            !strncmp(TU->structs[pv0.type.struct_id].name, "__cf_lambda_", 12)) {
            int sid9 = pv0.type.struct_id;
            CppType argt9[128];
            for (int i = 0; i < e->nargs && i < 128; i++) {
                int sn9 = noemit;
                noemit++;
                CppValue av9 = lower_expr(e->args[i]);
                noemit = sn9;
                argt9[i] = av9.type;
            }
            CppFunction *method9 = find_method_full(sid9, "operator()", argt9, e->nargs, 0, NULL);
            if (!method9)
                method9 = try_member_template(sid9, "operator()", argt9, e->nargs,
                                              e->args, callee, e->line);
            if (method9) {
                if (noemit > 0) return make_value(WIRE_NONE, method9->ret);
                CppValue cv9 = lower_expr(callee);
                uint16_t caddr9 = cv9.lvalue ? cv9.addr : cv9.wire;
                return wrap_call_result(method9,
                                        call_method_fn_sid(method9, caddr9, e->args, e->nargs, e->line, sid9),
                                        e->line);
            }
        }
        cpp_die(e->line, "calling a function pointer or computed callee is not supported yet");
    }
    const char *full = callee->name;
    const char *plain = last_component(full);
    if (!strcmp(plain, "va_start") && e->nargs == 2) {
        CppValue apv = lower_lvalue(e->args[0]);
        CppVar *gpv = var_lookup("__cf_va_gp");
        CppVar *fpv = var_lookup("__cf_va_fp");
        if (!gpv || !cur_fn)
            cpp_die(e->line, "va_start outside a variadic function");
        /* overflow areas hold tail arguments only: offsets start at 0 */
        int ngp = 0, nfp = 0;
        (void)cur_fn;
        CppStruct *aps = &TU->structs[apv.type.struct_id];
        CppType u32t = cpp_type_scalar(TY_U32);
        CppType pt2 = cpp_type_scalar(TY_VOID);
        pt2.ptr = 1;
        for (int fi = 0; fi < aps->nfields; fi++) {
            CppField *fld = &aps->fields[fi];
            uint16_t fa = add_off(apv.addr, (int32_t)fld->offset);
            if (!strcmp(fld->name, "gp_offset"))
                store_at(fa, &u32t, 0, const_int(ngp));
            else if (!strcmp(fld->name, "fp_offset"))
                store_at(fa, &u32t, 0, const_int(nfp));
            else if (!strcmp(fld->name, "gp_base"))
                store_at(fa, &pt2, 0, load_at(stack_addr(gpv->off), &pt2, 0));
            else if (!strcmp(fld->name, "fp_base"))
                store_at(fa, &pt2, 0, load_at(stack_addr(fpv->off), &pt2, 0));
        }
        return make_value(const_int(0), cpp_type_scalar(TY_VOID));
    }
    if (!strcmp(plain, "va_arg") && e->nargs == 2) {
        CppType tt = e->args[1]->type;
        bool targ_ref = tt.is_ref != 0;
        tt.is_ref = 0;
        tt.ref_kind = 0;
        CppValue apv = lower_lvalue(e->args[0]);
        CppStruct *aps = &TU->structs[apv.type.struct_id];
        CppType u32t = cpp_type_scalar(TY_U32);
        CppType pt2 = cpp_type_scalar(TY_VOID);
        pt2.ptr = 1;
        CppType u64t = cpp_type_scalar(TY_U64);
        uint32_t go_off = 0, fo_off = 0, gb_off = 0, fb_off = 0;
        for (int fi = 0; fi < aps->nfields; fi++) {
            if (!strcmp(aps->fields[fi].name, "gp_offset")) go_off = aps->fields[fi].offset;
            else if (!strcmp(aps->fields[fi].name, "fp_offset")) fo_off = aps->fields[fi].offset;
            else if (!strcmp(aps->fields[fi].name, "gp_base")) gb_off = aps->fields[fi].offset;
            else if (!strcmp(aps->fields[fi].name, "fp_base")) fb_off = aps->fields[fi].offset;
        }
        uint16_t res;
        if (type_is_float(&tt)) {
            uint16_t idx = load_at(add_off(apv.addr, (int32_t)fo_off), &u32t, 0);
            uint16_t base = load_at(add_off(apv.addr, (int32_t)fb_off), &pt2, 0);
            CppType f64t = cpp_type_scalar(TY_F64);
            uint16_t ea = node(OP_ADD, FLAG_PURE, 0, base, scale_index(idx, 8), 0);
            uint16_t raw = load_at(ea, &f64t, 0);
            store_at(add_off(apv.addr, (int32_t)fo_off), &u32t, 0,
                     node(OP_ADD, FLAG_PURE, 0, idx, const_int(1), 0));
            res = convert_wire(raw, &f64t, &tt, e->line);
        } else {
            uint16_t idx = load_at(add_off(apv.addr, (int32_t)go_off), &u32t, 0);
            uint16_t base = load_at(add_off(apv.addr, (int32_t)gb_off), &pt2, 0);
            uint16_t ea = node(OP_ADD, FLAG_PURE, 0, base, scale_index(idx, 8), 0);
            uint16_t raw = load_at(ea, &u64t, 0);
            store_at(add_off(apv.addr, (int32_t)go_off), &u32t, 0,
                     node(OP_ADD, FLAG_PURE, 0, idx, const_int(1), 0));
            if (tt.struct_id >= 0 && tt.ptr == 0 && tt.ndims == 0)
                return make_value(raw, tt);
            res = convert_wire(raw, &u64t, &tt, e->line);
        }
        if (targ_ref) return make_lvalue(res, tt);
        return make_value(res, tt);
    }
    if (!strcmp(plain, "va_copy") && e->nargs == 2) {
        CppValue dv = lower_lvalue(e->args[0]);
        CppValue sv = lower_lvalue(e->args[1]);
        node(OP_MEM_BLOCK, 0, 0, dv.addr, sv.addr, (int32_t)cpp_type_size(&dv.type));
        return make_value(const_int(0), cpp_type_scalar(TY_VOID));
    }
    if (!strcmp(plain, "va_end") && e->nargs == 1) {
        return make_value(const_int(0), cpp_type_scalar(TY_VOID));
    }
    if (!strcmp(plain, "assert") && e->nargs == 1) {
        CppValue cond = lower_expr(e->args[0]);
        uint16_t tw = truth_wire(cond, e->line);
        uint32_t ok = cf_new_label(e->line);
        node(OP_BRNZ, 0, 0, tw, WIRE_NONE, (int32_t)ok);
        emit_extern_call("abort", NULL, NULL, 0, e->line);
        node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, 0);
        emit_label(ok);
        return make_value(const_int(0), cpp_type_scalar(TY_VOID));
    }
    if ((!strcmp(plain, "begin") || !strcmp(plain, "end") ||
         !strcmp(plain, "cbegin") || !strcmp(plain, "cend") ||
         !strcmp(plain, "rbegin") || !strcmp(plain, "rend") ||
         !strcmp(plain, "crbegin") || !strcmp(plain, "crend")) && e->nargs == 1 &&
        (callee->kind == CE_IDENT || callee->kind == CE_SCOPE_IDENT)) {
        bool want_end = !strcmp(plain, "end") || !strcmp(plain, "cend") ||
                        !strcmp(plain, "rend") || !strcmp(plain, "crend");
        bool want_rev = plain[0] == 'r' || (plain[0] == 'c' && plain[1] == 'r');
        CppValue av;
        if (e->args[0]->kind == CE_IDENT || e->args[0]->kind == CE_SCOPE_IDENT ||
            e->args[0]->kind == CE_INDEX || e->args[0]->kind == CE_MEMBER ||
            (e->args[0]->kind == CE_UN && e->args[0]->op == TOP_STAR))
            av = lower_lvalue(e->args[0]);
        else
            av = lower_expr(e->args[0]);
        CppType at = av.type;
        if (at.ndims > 0 && !at.is_decayed) {
            CppType et = elem_type(&at);
            uint16_t base = av.lvalue ? av.addr : av.wire;
            CppType ept2 = et;
            ept2.ptr++;
            ept2.ndims = 0;
            ept2.is_decayed = 0;
            if (want_rev) {
                int32_t tot = (int32_t)cpp_type_size(&at);
                int32_t esz = (int32_t)cpp_type_size(&et);
                if (!want_end)
                    return make_reviter_value(add_off(base, tot - esz), &et, e->line);
                return make_reviter_value(add_off(base, -esz), &et, e->line);
            }
            if (!want_end) return make_value(base, ept2);
            uint32_t tot = cpp_type_size(&at);
            return make_value(add_off(base, (int32_t)tot), ept2);
        }
        if (at.ptr > 0 && !want_end) {
            CppType et = elem_type(&at);
            return make_value(rvalue_of(av), decay_type(&at));
            (void)et;
        }
        if (at.struct_id >= 0 && at.ptr == 0 && TU->structs[at.struct_id].is_initializer_list) {
            CppType *elem = &TU->structs[at.struct_id].vec_elem;
            uint16_t vaddr = av.lvalue ? av.addr : av.wire;
            CppType ept2 = vec_data_type(elem);
            uint16_t data = vec_load_data(vaddr, elem);
            if (want_rev) {
                uint16_t esz = const_int((int64_t)cpp_type_size(elem));
                if (!want_end) {
                    uint16_t endp = node(OP_ADD, FLAG_PURE, 0, data,
                                         scale_index(vec_load_size(vaddr), cpp_type_size(elem)), 0);
                    return make_reviter_value(node(OP_SUB, FLAG_PURE, 0, endp, esz, 0), elem, e->line);
                }
                return make_reviter_value(node(OP_SUB, FLAG_PURE, 0, data, esz, 0), elem, e->line);
            }
            if (!want_end) return make_value(data, ept2);
            uint16_t off = scale_index(vec_load_size(vaddr), cpp_type_size(elem));
            return make_value(node(OP_ADD, FLAG_PURE, 0, data, off, 0), ept2);
        }
        if (at.struct_id >= 0 && at.ptr == 0 && type_is_seq(&at)) {
            CppType *elem = &TU->structs[at.struct_id].vec_elem;
            uint16_t vaddr = av.lvalue ? av.addr : av.wire;
            CppType ept2 = vec_data_type(elem);
            uint16_t data = vec_load_data(vaddr, elem);
            if (want_rev) {
                uint16_t esz = const_int((int64_t)cpp_type_size(elem));
                if (!want_end) {
                    uint16_t endp = node(OP_ADD, FLAG_PURE, 0, data,
                                         scale_index(vec_load_size(vaddr), cpp_type_size(elem)), 0);
                    return make_reviter_value(node(OP_SUB, FLAG_PURE, 0, endp, esz, 0), elem, e->line);
                }
                return make_reviter_value(node(OP_SUB, FLAG_PURE, 0, data, esz, 0), elem, e->line);
            }
            if (!want_end) return make_value(data, ept2);
            uint16_t off = scale_index(vec_load_size(vaddr), cpp_type_size(elem));
            return make_value(node(OP_ADD, FLAG_PURE, 0, data, off, 0), ept2);
        }
        if (at.struct_id >= 0 && at.ptr == 0 && TU->structs[at.struct_id].is_vector) {
            CppType *elem = &TU->structs[at.struct_id].vec_elem;
            uint16_t vaddr = av.lvalue ? av.addr : av.wire;
            CppType ept2 = vec_data_type(elem);
            cur_core_uses_vector = true;
            uint16_t data = vec_load_data(vaddr, elem);
            if (want_rev) {
                uint16_t esz = const_int((int64_t)cpp_type_size(elem));
                if (!want_end) {
                    uint16_t endp = node(OP_ADD, FLAG_PURE, 0, data,
                                         scale_index(vec_load_size(vaddr), cpp_type_size(elem)), 0);
                    return make_reviter_value(node(OP_SUB, FLAG_PURE, 0, endp, esz, 0), elem, e->line);
                }
                return make_reviter_value(node(OP_SUB, FLAG_PURE, 0, data, esz, 0), elem, e->line);
            }
            if (!want_end) return make_value(data, ept2);
            uint16_t off = scale_index(vec_load_size(vaddr), cpp_type_size(elem));
            return make_value(node(OP_ADD, FLAG_PURE, 0, data, off, 0), ept2);
        }
        if (at.struct_id >= 0 && at.ptr == 0 && TU->structs[at.struct_id].is_array) {
            CppStruct *as = &TU->structs[at.struct_id];
            resolve_array_struct_dims(at.struct_id, e->line, true);
            CppType *elem = &as->vec_elem;
            uint16_t base = av.lvalue ? av.addr : av.wire;
            CppType ept2 = vec_data_type(elem);
            if (want_rev) {
                int32_t tot = (int32_t)cpp_type_size(&at);
                int32_t esz = (int32_t)cpp_type_size(elem);
                if (!want_end)
                    return make_reviter_value(add_off(base, tot - esz), elem, e->line);
                return make_reviter_value(add_off(base, -esz), elem, e->line);
            }
            if (!want_end) return make_value(base, ept2);
            return make_value(add_off(base, (int32_t)cpp_type_size(&at)), ept2);
        }
        cpp_die(e->line, "std::%s on this argument type is not supported yet", plain);
    }
    bool skip_explicit9 = false;
    if (callee->ntpl > 0 && cur_this_struct >= 0 &&
        (callee->kind == CE_IDENT || callee->kind == CE_SCOPE_IDENT) &&
        !strstr(callee->name, "::")) {
        /* bare member-template call with explicit arguments: handled by
         * the enclosing-class member-template fallback below, not by
         * free-function explicit instantiation */
        for (int ti9 = 0; ti9 < TU->ntemplate; ti9++)
            if (TU->templates[ti9].member_of == cur_this_struct &&
                !TU->templates[ti9].is_class &&
                !strcmp(TU->templates[ti9].name, callee->name))
                skip_explicit9 = true;
    }
    if (!skip_explicit9 && callee->ntpl > 0 && (callee->kind == CE_IDENT || callee->kind == CE_SCOPE_IDENT)) {
        /* qualified static call on a class template instantiation:
         * Class<args>::fn(...) (extra==1 marks the class-scope form) */
        if (callee->extra == 1) {
            const char *lastsep9 = NULL;
            for (const char *p9 = callee->name; *p9; p9++)
                if (p9[0] == ':' && p9[1] == ':') lastsep9 = p9;
            if (lastsep9) {
                char prefix9[384];
                size_t pl9 = (size_t)(lastsep9 - callee->name);
                if (pl9 < sizeof(prefix9)) {
                    memcpy(prefix9, callee->name, pl9);
                    prefix9[pl9] = '\0';
                    int ctidx9 = cpp_find_class_template(prefix9);
                    if (ctidx9 >= 0) {
                        CppType targs9[16];
                        int64_t vals9[16];
                        for (int i = 0; i < callee->ntpl && i < 16; i++) {
                            targs9[i] = callee->tpl_args ? callee->tpl_args[i]
                                                         : cpp_type_scalar(TY_VOID);
                            if (nvars > 0 && targs9[i].dt_expr)
                                targs9[i] = resolve_decltype_type(targs9[i], NULL, e->line);
                            vals9[i] = callee->tpl_vals ? callee->tpl_vals[i] : 0;
                            if (callee->tpl_is_value && callee->tpl_is_value[i] &&
                                callee->tpl_exprs && callee->tpl_exprs[i]) {
                                int64_t vv9;
                                if (cpp_const_eval_expr(callee->tpl_exprs[i], &vv9))
                                    vals9[i] = vv9;
                            }
                        }
                        int sid9 = cpp_instantiate_class_template(ctidx9, targs9, vals9,
                                                                  callee->ntpl);
                        if (sid9 >= 0) {
                            CppType argt9[128];
                            for (int i = 0; i < e->nargs && i < 128; i++) {
                                int saved_noemit9 = noemit;
                                noemit++;
                                CppValue av9 = lower_expr(e->args[i]);
                                noemit = saved_noemit9;
                                argt9[i] = av9.type;
                            }
                            CppFunction *sm9 = find_method_full(sid9, lastsep9 + 2, argt9,
                                                                e->nargs, 0, NULL);
                            if (sm9 && sm9->is_static_member) {
                                if (noemit > 0)
                                    return make_value(WIRE_NONE, sm9->ret);
                                uint16_t w9 = invoke_free_exprs(sm9, e->args, e->nargs, 0,
                                                                false, e->line);
                                return wrap_call_result(sm9, w9, e->line);
                            }
                        }
                    }
                }
            }
        }
        const char *tplain = last_component(callee->name);
        int tidx = cpp_find_function_template(tplain);
        if (tidx < 0)
            cpp_die(e->line, "no function template '%s' for explicit instantiation", tplain);
        const CppTemplate *tmpl = &TU->templates[tidx];
        CppFunction *proto = (CppFunction *)&tmpl->proto_fn;
        CppType bound[CPP_MAX_TPL_PARAMS];
        bool has[CPP_MAX_TPL_PARAMS] = {0};
        int64_t bvals[CPP_MAX_TPL_PARAMS] = {0};
        bool bound_val[CPP_MAX_TPL_PARAMS] = {0};
        memset(bound, 0, sizeof(bound));
        for (int i = 0; i < callee->ntpl && i < 16 && i < tmpl->nparams; i++) {
            if (callee->tpl_is_value && callee->tpl_is_value[i]) {
                int64_t vv;
                CppExpr *ve = callee->tpl_exprs ? callee->tpl_exprs[i] : NULL;
                if (!ve || !const_eval_local(ve, &vv)) {
                    /* a plain or &-prefixed function name is a valid
                     * non-type argument (pointer-to-function) */
                    CppExpr *ie9 = ve;
                    if (ie9 && ie9->kind == CE_UN && ie9->op == TOP_AMP) ie9 = ie9->a;
                    bool is_glob9 = false;
                    if (ie9 && (ie9->kind == CE_IDENT || ie9->kind == CE_SCOPE_IDENT)) {
                        const char *wn9 = ie9->name;
                        if (wn9[0] == ':' && wn9[1] == ':') wn9 += 2;
                        for (int gi9 = 0; gi9 < TU->nglobal && !is_glob9; gi9++) {
                            char full9[384];
                            if (TU->globals[gi9].ns[0])
                                snprintf(full9, sizeof(full9), "%s::%s", TU->globals[gi9].ns, TU->globals[gi9].name);
                            else
                                snprintf(full9, sizeof(full9), "%s", TU->globals[gi9].name);
                            if (!strcmp(full9, wn9) || !strcmp(TU->globals[gi9].name, wn9))
                                is_glob9 = true;
                        }
                    }
                    if (!ie9 || (ie9->kind != CE_IDENT && ie9->kind != CE_SCOPE_IDENT) ||
                        (!find_fn_by_qname(ie9->name) && !is_glob9))
                    cpp_die(e->line, "template argument is not a compile-time constant here");
                    vv = 0;
                }
                bvals[i] = vv;
                bound_val[i] = true;
                bound[i] = callee->tpl_args ? callee->tpl_args[i] : cpp_type_scalar(TY_I64);
                has[i] = true;
            } else {
                bound[i] = callee->tpl_args[i];
                has[i] = true;
            }
        }
        /* deduce any remaining parameters from the arguments */
        for (int i = 0; i < e->nargs && i < proto->nparams; i++) {
            const CppType *pat = &proto->params[i].type;
            if (pat->template_param >= 0 && tmpl->param_is_value[pat->template_param]) {
                int pi = pat->template_param;
                if (bound_val[pi]) continue;
                int64_t vv;
                if (!const_eval_local(e->args[i], &vv)) continue;
                bvals[pi] = vv;
                bound_val[pi] = true;
                {
                    noemit++;
                    CppValue av9 = lower_expr(e->args[i]);
                    noemit--;
                    bound[pi] = narrow_literal_type(av9.type, e->args[i]);
                    has[pi] = true;
                }
                continue;
            }
            if (pat->template_param >= 0 && has[pat->template_param] &&
                pat->template_param < tmpl->nparams && !tmpl->param_is_value[pat->template_param])
                continue;
            {
                noemit++;
                CppValue av = lower_expr(e->args[i]);
                noemit--;
                CppType at2 = av.type;
                if (at2.ptr > 0 && at2.ndims == 0 &&
                    (e->args[i]->kind == CE_IDENT || e->args[i]->kind == CE_SCOPE_IDENT)) {
                    CppVar *vv2 = var_lookup_scoped(e->args[i]->name);
                    if (vv2 && vv2->type.ndims > 0 && !vv2->type.is_decayed)
                        at2 = vv2->type;
                }
                (void)bind_tpl_pattern_v(pat, &at2, bound, has, tmpl, bvals, bound_val);
            }
        }
        int fidx = cpp_instantiate_function_template(tidx, bound, bvals, tmpl->nparams);
        uint16_t w = invoke_free_exprs(&TU->fns[fidx], e->args, e->nargs, 0, false, e->line);
        return wrap_call_result(&TU->fns[fidx], w, e->line);
    }
    /* argument types first (noemit pass for overload resolution) */
    CppType argt[128];
    for (int i = 0; i < e->nargs; i++) {
        noemit++;
        CppValue v = lower_expr(e->args[i]);
        noemit--;
        argt[i] = v.type;
        if (v.lvalue) argt[i] = v.type;
        /* array lvalues decay in lower_expr; deduction of array-size
         * template parameters needs the undecayed lvalue type */
        if (argt[i].ptr > 0 && argt[i].ndims == 0) {
            CppExpr *ae = e->args[i];
            if (ae->kind == CE_IDENT || ae->kind == CE_SCOPE_IDENT) {
                CppVar *vv = var_lookup_scoped(ae->name);
                if (vv && vv->type.ndims > 0 && !vv->type.is_decayed)
                    argt[i] = vv->type;
            } else if (ae->kind == CE_MEMBER || ae->kind == CE_INDEX ||
                       (ae->kind == CE_UN && ae->op == TOP_STAR)) {
                noemit++;
                CppValue lv = lower_lvalue(ae);
                noemit--;
                if (lv.type.ndims > 0 && !lv.type.is_decayed) argt[i] = lv.type;
            }
        }
    }
    /* user function candidates, namespace-tiered:
     * qualified calls match exactly; unqualified calls prefer the
     * enclosing-namespace chain, using-directives/declarations, then ADL
     * (argument-type namespaces); legacy any-namespace match is the
     * fallback only when no strict candidate exists. */
    bool qualified_call = strstr(full, "::") != NULL;
    char canon_full[512];
    snprintf(canon_full, sizeof(canon_full), "%s", full);
    if (qualified_call) {
        const char *last = full;
        for (const char *q = full; *q; q++)
            if (q[0] == ':' && q[1] == ':') last = q + 2;
        if (last != full) {
            char prefix[256];
            size_t plen = (size_t)(last - full) - 2;
            if (plen >= sizeof(prefix)) plen = sizeof(prefix) - 1;
            memcpy(prefix, full, plen);
            prefix[plen] = '\0';
            int pns = cpp_ns_resolve(TU, prefix, cur_fn_ns);
            if (pns >= 0) {
                cpp_ns_name(TU, pns, last, canon_full, sizeof(canon_full));
            } else if (full[0] == ':' && full[1] == ':') {
                snprintf(canon_full, sizeof(canon_full), "%s", full + 2);
            }
        }
    }
    /* alias-qualified static calls (Alias::fn(), Clock::now()): prefix
     * may be a typedef name for the enclosing struct */
    int alias_sid9 = -1;
    char canon_qname9[512];
    canon_qname9[0] = '\0';
    if (qualified_call) {
        const char *last9 = canon_full;
        for (const char *q = canon_full; *q; q++)
            if (q[0] == ':' && q[1] == ':') last9 = q + 2;
        if (last9 != canon_full) {
            char pref9[256];
            size_t pl9 = (size_t)(last9 - canon_full) - 2;
            if (pl9 < sizeof(pref9)) {
                memcpy(pref9, canon_full, pl9);
                pref9[pl9] = '\0';
                CppType ct9;
                if (resolve_type_text(pref9, &ct9) && ct9.struct_id >= 0 && ct9.ptr == 0) {
                    alias_sid9 = ct9.struct_id;
                    cpp_member_name(TU, alias_sid9, last9, canon_qname9, sizeof(canon_qname9), true);
                }
            }
        }
    }
    /* qualified non-static member call on a base/enclosing class:
     * Base::member(args) inside a derived member function */
    if (qualified_call && cur_this_struct >= 0) {
        int base_sid9 = alias_sid9;
        if (base_sid9 < 0) {
            const char *lseg9 = canon_full;
            const char *lastsep9 = NULL;
            for (const char *q9 = canon_full; *q9; q9++)
                if (q9[0] == ':' && q9[1] == ':') lastsep9 = q9;
            if (lastsep9) {
                for (const char *q9 = canon_full; q9 < lastsep9; q9++)
                    if (q9[0] == ':' && q9[1] == ':') lseg9 = q9 + 2;
                char seg9[128];
                size_t sl9 = (size_t)(lastsep9 - lseg9);
                if (sl9 >= sizeof(seg9)) sl9 = sizeof(seg9) - 1;
                memcpy(seg9, lseg9, sl9);
                seg9[sl9] = '\0';
                if (!strcmp(seg9, "ios") || !strcmp(seg9, "ios_base")) {
                    extern int cpp_make_ios_struct_for(void);
                    base_sid9 = cpp_make_ios_struct_for();
                } else if (!strcmp(seg9, "streambuf")) {
                    extern int cpp_make_streambuf_struct_for(CppType elem);
                    base_sid9 = cpp_make_streambuf_struct_for(cpp_type_scalar(TY_I8));
                }
            }
        }
        if (base_sid9 >= 0 &&
            (base_sid9 == cur_this_struct ||
             struct_derives_from(cur_this_struct, base_sid9, 0))) {
            CppVar *tv9 = var_lookup("this");
            if (tv9) {
                uint16_t taddr9 = load_at(stack_addr(tv9->off), &tv9->type, 0);
                uint16_t adj9 = adjust_this(taddr9, cur_this_struct, base_sid9);
                if (TU->structs[base_sid9].is_ios && !strcmp(plain, "set_rdbuf") &&
                    e->nargs == 1) {
                    CppType pt9 = cpp_type_scalar(TY_VOID);
                    pt9.ptr = 1;
                    CppValue av9 = lower_expr(e->args[0]);
                    store_at(add_off(adj9, 40), &pt9, 0, rvalue_of(av9));
                    return make_value(const_int(0), cpp_type_scalar(TY_VOID));
                }
                int mowner9 = -1;
                CppFunction *method9 = find_method_full(base_sid9, plain, argt,
                                                        e->nargs, 0, &mowner9);
                if (!method9)
                    method9 = try_member_template(base_sid9, plain, argt, e->nargs,
                                                  e->args, callee, e->line);
                if (method9 && !method9->is_static_member) {
                    uint16_t w9 = call_method_fn_sid(method9,
                        adjust_this(adj9, base_sid9, mowner9 >= 0 ? mowner9 : base_sid9),
                        e->args, e->nargs, e->line, cur_this_struct);
                    return wrap_call_result(method9, w9, e->line);
                }
            }
        }
    }
    char alias_tgt9[256] = "";
    {
        const CppUsing *au9 = find_ns_using_alias(canon_full);
        if (au9) snprintf(alias_tgt9, sizeof(alias_tgt9), "%s", au9->qname);
    }
    int adl_ns[32];
    int nadl = 0;
    for (int i = 0; i < e->nargs; i++) collect_type_ns(&argt[i], adl_ns, &nadl, 32);
    /* visibility predicate via a small local macro-like inline check */
    bool any_strict = false;
    for (int pass = 0; pass < 2 && !any_strict; pass++) {
        for (int i = 0; i < TU->nfn; i++) {
            CppFunction *fn = &TU->fns[i];
            if ((fn->is_method && !fn->is_static_member) || fn->is_tpl_prototype ||
                (!qualified_call && fn->is_static_member &&
                 fn->this_struct != cur_this_struct) ||
                strcmp(fn->name, plain)) continue;
            if (qualified_call) {
                char fname[512];
                cpp_qualify(fname, sizeof(fname), fn->ns, fn->name);
                /* anonymous-namespace members are found as if in the parent */
                if (!strcmp(fname, canon_full) ||
                    (canon_qname9[0] && !strcmp(fname, canon_qname9)) ||
                    (alias_tgt9[0] && !strcmp(fname, alias_tgt9)) ||
                    (fn->is_static_member && alias_sid9 >= 0 &&
                     fn->this_struct == alias_sid9)) { any_strict = true; break; }
                char alt[512];
                snprintf(alt, sizeof(alt), "%s", fname);
                if (!strcmp(alt, canon_full)) { any_strict = true; break; }
                continue;
            }
            bool vis = ns_in_chain(cur_fn_ns, fn->ns_id);
            for (int u = 0; u < nactive_usings && !vis; u++) {
                if (active_usings[u].is_namespace && active_usings[u].target_ns == fn->ns_id)
                    vis = true;
                else if (!active_usings[u].is_namespace) {
                    const char *dq = active_usings[u].qname;
                    const char *dlast = dq;
                    for (const char *q = dq; *q; q++)
                        if (q[0] == ':' && q[1] == ':') dlast = q + 2;
                    if (!strcmp(dlast, plain)) {
                        char dprefix[256];
                        size_t dplen = dlast == dq ? 0 : (size_t)(dlast - dq) - 2;
                        if (dplen >= sizeof(dprefix)) dplen = sizeof(dprefix) - 1;
                        memcpy(dprefix, dq, dplen);
                        dprefix[dplen] = '\0';
                        if (!strcmp(dprefix, fn->ns)) vis = true;
                    }
                }
            }
            for (int a = 0; a < nadl && !vis; a++)
                if (adl_ns[a] == fn->ns_id) vis = true;
            if (vis) { any_strict = true; break; }
        }
        (void)pass;
    }
    CppFunction *best = NULL;
    int best_score = 1 << 28;
    for (int i = 0; i < TU->nfn; i++) {
        CppFunction *fn = &TU->fns[i];
        if ((fn->is_method && !fn->is_static_member) || fn->is_tpl_prototype ||
            (!qualified_call && fn->is_static_member &&
             fn->this_struct != cur_this_struct) ||
            strcmp(fn->name, plain)) continue;
        if (qualified_call) {
            char fname[512];
            cpp_qualify(fname, sizeof(fname), fn->ns, fn->name);
            if (strcmp(fname, canon_full) &&
                !(canon_qname9[0] && !strcmp(fname, canon_qname9)) &&
                !(alias_tgt9[0] && !strcmp(fname, alias_tgt9)) &&
                !(fn->is_static_member && alias_sid9 >= 0 &&
                  fn->this_struct == alias_sid9)) continue;
        } else if (any_strict) {
            bool vis = ns_in_chain(cur_fn_ns, fn->ns_id);
            for (int u = 0; u < nactive_usings && !vis; u++) {
                if (active_usings[u].is_namespace && active_usings[u].target_ns == fn->ns_id)
                    vis = true;
                else if (!active_usings[u].is_namespace) {
                    const char *dq = active_usings[u].qname;
                    const char *dlast = dq;
                    for (const char *q = dq; *q; q++)
                        if (q[0] == ':' && q[1] == ':') dlast = q + 2;
                    if (!strcmp(dlast, plain)) {
                        char dprefix[256];
                        size_t dplen = dlast == dq ? 0 : (size_t)(dlast - dq) - 2;
                        if (dplen >= sizeof(dprefix)) dplen = sizeof(dprefix) - 1;
                        memcpy(dprefix, dq, dplen);
                        dprefix[dplen] = '\0';
                        if (!strcmp(dprefix, fn->ns)) vis = true;
                    }
                }
            }
            for (int a = 0; a < nadl && !vis; a++)
                if (adl_ns[a] == fn->ns_id) vis = true;
            if (!vis) continue;
        }
        int min_args = fn->nparams;
        while (min_args > 0 && fn->params[min_args - 1].deflt) min_args--;
        if (!fn->variadic && (e->nargs < min_args || e->nargs > fn->nparams)) continue;
        int score = 0;
        for (int a = 0; a < e->nargs && a < fn->nparams; a++)
            score += arg_type_score(&fn->params[a].type, &argt[a]);
        if (score < best_score) {
            best_score = score;
            best = fn;
        }
    }
    if (!best && cur_this_struct >= 0 && !strstr(full, "::")) {
        int mowner2 = -1;
        CppFunction *method = find_method_full(cur_this_struct, plain, argt, e->nargs, 0, &mowner2);
        if (!method) {
            /* bare call to a member template of the enclosing class */
            method = try_member_template(cur_this_struct, plain, argt, e->nargs,
                                         e->args, callee, e->line);
            if (method) mowner2 = cur_this_struct;
        }
        if (method) {
            CppFunction *alt9 = prefer_member_template(cur_this_struct, plain, argt, e->nargs,
                                                       e->args, callee, e->line, method);
            if (alt9 && alt9 != method) { method = alt9; mowner2 = cur_this_struct; }
        }
        if (method) {
            if (method->is_static_member) {
                if (noemit > 0) return make_value(WIRE_NONE, method->ret);
                uint16_t w = invoke_free_exprs(method, e->args, e->nargs, 0, false, e->line);
                return wrap_call_result(method, w, e->line);
            }
            CppVar *tv = var_lookup("this");
            if (tv) {
                uint16_t taddr = load_at(stack_addr(tv->off), &tv->type, 0);
                uint16_t w = call_method_fn_sid(method, adjust_this(taddr, cur_this_struct, mowner2),
                                            e->args, e->nargs, e->line, cur_this_struct);
                return wrap_call_result(method, w, e->line);
            }
        }
    }
    {
        /* try every function template with this name: arity must fit,
         * all type params must bind, and (when a concrete overload
         * exists) the deduction must be exact for every argument */
        int best_tidx = -1;
        int best_pack_idx = -1;
        int best_pack_n = -1;
        CppType *best_pack_types = NULL;
        char best_pack_name[128] = "";
        int best_tscore = 1 << 28;
        CppType best_bound[CPP_MAX_TPL_PARAMS];
        int64_t best_bvals[CPP_MAX_TPL_PARAMS];
        bool best_bound_val[CPP_MAX_TPL_PARAMS];
        int best_lead = 0;
        memset(best_bound, 0, sizeof(best_bound));
        memset(best_bvals, 0, sizeof(best_bvals));
        memset(best_bound_val, 0, sizeof(best_bound_val));
        for (int tidx = 0; tidx < TU->ntemplate; tidx++) {
            const CppTemplate *tmpl = &TU->templates[tidx];
            if (tmpl->is_class || strcmp(tmpl->name, plain)) continue;
            CppFunction *proto = (CppFunction *)&tmpl->proto_fn;
            int min_req = proto->nparams;
            while (min_req > 0 && proto->params[min_req - 1].deflt) min_req--;
            if (!proto->variadic && (e->nargs < min_req || e->nargs > proto->nparams))
                continue;
            CppType bound[CPP_MAX_TPL_PARAMS];
            bool has[CPP_MAX_TPL_PARAMS] = {0};
            int64_t bvals[CPP_MAX_TPL_PARAMS] = {0};
            bool bound_val[CPP_MAX_TPL_PARAMS] = {0};
            memset(bound, 0, sizeof(bound));
            bool ok = true;
            for (int i = 0; i < proto->nparams && ok; i++) {
                if (i >= e->nargs) break;
                const CppType *pat = &proto->params[i].type;
                if (pat->template_param >= 0 && tmpl->param_is_value[pat->template_param]) {
                    int64_t vv;
                    if (!const_eval_local(e->args[i], &vv)) { ok = false; break; }
                    int pi = pat->template_param;
                    if (bound_val[pi] && bvals[pi] != vv) { ok = false; break; }
                    bvals[pi] = vv;
                    bound_val[pi] = true;
                    bound[pi] = narrow_literal_type(argt[i], e->args[i]);
                    has[pi] = true;
                    continue;
                }
                ok = bind_tpl_pattern_v(pat, &argt[i], bound, has, tmpl, bvals, bound_val);
            }
            if (!ok) continue;
            for (int pi = 0; pi < tmpl->nparams && ok; pi++) {
                if (!tmpl->param_is_value[pi] && !tmpl->param_is_pack[pi] && !has[pi] && !tmpl->has_param_default[pi])
                    ok = false;
            }
            if (!ok) continue;
            /* score: substituted params vs actual arg types */
            Subst sbx;
            memset(&sbx, 0, sizeof(sbx));
            sbx.tmpl = tmpl;
            for (int pi = 0; pi < tmpl->nparams; pi++) {
                sbx.types[pi] = bound[pi];
                sbx.has_type[pi] = has[pi];
                sbx.vals[pi] = bvals[pi];
                sbx.has_val[pi] = bound_val[pi];
            }
            int score = 0;
            for (int i = 0; i < e->nargs && i < proto->nparams; i++) {
                /*-dependent-member parameters are non-deduced contexts:
                 * they do not participate in deduction scoring */
                if (proto->params[i].type.template_param >= 0 &&
                    proto->params[i].type.dt_expr &&
                    proto->params[i].type.dt_expr->kind == CE_MEMBER)
                    continue;
                CppType sp = subst_type(&proto->params[i].type, &sbx);
                score += arg_type_score(&sp, &argt[i]);
            }
            if (best) {
                /* concrete overload exists: deduces must be exact */
                if (score != 0) continue;
            }
            if (score < best_tscore) {
                int lead = 0;
                while (lead < tmpl->nparams) {
                    bool is_bound = tmpl->param_is_value[lead] ? bound_val[lead] : has[lead];
                    if (!is_bound) break;
                    lead++;
                }
                best_tidx = tidx;
                best_tscore = score;
                best_lead = lead;
                memcpy(best_bound, bound, sizeof(bound));
                memcpy(best_bvals, bvals, sizeof(bvals));
                memcpy(best_bound_val, bound_val, sizeof(bound_val));
                best_pack_idx = -1;
                best_pack_n = -1;
                best_pack_types = NULL;
                best_pack_name[0] = '\0';
                for (int pi9 = 0; pi9 < tmpl->nparams; pi9++) {
                    if (!tmpl->param_is_pack[pi9]) continue;
                    int pp9 = -1;
                    for (int i9 = 0; i9 < proto->nparams; i9++)
                        if (proto->params[i9].type.template_param == pi9) { pp9 = i9; break; }
                    if (pp9 < 0) continue;
                    int pn9 = e->nargs - pp9;
                    if (pn9 < 0) pn9 = 0;
                    CppType *pb9 = cpp_alloc(sizeof(CppType) * (size_t)(pn9 ? pn9 : 1));
                    for (int ai9 = 0; ai9 < pn9; ai9++) pb9[ai9] = argt[pp9 + ai9];
                    best_pack_idx = pi9;
                    best_pack_n = pn9;
                    best_pack_types = pb9;
                    snprintf(best_pack_name, sizeof(best_pack_name), "%s",
                             proto->params[pp9].name);
                    break;
                }
            }
        }
        if (best_tidx >= 0 && !(best && best->is_explicit_spec) &&
            (!best || best->is_tpl_prototype || best_tscore < best_score)) {
            int fidx = best_pack_idx >= 0
                ? cpp_instantiate_function_template_ex(best_tidx, best_bound, best_bvals,
                                                       best_lead, best_pack_types,
                                                       best_pack_idx, best_pack_n,
                                                       best_pack_name)
                : cpp_instantiate_function_template(best_tidx, best_bound,
                                                    best_bvals, best_lead);
            uint16_t w = invoke_free_exprs(&TU->fns[fidx], e->args, e->nargs, 0, false, e->line);
            return wrap_call_result(&TU->fns[fidx], w, e->line);
        }
    }
    if (best) {
        uint16_t w = invoke_free_exprs(best, e->args, e->nargs, 0, false, e->line);
        return wrap_call_result(best, w, e->line);
    }
    /* extern (C library) fallthrough */
    if (!strcmp(plain, "operator delete") || !strcmp(plain, "operator delete[]") ||
        !strcmp(plain, "operator new") || !strcmp(plain, "operator new[]")) {
        /* no user-defined overload matched: default allocation via
         * malloc/free (mirrors delete-expression lowering) */
        bool is_del = plain[9] == 'd';
        if (e->nargs >= 1) {
            CppValue v0 = lower_expr(e->args[0]);
            uint16_t wires[1] = {rvalue_of(v0)};
            CppType types[1];
            if (is_del) {
                types[0] = cpp_type_scalar(TY_VOID);
                types[0].ptr = 1;
                emit_extern_call("free", wires, types, 1, e->line);
                return make_value(const_int(0), cpp_type_scalar(TY_VOID));
            }
            types[0] = cpp_type_scalar(TY_U64);
            uint16_t w9 = emit_extern_call("malloc", wires, types, 1, e->line);
            CppType pt9 = cpp_type_scalar(TY_VOID);
            pt9.ptr = 1;
            return make_value(w9, pt9);
        }
    }
    {
        uint16_t wires[128];
        CppType types[128];
        for (int i = 0; i < e->nargs; i++) {
            CppValue v = lower_expr(e->args[i]);
            CppType t = decay_type(&v.type);
            if (v.type.struct_id >= 0 && !v.lvalue)
                cpp_die(e->line, "passing structs to C functions is not supported yet");
            wires[i] = rvalue_of(v);
            /* varargs promotion for known printf-family; float->double
             * promotion for libm functions (double prototypes) */
            const KnownExtern *spec = known_find(plain);
            if (spec && ((t.base == TY_F32 && type_is_float(&t) &&
                          (spec->ret == TY_F64 || (spec->variadic && i >= spec->fixed))) ||
                         (spec->ret == TY_F64 && t.ptr == 0 && !t.is_ref &&
                          type_is_integral(&t)))) {
                CppType prom = cpp_type_scalar(TY_F64);
                wires[i] = convert_wire(wires[i], &t, &prom, e->line);
                t = prom;
            } else if (spec && spec->variadic && i >= spec->fixed) {
                CppType prom = t;
                if (t.ptr == 0 && t.base != TY_I64 && t.base != TY_U64 && t.base != TY_F64)
                    prom = cpp_type_scalar(type_is_unsigned(&t) ? TY_U32 : TY_I32);
                wires[i] = convert_wire(wires[i], &t, &prom, e->line);
                t = prom;
            }
            types[i] = t;
        }
        uint16_t w = emit_extern_call(plain, wires, types, e->nargs, e->line);
        const KnownExtern *spec = known_find(plain);
        CppType ret = cpp_type_scalar(spec ? spec->ret : TY_I64);
        ret.ptr = spec ? spec->ret_ptr : 0;
        return make_value(w, ret);
    }
}

static CppValue lower_incdec(CppExpr *e, bool prefix) {
    {
        int sn9 = noemit;
        noemit++;
        CppValue pv9 = lower_expr(e->a);
        noemit = sn9;
        if (type_is_insert_iter(&pv9.type)) {
            CppValue lv9 = lower_lvalue(e->a);
            CppStruct *is9 = &TU->structs[pv9.type.struct_id];
            if (is9->aux_int == 4) {
                if (!prefix) {
                    uint32_t sz9 = cpp_type_size(&pv9.type);
                    uint32_t toff9 = stack_alloc(sz9 ? sz9 : 8, cpp_type_align(&pv9.type));
                    uint16_t ta9 = stack_addr(toff9);
                    node(OP_MEM_BLOCK, 0, 0, ta9, lv9.addr, (int32_t)sz9);
                    istream_iter_extract(lv9.addr, &pv9.type, e->line);
                    return make_lvalue(ta9, pv9.type);
                }
                istream_iter_extract(lv9.addr, &pv9.type, e->line);
                return make_lvalue(lv9.addr, pv9.type);
            }
            return make_lvalue(lv9.addr, pv9.type);
        }
    }
    CppValue lv = lower_lvalue(e->a);
    CppType t = lv.type;
    uint16_t old = load_at(lv.addr, &t, 0);
    uint16_t nv;
    if (type_is_float(&t)) {
        uint16_t delta = t.base == TY_F32 ? const_f32(1.0f) : const_f64(1.0);
        uint8_t fl = FLAG_PURE | FLAG_FLOAT | (t.base == TY_F32 ? FLAG_F32 : 0);
        nv = node(e->op == TOP_INC ? OP_FADD : OP_FSUB, fl, 0, old, delta, 0);
    } else {
        uint16_t delta;
        if (t.ptr > 0 || t.ndims > 0) {
            CppType et = elem_type(&t);
            delta = const_int((int64_t)cpp_type_size(&et));
        } else delta = const_int(1);
        nv = node(e->op == TOP_INC ? OP_ADD : OP_SUB, FLAG_PURE, 0, old, delta, 0);
    }
    uint16_t stored = convert_wire(nv, &t, &t, e->line);
    store_at(lv.addr, &t, 0, stored);
    if (prefix) return make_value(stored, t);
    return make_value(old, t);
}


/* ---- exceptions: runtime frame chain over setjmp/longjmp ----
 * Frame layout (stack): [jmp_buf 1024][tag 8][payload 512][prev 8].
 * A TU-global head pointer chains live try frames; throw writes the
 * tag/payload into the head frame and longjmps to its buffer, so
 * exceptions cross function boundaries. Destructors run for the
 * throwing function's locals (intermediate frames' locals are not
 * unwound in v1). */
#define EXC_BUF_SZ 1024
#define EXC_TAG_OFF 1024
#define EXC_PAYLOAD_OFF 1032
#define EXC_PREV_OFF 1544
#define EXC_FRAME_SZ 1552

static uint32_t exc_head_off;
static bool exc_head_ready;
static struct {
    int tag_off;
    int payload_off;
    int var_floor;
    bool active;
} cur_exc_origin;

static int64_t type_tag_of(const CppType *t) {
    if (t->struct_id >= 0 && t->ptr == 0 && t->ndims == 0 && !t->is_member_ptr)
        return (int64_t)t->struct_id + 1;
    int base = t->is_member_ptr ? TY_I64 : t->base;
    return -(int64_t)(1 + base + t->ptr * 32 + (t->ndims ? 1024 : 0));
}

static uint16_t emit_catch_match(uint16_t tagw, CppStmt *handler, int line) {
    (void)line;
    if (handler->case_is_default)
        return const_int(1);
    CppType *ct = &handler->decls[0].type;
    if (ct->struct_id >= 0 && ct->ptr == 0 && ct->ndims == 0) {
        uint16_t acc = const_int(0);
        for (int sid = 0; sid < TU->nstruct; sid++) {
            if (sid != ct->struct_id && !struct_derives_from(sid, ct->struct_id, 0))
                continue;
            uint16_t eq = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, tagw,
                               const_int((int64_t)sid + 1), 0);
            acc = node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, acc, eq, 0);
        }
        return acc;
    }
    return node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, tagw,
                const_int(type_tag_of(ct)), 0);
}

static uint16_t exc_load_head(void) {
    CppType pt = cpp_type_scalar(TY_VOID);
    pt.ptr = 1;
    return load_at(glob_addr(exc_head_off), &pt, 0);
}

static void exc_store_head(uint16_t v) {
    CppType pt = cpp_type_scalar(TY_VOID);
    pt.ptr = 1;
    store_at(glob_addr(exc_head_off), &pt, 0, v);
}

static void exc_longjmp_to(uint16_t frame_addr, int line) {
    uint16_t aws[2] = {frame_addr, const_int(1)};
    CppType ats[2] = {cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_I32)};
    ats[0].ptr = 1;
    emit_extern_call("longjmp", aws, ats, 2, line);
    node(OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, 0);
}

static void exc_terminate(int line) {
    emit_extern_call("abort", NULL, NULL, 0, line);
    node(OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, 0);
}

static CppValue throw_value(CppValue v, CppType tt, int line);
static void throw_std_exception(const char *tname, const char *msg, int line) {
    int sid = -1;
    for (int i = 0; i < TU->nstruct; i++) {
        if (!strcmp(TU->structs[i].name, tname)) { sid = i; break; }
    }
    if (sid < 0) cpp_die(line, "exception type '%s' is not defined", tname);
    CppType tt = cpp_type_scalar(TY_VOID);
    tt.struct_id = sid;
    tt.template_param = -1;
    uint32_t sz = cpp_type_size(&tt);
    uint32_t off = stack_alloc(sz ? sz : 8, cpp_type_align(&tt));
    uint16_t addr = stack_addr(off);
    zero_fill(addr, sz ? sz : 8, line);
    if (TU->structs[sid].nfields > 0) {
        CppField *f0 = &TU->structs[sid].fields[0];
        if (f0->type.ptr > 0 && f0->type.base == TY_I8)
            store_at(add_off(addr, (int32_t)f0->offset), &f0->type, 0,
                     str_addr(msg, strlen(msg)));
    }
    if (noemit == 0)
        (void)throw_value(make_value(addr, tt), tt, line);
}

static CppValue throw_value(CppValue v, CppType tt, int line) {
    CppType i64t = cpp_type_scalar(TY_U64);
    uint16_t head = exc_load_head();
    uint32_t skip = cf_new_label(line);
    uint16_t isnull = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, head, const_int(0), 0);
    node(OP_BRNZ, 0, 0, isnull, WIRE_NONE, (int32_t)skip);
    store_at(add_off(head, EXC_TAG_OFF), &i64t, 0,
             const_int(type_tag_of(&tt)));
    {
        uint32_t sz = cpp_type_size(&tt);
        if (sz > 512)
            cpp_die(line, "thrown type is too large for the exception frame (512 bytes)");
        if (tt.struct_id >= 0 && tt.ptr == 0 && tt.ndims == 0) {
            uint16_t src = v.lvalue ? v.addr : v.wire;
            node(OP_MEM_BLOCK, 0, 0, add_off(head, EXC_PAYLOAD_OFF), src, (int32_t)sz);
        } else {
            store_at(add_off(head, EXC_PAYLOAD_OFF), &tt, 0,
                     convert_wire(rvalue_of(v), &v.type, &tt, line));
        }
    }
    emit_dtors_from(cur_local_base, line);
    exc_longjmp_to(head, line);
    emit_label(skip);
    emit_dtors_from(cur_local_base, line);
    exc_terminate(line);
    return make_value(const_int(0), cpp_type_scalar(TY_VOID));
}

static CppValue throw_tagged(uint16_t tagw, uint16_t payload_addr, uint32_t sz, int line) {
    CppType i64t = cpp_type_scalar(TY_U64);
    uint16_t head = exc_load_head();
    uint32_t skip = cf_new_label(line);
    uint16_t isnull = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, head, const_int(0), 0);
    node(OP_BRNZ, 0, 0, isnull, WIRE_NONE, (int32_t)skip);
    store_at(add_off(head, EXC_TAG_OFF), &i64t, 0, tagw);
    if (sz > 512)
        cpp_die(line, "thrown type is too large for the exception frame (512 bytes)");
    node(OP_MEM_BLOCK, 0, 0, add_off(head, EXC_PAYLOAD_OFF), payload_addr, sz);
    emit_dtors_from(cur_local_base, line);
    exc_longjmp_to(head, line);
    emit_label(skip);
    emit_dtors_from(cur_local_base, line);
    exc_terminate(line);
    return make_value(const_int(0), cpp_type_scalar(TY_VOID));
}

static CppType exception_ptr_type_of(int line) {
    for (int i = 0; i < TU->nstruct; i++)
        if (!strcmp(TU->structs[i].name, "exception_ptr")) {
            CppType t = cpp_type_scalar(TY_VOID);
            t.struct_id = i;
            t.template_param = -1;
            return t;
        }
    cpp_die(line, "exception_ptr type is not defined (include <exception>)");
    return cpp_type_scalar(TY_VOID);
}

static uint16_t exc_block_new(uint16_t tagw, uint16_t payload_addr, uint32_t sz, int line) {
    CppType i64t = cpp_type_scalar(TY_U64);
    CppType pt = cpp_type_scalar(TY_VOID);
    pt.ptr = 1;
    uint16_t aws[1] = {const_int(520)};
    CppType ats[1] = {i64t};
    uint16_t blk = emit_extern_call("malloc", aws, ats, 1, line);
    store_at(blk, &i64t, 0, tagw);
    uint16_t maws[3] = {add_off(blk, 8), payload_addr, const_int((int64_t)sz)};
    CppType mats[3] = {pt, pt, i64t};
    emit_extern_call("memcpy", maws, mats, 3, line);
    return blk;
}

static CppValue make_exception_ptr_value(CppExpr *arg, int line) {
    CppValue v = lower_expr(arg);
    CppType tt = decay_type(&v.type);
    tt.is_ref = 0;
    tt.ref_kind = 0;
    tt = narrow_literal_type(tt, arg);
    uint32_t sz = cpp_type_size(&tt);
    if (sz == 0) sz = 8;
    if (sz > 512) sz = 512;
    uint16_t src;
    if (tt.struct_id >= 0 && tt.ptr == 0 && tt.ndims == 0) {
        src = v.lvalue ? v.addr : v.wire;
    } else {
        uint32_t off = stack_alloc(8, 8);
        src = stack_addr(off);
        store_at(src, &tt, 0, convert_wire(rvalue_of(v), &v.type, &tt, line));
        sz = 8;
    }
    uint16_t blk = exc_block_new(const_int((int64_t)type_tag_of(&tt)), src, sz, line);
    CppType et = exception_ptr_type_of(line);
    uint32_t off = stack_alloc(8, 8);
    uint16_t addr = stack_addr(off);
    CppType pt = cpp_type_scalar(TY_VOID);
    pt.ptr = 1;
    store_at(addr, &pt, 0, blk);
    return make_value(addr, et);
}

static CppValue current_exception_value(int line) {
    CppType et = exception_ptr_type_of(line);
    uint32_t off = stack_alloc(8, 8);
    uint16_t addr = stack_addr(off);
    CppType pt = cpp_type_scalar(TY_VOID);
    pt.ptr = 1;
    CppType i64t = cpp_type_scalar(TY_U64);
    if (!cur_exc_origin.active) {
        store_at(addr, &pt, 0, const_int(0));
        return make_value(addr, et);
    }
    uint16_t tagw = load_at(stack_addr(cur_exc_origin.tag_off), &i64t, 0);
    uint16_t blk = exc_block_new(tagw, stack_addr(cur_exc_origin.payload_off), 512, line);
    store_at(addr, &pt, 0, blk);
    return make_value(addr, et);
}

static CppValue rethrow_exception_value(CppValue v, int line) {
    CppType pt = cpp_type_scalar(TY_VOID);
    pt.ptr = 1;
    CppType i64t = cpp_type_scalar(TY_U64);
    uint16_t src = v.lvalue ? v.addr : v.wire;
    uint16_t blk = load_at(src, &pt, 0);
    uint32_t ok_lbl = cf_new_label(line);
    uint16_t isnull = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, blk, const_int(0), 0);
    node(OP_BRZ, 0, 0, isnull, WIRE_NONE, (int32_t)ok_lbl);
    exc_terminate(line);
    emit_label(ok_lbl);
    uint16_t tagw = load_at(blk, &i64t, 0);
    return throw_tagged(tagw, add_off(blk, 8), 512, line);
}

static CppValue emit_throw(CppExpr *expr, int line) {
    CppType i64t = cpp_type_scalar(TY_U64);
    if (!expr) {
        /* bare rethrow: copy tag/payload from the caught exception's
         * frame into the next enclosing frame */
        if (!cur_exc_origin.active)
            cpp_die(line, "bare 'throw' outside a catch handler");
        uint16_t target = exc_load_head();
        uint16_t isnull = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, target, const_int(0), 0);
        uint32_t done = cf_new_label(line);
        node(OP_BRNZ, 0, 0, isnull, WIRE_NONE, (int32_t)done);
        uint16_t tagv = load_at(stack_addr(cur_exc_origin.tag_off), &i64t, 0);
        store_at(add_off(target, EXC_TAG_OFF), &i64t, 0, tagv);
        node(OP_MEM_BLOCK, 0, 0, add_off(target, EXC_PAYLOAD_OFF),
             stack_addr(cur_exc_origin.payload_off), 512);
        emit_dtors_from(cur_exc_origin.var_floor, line);
        exc_longjmp_to(target, line);
        emit_label(done);
        exc_terminate(line);
        return make_value(const_int(0), cpp_type_scalar(TY_VOID));
    }
    CppValue v = lower_expr(expr);
    CppType tt = v.type;
    tt.is_ref = 0;
    tt.ref_kind = 0;
    if (expr->kind == CE_INT) {
        tt = cpp_type_scalar(expr->ival >= INT32_MIN && expr->ival <= INT32_MAX
                                 ? TY_I32 : TY_I64);
    }
    if (tt.ndims > 0) tt = decay_type(&tt);
    return throw_value(v, tt, line);
}



/* Memoized noemit probe: CE_BIN/CE_UN/CE_POST lower their operands once
 * under noemit just to learn their types, then again for real.  On a deep
 * expression tree that is exponential (each level probes its subtree and
 * then re-lowers it, and the probe itself does the same).  Probe results
 * are only ever used for their type, and an expr node's type is fixed for
 * its lifetime, so cache it on the node (clone_expr clears the cache). */
static uint32_t cf_align_up32(uint32_t v, uint32_t a) {
    return a <= 1 ? v : (v + a - 1) & ~(a - 1);
}

/* ---- lambda lowering ---- */
static CppValue lambda_ident_lvalue(const char *name, int line) {
    CppExpr tmp;
    memset(&tmp, 0, sizeof(tmp));
    tmp.kind = CE_IDENT;
    tmp.line = line;
    snprintf(tmp.name, sizeof(tmp.name), "%s", name);
    return lower_lvalue(&tmp);
}

static CppType lambda_strip_ref_type(CppType t) {
    t.is_ref = 0;
    t.ref_kind = 0;
    t.dt_expr = NULL;
    t.is_decltype_auto = false;
    return t;
}

/* when set (return-type deduction probes), capture collection only
 * considers vars at or above this index: probes run with the defining
 * function's locals present, but nested lambdas must only capture the
 * probe's own pushed vars (this/params/ref-captures) */

/* effective capture list: explicit + defaults from in-scope locals.
 * Appends defaults into e->lam_caps (capacity 64 from the parser). */
static void lambda_collect_captures(CppExpr *e, int line) {
    (void)line;
    if (e->lam_default == 0) return;
    if (cur_this_struct >= 0) {
        bool has_this = false;
        for (int c = 0; c < e->nlam_caps; c++)
            if (!strcmp(e->lam_caps[c].name, "this")) has_this = true;
        if (!has_this && e->nlam_caps < 64) {
            CppLambdaCapture *cap = &e->lam_caps[e->nlam_caps++];
            memset(cap, 0, sizeof(*cap));
            snprintf(cap->name, sizeof(cap->name), "%s", "this");
            cap->mode = 2;
        }
    }
    int mode = e->lam_default == 2 ? 1 : 0;
    int cap_floor9 = cur_local_base;
    if (lam_collect_floor > cap_floor9) cap_floor9 = lam_collect_floor;
    for (int i = cap_floor9; i < nvars; i++) {
        CppVar *v = &vars[i];
        if (!v->name[0] || !strcmp(v->name, "this")) continue;
        if (!strncmp(v->name, "__cf_", 5)) continue;
        if (strstr(v->name, "::")) continue;
        bool dup = false;
        for (int c = 0; c < e->nlam_caps; c++)
            if (!strcmp(e->lam_caps[c].name, v->name)) dup = true;
        if (dup || e->nlam_caps >= 64) continue;
        CppLambdaCapture *cap = &e->lam_caps[e->nlam_caps++];
        memset(cap, 0, sizeof(*cap));
        snprintf(cap->name, sizeof(cap->name), "%s", v->name);
        cap->mode = mode;
    }
}

static int lambda_closure_struct(CppExpr *e, int line) {
    if (e->lam_sid >= 0) return e->lam_sid;
    lambda_collect_captures(e, line);
    /* field types per capture */
    typedef struct { char name[128]; CppType type; } LamField;
    LamField fields[64];
    int nf = 0;
    for (int c = 0; c < e->nlam_caps; c++) {
        CppLambdaCapture *cap = &e->lam_caps[c];
        LamField *lf = &fields[nf++];
        memset(lf, 0, sizeof(*lf));
        if (cap->mode == 2 || cap->mode == 3) {
            snprintf(lf->name, sizeof(lf->name), "%s", "__this");
            lf->type = cpp_type_scalar(TY_VOID);
            /* enclosing object type: through a nested lambda's __this
             * capture when already inside another lambda */
            int enc9 = cur_this_struct;
            if (enc9 >= 0) {
                CppStruct *ecs9 = &TU->structs[enc9];
                for (int fi9 = 0; fi9 < ecs9->nfields; fi9++)
                    if (!strcmp(ecs9->fields[fi9].name, "__this") &&
                        ecs9->fields[fi9].type.ptr > 0 &&
                        ecs9->fields[fi9].type.struct_id >= 0)
                        enc9 = ecs9->fields[fi9].type.struct_id;
            }
            if (enc9 >= 0) lf->type.struct_id = enc9;
            if (cap->mode == 2) lf->type.ptr = 1; /* [this]: pointer */
            continue; /* [*this] (mode 3): object copy by value */
        }
        snprintf(lf->name, sizeof(lf->name), "%s", cap->name);
        CppType ct;
        if (cap->init) {
            int saved = noemit;
            noemit++;
            CppValue pv = lower_expr(cap->init);
            noemit = saved;
            ct = pv.type;
        } else {
            CppValue lv = lambda_ident_lvalue(cap->name, line);
            ct = lv.type;
        }
        ct = lambda_strip_ref_type(ct);
        if (cap->mode == 1) ct.ptr++;
        lf->type = ct;
    }
    if (TU->nstruct == TU->struct_cap) {
        TU->struct_cap = TU->struct_cap ? TU->struct_cap * 2 : 32;
        TU->structs = realloc(TU->structs, (size_t)TU->struct_cap * sizeof(CppStruct));
    }
    int sid = TU->nstruct++;
    CppStruct *s = &TU->structs[sid];
    memset(s, 0, sizeof(*s));
    snprintf(s->name, sizeof(s->name), "__cf_lambda_%d", sid);
    s->dtor_fn = -1;
    s->dep_proto = -1;
    s->dep_tmpl_param = -1;

    s->parent_struct = -1;
    s->vtable_off = -1;
    s->vtable_gv = -1;
    s->tpl_template = -1;
    s->ns_id = cur_fn_ns;
    s->is_class = true;
    s->align = 1;
    uint32_t off = 0, maxal = 1;
    s->nfields = nf;
    for (int i = 0; i < nf; i++) {
        CppField *f = &s->fields[i];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", fields[i].name);
        f->type = fields[i].type;
        f->size = cpp_type_size(&fields[i].type);
        uint32_t al = cpp_type_align(&fields[i].type);
        if (al > maxal) maxal = al;
        off = cf_align_up32(off, al);
        f->offset = off;
        off += f->size;
    }
    s->align = maxal;
    s->size = cf_align_up32(off, maxal);
    s->ir_id = (int)g_cf.struct_count++;
    if (s->ir_id >= MAX_STRUCTS) cpp_die(line, "cpp: too many structs");
    register_struct_ir_lower(s);
    e->lam_sid = sid;
    return sid;
}

static CppExpr *lambda_first_return_expr(CppStmt *top) {
    CppStmt *stack2[256];
    int sp = 0;
    if (!top) return NULL;
    stack2[sp++] = top;
    while (sp > 0) {
        CppStmt *cs = stack2[--sp];
        if (cs->kind == CS_RETURN) return cs->expr; /* may be NULL (bare return) */
        for (int bi = 0; bi < cs->nbody && sp < 256; bi++) stack2[sp++] = cs->body[bi];
        if (sp < 256 && cs->s1) stack2[sp++] = cs->s1;
        if (sp < 256 && cs->s2) stack2[sp++] = cs->s2;
        if (sp < 256 && cs->s3) stack2[sp++] = cs->s3;
    }
    return NULL;
}

/* Auto return deduction from a literal yields int/unsigned int in C++;
 * our literals are I64/U64 throughout, so narrow literal-derived types. */
static bool literal_int_expr(CppExpr *e) {
    if (!e) return false;
    if (e->kind == CE_INT) return true;
    if (e->kind == CE_UN && (e->op == TOP_MINUS || e->op == TOP_PLUS))
        return literal_int_expr(e->a);
    if (e->kind == CE_BIN) return literal_int_expr(e->a) && literal_int_expr(e->b);
    if (e->kind == CE_TERN) return literal_int_expr(e->b) && literal_int_expr(e->c);
    return false;
}
static CppType narrow_literal_type(CppType t, CppExpr *rex) {
    if (rex && literal_int_expr(rex) && !t.ptr && t.struct_id < 0 && t.ndims == 0) {
        int64_t v;
        if (cpp_const_eval_expr(rex, &v)) {
            if (t.base == TY_I64 && v >= -2147483648LL && v <= 2147483647LL) t.base = TY_I32;
            else if (t.base == TY_U64 && v >= 0 && v <= 4294967295LL) t.base = TY_U32;
            return t;
        }
        if (rex->kind == CE_INT) {
            if (t.base == TY_I64) t.base = TY_I32;
            else if (t.base == TY_U64) t.base = TY_U32;
        }
    }
    return t;
}

static CppType lambda_deduce_ret(CppExpr *e, int sid, int line) {
    if (e->lam_has_ret) return e->lam_ret;
    CppExpr *rex = lambda_first_return_expr(e->stmt);
    if (!rex) return cpp_type_scalar(TY_VOID);
    /* probe with a fake this + ref-capture vars in scope */
    int saved_nvars = nvars;
    CppType cpt = cpp_type_scalar(TY_VOID);
    cpt.struct_id = sid;
    cpt.ptr = 1;
    uint32_t sz = cpp_type_size(&(CppType){.struct_id = sid});
    uint32_t toff = stack_alloc(sz ? sz : 8, 8);
    uint16_t taddr = stack_addr(toff);
    uint32_t soff = stack_alloc(8, 8);
    CppVar *tv = var_push("this", cpt);
    tv->off = soff;
    store_at(stack_addr(soff), &cpt, 0, taddr);
    for (int c = 0; c < e->nlam_caps; c++) {
        CppLambdaCapture *cap = &e->lam_caps[c];
        if (cap->mode != 1) continue;
        CppField *f = lookup_field(sid, cap->name, NULL, NULL, 0);
        if (!f) continue;
        CppType rt = f->type;
        rt.ptr--;
        rt.is_ref = 1;
        rt.ref_kind = 1;
        uint32_t slot = stack_alloc(8, 8);
        CppVar *v = var_push(cap->name, rt);
        v->off = slot;
        CppType pt2 = rt;
        pt2.is_ref = 0;
        pt2.ptr++;
        store_at(stack_addr(slot), &pt2, 0, const_int(0));
    }
    for (int i = 0; i < e->nlam_params; i++) {
        if (!e->lam_params[i].name[0]) continue;
        CppVar *v = var_push(e->lam_params[i].name, e->lam_params[i].type);
        v->off = stack_alloc(8, 8);
    }
    int saved = noemit;
    int saved_floor9 = lam_collect_floor;
    lam_collect_floor = saved_nvars;
    noemit++;
    CppValue pv = lower_expr(rex);
    lam_collect_floor = saved_floor9;
    noemit = saved;
    nvars = saved_nvars;
    CppType rt = pv.type;
    rt = lambda_strip_ref_type(rt);
    rt = narrow_literal_type(rt, rex);
    if (rt.ndims > 0) rt = decay_type(&rt);
    (void)line;
    return rt;
}

static void lambda_ensure_operator(CppExpr *e, int line) {
    if (e->lam_fn >= 0 || e->lam_fn == -2) return;
    int sid = e->lam_sid;
    bool generic = false;
    for (int i = 0; i < e->nlam_params; i++)
        if (e->lam_params[i].type.is_auto) generic = true;
    if (generic) {
        /* register operator() as a member function template */
        if (TU->ntemplate == TU->template_cap) {
            TU->template_cap = TU->template_cap ? TU->template_cap * 2 : 16;
            TU->templates = realloc(TU->templates, (size_t)TU->template_cap * sizeof(CppTemplate));
        }
        int tidx = TU->ntemplate++;
        CppTemplate *mt = &TU->templates[tidx];
        memset(mt, 0, sizeof(*mt));
        mt->is_class = false;
        mt->member_of = sid;
        mt->member_param_base = 0;
        snprintf(mt->name, sizeof(mt->name), "%s", "operator()");
        CppFunction *pf = &mt->proto_fn;
        memset(pf, 0, sizeof(*pf));
        pf->core = -1;
        pf->extern_id = -1;
        pf->is_tpl_prototype = true;
        pf->is_method = true;
        pf->is_lambda_op = true;
        pf->lam_caps = e->lam_caps;
        pf->nlam_caps = e->nlam_caps;
        snprintf(pf->name, sizeof(pf->name), "%s", "operator()");
        pf->this_struct = sid;
        pf->ns_id = TU->structs[sid].ns_id;
        pf->body = e->stmt;
        pf->defined = true;
        pf->params[0].type = cpp_type_scalar(TY_VOID);
        pf->params[0].type.struct_id = sid;
        pf->params[0].type.ptr = 1;
        snprintf(pf->params[0].name, sizeof(pf->params[0].name), "%s", "this");
        int tp = 0;
        pf->nparams = 1;
        for (int i = 0; i < e->nlam_params; i++) {
            CppParam *lp = &pf->params[pf->nparams++];
            *lp = e->lam_params[i];
            if (lp->type.is_auto) {
                CppType tt = cpp_type_scalar(TY_VOID);
                tt.template_param = tp;
                tt.ptr = lp->type.ptr;
                tt.is_ref = lp->type.is_ref;
                tt.ref_kind = lp->type.ref_kind;
                tt.is_const = lp->type.is_const;
                lp->type = tt;
                if (tp < CPP_MAX_TPL_PARAMS) {
                    mt->param_is_value[tp] = 0;
                    snprintf(mt->param_names[tp], sizeof(mt->param_names[0]), "auto%d", tp);
                }
                tp++;
            }
        }
        mt->nparams = tp;
        pf->variadic = e->lam_variadic;
        pf->ret = e->lam_has_ret ? e->lam_ret : cpp_type_scalar(TY_VOID);
        if (!e->lam_has_ret && pf->nparams > 1)
            pf->ret = pf->params[1].type;
        e->lam_fn = -2;
        return;
    }
    /* concrete operator() */
    CppType ret = lambda_deduce_ret(e, sid, line);
    if (TU->nfn == TU->fn_cap) {
        TU->fn_cap = TU->fn_cap ? TU->fn_cap * 2 : 32;
        TU->fns = realloc(TU->fns, (size_t)TU->fn_cap * sizeof(CppFunction));
    }
    int fidx = TU->nfn++;
    CppFunction *fn = &TU->fns[fidx];
    memset(fn, 0, sizeof(*fn));
    fn->core = -1;
    fn->extern_id = -1;
    fn->tpl_template = -1;
    fn->this_struct = sid;
    fn->is_method = true;
    fn->is_lambda_op = true;
    fn->lam_caps = e->lam_caps;
    fn->nlam_caps = e->nlam_caps;
    snprintf(fn->name, sizeof(fn->name), "%s", "operator()");
    fn->ns_id = TU->structs[sid].ns_id;
    cpp_ns_name(TU, fn->ns_id, TU->structs[sid].name, fn->ns, sizeof(fn->ns));
    fn->ret = ret;
    fn->body = e->stmt;
    fn->defined = true;
    fn->variadic = e->lam_variadic;
    fn->params[0].type = cpp_type_scalar(TY_VOID);
    fn->params[0].type.struct_id = sid;
    fn->params[0].type.ptr = 1;
    snprintf(fn->params[0].name, sizeof(fn->params[0].name), "%s", "this");
    fn->nparams = 1 + e->nlam_params;
    for (int i = 0; i < e->nlam_params; i++)
        fn->params[1 + i] = e->lam_params[i];
    cpp_mangle_function(fn, fn->mangled, sizeof(fn->mangled));
    register_function_core(&TU->fns[fidx]);
    TU->structs[sid].method_ids[TU->structs[sid].nmethods++] = fidx;
    e->lam_fn = fidx;
}

static void lambda_construct_into(CppExpr *e, uint16_t addr);

static CppValue lower_lambda(CppExpr *e) {
    int line = e->line;
    int sid = lambda_closure_struct(e, line);
    lambda_ensure_operator(e, line);
    CppType ct = cpp_type_scalar(TY_VOID);
    ct.struct_id = sid;
    uint32_t sz = cpp_type_size(&ct);
    uint32_t off = stack_alloc(sz ? sz : 8, cpp_type_align(&ct));
    uint16_t addr = stack_addr(off);
    zero_fill(addr, sz, line);
    lambda_construct_into(e, addr);
    return make_value(addr, ct);
}

static void lambda_construct_into(CppExpr *e, uint16_t addr) {
    int line = e->line;
    int sid = e->lam_sid;
    CppStruct *cs = &TU->structs[sid];
    for (int c = 0; c < e->nlam_caps; c++) {
        CppLambdaCapture *cap = &e->lam_caps[c];
        const char *fname = (cap->mode >= 2) ? "__this" : cap->name;
        CppField *f = NULL;
        for (int i = 0; i < cs->nfields; i++)
            if (!strcmp(cs->fields[i].name, fname)) f = &cs->fields[i];
        if (!f) continue;
        uint16_t dst = add_off(addr, (int32_t)f->offset);
        if (cap->mode == 2 || cap->mode == 3) {
            CppVar *tv = var_lookup("this");
            if (tv) {
                uint16_t pv2 = load_at(stack_addr(tv->off), &tv->type, 0);
                if (cap->mode == 3) {
                    uint32_t osz9 = cpp_type_size(&f->type);
                    node(OP_MEM_BLOCK, 0, 0, dst, pv2, (int32_t)(osz9 ? osz9 : 8));
                } else {
                    CppType pt3 = cpp_type_scalar(TY_VOID);
                    pt3.ptr = 1;
                    store_at(dst, &pt3, 0, pv2);
                }
            }
            continue;
        }
        if (cap->init) {
            /* a reference init-capture (&r = expr) binds to the referent
             * itself when expr is an lvalue, not to a copy of its value */
            if (cap->mode == 1) {
                CppExpr *ie = cap->init;
                bool lform = ie->kind == CE_IDENT || ie->kind == CE_SCOPE_IDENT ||
                             ie->kind == CE_MEMBER || ie->kind == CE_INDEX ||
                             ie->kind == CE_THIS ||
                             (ie->kind == CE_UN && ie->op == TOP_STAR);
                if (lform) {
                    CppValue lv2 = lower_lvalue(ie);
                    store_at(dst, &f->type, 0, lv2.addr);
                    continue;
                }
            }
            CppValue iv = lower_expr(cap->init);
            if (cap->mode == 1) {
                uint16_t paddr;
                if (iv.lvalue) {
                    paddr = iv.addr;
                } else {
                    /* materialize a temporary for the reference-init */
                    CppType et = lambda_strip_ref_type(iv.type);
                    uint32_t tsz2 = cpp_type_size(&et);
                    uint32_t toff2 = stack_alloc(tsz2 ? tsz2 : 8, cpp_type_align(&et));
                    paddr = stack_addr(toff2);
                    zero_fill(paddr, tsz2 ? tsz2 : 8, line);
                    if (et.struct_id >= 0 && et.ptr == 0)
                        node(OP_MEM_BLOCK, 0, 0, paddr, iv.wire, (int32_t)(tsz2 ? tsz2 : 8));
                    else
                        store_at(paddr, &et, 0, convert_wire(iv.wire, &iv.type, &et, line));
                }
                store_at(dst, &f->type, 0, paddr);
            } else if (f->type.struct_id >= 0 && f->type.ptr == 0 && f->type.ndims == 0) {
                uint16_t src = iv.lvalue ? iv.addr : iv.wire;
                node(OP_MEM_BLOCK, 0, 0, dst, src, (int32_t)cpp_type_size(&f->type));
            } else {
                store_at(dst, &f->type, 0, convert_wire(rvalue_of(iv), &iv.type, &f->type, line));
            }
            continue;
        }
        CppValue lv = lambda_ident_lvalue(cap->name, line);
        if (cap->mode == 1) {
            store_at(dst, &f->type, 0, lv.addr);
        } else if (f->type.struct_id >= 0 && f->type.ptr == 0 && f->type.ndims == 0) {
            node(OP_MEM_BLOCK, 0, 0, dst, lv.addr, (int32_t)cpp_type_size(&f->type));
        } else {
            store_at(dst, &f->type, 0,
                     convert_wire(load_at(lv.addr, &lv.type, 0), &lv.type, &f->type, line));
        }
    }
}

static CppValue probe_expr_type(CppExpr *sub) {
    if (!sub) return make_value(WIRE_NONE, cpp_type_scalar(TY_I64));
    if (sub->probe_cached) return make_value(WIRE_NONE, sub->probe_type);
    int saved = noemit;
    noemit++;
    CppValue v = lower_expr(sub);
    noemit = saved;
    sub->probe_type = v.type;
    sub->probe_cached = true;
    return v;
}

extern int cpp_make_complex_struct_for(CppType elem);
static int make_complex_sid_for(CppType e) { return cpp_make_complex_struct_for(e); }

/* ---- builtin complex arithmetic ---- */
static bool type_is_complex_t(const CppType *t) {
    return t->struct_id >= 0 && t->ptr == 0 && t->ndims == 0 && !t->is_ref &&
           TU->structs[t->struct_id].is_complex;
}

static void complex_parts(CppValue v, CppType *elem, uint16_t *re, uint16_t *im, int line) {
    if (type_is_complex_t(&v.type)) {
        CppStruct *s = &TU->structs[v.type.struct_id];
        uint16_t addr = v.lvalue ? v.addr : v.wire;
        *elem = s->vec_elem;
        *re = load_at(add_off(addr, (int32_t)s->fields[0].offset), elem, 0);
        *im = load_at(add_off(addr, (int32_t)s->fields[1].offset), elem, 0);
    } else {
        *elem = v.type;
        elem->is_ref = 0;
        elem->ref_kind = 0;
        *re = convert_wire(rvalue_of(v), &v.type, elem, line);
        *im = (elem->base == TY_F32) ? const_f32(0.0f)
              : type_is_float(elem) ? const_f64(0.0) : const_int(0);
    }
}

static uint16_t complex_binop_wire(int op, uint16_t lw, const CppType *lt,
                                   uint16_t rw, const CppType *rt,
                                   CppType *result_type, int line) {
    return binop_wire(op, lw, lt, rw, rt, result_type, line);
}

static CppValue lower_complex_binop(CppExpr *e, CppValue vl, CppValue vr) {
    CppType elem = vl.type;
    uint16_t lre, lim, rre, rim;
    complex_parts(vl, &elem, &lre, &lim, e->line);
    CppType elemr = elem;
    complex_parts(vr, &elemr, &rre, &rim, e->line);
    /* promote float/int mix through the complex element type */
    if (type_is_complex_t(&vl.type)) elem = TU->structs[vl.type.struct_id].vec_elem;
    else if (type_is_complex_t(&vr.type)) elem = TU->structs[vr.type.struct_id].vec_elem;
    if (e->op == TOP_EQ || e->op == TOP_NE) {
        CppType bt = cpp_type_scalar(TY_BOOL);
        CppType dt;
        uint16_t eqre = complex_binop_wire(TOP_EQ, lre, &elem, rre, &elem, &dt, e->line);
        uint16_t eqim = complex_binop_wire(TOP_EQ, lim, &elem, rim, &elem, &dt, e->line);
        uint16_t both = node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, eqre, eqim, 0);
        uint16_t out = both;
        if (e->op == TOP_NE)
            out = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, both, const_int(0), 0);
        return make_value(out, bt);
    }
    uint32_t sz = cpp_type_size(&elem) * 2;
    uint32_t off = stack_alloc(sz ? sz : 16, cpp_type_align(&elem));
    uint16_t addr = stack_addr(off);
    zero_fill(addr, sz, e->line);
    CppStruct *cs = &TU->structs[make_complex_sid_for(elem)];
    uint32_t reoff = cs->fields[0].offset, imoff = cs->fields[1].offset;
    uint16_t wre, wim;
    CppType dt;
    if (e->op == TOP_PLUS || e->op == TOP_MINUS) {
        wre = complex_binop_wire(e->op, lre, &elem, rre, &elem, &dt, e->line);
        wim = complex_binop_wire(e->op, lim, &elem, rim, &elem, &dt, e->line);
    } else if (e->op == TOP_STAR) {
        uint16_t ac = complex_binop_wire(TOP_STAR, lre, &elem, rre, &elem, &dt, e->line);
        uint16_t bd = complex_binop_wire(TOP_STAR, lim, &elem, rim, &elem, &dt, e->line);
        uint16_t ad = complex_binop_wire(TOP_STAR, lre, &elem, rim, &elem, &dt, e->line);
        uint16_t bc = complex_binop_wire(TOP_STAR, lim, &elem, rre, &elem, &dt, e->line);
        wre = complex_binop_wire(TOP_MINUS, ac, &elem, bd, &elem, &dt, e->line);
        wim = complex_binop_wire(TOP_PLUS, ad, &elem, bc, &elem, &dt, e->line);
    } else { /* TOP_SLASH */
        uint16_t ac = complex_binop_wire(TOP_STAR, lre, &elem, rre, &elem, &dt, e->line);
        uint16_t bd = complex_binop_wire(TOP_STAR, lim, &elem, rim, &elem, &dt, e->line);
        uint16_t ad = complex_binop_wire(TOP_STAR, lre, &elem, rim, &elem, &dt, e->line);
        uint16_t bc = complex_binop_wire(TOP_STAR, lim, &elem, rre, &elem, &dt, e->line);
        uint16_t cc = complex_binop_wire(TOP_STAR, rre, &elem, rre, &elem, &dt, e->line);
        uint16_t dd = complex_binop_wire(TOP_STAR, rim, &elem, rim, &elem, &dt, e->line);
        uint16_t den = complex_binop_wire(TOP_PLUS, cc, &elem, dd, &elem, &dt, e->line);
        uint16_t numre = complex_binop_wire(TOP_PLUS, ac, &elem, bd, &elem, &dt, e->line);
        uint16_t numim = complex_binop_wire(TOP_MINUS, bc, &elem, ad, &elem, &dt, e->line);
        wre = complex_binop_wire(TOP_SLASH, numre, &elem, den, &elem, &dt, e->line);
        wim = complex_binop_wire(TOP_SLASH, numim, &elem, den, &elem, &dt, e->line);
    }
    store_at(add_off(addr, (int32_t)reoff), &elem, 0, wre);
    store_at(add_off(addr, (int32_t)imoff), &elem, 0, wim);
    CppType rt2 = cpp_type_scalar(TY_VOID);
    rt2.struct_id = make_complex_sid_for(elem);
    rt2.template_param = -1;
    return make_value(addr, rt2);
}


static CppFunction *find_fn_by_qname(const char *qname) {
    const char *last = qname;
    for (const char *q = qname; *q; q++)
        if (q[0] == ':' && q[1] == ':') last = q + 2;
    CppFunction *plain = NULL;
    for (int i = 0; i < TU->nfn; i++) {
        CppFunction *f = &TU->fns[i];
        if (f->is_tpl_prototype) continue;
        if (strcmp(f->name, last)) continue;
        if (last != qname && cpp_name_matches(qname, f->ns, f->name)) return f;
        if (!plain) plain = f;
    }
    return plain;
}

static bool args_noexcept(CppExpr *e) {
    for (int i = 0; i < e->nargs && e->args; i++)
        if (!expr_noexcept(e->args[i])) return false;
    return true;
}

/* noexcept(expr) evaluation: structural, with type probes only when
 * variable scopes are live (nvars > 0); otherwise unknown types are
 * treated optimistically. */
static bool expr_noexcept(CppExpr *e) {
    if (!e) return true;
    bool may_probe = nvars > 0;
    switch (e->kind) {
    case CE_INT: case CE_FLOAT: case CE_CHAR: case CE_STR:
    case CE_IDENT: case CE_SCOPE_IDENT: case CE_THIS:
    case CE_SIZEOF: case CE_ALIGNOF: case CE_TYPEID:
        return true;
    case CE_NOEXCEPT:
        return true; /* evaluating noexcept itself cannot throw */
    case CE_THROW:
        return false;
    case CE_NEW:
        return false;
    case CE_CALL: {
        CppExpr *callee = e->a;
        if (!args_noexcept(e)) return false;
        if (!callee) return true;
        if (callee->kind == CE_LAMBDA) return true;
        if (callee->kind == CE_IDENT || callee->kind == CE_SCOPE_IDENT) {
            const char *last = callee->name;
            for (const char *q = callee->name; *q; q++)
                if (q[0] == ':' && q[1] == ':') last = q + 2;
            if (!strcmp(last, "move") || !strcmp(last, "forward")) return true;
            if (!strcmp(last, "get") && strstr(callee->name, "std::")) return true;
            CppFunction *f = find_fn_by_qname(callee->name);
            if (f) return f->is_noexcept;
            return true; /* extern/builtin C function */
        }
        if (callee->kind == CE_MEMBER) {
            const char *mn = callee->name;
            if (mn[0] == '-') mn += 2;
            else if (mn[0] == '.') mn += 1;
            if (strstr(mn, "lock_for") || strstr(mn, "lock_until") ||
                !strcmp(mn, "lock") || !strcmp(mn, "sleep_for") ||
                !strcmp(mn, "sleep_until"))
                return false;
            if (!may_probe) return true;
            /* static member call on a type name (Clock::now()): the
             * object expression is not a value; skip probing */
            if ((callee->a->kind == CE_IDENT || callee->a->kind == CE_SCOPE_IDENT) &&
                (TU->ntypedef > 0 || TU->nstruct > 0)) {
                const char *nmq = callee->a->name;
                const char *lsegq = nmq;
                for (const char *q = nmq; *q; q++)
                    if (q[0] == ':' && q[1] == ':') lsegq = q + 2;
                bool type_named = false;
                for (int i = 0; i < TU->ntypedef && !type_named; i++)
                    if (!strcmp(TU->typedefs[i].name, nmq) ||
                        !strcmp(TU->typedefs[i].name, lsegq)) type_named = true;
                for (int i = 0; i < TU->nstruct && !type_named; i++)
                    if (!strcmp(TU->structs[i].name, lsegq)) type_named = true;
                if (type_named) return true;
            }
            CppValue ov = probe_expr_type(callee->a);
            if (ov.type.struct_id >= 0 && ov.type.ptr == 0) {
                CppStruct *s = &TU->structs[ov.type.struct_id];
                if (s->is_string || s->is_stringstream) {
                    return !strcmp(mn, "size") || !strcmp(mn, "length") ||
                           !strcmp(mn, "empty") || !strcmp(mn, "c_str") ||
                           !strcmp(mn, "data") || !strcmp(mn, "capacity") ||
                           !strcmp(mn, "max_size") || !strcmp(mn, "begin") ||
                           !strcmp(mn, "end") || !strcmp(mn, "cbegin") ||
                           !strcmp(mn, "cend");
                }
                if (s->is_vector || s->is_list || s->is_set || s->is_map ||
                    s->is_forward_list || s->is_deque || s->is_array || s->is_initializer_list) {
                    return !strcmp(mn, "size") || !strcmp(mn, "empty") ||
                           !strcmp(mn, "data") || !strcmp(mn, "begin") ||
                           !strcmp(mn, "end") || !strcmp(mn, "cbegin") ||
                           !strcmp(mn, "cend") || !strcmp(mn, "rbegin") ||
                           !strcmp(mn, "rend") || !strcmp(mn, "crbegin") ||
                           !strcmp(mn, "crend") || !strcmp(mn, "front") ||
                           !strcmp(mn, "back") || !strcmp(mn, "swap") ||
                           !strcmp(mn, "max_size");
                }
                if (s->is_complex || s->is_pair || s->is_tuple || s->is_bitset) {
                    return !strcmp(mn, "real") || !strcmp(mn, "imag") ||
                           !strcmp(mn, "conj") || !strcmp(mn, "norm") ||
                           !strcmp(mn, "count") || !strcmp(mn, "size") ||
                           !strcmp(mn, "empty") || !strcmp(mn, "test") ||
                           !strcmp(mn, "all") || !strcmp(mn, "any") ||
                           !strcmp(mn, "none") || !strcmp(mn, "flip") ||
                            !strcmp(mn, "reset") || !strcmp(mn, "set");
                }
                int uowner = -1;
                CppFunction *mf = find_method_full(ov.type.struct_id, mn, NULL, 0, 0, &uowner);
                if (mf) return mf->is_noexcept;
                return true;
            }
            return true;
        }
        return false; /* indirect/function-pointer call */
    }
    case CE_BIN: {
        if (!expr_noexcept(e->a) || !expr_noexcept(e->b)) return false;
        if (may_probe && (e->op == TOP_PLUS || e->op == TOP_EQ || e->op == TOP_NE ||
                          e->op == TOP_LT || e->op == TOP_GT || e->op == TOP_LE ||
                          e->op == TOP_GE)) {
            CppValue pl = probe_expr_type(e->a);
            CppValue pr = probe_expr_type(e->b);
            if (type_is_string(&pl.type) || type_is_string(&pr.type)) return false;
        }
        return true;
    }
    case CE_ASSIGN:
        return expr_noexcept(e->a) && expr_noexcept(e->b);
    case CE_UN:
        return expr_noexcept(e->a);
    case CE_CAST:
        return expr_noexcept(e->a);
    case CE_TERN:
        return expr_noexcept(e->a) && expr_noexcept(e->b) && expr_noexcept(e->c);
    case CE_DELETE:
        return expr_noexcept(e->a);
    case CE_MEMBER:
    case CE_INDEX:
    case CE_POST:
        return expr_noexcept(e->a);
    default:
        if (!expr_noexcept(e->a)) return false;
        if (!expr_noexcept(e->b)) return false;
        if (!expr_noexcept(e->c)) return false;
        return args_noexcept(e);
    }
}

static CppValue lower_expr(CppExpr *e) {
    if (!e) return make_value(const_int(0), cpp_type_scalar(TY_I64));
    switch (e->kind) {
    case CE_INT:
        return make_value(const_int(e->ival), e->type);
    case CE_FLOAT:
        if (e->type.base == TY_F32)
            return make_value(const_f32((float)e->fval), e->type);
        return make_value(const_f64(e->fval), e->type);
    case CE_CHAR:
        return make_value(const_int(e->ival), e->type);
    case CE_STR:
        return make_value(str_addr(e->name, e->slen), e->type);
    case CE_IDENT:
    case CE_SCOPE_IDENT: {
        if (cur_fn && (!strcmp(e->name, "__func__") ||
                       !strcmp(e->name, "__FUNCTION__") ||
                       !strcmp(e->name, "__PRETTY_FUNCTION__"))) {
            /* predefined function-name string literal */
            CppType ct9 = cpp_type_scalar(TY_I8);
            ct9.is_const = 1;
            ct9.ptr = 1;
            return make_value(str_addr(cur_fn->name, strlen(cur_fn->name)), ct9);
        }
        CppVar *v = (e->extra == 1 && e->ntpl > 0) ? lookup_template_static_expr(e) : NULL;
        if (!v && (e->ntpl > 0 || e->extra == 3)) {
            int vgi = instantiate_variable_template_expr(e);
            if (vgi >= 0) {
                CppGlobal *gg = &TU->globals[vgi];
                CppType t = gg->type;
                if (t.struct_id >= 0 && t.ptr == 0 && t.ndims == 0)
                    return make_value(glob_addr(gg->off), t);
                return make_value(load_at(glob_addr(gg->off), &t, 0), t);
            }
        }
        if (!v) v = var_lookup_scoped(e->name);
        if (v && nsdi_mode && cur_this_struct >= 0 && !strstr(e->name, "::") &&
            lookup_field(cur_this_struct, e->name, NULL, NULL, 0))
            v = NULL; /* NSDMI sibling member hides the outer local */
        if (v) {
            if (v->type.is_member_ptr && v->mp_const_known)
                return make_value(const_int(v->mp_const), v->type);
            CppValue lv = lower_lvalue(e);
            if (lv.type.is_decayed) {
                /* array parameter: the slot holds a pointer value */
                return make_value(load_at(lv.addr, &lv.type, 0), lv.type);
            }
            if (lv.type.ndims > 0 && !lv.type.ptr_to_array) {
                CppType dt = decay_type(&lv.type);
                return make_value(lv.addr, dt);
            }
            if (lv.type.struct_id >= 0 && lv.type.ptr == 0)
                return make_value(lv.addr, lv.type);
            uint16_t w = load_at(lv.addr, &lv.type, 0);
            return make_value(w, lv.type);
        }
        bool found;
        int64_t cv = const_lookup_scoped(e->name, &found);
        if (found) return make_value(const_int(cv), cpp_type_scalar(TY_I32));
        if (cur_this_struct >= 0 && !strstr(e->name, "::")) {
            /* unqualified member field of the enclosing struct */
            if (lookup_field(cur_this_struct, e->name, NULL, NULL, 0) ||
                lambda_this_field(e->name, NULL, NULL)) {
                CppValue lv = lower_lvalue(e);
                if (lv.type.struct_id >= 0 && lv.type.ptr == 0 && lv.type.ndims == 0)
                    return make_value(lv.addr, lv.type);
                if (lv.type.ndims > 0 && !lv.type.ptr_to_array)
                    return make_value(lv.addr, decay_type(&lv.type));
                return make_value(load_at(lv.addr, &lv.type, 0), lv.type);
            }
        }
        {
            CppFunction *dfn = find_fn_designator(e);
            if (dfn) return fn_designator_value(dfn);
        }
        cpp_die(e->line, "undeclared identifier '%s'", e->name);
    }
    case CE_BIN: {
        if ((e->op == TOP_LSHIFT || e->op == TOP_RSHIFT) && lower_io_chain(e))
            return make_value(const_int(0), cpp_type_scalar(TY_VOID));
        if (e->op == TOP_LAND || e->op == TOP_LOR) {
            bool land = e->op == TOP_LAND;
            CppType bt = cpp_type_scalar(TY_BOOL);
            uint16_t slot = alloc_slot(&bt);
            node(OP_FFLOP_WR, 0, 0, const_int(land ? 0 : 1), WIRE_NONE, (int32_t)slot);
            CppValue l = lower_expr(e->a);
            uint16_t lw = truth_wire(l, e->line);
            uint32_t rhs_label = cf_new_label(e->line);
            uint32_t end_label = cf_new_label(e->line);
            if (land) {
                node(OP_BRNZ, 0, 0, lw, WIRE_NONE, (int32_t)rhs_label);
                emit_jump(end_label);
            } else {
                node(OP_BRZ, 0, 0, lw, WIRE_NONE, (int32_t)rhs_label);
                emit_jump(end_label);
            }
            emit_label(rhs_label);
            CppValue r = lower_expr(e->b);
            uint16_t rw = truth_wire(r, e->line);
            node(OP_FFLOP_WR, 0, 0, rw, WIRE_NONE, (int32_t)slot);
            emit_jump(end_label);
            emit_label(end_label);
            uint16_t w = node(OP_FFLOP_RD, FLAG_PURE | FLAG_BOOL | FLAG_NONNEG, 0,
                              WIRE_NONE, WIRE_NONE, (int32_t)slot);
            return make_value(w, bt);
        }
        if (e->op == TOP_COMMA) {
            (void)lower_expr(e->a);
            return lower_expr(e->b);
        }
        if (e->op == TOP_PLUS || e->op == TOP_MINUS || e->op == TOP_STAR ||
            e->op == TOP_SLASH || e->op == TOP_EQ || e->op == TOP_NE) {
            CppValue pl = probe_expr_type(e->a);
            CppValue pr = probe_expr_type(e->b);
            if (type_is_complex_t(&pl.type) || type_is_complex_t(&pr.type)) {
                if (noemit > 0) {
                    CppType rt9 = (e->op == TOP_EQ || e->op == TOP_NE)
                        ? cpp_type_scalar(TY_BOOL)
                        : (type_is_complex_t(&pl.type) ? pl.type : pr.type);
                    return make_value(WIRE_NONE, rt9);
                }
                CppValue vl = lower_expr(e->a);
                CppValue vr = lower_expr(e->b);
                return lower_complex_binop(e, vl, vr);
            }
        }
        if (e->op == TOP_EQ || e->op == TOP_NE) {
            CppValue pl = probe_expr_type(e->a);
            CppValue pr = probe_expr_type(e->b);
            if (type_is_smart_ptr(&pl.type) || type_is_smart_ptr(&pr.type)) {
                if (noemit > 0)
                    return make_value(WIRE_NONE, cpp_type_scalar(TY_BOOL));
                CppValue vl = lower_expr(e->a);
                CppValue vr = lower_expr(e->b);
                uint16_t lw9 = type_is_smart_ptr(&vl.type) ? sp_load_ptr_field(vl.lvalue ? vl.addr : vl.wire) : rvalue_of(vl);
                uint16_t rw9 = type_is_smart_ptr(&vr.type) ? sp_load_ptr_field(vr.lvalue ? vr.addr : vr.wire) : rvalue_of(vr);
                uint16_t ccw = node(OP_CMP, FLAG_PURE | FLAG_BOOL,
                                     e->op == TOP_EQ ? CC_EQ : CC_NE, lw9, rw9, 0);
                return make_value(ccw, cpp_type_scalar(TY_BOOL));
            }
        }
        {
            const char *sym = binop_symbol(e->op);
            if (sym && e->a->kind != CE_INITLIST && e->b->kind != CE_INITLIST) {
                int saved_noemit = noemit;
                CppValue pl = probe_expr_type(e->a);
                CppValue pr = probe_expr_type(e->b);
                CppType lt2 = pl.type;
                CppType rt2 = pr.type;
                if ((type_is_string(&lt2) || type_is_string(&rt2)) &&
                    (e->op == TOP_PLUS || e->op == TOP_EQ || e->op == TOP_NE ||
                     e->op == TOP_LT || e->op == TOP_GT || e->op == TOP_LE ||
                     e->op == TOP_GE)) {
                    CppType chart = str_elem_type();
                    CppType strt = type_is_string(&lt2) ? lt2 : rt2;
                    if (saved_noemit > 0) {
                        CppType rt2x = e->op == TOP_PLUS ? strt : cpp_type_scalar(TY_BOOL);
                        return make_value(WIRE_NONE, rt2x);
                    }
                    CppValue vl = lower_expr(e->a);
                    CppValue vr = lower_expr(e->b);
                    if (e->op == TOP_PLUS) {
                        uint32_t toff = stack_alloc(24, 8);
                        uint16_t taddr = stack_addr(toff);
                        zero_fill(taddr, 24, e->line);
                        if (type_is_string(&vl.type)) {
                            vec_copy_assign(taddr, vl.lvalue ? vl.addr : vl.wire, &chart, e->line);
                        } else {
                            str_assign_cstr(taddr, rvalue_of(vl), e->line);
                        }
                        if (type_is_string(&vr.type)) {
                            str_append_string(taddr, vr.lvalue ? vr.addr : vr.wire, e->line);
                        } else if (vr.type.ptr > 0 && vr.type.base == TY_I8) {
                            str_append_cstr(taddr, rvalue_of(vr), e->line);
                        } else if (vr.type.ndims > 0 && vr.type.base == TY_I8) {
                            str_append_cstr(taddr, rvalue_of(vr), e->line);
                        } else if (vr.type.base == TY_I8 && vr.type.ptr == 0) {
                            vec_push_back(taddr, &chart, &vr, e->line);
                        } else {
                            cpp_die(e->line, "string + with this operand type is not supported yet");
                        }
                        if (type_is_string(&vl.type) && vl.type.base == TY_I8) { /* unreachable guard */ }
                        return make_value(taddr, strt);
                    }
                    /* comparisons via strcmp */
                    {
                        CppType cpt = chart;
                        cpt.ptr = 1;
                        uint16_t aws[2] = {str_ptr_of(vl), str_ptr_of(vr)};
                        CppType ats[2] = {cpt, cpt};
                        uint16_t r = emit_extern_call("strcmp", aws, ats, 2, e->line);
                        uint8_t cc = e->op == TOP_EQ ? CC_EQ : e->op == TOP_NE ? CC_NE :
                                     e->op == TOP_LT ? CC_LT : e->op == TOP_GT ? CC_GT :
                                     e->op == TOP_LE ? CC_LE : CC_GE;
                        uint16_t res = node(OP_CMP, FLAG_PURE | FLAG_BOOL, cc, r, const_int(0), 0);
                        return make_value(res, cpp_type_scalar(TY_BOOL));
                    }
                }
                if (type_is_stringstream(&lt2) &&
                    (e->op == TOP_LSHIFT || e->op == TOP_RSHIFT)) {
                    if (saved_noemit > 0)
                        return make_value(WIRE_NONE, lt2);
                    CppValue vl = lower_expr(e->a);
                    uint16_t ss = vl.lvalue ? vl.addr : vl.wire;
                    if (e->op == TOP_LSHIFT) {
                        CppValue vr = lower_expr(e->b);
                        if (type_is_quoted(&vr.type)) {
                            ss_insert_quoted(ss, vr.lvalue ? vr.addr : vr.wire, e->line);
                        } else {
                            ss_insert_formatted(ss, &vr, e->line);
                        }
                        str_terminate(ss);
                    } else {
                        if (type_is_quoted(&rt2)) {
                            CppValue vr = lower_expr(e->b);
                            ss_extract_quoted(ss, vr.lvalue ? vr.addr : vr.wire, e->line);
                        } else {
                            CppValue lv = lower_lvalue(e->b);
                            ss_extract_value(ss, &lv, e->line);
                        }
                    }
                    return make_value(ss, lt2);
                }
                if (lt2.struct_id >= 0 && rt2.struct_id >= 0 &&
                    TU->structs[lt2.struct_id].is_match_results &&
                    TU->structs[rt2.struct_id].is_match_results &&
                    (e->op == TOP_EQ || e->op == TOP_NE)) {
                    if (saved_noemit > 0)
                        return make_value(WIRE_NONE, cpp_type_scalar(TY_BOOL));
                    CppValue vl = lower_expr(e->a);
                    CppValue vr = lower_expr(e->b);
                    uint16_t la = vl.lvalue ? vl.addr : vl.wire;
                    uint16_t ra = vr.lvalue ? vr.addr : vr.wire;
                    CppType chart9 = str_elem_type();
                    CppType cpt9 = chart9; cpt9.ptr = 1;
                    CppType u64z = cpp_type_scalar(TY_U64);
                    uint16_t aws9[2] = {str_data_nonnull(la), str_data_nonnull(ra)};
                    CppType ats9[2] = {cpt9, cpt9};
                    uint16_t scmp = emit_extern_call("strcmp", aws9, ats9, 2, e->line);
                    uint16_t eqw = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, scmp, const_int(0), 0);
                    uint16_t cntl = load_at(add_off(la, 24), &u64z, 0);
                    uint16_t cntr = load_at(add_off(ra, 24), &u64z, 0);
                    eqw = node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, eqw,
                               node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, cntl, cntr, 0), 0);
                    for (int gi2 = 0; gi2 < 16; gi2++) {
                        uint16_t sol = load_at(add_off(la, 32 + gi2 * 8), &u64z, 0);
                        uint16_t sor = load_at(add_off(ra, 32 + gi2 * 8), &u64z, 0);
                        uint16_t eol = load_at(add_off(la, 160 + gi2 * 8), &u64z, 0);
                        uint16_t eor = load_at(add_off(ra, 160 + gi2 * 8), &u64z, 0);
                        eqw = node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, eqw,
                            node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, sol, sor, 0), 0);
                        eqw = node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, eqw,
                            node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, eol, eor, 0), 0);
                    }
                    if (e->op == TOP_NE)
                        eqw = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, eqw, const_int(0), 0);
                    return make_value(eqw, cpp_type_scalar(TY_BOOL));
                }
                if (type_is_reviter(&lt2) && type_is_reviter(&rt2)) {
                    uint8_t cc;
                    switch (e->op) {
                    case TOP_EQ: cc = CC_EQ; break;
                    case TOP_NE: cc = CC_NE; break;
                    case TOP_LT: cc = CC_HI; break;
                    case TOP_GT: cc = CC_LO; break;
                    case TOP_LE: cc = CC_HS; break;
                    case TOP_GE: cc = CC_LS; break;
                    default: cc = CC_EQ; break;
                    }
                    bool is_cmp = e->op == TOP_EQ || e->op == TOP_NE || e->op == TOP_LT ||
                                  e->op == TOP_GT || e->op == TOP_LE || e->op == TOP_GE;
                    if (!is_cmp)
                        cpp_die(e->line, "no viable operator%s for reverse iterators", sym);
                    if (saved_noemit > 0)
                        return make_value(WIRE_NONE, cpp_type_scalar(TY_BOOL));
                    CppValue vl = lower_expr(e->a);
                    CppValue vr = lower_expr(e->b);
                    const CppType *eleml = &TU->structs[lt2.struct_id].vec_elem;
                    const CppType *elemr = &TU->structs[rt2.struct_id].vec_elem;
                    uint16_t lp = reviter_ptr_of(vl, eleml);
                    uint16_t rp = reviter_ptr_of(vr, elemr);
                    return make_value(node(OP_CMP, FLAG_PURE | FLAG_BOOL, cc, lp, rp, 0),
                                      cpp_type_scalar(TY_BOOL));
                }
                if ((type_is_typeinfo(&lt2) || type_is_typeinfo(&rt2)) &&
                    (e->op == TOP_EQ || e->op == TOP_NE)) {
                    if (saved_noemit > 0)
                        return make_value(WIRE_NONE, cpp_type_scalar(TY_BOOL));
                    CppValue vl = lower_expr(e->a);
                    CppValue vr = lower_expr(e->b);
                    uint16_t eq = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                                       rvalue_of(vl), rvalue_of(vr), 0);
                    if (e->op == TOP_NE)
                        eq = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, eq, const_int(0), 0);
                    return make_value(eq, cpp_type_scalar(TY_BOOL));
                }
                if (type_is_bitset(&lt2) && type_is_bitset(&rt2) &&
                    lt2.struct_id == rt2.struct_id) {
                    if (saved_noemit > 0)
                        return make_value(WIRE_NONE,
                                          (e->op == TOP_EQ || e->op == TOP_NE)
                                              ? cpp_type_scalar(TY_BOOL) : lt2);
                    CppValue vl = lower_expr(e->a);
                    CppValue vr = lower_expr(e->b);
                    uint16_t va = vl.lvalue ? vl.addr : vl.wire;
                    uint16_t vb = vr.lvalue ? vr.addr : vr.wire;
                    int bsid = lt2.struct_id;
                    CppType bt0 = cpp_type_scalar(TY_VOID);
                    bt0.struct_id = bsid;
                    if (e->op == TOP_EQ || e->op == TOP_NE) {
                        uint16_t eq = const_int(1);
                        int W3 = bitset_words(bsid);
                        for (int w = 0; w < W3; w++) {
                            uint16_t cw = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                                               bitset_word_load(va, w), bitset_word_load(vb, w), 0);
                            eq = node(OP_AND, FLAG_PURE, 0, eq, cw, 0);
                        }
                        if (e->op == TOP_NE)
                            eq = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, eq, const_int(0), 0);
                        return make_value(eq, cpp_type_scalar(TY_BOOL));
                    }
                    if (e->op == TOP_AMP || e->op == TOP_PIPE || e->op == TOP_CARET) {
                        return make_value(bitset_op_temp(bsid, va, vb, e->op, e->line), bt0);
                    }
                    cpp_die(e->line, "unsupported bitset binary operator");
                }
                if (type_is_bitset(&lt2) &&
                    (e->op == TOP_LSHIFT || e->op == TOP_RSHIFT)) {
                    if (saved_noemit > 0)
                        return make_value(WIRE_NONE, lt2);
                    CppValue vl = lower_expr(e->a);
                    CppValue rv = lower_expr(e->b);
                    CppType u64t = cpp_type_scalar(TY_U64);
                    uint16_t posw = convert_wire(rvalue_of(rv), &rv.type, &u64t, e->line);
                    uint32_t tsz = (uint32_t)TU->structs[lt2.struct_id].size;
                    uint32_t toff = stack_alloc(tsz ? tsz : 8, 8);
                    uint16_t taddr = stack_addr(toff);
                    zero_fill(taddr, tsz, e->line);
                    bitset_shift_into(taddr, vl.lvalue ? vl.addr : vl.wire, lt2.struct_id,
                                      posw, e->op == TOP_LSHIFT ? 1 : -1, e->line);
                    return make_value(taddr, lt2);
                }
                if ((type_is_seq(&lt2) || type_is_vector(&lt2)) &&
                    (type_is_seq(&rt2) || type_is_vector(&rt2)) &&
                    lt2.struct_id == rt2.struct_id &&
                    (e->op == TOP_EQ || e->op == TOP_NE)) {
                    if (saved_noemit > 0)
                        return make_value(WIRE_NONE, cpp_type_scalar(TY_BOOL));
                    CppValue vl = lower_expr(e->a);
                    CppValue vr = lower_expr(e->b);
                    CppType *elem3 = &TU->structs[lt2.struct_id].vec_elem;
                    uint16_t eq = seq_equals(vl.lvalue ? vl.addr : vl.wire,
                                             vr.lvalue ? vr.addr : vr.wire, elem3, e->line);
                    if (e->op == TOP_NE)
                        eq = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, eq, const_int(0), 0);
                    return make_value(eq, cpp_type_scalar(TY_BOOL));
                }
                if (type_is_class(&lt2) || type_is_class(&rt2)) {
                    char opname[32];
                    snprintf(opname, sizeof(opname), "operator%s", sym);
                    CppType argt2[1] = {rt2};
                    int bowner = -1;
                    CppFunction *method = type_is_class(&lt2)
                        ? find_method_full(lt2.struct_id, opname, argt2, 1, 0, &bowner) : NULL;
                    CppType argt3[2] = {lt2, rt2};
                    CppFunction *freefn = method ? NULL : find_operator_free(opname, argt3, 2);
                    CppFunction *chosen = method ? method : freefn;
                    if (chosen) {
                        if (saved_noemit > 0)
                            return make_value(WIRE_NONE, approx_ret_type(chosen));
                        uint16_t w;
                        if (method) {
                            CppValue lv = lower_lvalue(e->a);
                            CppExpr *xs[1] = {e->b};
                            w = call_method_fn_sid(method,
                                adjust_this(lv.lvalue ? lv.addr : lv.wire, lt2.struct_id, bowner),
                                xs, 1, e->line, lt2.struct_id);
                        } else {
                            CppExpr *xs[2] = {e->a, e->b};
                            w = invoke_free_exprs(freefn, xs, 2, 0, false, e->line);
                        }
                        return wrap_call_result(chosen, w, e->line);
                    }
                    {
                        /* function-template operator: deduce + instantiate */
                        int best_tidx = -1;
                        int best_score = 1 << 28;
                        CppType best_bound[CPP_MAX_TPL_PARAMS];
                        int64_t best_bvals[CPP_MAX_TPL_PARAMS];
                        memset(best_bvals, 0, sizeof(best_bvals));
                        for (int ti = 0; ti < TU->ntemplate; ti++) {
                            CppTemplate *tmpl = &TU->templates[ti];
                            if (tmpl->is_class || tmpl->is_variable ||
                                strcmp(tmpl->name, opname)) continue;
                            CppFunction *proto = &tmpl->proto_fn;
                            if (proto->nparams != 2 || proto->is_method) continue;
                            Subst sb;
                            memset(&sb, 0, sizeof(sb));
                            sb.tmpl = tmpl;
                            bool ok = bind_tpl_pattern_v(&proto->params[0].type, &lt2,
                                                         sb.types, sb.has_type, tmpl, sb.vals, sb.has_val) &&
                                      bind_tpl_pattern_v(&proto->params[1].type, &rt2,
                                                         sb.types, sb.has_type, tmpl, sb.vals, sb.has_val);
                            if (!ok) continue;
                            subst_fill_defaults(tmpl, &sb, tmpl->nparams);
                            int score = 0;
                            for (int a = 0; a < 2; a++) {
                                CppType sp = subst_type(&proto->params[a].type, &sb);
                                score += arg_type_score(&sp, a == 0 ? &lt2 : &rt2);
                            }
                            if (score < best_score) {
                                best_score = score;
                                best_tidx = ti;
                                memcpy(best_bound, sb.types, sizeof(sb.types));
                                memcpy(best_bvals, sb.vals, sizeof(sb.vals));
                            }
                        }
                        if (best_tidx >= 0 && best_score == 0) {
                            int fidx = cpp_instantiate_function_template(
                                best_tidx, best_bound, best_bvals,
                                TU->templates[best_tidx].nparams);
                            CppFunction *tfn = &TU->fns[fidx];
                            if (saved_noemit > 0)
                                return make_value(WIRE_NONE, approx_ret_type(tfn));
                            CppExpr *xs[2] = {e->a, e->b};
                            uint16_t w = invoke_free_exprs(tfn, xs, 2, 0, false, e->line);
                            return wrap_call_result(tfn, w, e->line);
                        }
                    }
                    /* fall through: operands may re-lower to scalars
                     * (e.g. `1 + +obj`); the struct check below dies
                     * if they do not */
                }
            }
        }
        CppValue l = lower_expr(e->a);
        CppValue r = lower_expr(e->b);
        /* user-defined conversion of a lone class operand */
        {
            bool lc = l.type.struct_id >= 0 && l.type.ptr == 0 && l.type.ndims == 0 && !l.type.is_ref;
            bool rc = r.type.struct_id >= 0 && r.type.ptr == 0 && r.type.ndims == 0 && !r.type.is_ref;
            if (lc && !rc && find_conversion_fn(l.type.struct_id, &r.type, 0)) {
                uint16_t cw = convert_wire(rvalue_of(l), &l.type, &r.type, e->line);
                l = make_value(cw, r.type);
            } else if (rc && !lc && find_conversion_fn(r.type.struct_id, &l.type, 0)) {
                uint16_t cw = convert_wire(rvalue_of(r), &r.type, &l.type, e->line);
                r = make_value(cw, l.type);
            }
        }
        if ((e->op == TOP_EQ || e->op == TOP_NE) &&
            type_is_insert_iter(&l.type) && type_is_insert_iter(&r.type) &&
            l.type.struct_id == r.type.struct_id &&
            TU->structs[l.type.struct_id].aux_int == 4) {
            CppStruct *is9 = &TU->structs[l.type.struct_id];
            uint16_t a9 = l.lvalue ? l.addr : l.wire;
            uint16_t b9 = r.lvalue ? r.addr : r.wire;
            CppType pt9 = cpp_type_scalar(TY_VOID);
            pt9.ptr = 1;
            CppType u64z9 = cpp_type_scalar(TY_U64);
            uint16_t sa9 = load_at(a9, &pt9, 0);
            uint16_t sb9 = load_at(b9, &pt9, 0);
            uint16_t ea9 = load_at(add_off(a9, (int32_t)is9->fields[2].offset), &u64z9, 0);
            uint16_t eb9 = load_at(add_off(b9, (int32_t)is9->fields[2].offset), &u64z9, 0);
            uint16_t sames = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, sa9, sb9, 0);
            uint16_t samee = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, ea9, eb9, 0);
            uint16_t both_eof = node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, ea9, eb9, 0);
            uint16_t both_null = node(OP_AND, FLAG_PURE | FLAG_BOOL, 0,
                                      node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, sa9, const_int(0), 0),
                                      node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, sb9, const_int(0), 0), 0);
            uint16_t eq9 = node(OP_OR, FLAG_PURE | FLAG_BOOL, 0,
                                node(OP_OR, FLAG_PURE | FLAG_BOOL, 0,
                                      node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, sames, samee, 0),
                                      both_eof, 0),
                                both_null, 0);
            uint16_t res9 = e->op == TOP_EQ
                                ? eq9
                                : node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, eq9, const_int(0), 0);
            return make_value(res9, cpp_type_scalar(TY_BOOL));
        }
        if ((e->op == TOP_EQ || e->op == TOP_NE) &&
            ((type_is_function_or_packaged(&l.type) && r.type.is_nullptr_t) ||
             (type_is_function_or_packaged(&r.type) && l.type.is_nullptr_t))) {
            CppValue fv9 = type_is_function_or_packaged(&l.type) ? l : r;
            uint16_t a9 = fv9.lvalue ? fv9.addr : fv9.wire;
            CppType u64z9 = cpp_type_scalar(TY_U64);
            uint16_t kind9 = load_at(add_off(a9, 16), &u64z9, 0);
            uint16_t isnull9 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, kind9, const_int(0), 0);
            uint16_t res9 = e->op == TOP_EQ
                                ? isnull9
                                : node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, kind9, const_int(0), 0);
            return make_value(res9, cpp_type_scalar(TY_BOOL));
        }
        if ((l.type.struct_id >= 0 && l.type.ptr == 0) ||
            (r.type.struct_id >= 0 && r.type.ptr == 0)) {
            if (noemit > 0)
                return make_value(WIRE_NONE, cpp_type_scalar(TY_I64));
            /* conversion-operator fallback: bring both sides to a common
             * scalar type (e.g. struct with operator int() compared) */
            {
                CppType cand9[6];
                int ncand9 = 0;
                cand9[ncand9++] = r.type;
                cand9[ncand9++] = l.type;
                cand9[ncand9++] = cpp_type_scalar(TY_I64);
                cand9[ncand9++] = cpp_type_scalar(TY_I32);
                cand9[ncand9++] = cpp_type_scalar(TY_F64);
                cand9[ncand9++] = cpp_type_scalar(TY_BOOL);
                bool conv_done9 = false;
                for (int ci9 = 0; ci9 < ncand9 && !conv_done9; ci9++) {
                    CppType ct9 = cand9[ci9];
                    if (ct9.struct_id >= 0 && ct9.ptr == 0 && ct9.ndims == 0)
                        continue; /* arithmetic needs a scalar common type */
                    CppFunction *fl9 = NULL, *fr9 = NULL;
                    uint16_t lw9 = 0, rw9 = 0;
                    bool okl9 = true, okr9 = true;
                    if (l.type.struct_id >= 0 && l.type.ptr == 0 && l.type.struct_id != ct9.struct_id) {
                        fl9 = find_conversion_fn(l.type.struct_id, &ct9, 0);
                        if (!fl9) okl9 = false;
                    } else if (l.type.struct_id >= 0 && ct9.struct_id < 0) {
                        fl9 = find_conversion_fn(l.type.struct_id, &ct9, 0);
                        if (!fl9) okl9 = false;
                    }
                    if (r.type.struct_id >= 0 && r.type.ptr == 0 && r.type.struct_id != ct9.struct_id) {
                        fr9 = find_conversion_fn(r.type.struct_id, &ct9, 0);
                        if (!fr9) okr9 = false;
                    } else if (r.type.struct_id >= 0 && ct9.struct_id < 0) {
                        fr9 = find_conversion_fn(r.type.struct_id, &ct9, 0);
                        if (!fr9) okr9 = false;
                    }
                    if (!okl9 || !okr9) continue;
                    if (fl9) {
                        uint16_t la9 = l.lvalue ? l.addr : l.wire;
                        lw9 = call_method_fn(fl9, la9, NULL, 0, e->line);
                    } else {
                        lw9 = rvalue_of(l);
                    }
                    if (fr9) {
                        uint16_t ra9 = r.lvalue ? r.addr : r.wire;
                        rw9 = call_method_fn(fr9, ra9, NULL, 0, e->line);
                    } else {
                        rw9 = rvalue_of(r);
                    }
                    l = make_value(lw9, ct9);
                    r = make_value(rw9, ct9);
                    conv_done9 = true;
                }
                if (!conv_done9)
                    cpp_die(e->line, "arithmetic on structs is not supported yet (operator overloading is a later phase)");
            }
        }
        CppType lt = l.lvalue ? decay_type(&l.type) : l.type;
        CppType rt = r.lvalue ? decay_type(&r.type) : r.type;
        uint16_t lw = rvalue_of(l);
        uint16_t rw = rvalue_of(r);
        CppType rest;
        if (noemit > 0) {
            /* still compute a plausible result type without nodes */
            CppType t = lt;
            if (e->op == TOP_EQ || e->op == TOP_NE || e->op == TOP_LT || e->op == TOP_GT ||
                e->op == TOP_LE || e->op == TOP_GE || e->op == TOP_LAND || e->op == TOP_LOR)
                t = cpp_type_scalar(TY_BOOL);
            else if (lt.ptr > 0) t = decay_type(&lt);
            else if (type_is_float(&lt) || type_is_float(&rt)) t = cpp_type_scalar(TY_F64);
            return make_value(WIRE_NONE, t);
        }
        uint16_t w = binop_wire(e->op, lw, &lt, rw, &rt, &rest, e->line);
        return make_value(w, rest);
    }
    case CE_UN: {
        if (noemit == 0 && (e->op == TOP_MINUS || e->op == TOP_PLUS || e->op == TOP_BANG ||
                            e->op == TOP_TILDE || e->op == TOP_INC || e->op == TOP_DEC)) {
            CppValue pv = probe_expr_type(e->a);
            if (type_is_reviter(&pv.type) && (e->op == TOP_INC || e->op == TOP_DEC)) {
                const CppType *elem = &TU->structs[pv.type.struct_id].vec_elem;
                CppValue lv = lower_lvalue(e->a);
                CppType pt = vec_data_type(elem);
                uint16_t cur = load_at(lv.addr, &pt, 0);
                uint16_t nv = node(e->op == TOP_INC ? OP_SUB : OP_ADD, FLAG_PURE, 0,
                                   cur, const_int((int64_t)cpp_type_size(elem)), 0);
                store_at(lv.addr, &pt, 0, nv);
                return make_lvalue(lv.addr, pv.type);
            }
            if ((e->op == TOP_TILDE || e->op == TOP_BANG) && type_is_bitref(&pv.type)) {
                CppValue lv = lower_lvalue(e->a);
                CppType boolt = cpp_type_scalar(TY_BOOL);
                uint16_t bw = convert_wire(lv.addr, &pv.type, &boolt, e->line);
                if (e->op == TOP_TILDE)
                    bw = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, bw, const_int(0), 0);
                else
                    bw = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, bw, const_int(0), 0);
                return make_value(bw, boolt);
            }
            if (e->op == TOP_TILDE && type_is_bitset(&pv.type)) {
                CppValue lv = lower_lvalue(e->a);
                return lower_bitset_method_call(pv.type.struct_id,
                                                lv.lvalue ? lv.addr : lv.wire,
                                                "operator~", NULL, 0, e->line);
            }
            if (type_is_complex_t(&pv.type) &&
                (e->op == TOP_MINUS || e->op == TOP_PLUS)) {
                CppValue ov = lower_expr(e->a);
                CppType elem = TU->structs[pv.type.struct_id].vec_elem;
                uint16_t ore, oim;
                complex_parts(ov, &elem, &ore, &oim, e->line);
                if (e->op == TOP_PLUS) return ov;
                uint32_t sz = cpp_type_size(&elem) * 2;
                uint32_t noff = stack_alloc(sz ? sz : 16, cpp_type_align(&elem));
                uint16_t naddr = stack_addr(noff);
                zero_fill(naddr, sz, e->line);
                CppType cpt3 = cpp_type_scalar(TY_F64);
                CppType dt3;
                uint16_t nre = binop_wire(TOP_MINUS, const_f64(0), &cpt3, ore, &elem, &dt3, e->line);
                uint16_t nim = binop_wire(TOP_MINUS, const_f64(0), &cpt3, oim, &elem, &dt3, e->line);
                if (elem.base == TY_F32) {
                    nre = binop_wire(TOP_MINUS, const_f32(0.0f), &elem, ore, &elem, &dt3, e->line);
                    nim = binop_wire(TOP_MINUS, const_f32(0.0f), &elem, oim, &elem, &dt3, e->line);
                } else if (!type_is_float(&elem)) {
                    nre = binop_wire(TOP_MINUS, const_int(0), &elem, ore, &elem, &dt3, e->line);
                    nim = binop_wire(TOP_MINUS, const_int(0), &elem, oim, &elem, &dt3, e->line);
                }
                CppStruct *ncs = &TU->structs[pv.type.struct_id];
                store_at(add_off(naddr, (int32_t)ncs->fields[0].offset), &elem, 0, nre);
                store_at(add_off(naddr, (int32_t)ncs->fields[1].offset), &elem, 0, nim);
                return make_value(naddr, pv.type);
            }
            if (type_is_class(&pv.type)) {
                if ((e->op == TOP_INC || e->op == TOP_DEC) &&
                    type_is_insert_iter(&pv.type)) {
                    return lower_incdec(e, true);
                }
                if (e->op == TOP_BANG && type_is_function_or_packaged(&pv.type)) {
                    CppValue ov9 = lower_expr(e->a);
                    uint16_t a9 = ov9.lvalue ? ov9.addr : ov9.wire;
                    CppType u64z9 = cpp_type_scalar(TY_U64);
                    uint16_t kind9 = load_at(add_off(a9, 16), &u64z9, 0);
                    return make_value(node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, kind9, const_int(0), 0),
                                      cpp_type_scalar(TY_BOOL));
                }
                const char *opname =
                    e->op == TOP_MINUS ? "operator-" : e->op == TOP_PLUS ? "operator+" :
                    e->op == TOP_BANG ? "operator!" : e->op == TOP_TILDE ? "operator~" :
                    e->op == TOP_INC ? "operator++" : "operator--";
                int uowner = -1;
                CppFunction *method = find_method_full(pv.type.struct_id, opname, NULL, 0, 0, &uowner);
                if (method) {
                    CppValue lv = lower_lvalue(e->a);
                    uint16_t w = call_method_fn_sid(method,
                        adjust_this(lv.lvalue ? lv.addr : lv.wire, pv.type.struct_id, uowner),
                        NULL, 0, e->line, pv.type.struct_id);
                    return wrap_call_result(method, w, e->line);
                }
                CppType argt1[1] = {pv.type};
                CppFunction *freefn = find_operator_free(opname, argt1, 1);
                if (freefn) {
                    CppExpr *xs[1] = {e->a};
                    uint16_t w = invoke_free_exprs(freefn, xs, 1, 0, false, e->line);
                    return wrap_call_result(freefn, w, e->line);
                }
                {
                    /* function-template unary operator */
                    for (int ti = 0; ti < TU->ntemplate; ti++) {
                        CppTemplate *tmpl = &TU->templates[ti];
                        if (tmpl->is_class || tmpl->is_variable ||
                            strcmp(tmpl->name, opname)) continue;
                        CppFunction *proto = &tmpl->proto_fn;
                        if (proto->nparams != 1 || proto->is_method) continue;
                        Subst sb;
                        memset(&sb, 0, sizeof(sb));
                        sb.tmpl = tmpl;
                        if (!bind_tpl_pattern_v(&proto->params[0].type, &pv.type,
                                              sb.types, sb.has_type, tmpl, sb.vals, sb.has_val))
                            continue;
                        subst_fill_defaults(tmpl, &sb, tmpl->nparams);
                        CppType sp = subst_type(&proto->params[0].type, &sb);
                        if (arg_type_score(&sp, &pv.type) != 0) continue;
                        int fidx = cpp_instantiate_function_template(
                            ti, sb.types, sb.vals, tmpl->nparams);
                        CppFunction *tfn = &TU->fns[fidx];
                        if (noemit > 0)
                            return make_value(WIRE_NONE, approx_ret_type(tfn));
                        CppExpr *xs[1] = {e->a};
                        uint16_t w = invoke_free_exprs(tfn, xs, 1, 0, false, e->line);
                        return wrap_call_result(tfn, w, e->line);
                    }
                }
                if (cur_fn_tpl_clone) return make_value(const_int(0), pv.type);
                cpp_die(e->line, "no viable %s for this operand type", opname);
            }
        }
        switch (e->op) {
        case TOP_INC: case TOP_DEC:
            return lower_incdec(e, true);
        case TOP_MINUS: case TOP_PLUS: {
            CppValue v = lower_expr(e->a);
            uint16_t w = rvalue_of(v);
            if (e->op == TOP_PLUS) return make_value(w, v.type);
            if (type_is_float(&v.type)) {
                uint8_t fl = FLAG_PURE | FLAG_FLOAT | (v.type.base == TY_F32 ? FLAG_F32 : 0);
                return make_value(node(OP_FNEG, fl, 0, w, WIRE_NONE, 0), v.type);
            }
            return make_value(node(OP_NEG, FLAG_PURE, 0, w, WIRE_NONE, 0), v.type);
        }
        case TOP_BANG: {
            CppValue v = lower_expr(e->a);
            uint16_t w = truth_wire(v, e->line);
            CppType bt = cpp_type_scalar(TY_BOOL);
            uint16_t z = const_int(0);
            return make_value(node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, w, z, 0), bt);
        }
        case TOP_TILDE: {
            CppValue v = lower_expr(e->a);
            return make_value(node(OP_BITNOT, FLAG_PURE, 0, rvalue_of(v), WIRE_NONE, 0), v.type);
        }
        case TOP_STAR: {
            CppValue lv = lower_lvalue(e);
            if (lv.type.ndims > 0) return make_value(lv.addr, decay_type(&lv.type));
            if (lv.type.struct_id >= 0 && lv.type.ptr == 0) return make_value(lv.addr, lv.type);
            return make_value(load_at(lv.addr, &lv.type, 0), lv.type);
        }
        case TOP_AMP: {
            {
                int64_t mp_val = 0;
                CppType mp_type;
                if (try_member_ptr_value(e->a, &mp_val, &mp_type))
                    return make_value(const_int(mp_val), mp_type);
            }
            if (e->a->kind == CE_UN && e->a->op == TOP_STAR) {
                CppValue v = lower_expr(e->a->a);
                CppType t = v.type;
                t.ptr++;
                return make_value(rvalue_of(v), t);
            }
            {
                CppFunction *dfn = find_fn_designator(e->a);
                if (dfn) return fn_designator_value(dfn);
            }
            CppValue lv = lower_lvalue(e->a);
            CppType t = lv.type;
            t.is_ref = 0;
            t.ptr++;
            t.ndims = 0;
            if (lv.type.ndims > 0) t.ndims = 0;
            return make_value(lv.addr, t);
        }
        default:
            cpp_die(e->line, "unsupported unary operator");
        }
    }
    case CE_POST: {
        if (noemit == 0 && (e->op == TOP_INC || e->op == TOP_DEC)) {
            CppValue pv = probe_expr_type(e->a);
            if (type_is_reviter(&pv.type)) {
                const CppType *elem = &TU->structs[pv.type.struct_id].vec_elem;
                CppValue lv = lower_lvalue(e->a);
                uint32_t toff = stack_alloc(8, 8);
                node(OP_MEM_BLOCK, 0, 0, stack_addr(toff), lv.addr, 8);
                CppType pt = vec_data_type(elem);
                uint16_t cur = load_at(lv.addr, &pt, 0);
                uint16_t nv = node(e->op == TOP_INC ? OP_SUB : OP_ADD, FLAG_PURE, 0,
                                   cur, const_int((int64_t)cpp_type_size(elem)), 0);
                store_at(lv.addr, &pt, 0, nv);
                return make_value(stack_addr(toff), pv.type);
            }
            if (type_is_class(&pv.type)) {
                const char *opname = e->op == TOP_INC ? "operator++" : "operator--";
                CppType intarg[1] = {cpp_type_scalar(TY_I32)};
                int pop_owner = -1;
                CppFunction *method = find_method_full(pv.type.struct_id, opname, intarg, 1, 0, &pop_owner);
                if (!method) method = find_method_full(pv.type.struct_id, opname, NULL, 0, 0, &pop_owner);
                CppExpr *dummy = cpp_alloc(sizeof(CppExpr));
                dummy->kind = CE_INT;
                dummy->line = e->line;
                dummy->type = cpp_type_scalar(TY_I32);
                dummy->ival = 0;
                if (method) {
                    CppValue lv = lower_lvalue(e->a);
                    CppExpr *xs[1] = {dummy};
                    int use_n = (method->nparams - 1) >= 1 ? 1 : 0;
                    uint16_t w = call_method_fn_sid(method,
                        adjust_this(lv.lvalue ? lv.addr : lv.wire, pv.type.struct_id, pop_owner),
                        xs, use_n, e->line, pv.type.struct_id);
                    return wrap_call_result(method, w, e->line);
                }
                CppType argt2[2] = {pv.type, cpp_type_scalar(TY_I32)};
                CppFunction *freefn = find_operator_free(opname, argt2, 2);
                if (!freefn) freefn = find_operator_free(opname, &pv.type, 1);
                if (freefn) {
                    CppExpr *xs[2] = {e->a, dummy};
                    int use_n = freefn->nparams >= 2 ? 2 : 1;
                    uint16_t w = invoke_free_exprs(freefn, xs, use_n, 0, false, e->line);
                    return wrap_call_result(freefn, w, e->line);
                }
                if (cur_fn_tpl_clone) return make_value(const_int(0), pv.type);
                cpp_die(e->line, "no viable postfix %s for this operand type", opname);
            }
        }
        return lower_incdec(e, false);
    }
    case CE_ASSIGN: {
        if (noemit == 0 && e->b->kind != CE_INITLIST) {
            int saved_noemit = noemit;
            noemit++;
            CppValue plv = lower_lvalue(e->a);
            CppValue prv = lower_expr(e->b);
            noemit = saved_noemit;
            if (type_is_string(&plv.type) && e->op == TOP_PLUSEQ) {
                CppType chart = str_elem_type();
                CppValue lv = lower_lvalue(e->a);
                if (type_is_string(&prv.type)) {
                    CppValue rv = lower_expr(e->b);
                    str_append_string(lv.addr, rv.lvalue ? rv.addr : rv.wire, e->line);
                } else if (prv.type.ptr > 0 && prv.type.base == TY_I8) {
                    CppValue rv = lower_expr(e->b);
                    str_append_cstr(lv.addr, rvalue_of(rv), e->line);
                } else if (prv.type.ndims > 0 && prv.type.base == TY_I8) {
                    CppValue rv = lower_expr(e->b);
                    str_append_cstr(lv.addr, rvalue_of(rv), e->line);
                } else if (prv.type.base == TY_I8 && prv.type.ptr == 0) {
                    CppValue pv = lower_expr(e->b);
                    vec_push_back(lv.addr, &chart, &pv, e->line);
                } else {
                    cpp_die(e->line, "string += with this argument type is not supported yet");
                }
                return make_value(lv.addr, plv.type);
            }
            if (type_is_bitref(&plv.type) && e->op == TOP_ASSIGN) {
                CppValue rv = lower_expr(e->b);
                CppValue lv = lower_lvalue(e->a);
                uint16_t tw = truth_wire(rv, e->line);
                CppType pt2 = cpp_type_scalar(TY_VOID);
                pt2.ptr = 1;
                CppType u64t = cpp_type_scalar(TY_U64);
                uint16_t wp = load_at(lv.addr, &pt2, 0);
                uint16_t mask = load_at(lv.addr, &u64t, 8);
                uint16_t word = load_at(wp, &u64t, 0);
                uint16_t setv = node(OP_OR, FLAG_PURE, 0, word, mask, 0);
                uint16_t clrv = node(OP_AND, FLAG_PURE, 0, word,
                                     node(OP_BITNOT, FLAG_PURE, 0, mask, WIRE_NONE, 0), 0);
                uint16_t nw = node3(OP_MUX, FLAG_PURE, 0, setv, clrv, tw, 0);
                store_at(wp, &u64t, 0, nw);
                return lv;
            }
            if (type_is_bitset(&plv.type) &&
                (e->op == TOP_AMPEQ || e->op == TOP_PIPEEQ || e->op == TOP_CARETEQ ||
                 e->op == TOP_LSHIFTEQ || e->op == TOP_RSHIFTEQ)) {
                CppValue lv = lower_lvalue(e->a);
                CppValue rv = lower_expr(e->b);
                int bsid = plv.type.struct_id;
                if (e->op == TOP_LSHIFTEQ || e->op == TOP_RSHIFTEQ) {
                    CppType u64t = cpp_type_scalar(TY_U64);
                    uint16_t posw = convert_wire(rvalue_of(rv), &rv.type, &u64t, e->line);
                    uint32_t tsz = (uint32_t)TU->structs[bsid].size;
                    uint32_t toff = stack_alloc(tsz ? tsz : 8, 8);
                    uint16_t taddr = stack_addr(toff);
                    zero_fill(taddr, tsz, e->line);
                    bitset_shift_into(taddr, lv.addr, bsid, posw,
                                      e->op == TOP_LSHIFTEQ ? 1 : -1, e->line);
                    node(OP_MEM_BLOCK, 0, 0, lv.addr, taddr, (int32_t)tsz);
                } else {
                    int bop = e->op == TOP_AMPEQ ? TOP_AMP : e->op == TOP_PIPEEQ ? TOP_PIPE : TOP_CARET;
                    uint16_t oaddr = rv.lvalue ? rv.addr : rv.wire;
                    int W2 = bitset_words(bsid);
                    for (int w = 0; w < W2; w++) {
                        uint16_t x = bitset_word_load(lv.addr, w);
                        uint16_t y = bitset_word_load(oaddr, w);
                        uint16_t r = node(bop == TOP_AMP ? OP_AND : bop == TOP_PIPE ? OP_OR : OP_XOR,
                                          FLAG_PURE, 0, x, y, 0);
                        bitset_word_store(lv.addr, w, r);
                    }
                }
                return make_value(lv.addr, plv.type);
            }
            if (type_is_class(&plv.type) && !type_is_vector(&plv.type)) {
                const char *opname =
                    e->op == TOP_ASSIGN ? "operator=" :
                    e->op == TOP_PLUSEQ ? "operator+=" :
                    e->op == TOP_MINUSEQ ? "operator-=" :
                    e->op == TOP_STAREQ ? "operator*=" :
                    e->op == TOP_SLASHEQ ? "operator/=" :
                    e->op == TOP_PERCENTEQ ? "operator%=" :
                    e->op == TOP_AMPEQ ? "operator&=" :
                    e->op == TOP_PIPEEQ ? "operator|=" :
                    e->op == TOP_CARETEQ ? "operator^=" :
                    e->op == TOP_LSHIFTEQ ? "operator<<=" :
                    e->op == TOP_RSHIFTEQ ? "operator>>=" : NULL;
                if (opname) {
                    CppType argt1[1] = {prv.type};
                    int aowner = -1;
                    CppFunction *method = find_method_full(plv.type.struct_id, opname, argt1, 1, 0, &aowner);
                    if (!method) {
                        CppExpr *xs9[1] = {e->b};
                        method = try_member_template(plv.type.struct_id, opname, argt1, 1, xs9, NULL, e->line);
                        if (method) aowner = plv.type.struct_id;
                    }
                    if (method) {
                        CppExpr *xs9[1] = {e->b};
                        CppFunction *alt9 = prefer_member_template(plv.type.struct_id, opname, argt1, 1, xs9, NULL, e->line, method);
                        if (alt9 && alt9 != method) { method = alt9; aowner = plv.type.struct_id; }
                    }
                    if (method) {
                        CppValue lv = lower_lvalue(e->a);
                        CppExpr *xs[1] = {e->b};
                        uint16_t w = call_method_fn_sid(method,
                            adjust_this(lv.lvalue ? lv.addr : lv.wire, plv.type.struct_id, aowner),
                            xs, 1, e->line, plv.type.struct_id);
                        return wrap_call_result(method, w, e->line);
                    }
                    CppType argt2[2] = {plv.type, prv.type};
                    CppFunction *freefn = find_operator_free(opname, argt2, 2);
                    if (freefn) {
                        CppExpr *xs[2] = {e->a, e->b};
                        uint16_t w = invoke_free_exprs(freefn, xs, 2, 0, false, e->line);
                        return wrap_call_result(freefn, w, e->line);
                    }
                    if (e->op != TOP_ASSIGN) {
                        if (cur_fn_tpl_clone) return make_value(WIRE_NONE, plv.type);
                        cpp_die(e->line, "no viable %s for this operand type", opname);
                    }
                }
            }
        }
        CppValue rv_pre9;
        bool have_rv9 = false;
        if (e->op == TOP_ASSIGN && e->b->kind != CE_INITLIST && noemit == 0) {
            /* C++17: the RHS of built-in assignment is sequenced before
             * the LHS address computation (arr[i] = i-- uses the old i
             * for the index). Construct-from-expression targets are
             * excluded: they lower the RHS themselves. */
            CppType plt9;
            {
                int sn9 = noemit;
                noemit++;
                CppValue pv9 = lower_lvalue(e->a);
                noemit = sn9;
                plt9 = pv9.type;
            }
            if (!type_is_refwrap(&plt9) && !type_is_function_or_packaged(&plt9) &&
                !type_is_insert_iter(&plt9) && !type_is_smart_ptr(&plt9)) {
                rv_pre9 = lower_expr(e->b);
                have_rv9 = true;
            }
        }
        CppValue lv = lower_lvalue(e->a);
        CppType lt = lv.type;
        if (e->op == TOP_ASSIGN) {
            if (type_is_vector(&lt) && e->b->kind == CE_INITLIST) {
                CppType *elem = &TU->structs[lt.struct_id].vec_elem;
                vec_set_size(lv.addr, const_int(0));
                for (int i = 0; i < e->b->nargs; i++) {
                    CppValue av = lower_expr(e->b->args[i]);
                    vec_push_back(lv.addr, elem, &av, e->line);
                }
                return make_value(lv.addr, lt);
            }
            if (e->b->kind == CE_INITLIST && lt.struct_id >= 0 &&
                TU->structs[lt.struct_id].is_initializer_list) {
                zero_fill(lv.addr, cpp_type_size(&lt), e->line);
                materialize_initializer_list(lv.addr, lt.struct_id, e->b, e->line);
                return make_value(lv.addr, lt);
            }
            if (e->b->kind == CE_INITLIST && lt.struct_id >= 0) {
                store_init(lv.addr, &lt, e->b, e->line);
                return make_value(lv.addr, lt);
            }
            CppValue rv = have_rv9 ? rv_pre9 : lower_expr(e->b);
            if (type_is_insert_iter(&lt)) {
                insert_iter_assign(lv.addr, &lt, &rv, e->line);
                return make_value(lv.addr, lt);
            }
            if (type_is_refwrap(&lt)) {
                CppExpr *one9[1] = {e->b};
                refwrap_construct_into(lv.addr, &lt, one9, 1, e->line);
                return make_value(lv.addr, lt);
            }
            if (type_is_function_or_packaged(&lt)) {
                CppExpr *one9[1] = {e->b};
                if (type_is_packaged_task_t(&lt))
                    packaged_construct_into(lv.addr, &lt, one9, 1, e->line);
                else
                    function_construct_into(lv.addr, &lt, one9, 1, e->line);
                return make_value(lv.addr, lt);
            }
            if (type_is_smart_ptr(&lt)) {
                smart_assign(lv.addr, &lt, rv, e->b, e->line);
                return make_value(lv.addr, lt);
            }
            if (lt.struct_id >= 0 && lt.ptr == 0) {
                if (type_is_string(&lt) && type_is_string(&rv.type)) {
                    CppType chart = str_elem_type();
                    vec_copy_assign(lv.addr, rv.lvalue ? rv.addr : rv.wire, &chart, e->line);
                    return make_value(lv.addr, lt);
                }
                if (type_is_string(&lt) && (rv.type.ptr > 0 || rv.type.ndims > 0)) {
                    str_assign_cstr(lv.addr, rvalue_of(rv), e->line);
                    return make_value(lv.addr, lt);
                }
                if (type_is_vector(&lt) && type_is_vector(&rv.type)) {
                    bool is_move_rhs = false;
                    if (TU->structs[lt.struct_id].is_valarray &&
                        e->b->kind == CE_CALL && e->b->a &&
                        (e->b->a->kind == CE_IDENT || e->b->a->kind == CE_SCOPE_IDENT)) {
                        const char *mn2 = e->b->a->name;
                        const char *lseg2 = mn2;
                        for (const char *q = mn2; *q; q++)
                            if (q[0] == ':' && q[1] == ':') lseg2 = q + 2;
                        is_move_rhs = !strcmp(lseg2, "move");
                    }
                    if (is_move_rhs)
                        vec_move_assign(lv.addr, rv.lvalue ? rv.addr : rv.wire,
                                        &TU->structs[lt.struct_id].vec_elem, e->line);
                    else
                        vec_copy_assign(lv.addr, rv.lvalue ? rv.addr : rv.wire,
                                        &TU->structs[lt.struct_id].vec_elem, e->line);
                    return make_value(lv.addr, lt);
                }
                if (type_is_seq(&lt) && lt.struct_id == rv.type.struct_id) {
                    vec_copy_assign(lv.addr, rv.lvalue ? rv.addr : rv.wire,
                                    &TU->structs[lt.struct_id].vec_elem, e->line);
                    return make_value(lv.addr, lt);
                }
                if (!rv.lvalue && rv.type.struct_id < 0) {
                    CppFunction *cfn = find_conversion_fn(lt.struct_id, &rv.type, 0);
                    if (cfn && cfn->ret.is_ref) {
                        CppType ct9 = cfn->ret;
                        ct9.is_ref = 0;
                        ct9.ref_kind = 0;
                        uint16_t rw9 = call_method_fn(cfn, lv.addr, NULL, 0, e->line);
                        store_at(rw9, &ct9, 0, convert_wire(rvalue_of(rv), &rv.type, &ct9, e->line));
                        return make_value(lv.addr, lt);
                    }
                    cpp_die(e->line, "cannot assign a non-struct value to a struct");
                }
                if (type_is_pair_or_tuple(&lt) && type_is_pair_or_tuple(&rv.type)) {
                    CppStruct *ds9 = &TU->structs[lt.struct_id];
                    CppStruct *ss9 = &TU->structs[rv.type.struct_id];
                    int n9 = ds9->nfields < ss9->nfields ? ds9->nfields : ss9->nfields;
                    uint16_t sbase9 = rv.lvalue ? rv.addr : rv.wire;
                    for (int i9 = 0; i9 < n9; i9++) {
                        CppField *df9 = &ds9->fields[i9];
                        CppField *sf9 = &ss9->fields[i9];
                        if (df9->type.is_ref) continue; /* tie() refs: values under the hood */
                        tuple_copy_field(add_off(lv.addr, (int32_t)df9->offset), &df9->type,
                                         add_off(sbase9, (int32_t)sf9->offset), &sf9->type, e->line);
                    }
                    return make_value(lv.addr, lt);
                }
                uint16_t src = rv.lvalue ? rv.addr : rv.wire;
                if (noemit == 0)
                    node(OP_MEM_BLOCK, 0, 0, lv.addr, src, (int32_t)cpp_type_size(&lt));
                return make_value(lv.addr, lt);
            }
            uint16_t rw = rvalue_of(rv);
            if (lt.ndims > 0) {
                /* array assignment is ill-formed in C++ (except via init);
                 * tolerate char-array = string only through init contexts */
                cpp_die(e->line, "array assignment is not supported");
            }
            uint16_t w = convert_wire(rw, &rv.type, &lt, e->line);
            store_at(lv.addr, &lt, 0, w);
            return make_value(w, lt);
        }
        /* compound assignment */
        int bop;
        switch (e->op) {
        case TOP_PLUSEQ: bop = TOP_PLUS; break;
        case TOP_MINUSEQ: bop = TOP_MINUS; break;
        case TOP_STAREQ: bop = TOP_STAR; break;
        case TOP_SLASHEQ: bop = TOP_SLASH; break;
        case TOP_PERCENTEQ: bop = TOP_PERCENT; break;
        case TOP_AMPEQ: bop = TOP_AMP; break;
        case TOP_PIPEEQ: bop = TOP_PIPE; break;
        case TOP_CARETEQ: bop = TOP_CARET; break;
        case TOP_LSHIFTEQ: bop = TOP_LSHIFT; break;
        case TOP_RSHIFTEQ: bop = TOP_RSHIFT; break;
        default: cpp_die(e->line, "unsupported compound assignment"); bop = TOP_PLUS; break;
        }
        uint16_t old = load_at(lv.addr, &lt, 0);
        CppValue rv = lower_expr(e->b);
        uint16_t rw = rvalue_of(rv);
        CppType rt = rv.type;
        CppType rest;
        uint16_t w = binop_wire(bop, old, &lt, rw, &rt, &rest, e->line);
        w = convert_wire(w, &rest, &lt, e->line);
        store_at(lv.addr, &lt, 0, w);
        return make_value(w, lt);
    }
    case CE_TERN: {
        CppValue cond = lower_expr(e->a);
        uint16_t cw = truth_wire(cond, e->line);
        /* result type from the then-branch (noemit probe) */
        noemit++;
        CppValue probe = lower_expr(e->b);
        noemit--;
        CppType rt = decay_type(&probe.type);
        uint16_t slot = alloc_slot(&rt);
        uint32_t else_label = cf_new_label(e->line);
        uint32_t end_label = cf_new_label(e->line);
        node(OP_BRZ, 0, 0, cw, WIRE_NONE, (int32_t)else_label);
        CppValue tv = lower_expr(e->b);
        node(OP_FFLOP_WR, 0, 0, convert_wire(rvalue_of(tv), &tv.type, &rt, e->line),
             WIRE_NONE, (int32_t)slot);
        emit_jump(end_label);
        emit_label(else_label);
        CppValue ev = lower_expr(e->c);
        node(OP_FFLOP_WR, 0, 0, convert_wire(rvalue_of(ev), &ev.type, &rt, e->line),
             WIRE_NONE, (int32_t)slot);
        emit_label(end_label);
        uint8_t fl = FLAG_PURE | (type_is_float(&rt) ? FLAG_FLOAT : 0) |
                     (type_is_float(&rt) && rt.base == TY_F32 ? FLAG_F32 : 0);
        return make_value(node(OP_FFLOP_RD, fl, 0, WIRE_NONE, WIRE_NONE, (int32_t)slot), rt);
    }
    case CE_CALL:
        return lower_call(e);
    case CE_INDEX:
    case CE_MEMBER: {
        CppValue lv = lower_lvalue(e);
        if (type_is_bitref(&lv.type)) {
            CppType pt2 = cpp_type_scalar(TY_VOID);
            pt2.ptr = 1;
            CppType u64 = cpp_type_scalar(TY_U64);
            uint16_t wp = load_at(lv.addr, &pt2, 0);
            uint16_t mask = load_at(lv.addr, &u64, 8);
            uint16_t word = load_at(wp, &u64, 0);
            uint16_t bw = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                               node(OP_AND, FLAG_PURE, 0, word, mask, 0), const_int(0), 0);
            return make_value(bw, cpp_type_scalar(TY_BOOL));
        }
        if (lv.type.ndims > 0) return make_value(lv.addr, decay_type(&lv.type));
        if (lv.type.struct_id >= 0 && lv.type.ptr == 0) return make_value(lv.addr, lv.type);
        return make_value(load_at(lv.addr, &lv.type, 0), lv.type);
    }
    case CE_MEMBERPTR: {
        CppValue mpv = lower_expr(e->b);
        if (mpv.type.is_member_ptr == 2)
            return make_value(rvalue_of(mpv), mpv.type);
        CppValue lv = lower_lvalue(e);
        if (lv.type.ndims > 0) return make_value(lv.addr, decay_type(&lv.type));
        if (lv.type.struct_id >= 0 && lv.type.ptr == 0) return make_value(lv.addr, lv.type);
        return make_value(load_at(lv.addr, &lv.type, 0), lv.type);
    }
    case CE_CAST: {
        if (e->extra == 1 && noemit == 0) {
            /* dynamic_cast: runtime check via the vtable RTTI header */
            CppType tt = e->type;
            bool to_ref = tt.is_ref != 0;
            CppType pointee = tt;
            pointee.is_ref = 0;
            pointee.ref_kind = 0;
            if (pointee.ptr > 0) pointee.ptr--;
            if (pointee.struct_id < 0)
                cpp_die(e->line, "dynamic_cast target must be a class type");
            CppValue sv = lower_expr(e->a);
            CppType spo = sv.type;
            spo.is_ref = 0;
            spo.ref_kind = 0;
            bool src_is_ptr = spo.ptr > 0;
            if (src_is_ptr) spo = elem_type(&spo);
            uint16_t objaddr = rvalue_of(sv);
            /* static upcast (or same type): adjust and go */
            if (struct_derives_from(spo.struct_id, pointee.struct_id, 0) ||
                spo.struct_id == pointee.struct_id) {
                uint16_t adj = adjust_this(objaddr, spo.struct_id, pointee.struct_id);
                if (to_ref) {
                    CppType rt2 = pointee;
                    return make_lvalue(adj, rt2);
                }
                return make_value(adj, tt);
            }
            int voff = vptr_field_offset(spo.struct_id);
            uint32_t res_off = stack_alloc(8, 8);
            CppType u64t = cpp_type_scalar(TY_U64);
            store_at(stack_addr(res_off), &u64t, 0, const_int(0));
            uint32_t done_lbl = cf_new_label(e->line);
            if (src_is_ptr) {
                uint16_t isnz = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, objaddr, const_int(0), 0);
                uint32_t nz_lbl = cf_new_label(e->line);
                node(OP_BRNZ, 0, 0, isnz, WIRE_NONE, (int32_t)nz_lbl);
                emit_jump(done_lbl);
                emit_label(nz_lbl);
            }
            if (voff >= 0) {
                CppType pt2 = cpp_type_scalar(TY_VOID);
                pt2.ptr = 1;
                uint16_t vt = load_at(add_off(objaddr, voff), &pt2, 0);
                uint16_t ti = load_at(add_off(vt, -8), &pt2, 0);
                uint16_t tag = load_at(add_off(ti, 8), &u64t, 0);
                uint16_t acc = const_int(0);
                for (int cand = 0; cand < TU->nstruct; cand++) {
                    if (cand != pointee.struct_id &&
                        !struct_derives_from(cand, pointee.struct_id, 0))
                        continue;
                    uint16_t eq = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, tag,
                                       const_int((int64_t)cand + 1), 0);
                    acc = node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, acc, eq, 0);
                }
                uint16_t adj = adjust_this(objaddr, spo.struct_id, pointee.struct_id);
                uint16_t pick = node3(OP_MUX, FLAG_PURE, 0, adj, const_int(0), acc, 0);
                store_at(stack_addr(res_off), &u64t, 0, pick);
            }
            emit_label(done_lbl);
            uint16_t resw = load_at(stack_addr(res_off), &u64t, 0);
            if (!to_ref)
                return make_value(resw, tt);
            if (voff >= 0) {
                uint32_t ok_lbl = cf_new_label(e->line);
                uint16_t isnz = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, resw, const_int(0), 0);
                node(OP_BRNZ, 0, 0, isnz, WIRE_NONE, (int32_t)ok_lbl);
                exc_terminate(e->line); /* bad_cast: throw not modeled */
                emit_label(ok_lbl);
                return make_lvalue(resw, pointee);
            }
            exc_terminate(e->line);
            return make_value(const_int(0), tt);
        }
        if (e->type.is_ref) {
            CppValue lv = lower_lvalue(e);
            return lv;
        }
        if (noemit > 0 && type_is_class(&e->type))
            return make_value(WIRE_NONE, e->type);
        if (type_is_class(&e->type) && !e->a && noemit == 0) {
            /* value-initialization: Type() */
            uint32_t sz = cpp_type_size(&e->type);
            uint32_t off = stack_alloc(sz ? sz : 8, cpp_type_align(&e->type));
            uint16_t addr = stack_addr(off);
            zero_fill(addr, sz, e->line);
            CppFunction *ctor = find_method(e->type.struct_id,
                                            TU->structs[e->type.struct_id].name, NULL, 0);
            if (ctor && ctor->is_ctor && (ctor->defined || ctor->defaulted))
                (void)call_method_fn(ctor, addr, NULL, 0, e->line);
            else
                emit_default_construct_members(e->type.struct_id, addr, e->line, 0);
            return make_value(addr, e->type);
        }
        if (type_is_class(&e->type) && e->a && noemit == 0) {
            CppExpr *cargs[64];
            int ncargs = 0;
            if (e->a->kind == CE_INITLIST) {
                for (int i = 0; i < e->a->nargs && ncargs < 64; i++) cargs[ncargs++] = e->a->args[i];
            } else {
                collect_comma_args(e->a, cargs, &ncargs, 64);
            }
            CppType argt7[64];
            for (int i = 0; i < ncargs; i++) {
                noemit++;
                CppValue av = lower_expr(cargs[i]);
                noemit--;
                argt7[i] = av.type;
            }
            if (ncargs == 1 && argt7[0].struct_id == e->type.struct_id &&
                argt7[0].ptr == 0 && !argt7[0].is_ref &&
                (cargs[0]->kind == CE_CAST || cargs[0]->kind == CE_CALL)) {
                /* prvalue of the same type: elide the copy/move ctor */
                return lower_expr(cargs[0]);
            }
            CppFunction *ctor = resolve_ctor(e->type.struct_id, argt7, ncargs, cargs, e->line);
            uint32_t sz = cpp_type_size(&e->type);
            uint32_t off = stack_alloc(sz ? sz : 8, cpp_type_align(&e->type));
            uint16_t addr = stack_addr(off);
            zero_fill(addr, sz, e->line);
            if (ncargs == 0 && TU->structs[e->type.struct_id].is_node_handle) {
                CppType i64t9 = cpp_type_scalar(TY_I64);
                store_at(add_off(addr, (int32_t)TU->structs[e->type.struct_id].fields[1].offset),
                         &i64t9, 0, const_int(1));
            }
            if (type_is_smart_ptr(&e->type)) {
                smart_construct(addr, &e->type, cargs, ncargs, e->line);
                return make_value(addr, e->type);
            }
            if (type_is_insert_iter(&e->type)) {
                insert_iter_construct_into(addr, &e->type, cargs, ncargs, e->line);
                return make_value(addr, e->type);
            }
            if (type_is_refwrap(&e->type)) {
                refwrap_construct_into(addr, &e->type, cargs, ncargs, e->line);
                return make_value(addr, e->type);
            }
            if (type_is_function_or_packaged(&e->type)) {
                if (type_is_packaged_task_t(&e->type))
                    packaged_construct_into(addr, &e->type, cargs, ncargs, e->line);
                else
                    function_construct_into(addr, &e->type, cargs, ncargs, e->line);
                return make_value(addr, e->type);
            }
            if (ctor && ctor->is_ctor) {
                (void)call_method_fn(ctor, addr, cargs, ncargs, e->line);
                return make_value(addr, e->type);
            }
            if (TU->structs[e->type.struct_id].is_complex) {
                CppStruct *xs = &TU->structs[e->type.struct_id];
                if (e->extra == 2) {
                    /* imaginary literal: re = 0, im = arg */
                    if (ncargs >= 1)
                        seq_store_field_init(add_off(addr, (int32_t)xs->fields[1].offset),
                                             &xs->fields[1].type, cargs[0], e->line);
                } else {
                    if (ncargs >= 1)
                        seq_store_field_init(add_off(addr, (int32_t)xs->fields[0].offset),
                                             &xs->fields[0].type, cargs[0], e->line);
                    if (ncargs >= 2)
                        seq_store_field_init(add_off(addr, (int32_t)xs->fields[1].offset),
                                             &xs->fields[1].type, cargs[1], e->line);
                }
                return make_value(addr, e->type);
            }
            if (TU->structs[e->type.struct_id].is_reviter) {
                if (ncargs >= 1) {
                    CppField *rf0 = &TU->structs[e->type.struct_id].fields[0];
                    if (type_is_reviter(&e->a->type)) {
                        seq_store_field_init(add_off(addr, (int32_t)rf0->offset),
                                             &rf0->type, cargs[0], e->line);
                    } else {
                        /* reverse_iterator(I) points at *(I-1) */
                        CppValue av = lower_expr(cargs[0]);
                        uint16_t w = node(OP_SUB, FLAG_PURE, 0, rvalue_of(av),
                                          const_int((int64_t)cpp_type_size(&TU->structs[e->type.struct_id].vec_elem)), 0);
                        store_at(add_off(addr, (int32_t)rf0->offset), &rf0->type, 0, w);
                    }
                }
                return make_value(addr, e->type);
            }
            if (!strncmp(TU->structs[e->type.struct_id].name, "__cf_chrono_", 12)) {
                if (ncargs >= 1)
                    seq_store_field_init(add_off(addr, (int32_t)TU->structs[e->type.struct_id].fields[0].offset),
                                         &TU->structs[e->type.struct_id].fields[0].type, cargs[0], e->line);
                return make_value(addr, e->type);
            }
            if (TU->structs[e->type.struct_id].is_regex) {
                regex_construct_into(addr, cargs, ncargs, e->line);
                return make_value(addr, e->type);
            }
            if (TU->structs[e->type.struct_id].is_pair ||
                TU->structs[e->type.struct_id].is_tuple) {
                CppStruct *ps = &TU->structs[e->type.struct_id];
                for (int i = 0; i < ncargs && i < ps->nfields; i++)
                    seq_store_field_init(add_off(addr, (int32_t)ps->fields[i].offset),
                                         &ps->fields[i].type, cargs[i], e->line);
                return make_value(addr, e->type);
            }
            if (TU->structs[e->type.struct_id].is_string ||
                TU->structs[e->type.struct_id].is_stringstream) {
                if (ncargs == 1) {
                    CppValue av = lower_expr(cargs[0]);
                    if (type_is_string(&av.type)) {
                        CppType chart9 = str_elem_type();
                        vec_copy_assign(addr, av.lvalue ? av.addr : av.wire, &chart9, e->line);
                    } else if (av.type.struct_id >= 0 &&
                               TU->structs[av.type.struct_id].is_initializer_list) {
                        /* string(initializer_list<char>): copy the sequence
                         * (an empty list leaves the zero-filled string) */
                        CppType chart9 = str_elem_type();
                        CppType il_elem = TU->structs[av.type.struct_id].vec_elem;
                        if (il_elem.base == TY_I8 && il_elem.ptr == 0)
                            vec_copy_assign(addr, av.lvalue ? av.addr : av.wire, &chart9, e->line);
                    } else {
                        str_assign_cstr(addr, rvalue_of(av), e->line);
                    }
                    return make_value(addr, e->type);
                }
            }
            if (TU->structs[e->type.struct_id].is_bitset) {
                bitset_construct(addr, e->type.struct_id, cargs, ncargs, e->line);
                return make_value(addr, e->type);
            }
            if (e->a->kind == CE_INITLIST) {
                store_init(addr, &e->type, e->a, e->line);
                emit_set_vptr(e->type.struct_id, addr, e->line);
                return make_value(addr, e->type);
            }
            cpp_die(e->line, "no matching constructor for functional cast");
        }
        if (e->a && e->a->kind == CE_INITLIST) {
            if (e->a->nargs == 0 && e->type.struct_id < 0 && e->type.ndims == 0) {
                /* value-initialization: int{} / double{} / T*{} is zero */
                CppType t = e->type;
                uint16_t zw = type_is_float(&t) ? const_f64(0.0) : const_int(0);
                return make_value(convert_wire(zw, &t, &t, e->line), t);
            }
            if (e->a->nargs == 1 && e->type.struct_id < 0 && e->type.ndims == 0) {
                CppValue v = lower_expr(e->a->args[0]);
                CppType t = e->type;
                return make_value(convert_wire(rvalue_of(v), &v.type, &t, e->line), t);
            }
            cpp_die(e->line, "aggregate functional cast is not supported yet");
        }
        /* string literal examined for char-pointer casts */
        CppValue v = lower_expr(e->a);
        CppType t = e->type;
        if (t.ndims > 0) {
            /* array cast target (e.g. in sizeof) — decayed form used here */
            t = decay_type(&t);
        }
        return make_value(convert_wire(rvalue_of(v), &v.type, &t, e->line), t);
    }
    case CE_REALPART:
    case CE_IMAGPART: {
        CppValue ov = lower_expr(e->a);
        bool real = e->kind == CE_REALPART;
        if (type_is_complex_t(&ov.type)) {
            CppStruct *cs9 = &TU->structs[ov.type.struct_id];
            CppType elem = cs9->vec_elem;
            uint16_t oaddr = ov.lvalue ? ov.addr : ov.wire;
            uint32_t foff = cs9->fields[real ? 0 : 1].offset;
            return make_value(load_at(add_off(oaddr, (int32_t)foff), &elem, 0), elem);
        }
        if (real) return ov;
        {
            CppType zt = ov.type;
            zt.is_ref = 0;
            zt.ref_kind = 0;
            uint16_t zw = type_is_float(&zt) ? const_f64(0.0) : const_int(0);
            return make_value(convert_wire(zw, &zt, &zt, e->line), zt);
        }
    }
    case CE_NOEXCEPT:
        return make_value(const_int(expr_noexcept(e->a) ? 1 : 0), cpp_type_scalar(TY_BOOL));
    case CE_ALIGNOF: {
        uint32_t al;
        if (!e->a) {
            CppType t = resolve_decltype_type(e->type, NULL, e->line);
            al = cpp_type_align(&t);
        } else if (e->a->kind == CE_IDENT || e->a->kind == CE_SCOPE_IDENT ||
                   e->a->kind == CE_INDEX || e->a->kind == CE_MEMBER ||
                   (e->a->kind == CE_UN && e->a->op == TOP_STAR)) {
            noemit++;
            CppValue lv = lower_lvalue(e->a);
            noemit--;
            al = cpp_type_align(&lv.type);
        } else {
            noemit++;
            CppValue v = lower_expr(e->a);
            noemit--;
            al = cpp_type_align(&v.type);
        }
        return make_value(const_int((int64_t)al), cpp_type_scalar(TY_U64));
    }
    case CE_SIZEOF: {
        uint32_t sz;
        if (!e->a) {
            CppType t = e->type;
            if (t.ndims > 0) {
                for (int i = 0; i < t.ndims; i++)
                    if (t.dims[i] < 0) t.dims[i] = 1;
            }
            sz = cpp_type_size(&t);
        } else if (e->a->kind == CE_IDENT || e->a->kind == CE_SCOPE_IDENT ||
                   e->a->kind == CE_INDEX || e->a->kind == CE_MEMBER ||
                   (e->a->kind == CE_UN && e->a->op == TOP_STAR)) {
            noemit++;
            CppValue lv = lower_lvalue(e->a);
            noemit--;
            CppType t = lv.type;
            if (t.ndims > 0) {
                for (int i = 0; i < t.ndims; i++)
                    if (t.dims[i] < 0) t.dims[i] = 1;
            }
            sz = cpp_type_size(&t);
        } else {
            noemit++;
            CppValue v = lower_expr(e->a);
            noemit--;
            sz = cpp_type_size(&v.type);
        }
        return make_value(const_int((int64_t)sz), cpp_type_scalar(TY_U64));
    }
    case CE_NEW: {
        CppType et = e->type;
        uint32_t esz = cpp_type_size(&et);
        if (e->b) {
            /* count already includes every dimension */
            CppType elem0 = et;
            elem0.ndims = 0;
            elem0.dims[0] = 0;
            esz = cpp_type_size(&elem0);
        }
        uint16_t countw = const_int(1);
        if (e->b) {
            CppValue cv = lower_expr(e->b);
            CppType u64 = cpp_type_scalar(TY_U64);
            countw = convert_wire(rvalue_of(cv), &cv.type, &u64, e->line);
        }
        uint16_t total = node(OP_MUL, FLAG_PURE, 0, countw, const_int((int64_t)esz), 0);
        /* array cookie: element count stored before the elements when
         * the element type has a destructor (delete[] needs it) */
        bool need_cookie9 = e->b && !e->c && et.struct_id >= 0 && et.ptr == 0 &&
                            struct_has_dtor(et.struct_id, 0);
        uint32_t cookie_off9 = 0;
        if (need_cookie9) {
            uint32_t al9 = cpp_type_align(&et);
            cookie_off9 = al9 > 8 ? al9 : 8;
            total = node(OP_ADD, FLAG_PURE, 0, total, const_int((int64_t)cookie_off9), 0);
        }
        uint16_t aws[2] = {const_int(1), total};
        CppType ats[2] = {cpp_type_scalar(TY_U64), cpp_type_scalar(TY_U64)};
        uint16_t addr;
        if (e->c) {
            /* placement new: construct in caller-provided storage;
             * zero it first, matching calloc for ordinary new (member
             * initializers assume zeroed slots) */
            CppValue pv = lower_expr(e->c);
            addr = rvalue_of(pv);
            if (!e->b && esz > 0) zero_fill(addr, esz, e->line);
        } else {
            /* route through a user-defined operator new/new[] when present */
            CppFunction *anf = NULL;
            if (!e->b && cpp_type_align(&et) > 16)
                anf = find_alloc_fn2("operator new", true);
            if (anf) {
                uint16_t aw2[2] = {total, const_int((int64_t)cpp_type_align(&et))};
                addr = call_alloc_fn(anf, aw2, 2, e->line);
                if (esz > 0) zero_fill(addr, esz, e->line);
            } else if ((anf = find_alloc_fn(e->b ? "operator new[]" : "operator new", 1)) != NULL) {
                uint16_t aw1[1] = {total};
                addr = call_alloc_fn(anf, aw1, 1, e->line);
                if (!e->b && esz > 0) zero_fill(addr, esz, e->line);
            } else {
                addr = emit_extern_call("calloc", aws, ats, 2, e->line);
            }
        }
        if (need_cookie9) {
            CppType u64c9 = cpp_type_scalar(TY_U64);
            store_at(addr, &u64c9, 0, countw);
            addr = add_off(addr, (int32_t)cookie_off9);
        }
        bool ctor_handled = false;
        if (et.struct_id >= 0 && et.ptr == 0 && !e->b) {
            CppStruct *strct = &TU->structs[et.struct_id];
            (void)strct;
            CppExpr **use_args = e->args;
            int use_n = e->nargs;
            if (use_n == 0 && e->a && e->a->kind == CE_INITLIST) {
                use_args = e->a->args;
                use_n = e->a->nargs;
            }
            CppType argt4[128];
            for (int i = 0; i < use_n; i++) {
                noemit++;
                CppValue av = lower_expr(use_args[i]);
                noemit--;
                argt4[i] = av.type;
            }
            CppFunction *ctor = resolve_ctor(et.struct_id, argt4, use_n, use_args, e->line);
            if (ctor && ctor->is_ctor) {
                (void)call_method_fn(ctor, addr, use_args, use_n, e->line);
                ctor_handled = true;
            } else if (TU->structs[et.struct_id].is_bitset) {
                bitset_construct(addr, et.struct_id, use_args, use_n, e->line);
                ctor_handled = true;
            } else if (e->a && e->a->kind == CE_INITLIST &&
                       !(e->nargs > 0 && e->args && e->args[0] == e->a)) {
                /* aggregate-style braced initialization */
                store_init(addr, &et, e->a, e->line);
                emit_set_vptr(et.struct_id, addr, e->line);
                ctor_handled = true;
            }
        }
        if (!ctor_handled && e->b && et.struct_id >= 0 && et.ptr == 0 && !e->a) {
            /* array new: default-construct each element */
            CppFunction *dctor9 = find_default_ctor(et.struct_id);
            CppType u64t9 = cpp_type_scalar(TY_U64);
            uint32_t idx9 = stack_alloc(8, 8);
            store_at(stack_addr(idx9), &u64t9, 0, const_int(0));
            uint32_t loop9 = cf_new_label(e->line), done9 = cf_new_label(e->line);
            emit_label(loop9);
            uint16_t iv9 = load_at(stack_addr(idx9), &u64t9, 0);
            uint16_t cnd9 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, iv9, countw, 0);
            node(OP_BRZ, 0, 0, cnd9, WIRE_NONE, (int32_t)done9);
            uint16_t eaddr9 = node(OP_ADD, FLAG_PURE, 0, addr,
                                   scale_index(iv9, esz), 0);
            if (dctor9) {
                (void)call_method_fn(dctor9, eaddr9, NULL, 0, e->line);
            } else {
                emit_default_construct_members(et.struct_id, eaddr9, e->line, 0);
                emit_set_vptr(et.struct_id, eaddr9, e->line);
            }
            store_at(stack_addr(idx9), &u64t9, 0,
                     node(OP_ADD, FLAG_PURE, 0, iv9, const_int(1), 0));
            emit_jump(loop9);
            emit_label(done9);
            ctor_handled = true;
        }
        if (e->a && !ctor_handled) {
            if (et.ndims > 0 || e->b) {
                int64_t zv;
                if (cpp_const_eval_expr(e->a, &zv) && zv == 0) {
                    /* value-init: calloc already zeroes */
                } else {
                    cpp_die(e->line, "array new with a scalar initializer is not supported yet");
                }
            } else if (et.struct_id >= 0) {
                store_init(addr, &et, e->a, e->line);
            } else if (e->a->kind == CE_INITLIST) {
                store_init(addr, &et, e->a, e->line);
            } else {
                CppValue iv = lower_expr(e->a);
                store_at(addr, &et, 0, convert_wire(rvalue_of(iv), &iv.type, &et, e->line));
            }
        }
        if (!ctor_handled && et.struct_id >= 0 && et.ptr == 0 && !e->b && !e->a) {
            emit_default_construct_members(et.struct_id, addr, e->line, 0);
            emit_set_vptr(et.struct_id, addr, e->line);
        }
        CppType pt = et;
        pt.ptr++;
        if (e->b && et.ndims == 0) pt.ndims = 0;
        return make_value(addr, pt);
    }
    case CE_DELETE: {
        CppValue v = lower_expr(e->a);
        /* delete on a class object: convert to a pointer first
         * (e.g. `operator int*&()`), then delete the pointee */
        if (v.type.struct_id >= 0 && v.type.ptr == 0 && v.type.ndims == 0 &&
            !v.type.is_ref) {
            CppType vp9 = cpp_type_scalar(TY_VOID);
            vp9.ptr = 1;
            if (find_conversion_fn(v.type.struct_id, &vp9, 0)) {
                uint16_t pw9 = convert_wire(rvalue_of(v), &v.type, &vp9, e->line);
                v = make_value(pw9, vp9);
            }
        }
        {
            CppType et = elem_type(&v.type);
            uint16_t daddr = rvalue_of(v);
            if (et.struct_id >= 0 && et.ptr == 0 && et.ndims == 0 && daddr != WIRE_NONE) {
                CppStruct *ds = &TU->structs[et.struct_id];
                CppFunction *dfn = ds->dtor_fn >= 0 ? &TU->fns[ds->dtor_fn] : NULL;
                uint32_t cookie_off9 = 0;
                if (e->extra != 0 && struct_has_dtor(et.struct_id, 0)) {
                    uint32_t al9 = cpp_type_align(&et);
                    cookie_off9 = al9 > 8 ? al9 : 8;
                }
                if (cookie_off9) {
                    CppType u64t9 = cpp_type_scalar(TY_U64);
                    uint16_t cnt9 = load_at(add_off(daddr, -(int32_t)cookie_off9), &u64t9, 0);
                    uint32_t idx9 = stack_alloc(8, 8);
                    store_at(stack_addr(idx9), &u64t9, 0, const_int(0));
                    uint32_t loop9 = cf_new_label(e->line), done9 = cf_new_label(e->line);
                    emit_label(loop9);
                    uint16_t iv9 = load_at(stack_addr(idx9), &u64t9, 0);
                    uint16_t cnd9 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, iv9, cnt9, 0);
                    node(OP_BRZ, 0, 0, cnd9, WIRE_NONE, (int32_t)done9);
                    uint16_t eaddr9 = node(OP_ADD, FLAG_PURE, 0, daddr,
                                           scale_index(iv9, cpp_type_size(&et)), 0);
                    if (dfn && dfn->defined && !dfn->defaulted &&
                        virt_dispatch_ok(dfn, et.struct_id)) {
                        (void)call_method_fn_sid(dfn, eaddr9, NULL, 0, e->line, et.struct_id);
                    } else {
                        emit_dtor_chain(et.struct_id, eaddr9, e->line, 0);
                    }
                    store_at(stack_addr(idx9), &u64t9, 0,
                             node(OP_ADD, FLAG_PURE, 0, iv9, const_int(1), 0));
                    emit_jump(loop9);
                    emit_label(done9);
                } else {
                    bool dispatched = false;
                    if (dfn && dfn->defined && !dfn->defaulted &&
                        virt_dispatch_ok(dfn, et.struct_id)) {
                        (void)call_method_fn_sid(dfn, daddr, NULL, 0, e->line, et.struct_id);
                        dispatched = true;
                    }
                    if (!dispatched && struct_has_dtor(et.struct_id, 0))
                        emit_dtor_chain(et.struct_id, daddr, e->line, 0);
                }
            }
        }
        {
            /* deallocation: user operator delete[/[]] (sized when the
             * element size is statically known for a single delete),
             * otherwise free() */
            CppType et2 = elem_type(&v.type);
            bool known_size = !(et2.base == TY_VOID && et2.ptr == 0 && et2.struct_id < 0);
            bool is_array_del = e->extra != 0;
            uint16_t ptrw_ = rvalue_of(v);
            if (is_array_del && et2.struct_id >= 0 && et2.ptr == 0 &&
                struct_has_dtor(et2.struct_id, 0)) {
                uint32_t al9 = cpp_type_align(&et2);
                uint32_t coff9 = al9 > 8 ? al9 : 8;
                ptrw_ = node(OP_SUB, FLAG_PURE, 0, ptrw_, const_int((int64_t)coff9), 0);
            }
            bool done_del = false;
            /* delete[] on void* calls no deallocation function under the
             * host compiler (undefined behaviour, observed in the
             * Fujitsu suite); fall through to free() */
            if (!(is_array_del && !known_size)) {
                if (!is_array_del && known_size) {
                    CppFunction *sdf = find_alloc_fn2("operator delete", false);
                    if (sdf) {
                        uint16_t aw2[2] = {ptrw_, const_int((int64_t)cpp_type_size(&et2))};
                        call_alloc_fn(sdf, aw2, 2, e->line);
                        done_del = true;
                    }
                }
                if (!done_del && !is_array_del && cpp_type_align(&et2) > 16) {
                    CppFunction *adf = find_alloc_fn2("operator delete", true);
                    if (adf) {
                        uint16_t aw2[2] = {ptrw_, const_int((int64_t)cpp_type_align(&et2))};
                        call_alloc_fn(adf, aw2, 2, e->line);
                        done_del = true;
                    }
                }
                if (!done_del) {
                    CppFunction *udf = find_alloc_fn(is_array_del ? "operator delete[]" : "operator delete", 1);
                    if (udf) {
                        uint16_t aw1[1] = {ptrw_};
                        call_alloc_fn(udf, aw1, 1, e->line);
                        done_del = true;
                    }
                }
            }
            if (!done_del) {
                uint16_t aws[1] = {ptrw_};
                CppType ats[1];
                ats[0] = cpp_type_scalar(TY_VOID);
                ats[0].ptr = 1;
                emit_extern_call("free", aws, ats, 1, e->line);
            }
        }
        return make_value(const_int(0), cpp_type_scalar(TY_VOID));
    }
    case CE_INITLIST:
        if (noemit > 0) {
            /* probing only: synthesize the initializer_list<T> type */
            CppType et = cpp_type_scalar(TY_I64);
            if (e->nargs > 0) {
                CppValue pv = lower_expr(e->args[0]);
                et = pv.type;
            }
            CppType ilt = cpp_type_scalar(TY_VOID);
            ilt.struct_id = cpp_make_seq_struct_for(et, 4);
            return make_value(WIRE_NONE, ilt);
        }
        if (e->nargs == 0)
            return make_value(const_int(0), cpp_type_scalar(TY_I64));
        if (e->nargs == 1)
            return lower_expr(e->args[0]);
        cpp_die(e->line, "initializer list in this context is not supported yet");
    case CE_LAMBDA:
        return lower_lambda(e);
    case CE_STMTEXPR: {
        scope_push();
        if (e->stmt)
            for (int i = 0; i < e->stmt->nbody; i++) lower_stmt(e->stmt->body[i]);
        CppValue r;
        if (e->a) {
            r = lower_expr(e->a);
            if (r.lvalue && r.type.struct_id >= 0 && r.type.ptr == 0 && r.type.ndims == 0) {
                uint32_t sz = cpp_type_size(&r.type);
                uint32_t off = stack_alloc(sz ? sz : 8, cpp_type_align(&r.type));
                uint16_t a2 = stack_addr(off);
                node(OP_MEM_BLOCK, 0, 0, a2, r.addr, (int32_t)sz);
                r = make_value(a2, r.type);
            }
        } else {
            r = make_value(const_int(0), cpp_type_scalar(TY_VOID));
        }
        scope_pop();
        return r;
    }
    case CE_TYPEID: {
        CppType ti_type = cpp_type_scalar(TY_VOID);
        ti_type.struct_id = cpp_make_typeinfo_struct_for();
        if (!e->a) {
            CppType et9 = resolve_decltype_type(e->type, NULL, e->line);
            et9.is_ref = 0;
            et9.ref_kind = 0;
            uint32_t off = typeinfo_global_for(&et9, NULL);
            return make_lvalue(glob_addr(off), ti_type);
        }
        /* operand expression: dynamic type for polymorphic glvalues */
        CppType ot;
        uint16_t objaddr = WIRE_NONE;
        bool is_glvalue = false;
        bool const_ident9 = false;
        if ((e->a->kind == CE_IDENT || e->a->kind == CE_SCOPE_IDENT) &&
            !var_lookup_scoped(e->a->name)) {
            bool cf9; (void)const_lookup_scoped(e->a->name, &cf9);
            const_ident9 = cf9;
        }
        if (const_ident9) {
            ot = probe_expr_type(e->a).type;
        } else if (e->a->kind == CE_IDENT || e->a->kind == CE_SCOPE_IDENT ||
            e->a->kind == CE_INDEX || e->a->kind == CE_MEMBER ||
            (e->a->kind == CE_UN && e->a->op == TOP_STAR)) {
            CppValue lv = lower_lvalue(e->a);
            ot = lv.type;
            objaddr = lv.addr;
            is_glvalue = true;
        } else {
            CppValue v = lower_expr(e->a);
            ot = v.type;
            objaddr = v.lvalue ? v.addr : v.wire;
            is_glvalue = v.lvalue;
        }
        CppType st = ot;
        st.is_ref = 0;
        st.ref_kind = 0;
        if (is_glvalue && st.struct_id >= 0 && st.ptr == 0 && st.ndims == 0) {
            int voff = vptr_field_offset(st.struct_id);
            if (voff >= 0) {
                CppType pt2 = cpp_type_scalar(TY_VOID);
                pt2.ptr = 1;
                uint16_t vt = load_at(add_off(objaddr, voff), &pt2, 0);
                uint16_t ti = load_at(add_off(vt, -8), &pt2, 0);
                return make_value(ti, ti_type);
            }
        }
        uint32_t off = typeinfo_global_for(&st, NULL);
        return make_lvalue(glob_addr(off), ti_type);
    }
    case CE_THROW:
        return emit_throw(e->a, e->line);
    case CE_THIS: {
        CppVar *v = var_lookup("this");
        if (!v || v->is_global) cpp_die(e->line, "'this' outside a member function");
        return make_value(load_at(stack_addr(v->off), &v->type, 0), v->type);
    }
    default:
        cpp_die(e->line, "unsupported expression");
    }
    return make_value(WIRE_NONE, cpp_type_scalar(TY_VOID));
}

/* ---- statements ---- */
static int nbreak_stack, ncontinue_stack;
static uint32_t break_labels[64];
static uint32_t continue_labels[64];
static int break_floors[64];
static int continue_floors[64];

static void lower_stmt(CppStmt *s);

/* Resolve a decltype/decltype(auto) type by probing its expression.
 * Declarator suffixes (ptr/ref beyond the decltype itself) are in t. */
static CppType resolve_decltype_type(CppType t, CppExpr *init_hint, int line) {
    if (t.dt_expr) {
        (void)line;
        int saved = noemit;
        noemit++;
        CppValue v = lower_expr(t.dt_expr);
        noemit = saved;
        CppType rt = v.type;
        if (rt.is_auto && t.dt_expr->kind == CE_CALL) {
            /* auto-returning callee: deduce from its first return */
            CppExpr *rce = t.dt_expr->a;
            CppFunction *tf = NULL;
            if (rce->kind == CE_IDENT || rce->kind == CE_SCOPE_IDENT) {
                const char *last = rce->name;
                for (const char *q = rce->name; *q; q++)
                    if (q[0] == ':' && q[1] == ':') last = q + 2;
                for (int i = 0; i < TU->nfn; i++)
                    if (!strcmp(TU->fns[i].name, last)) { tf = &TU->fns[i]; break; }
                if (!tf) {
                    /* lambda variable: operator() of its closure struct */
                    CppVar *lv = var_lookup_scoped(rce->name);
                    if (lv && lv->type.struct_id >= 0) {
                        CppStruct *ls = &TU->structs[lv->type.struct_id];
                        for (int i = 0; i < ls->nmethods; i++) {
                            CppFunction *mf = &TU->fns[ls->method_ids[i]];
                            if (!strcmp(mf->name, "operator()")) { tf = mf; break; }
                        }
                    }
                }
                /* the callee's own return type if already resolved */
                if (!tf && v.type.struct_id < 0 && !v.type.is_auto)
                    rt = v.type;
            } else if (rce->kind == CE_MEMBER) {
                int saved2 = noemit;
                noemit++;
                CppValue bv = lower_expr(rce->a);
                noemit = saved2;
                CppStruct *bs = (bv.type.struct_id >= 0) ? &TU->structs[bv.type.struct_id] : NULL;
                if (bs) {
                    const char *mn = rce->name + (rce->name[0] == '-' ? 2 : 1);
                    for (int i = 0; i < bs->nmethods; i++) {
                        CppFunction *mf = &TU->fns[bs->method_ids[i]];
                        if (!strcmp(mf->name, mn)) { tf = mf; break; }
                    }
                }
            }
            if (tf && tf->ret.is_auto) {
                CppExpr *rex = lambda_first_return_expr(tf->body);
                if (!rex) {
                    rt = cpp_type_scalar(TY_VOID);
                } else {
                    int saved_nv = nvars;
                    for (int i = 0; i < tf->nparams; i++) {
                        if (!tf->params[i].name[0]) continue;
                        CppVar *dv = var_push(tf->params[i].name, tf->params[i].type);
                        dv->off = stack_alloc(8, 8);
                    }
                    int saved3 = noemit;
                    noemit++;
                    CppValue rv2 = lower_expr(rex);
                    noemit = saved3;
                    nvars = saved_nv;
                    rt = narrow_literal_type(lambda_strip_ref_type(rv2.type), rex);
                }
            }
        }
        {
            /* decltype(id-expression) is the entity's declared type;
             * a parenthesized id-expression is an lvalue instead */
            CppExpr *de = t.dt_expr;
            if (de->kind == CE_IDENT || de->kind == CE_SCOPE_IDENT) {
                CppVar *dv = var_lookup_scoped(de->name);
                if (dv) {
                    rt = dv->type;
                    if (de->parenthesized && !rt.is_ref && !t.is_ref) {
                        rt.is_ref = 1;
                        rt.ref_kind = 1;
                    }
                }
            }
        }
        if (!(t.dt_expr->kind == CE_INT && t.dt_expr->parenthesized))
            rt = narrow_literal_type(rt, t.dt_expr);
        rt.dt_expr = NULL;
        rt.is_decltype_auto = false;
        rt.ptr += t.ptr;
        if (t.is_ref) { rt.is_ref = 1; rt.ref_kind = t.ref_kind; }
        else if (v.lvalue && !rt.is_ref) { rt.is_ref = 1; rt.ref_kind = 1; }
        rt.is_const = t.is_const || rt.is_const;
        rt.is_volatile = t.is_volatile || rt.is_volatile;
        return rt;
    }
    if (t.is_decltype_auto && init_hint) {
        /* direct-list-init with one element deduces the decayed element
         * type (copy-list-init would give initializer_list) */
        bool direct_single9 = init_hint->kind == CE_INITLIST &&
            !init_hint->copy_list && init_hint->nargs == 1;
        if (direct_single9) init_hint = init_hint->args[0];
        int saved = noemit;
        noemit++;
        CppValue v = lower_expr(init_hint);
        noemit = saved;
        CppType rt = v.type;
        if (init_hint->kind == CE_IDENT || init_hint->kind == CE_SCOPE_IDENT) {
            CppVar *dv = var_lookup_scoped(init_hint->name);
            if (dv) {
                rt = dv->type;
                if (init_hint->parenthesized && !rt.is_ref && !t.is_ref) {
                    rt.is_ref = 1;
                    rt.ref_kind = 1;
                }
            }
        }
        rt = narrow_literal_type(rt, init_hint);
        if (direct_single9) rt = decay_type(&rt);
        rt.dt_expr = NULL;
        rt.is_decltype_auto = false;
        rt.is_auto = false;
        rt.ptr += t.ptr;
        if (t.is_ref) { rt.is_ref = 1; rt.ref_kind = t.ref_kind; }
        else if (!direct_single9 && v.lvalue && !rt.is_ref) { rt.is_ref = 1; rt.ref_kind = 1; }
        return rt;
    }
    return t;
}

/* Resolve an overloaded/template function designator against a
 * function-pointer signature (for `int (*p)(int*) = &f;`). */
static CppFunction *resolve_fn_for_sig(const char *name, CppFnSig *sig) {
    const char *last = name;
    for (const char *q = name; *q; q++)
        if (q[0] == ':' && q[1] == ':') last = q + 2;
    CppFunction *best = NULL;
    int best_score = 1 << 28;
    for (int i = 0; i < TU->nfn; i++) {
        CppFunction *f = &TU->fns[i];
        if (f->is_method || f->is_tpl_prototype || strcmp(f->name, last)) continue;
        if (f->nparams != sig->nparams) continue;
        int score = 0;
        for (int a = 0; a < sig->nparams; a++)
            score += arg_type_score(&f->params[a].type, &sig->params[a]);
        if (score < best_score) { best_score = score; best = f; }
    }
    if (best && best_score == 0) return best;
    for (int ti = 0; ti < TU->ntemplate; ti++) {
        CppTemplate *tmpl = &TU->templates[ti];
        if (tmpl->is_class || tmpl->is_variable || strcmp(tmpl->name, last)) continue;
        CppFunction *proto = &tmpl->proto_fn;
        if (proto->nparams != sig->nparams) continue;
        Subst sb;
        memset(&sb, 0, sizeof(sb));
        sb.tmpl = tmpl;
        bool ok = true;
        for (int a = 0; a < sig->nparams && ok; a++)
            ok = bind_tpl_pattern_v(&proto->params[a].type, &sig->params[a],
                                  sb.types, sb.has_type, tmpl, sb.vals, sb.has_val);
        if (!ok) continue;
        int lead = 0;
        while (lead < tmpl->nparams) {
            bool is_bound = tmpl->param_is_value[lead] ? sb.has_val[lead] : sb.has_type[lead];
            if (!is_bound) break;
            lead++;
        }
        int fidx = cpp_instantiate_function_template(ti, sb.types, sb.vals, lead);
    return &TU->fns[fidx];
    }
    return best;
}

static void lower_one_decl(CppDeclarator *cd, int line) {
    CppType type = resolve_decltype_type(cd->type, cd->init, line);
    if (type.struct_id >= 0 &&
        !strncmp(TU->structs[type.struct_id].name, "__cf_ctad_", 10)) {
        /* copy deduction (std::map m(other)): take the source type */
        CppExpr *src9 = cd->init ? cd->init
                                 : (cd->nctor_args > 0 && cd->ctor_args ? cd->ctor_args[0] : NULL);
        if (src9) {
            CppValue pv9 = probe_expr_type(src9);
            if (pv9.type.struct_id >= 0) type = pv9.type;
        }
    }
    if (cd->sb_temp[0]) {
        /* structured binding: element cd->sb_index of the hidden
         * temporary declared just before this declarator */
        CppVar *tv = var_lookup_scoped(cd->sb_temp);
        if (!tv) cpp_die(line, "structured binding temporary is missing");
        CppType tt = tv->type;
        uint16_t taddr;
        if (tt.is_ref) {
            CppType pt9 = tt;
            pt9.is_ref = 0;
            pt9.ref_kind = 0;
            pt9.ptr++;
            if (pt9.ndims) { pt9.ndims = 0; pt9.dims[0] = 0; }
            taddr = load_at(tv->is_global ? glob_addr(tv->goff) : stack_addr(tv->off), &pt9, 0);
            tt.is_ref = 0;
            tt.ref_kind = 0;
        } else {
            taddr = tv->is_global ? glob_addr(tv->goff) : stack_addr(tv->off);
        }
        CppType et;
        uint16_t eaddr;
        if (tt.ndims > 0 && tt.ptr == 0) {
            et = tt;
            et.ndims = 0;
            et.dims[0] = 0;
            eaddr = add_off(taddr, (int32_t)((uint32_t)cd->sb_index * cpp_type_size(&et)));
        } else if (tt.ptr > 0 && tt.struct_id < 0 && tt.ndims == 0) {
            /* decayed array temporary: the slot holds a pointer to the
             * first element; load it before indexing */
            et = elem_type(&tt);
            uint16_t parr9 = load_at(taddr, &tt, 0);
            eaddr = add_off(parr9, (int32_t)((uint32_t)cd->sb_index * cpp_type_size(&et)));
        } else if (tt.struct_id >= 0 && tt.ptr == 0) {
            CppStruct *st9 = &TU->structs[tt.struct_id];
            int fi9 = -1;
            if (st9->is_tuple || st9->is_pair) {
                fi9 = cd->sb_index;
            } else {
                /* direct members in declaration order */
                int seen9 = 0;
                for (int fi = 0; fi < st9->nfields; fi++) {
                    if (st9->fields[fi].inherited) continue;
                    if (seen9 == cd->sb_index) { fi9 = fi; break; }
                    seen9++;
                }
            }
            if (fi9 < 0 || fi9 >= st9->nfields)
                cpp_die(line, "structured binding index out of range");
            et = st9->fields[fi9].type;
            eaddr = add_off(taddr, (int32_t)st9->fields[fi9].offset);
        } else {
            cpp_die(line, "structured binding on an unsupported type");
            et = tt;
            eaddr = taddr;
        }
        if (cd->is_ref) {
            CppType rt9 = et;
            rt9.is_ref = 1;
            rt9.ref_kind = 1;
            uint32_t off9 = stack_alloc(8, 8);
            CppVar *v9 = var_push(cd->name, rt9);
            v9->off = off9;
            CppType pt9 = et;
            pt9.ptr++;
            pt9.ndims = 0;
            pt9.dims[0] = 0;
            store_at(stack_addr(off9), &pt9, 0, eaddr);
        } else {
            uint32_t sz9 = cpp_type_size(&et);
            uint32_t off9 = stack_alloc(sz9 ? sz9 : 8, cpp_type_align(&et));
            CppVar *v9 = var_push(cd->name, et);
            v9->off = off9;
            if (et.struct_id >= 0 && et.ptr == 0 && et.ndims == 0)
                node(OP_MEM_BLOCK, 0, 0, stack_addr(off9), eaddr, (int32_t)(sz9 ? sz9 : 8));
            else
                store_at(stack_addr(off9), &et, 0, load_at(eaddr, &et, 0));
        }
        return;
    }
    if (cd->is_static) {
        char mangled[1024];
        snprintf(mangled, sizeof(mangled), "__cf_cpp_slocal_%d_%s", static_counter++, cd->name);
        if (type.ndims > 0 && type.dims[0] < 0) {
            if (cd->init && cd->init->kind == CE_INITLIST) type.dims[0] = cd->init->nargs;
            else if (cd->init && cd->init->kind == CE_STR) type.dims[0] = (int32_t)cd->init->slen + 1;
        }
        /* resolve a plain-auto static type from its initializer so the
         * storage initializer records carry the right kind */
        if (type.is_auto && cd->init && cd->init->kind != CE_INITLIST) {
            int saved_ne9 = noemit;
            noemit++;
            CppValue pv9 = lower_expr(cd->init);
            noemit = saved_ne9;
            type = narrow_literal_type(decay_type(&pv9.type), cd->init);
            if (cd->type.is_const) type.is_const = 1;
            if (cd->type.is_volatile) type.is_volatile = 1;
            type.is_auto = 0;
        }
        /* dynamic-needed statics (references, struct copy-init, and
         * scalar initializers that are not compile-time constants)
         * become synthetic TU globals so the init core constructs
         * them once */
        bool init_recordable = false;
        if (cd->init) {
            int64_t cv9;
            init_recordable =
                cd->init->kind == CE_INITLIST || cd->init->kind == CE_FLOAT ||
                cd->init->kind == CE_STR ||
                (cpp_const_eval_expr(cd->init, &cv9) && !type_is_float(&type));
        }
        bool need_dyn_slocal =
            (type.is_ref && cd->init) ||
            (type.struct_id >= 0 && type.ptr == 0 && type.ndims == 0 &&
             cd->init && cd->init->kind != CE_INITLIST) ||
            (cd->init && !init_recordable);
        uint32_t off;
        if (need_dyn_slocal) {
            off = alloc_global_storage(mangled, &type, NULL, line, false);
            if (TU->nglobal >= TU->global_cap) {
                TU->global_cap = TU->global_cap ? TU->global_cap * 2 : 32;
                TU->globals = realloc(TU->globals, (size_t)TU->global_cap * sizeof(CppGlobal));
            }
            CppGlobal *sg = &TU->globals[TU->nglobal++];
            memset(sg, 0, sizeof(*sg));
            cf_str_copy(sg->name, sizeof(sg->name), mangled);
            sg->type = type;
            sg->init = cd->init;
            sg->dyn_init = true;
            sg->allocated = true;
            sg->struct_id = -1;
            sg->var_tmpl = -1;
            sg->var_owner = -1;
            sg->nctor_args = -1;
            sg->off = off;
            sg->size = cpp_type_size(&type);
        } else {
            off = alloc_global_storage(mangled, &type, cd->init, line, false);
        }
        CppVar *v = var_push(cd->name, type);
        v->is_global = true;
        v->goff = off;
        int64_t cv;
        if (cd->init && cpp_const_eval_expr(cd->init, &cv) && type.ndims == 0 && type.ptr == 0) {
            v->const_known = true;
            v->const_value = cv;
        }
        return;
    }
    if (type.is_auto) {
        if (!cd->init && cd->nctor_args == 1 && cd->ctor_args) {
            /* direct-initialisation form: auto x(expr) */
            cd->init = cd->ctor_args[0];
            cd->nctor_args = -1;
        }
        if (!cd->init) cpp_die(line, "'auto' variable requires an initializer");
        if (cd->init->kind == CE_INITLIST && !cd->init->copy_list &&
            cd->init->nargs == 1) {
            /* direct-list-init with one element: deduced type is the
             * (decayed) element type, not initializer_list */
            cd->init = cd->init->args[0];
        }
        if (cd->init->kind == CE_INITLIST && !type.is_decltype_auto) {
            CppType et = cpp_type_scalar(TY_I64);
            if (cd->init->nargs > 0) {
                noemit++;
                CppValue pv = lower_expr(cd->init->args[0]);
                noemit--;
                et = narrow_literal_type(decay_type(&pv.type), cd->init->args[0]);
            }
            type = cpp_type_scalar(TY_VOID);
            type.struct_id = cpp_make_seq_struct_for(et, 4);
            uint32_t sz = cpp_type_size(&type);
            uint32_t off = stack_alloc(sz ? sz : 8, cpp_type_align(&type));
            CppVar *v = var_push(cd->name, type);
            v->off = off;
            zero_fill(stack_addr(off), sz, line);
            materialize_initializer_list(stack_addr(off), type.struct_id, cd->init, line);
            return;
        }
        if (type.is_ref) {
            /* auto& / auto&&: deduced reference (no decay, no copy) */
            CppValue pv9 = probe_expr_type(cd->init);
            CppType rt9 = pv9.type;
            rt9.is_ref = 0;
            rt9.ref_kind = 0;
            uint16_t refaddr9;
            bool lval_form9 = pv9.lvalue ||
                cd->init->kind == CE_IDENT || cd->init->kind == CE_SCOPE_IDENT ||
                cd->init->kind == CE_MEMBER || cd->init->kind == CE_INDEX ||
                cd->init->kind == CE_THIS ||
                (cd->init->kind == CE_UN && cd->init->op == TOP_STAR);
            if (lval_form9) {
                CppValue lv9 = lower_lvalue(cd->init);
                refaddr9 = lv9.addr;
                rt9 = lv9.type;
                rt9.is_ref = 0;
                rt9.ref_kind = 0;
            } else {
                CppValue iv9 = lower_expr(cd->init);
                rt9 = decay_type(&iv9.type);
                uint32_t tsz9 = cpp_type_size(&rt9);
                uint32_t toff9 = stack_alloc(tsz9 ? tsz9 : 8, cpp_type_align(&rt9));
                refaddr9 = stack_addr(toff9);
                if (rt9.struct_id >= 0 && rt9.ptr == 0 && rt9.ndims == 0)
                    node(OP_MEM_BLOCK, 0, 0, refaddr9, iv9.wire, (int32_t)(tsz9 ? tsz9 : 8));
                else
                    store_at(refaddr9, &rt9, 0, convert_wire(rvalue_of(iv9), &iv9.type, &rt9, line));
            }
            if (cd->type.is_const) rt9.is_const = 1;
            if (cd->type.is_volatile) rt9.is_volatile = 1;
            rt9.is_ref = 1;
            rt9.ref_kind = type.ref_kind ? type.ref_kind : 1;
            uint32_t off9 = stack_alloc(8, 8);
            CppVar *v9 = var_push(cd->name, rt9);
            v9->off = off9;
            CppType pt9 = rt9;
            pt9.is_ref = 0;
            pt9.ref_kind = 0;
            pt9.ptr++;
            store_at(stack_addr(off9), &pt9, 0, refaddr9);
            return;
        }
        CppValue iv = lower_expr(cd->init);
        type = narrow_literal_type(decay_type(&iv.type), cd->init);
        /* specifier cv-qualifiers survive deduction (`const auto u`) */
        if (cd->type.is_const) type.is_const = 1;
        if (cd->type.is_volatile) type.is_volatile = 1;
        type.is_auto = 0;
        uint32_t sz = cpp_type_size(&type);
        uint32_t off = stack_alloc(sz ? sz : 8, cpp_type_align(&type));
        CppVar *v = var_push(cd->name, type);
        v->off = off;
        if (type.struct_id >= 0 && type.ptr == 0 && type.ndims == 0) {
            uint16_t src = iv.lvalue ? iv.addr : iv.wire;
            node(OP_MEM_BLOCK, 0, 0, stack_addr(off), src, (int32_t)(sz ? sz : 8));
        } else {
            uint16_t w = convert_wire(rvalue_of(iv), &iv.type, &type, line);
            store_at(stack_addr(off), &type, 0, w);
        }
        if (type.is_member_ptr && !v->mp_const_known) {
            /* auto-deduced member pointer from a constant source */
            CppValue again = iv;
            (void)again;
        }
        return;
    }
    if (type.is_ref) {
        if (!cd->init) cpp_die(line, "reference '%s' requires an initializer", cd->name);
        {
            /* reference bound to a prvalue: materialize a temporary */
            CppValue pv9 = probe_expr_type(cd->init);
            bool lval9 = pv9.lvalue ||
                cd->init->kind == CE_IDENT || cd->init->kind == CE_SCOPE_IDENT ||
                cd->init->kind == CE_MEMBER || cd->init->kind == CE_INDEX ||
                cd->init->kind == CE_THIS ||
                (cd->init->kind == CE_UN && cd->init->op == TOP_STAR);
            if (!lval9) {
                CppType rt9 = type;
                rt9.is_ref = 0;
                rt9.ref_kind = 0;
                CppExpr *ie9 = cd->init;
                if (ie9->kind == CE_INITLIST && ie9->nargs == 1)
                    ie9 = ie9->args[0];
                uint32_t tsz9 = cpp_type_size(&rt9);
                uint32_t toff9 = stack_alloc(tsz9 ? tsz9 : 8, cpp_type_align(&rt9));
                uint16_t taddr9 = stack_addr(toff9);
                if (ie9->kind == CE_INITLIST) {
                    zero_fill(taddr9, tsz9 ? tsz9 : 8, line);
                    store_init(taddr9, &rt9, ie9, line);
                } else {
                    CppValue iv9 = lower_expr(ie9);
                    if (rt9.struct_id >= 0 && rt9.ptr == 0 && rt9.ndims == 0 &&
                        iv9.type.struct_id >= 0 && iv9.type.ptr == 0) {
                        uint16_t src9 = iv9.lvalue ? iv9.addr : iv9.wire;
                        node(OP_MEM_BLOCK, 0, 0, taddr9, src9, (int32_t)(tsz9 ? tsz9 : 8));
                    } else {
                        store_at(taddr9, &rt9, 0, convert_wire(rvalue_of(iv9), &iv9.type, &rt9, line));
                    }
                }
                if (rt9.struct_id >= 0 && rt9.ptr == 0 && rt9.ndims == 0) {
                    /* hidden temp var so the destructor runs at scope exit */
                    char hn9[32];
                    snprintf(hn9, sizeof(hn9), "\x01rt%d", (int)toff9);
                    CppVar *hv9 = var_push(hn9, rt9);
                    hv9->off = toff9;
                }
                uint32_t off9 = stack_alloc(8, 8);
                CppVar *v9 = var_push(cd->name, type);
                v9->off = off9;
                CppType pt9 = type;
                pt9.is_ref = 0;
                pt9.ref_kind = 0;
                pt9.ptr++;
                store_at(stack_addr(off9), &pt9, 0, taddr9);
                return;
            }
        }
        CppValue lv = lower_lvalue(cd->init);
        if (type_is_refwrap(&lv.type)) {
            /* std::reference_wrapper<T> converts to T& */
            CppType pt9 = cpp_type_scalar(TY_VOID);
            pt9.ptr = 1;
            lv.addr = load_at(lv.addr, &pt9, 0);
            lv.type = TU->structs[lv.type.struct_id].vec_elem;
            lv.type.is_ref = 0;
            lv.type.ref_kind = 0;
        }
        uint32_t off = stack_alloc(8, 8);
        CppVar *v = var_push(cd->name, type);
        v->off = off;
        CppType pt = type;
        pt.is_ref = 0;
        pt.ptr++;
        store_at(stack_addr(off), &pt, 0, lv.addr);
        return;
    }
    /* array dimension deduction from initializer */
    if (type.ndims > 0 && type.dims[0] < 0) {
        if (cd->init && cd->init->kind == CE_INITLIST) type.dims[0] = cd->init->nargs;
        else if (cd->init && cd->init->kind == CE_STR) type.dims[0] = (int32_t)cd->init->slen + 1;
    }
    resolve_type_dims(&type, cd->size_exprs, type.ndims, line);
    if (type.ndims > 0 && !type.ptr_to_array) {
        uint32_t sz = cpp_type_size(&type);
        uint32_t off = stack_alloc(sz, cpp_type_align(&type));
        CppVar *v = var_push(cd->name, type);
        v->off = off;
        if (cd->init) {
            uint16_t addr = stack_addr(off);
            zero_fill(addr, sz, line);
            store_init(addr, &type, cd->init, line);
        }
        return;
    }
    if (type.struct_id >= 0 && type.ptr == 0) {
        if (TU->structs[type.struct_id].is_bitref) {
            uint32_t sz = cpp_type_size(&type);
            uint32_t off = stack_alloc(sz ? sz : 16, cpp_type_align(&type));
            CppVar *v = var_push(cd->name, type);
            v->off = off;
            zero_fill(stack_addr(off), sz, line);
            if (cd->init) {
                CppValue iv = lower_lvalue(cd->init);
                if (!type_is_bitref(&iv.type))
                    cpp_die(line, "bitset proxy reference must be initialized from a bitset subscript");
                node(OP_MEM_BLOCK, 0, 0, stack_addr(off), iv.addr, (int32_t)sz);
            }
            return;
        }
        if (TU->structs[type.struct_id].is_bitset) {
            uint32_t sz = cpp_type_size(&type);
            uint32_t off = stack_alloc(sz ? sz : 8, cpp_type_align(&type));
            CppVar *v = var_push(cd->name, type);
            v->off = off;
            zero_fill(stack_addr(off), sz, line);
            if (cd->nctor_args >= 0) {
                bitset_construct(stack_addr(off), type.struct_id, cd->ctor_args, cd->nctor_args, line);
            } else if (cd->init) {
                CppExpr *one[1] = {cd->init};
                bitset_construct(stack_addr(off), type.struct_id, one, 1, line);
            }
            return;
        }
        if (TU->structs[type.struct_id].is_initializer_list) {
            uint32_t sz = cpp_type_size(&type);
            uint32_t off = stack_alloc(sz ? sz : 8, cpp_type_align(&type));
            CppVar *v = var_push(cd->name, type);
            v->off = off;
            zero_fill(stack_addr(off), sz, line);
            if (cd->init && cd->init->kind == CE_INITLIST)
                materialize_initializer_list(stack_addr(off), type.struct_id, cd->init, line);
            else if (cd->init) {
                CppValue sv = lower_expr(cd->init);
                uint16_t ssrc = sv.lvalue ? sv.addr : sv.wire;
                node(OP_MEM_BLOCK, 0, 0, stack_addr(off), ssrc, (int32_t)sz);
            }
            return;
        }
        if (TU->structs[type.struct_id].is_array)
            resolve_array_struct_dims(type.struct_id, line, true);
        uint32_t sz = cpp_type_size(&type);
        uint32_t off = stack_alloc(sz, cpp_type_align(&type));
        CppVar *v = var_push(cd->name, type);
        v->off = off;
        record_const_obj_decl(false, off, type.struct_id, cd);
        uint16_t addr = stack_addr(off);
        if (TU->structs[type.struct_id].is_wconv ||
            !strncmp(TU->structs[type.struct_id].name, "__cf_codecvt", 12)) {
            zero_fill(addr, sz, line);
            if (cd->nctor_args >= 1 && TU->structs[type.struct_id].is_wconv) {
                CppValue av = lower_expr(cd->ctor_args[0]);
                CppType pt9 = cpp_type_scalar(TY_VOID);
                pt9.ptr = 1;
                store_at(add_off(addr, 8), &pt9, 0, rvalue_of(av));
            }
            for (int ai = 0; ai < cd->nctor_args; ai++) (void)lower_expr(cd->ctor_args[ai]);
            return;
        }
        if (type.struct_id >= 0 && TU->structs[type.struct_id].is_sentry) {
            zero_fill(addr, 8, line);
            CppExpr **sargs9 = cd->nctor_args >= 0 ? cd->ctor_args : NULL;
            int sn9 = cd->nctor_args >= 0 ? cd->nctor_args : 0;
            if (sn9 == 0 && cd->init) { sargs9 = &cd->init; sn9 = 1; }
            if (sn9 >= 1 && sargs9 && sargs9[0]) {
                CppValue sv9 = lower_expr(sargs9[0]);
                uint16_t saddr9 = sv9.lvalue ? sv9.addr : sv9.wire;
                CppType u64z9 = cpp_type_scalar(TY_U64);
                uint16_t st9 = ss_load_state(saddr9);
                uint16_t ok9 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, st9, const_int(0), 0);
                bool noskip9 = false;
                if (sn9 >= 2 && sargs9[1]) {
                    int64_t cv9 = 0;
                    if (cpp_const_eval_expr(sargs9[1], &cv9) && cv9 != 0) noskip9 = true;
                }
                if (!noskip9) {
                    uint32_t do9 = cf_new_label(line);
                    node(OP_BRZ, 0, 0, ok9, WIRE_NONE, (int32_t)do9);
                    uint16_t pp9 = ss_skip_ws(saddr9, line);
                    ss_store_pos(saddr9, pp9);
                    st9 = ss_load_state(saddr9);
                    ok9 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, st9, const_int(0), 0);
                    emit_label(do9);
                }
                uint16_t okv9 = convert_wire(ok9, &u64z9, &u64z9, line);
                store_at(addr, &u64z9, 0, okv9);
            }
            return;
        }
        if (type.struct_id >= 0 && TU->structs[type.struct_id].is_node_handle &&
            (((!cd->init || (cd->init->kind == CE_INITLIST && cd->init->nargs == 0)) &&
              cd->nctor_args <= 0) ||
             (cd->nctor_args == 1 && cd->ctor_args[0] &&
              cd->ctor_args[0]->kind == CE_INITLIST && cd->ctor_args[0]->nargs == 0))) {
            zero_fill(addr, sz, line);
            CppType i64t9 = cpp_type_scalar(TY_I64);
            store_at(add_off(addr, (int32_t)TU->structs[type.struct_id].fields[1].offset),
                     &i64t9, 0, const_int(1));
            return;
        }
        if (type_is_insert_iter(&type)) {
            if (cd->nctor_args >= 0)
                insert_iter_construct_into(addr, &type, cd->ctor_args, cd->nctor_args, line);
            else if (cd->init) {
                CppExpr *one9[1] = {cd->init};
                insert_iter_construct_into(addr, &type, one9, 1, line);
            } else
                insert_iter_construct_into(addr, &type, NULL, 0, line);
            return;
        }
        if (type_is_refwrap(&type)) {
            if (cd->nctor_args >= 0)
                refwrap_construct_into(addr, &type, cd->ctor_args, cd->nctor_args, line);
            else if (cd->init) {
                CppExpr *one9[1] = {cd->init};
                refwrap_construct_into(addr, &type, one9, 1, line);
            } else
                refwrap_construct_into(addr, &type, NULL, 0, line);
            return;
        }
        if (type_is_function_or_packaged(&type)) {
            zero_fill(addr, sz, line);
            if (type_is_packaged_task_t(&type)) {
                if (cd->nctor_args >= 0)
                    packaged_construct_into(addr, &type, cd->ctor_args, cd->nctor_args, line);
                else if (cd->init) {
                    CppExpr *one9[1] = {cd->init};
                    packaged_construct_into(addr, &type, one9, 1, line);
                } else
                    packaged_construct_into(addr, &type, NULL, 0, line);
            } else {
                if (cd->nctor_args >= 0)
                    function_construct_into(addr, &type, cd->ctor_args, cd->nctor_args, line);
                else if (cd->init) {
                    CppExpr *one9[1] = {cd->init};
                    function_construct_into(addr, &type, one9, 1, line);
                } else
                    function_construct_into(addr, &type, NULL, 0, line);
            }
            return;
        }
        if (type_is_smart_ptr(&type)) {
            zero_fill(addr, sz, line);
            if (cd->nctor_args >= 0)
                smart_construct(addr, &type, cd->ctor_args, cd->nctor_args, line);
            else if (cd->init) {
                CppExpr *one9[1] = {cd->init};
                smart_construct(addr, &type, one9, 1, line);
            }
            return;
        }
        if (TU->structs[type.struct_id].is_regex) {
            zero_fill(addr, sz, line);
            if (cd->nctor_args >= 0) {
                regex_construct_into(addr, cd->ctor_args, cd->nctor_args, line);
            } else if (cd->init) {
                CppValue iv = lower_expr(cd->init);
                uint16_t isrc = iv.lvalue ? iv.addr : iv.wire;
                if (iv.type.struct_id == type.struct_id)
                    node(OP_MEM_BLOCK, 0, 0, addr, isrc, (int32_t)sz);
                else {
                    CppExpr *one[1] = {cd->init};
                    regex_construct_into(addr, one, 1, line);
                }
            } else {
                CppType u64z = cpp_type_scalar(TY_U64);
                store_at(add_off(addr, 24), &u64z, 0, const_int(16));
            }
            return;
        }
        if (TU->structs[type.struct_id].is_string) {
            cur_core_uses_vector = true;
            CppType chart = str_elem_type();
            CppExpr *init2 = cd->init;
            if (init2 && init2->kind == CE_CAST && init2->a && init2->a->kind == CE_INITLIST)
                init2 = init2->a;
            zero_fill(addr, sz, line);
            if (cd->nctor_args >= 0) {
                if (cd->nctor_args == 1) {
                    int saved_noemit = noemit;
                    noemit++;
                    CppValue probe = lower_expr(cd->ctor_args[0]);
                    noemit = saved_noemit;
                    if (type_is_string(&probe.type)) {
                        CppValue sv = lower_expr(cd->ctor_args[0]);
                        vec_copy_assign(addr, sv.lvalue ? sv.addr : sv.wire, &chart, line);
                    } else if (probe.type.ptr > 0 || probe.type.ndims > 0) {
                        CppValue pv = lower_expr(cd->ctor_args[0]);
                        str_assign_cstr(addr, rvalue_of(pv), line);
                    } else {
                        CppValue nv = lower_expr(cd->ctor_args[0]);
                        CppType u64t = cpp_type_scalar(TY_U64);
                        vec_resize(addr, &chart,
                                   convert_wire(rvalue_of(nv), &nv.type, &u64t, line), NULL, line);
                    }
                } else if (cd->nctor_args == 2) {
                    int saved_noemit7 = noemit;
                    noemit++;
                    CppValue probe7 = lower_expr(cd->ctor_args[0]);
                    noemit = saved_noemit7;
                    CppType u64t = cpp_type_scalar(TY_U64);
                    if (probe7.type.ptr > 0 || probe7.type.ndims > 0) {
                        /* string(const char *s, size_t n) */
                        CppValue pv7 = lower_expr(cd->ctor_args[0]);
                        CppValue nv7 = lower_expr(cd->ctor_args[1]);
                        uint16_t nw7 = convert_wire(rvalue_of(nv7), &nv7.type, &u64t, line);
                        vec_reserve(addr, &chart, node(OP_ADD, FLAG_PURE, 0, nw7, const_int(1), 0), line);
                        uint16_t maws7[3] = {vec_load_data(addr, &chart), rvalue_of(pv7), nw7};
                        CppType mats7[3] = {cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_VOID), u64t};
                        mats7[0].ptr = 1;
                        mats7[1].ptr = 1;
                        emit_extern_call("memcpy", maws7, mats7, 3, line);
                        vec_set_size(addr, nw7);
                        str_terminate(addr);
                    } else {
                        CppValue nv = lower_expr(cd->ctor_args[0]);
                        CppValue vv = lower_expr(cd->ctor_args[1]);
                        vec_resize(addr, &chart,
                                   convert_wire(rvalue_of(nv), &nv.type, &u64t, line), &vv, line);
                    }
                } else if (cd->nctor_args > 2) {
                    cpp_die(line, "string constructor with more than two arguments is not supported yet");
                }
            } else if (init2) {
                if (init2->kind == CE_STR) {
                    uint16_t srcp = str_addr(init2->name, init2->slen);
                    CppType chart2 = chart;
                    vec_reserve(addr, &chart2,
                                const_int((int64_t)init2->slen + 1), line);
                    uint16_t maws[3] = {vec_load_data(addr, &chart2), srcp,
                                        const_int((int64_t)init2->slen)};
                    CppType mats[3] = {cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_VOID),
                                       cpp_type_scalar(TY_U64)};
                    mats[0].ptr = 1;
                    mats[1].ptr = 1;
                    emit_extern_call("memcpy", maws, mats, 3, line);
                    vec_set_size(addr, const_int((int64_t)init2->slen));
                    str_terminate(addr);
                } else if (init2->kind == CE_INITLIST) {
                    for (int i = 0; i < init2->nargs; i++) {
                        CppValue av = lower_expr(init2->args[i]);
                        vec_push_back(addr, &chart, &av, line);
                    }
                } else {
                    int saved_noemit = noemit;
                    noemit++;
                    CppValue probe = lower_expr(init2);
                    noemit = saved_noemit;
                    if (type_is_string(&probe.type)) {
                        CppValue sv = lower_expr(init2);
                        vec_copy_assign(addr, sv.lvalue ? sv.addr : sv.wire, &chart, line);
                    } else if (probe.type.ptr > 0 || probe.type.ndims > 0) {
                        CppValue pv = lower_expr(init2);
                        str_assign_cstr(addr, rvalue_of(pv), line);
                    } else {
                        cpp_die(line, "string initializer of this type is not supported yet");
                    }
                }
            }
            return;
        }
        if (TU->structs[type.struct_id].is_list || TU->structs[type.struct_id].is_set ||
            TU->structs[type.struct_id].is_map || TU->structs[type.struct_id].is_forward_list ||
            TU->structs[type.struct_id].is_deque) {
            cur_core_uses_vector = true;
            CppStruct *cs2 = &TU->structs[type.struct_id];
            CppType *elem = &cs2->vec_elem;
            CppType kt3 = cs2->is_map ? TU->structs[elem->struct_id].vec_elem : *elem;
            CppExpr *init2 = cd->init;
            if (init2 && init2->kind == CE_CAST && init2->a && init2->a->kind == CE_INITLIST)
                init2 = init2->a;
            zero_fill(addr, sz, line);
            if (cd->nctor_args >= 0) {
                if (cd->nctor_args == 1) {
                    noemit++;
                    CppValue probe = lower_expr(cd->ctor_args[0]);
                    noemit--;
                    if (probe.type.struct_id == type.struct_id) {
                        CppValue srcv = lower_expr(cd->ctor_args[0]);
                        vec_copy_assign(addr, srcv.lvalue ? srcv.addr : srcv.wire, elem, line);
                    } else {
                        cpp_die(line, "unsupported container constructor argument");
                    }
                } else {
                    cpp_die(line, "unsupported container constructor arguments");
                }
            } else if (init2) {
                if (init2->kind == CE_INITLIST) {
                    for (int i = 0; i < init2->nargs; i++) {
                        CppExpr *ae = init2->args[i];
                        uint16_t temp;
                        if (ae->kind == CE_INITLIST && elem->struct_id >= 0 &&
                            TU->structs[elem->struct_id].is_pair) {
                            CppStruct *ps3 = &TU->structs[elem->struct_id];
                            uint32_t pesz = cpp_type_size(elem);
                            uint32_t poff = stack_alloc(pesz ? pesz : 8, cpp_type_align(elem));
                            temp = stack_addr(poff);
                            zero_fill(temp, pesz, line);
                            for (int fi = 0; fi < ae->nargs && fi < ps3->nfields; fi++)
                                seq_store_field_init(add_off(temp, (int32_t)ps3->fields[fi].offset),
                                                     &ps3->fields[fi].type, ae->args[fi], line);
                        } else {
                            CppValue av = lower_expr(ae);
                            temp = seq_materialize(elem, &av, line);
                        }
                        if (cs2->is_list || cs2->is_forward_list) {
                            CppValue tv = make_lvalue(temp, *elem);
                            vec_push_back(addr, elem, &tv, line);
                        } else {
                            (void)seq_insert_sorted(addr, elem, &kt3, temp, 0, 0, line, cs2->is_multi);
                        }
                    }
                } else {
                    noemit++;
                    CppValue probe = lower_expr(init2);
                    noemit--;
                    if (probe.type.struct_id != type.struct_id)
                        cpp_die(line, "container initializer must be a braced list or the same container type");
                    CppValue srcv = lower_expr(init2);
                    vec_copy_assign(addr, srcv.lvalue ? srcv.addr : srcv.wire, elem, line);
                }
            }
            return;
        }
        if (TU->structs[type.struct_id].is_vector) {
            cur_core_uses_vector = true;
            CppType *elem = &TU->structs[type.struct_id].vec_elem;
            CppType u64t2 = cpp_type_scalar(TY_U64);
            CppExpr *init2 = cd->init;
            if (init2 && init2->kind == CE_CAST && init2->a && init2->a->kind == CE_INITLIST)
                init2 = init2->a;
            zero_fill(addr, sz, line);
            if (cd->nctor_args >= 0) {
                if (cd->nctor_args == 1) {
                    noemit++;
                    CppValue probe = lower_expr(cd->ctor_args[0]);
                    noemit--;
                    if (type_is_vector(&probe.type)) {
                        CppValue srcv = lower_expr(cd->ctor_args[0]);
                        vec_copy_assign(addr, srcv.lvalue ? srcv.addr : srcv.wire, elem, line);
                    } else {
                        CppValue nv = lower_expr(cd->ctor_args[0]);
                        vec_resize(addr, elem, convert_wire(rvalue_of(nv), &nv.type, &u64t2, line),
                                   NULL, line);
                    }
                } else if (cd->nctor_args == 2) {
                    noemit++;
                    CppValue p1 = lower_expr(cd->ctor_args[0]);
                    CppValue p2 = lower_expr(cd->ctor_args[1]);
                    bool range_form = p1.type.ptr > 0 && p2.type.ptr > 0;
                    noemit--;
                    if (range_form) {
                        CppValue bv = lower_expr(cd->ctor_args[0]);
                        CppValue ev = lower_expr(cd->ctor_args[1]);
                        uint16_t bw = rvalue_of(bv);
                        uint16_t ew = rvalue_of(ev);
                        uint16_t cntb = node(OP_SUB, FLAG_PURE, 0, ew, bw, 0);
                        uint16_t cnt = cpp_type_size(elem) > 1
                            ? node(OP_SDIV, FLAG_PURE, 0, cntb, const_int((int64_t)cpp_type_size(elem)), 0)
                            : cntb;
                        vec_reserve(addr, elem, cnt, line);
                        uint16_t bytes = node(OP_MUL, FLAG_PURE, 0, cnt,
                                              const_int((int64_t)cpp_type_size(elem)), 0);
                        uint16_t aws[3] = {vec_load_data(addr, elem), bw, bytes};
                        CppType ats[3] = {cpp_type_scalar(TY_VOID), cpp_type_scalar(TY_VOID), u64t2};
                        ats[0].ptr = 1;
                        ats[1].ptr = 1;
                        emit_extern_call("memcpy", aws, ats, 3, line);
                        vec_set_size(addr, cnt);
                    } else {
                        CppValue nv = lower_expr(cd->ctor_args[0]);
                        CppValue vv = lower_expr(cd->ctor_args[1]);
                        vec_resize(addr, elem, convert_wire(rvalue_of(nv), &nv.type, &u64t2, line),
                                   &vv, line);
                    }
                } else if (cd->nctor_args > 2) {
                    cpp_die(line, "vector constructor with more than two arguments is not supported yet");
                }
            } else if (init2) {
                if (init2->kind == CE_INITLIST) {
                    for (int i = 0; i < init2->nargs; i++) {
                        CppValue av = lower_expr(init2->args[i]);
                        vec_push_back(addr, elem, &av, line);
                    }
                } else {
                    CppValue srcv = lower_expr(init2);
                    if (!type_is_vector(&srcv.type))
                        cpp_die(line, "vector initializer must be a braced list or another vector");
                    vec_copy_assign(addr, srcv.lvalue ? srcv.addr : srcv.wire, elem, line);
                }
            }
            return;
        }
        /* constructor selection */
        CppStruct *strct = &TU->structs[type.struct_id];
        CppFunction *any_ctor = NULL;
        for (int i = 0; i < strct->nmethods; i++) {
            CppFunction *mf = &TU->fns[strct->method_ids[i]];
            if (mf->is_ctor && (mf->defined || mf->defaulted)) any_ctor = mf;
        }
        CppExpr **cargs = cd->ctor_args;
        int ncargs = cd->nctor_args;
        CppExpr *init = cd->init;
        if (init && init->kind == CE_CAST && init->a && init->a->kind == CE_INITLIST)
            init = init->a;
        bool init_is_list = init && init->kind == CE_INITLIST;
        if ((strct->is_pair || strct->is_tuple) && ncargs >= 2) {
            /* allocator-extended construction: (allocator_arg, alloc, elems...) */
            CppExpr *a09 = cargs[0];
            const char *an9 = NULL;
            if (a09->kind == CE_IDENT || a09->kind == CE_SCOPE_IDENT) {
                an9 = a09->name;
                for (const char *q9 = an9; *q9; q9++)
                    if (q9[0] == ':' && q9[1] == ':') an9 = q9 + 2;
            }
            if (an9 && !strcmp(an9, "allocator_arg")) {
                cargs += 2;
                ncargs -= 2;
            }
        }
        if ((strct->is_pair || strct->is_tuple) && ncargs >= 0) {
            zero_fill(addr, sz, line);
            bool elemwise = false;
            if (ncargs == 1) {
                int saved_noemit2 = noemit;
                noemit++;
                CppValue pv = lower_expr(cargs[0]);
                noemit = saved_noemit2;
                if (type_is_pair_or_tuple(&pv.type))
                    elemwise = true;
            }
            if (elemwise) {
                CppValue sv = lower_expr(cargs[0]);
                tuple_elementwise_init(addr, &type,
                                       sv.lvalue ? sv.addr : sv.wire, &sv.type, line);
            } else {
                for (int i = 0; i < ncargs && i < strct->nfields; i++)
                    seq_store_field_init(add_off(addr, (int32_t)strct->fields[i].offset),
                                         &strct->fields[i].type, cargs[i], line);
            }
            return;
        }
        if (strct->is_stringstream && ncargs <= 1) {
            /* builtin stringstream construction from an optional string */
            CppType chart3 = str_elem_type();
            zero_fill(addr, sz, line);
            CppExpr *initarg = ncargs == 1 ? cargs[0] : (ncargs < 0 ? cd->init : NULL);
            if (initarg && initarg->kind != CE_INITLIST) {
                CppValue av = lower_expr(initarg);
                CppType at9 = av.type;
                at9.is_ref = 0;
                at9.ref_kind = 0;
                int64_t cv9 = 0;
                bool null_arg = av.type.is_nullptr_t ||
                                (type_is_integral(&at9) &&
                                 cpp_const_eval_expr(initarg, &cv9) && cv9 == 0);
                if ((at9.struct_id >= 0 && TU->structs[at9.struct_id].is_streambuf) ||
                    (at9.ptr > 0 && at9.struct_id >= 0 &&
                     TU->structs[at9.struct_id].is_streambuf) ||
                    null_arg) {
                    CppType pt9 = cpp_type_scalar(TY_VOID);
                    pt9.ptr = 1;
                    store_at(add_off(addr, 40), &pt9, 0, null_arg ? const_int(0) : rvalue_of(av));
                    {
                        uint16_t sv9 = load_at(add_off(addr, 40), &pt9, 0);
                        uint32_t dn9 = cf_new_label(line);
                        uint16_t isn9 = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, sv9, const_int(0), 0);
                        node(OP_BRNZ, 0, 0, isn9, WIRE_NONE, (int32_t)dn9);
                        ss_store_state(addr, const_int(5));
                        emit_label(dn9);
                    }
                }
                else if (at9.struct_id == type.struct_id && at9.ptr == 0) {
                    /* copy/move construction from another stringstream */
                    uint16_t ssrc9 = av.lvalue ? av.addr : av.wire;
                    vec_copy_assign(addr, ssrc9, &chart3, line);
                    node(OP_MEM_BLOCK, 0, 0, add_off(addr, 24), add_off(ssrc9, 24), 24);
                }
                else if (type_is_string(&av.type))
                    vec_copy_assign(addr, av.lvalue ? av.addr : av.wire, &chart3, line);
                else if (av.type.ptr > 0 || av.type.ndims > 0)
                    str_assign_cstr(addr, rvalue_of(av), line);
                else
                    cpp_die(line, "stringstream constructor argument must be a string");
            }
            return;
        }
        if (ncargs >= 0 || (any_ctor && init_is_list)) {
            CppExpr **use_args = cargs;
            int use_n = ncargs;
            if (use_n < 0) {
                use_args = init->args;
                use_n = init->nargs;
            }
            CppType argt3[128];
            for (int i = 0; i < use_n; i++) {
                noemit++;
                CppValue av = lower_expr(use_args[i]);
                noemit--;
                argt3[i] = av.type;
            }
            CppFunction *ctor = resolve_ctor(type.struct_id, argt3, use_n, use_args, line);
            /* find_method matches by name; ctors are named after the struct */
            if (!ctor || !ctor->is_ctor) {
                bool implicit_copy9 = false;
                if (use_n == 1) {
                    noemit++;
                    CppValue av9 = lower_expr(use_args[0]);
                    noemit--;
                    if (av9.type.struct_id == type.struct_id &&
                        av9.type.ptr == 0 && av9.type.ndims == 0)
                        implicit_copy9 = true;
                }
                if (!implicit_copy9 && !any_ctor) {
                    /* aggregate parenthesized initialization */
                    CppExpr *syn9 = cpp_alloc(sizeof(CppExpr));
                    memset(syn9, 0, sizeof(*syn9));
                    syn9->kind = CE_INITLIST;
                    syn9->line = line;
                    syn9->args = use_args;
                    syn9->nargs = use_n;
                    zero_fill(addr, sz, line);
                    store_init(addr, &type, syn9, line);
                    return;
                }
                if (!implicit_copy9)
                    cpp_die(line, "no matching constructor for '%s'", strct->name);
                zero_fill(addr, sz, line);
                store_init(addr, &type, use_args[0], line);
            } else {
                zero_fill(addr, sz, line);
                (void)call_method_fn(ctor, addr, use_args, use_n, line);
            }
        } else if (cd->init) {
            if (any_ctor && init_is_list)
                cpp_die(line, "aggregate initialization of '%s' which has a constructor", strct->name);
            zero_fill(addr, sz, line);
            if (init_is_list) {
                store_init(addr, &type, init, line);
                emit_set_vptr(type.struct_id, addr, line);
            } else {
                CppValue iv = lower_expr(init);
                bool converted = false;
                /* struct idents lower as non-lvalue values carrying their
                 * address, so lvalue-ness needs the syntactic check too */
                bool src_lvalue = iv.lvalue || iv.type.is_ref ||
                    init->kind == CE_IDENT || init->kind == CE_SCOPE_IDENT ||
                    init->kind == CE_INDEX || init->kind == CE_MEMBER ||
                    init->kind == CE_TERN ||
                    (init->kind == CE_UN && init->op == TOP_STAR) ||
                    (init->kind == CE_CAST && init->type.is_ref);
                if (type_is_pair_or_tuple(&type) && type_is_pair_or_tuple(&iv.type) &&
                    iv.type.struct_id != type.struct_id &&
                    TU->structs[type.struct_id].nfields ==
                        TU->structs[iv.type.struct_id].nfields) {
                    /* pair/tuple elementwise converting construction */
                    tuple_elementwise_init(addr, &type,
                                           iv.lvalue ? iv.addr : iv.wire, &iv.type, line);
                    converted = true;
                } else if (type.struct_id >= 0 && iv.type.ptr == 0 &&
                    (iv.type.struct_id != type.struct_id || src_lvalue)) {
                    /* converting ctor, or a user-declared copy/move ctor
                     * for same-type lvalue sources (prvalues keep the
                     * elision-like block copy below) */
                    CppType at1 = iv.type;
                    CppFunction *ctor = resolve_ctor(type.struct_id, &at1, 1, &init, line);
                    bool viable = ctor && ctor->nparams > 1 &&
                                  arg_type_score(&ctor->params[1].type, &at1) < 100;
                    if (viable && !(iv.type.struct_id == type.struct_id &&
                                  (!ctor->defined || ctor->defaulted))) {
                        CppExpr *one[1] = {init};
                        (void)call_method_fn(ctor, addr, one, 1, line);
                        converted = true;
                    }
                }
                if (!converted) {
                    uint16_t src = iv.lvalue ? iv.addr : iv.wire;
                    node(OP_MEM_BLOCK, 0, 0, addr, src, (int32_t)sz);
                    if (type_is_bind_builtin(&type))
                        function_deep_copy_into(addr, addr, line);
                    if (src_lvalue) {
                        if (sp_rhs_is_move(init))
                            deep_smart_zero(&type, src, 0);
                        else
                            deep_smart_incref(&type, addr, line, 0);
                    }
                }
            }
        } else {
            CppFunction *ctor = resolve_ctor(type.struct_id, NULL, 0, NULL, line);
            zero_fill(addr, sz, line);
            if (ctor && ctor->is_ctor && (ctor->defined || ctor->defaulted)) {
                (void)call_method_fn(ctor, addr, NULL, 0, line);
            } else {
                emit_default_construct_members(type.struct_id, addr, line, 0);
                emit_set_vptr(type.struct_id, addr, line);
            }
        }
        return;
    }
    /* scalar */
    {
        int64_t cv = 0;
        bool cknown = cd->init && cpp_const_eval_expr(cd->init, &cv) &&
                      type_is_integral(&type) && type.ptr == 0;
        uint32_t sz = cpp_type_size(&type);
        if (sz == 0) cpp_die(line, "variable '%s' has void type", cd->name);
        uint32_t off = stack_alloc(sz, cpp_type_align(&type));
        CppVar *v = var_push(cd->name, type);
        v->off = off;
        if (cknown) {
            v->const_known = true;
            v->const_value = cv;
        }
        if (type.fn_sig && cd->init) {
            CppExpr *ope = (cd->init->kind == CE_UN && cd->init->op == TOP_AMP)
                               ? cd->init->a : cd->init;
            if (ope->kind == CE_IDENT || ope->kind == CE_SCOPE_IDENT) {
                CppFnSig *sig = &TU->fn_sigs[type.fn_sig - 1];
                CppFunction *dfn = resolve_fn_for_sig(ope->name, sig);
                if (dfn && dfn->core >= 0) {
                    CppValue dv = fn_designator_value(dfn);
                    store_at(stack_addr(off), &type, 0, rvalue_of(dv));
                    return;
                }
            }
        }
        if (cd->init) {
            CppValue iv = lower_expr(cd->init);
            uint16_t w = convert_wire(rvalue_of(iv), &iv.type, &type, line);
            store_at(stack_addr(off), &type, 0, w);
            if (type.is_member_ptr && cd->init->kind == CE_UN &&
                cd->init->op == TOP_AMP && cd->init->a->kind == CE_SCOPE_IDENT) {
                int64_t mpv = 0;
                CppType mpt;
                if (try_member_ptr_value(cd->init->a, &mpv, &mpt)) {
                    v->mp_const_known = true;
                    v->mp_const = mpv;
                }
            }
        }
    }
}

static void lower_stmt(CppStmt *s) {
    if (!s) return;
    switch (s->kind) {
    case CS_EMPTY:
        return;
    case CS_BLOCK:
        scope_push();
        for (int i = 0; i < s->nbody; i++) lower_stmt(s->body[i]);
        scope_pop();
        return;
    case CS_DECL:
        for (int i = 0; i < s->ndecls; i++) lower_one_decl(&s->decls[i], s->line);
        return;
    case CS_EXPR:
        (void)lower_expr(s->expr);
        return;
    case CS_IF: {
        uint32_t else_label = cf_new_label(s->line);
        uint32_t end_label = cf_new_label(s->line);
        if (s->s3) lower_stmt(s->s3);
        CppValue cond = lower_expr(s->expr);
        uint16_t tw = truth_wire(cond, s->line);
        node(OP_BRZ, 0, 0, tw, WIRE_NONE, (int32_t)else_label);
        lower_stmt(s->s1);
        emit_jump(end_label);
        emit_label(else_label);
        if (s->s2) lower_stmt(s->s2);
        emit_label(end_label);
        return;
    }
    case CS_WHILE: {
        uint32_t loop_label = cf_new_label(s->line);
        uint32_t end_label = cf_new_label(s->line);
        emit_label(loop_label);
        if (s->s3) lower_stmt(s->s3);
        CppValue cond = lower_expr(s->expr);
        uint16_t tw = truth_wire(cond, s->line);
        node(OP_BRZ, 0, 0, tw, WIRE_NONE, (int32_t)end_label);
        if (nbreak_stack >= 64) cpp_die(s->line, "loop nesting too deep");
        break_labels[nbreak_stack] = end_label;
        break_floors[nbreak_stack++] = nvars;
        continue_labels[ncontinue_stack] = loop_label;
        continue_floors[ncontinue_stack++] = nvars;
        lower_stmt(s->s1);
        nbreak_stack--;
        ncontinue_stack--;
        emit_jump(loop_label);
        emit_label(end_label);
        return;
    }
    case CS_DO: {
        uint32_t body_label = cf_new_label(s->line);
        uint32_t cond_label = cf_new_label(s->line);
        uint32_t end_label = cf_new_label(s->line);
        emit_label(body_label);
        break_labels[nbreak_stack] = end_label;
        break_floors[nbreak_stack++] = nvars;
        continue_labels[ncontinue_stack] = cond_label;
        continue_floors[ncontinue_stack++] = nvars;
        lower_stmt(s->s1);
        nbreak_stack--;
        ncontinue_stack--;
        emit_label(cond_label);
        CppValue cond = lower_expr(s->expr);
        uint16_t tw = truth_wire(cond, s->line);
        node(OP_BRNZ, 0, 0, tw, WIRE_NONE, (int32_t)body_label);
        emit_label(end_label);
        return;
    }
    case CS_FOR: {
        if (s->is_range_for) {
            CppValue cv;
            int ck = s->expr2 ? s->expr2->kind : CE_INT;
            if (ck == CE_IDENT || ck == CE_SCOPE_IDENT || ck == CE_INDEX ||
                ck == CE_MEMBER || (ck == CE_UN && s->expr2->op == TOP_STAR))
                cv = lower_lvalue(s->expr2);
            else
                cv = lower_expr(s->expr2);
            CppType elem;
            uint16_t beginw, endw;
            uint16_t caddr = cv.lvalue ? cv.addr : cv.wire;
            if (type_is_vector(&cv.type) || type_is_seq(&cv.type) ||
                (cv.type.struct_id >= 0 &&
                 TU->structs[cv.type.struct_id].is_initializer_list)) {
                cur_core_uses_vector = true;
                elem = TU->structs[cv.type.struct_id].vec_elem;
                beginw = vec_load_data(caddr, &elem);
                endw = node(OP_ADD, FLAG_PURE, 0, beginw,
                            scale_index(vec_load_size(caddr), cpp_type_size(&elem)), 0);
            } else if (cv.type.struct_id >= 0 && TU->structs[cv.type.struct_id].is_array &&
                       cv.type.ptr == 0) {
                resolve_array_struct_dims(cv.type.struct_id, s->line, true);
                elem = TU->structs[cv.type.struct_id].vec_elem;
                beginw = caddr;
                endw = node(OP_ADD, FLAG_PURE, 0, beginw,
                            const_int((int64_t)cpp_type_size(&cv.type)), 0);
            } else if (cv.type.ndims > 0) {
                elem = elem_type(&cv.type);
                beginw = caddr;
                endw = node(OP_ADD, FLAG_PURE, 0, beginw,
                            const_int((int64_t)cpp_type_size(&cv.type)), 0);
            } else {
                cpp_die(s->line, "range-for over this container is not supported yet");
                elem = cpp_type_scalar(TY_I64);
                beginw = endw = WIRE_NONE;
            }
            scope_push();
            CppDeclarator *cd = &s->decls[0];
            CppType vt = elem;
            vt.is_ref = cd->type.is_ref;
            vt.is_const = cd->type.is_const;
            vt.ndims = 0;
            vt.ptr = elem.ptr;
            uint32_t varoff = vt.is_ref ? stack_alloc(8, 8)
                                        : stack_alloc(cpp_type_size(&vt) ? cpp_type_size(&vt) : 8,
                                                      cpp_type_align(&elem));
            CppVar *var = var_push(cd->name, vt);
            var->off = varoff;
            uint32_t curoff = stack_alloc(8, 8);
            CppType pt = vec_data_type(&elem);
            store_at(stack_addr(curoff), &pt, 0, beginw);
            uint32_t loop_label = cf_new_label(s->line);
            uint32_t adv_label = cf_new_label(s->line);
            uint32_t end_label = cf_new_label(s->line);
            emit_label(loop_label);
            uint16_t cur = load_at(stack_addr(curoff), &pt, 0);
            uint16_t ne = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, cur, endw, 0);
            node(OP_BRZ, 0, 0, ne, WIRE_NONE, (int32_t)end_label);
            if (vt.is_ref) {
                store_at(stack_addr(varoff), &pt, 0, cur);
            } else {
                uint16_t ev = load_at(cur, &elem, 0);
                store_at(stack_addr(varoff), &vt, 0,
                         convert_wire(ev, &elem, &vt, s->line));
            }
            break_labels[nbreak_stack] = end_label;
            break_floors[nbreak_stack++] = nvars - 1;
            continue_labels[ncontinue_stack] = adv_label;
            continue_floors[ncontinue_stack++] = nvars - 1;
            lower_stmt(s->s1);
            nbreak_stack--;
            ncontinue_stack--;
            emit_label(adv_label);
            uint16_t cur2 = load_at(stack_addr(curoff), &pt, 0);
            uint16_t ncur = node(OP_ADD, FLAG_PURE, 0, cur2,
                                 const_int((int64_t)cpp_type_size(&elem)), 0);
            store_at(stack_addr(curoff), &pt, 0, ncur);
            emit_jump(loop_label);
            emit_label(end_label);
            scope_pop();
            return;
        }
        scope_push();
        if (s->s3) lower_stmt(s->s3);
        else if (s->expr2) (void)lower_expr(s->expr2);
        uint32_t loop_label = cf_new_label(s->line);
        uint32_t step_label = cf_new_label(s->line);
        uint32_t end_label = cf_new_label(s->line);
        emit_label(loop_label);
        if (s->expr) {
            CppValue cond = lower_expr(s->expr);
            uint16_t tw = truth_wire(cond, s->line);
            node(OP_BRZ, 0, 0, tw, WIRE_NONE, (int32_t)end_label);
        }
        break_labels[nbreak_stack] = end_label;
        break_floors[nbreak_stack++] = nvars;
        continue_labels[ncontinue_stack] = step_label;
        continue_floors[ncontinue_stack++] = nvars;
        lower_stmt(s->s1);
        nbreak_stack--;
        ncontinue_stack--;
        emit_label(step_label);
        if (s->s2) (void)lower_expr(s->s2->expr);
        emit_jump(loop_label);
        emit_label(end_label);
        scope_pop();
        return;
    }
    case CS_SWITCH: {
        if (!s->s1 || s->s1->kind != CS_BLOCK)
            cpp_die(s->line, "switch body must be a block");
        if (s->s3) lower_stmt(s->s3);
        CppValue val = lower_expr(s->expr);
        if (val.type.struct_id >= 0 && val.type.ptr == 0 && val.type.ndims == 0) {
            CppType i64z9 = cpp_type_scalar(TY_I64);
            CppFunction *cfn9 = find_conversion_fn(val.type.struct_id, &i64z9, 0);
            if (cfn9) {
                uint16_t w9 = call_method_fn(cfn9, val.lvalue ? val.addr : val.wire, NULL, 0, s->line);
                CppType rt9 = cfn9->ret;
                bool was_ref9 = rt9.is_ref != 0;
                rt9.is_ref = 0;
                rt9.ref_kind = 0;
                if (was_ref9) w9 = load_at(w9, &rt9, 0);
                val = make_value(w9, rt9);
            }
        }
        uint16_t vw = rvalue_of(val);
        CppType vt = decay_type(&val.type);
        uint16_t slot = alloc_slot(&vt);
        node(OP_FFLOP_WR, 0, 0, vw, WIRE_NONE, (int32_t)slot);
        uint32_t end_label = cf_new_label(s->line);
        /* assign labels to direct-child cases */
        uint32_t case_labels[256];
        int ncase_children = s->s1->nbody;
        if (ncase_children > 256) cpp_die(s->line, "switch body too large");
        memset(case_labels, 0, sizeof(case_labels));
        uint32_t default_label = 0;
        for (int i = 0; i < ncase_children; i++) {
            CppStmt *child = s->s1->body[i];
            if (child->kind != CS_CASE) continue;
            case_labels[i] = cf_new_label(child->line);
            if (child->case_is_default) default_label = case_labels[i];
        }
        uint16_t tmp = node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, (int32_t)slot);
        for (int i = 0; i < ncase_children; i++) {
            CppStmt *child = s->s1->body[i];
            if (child->kind != CS_CASE || child->case_is_default) continue;
            int64_t cvv = child->case_value;
            if (child->expr && !const_eval_local(child->expr, &cvv))
                cpp_die(child->line, "'case' value is not constant");
            uint16_t cmp = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, tmp,
                                const_int(cvv), 0);
            node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, (int32_t)case_labels[i]);
        }
        emit_jump(default_label ? default_label : end_label);
        break_labels[nbreak_stack++] = end_label;
        scope_push();
        for (int i = 0; i < ncase_children; i++) {
            CppStmt *child = s->s1->body[i];
            if (child->kind == CS_CASE) {
                emit_label(case_labels[i]);
                continue;
            }
            lower_stmt(child);
        }
        scope_pop();
        nbreak_stack--;
        emit_label(end_label);
        return;
    }
    case CS_CASE:
        cpp_die(s->line, "'case'/'default' outside a switch body");
        return;
    case CS_BREAK:
        if (nbreak_stack <= 0) cpp_die(s->line, "'break' outside a loop or switch");
        emit_dtors_from(break_floors[nbreak_stack - 1], s->line);
        emit_jump(break_labels[nbreak_stack - 1]);
        return;
    case CS_CONTINUE:
        if (ncontinue_stack <= 0) cpp_die(s->line, "'continue' outside a loop");
        emit_dtors_from(continue_floors[ncontinue_stack - 1], s->line);
        emit_jump(continue_labels[ncontinue_stack - 1]);
        return;
    case CS_RETURN: {
        if (cur_ret_is_ref) {
            if (!s->expr) cpp_die(s->line, "reference-returning function must return a value");
            int k = s->expr->kind;
            bool lvalue_cap = k == CE_IDENT || k == CE_SCOPE_IDENT ||
                              k == CE_INDEX || k == CE_MEMBER || k == CE_TERN ||
                              (k == CE_UN && s->expr->op == TOP_STAR) ||
                              (k == CE_CAST && s->expr->type.is_ref);
            uint16_t raddr;
            if (lvalue_cap) {
                CppValue lv = lower_lvalue(s->expr);
                raddr = lv.addr;
            } else {
                /* prvalue bound to the returned reference: materialize */
                CppValue v = lower_expr(s->expr);
                if (v.lvalue) {
                    raddr = v.addr;
                } else if (v.type.is_ref) {
                    raddr = v.wire;
                } else {
                    CppType et = cur_ret;
                    et.is_ref = 0;
                    et.ref_kind = 0;
                    uint32_t sz = cpp_type_size(&et);
                    uint32_t off = stack_alloc(sz ? sz : 8, cpp_type_align(&et));
                    raddr = stack_addr(off);
                    if (et.struct_id >= 0 && et.ptr == 0 && et.ndims == 0)
                        node(OP_MEM_BLOCK, 0, 0, raddr, v.wire, (int32_t)(sz ? sz : 8));
                    else
                        store_at(raddr, &et, 0,
                                 convert_wire(rvalue_of(v), &v.type, &et, s->line));
                }
            }
            emit_return_dtors(s->line);
            node(OP_RET, 0, 0, raddr, WIRE_NONE, 0);
            return;
        }
        bool ret_void = cur_ret.base == TY_VOID && cur_ret.ptr == 0;
        if (!s->expr) {
            emit_return_dtors(s->line);
            if (ret_void)
                node(OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, 0);
            else
                node(OP_RET, 0, 0, const_int(0), WIRE_NONE, 0);
            return;
        }
        if (cur_has_out) {
            CppVar *ov = var_lookup_exact("__cf_ret_out");
            CppValue v = lower_expr(s->expr);
            uint16_t src = v.lvalue ? v.addr : v.wire;
            CppType ot = cpp_type_scalar(TY_VOID);
            ot.ptr = 1;
            uint16_t dest = load_at(stack_addr(ov->off), &ot, 0);
            node(OP_MEM_BLOCK, 0, 0, dest, src, (int32_t)cpp_type_size(&cur_ret));
            /* returning a local by name transfers ownership: zero its
             * nested smart pointers so their destructors (run by
             * emit_return_dtors below) do not free the returned copy */
            {
                CppExpr *root9 = s->expr;
                if (root9->kind == CE_CALL && sp_rhs_is_move(root9) && root9->nargs == 1)
                    root9 = root9->args[0];
                while (root9->kind == CE_MEMBER) root9 = root9->a;
                if (root9->kind == CE_IDENT || root9->kind == CE_SCOPE_IDENT) {
                    CppVar *lv9 = var_lookup_scoped(root9->name);
                    if (lv9 && !lv9->is_global) {
                        if (type_is_function_builtin(&cur_ret) ||
                            type_is_packaged_task_t(&cur_ret)) {
                            CppType u64z9 = cpp_type_scalar(TY_U64);
                            store_at(add_off(src, 16), &u64z9, 0, const_int(0));
                            if (type_is_packaged_task_t(&cur_ret))
                                deep_smart_zero(&cur_ret, src, 0);
                        } else {
                            deep_smart_zero(&cur_ret, src, 0);
                        }
                    }
                }
            }
            emit_return_dtors(s->line);
            node(OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, 0);
            return;
        }
        CppValue v = lower_expr(s->expr);
        if (ret_void) {
            emit_return_dtors(s->line);
            node(OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, 0);
            return;
        }
        {
            uint16_t w = convert_wire(rvalue_of(v), &v.type, &cur_ret, s->line);
            emit_return_dtors(s->line);
            /* RET must carry the return wire's FP class: PnR pins an
             * FFLOP_RD return operand to the flop's home register, so the
             * emitter needs FLAG_FLOAT to move it into the ABI return
             * register (mirrors the C frontend's type_wire_flags RET). */
            uint8_t rfl = type_is_float(&cur_ret)
                ? (uint8_t)(FLAG_FLOAT | (cur_ret.base == TY_F32 ? FLAG_F32 : 0u))
                : 0;
            node(OP_RET, rfl, 0, w, WIRE_NONE, 0);
            return;
        }
    }
    case CS_STATIC_ASSERT: {
        int64_t v;
        if (s->expr && cpp_const_eval_expr(s->expr, &v) && !v)
            cpp_die(s->line, "static_assert failed: %s", s->label[0] ? s->label : "(no message)");
        return;
    }
    case CS_THROW:
        (void)emit_throw(s->expr, s->line);
        return;
    case CS_TRY: {
        int frame_base = stack_alloc(EXC_FRAME_SZ, 16);
        int buf_off = frame_base;
        int tag_off = frame_base + EXC_TAG_OFF;
        int payload_off = frame_base + EXC_PAYLOAD_OFF;
        CppType i64t = cpp_type_scalar(TY_U64);
        /* link this frame into the runtime chain */
        uint16_t frame_addr = stack_addr(frame_base);
        store_at(add_off(frame_addr, EXC_PREV_OFF), &i64t, 0, exc_load_head());
        store_at(add_off(frame_addr, EXC_TAG_OFF), &i64t, 0, const_int(0));
        exc_store_head(frame_addr);
        uint32_t catch_lbl = cf_new_label(s->line);
        uint32_t end_lbl = cf_new_label(s->line);
        {
            uint16_t aws[1] = {stack_addr(buf_off)};
            CppType ats[1] = {cpp_type_scalar(TY_VOID)};
            ats[0].ptr = 1;
            uint16_t sv = emit_extern_call("setjmp", aws, ats, 1, s->line);
            uint16_t iscaught = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, sv, const_int(0), 0);
            node(OP_BRNZ, 0, 0, iscaught, WIRE_NONE, (int32_t)catch_lbl);
        }
        lower_stmt(s->s1);
        /* normal exit: unlink this frame */
        {
            CppType pt = cpp_type_scalar(TY_VOID);
            pt.ptr = 1;
            uint16_t prev = load_at(add_off(frame_addr, EXC_PREV_OFF), &pt, 0);
            exc_store_head(prev);
        }
        emit_jump(end_lbl);
        emit_label(catch_lbl);
        uint16_t tagw = load_at(stack_addr(tag_off), &i64t, 0);
        int nhandlers = s->nbody;
        uint32_t handler_lbls[32];
        for (int i = 0; i < nhandlers; i++) handler_lbls[i] = cf_new_label(s->line);
        for (int i = 0; i < nhandlers; i++) {
            CppStmt *h = s->body[i];
            uint16_t mw = emit_catch_match(tagw, h, s->line);
            node(OP_BRNZ, 0, 0, mw, WIRE_NONE, (int32_t)handler_lbls[i]);
        }
        /* unmatched: propagate to the enclosing frame, or terminate */
        {
            CppType pt = cpp_type_scalar(TY_VOID);
            pt.ptr = 1;
            uint16_t prev = load_at(add_off(frame_addr, EXC_PREV_OFF), &pt, 0);
            uint16_t isnull = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, prev,
                                   const_int(0), 0);
            uint32_t done = cf_new_label(s->line);
            node(OP_BRNZ, 0, 0, isnull, WIRE_NONE, (int32_t)done);
            exc_longjmp_to(prev, s->line);
            emit_label(done);
            exc_terminate(s->line);
        }
        for (int i = 0; i < nhandlers; i++) {
            CppStmt *h = s->body[i];
            emit_label(handler_lbls[i]);
            /* during the handler, throws go to the enclosing frame;
             * save/restore the rethrow origin around the body */
            struct { int tag_off; int payload_off; int var_floor; bool active; } saved_origin;
            memcpy(&saved_origin, &cur_exc_origin, sizeof(saved_origin));
            {
                CppType pt = cpp_type_scalar(TY_VOID);
                pt.ptr = 1;
                uint16_t prev = load_at(add_off(frame_addr, EXC_PREV_OFF), &pt, 0);
                exc_store_head(prev);
            }
            cur_exc_origin.tag_off = tag_off;
            cur_exc_origin.payload_off = payload_off;
            cur_exc_origin.var_floor = nvars;
            cur_exc_origin.active = true;
            scope_push();
            if (h->ndecls > 0 && h->decls[0].name[0]) {
                CppDeclarator *cd = &h->decls[0];
                uint32_t sz = cpp_type_size(&cd->type);
                if (sz == 0) sz = 8;
                uint32_t poff = stack_alloc(sz, cpp_type_align(&cd->type));
                CppVar *pv = var_push(cd->name, cd->type);
                pv->off = poff;
                if (cd->type.is_ref) {
                    CppType pt = cd->type;
                    pt.is_ref = 0;
                    pt.ref_kind = 0;
                    pt.ptr++;
                    CppType slot_t = pt;
                    if (cd->type.ndims > 0 || cd->type.ptr > 0) slot_t = pt;
                    store_at(stack_addr(poff), &slot_t, 0, stack_addr(payload_off));
                } else if (cd->type.struct_id >= 0 && cd->type.ptr == 0 && cd->type.ndims == 0) {
                    uint32_t csz = sz < 512 ? sz : 512;
                    node(OP_MEM_BLOCK, 0, 0, stack_addr(poff), stack_addr(payload_off),
                         (int32_t)csz);
                } else {
                    uint16_t lv = load_at(stack_addr(payload_off), &cd->type, 0);
                    store_at(stack_addr(poff), &cd->type, 0, lv);
                }
            }
            lower_stmt(h->s1);
            scope_pop();
            memcpy(&cur_exc_origin, &saved_origin, sizeof(saved_origin));
            emit_jump(end_lbl);
        }
        emit_label(end_lbl);
        return;
    }
    case CS_CATCH:
        cpp_die(s->line, "'catch' outside a 'try' statement");
        return;
    case CS_USING: {
        /* using_qname holds comma-separated targets for grouped
         * using-declarations (using A::x, A::y;) */
        char qbuf[256];
        snprintf(qbuf, sizeof(qbuf), "%s", s->using_qname);
        for (char *ent = qbuf; ent; ) {
            char *comma = strchr(ent, ',');
            if (comma) *comma = '\0';
            if (nactive_usings < 64) {
                ActiveUsing *au = &active_usings[nactive_usings++];
                au->is_namespace = s->using_is_namespace;
                au->target_ns = cpp_ns_resolve(TU, ent, cur_fn_ns);
                snprintf(au->qname, sizeof(au->qname), "%s", ent);
                if (!s->using_is_namespace && au->target_ns >= 0) {
                    /* canonicalize a using-declaration target when it
                     * resolves fully as a namespace path plus a final
                     * symbol segment */
                    const char *last = ent;
                    for (const char *q = last; *q; q++)
                        if (q[0] == ':' && q[1] == ':') last = q + 2;
                    if (last != ent) {
                        char prefix[sizeof(au->qname)];
                        CfStr scope = cf_str_between(ent, last - 2);
                        cf_str_terminate(prefix, cf_str_clip(scope, sizeof(prefix) - 1));
                        int pns = cpp_ns_resolve(TU, prefix, cur_fn_ns);
                        if (pns >= 0) cpp_ns_name(TU, pns, last, au->qname, sizeof(au->qname));
                    }
                }
            }
            ent = comma ? comma + 1 : NULL;
        }
        return;
    }
    case CS_LABEL: {
        for (int i = 0; i < fn_nlabels; i++)
            if (!strcmp(fn_label_names[i], s->label)) {
                emit_label(fn_label_ids[i]);
                return;
            }
        cpp_die(s->line, "internal: label '%s' was not registered", s->label);
        return;
    }
    case CS_GOTO: {
        for (int i = 0; i < fn_nlabels; i++)
            if (!strcmp(fn_label_names[i], s->label)) {
                emit_jump(fn_label_ids[i]);
                return;
            }
        cpp_die(s->line, "goto to unknown label '%s'", s->label);
        return;
    }
    default:
        cpp_die(s->line, "unsupported statement");
    }
}

/* ---- TU lowering ---- */
static void push_global_vars(void) {
    for (int i = 0; i < TU->nglobal; i++) {
        CppGlobal *g = &TU->globals[i];
        if (g->var_tmpl >= 0) continue; /* variable-template storage is
                                           reached via instantiation */
        if (g->init && g->init->kind == CE_TRAITVAL)
            continue; /* deferred trait value: cloned at read time */
        char full[384];
        cpp_qualify(full, sizeof(full), g->ns, g->name);
        CppVar *v = var_push(full, g->type);
        v->is_global = true;
        v->goff = g->off;
        int64_t cv;
        if (g->init && g->type.ptr == 0 && g->type.ndims == 0 && g->type.struct_id < 0 &&
            cpp_const_eval_expr(g->init, &cv)) {
            v->const_known = true;
            v->const_value = cv;
        }
    }
}

static bool core_lowered_once[MAX_CORES];

/* Plain-auto return deduction must happen before core registration:
 * the hidden out-parameter for struct returns is baked into the core
 * signature (num_params/param_types) at registration, which runs
 * before lower_function. Probe with dummy parameter vars (types only)
 * and restore all caller lowering state afterwards. */
static void deduce_plain_auto_ret(CppFunction *fn) {
    bool plain9 = fn->ret.is_auto && !fn->ret.is_decltype_auto && !fn->ret.dt_expr;
    bool declauto9 = fn->ret.is_decltype_auto && !fn->ret.dt_expr;
    if ((!plain9 && !declauto9) || fn->is_tpl_prototype)
        return;
    if (!strcmp(fn->name, "main") && fn->ns[0] == '\0') return;
    CppExpr *rex = lambda_first_return_expr(fn->body);
    if (!rex) {
        fn->ret = cpp_type_scalar(TY_VOID);
        return;
    }
    int saved_nvars = nvars;
    int saved_ns = cur_fn_ns;
    int saved_this = cur_this_struct;
    CppFunction *saved_fn = cur_fn;
    bool pushed_globals = false;
    if (nvars == 0) {
        push_global_vars();
        pushed_globals = true;
    }
    cur_fn_ns = fn->ns_id;
    cur_this_struct = fn->this_struct;
    cur_fn = fn;
    for (int i = 0; i < fn->nparams; i++) {
        if (!fn->params[i].name[0]) continue;
        CppVar *dv = var_push(fn->params[i].name, fn->params[i].type);
        dv->off = 0; /* probe only: no frame slot needed */
    }
    {
        int saved_noemit7 = noemit;
        noemit++;
        CppValue pv = lower_expr(rex);
        noemit = saved_noemit7;
        if (plain9) {
            fn->ret = narrow_literal_type(lambda_strip_ref_type(pv.type), rex);
        } else {
            CppType rt9 = narrow_literal_type(pv.type, rex);
            bool lval9 = pv.lvalue;
            if (!lval9) {
                switch (rex->kind) {
                case CE_IDENT: case CE_SCOPE_IDENT: case CE_MEMBER:
                case CE_INDEX: case CE_THIS:
                    lval9 = true;
                    break;
                case CE_UN:
                    if (rex->op == TOP_STAR) lval9 = true;
                    break;
                case CE_CALL:
                    if (pv.type.is_ref) lval9 = true;
                    break;
                default:
                    break;
                }
            }
            if (lval9 && !rt9.is_ref) { rt9.is_ref = 1; rt9.ref_kind = 1; }
            fn->ret = rt9;
        }
    }
    (void)pushed_globals;
    nvars = saved_nvars;
    cur_fn_ns = saved_ns;
    cur_this_struct = saved_this;
    cur_fn = saved_fn;
}

static void register_function_core(CppFunction *fn) {
    if (fn->core >= 0) return;
    deduce_plain_auto_ret(fn);
    /* dedup duplicate instantiations by mangled name: two CppFunction
     * entries for the same instantiation must share one core, or
     * hosted-object output emits duplicate symbols */
    if (!fn->is_tpl_prototype && fn->mangled[0]) {
        for (uint32_t ci = 0; ci < g_cf.core_count; ci++) {
            if (!strcmp(g_cf.cores[ci].name, fn->mangled)) {
                fn->core = (int)ci;
                return;
            }
        }
    }
    if (g_cf.core_count >= MAX_CORES) cpp_die(0, "cpp: too many functions");
    int id = (int)g_cf.core_count++;
    fn->core = id;
    IPCore *c = &g_cf.cores[id];
    cf_reset_core(c);
    snprintf(c->name, sizeof(c->name), "%s", fn->mangled);
    c->is_defined = fn->defined;
    if (fn->is_tpl_prototype ||
        (fn->this_struct >= 0 && TU->structs[fn->this_struct].is_tpl_prototype))
        /* Template prototype: never called concretely (uses go through
         * instantiation clones, which register their own cores).
         * Lowering/emitting the proto body dies on member calls over
         * template parameters, so leave the core undefined (pruned). */
        c->is_defined = 0;
    c->is_variadic = fn->variadic;
    if (ret_by_value_struct(fn))
        c->no_inline = true; /* hidden out-param: see below */
    for (int pi = 0; pi < fn->nparams; pi++)
        if (param_by_value_struct(&fn->params[pi].type))
            c->no_inline = true; /* copy-in MEM_BLOCK from a param flop
                                    miscompiles under the IR inliner */
    if (fn->tpl_template >= 0)
        c->label_addresses = true; /* SROA/PnR arg-wire miscompiles through
                                      template-instantiation call chains */
    if (fn->linkage == 1) c->is_static = true;
    for (int ns = fn->ns_id; ns > 0; ns = TU->namespaces[ns].parent)
        if (TU->namespaces[ns].is_anonymous) c->is_static = true;
    bool is_main = !strcmp(fn->name, "main") && fn->ns[0] == '\0';
    bool is_stream_op = !strcmp(fn->name, "operator<<") || !strcmp(fn->name, "operator>>");
    if (is_stream_op && fn->ret.base == 0xFFFE) {
        fn->ret = cpp_type_scalar(TY_VOID);
        fn->ret.ptr = 1;
    }
    if (fn->ret.base == 0xFFFE)
        cpp_die(0, "cpp: function '%s' uses an unsupported std type (mini-STL types arrive in a later phase)", fn->name);
    if (is_main) {
        if (g_cf.main_core_id >= 0 && g_cf.main_core_id != id)
            cpp_die(0, "cpp: multiple definitions of 'main'");
        g_cf.main_core_id = id;
        c->ret_type = (CType){.base = TY_I32};
    } else if (ret_by_value_struct(fn)) {
        c->ret_type = (CType){.base = TY_VOID, .ptr_depth = 1};
        /* The IR inliner currently miscompiles calls through our hidden
         * out-parameter convention (correct with CF_SKIP_PASS=inline).
         * Keep such cores out-of-line until the inliner handles it. */
        c->no_inline = true;
    } else {
        CppType rt = fn->ret;
        if (rt.is_ref) { rt.is_ref = 0; rt.ptr++; }
        c->ret_type = abi_type(&rt);
    }
    {
        int core_params = fn->nparams + (ret_by_value_struct(fn) && !is_main ? 1 : 0) +
                          (!is_main && fn_has_va_hidden(fn) ? 2 : 0);
        c->num_params = (uint8_t)core_params;
        c->param_offset = cf_reserve_param_types(core_params > 0 ? core_params : 1);
        if (ret_by_value_struct(fn) && !is_main)
            g_cf.param_types[c->param_offset] = (CType){.base = TY_VOID, .ptr_depth = 1};
    }
    for (int i = 0; i < fn->nparams; i++) {
        CppType pt = fn->params[i].type;
        int core_i = i + (ret_by_value_struct(fn) && !is_main ? 1 : 0);
        if (pt.base == 0xFFFE) {
            bool stream_param0 = is_stream_op && i == 0;
            if (!stream_param0)
                cpp_die(0, "cpp: function '%s' uses an unsupported std type (mini-STL types arrive in a later phase)", fn->name);
            pt = cpp_type_scalar(TY_VOID);
            pt.ptr = 1;
            g_cf.param_types[c->param_offset + core_i] = abi_type(&pt);
            continue;
        }
        if (pt.is_ref) { pt.is_ref = 0; pt.ptr++; }
        else if (pt.ndims > 0) { pt.ndims = 0; pt.ptr++; }
        else if (pt.struct_id >= 0 && pt.ptr == 0) {
            pt.ptr = 1; /* by-value structs travel as pointer-to-copy */
        }
        g_cf.param_types[c->param_offset + core_i] = abi_type(&pt);
    }
    if (!is_main && fn_has_va_hidden(fn)) {
        int base_i = fn->nparams + (ret_by_value_struct(fn) ? 1 : 0);
        CppType vpt = cpp_type_scalar(TY_VOID);
        vpt.ptr = 1;
        g_cf.param_types[c->param_offset + base_i] = abi_type(&vpt);
        g_cf.param_types[c->param_offset + base_i + 1] = abi_type(&vpt);
    }
}

static void collect_labels(CppStmt *s) {
    if (!s) return;
    if (s->kind == CS_LABEL && s->label[0] && fn_nlabels < 256) {
        for (int i = 0; i < fn_nlabels; i++)
            if (!strcmp(fn_label_names[i], s->label)) return;
        snprintf(fn_label_names[fn_nlabels], sizeof(fn_label_names[0]), "%s", s->label);
        fn_label_ids[fn_nlabels] = cf_new_label(s->line);
        fn_nlabels++;
        return;
    }
    for (int i = 0; i < s->nbody; i++) collect_labels(s->body[i]);
    collect_labels(s->s1);
    collect_labels(s->s2);
    collect_labels(s->s3);
}

static void lower_function(CppFunction *fn) {
    if (fn->core < 0 || core_lowered_once[fn->core]) return;
    core_lowered_once[fn->core] = true;
    IPCore *c = &g_cf.cores[fn->core];
    core = c;
    bool is_main = !strcmp(fn->name, "main") && fn->ns[0] == '\0';
    cur_ret = is_main ? cpp_type_scalar(TY_I32) : fn->ret;
    cur_this_struct = fn->this_struct;
    cur_fn_tpl_clone = fn->tpl_template >= 0;
    cur_fn = fn;
    cur_fn_is_dtor = fn->is_method && fn->name[0] == '~';
    cur_ret_is_ref = fn->ret.is_ref && !is_main;
    cur_has_out = ret_by_value_struct(fn) && !is_main;
    cur_is_main = is_main;
    (void)cur_is_main;
    cur_core_uses_vector = false;
    cur_fn_ns = fn->ns_id;
    cur_stream_param[0] = '\0';
    if ((!strcmp(fn->name, "operator<<") || !strcmp(fn->name, "operator>>")) &&
        fn->nparams > 0 && fn->params[0].name[0])
        snprintf(cur_stream_param, sizeof(cur_stream_param), "%s", fn->params[0].name);
    nactive_usings = 0;
    for (int u = 0; u < TU->nusing && nactive_usings < 64; u++) {
        if (!ns_in_chain(cur_fn_ns, TU->usings[u].in_ns)) continue;
        ActiveUsing *au = &active_usings[nactive_usings++];
        au->is_namespace = TU->usings[u].is_namespace;
        au->target_ns = TU->usings[u].is_namespace
                            ? cpp_ns_resolve(TU, TU->usings[u].qname, TU->usings[u].in_ns)
                            : -1;
        snprintf(au->qname, sizeof(au->qname), "%s", TU->usings[u].qname);
    }
    c->start_node = g_cf.node_count;
    nvars = 0;
    const_obj_reset();
    nscopes = 0;
    nbreak_stack = 0;
    ncontinue_stack = 0;
    push_global_vars();
    cur_local_base = nvars;
    fn_nlabels = 0;
    collect_labels(fn->body);
    scope_push();
    /* resolve decltype parameter/return types (globals in scope now) */
    for (int i = 0; i < fn->nparams; i++)
        fn->params[i].type = resolve_decltype_type(fn->params[i].type, NULL, 0);
    int saved_nvars_dt = nvars;
    if (fn->ret.dt_expr || fn->ret.is_decltype_auto) {
        /* dummy param vars so return-type probes can see parameters */
        for (int i = 0; i < fn->nparams; i++) {
            if (!fn->params[i].name[0]) continue;
            CppVar *dv = var_push(fn->params[i].name, fn->params[i].type);
            dv->off = stack_alloc(8, 8);
        }
    }
    if ((fn->ret.dt_expr || fn->ret.is_decltype_auto) && !is_main) {
        CppType resolved;
        if (fn->ret.is_decltype_auto && !fn->ret.dt_expr) {
            /* deduce from the first return statement, if any */
            resolved = cpp_type_scalar(TY_VOID);
            CppExpr *rex = NULL;
            {
                /* small recursive search via a stack-free walk */
                CppStmt *stack2[128];
                int sp = 0;
                if (fn->body) stack2[sp++] = fn->body;
                while (sp > 0 && !rex) {
                    CppStmt *cs = stack2[--sp];
                    if (cs->kind == CS_RETURN && cs->expr) { rex = cs->expr; break; }
                    for (int bi = 0; bi < cs->nbody && sp < 128; bi++) stack2[sp++] = cs->body[bi];
                    if (sp < 128 && cs->s1) stack2[sp++] = cs->s1;
                    if (sp < 128 && cs->s2) stack2[sp++] = cs->s2;
                    if (sp < 128 && cs->s3) stack2[sp++] = cs->s3;
                }
            }
            if (rex) {
                int saved_noemit6 = noemit;
                noemit++;
                CppValue pv = lower_expr(rex);
                noemit = saved_noemit6;
                resolved = narrow_literal_type(pv.type, rex);
                if (pv.lvalue) { resolved.is_ref = 1; resolved.ref_kind = 1; }
            }
        } else {
            resolved = resolve_decltype_type(fn->ret, NULL, 0);
        }
        fn->ret = resolved;
        cur_ret = resolved;
        cur_has_out = ret_by_value_struct(fn);
        if (cur_has_out) {
            c->ret_type = (CType){.base = TY_VOID, .ptr_depth = 1};
            c->no_inline = true;
        } else {
            CppType rt = resolved;
            if (rt.is_ref) { rt.is_ref = 0; rt.ptr++; }
            c->ret_type = abi_type(&rt);
        }
    }
    nvars = saved_nvars_dt;
    /* parameter flops first: slot index == core parameter index
     * (hidden return slot, when present, is core parameter 0) */
    if (cur_has_out) {
        CppType out_t = cpp_type_scalar(TY_VOID);
        out_t.ptr = 1;
        uint16_t out_slot = alloc_slot(&out_t);
        uint16_t ow = node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, (int32_t)out_slot);
        uint32_t ooff = stack_alloc(8, 8);
        CppVar *ov = var_push("__cf_ret_out", out_t);
        ov->off = ooff;
        store_at(stack_addr(ooff), &out_t, 0, ow);
    }
    uint16_t param_slots[CPP_MAX_PARAMS];
    for (int i = 0; i < fn->nparams; i++) {
        CppType pt = fn->params[i].type;
        CppType slot_type = pt;
        if (pt.is_ref || pt.ndims > 0) {
            slot_type = cpp_type_scalar(TY_I64);
            slot_type.ptr = 1;
        }
        param_slots[i] = alloc_slot(&slot_type);
    }
    for (int i = 0; i < fn->nparams; i++) {
        CppParam *p = &fn->params[i];
        if (!p->name[0]) continue;
        uint8_t fl = FLAG_PURE | (type_is_float(&p->type) ? FLAG_FLOAT : 0) |
                     (type_is_float(&p->type) && p->type.base == TY_F32 ? FLAG_F32 : 0);
        uint16_t w = node(OP_FFLOP_RD, fl, 0, WIRE_NONE, WIRE_NONE, (int32_t)param_slots[i]);
        CppType vt = resolve_decltype_type(p->type, NULL, 0);
        p->type = vt;
        uint32_t sz;
        uint32_t off;
        if (vt.is_ref) {
            sz = cf_ptr_size();
            off = stack_alloc(sz, 8);
            CppVar *v = var_push(p->name, vt);
            v->off = off;
            CppType pt = vt;
            pt.is_ref = 0;
            pt.ptr++;
            store_at(stack_addr(off), &pt, 0, w);
        } else if (vt.ndims > 0) {
            CppType dt = decay_type(&vt);
            sz = cf_ptr_size();
            off = stack_alloc(sz, 8);
            CppVar *v = var_push(p->name, dt);
            v->off = off;
            store_at(stack_addr(off), &dt, 0, w);
        } else if (param_by_value_struct(&vt)) {
            /* incoming wire is a pointer to the caller's copy: copy in */
            sz = cpp_type_size(&vt);
            off = stack_alloc(sz, cpp_type_align(&vt));
            CppVar *v = var_push(p->name, vt);
            v->off = off;
            node(OP_MEM_BLOCK, 0, 0, stack_addr(off), w, (int32_t)sz);
        } else {
            sz = cpp_type_size(&vt);
            if (sz == 0) sz = 8;
            off = stack_alloc(sz, cpp_type_align(&vt));
            /* convert from the incoming flop (I64/float) to the param type */
            CppType incoming = cpp_type_scalar(p->type.base == TY_F32 || p->type.base == TY_F64
                                                   ? p->type.base : TY_I64);
            if (vt.ptr > 0) incoming.ptr = vt.ptr;
            w = convert_wire(w, &incoming, &vt, 0);
            CppVar *v = var_push(p->name, vt);
            v->off = off;
            store_at(stack_addr(off), &vt, 0, w);
        }
    }
    if (fn->is_lambda_op && fn->lam_caps) {
        /* reference captures: bind local ref vars to the stored pointers
         * (copy captures resolve through the this-field path instead) */
        CppVar *tvv = var_lookup("this");
        if (tvv) {
            uint16_t tbase = load_at(stack_addr(tvv->off), &tvv->type, 0);
            /* shadow `this` with the captured enclosing-object pointer */
            for (int i = 0; i < TU->structs[fn->this_struct].nfields; i++) {
                CppField *tf2 = &TU->structs[fn->this_struct].fields[i];
                if (strcmp(tf2->name, "__this")) continue;
                uint16_t pv3 = tf2->type.ptr > 0
                                   ? load_at(add_off(tbase, (int32_t)tf2->offset), &tf2->type, 0)
                                   : add_off(tbase, (int32_t)tf2->offset);
                uint32_t slot3 = stack_alloc(8, 8);
                CppVar *sv = var_push("this", tf2->type);
                sv->off = slot3;
                store_at(stack_addr(slot3), &tf2->type, 0, pv3);
                break;
            }
            for (int c = 0; c < fn->nlam_caps; c++) {
                CppLambdaCapture *cap = &fn->lam_caps[c];
                if (cap->mode != 1) continue;
                CppField *f = NULL;
                for (int i = 0; i < TU->structs[fn->this_struct].nfields; i++)
                    if (!strcmp(TU->structs[fn->this_struct].fields[i].name, cap->name))
                        f = &TU->structs[fn->this_struct].fields[i];
                if (!f) continue;
                uint16_t pval = load_at(add_off(tbase, (int32_t)f->offset), &f->type, 0);
                CppType rt = f->type;
                rt.ptr--;
                rt.is_ref = 1;
                rt.ref_kind = 1;
                uint32_t slot = stack_alloc(8, 8);
                CppVar *v = var_push(cap->name, rt);
                v->off = slot;
                CppType pt2 = rt;
                pt2.is_ref = 0;
                pt2.ptr++;
                store_at(stack_addr(slot), &pt2, 0, pval);
            }
        }
    }
    if (fn->ret.is_auto && !fn->ret.is_decltype_auto && !fn->ret.dt_expr && !is_main) {
        /* plain auto return: deduce from the first return statement */
        CppExpr *rex = lambda_first_return_expr(fn->body);
        CppType resolved = cpp_type_scalar(TY_VOID);
        if (rex) {
            int saved_noemit7 = noemit;
            noemit++;
            CppValue pv = lower_expr(rex);
            noemit = saved_noemit7;
            resolved = narrow_literal_type(lambda_strip_ref_type(pv.type), rex);
        }
        fn->ret = resolved;
        cur_ret = resolved;
        if (ret_by_value_struct(fn)) {
            c->ret_type = (CType){.base = TY_VOID, .ptr_depth = 1};
            c->no_inline = true;
        } else {
            CppType rt = resolved;
            if (rt.is_ref) { rt.is_ref = 0; rt.ptr++; }
            c->ret_type = abi_type(&rt);
        }
    }
    if (fn_has_va_hidden(fn) && !is_main) {
        CppType pt = cpp_type_scalar(TY_VOID);
        pt.ptr = 1;
        const char *va_names[2] = {"__cf_va_gp", "__cf_va_fp"};
        for (int k = 0; k < 2; k++) {
            uint16_t slot = alloc_slot(&pt);
            uint16_t w = node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, (int32_t)slot);
            uint32_t off = stack_alloc(8, 8);
            CppVar *v = var_push(va_names[k], pt);
            v->off = off;
            store_at(stack_addr(off), &pt, 0, w);
        }
    }
    /* constructor member initializers run before the body */
    if (fn->is_ctor && !fn->defaulted) {
        CppVar *tv = var_lookup("this");
        uint16_t taddr = tv ? load_at(stack_addr(tv->off), &tv->type, 0) : WIRE_NONE;
        CppStruct *strct = &TU->structs[fn->this_struct];
        for (int i = 0; i < fn->nctor_inits; i++) {
            CppCtorInit *ci = &fn->ctor_inits[i];
            CppField *field = NULL;
            for (int fi = 0; fi < strct->nfields; fi++)
                if (!strcmp(strct->fields[fi].name, ci->field)) field = &strct->fields[fi];
            if (field) {
                uint16_t dest = add_off(taddr, (int32_t)field->offset);
                bool zero_init9 = (!ci->expr && ci->nargs == 0) ||
                    (ci->expr && ci->expr->kind == CE_INITLIST && ci->expr->nargs == 0);
                if (zero_init9 && !field->type.is_ref) {
                    /* `member()` / `member{}`: value-initialization */
                    if (field->type.struct_id >= 0 && field->type.ptr == 0 &&
                        field->type.ndims == 0) {
                        CppFunction *dctor = find_default_ctor(field->type.struct_id);
                        if (dctor) {
                            (void)call_method_fn(dctor, dest, NULL, 0, 0);
                        } else {
                            emit_default_construct_members(field->type.struct_id, dest, 0, 0);
                        }
                    } else {
                        uint32_t zsz = cpp_type_size(&field->type);
                        if (zsz) zero_fill(dest, zsz, 0);
                    }
                    continue;
                }
                if (field->type.is_ref && (ci->expr || ci->nargs == 1)) {
                    CppExpr *ie9 = ci->expr ? ci->expr : ci->args[0];
                    CppValue lv9 = lower_lvalue(ie9);
                    CppType pt9 = field->type;
                    pt9.is_ref = 0;
                    pt9.ref_kind = 0;
                    pt9.ptr = 1;
                    pt9.ndims = 0;
                    pt9.dims[0] = 0;
                    store_at(dest, &pt9, 0, lv9.addr);
                } else if (ci->expr) {
                    store_init(dest, &field->type, ci->expr, 0);
                } else if (ci->nargs >= 1 && field->type.struct_id >= 0 &&
                           field->type.ptr == 0 && field->type.ndims == 0) {
                    /* member constructed with arguments: call its ctor */
                    CppType at9[32];
                    for (int ai = 0; ai < ci->nargs && ai < 32; ai++) {
                        noemit++;
                        CppValue av9 = lower_expr(ci->args[ai]);
                        noemit--;
                        at9[ai] = av9.type;
                    }
                    CppFunction *ctor = resolve_ctor(field->type.struct_id, at9,
                                                     ci->nargs, ci->args, 0);
                    if (ctor && ctor->is_ctor && (ctor->defined || ctor->defaulted)) {
                        (void)call_method_fn(ctor, dest, ci->args, ci->nargs, 0);
                    } else if (ci->nargs == 1 && type_is_function_or_packaged(&field->type)) {
                        if (type_is_packaged_task_t(&field->type))
                            packaged_construct_into(dest, &field->type, ci->args, 1, 0);
                        else
                            function_construct_into(dest, &field->type, ci->args, 1, 0);
                    } else if (ci->nargs == 1 && type_is_smart_ptr(&field->type) &&
                               at9[0].struct_id >= 0 && type_is_smart_ptr(&at9[0])) {
                        store_init(dest, &field->type, ci->args[0], 0);
                    } else if (ci->nargs == 1 && at9[0].struct_id == field->type.struct_id &&
                               at9[0].ptr == 0) {
                        /* implicit copy construction: byte copy */
                        CppValue av9 = lower_expr(ci->args[0]);
                        uint16_t src9 = av9.lvalue ? av9.addr : av9.wire;
                        node(OP_MEM_BLOCK, 0, 0, dest, src9,
                             (int32_t)cpp_type_size(&field->type));
                        if (sp_rhs_is_move(ci->args[0]))
                            deep_smart_zero(&field->type, src9, 0);
                        else
                            deep_smart_incref(&field->type, dest, 0, 0);
                    } else if (ci->nargs == 1) {
                        store_init(dest, &field->type, ci->args[0], 0);
                    } else {
                        cpp_die(0, "no matching constructor for member '%s'", ci->field);
                    }
                } else if (ci->nargs == 1) {
                    store_init(dest, &field->type, ci->args[0], 0);
                } else if (ci->nargs > 1 && field->type.struct_id >= 0) {
                    CppFunction *ctor = find_method(field->type.struct_id,
                        TU->structs[field->type.struct_id].name, NULL, ci->nargs);
                    if (!ctor || !ctor->is_ctor)
                        cpp_die(0, "no matching constructor for member '%s'", ci->field);
                    (void)call_method_fn(ctor, dest, ci->args, ci->nargs, 0);
                } else {
                    store_init(dest, &field->type, NULL, 0);
                }
                continue;
            }
            /* base-class initializer: the base subobject starts at offset 0
             * in our flattened layout */
            int bid = -1;
            {
                const char *lseg9 = ci->field;
                for (const char *q9 = ci->field; *q9; q9++)
                    if (q9[0] == ':' && q9[1] == ':') lseg9 = q9 + 2;
                for (int bi9 = 0; bi9 < strct->nbases; bi9++) {
                    int bs9 = strct->bases[bi9].struct_id;
                    if (!strcmp(TU->structs[bs9].name, lseg9)) { bid = bs9; break; }
                }
                if (bid < 0) bid = cpp_struct_find(TU, ci->field);
                if (bid < 0 &&
                    (!strcmp(lseg9, "ios") || !strcmp(lseg9, "ios_base"))) {
                    extern int cpp_make_ios_struct_for(void);
                    bid = cpp_make_ios_struct_for();
                }
            }
            if (bid >= 0 && TU->structs[bid].is_ios) {
                if (ci->nargs >= 1) {
                    CppType pt9 = cpp_type_scalar(TY_VOID);
                    pt9.ptr = 1;
                    CppValue av9 = lower_expr(ci->args[0]);
                    store_at(add_off(taddr, 40), &pt9, 0, rvalue_of(av9));
                }
                continue;
            }
            if (bid >= 0) {
                CppFunction *ctor = find_method(bid, TU->structs[bid].name, NULL, ci->nargs);
                if (!ctor || !ctor->is_ctor)
                    cpp_die(0, "no matching base constructor for '%s'", ci->field);
                (void)call_method_fn(ctor, taddr, ci->args, ci->nargs, 0);
                continue;
            }
            cpp_die(0, "constructor initializer '%s' is not a member of '%s'",
                    ci->field, strct->name);
        }
        /* default-construct bases/members absent from the init list */
        if (tv) {
            for (int bi = 0; bi < strct->nbases; bi++) {
                int bs = strct->bases[bi].struct_id;
                bool initd = false;
                for (int ci2 = 0; ci2 < fn->nctor_inits; ci2++)
                    if (!strcmp(fn->ctor_inits[ci2].field, TU->structs[bs].name)) initd = true;
                if (initd) continue;
                uint16_t baddr = add_off(taddr, (int32_t)strct->bases[bi].offset);
                CppFunction *bfn = find_default_ctor(bs);
                if (bfn) {
                    (void)call_method_fn(bfn, baddr, NULL, 0, 0);
                } else {
                    emit_default_construct_members(bs, baddr, 0, 0);
                }
            }
            for (int fi = 0; fi < strct->nfields; fi++) {
                CppField *f = &strct->fields[fi];
                if (f->inherited) continue;
                bool initd = false;
                for (int ci2 = 0; ci2 < fn->nctor_inits; ci2++)
                    if (!strcmp(fn->ctor_inits[ci2].field, f->name)) initd = true;
                if (initd) continue;
                uint16_t faddr = add_off(taddr, (int32_t)f->offset);
                if (f->def_init) {
                    apply_default_init(faddr, &f->type, f->def_init, 0);
                    continue;
                }
                if (f->type.struct_id < 0 || f->type.ptr > 0 || f->type.ndims > 0) continue;
                CppFunction *ffn = find_default_ctor(f->type.struct_id);
                if (ffn) {
                    (void)call_method_fn(ffn, faddr, NULL, 0, 0);
                } else {
                    emit_default_construct_members(f->type.struct_id, faddr, 0, 0);
                }
            }
        }
    }
    if (fn->is_ctor) {
        CppVar *tv3 = var_lookup("this");
        if (tv3) emit_set_vptr(fn->this_struct, load_at(stack_addr(tv3->off), &tv3->type, 0), 0);
    }
    lower_stmt(fn->body);
    /* fallthrough exit: body locals were destroyed by scope_pop, but
     * by-value parameters live in the outer scope and must be destroyed
     * here (explicit returns already do this via emit_return_dtors) */
    emit_dtors_from(cur_local_base, 0);
    emit_dtor_self_chain(0);
    /* fallthrough return */
    if (cur_ret_is_ref) {
        /* reference falls off the end: UB in C++; return zero pointer */
        node(OP_RET, 0, 0, const_int(0), WIRE_NONE, 0);
    } else if (!(cur_ret.base == TY_VOID && cur_ret.ptr == 0)) {
        node(OP_RET, 0, 0, const_int(0), WIRE_NONE, 0);
    } else {
        node(OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, 0);
    }
    c->end_node = g_cf.node_count;
    /* Optimizer interaction bug (const_and_sr + SROA + PnR flop
     * versioning): a loop-carried size slot read after a loop loses its
     * reaching definition under full opt (correct at CF_NO_OPT=1 and
     * with CF_SKIP_PASS=const_and_sr; needs LC+VN interaction in CAS).
     * vec_reserve is branchless to minimize the pattern, but the
     * residual trigger remains, so restrict such cores to local
     * rewrites until the optimizer bug is fixed at its root. */
    if (cur_core_uses_vector) c->label_addresses = true;
    scope_pop();
}

/* Materialize pointer global initializers (vtable slots, INIT_GLOBAL
 * vptr seeds) as runtime stores in a __cf_init_globals core, mirroring
 * the C frontend: the in-process JIT never patches INIT_CORE slots in
 * the data arena, it only runs this core before main. Hosted-object
 * output uses relocations instead. */
static bool is_trivial_default_ctor(CppFunction *fn, int sid, int depth) {
    if (!fn || depth > 4) return false;
    for (int ci = 0; ci < fn->nctor_inits; ci++) {
        CppCtorInit *ci9 = &fn->ctor_inits[ci];
        CppExpr *ie9 = ci9->expr ? ci9->expr : (ci9->nargs == 1 ? ci9->args[0] : NULL);
        if (!ie9) return false;
        int64_t v9;
        if (!cpp_const_eval_expr(ie9, &v9) || v9 != 0) return false;
    }
    if (fn->body) {
        CppStmt *b = fn->body;
        if (b->kind == CS_BLOCK) {
            for (int i = 0; i < b->nbody; i++) {
                CppStmt *st = b->body[i];
                if (st->kind == CS_EMPTY) continue;
                if (st->kind == CS_RETURN && !st->expr) continue;
                return false;
            }
        } else if (b->kind != CS_RETURN && b->kind != CS_EMPTY) {
            return false;
        }
    }
    CppStruct *s = &TU->structs[sid];
    for (int i = 0; i < s->nfields; i++) {
        CppField *f = &s->fields[i];
        if (f->def_init) {
            int64_t v;
            if (!cpp_const_eval_expr(f->def_init, &v) || v != 0) return false;
        }
    }
    for (int i = 0; i < s->nbases; i++) {
        CppFunction *bf = find_default_ctor(s->bases[i].struct_id);
        if (bf && !is_trivial_default_ctor(bf, s->bases[i].struct_id, depth + 1)) return false;
    }
    return true;
}

static void emit_init_globals_core(void) {
    bool preinit = cf_jit_preinit_scalars();
    /* hosted ELF x86-64: register the init core in .init_array so the
     * host runtime runs it before main when dynamic initializers
     * cannot be materialized as data records */
    bool hosted_init_array = false;
    uint32_t dynamic_inits = 0;
    for (uint32_t i = 0; i < g_cf.global_init_count; i++) {
        const GlobalInit *init = &g_cf.global_inits[i];
        if (preinit && init->sym_kind == INIT_VALUE) continue;
        if (!cf_function_gc_init_live(init->data_off)) continue;
        dynamic_inits++;
    }
    /* globals with a defined default constructor (and no initializer,
     * which the store path handles instead) get a construction call */
    bool need_lambda = false;
    for (int i = 0; i < TU->nglobal && !need_lambda; i++)
        if (TU->globals[i].dyn_init)
            need_lambda = true;
    if (need_lambda && (g_cf.cli_flags & CLI_HOSTED_OBJ)) {
        /* hosted objects cannot run the init core; materialize any
         * constant-evaluable dynamic initializers as data records */
        bool all_ok = true;
        for (int i = 0; i < TU->nglobal && all_ok; i++) {
            CppGlobal *g = &TU->globals[i];
            if (!g->dyn_init || !g->init) continue;
            int64_t v;
            uint8_t mk = mem_kind_for(&g->type);
            /* a captureless lambda global is just zero storage */
            if (g->init->kind == CE_LAMBDA && g->type.struct_id >= 0 &&
                g->type.ptr == 0 && g->type.ndims == 0 &&
                TU->structs[g->type.struct_id].nfields == 0 &&
                !strncmp(TU->structs[g->type.struct_id].name, "__cf_lambda_", 12))
                continue;
            bool scalarish = g->type.struct_id < 0 ||
                (g->type.struct_id >= 0 && TU->structs[g->type.struct_id].nfields == 1 &&
                 g->type.ptr == 0 && g->type.ndims == 0);
            if (scalarish && g->init->kind != CE_LAMBDA &&
                cpp_const_eval_expr(g->init, &v)) {
                /* float values need bit-exact records: only integers here;
                 * a defined converting ctor may have side effects a raw
                 * value record would skip (route those to .init_array) */
                bool skip_mat = false;
                if (g->type.struct_id >= 0) {
                    CppType pt9 = probe_expr_type(g->init).type;
                    if (!(pt9.struct_id == g->type.struct_id && pt9.ptr == 0 &&
                          pt9.ndims == 0)) {
                        CppExpr *one9[1] = {g->init};
                        CppFunction *ctor9 = resolve_ctor(g->type.struct_id, &pt9, 1, one9, 0);
                        if (ctor9 && ctor9->defined && !ctor9->defaulted) skip_mat = true;
                    }
                }
                if (type_is_float(&g->type) || skip_mat) all_ok = false;
                else cf_record_global_initializer((GlobalInit){g->off, mk, INIT_VALUE, 0, v, 0});
            } else {
                all_ok = false;
            }
        }
        if (all_ok) need_lambda = false;
        else if (g_cf.target_arch == ARCH_X64 && g_cf.target_os == CF_OS_LINUX)
            hosted_init_array = true;
        else cpp_die(0, "cpp: globals initialized with lambdas are not supported in object output yet");
    }
    bool need_ctors = false;
    for (int i = 0; i < TU->nglobal && !need_ctors; i++) {
        CppGlobal *g = &TU->globals[i];
        if (g->type.struct_id >= 0 && g->type.ptr == 0 && g->type.ndims == 0 &&
            !g->init && g->nctor_args < 0 &&
            (find_default_ctor(g->type.struct_id) ||
             TU->structs[g->type.struct_id].has_virtual))
            need_ctors = true;
    }
    if (need_ctors && (g_cf.cli_flags & CLI_HOSTED_OBJ)) {
        /* trivial default constructors are no-ops on zero-initialized
         * storage, which hosted objects already provide */
        bool all_trivial = true;
        for (int i = 0; i < TU->nglobal && all_trivial; i++) {
            CppGlobal *g = &TU->globals[i];
            if (g->type.struct_id >= 0 && g->type.ptr == 0 && g->type.ndims == 0 &&
                !g->init && g->nctor_args < 0 && find_default_ctor(g->type.struct_id)) {
                if (!is_trivial_default_ctor(find_default_ctor(g->type.struct_id),
                                             g->type.struct_id, 0))
                    all_trivial = false;
            }
        }
        if (all_trivial) need_ctors = false;
        else if (g_cf.target_arch == ARCH_X64 && g_cf.target_os == CF_OS_LINUX)
            hosted_init_array = true;
        else cpp_die(0, "cpp: globals with constructors are not supported in object output yet");
    }
    if ((dynamic_inits == 0 && !need_ctors && !need_lambda) ||
        ((g_cf.cli_flags & CLI_HOSTED_OBJ) && !hosted_init_array) ||
        g_cf.init_core_id >= 0)
        return;
    if (g_cf.core_count >= MAX_CORES) cpp_die(0, "cpp: too many functions");
    int icid = (int)g_cf.core_count++;
    IPCore *ic = &g_cf.cores[icid];
    cf_reset_core(ic);
    snprintf(ic->name, sizeof(ic->name), "%s", "__cf_init_globals");
    ic->ret_type = (CType){.base = TY_VOID};
    ic->is_defined = 1;
    ic->state = CF_CORE_SYNTHESIZED;
    ic->start_node = g_cf.node_count;
    IPCore *saved_core = core;
    core = ic;
    for (uint32_t i = 0; i < g_cf.global_init_count; i++) {
        const GlobalInit *init = &g_cf.global_inits[i];
        if (preinit && init->sym_kind == INIT_VALUE) continue;
        if (!cf_function_gc_init_live(init->data_off)) continue;
        uint16_t ga = glob_addr(init->data_off);
        uint16_t vw;
        uint8_t fl = 0;
        switch (init->sym_kind) {
        case INIT_CORE:
            vw = node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                      (int32_t)init->sym_id);
            break;
        case INIT_EXTERN:
            vw = node(OP_CORE_ADDR, FLAG_PURE, 1, WIRE_NONE, WIRE_NONE,
                      (int32_t)init->sym_id);
            break;
        case INIT_GLOBAL: {
            uint32_t id = cf_global_definition(init->sym_id);
            vw = glob_addr(g_cf.globals[id].data_off + (uint32_t)init->val);
            break;
        }
        case INIT_STRING:
            vw = node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                      (int32_t)init->val);
            break;
        case INIT_VALUE:
            if (init->mem_kind == MEM_F64) {
                double dv;
                uint64_t bits = (uint64_t)init->val;
                memcpy(&dv, &bits, sizeof(dv));
                vw = const_f64(dv);
                fl = FLAG_FLOAT;
            } else if (init->mem_kind == MEM_F32) {
                float fv;
                uint32_t bits = (uint32_t)init->val;
                memcpy(&fv, &bits, sizeof(fv));
                vw = const_f32(fv);
                fl = FLAG_FLOAT | FLAG_F32;
            } else {
                vw = const_int(init->val);
            }
            break;
        default:
            continue;
        }
        if (init->val && init->sym_kind == INIT_CORE)
            vw = node(OP_ADD, FLAG_PURE, 0, vw, const_int(init->val), 0);
        node3(OP_MEM_ST, fl, MEM_AUX(init->mem_kind, 0), ga, WIRE_NONE, vw, 0);
    }
    if (need_lambda || need_ctors) {
        /* single pass in declaration order: a dyn copy-init may read a
         * global whose default constructor runs earlier in the TU */
        for (int i = 0; i < TU->nglobal; i++) {
            CppGlobal *g = &TU->globals[i];
            if (!g->dyn_init && g->init) continue;
            if (!g->dyn_init) {
                if (g->type.struct_id >= 0 && g->type.ptr == 0 && g->type.ndims == 0 &&
                    !g->init && g->nctor_args < 0) {
                    CppFunction *ctor = find_default_ctor(g->type.struct_id);
                    if (ctor) call_method_fn_sid(ctor, glob_addr(g->off), NULL, 0, 0, -1);
                }
                continue;
            }
            if (!g->init) {
                if (g->type.struct_id >= 0 && g->type.ptr == 0 && g->type.ndims == 0) {
                    CppFunction *ctor9 = find_default_ctor(g->type.struct_id);
                    if (ctor9)
                        call_method_fn_sid(ctor9, glob_addr(g->off), NULL, 0, 0, -1);
                    else
                        emit_default_construct_members(g->type.struct_id, glob_addr(g->off), 0, 0);
                }
                continue;
            }
            if (g->init->kind == CE_LAMBDA) {
                lambda_construct_into(g->init, glob_addr(g->off));
            } else if (g->type.struct_id >= 0 && g->type.ptr == 0 && g->type.ndims == 0) {
                /* struct copy-init: a same-type source is block-copied,
                 * a scalar/other source goes through a converting ctor */
                CppValue iv = probe_expr_type(g->init);
                bool handled_ctor = false;
                if (!(iv.type.struct_id == g->type.struct_id && iv.type.ptr == 0 &&
                      iv.type.ndims == 0)) {
                    CppType at9 = iv.type;
                    CppExpr *one9[1] = {g->init};
                    CppFunction *ctor9 = resolve_ctor(g->type.struct_id, &at9, 1, one9, 0);
                    if (ctor9 && ctor9->is_ctor && (ctor9->defined || ctor9->defaulted)) {
                        (void)call_method_fn(ctor9, glob_addr(g->off), one9, 1, 0);
                        handled_ctor = true;
                    }
                }
                if (!handled_ctor) {
                    /* not a same-type copy: route through store_init so
                     * string-from-cstr and converting forms construct
                     * properly instead of block-copying source bytes */
                    store_init(glob_addr(g->off), &g->type, g->init, 0);
                }
            } else if (g->type.is_ref) {
                /* reference global: store the referent's address */
                CppValue lv = lower_lvalue(g->init);
                uint16_t ra = lv.lvalue ? lv.addr : lv.wire;
                store_at(glob_addr(g->off), &g->type, 0, ra);
            } else {
                CppValue iv = lower_expr(g->init);
                store_at(glob_addr(g->off), &g->type, 0,
                         convert_wire(rvalue_of(iv), &iv.type, &g->type, 0));
            }
        }
    }
    /* default-constructor globals are handled in the merged pass above */
    node(OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, 0);
    ic->end_node = g_cf.node_count;
    core = saved_core;
    g_cf.init_core_id = icid;
    if (hosted_init_array) {
        /* one pointer slot in .init_array holding the init core */
        CppType pt9 = cpp_type_scalar(TY_VOID);
        pt9.ptr = 1;
        uint32_t soff9 = alloc_global_storage("__cf_cpp_init_array_slot", &pt9, NULL, 0, false);
        uint32_t secoff9 = cf_reserve_literal(12);
        memcpy(g_cf.str_pool + secoff9, ".init_array", 11);
        g_cf.str_pool[secoff9 + 11] = 0;
        g_cf.globals[g_cf.global_count - 1].section = secoff9 + 1;
        cf_record_global_initializer((GlobalInit){
            soff9, MEM_I64, INIT_CORE, (uint32_t)icid, 0, 0});
    }
}


/* Find an earlier TU global by (possibly qualified) name. */
static int find_earlier_global(const char *rname, int before) {
    const char *rn = rname;
    if (rn[0] == ':' && rn[1] == ':') rn += 2;
    bool qualified = strstr(rn, "::") != NULL;
    for (int i = 0; i < before; i++) {
        CppGlobal *g = &TU->globals[i];
        if (qualified ? cpp_name_matches(rn, g->ns, g->name) : !strcmp(rn, g->name)) return i;
    }
    return -1;
}

/* Resolve a reference-global initializer to (ultimate plain global, offset)
 * following ref-to-ref chains, for INIT_GLOBAL relocation emission. */
static bool ref_reloc_target(CppExpr *ie, int before, int *pos_out, uint32_t *off_out) {
    uint32_t accum = 0;
    int guard = 0;
    while (guard++ < 8) {
        const char *rname = NULL;
        const char *fname = NULL;
        if (ie->kind == CE_MEMBER && ie->a &&
            (ie->a->kind == CE_IDENT || ie->a->kind == CE_SCOPE_IDENT)) {
            rname = ie->a->name;
            fname = ie->name;
            if (fname[0] == '-') fname += 2;
            else if (fname[0] == '.') fname += 1;
        } else if (ie->kind == CE_IDENT || ie->kind == CE_SCOPE_IDENT) {
            rname = ie->name;
        } else {
            return false;
        }
        int pos = find_earlier_global(rname, before);
        if (pos < 0) return false;
        CppGlobal *rg = &TU->globals[pos];
        CppType rt = rg->type;
        bool was_ref = rt.is_ref != 0;
        rt.is_ref = 0;
        uint32_t moff = 0;
        if (fname) {
            uint32_t foff = 0;
            if (rt.struct_id < 0 || !lookup_field(rt.struct_id, fname, NULL, &foff, 0))
                return false;
            moff = foff;
        }
        accum += moff;
        if (!was_ref) {
            *pos_out = pos;
            *off_out = accum;
            return true;
        }
        if (!rg->init) return false;
        ie = rg->init;
        before = pos;
    }
    return false;
}

void cpp_lower_tu(CppTU *tu, const char *path) {
    (void)path;
    TU = tu;
    n_typeinfo_cache = 0;
    io_slot_off[0] = io_slot_off[1] = io_slot_off[2] = -1;
    n_str_lit_cache = 0;
    io_defbuf_off = -1;
    io_redir_buf = WIRE_NONE;
    io_redir_active = false;
    n_fn_destroy = 0;
    n_fn_copy = 0;
    {
        CppType ht = cpp_type_scalar(TY_I64);
        exc_head_off = alloc_global_storage("__cf_exc_head", &ht, NULL, 0, false);
        exc_head_ready = true;
        cur_exc_origin.active = false;
    }
    for (int i = 0; i < tu->nstruct; i++)
        if (tu->structs[i].is_array)
            resolve_array_struct_dims(i, 0, false);
    /* globals: resolve sizes, allocate storage, record initializers */
    for (int i = 0; i < tu->nglobal; i++) {
        CppGlobal *g = &tu->globals[i];
        if (g->var_tmpl >= 0 && g->var_nargs < 0) continue; /* var-template proto */
        if (g->init && g->init->kind == CE_TRAITVAL)
            continue; /* deferred trait value: cloned at read time */
        CppType *type = &g->type;
        if (type->base == 0xFFFE)
            cpp_die(0, "cpp: global '%s' has an unsupported std type (mini-STL types arrive in a later phase)", g->name);
        /* globals with a defined default constructor are constructed in
         * emit_init_globals_core (see find_default_ctor there) */
        if (g->nctor_args >= 0)
            cpp_die(0, "cpp: global '%s' uses constructor arguments (not supported yet)", g->name);
        if (type->struct_id >= 0 && TU->structs[type->struct_id].is_vector && g->init)
            cpp_die(0, "cpp: global '%s' has a vector initializer (not supported yet)", g->name);
        if (type->ndims > 0 && type->dims[0] < 0) {
            if (g->init && g->init->kind == CE_INITLIST) type->dims[0] = g->init->nargs;
            else if (g->init && g->init->kind == CE_STR) type->dims[0] = (int32_t)g->init->slen + 1;
        }
        if (type->ndims > 0) {
            for (int d = 0; d < type->ndims; d++) {
                if (type->dims[d] < 0) {
                    int64_t v;
                    if (g->size_exprs[d] && cpp_const_eval_expr(g->size_exprs[d], &v))
                        type->dims[d] = (int32_t)v;
                }
            }
        }
        if (type->is_auto) {
            if (g->init && g->init->kind == CE_LAMBDA) {
                /* global lambda: deduce the closure type now; the value
                 * is constructed in emit_init_globals_core */
                int saved_ns = cur_fn_ns;
                cur_fn_ns = g->ns_id;
                int lsid = lambda_closure_struct(g->init, 0);
                lambda_ensure_operator(g->init, 0);
                cur_fn_ns = saved_ns;
                type->struct_id = lsid;
                type->base = TY_VOID;
                type->is_auto = 0;
            } else if (!g->init) {
                cpp_die(0, "global 'auto' deduction requires an initializer");
            } else {
                /* Deduce from the initializer expression: push global vars
                 * so the probe can see other globals, probe its type, then
                 * apply decltype(auto)/auto rules. A plain id-expression
                 * init keeps the entity's declared type (incl. references). */
                int saved_ns2 = cur_fn_ns;
                cur_fn_ns = g->ns_id;
                int saved_nv2 = nvars;
                push_global_vars();
                CppType rt;
                bool is_dtauto = type->is_decltype_auto != 0;
                if (type->dt_expr) {
                    rt = resolve_decltype_type(*type, g->init, 0);
                } else if (is_dtauto) {
                    CppValue pv = probe_expr_type(g->init);
                    rt = pv.type;
                    rt.is_auto = 0;
                    rt.is_decltype_auto = false;
                    rt.dt_expr = NULL;
                    if (pv.lvalue) { rt.is_ref = 1; rt.ref_kind = 1; }
                } else {
                    CppValue pv = probe_expr_type(g->init);
                    rt = lambda_strip_ref_type(pv.type);
                    rt = narrow_literal_type(rt, g->init);
                }
                CppExpr *id_hint = type->dt_expr ? type->dt_expr : g->init;
                if ((id_hint->kind == CE_IDENT || id_hint->kind == CE_SCOPE_IDENT)) {
                    CppVar *dv = var_lookup_scoped(id_hint->name);
                    if (!dv && g->struct_id >= 0) {
                        char sqn[384];
                        cpp_qualify(sqn, sizeof(sqn), TU->structs[g->struct_id].name, id_hint->name);
                        dv = var_lookup_exact(sqn);
                    }
                    if (dv) {
                        if (is_dtauto || type->dt_expr) {
                            rt = dv->type;
                            rt.dt_expr = NULL;
                            rt.is_decltype_auto = false;
                            rt.is_auto = 0;
                        } else {
                            rt = lambda_strip_ref_type(dv->type);
                            rt.is_const = 0;
                            rt = narrow_literal_type(rt, g->init);
                        }
                    }
                }
                nvars = saved_nv2;
                cur_fn_ns = saved_ns2;
                if ((rt.base == TY_VOID && rt.struct_id < 0 && rt.ptr == 0 && !rt.is_ref) ||
                    rt.is_auto) {
                    int64_t cvv;
                    if (cpp_const_eval_expr(g->init, &cvv)) {
                        rt = cpp_type_scalar(TY_I64);
                    } else {
                        cpp_die(0, "global 'auto' deduction requires a constant initializer");
                    }
                }
                if (type->is_const) rt.is_const = 1;
                *type = rt;
            }
        }
        char mangled[1024];
        cpp_mangle_global(g, mangled, sizeof(mangled));
        snprintf(g->mangled, sizeof(g->mangled), "%s", mangled);
        g->size = cpp_type_size(type);
        bool exported = !g->is_static &&
                        !(g->ns_id > 0 && TU->namespaces[g->ns_id].is_anonymous);
        if (g->struct_id >= 0 && TU->structs[g->struct_id].is_tpl_prototype) {
            /* prototype statics are cloned per instantiation; the
             * prototype's own storage (with param-dependent initializers
             * like integral_constant::value = V) is never allocated */
            g->off = 0;
        } else if (!g->allocated) {
            g->dyn_init = global_dyn_init(g);
            /* Reference globals bound to a plain earlier global (or a
             * member of one) use an INIT_GLOBAL relocation instead of a
             * dynamic init, so they also work in hosted-object output. */
            bool ref_reloc = false;
            uint32_t ref_sym = 0, ref_val = 0;
            if (g->dyn_init && type->is_ref && g->init) {
                int rpos = -1;
                uint32_t moff = 0;
                if (ref_reloc_target(g->init, i, &rpos, &moff)) {
                    CppGlobal *rg = &TU->globals[rpos];
                    for (uint32_t gi3 = 0; gi3 < g_cf.global_count; gi3++) {
                        if (g_cf.globals[gi3].data_off == rg->off) {
                            ref_sym = gi3;
                            ref_val = moff;
                            ref_reloc = true;
                            break;
                        }
                    }
                }
            }
            if (ref_reloc) g->dyn_init = false;
            g->off = alloc_global_storage(mangled, type,
                                          g->dyn_init ? NULL : g->init,
                                          0, exported);
            if (ref_reloc)
                cf_record_global_initializer((GlobalInit){
                    g->off, MEM_I64, INIT_GLOBAL, ref_sym, ref_val, 0});
        }
        if (type->struct_id >= 0 && type->ptr == 0 && type->ndims == 0) {
            int voff = vptr_field_offset(type->struct_id);
            if (voff >= 0 && ensure_vtable(type->struct_id) != UINT32_MAX) {
                int vgv = TU->structs[type->struct_id].vtable_gv;
                if (vgv >= 0)
                    cf_record_global_initializer((GlobalInit){
                        g->off + (uint32_t)voff, MEM_I64, INIT_GLOBAL,
                        (uint32_t)vgv, 8, 0});
            }
        }
    }
    for (int i = 0; i < tu->nfn; i++)
        register_function_core(&tu->fns[i]);
    for (int i = 0; i < tu->nfn; i++)
        if (tu->fns[i].defined && !tu->fns[i].is_tpl_prototype &&
            !(tu->fns[i].this_struct >= 0 &&
              TU->structs[tu->fns[i].this_struct].is_tpl_prototype))
            lower_function(&tu->fns[i]);
    emit_init_globals_core();
    /* deferred static_asserts containing noexcept(): decide now that
     * globals/types are available */
    for (int i = 0; i < TU->ndef_assert; i++) {
        CppExpr *cond = TU->deferred_asserts[i];
        int saved_nv9 = nvars;
        int saved_ns9 = cur_fn_ns;
        cur_fn_ns = 0;
        push_global_vars();
        int64_t v9;
        bool ok9 = cpp_const_eval_expr(cond, &v9);
        nvars = saved_nv9;
        cur_fn_ns = saved_ns9;
        if (ok9 && !v9)
            cpp_die(cond->line, "static_assert failed: %s",
                    cond->name[0] ? cond->name : "(no message)");
    }
}

void cpp_compile_pipeline(const char *source, const char *path) {
    int64_t start = cf_now_ns();
    cf_reset_ir();
    g_cf.str_used = 0;
    if (path) g_cf.diagnostic_file = path;
    cf_micro_diag_set_source("cpp", path, source);
    cpp_arena_reset();
    cpp_lex_init(source, path);
    CppTU tu;
    TU = &tu; /* parse-time template instantiation uses the lowerer's TU */
    cpp_parse_tu(path, &tu);
    int64_t parsed = cf_now_ns();
    cpp_lower_tu(&tu, path);
    cf_micro_diag_clear_source();
    cf_codegen(start, parsed, cf_now_ns());
}




