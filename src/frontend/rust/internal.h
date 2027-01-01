#ifndef CF_MICRO_RUST_INTERNAL_H
#define CF_MICRO_RUST_INTERNAL_H

#include <stdio.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <stdint.h>

#include "shims.h"

typedef struct {
    int line;
    int col;
    size_t pos;
    size_t len;
} RsSpan;

typedef struct {
    RsSpan span;
    RsShimId shim;
    const char *reason;
} RsUnknownNote;

typedef enum {
    RS_TOK_EOF = 0,
    RS_TOK_ID,
    RS_TOK_INT,
    RS_TOK_FLOAT,
    RS_TOK_UNSUPPORTED_NUMBER,
    RS_TOK_STR,
    RS_TOK_BSTR,
    /* Keywords */
    RS_TOK_FN,
    RS_TOK_LET,
    RS_TOK_MUT,
    RS_TOK_IF,
    RS_TOK_ELSE,
    RS_TOK_WHILE,
    RS_TOK_FOR,
    RS_TOK_IN,
    RS_TOK_LOOP,
    RS_TOK_BREAK,
    RS_TOK_CONTINUE,
    RS_TOK_RETURN,
    RS_TOK_TRUE,
    RS_TOK_FALSE,
    RS_TOK_AS,
    RS_TOK_STRUCT,
    RS_TOK_ENUM,
    RS_TOK_MATCH,
    RS_TOK_IMPL,
    RS_TOK_CONST,
    RS_TOK_TRAIT,
    RS_TOK_PUB,
    RS_TOK_MOD,
    RS_TOK_USE,
    /* Punctuation & delimiters */
    RS_TOK_LPAREN,
    RS_TOK_RPAREN,
    RS_TOK_LBRACE,
    RS_TOK_RBRACE,
    RS_TOK_LBRACKET,
    RS_TOK_RBRACKET,
    RS_TOK_COMMA,
    RS_TOK_COLON,
    RS_TOK_COLONCOLON,
    RS_TOK_SEMI,
    RS_TOK_DOT,
    RS_TOK_ARROW,
    RS_TOK_FATARROW,
    RS_TOK_DOTDOT,
    RS_TOK_DOTDOTEQ,
    RS_TOK_HASH,
    RS_TOK_BANG,
    RS_TOK_QUESTION,
    RS_TOK_LABEL,
    /* Operators */
    RS_TOK_EQ,
    RS_TOK_PLUSEQ,
    RS_TOK_MINUSEQ,
    RS_TOK_STAREQ,
    RS_TOK_SLASHEQ,
    RS_TOK_PERCENTEQ,
    RS_TOK_AMPEQ,
    RS_TOK_PIPEEQ,
    RS_TOK_CARETEQ,
    RS_TOK_SHLEQ,
    RS_TOK_SHREQ,
    RS_TOK_EQEQ,
    RS_TOK_NEQ,
    RS_TOK_LT,
    RS_TOK_LE,
    RS_TOK_GT,
    RS_TOK_GE,
    RS_TOK_PLUS,
    RS_TOK_MINUS,
    RS_TOK_STAR,
    RS_TOK_SLASH,
    RS_TOK_PERCENT,
    RS_TOK_AMP,
    RS_TOK_PIPE,
    RS_TOK_CARET,
    RS_TOK_SHL,
    RS_TOK_SHR,
    RS_TOK_ANDAND,
    RS_TOK_OROR,
    RS_TOK_TILDE,
    RS_TOK_AT,
    RS_TOK_DOLLAR
} RsTokKind;

typedef enum {
    RS_TY_INFER = 0,
    RS_TY_VOID,
    RS_TY_BOOL,
    RS_TY_I8,
    RS_TY_I16,
    RS_TY_I32,
    RS_TY_I64,
    RS_TY_ISIZE,
    RS_TY_U8,
    RS_TY_U16,
    RS_TY_U32,
    RS_TY_CHAR,
    RS_TY_U64,
    RS_TY_USIZE,
    RS_TY_I128,
    RS_TY_U128,
    RS_TY_F32,
    RS_TY_F64,
    RS_TY_F16,
    RS_TY_F128,
    RS_TY_STRUCT,
    RS_TY_ENUM,
    RS_TY_ARRAY,
    RS_TY_TUPLE,
    RS_TY_SLICE,
    RS_TY_PTR,
    RS_TY_DYN,
    /* Explicit approximation: the type could not be resolved. Unlike
     * RS_TY_INFER (which is an inference variable filled in during checking),
     * this marks a deliberate fallback and carries provenance in RsModule. */
    RS_TY_UNKNOWN
} RsTypeKind;

/* Safe compile-time-length comparisons for (ptr, len) string slices.
 * Passing a non-literal char* to RS_STR_* triggers a compile error via
 * ("" lit) concatenation; s and len are evaluated once via inline helpers. */
static inline bool rs_str_eq_n(const char *s, size_t len,
                               const char *lit, size_t lit_len) {
    return len == lit_len && (lit_len == 0 || memcmp(s, lit, lit_len) == 0);
}
static inline bool rs_str_prefix_n(const char *s, size_t len,
                                   const char *lit, size_t lit_len) {
    return len >= lit_len && (lit_len == 0 || memcmp(s, lit, lit_len) == 0);
}
static inline bool rs_str_prefix_gt_n(const char *s, size_t len,
                                      const char *lit, size_t lit_len) {
    return len > lit_len && (lit_len == 0 || memcmp(s, lit, lit_len) == 0);
}
static inline bool rs_str_suffix_n(const char *s, size_t len,
                                   const char *lit, size_t lit_len) {
    return len >= lit_len &&
           (lit_len == 0 || memcmp(s + (len - lit_len), lit, lit_len) == 0);
}
static inline bool rs_slice_eq(const char *a, size_t alen,
                               const char *b, size_t blen) {
    return alen == blen && (alen == 0 || memcmp(a, b, alen) == 0);
}
#define RS_STR_EQ(s, len, lit) \
    rs_str_eq_n((s), (len), ("" lit), sizeof("" lit) - 1)
#define RS_STR_PREFIX(s, len, lit) \
    rs_str_prefix_n((s), (len), ("" lit), sizeof("" lit) - 1)
#define RS_STR_PREFIX_GT(s, len, lit) \
    rs_str_prefix_gt_n((s), (len), ("" lit), sizeof("" lit) - 1)
#define RS_STR_SUFFIX(s, len, lit) \
    rs_str_suffix_n((s), (len), ("" lit), sizeof("" lit) - 1)

/* Shared builtin method-name classifiers (used by both check.c and lower). */
static inline bool rs_is_duration_total_method(const char *s, size_t len) {
    return RS_STR_EQ(s, len, "as_nanos") ||
           RS_STR_EQ(s, len, "as_millis") ||
           RS_STR_EQ(s, len, "as_micros");
}
static inline bool rs_is_duration_arith_method(const char *s, size_t len) {
    return RS_STR_EQ(s, len, "checked_add") ||
           RS_STR_EQ(s, len, "checked_sub") ||
           RS_STR_EQ(s, len, "saturating_add") ||
           RS_STR_EQ(s, len, "saturating_sub");
}
static inline bool rs_is_map_iter_method(const char *s, size_t len) {
    return RS_STR_EQ(s, len, "iter") ||
           RS_STR_EQ(s, len, "iter_mut") ||
           RS_STR_EQ(s, len, "into_iter") ||
           RS_STR_EQ(s, len, "drain") ||
           RS_STR_EQ(s, len, "keys") ||
           RS_STR_EQ(s, len, "into_keys") ||
           RS_STR_EQ(s, len, "values") ||
           RS_STR_EQ(s, len, "into_values") ||
           RS_STR_EQ(s, len, "values_mut");
}

/* Real values for primitive float associated constants (f32/f64). */
static inline bool rs_name_eq(const char *name, size_t len, const char *lit) {
    size_t i = 0;
    while (lit[i]) {
        if (i >= len || name[i] != lit[i]) return false;
        i++;
    }
    return i == len;
}
static inline double rs_float_const_value(const char *name, size_t len,
                                          RsTypeKind ty) {
    double v = 0.0;
    union { uint64_t u; double d; } pun;
    if (RS_STR_EQ(name, len, "NAN")) {
        pun.u = UINT64_C(0x7ff8000000000000);
        v = pun.d;
    } else if (RS_STR_EQ(name, len, "INFINITY")) {
        pun.u = UINT64_C(0x7ff0000000000000);
        v = pun.d;
    } else if (RS_STR_EQ(name, len, "NEG_INFINITY")) {
        pun.u = UINT64_C(0xfff0000000000000);
        v = pun.d;
    } else if (RS_STR_EQ(name, len, "EPSILON")) {
        v = ty == RS_TY_F32 ? (double)(float)1.1920928955078125e-7f
                            : 2.2204460492503131e-16;
    } else if (RS_STR_EQ(name, len, "MIN_POSITIVE")) {
        v = ty == RS_TY_F32 ? (double)(float)1.1754943508222875e-38f
                            : 2.2250738585072014e-308;
    } else if (RS_STR_EQ(name, len, "MAX_DIGITS10")) {
        v = ty == RS_TY_F32 ? 9.0 : 17.0;
    } else if (RS_STR_EQ(name, len, "MIN_DIGITS10")) {
        v = ty == RS_TY_F32 ? 6.0 : 15.0;
    }
    return ty == RS_TY_F32 ? (double)(float)v : v;
}

/* A generic type parameter captured while parsing a template. Negative sids
 * cannot alias real struct/enum/ptr/slice/tuple indices, and remain unresolved
 * to existing rs_type_is_unresolved() checks until substitution. */
#define RS_TYPE_PARAM_SID_BASE (-1000000)
static inline int rs_type_param_sid(size_t index) {
    return RS_TYPE_PARAM_SID_BASE - (int)index;
}
static inline int rs_type_param_sid_index(int sid) {
    if (sid <= RS_TYPE_PARAM_SID_BASE &&
        sid > RS_TYPE_PARAM_SID_BASE - 64)
        return RS_TYPE_PARAM_SID_BASE - sid;
    return -1;
}

typedef struct {
    RsTokKind kind;
    RsSpan span;
    const char *text;
    size_t text_len;
    uint64_t int_val;
    double float_val;
    RsTypeKind suffix_type;
    bool is_raw;
    bool is_cstr;
} RsTok;

typedef struct {
    const char *src;
    size_t pos;
    int line;
    int col;
    RsTok cur;
} RsLexer;

typedef enum {
    RS_ATTR_HW = 1,
    RS_ATTR_PIPELINE,
    RS_ATTR_UNROLL,
    RS_ATTR_STREAM,
    RS_ATTR_TEST,
    RS_ATTR_SHOULD_PANIC,
    RS_ATTR_DERIVE_PROPS,
    RS_ATTR_DERIVE_DEFAULT,
    RS_ATTR_DERIVE_CLONE,
    RS_ATTR_DERIVE_COPY,
    RS_ATTR_DERIVE_DEBUG,
    RS_ATTR_COMPONENT,
    RS_ATTR_WITH_LAYOUT_STYLE_PROPS,
    RS_ATTR_DEFAULT,
    RS_ATTR_REPR,
    RS_ATTR_LANG,
    RS_ATTR_LINK_NAME
} RsAttrKind;

/* Bits stored in RsAttr::repr_flags for #[repr(...)]. */
enum {
    RS_REPR_C = 1u << 0,
    RS_REPR_TRANSPARENT = 1u << 1,
    RS_REPR_PACKED = 1u << 2,
    RS_REPR_ALIGN = 1u << 3,
    RS_REPR_INT = 1u << 4
};

typedef struct RsAttr {
    RsAttrKind kind;
    const char *lang_name;
    const char *link_name;
    bool has_arg;
    int arg;
    unsigned repr_flags;
    unsigned repr_align;
    RsTypeKind repr_int_type; /* payload of #[repr(int)], INFER if none */
    struct RsAttr *next;
} RsAttr;

typedef enum {
    RS_EXPR_INT,
    RS_EXPR_FLOAT,
    RS_EXPR_BOOL,
    RS_EXPR_STR,
    RS_EXPR_VAR,
    RS_EXPR_UNARY,
    RS_EXPR_BINARY,
    RS_EXPR_CAST,
    RS_EXPR_CALL,
    RS_EXPR_PRINTLN,
    RS_EXPR_IF,
    RS_EXPR_STRUCT_LIT,
    RS_EXPR_FIELD,
    RS_EXPR_ARRAY_LIT,
    RS_EXPR_ARRAY_REPEAT,
    RS_EXPR_INDEX,
    RS_EXPR_PATH,
    RS_EXPR_MATCH,
    RS_EXPR_METHOD_CALL,
    RS_EXPR_TUPLE_LIT,
    RS_EXPR_TUPLE_INDEX,
    RS_EXPR_BORROW,
    RS_EXPR_BSTR,
    RS_EXPR_TRY,
    RS_EXPR_AWAIT,
    RS_EXPR_ASSERT,
    RS_EXPR_SIZEOF,
    RS_EXPR_ALIGNOF,
    RS_EXPR_OFFSETOF,
    RS_EXPR_SIZEOF_VAL,
    RS_EXPR_ALIGN_VAL,
    RS_EXPR_DEFAULT,
    RS_EXPR_RANGE,
    RS_EXPR_AT_PATTERN,
    RS_EXPR_VEC_LIT
} RsExprKind;

typedef enum {
    RS_UN_NEG,
    RS_UN_NOT,
    RS_UN_BITNOT,
    RS_UN_DEREF
} RsUnaryOp;

typedef enum {
    RS_BIN_ADD,
    RS_BIN_SUB,
    RS_BIN_MUL,
    RS_BIN_DIV,
    RS_BIN_MOD,
    RS_BIN_BITAND,
    RS_BIN_BITOR,
    RS_BIN_BITXOR,
    RS_BIN_SHL,
    RS_BIN_SHR,
    RS_BIN_EQ,
    RS_BIN_NEQ,
    RS_BIN_LT,
    RS_BIN_LE,
    RS_BIN_GT,
    RS_BIN_GE,
    RS_BIN_AND,
    RS_BIN_OR
} RsBinaryOp;

typedef struct RsExpr RsExpr;
typedef struct RsStmt RsStmt;

typedef struct {
    RsExpr **items;
    size_t count;
    size_t cap;
} RsExprList;

typedef struct {
    RsStmt **items;
    size_t count;
    size_t cap;
    RsExpr *tail;
    size_t local_constants; /* one-based head in mod->consts */
} RsBlock;

typedef struct {
    const char *name;
    size_t name_len;
    RsExpr *value;
    RsSpan span;
    unsigned index;
} RsFieldInit;

typedef struct {
    bool is_wildcard;
    bool is_range;
    bool range_inclusive;
    RsExpr *lo;
    RsExpr *hi;
    const char *bind_name;
    size_t bind_len;
    bool bind_mut;
    bool bind_ref;
    bool has_rest;
    int rest_pos;
    const char *rest_name;
    size_t rest_len;
    int rest_type;
} RsMatchPat;

typedef struct {
    RsMatchPat *pats;
    size_t pat_count;
    RsExpr *guard;
    RsExpr *body;
    RsSpan span;
} RsMatchArm;

/* One selector in an offset_of! path: a named struct field or a tuple index. */
typedef struct {
    const char *name;
    size_t name_len;
    size_t index;
    bool is_index;
} RsFieldSel;

struct RsExpr {
    /* Resolved after monomorphization. Bindings index the lexical scope. */
    const struct RsFn *callee;
    unsigned binding;
    unsigned constant; /* module index + 1, zero for non-constants */
    bool moves;
    bool binding_mut;
    bool binding_ref;
    bool unsafe_block;
    /* Expression is a temporary produced by a call (possibly an opaque
     * external wrapper collapsed to its argument); a &mut method on it does
     * not require the underlying binding to be declared mutable. */
    bool rvalue_temp;
    /* Place whose declared type was a transparent wrapper
     * (ManuallyDrop<T>/MaybeUninit<T>, erased to T at parse time):
     * a unary * on it derefs the wrapper (identity on T), not T's
     * own Deref impl. */
    bool transparent_wrapper_place;
    RsExprKind kind;
    RsSpan span;
    const char *label;
    size_t label_len;
    RsTypeKind type;
    int struct_id;
    RsTypeKind elem_type;
    int elem_struct_id;
    size_t array_len;
    size_t array_inner_len; /* flattened 2-D array row width */
    size_t array_len_param1; /* array length came from const param N: index + 1 */
    RsTypeKind explicit_types[8];
    int explicit_sids[8];
    size_t explicit_consts[8];
    RsTypeKind explicit_elem_types[8];
    int explicit_elem_sids[8];
    size_t explicit_array_lens[8];
    size_t explicit_array_inner_lens[8];
    size_t explicit_type_count;
    int const_param_index; /* 1-based fn const-generic param for RS_EXPR_INT */
    /* Qualified paths `<Self as Trait>::Assoc::member`: self type and
     * trait/assoc names recorded at parse time for impl resolution. */
    RsTypeKind qual_self_type;
    int qual_self_sid;
    const char *qual_trait_name;
    size_t qual_trait_len;
    const char *qual_assoc_name;
    size_t qual_assoc_len;
    bool from_type_param_call;
    union {
        struct { uint64_t val; RsTypeKind suffix; } int_lit;
        struct { double val; RsTypeKind suffix; const char *exact; } float_lit;
        bool bool_val;
        RsTypeKind sizeof_elem;
        struct { const char *ptr; size_t len; bool is_raw; bool is_cstr; } str_lit;
        struct {
            const char *ptr;
            size_t len;
            size_t byte_len;
            bool is_raw;
        } bstr_lit;
        struct { const char *name; size_t len; } var;
        struct {
            const char *name;
            size_t name_len;
            RsExpr *subpat;
            bool is_mut;
        } at_pattern;
        struct { RsUnaryOp op; RsExpr *operand; } unary;
        struct { RsBinaryOp op; RsExpr *lhs; RsExpr *rhs; } binary;
        struct { RsExpr *expr; RsTypeKind target; int target_struct_id; bool transmute; } cast;
        struct { RsExpr *lo; RsExpr *hi; bool inclusive; } range_expr;
        struct {
            const char *name;
            size_t name_len;
            RsExprList args;
            const char *trait_name;
            size_t trait_len;
            RsTypeKind trait_arg;
            unsigned trait_param; /* one-based index in the enclosing function */
            RsExpr *callee_expr;
        } call;
        struct {
            const char *fmt; size_t fmt_len; RsExprList args;
            bool no_newline; bool is_format;
            const char *named_names[8]; size_t named_lens[8];
            int named_index[8]; size_t named_count;
        } println;
        struct { RsExpr *cond; RsBlock then_blk; RsBlock else_blk; bool has_else; } if_expr;
        struct {
            const char *name;
            size_t name_len;
            int struct_id;
            RsFieldInit *fields;
            size_t field_count;
        } struct_lit;
        struct {
            RsExpr *base;
            unsigned index;
            const char *name;
            size_t name_len;
        } field;
        struct {
            RsExprList elems;
        } array_lit;
        struct {
            RsExpr *val;
            size_t count;
            RsExpr *count_expr;
        } array_repeat;
        struct {
            RsExprList elems;
            RsExpr *repeat_val;
            RsExpr *repeat_count;
            bool is_repeat;
        } vec_lit;
        struct {
            RsExpr *base;
            RsExpr *index;
            RsExpr *hi;
            bool is_range;
            bool implicit_for;
            bool implicit_copied;
        } index;
        struct {
            const char *type_name;
            size_t type_len;
            const char *member;
            size_t member_len;
            RsExprList args;
            bool is_call;
            RsFieldInit *fields;
            size_t field_count;
            bool is_struct_lit;
        } path;
        struct {
            RsExpr *subject;
            RsMatchArm *arms;
            size_t arm_count;
            bool subject_ref;
        } match_expr;
        struct {
            RsExpr *receiver;
            const char *name;
            size_t name_len;
            RsExprList args;
            int recv_struct_id;
            bool recv_is_ref;
        } method_call;
        struct {
            RsExprList elems;
        } tuple_lit;
        struct {
            RsExpr *base;
            size_t index;
            bool implicit_for;
        } tuple_index;
        struct {
            RsExpr *expr;
            bool is_mut;
            bool is_raw;
        } borrow;
        struct {
            RsFieldSel *sels;
            size_t count;
        } offset_of;
        struct {
            RsExpr *expr;
        } sizeof_val;
        struct {
            RsExpr *expr;
            int ok_variant;
        } try_expr;
        struct {
            RsExpr *expr;
        } await_expr;
        struct {
            RsExpr *cond;
            RsExpr *msg; /* optional panic/assert message expression */
            bool is_panic; /* panic!/todo!/unimplemented! vs assert! */
        } assert_expr;
    } u;
};

typedef enum {
    RS_STMT_LET,
    RS_STMT_ASSIGN,
    RS_STMT_EXPR,
    RS_STMT_RETURN,
    RS_STMT_IF,
    RS_STMT_WHILE,
    RS_STMT_FOR,
    RS_STMT_LOOP,
    RS_STMT_BREAK,
    RS_STMT_CONTINUE,
    RS_STMT_BLOCK
} RsStmtKind;

typedef enum {
    RS_ASSIGN_EQ,
    RS_ASSIGN_ADD,
    RS_ASSIGN_SUB,
    RS_ASSIGN_MUL,
    RS_ASSIGN_DIV,
    RS_ASSIGN_MOD,
    RS_ASSIGN_BITAND,
    RS_ASSIGN_BITOR,
    RS_ASSIGN_BITXOR,
    RS_ASSIGN_SHL,
    RS_ASSIGN_SHR
} RsAssignOp;

struct RsStmt {
    unsigned binding; /* assignment target */
    RsStmtKind kind;
    bool unsafe_block;
    RsSpan span;
    const char *label;
    size_t label_len;
    union {
        struct {
            const char *name;
            size_t name_len;
            bool is_mut;
            RsTypeKind type;
            int struct_id;
            RsTypeKind elem_type;
            int elem_struct_id;
            size_t array_len;
            size_t array_inner_len;
            RsExpr *init;
            bool is_thread_local;
            bool addr_taken;
        } let_s;
        struct {
            const char *name;
            size_t name_len;
            const char *field;
            size_t field_len;
            unsigned field_index;
            int index_struct_id;
            RsExpr *index;
            RsExpr *deref_target;
            bool is_deref;
            RsExpr *target;
            bool generic_target;
            bool global_assign;
            RsAssignOp op;
            RsExpr *value;
        } assign_s;
        RsExpr *expr;
        RsExpr *ret_expr;
        struct {
            RsExpr *cond;
            RsBlock then_blk;
            RsBlock else_blk;
            bool has_else;
        } if_s;
        struct {
            RsExpr *cond;
            RsBlock body;
        } while_s;
        struct {
            const char *var;
            size_t var_len;
            RsExpr *start;
            RsExpr *end;
            bool inclusive;
            bool reverse;
            RsBlock body;
        } for_s;
        struct {
            RsBlock body;
        } loop_s;
        RsBlock block_s;
    } u;
};

typedef struct {
    const char *name;
    size_t name_len;
    bool is_mut;
    bool is_ref;
    bool is_closure_capture; /* synthetic trailing capture arg from specialization */
    const char *bound_closure; /* concrete closure passed to a generic callable param */
    size_t bound_closure_len;
    bool iter_item; /* iterator item param: borrow checker treats it as non-owning */
    bool env_capture; /* lowering: move capture persisted in a per-host env block (param turned by-ref) */
    RsTypeKind type;
    int struct_id;
    RsTypeKind elem_type;
    int elem_struct_id;
    size_t array_len;
    size_t array_inner_len;
    const char *type_param;
    size_t type_param_len;
    bool addr_taken;
    RsSpan span;
    size_t array_len_param1; /* array length came from const param N: index + 1 */
} RsParam;

typedef struct {
    const char *name;
    size_t len;
    const char *trait_bound;
    size_t trait_bound_len;
    bool is_const;
    bool has_default;
    RsTypeKind default_type;
    int default_sid;
    bool bound_ref_self; /* HRTB where bound subject was &'a T / &'a mut T */
    bool has_fn_sig;
    RsTypeKind fn_arg_types[4];
    int fn_arg_sids[4];
    size_t fn_arg_count;
    RsTypeKind fn_ret_type;
    int fn_ret_sid;
    bool has_iter_item;
    RsTypeKind iter_item_type;
    int iter_item_sid;
    RsTypeKind bound_arg_types[4];
    int bound_arg_sids[4];
    size_t bound_arg_count;
    bool bound_has_output;
    RsTypeKind bound_output_type;
    int bound_output_sid;
    const char *bound_assoc_names[2];
    size_t bound_assoc_lens[2];
    RsTypeKind bound_assoc_types[2];
    int bound_assoc_sids[2];
    size_t bound_assoc_count;
    /* Constructed-subject where bound (`where Option<T>: Foo`): the
     * bound subject is the instance bound_self_type/bound_self_sid
     * with type parameter bound_self_arg_pos as its argument. */
    bool bound_on_constructed;
    RsTypeKind bound_self_type;
    int bound_self_sid;
    int bound_self_arg_pos;
} RsTypeParam;

typedef struct {
    const char *name;
    size_t name_len;
    RsTypeKind type;
    int struct_id;
    RsTypeKind elem_type;
    int elem_struct_id;
    size_t array_len;
    size_t array_inner_len;
    RsExpr *value;
    RsSpan span;
    bool local;
    size_t next_local;
    const char *source_path;
    const char *source;
    int module_id;
    bool checked;
    bool check_failed; /* recovered semantic error at this item's boundary */
    bool is_thread_local;
    bool is_static;
    bool is_mut;
} RsConstDef;

typedef struct RsFn {
    const char *name;
    size_t name_len;
    RsTypeParam type_params[8];
    size_t type_param_count;
    RsParam *params;
    size_t param_count;
    size_t closure_cap_count; /* trailing captured params on inline closures */
    bool closure_is_move; /* move closure: captures are by-value env fields */
    RsTypeKind ret_type;
    int ret_struct_id;
    RsTypeKind ret_elem_type;
    int ret_elem_struct_id;
    size_t ret_array_len;
    size_t ret_array_inner_len;
    size_t ret_array_len_param1; /* 1-based const param index for [T; N] */
    const char *ret_type_param;
    size_t ret_type_param_len;
    bool inferred_ret; /* closure return type inferred from body tail */
    bool checked;      /* type-checked (closures can be checked on demand) */
    bool is_public;
    bool is_unsafe;
    bool body_unsafe; /* body is lexically in an unsafe fn/block context */
    const char *extern_name;
    bool is_trait_impl; /* method defined in a trait impl (externally reachable) */
    bool is_impl_method; /* method parsed inside an impl block */
    const char *impl_trait_name; /* trait identity for trait-impl methods */
    size_t impl_trait_len;
    const char *impl_type_name; /* receiver/target type name for impl methods */
    size_t impl_type_len;
    bool virtual_root;      /* root selected by --probe in virtual-check mode */
    bool virtual_reachable; /* reachable from a virtual probe root */
    bool virtual_processed; /* mono worklist already processed this fn */
    bool export_symbol; /* referenced from another crate; must have external linkage */
    bool promoted_helper; /* dependency helper emitted locally in this crate */
    bool is_async;
    bool is_variadic;
    RsAttr *attrs;
    RsBlock body;
    RsSpan span;
    bool is_test;
    bool is_should_panic;
    bool from_generic_template; /* parsed inside a generic template body */
    bool generic_impl_body; /* body parsed from impl with generic trait args */
    bool mono_instantiated; /* specialized function emitted by monomorphization */
    bool emitted_generic_copy; /* generic impl emitted into the active crate */
    const char *test_name;    /* readable module/crate display path */
    size_t test_name_len;
    int module_id;
    const char *source_path;
    const char *source;
    bool check_failed; /* recovered semantic error at this item's boundary */
    /* Template linkage for monomorphized instances (late specialization). */
    int template_fidx;
    size_t template_arg_count;
    RsTypeKind template_args[8];
    int template_arg_sids[8];
    RsTypeKind template_arg_elem_types[8];
    int template_arg_elem_sids[8];
    size_t template_arg_array_lens[8];
    size_t template_const_args[8];
    bool ret_never; /* declared `-> !` return type */
    int import_scope; /* fn-local import scope recorded at parse time */
    bool closure_moves_capture; /* closure body moves a by-value capture */
    bool diverges;
    RsTypeKind substitutions[4];
} RsFn;

int rs_import_scope_parent_of(int scope);

typedef struct {
    const char *name;
    size_t name_len;
    RsTypeKind type;
    int struct_id;
    RsTypeKind elem_type;
    int elem_struct_id;
    size_t array_len;
    size_t array_inner_len;
    RsExpr *array_len_expr;
    const char *array_len_param;
    size_t array_len_param_len;
    const char *elem_type_param;
    size_t elem_type_param_len;
    const char *type_param;
    size_t type_param_len;
    /* Declared type was ManuallyDrop<...>/MaybeUninit<...> (erased to
     * the inner type at parse time); see transparent_wrapper_place. */
    bool transparent_wrapper;
    RsSpan span;
} RsStructField;

typedef struct {
    const char *name;
    size_t name_len;
    RsTypeParam type_params[8];
    size_t type_param_count;
    RsStructField *fields;
    size_t field_count;
    int iter_def; /* 1-based RsIterDef index for compiler-generated iterators */
    bool derive_default;
    bool derive_props;
    bool derive_clone;
    bool derive_copy;
    bool derive_debug;
    bool is_union;
    bool is_opaque;
    bool forward_decl;
    bool layout_style_props;
    bool placeholder;
    bool is_prelude;
    bool is_public;
    bool is_instance;
    bool active_used;
    bool impls_activated;
    bool instantiating;
    bool from_placeholder;
    int template_sid;
    RsTypeKind template_args[8];
    int template_arg_sids[8];
    RsTypeKind template_arg_elem_types[8];
    int template_arg_elem_sids[8];
    size_t template_arg_array_lens[8];
    size_t template_arg_array_inner_lens[8];
    size_t template_const_args[8];
    size_t template_arg_count;
    RsSpan span;
    unsigned repr_flags;
    unsigned repr_align;
} RsStructDef;

typedef enum {
    RS_ITER_CHAR_INDICES,
    RS_ITER_CHARS,
    RS_ITER_MAP,
    RS_ITER_FLAT_MAP,
    RS_ITER_FILTER,
    RS_ITER_FILTER_MAP,
    RS_ITER_SCAN,
    RS_ITER_CHAIN,
    RS_ITER_ZIP,
    RS_ITER_ONCE,
    RS_ITER_REPEAT,
    RS_ITER_RANGE,
    RS_ITER_ENUMERATE,
    RS_ITER_SLICE,
    RS_ITER_TAKE,
    RS_ITER_SKIP,
    RS_ITER_TAKE_WHILE,
    RS_ITER_SKIP_WHILE,
    RS_ITER_USER,
    RS_ITER_FROM_FN,
    RS_ITER_ABSTRACT,
    RS_ITER_FLATTEN,
    RS_ITER_SPLIT_WS,
    RS_ITER_MAP_ENTRIES,
    RS_ITER_STEP,
    RS_ITER_CHUNK,
    RS_ITER_SPLIT_PAT,
    RS_ITER_MATCH_INDICES,
    RS_ITER_UTF8_CHUNKS,
    RS_ITER_READ_DIR,
    RS_ITER_REPEAT_WITH,
    RS_ITER_EMPTY,
    RS_ITER_SUCCESSORS
} RsIterKind;

typedef struct {
    RsIterKind kind;
    int struct_id;
    int base1;
    int base2;
    int fn_idx;
    RsTypeKind item_type;
    int item_sid;
    RsTypeKind item_elem_type;
    int item_elem_sid;
    size_t item_array_len;
    size_t item_array_inner_len;
    RsTypeKind state_type;
    int state_sid;
    RsTypeKind base_elem_type;
    int base_elem_sid;
    bool base_mut;
    int map_mode; /* RS_ITER_MAP_ENTRIES: 0 pair, 1 keys, 2 values */
    int option_enum;
} RsIterDef;

typedef struct RsArenaChunk {
    struct RsArenaChunk *next;
    size_t used;
    size_t cap;
    unsigned char data[];
} RsArenaChunk;

typedef struct {
    RsArenaChunk *head;
    void **expr_list;
    size_t expr_count;
    size_t expr_cap;
} RsArena;

typedef struct {
    const char *name;
    size_t name_len;
    bool has_payload;
    RsTypeKind payload_type;
    int payload_struct_id;
    RsTypeKind payload_elem_type;
    int payload_elem_struct_id;
    size_t payload_array_len;
    size_t payload_array_inner_len;
    const char *payload_type_param;
    size_t payload_type_param_len;
    bool is_struct_variant;
    RsStructField *fields;
    size_t field_count;
    int64_t discr;      /* explicit or implicit discriminant value */
    bool has_discr;     /* an explicit `= expr` was written */
    RsExpr *discr_expr; /* explicit discriminant expr (fixup) */
    RsSpan span;
} RsEnumVariant;

typedef struct {
    const char *name;
    size_t name_len;
    RsTypeParam type_params[8];
    size_t type_param_count;
    RsEnumVariant *variants;
    size_t variant_count;
    bool has_any_payload;
    bool forward_decl;
    struct RsEnumArgs *pending_args;
    bool derive_default;
    bool derive_clone;
    bool derive_copy;
    bool derive_debug;
    int default_variant;
    bool placeholder;
    bool is_prelude;
    bool is_public;
    bool is_instance;
    bool impls_activated;
    bool instantiating;
    bool from_placeholder;
    int template_eid;
    RsTypeKind template_args[8];
    int template_arg_sids[8];
    RsTypeKind template_arg_elem_types[8];
    int template_arg_elem_sids[8];
    size_t template_arg_array_lens[8];
    size_t template_arg_array_inner_lens[8];
    size_t template_arg_count;
    RsSpan span;
    unsigned repr_flags;
    unsigned repr_align;
    RsTypeKind repr_int_type; /* #[repr(int)] payload, INFER if none */
} RsEnumDef;

#define RS_MAX_TUPLE 16
typedef struct {
    RsTypeKind types[RS_MAX_TUPLE];
    int struct_ids[RS_MAX_TUPLE];
    RsTypeKind elem_types[RS_MAX_TUPLE];
    int elem_struct_ids[RS_MAX_TUPLE];
    size_t array_lens[RS_MAX_TUPLE];
    size_t array_inner_lens[RS_MAX_TUPLE];
    size_t count;
} RsTupleDef;

typedef struct {
    RsTypeKind elem_type;
    int elem_struct_id;
    bool is_mut;
    bool is_str;
    /* When elem_type == RS_TY_ARRAY, the array element kind/id/lengths. */
    RsTypeKind arr_elem_type;
    int arr_elem_sid;
    size_t arr_len;
    size_t arr_inner_len;
} RsSliceDef;

typedef struct {
    RsTypeKind elem_type;
    int elem_struct_id;
    RsTypeKind arr_elem_type; /* element kind when elem_type == RS_TY_ARRAY */
    int arr_elem_sid;
    size_t arr_len;
    size_t arr_inner_len; /* row width for 2-D flattened array pointees */
    bool is_mut;
    bool is_atomic;
    bool is_raw;
    bool is_nonnull;
    bool is_fn;
    RsTypeKind fn_arg_types[8];
    int fn_arg_sids[8];
    size_t fn_arg_count;
    RsTypeKind fn_ret_type;
    int fn_ret_sid;
} RsPtrDef;

typedef struct {
    const char *trait_name;
    size_t trait_len;
    bool is_mut;
    bool is_fn;
    RsTypeKind fn_arg_types[8];
    int fn_arg_sids[8];
    size_t fn_arg_count;
    RsTypeKind fn_ret_type;
    int fn_ret_sid;
    const char *assoc_names[4];
    size_t assoc_lens[4];
    RsTypeKind assoc_types[4];
    int assoc_sids[4];
    RsTypeKind assoc_elem_types[4];
    int assoc_elem_sids[4];
    size_t assoc_array_lens[4];
    size_t assoc_array_inner_lens[4];
    size_t assoc_count;
    RsTypeKind trait_arg_types[4];
    int trait_arg_sids[4];
    RsTypeKind trait_arg_elem_types[4];
    int trait_arg_elem_sids[4];
    size_t trait_arg_array_lens[4];
    size_t trait_arg_count;
} RsDynDef;

typedef struct {
    const char *name;
    size_t name_len;
    size_t param_count;
    RsTypeKind param_types[8];
    int param_sids[8];
    RsTypeKind ret_type;
    int ret_struct_id;
    bool has_default_body;
    bool is_unsafe;
    bool returns_param;
    bool has_receiver;
    bool has_type_params; /* generic method: not callable through dyn */
    RsSpan span;
} RsTraitMethodSig;

typedef struct {
    const char *name;
    size_t name_len;
    RsTypeKind type;
    int struct_id;
    RsTypeKind elem_type;
    int elem_struct_id;
    struct RsExpr *default_value;
    bool has_default;
    RsSpan span;
} RsTraitConstSig;

typedef struct {
    const char *name;
    size_t name_len;
    RsTraitMethodSig *methods;
    size_t method_count;
    RsTraitConstSig *consts;
    size_t const_count;
    const char *supertraits[8];
    size_t supertrait_lens[8];
    size_t supertrait_count;
    bool is_public;
    bool is_unsafe;
    bool is_auto;
    bool generic;
    const char *source_path;
    const char *source;
    int module_id;
    RsSpan span;
} RsTraitDef;

typedef struct {
    const char *trait_name;
    size_t trait_len;
    const char *type_name;
    size_t type_len;
    RsTypeKind trait_arg_types[4];
    int trait_arg_sids[4];
    /* Original single-ident trait argument names, when recorded:
     * disambiguates erased representations (NonZeroU8 -> u8) in the
     * duplicate-impl check. */
    const char *trait_arg_names[4];
    size_t trait_arg_name_lens[4];
    size_t trait_arg_count;
    bool is_template;
    bool is_unsafe;
    bool negative;
    RsTypeKind argument;
    const char *method_prefix;
    const char *source_path;
    const char *source;
    int module_id;
    RsSpan span;
} RsTraitImpl;

typedef struct {
    const char *alias;
    size_t alias_len;
    const char *variant;
    size_t variant_len;
    const char *enum_hint;
    size_t enum_hint_len;
    const char *path_segs[16];
    size_t path_lens[16];
    size_t path_count;
    int module;
    int scope;
    int target_module;
} RsLocalImport;

typedef struct RsGenericMethod {
    const char *type_name;
    size_t type_len;
    const char *method_name;
    size_t method_len;
} RsGenericMethod;

typedef struct {
    RsArena arena;
    bool primitive_impls;
    RsConstDef *consts;
    size_t const_count;
    size_t const_cap;
    RsStructDef *structs;
    size_t struct_count;
    size_t struct_cap;
    RsEnumDef *enums;
    size_t enum_count;
    size_t enum_cap;
    RsTupleDef *tuples;
    size_t tuple_count;
    size_t tuple_cap;
    RsSliceDef *slices;
    size_t slice_count;
    size_t slice_cap;
    RsPtrDef *ptrs;
    size_t ptr_count;
    size_t ptr_cap;
    RsDynDef *dyns;
    size_t dyn_count;
    size_t dyn_cap;
    RsTraitDef *traits;
    size_t trait_count;
    size_t trait_cap;
    RsTraitImpl *trait_impls;
    size_t trait_impl_count;
    size_t trait_impl_cap;
    struct RsBlanketImplRec {
        const char *trait_name;
        size_t trait_len;
        const char *bound_name;
        size_t bound_len;
    } *blanket_impls;
    size_t blanket_impl_count;
    size_t blanket_impl_cap;
    RsLocalImport *local_imports;
    size_t local_import_count;
    size_t local_import_cap;
    struct RsGenericMethod *generic_methods;
    size_t generic_method_count;
    size_t generic_method_cap;
    RsIterDef *iters;
    size_t iter_count;
    size_t iter_cap;
    RsFn *fns;
    size_t fn_count;
    size_t fn_cap;
    /* Lazily built exact-name function lookup index (owned by ast.c).
     * Indices remain valid across realloc of the fns array; the cache is
     * updated incrementally on append and rebuilt on reset/truncation. */
    void *fn_lookup;
    size_t fn_lookup_count;
    void *sym_lookups;
    RsUnknownNote *unknowns;
    size_t unknown_count;
    size_t unknown_cap;
    bool test_mode;
} RsModule;

typedef struct {
    RsLexer lex;
    RsModule *mod;
} RsParser;

/* Arena & AST helpers (ast.c) */
void *rs_alloc(RsArena *arena, size_t size);
void rs_arena_track_expr(RsArena *arena, RsExpr *e);
RsFn *rs_module_realloc_fns(RsModule *mod, size_t ncap);
RsExpr *rs_new_expr(RsArena *arena, RsExprKind kind, RsSpan span);
RsStmt *rs_new_stmt(RsArena *arena, RsStmtKind kind, RsSpan span);
void rs_expr_list_push(RsArena *arena, RsExprList *list, RsExpr *expr);
void rs_block_push(RsArena *arena, RsBlock *blk, RsStmt *stmt);
void rs_module_init(RsModule *mod);
void rs_module_free(RsModule *mod);
const char *rs_type_name(RsTypeKind kind);
/* Human-readable Rust-ish type rendering for diagnostics. Returns bytes
 * written (excluding NUL), never exceeds cap when cap > 0. */
int rs_format_type_buf(const RsModule *mod, RsTypeKind ty, int sid,
                       RsTypeKind elem_ty, int elem_sid, size_t array_len,
                       char *buf, size_t cap, int depth);
/* Same-width integer type aliases: literal inference defaults to
 * i64/u64 while annotations often say isize/usize. One predicate
 * for kind pairs and one for names, used by every alias site. */
static inline bool rs_int_type_alias(RsTypeKind a, RsTypeKind b) {
    return (a == RS_TY_I64 && b == RS_TY_ISIZE) ||
           (a == RS_TY_ISIZE && b == RS_TY_I64) ||
           (a == RS_TY_U64 && b == RS_TY_USIZE) ||
           (a == RS_TY_USIZE && b == RS_TY_U64);
}

static inline const char *rs_int_alias_name(const char *name, size_t len,
                                            size_t *out_len) {
    const char *alias = NULL;
    if (RS_STR_EQ(name, len, "i64")) alias = "isize";
    else if (RS_STR_EQ(name, len, "isize")) alias = "i64";
    else if (RS_STR_EQ(name, len, "u64")) alias = "usize";
    else if (RS_STR_EQ(name, len, "usize")) alias = "u64";
    if (alias && out_len) *out_len = strlen(alias);
    return alias;
}

/* Synthetic ref-target impl base name: __cf_ref<depth>_<base>,
 * used identically by impl registration (parse.c) and resolution
 * (check.c exact-receiver, deref fallback, Vec autoderef). */
static inline char *rs_synth_ref_name(RsArena *arena, unsigned depth,
                                      const char *base, size_t base_len,
                                      size_t *out_len) {
    char *buf = (char *)rs_alloc(arena, base_len + 24);
    int n = snprintf(buf, base_len + 24, "__cf_ref%u_%.*s", depth,
                     (int)base_len, base);
    if (out_len) *out_len = n > 0 ? (size_t)n : 0;
    return n > 0 ? buf : NULL;
}
/* Synthetic raw-pointer impl base name: __cf_rawptr<depth>_<base>. */
static inline char *rs_synth_rawptr_name(RsArena *arena, unsigned depth,
                                         const char *base, size_t base_len,
                                         size_t *out_len) {
    char *buf = (char *)rs_alloc(arena, base_len + 30);
    int n = snprintf(buf, base_len + 30, "__cf_rawptr%u_%.*s", depth,
                     (int)base_len, base);
    if (out_len) *out_len = n > 0 ? (size_t)n : 0;
    return n > 0 ? buf : NULL;
}

int rs_stable_type_suffix(const RsModule *mod, char *buf, size_t cap,
                          RsTypeKind ty, int sid,
                          RsTypeKind elem_ty, int elem_sid,
                          size_t arr_len, size_t arr_inner_len);
bool rs_type_is_unresolved(RsTypeKind kind);
RsExpr *rs_clone_expr(RsArena *arena, const RsExpr *e);
void rs_clone_block(RsArena *arena, const RsBlock *src, RsBlock *dst);
RsTypeKind rs_type_unknown(RsModule *mod, RsSpan span, RsShimId shim,
                           const char *reason);
RsTypeKind rs_parse_type_name(const char *s, size_t len);
RsTypeKind rs_parse_c_abi_type_name(const char *s, size_t len);
int rs_find_struct(const RsModule *mod, const char *name, size_t len);
int rs_find_prelude_struct(const RsModule *mod, const char *name, size_t len);
int rs_find_fn_index_ex(const RsModule *mod, const char *name, size_t len,
                        bool include_generic, bool ignore_test);
void rs_fn_lookup_reset(RsModule *mod);
bool rs_lookup_impl_assoc_type(const char *self_name, size_t self_len,
                               const char *name, size_t name_len,
                               RsTypeKind *out_type, int *out_sid);
bool rs_lookup_impl_assoc_type_trait(const char *self_name, size_t self_len,
                                     const char *trait_name, size_t trait_len,
                                     const char *name, size_t name_len,
                                     RsTypeKind *out_type, int *out_sid);
void rs_refine_fn_copy(RsModule *mod, RsFn *fn,
                     const RsTypeKind *args, const int *sids,
                     const RsTypeKind *elems, const int *esids,
                     const size_t *arr_lens, size_t count);
const char *rs_tuple_impl_inst_name(RsModule *mod, RsTypeKind ty, int sid,
                                  size_t *out_len);
bool rs_assoc_placeholder_reverse(RsModule *mod, int tpl_eid,
                                int placeholder_sid, RsTypeKind want_ty,
                                int want_sid, int *out_param_index,
                                RsTypeKind *out_ty, int *out_sid);
const char *rs_find_trait_default_fn(const char *inst_name, size_t inst_len,
                                     const char *trait_name, size_t trait_len,
                                     const char *method, size_t method_len,
                                     size_t *out_len);
int rs_find_enum(const RsModule *mod, const char *name, size_t len);
int rs_find_prelude_enum(const RsModule *mod, const char *name, size_t len);
extern int rs_lookup_line;
int rs_find_enum_variant(const RsEnumDef *ed, const char *name, size_t len);
int rs_find_const(const RsModule *mod, const char *name, size_t len);
bool rs_type_has_trait_impl(const RsModule *mod, const char *trait_name,
                            size_t trait_len, const char *type_name,
                            size_t type_len);
void rs_promote_consumed_helpers(RsModule *mod);
void rs_check_promoted_helpers(RsModule *mod);
int rs_find_trait(const RsModule *mod, const char *name, size_t len);
int rs_intern_tuple(RsModule *mod, const RsTypeKind *types, const int *struct_ids, size_t count);
int rs_intern_tuple_ex(RsModule *mod, const RsTypeKind *types, const int *struct_ids,
                       const RsTypeKind *elem_types, const int *elem_sids,
                       const size_t *array_lens, const size_t *array_inner_lens,
                       size_t count);
int rs_intern_slice(RsModule *mod, RsTypeKind elem_type, int elem_struct_id, bool is_mut);
int rs_intern_slice_full(RsModule *mod, RsTypeKind elem_type, int elem_struct_id,
                         bool is_mut, RsTypeKind arr_elem_type, int arr_elem_sid,
                         size_t arr_len, size_t arr_inner_len);
int rs_intern_str_slice(RsModule *mod, int is_mut);
int rs_intern_ptr(RsModule *mod, RsTypeKind elem_type, int elem_struct_id, bool is_mut);
int rs_intern_nonnull_ptr(RsModule *mod, RsTypeKind elem_type, int elem_struct_id, bool is_mut);
int rs_intern_ptr_array(RsModule *mod, RsTypeKind elem_type, int elem_sid,
                        size_t arr_len, bool is_mut);
int rs_intern_ptr_array_full(RsModule *mod, RsTypeKind elem_type, int elem_sid,
                             size_t arr_len, size_t arr_inner_len, bool is_mut);
int rs_intern_ptr_ex(RsModule *mod, RsTypeKind elem_type, int elem_struct_id, bool is_raw,
                     bool is_mut, bool is_atomic);
int rs_intern_raw_ptr(RsModule *mod, RsTypeKind elem_type, int elem_struct_id,
                      bool is_mut);
int rs_intern_fn_ptr(RsModule *mod, const RsTypeKind *arg_types, const int *arg_sids,
                     size_t arg_count, RsTypeKind ret_type, int ret_sid);
int rs_intern_dyn(RsModule *mod, const char *trait_name, size_t trait_len, bool is_mut);
int rs_instantiate_generic_struct(RsModule *mod, int tpl_sid,
                                  RsTypeKind arg, int arg_sid, RsSpan span);
int rs_instantiate_fresh_generic_struct1(RsModule *mod, int tpl_sid, RsSpan span);
int rs_intern_dyn_ex(RsModule *mod, const char *trait_name, size_t trait_len,
                     bool is_mut, bool is_fn, const RsTypeKind *fn_arg_types,
                     const int *fn_arg_sids, size_t fn_arg_count,
                     RsTypeKind fn_ret_type, int fn_ret_sid);
bool rs_subst_dyn_assoc_type(RsModule *mod, RsTypeKind *ty, int *sid,
                             RsTypeKind *elem_ty, int *elem_sid,
                             size_t *arr_len, size_t *arr_inner_len,
                             int dyn_id, int depth);
int rs_intern_dyn_assoc(RsModule *mod, const char *trait_name, size_t trait_len,
                        bool is_mut, bool is_fn, const RsTypeKind *fn_arg_types,
                        const int *fn_arg_sids, size_t fn_arg_count,
                        RsTypeKind fn_ret_type, int fn_ret_sid,
                        const char **assoc_names, const size_t *assoc_lens,
                        const RsTypeKind *assoc_types, const int *assoc_sids,
                        const RsTypeKind *assoc_elem_types,
                        const int *assoc_elem_sids,
                        const size_t *assoc_array_lens,
                        const size_t *assoc_array_inner_lens,
                        size_t assoc_count);
int rs_intern_dyn_assoc_args(RsModule *mod, const char *trait_name, size_t trait_len,
                         bool is_mut, bool is_fn, const RsTypeKind *fn_arg_types,
                         const int *fn_arg_sids, size_t fn_arg_count,
                         RsTypeKind fn_ret_type, int fn_ret_sid,
                         const char **assoc_names, const size_t *assoc_lens,
                         const RsTypeKind *assoc_types, const int *assoc_sids,
                         const RsTypeKind *assoc_elem_types,
                         const int *assoc_elem_sids,
                         const size_t *assoc_array_lens,
                         const size_t *assoc_array_inner_lens,
                         size_t assoc_count,
                         const RsTypeKind *trait_arg_types,
                         const int *trait_arg_sids,
                         const RsTypeKind *trait_arg_elem_types,
                         const int *trait_arg_elem_sids,
                         const size_t *trait_arg_array_lens,
                         size_t trait_arg_count);
void rs_instantiate_generic_impls_arg(RsModule *mod, int target_sid,
                                      RsTypeKind arg, int arg_sid);
int rs_intern_generic_struct1(RsModule *mod, int tpl_sid, RsTypeKind arg,
                              int arg_sid, RsSpan span);
int rs_intern_opaque_builtin_struct(RsModule *mod, const char *name,
                                    size_t len, size_t tp_count);
int rs_intern_generic_struct_n(RsModule *mod, int tpl_sid,
                               const RsTypeKind *args, const int *arg_sids,
                               const size_t *const_args, size_t arg_count,
                               RsSpan span);
int rs_intern_generic_struct_n_arr(RsModule *mod, int tpl_sid,
                                   const RsTypeKind *args,
                                   const int *arg_sids,
                                   const RsTypeKind *elem_tys,
                                   const int *elem_sids,
                                   const size_t *arr_lens,
                                   const size_t *const_args,
                                   size_t arg_count, RsSpan span);
int rs_intern_generic_struct_array1(RsModule *mod, int tpl_sid,
                                    RsTypeKind elem_ty, int elem_sid,
                                    size_t arr_len, RsSpan span);
bool rs_subst_generic_type(RsModule *mod, RsTypeKind *ty, int *sid,
                           RsTypeKind *elem_ty, int *elem_sid,
                           size_t *arr_len, const RsTypeKind *args,
                           const int *arg_sids, size_t arg_count, RsSpan span);
/* As rs_subst_generic_type, but with the element type and array length of
 * each generic argument (for array type arguments such as [u8; 32]). */
bool rs_subst_generic_type_ex(RsModule *mod, RsTypeKind *ty, int *sid,
                              RsTypeKind *elem_ty, int *elem_sid,
                              size_t *arr_len, const RsTypeKind *args,
                              const int *arg_sids, size_t arg_count,
                              RsSpan span, const RsTypeKind *arg_elem_types,
                              const int *arg_elem_sids,
                              const size_t *arg_arr_lens);

/* Instantiate a generic function from outside mono.c (late specialization). */
void rs_mono_specialize_host_closures(RsModule *mod, RsFn *inst,
                                      const RsTypeKind *tp_types,
                                      const int *tp_sids, size_t tp_count,
                                      RsSpan span);
const char *rs_mono_instantiate_fn(RsModule *mod, int owner_module_id,
                                   int tpl_idx, const RsTypeKind *tp_types,
                                   const int *tp_sids,
                                   const RsTypeKind *tp_elem_types,
                                   const int *tp_elem_sids,
                                   const size_t *tp_arr_lens,
                                   const size_t *const_args,
                                   size_t *out_len);
int rs_intern_generic_enum_n(RsModule *mod, int tpl_eid,
                             const RsTypeKind *args, const int *arg_sids,
                             size_t arg_count, RsSpan span);
int rs_intern_generic_enum1(RsModule *mod, int tpl_eid, RsTypeKind arg,
                            int arg_sid, RsSpan span);
int rs_intern_abstract_iter(RsModule *mod, RsTypeKind item_type, int item_sid);
int rs_intern_chars_iter(RsModule *mod);
int rs_intern_map_iter_struct(RsModule *mod, const char *name,
                              size_t name_len, RsTypeKind kty, int ksid,
                              RsTypeKind vty, int vsid);
int rs_intern_split_pat_iter(RsModule *mod);
int rs_intern_chunk_iter(RsModule *mod, RsTypeKind elem_ty, int elem_sid,
                         int mode);
int rs_intern_range_iter(RsModule *mod, RsTypeKind item_type, int item_sid);
int rs_intern_slice_iter(RsModule *mod, RsTypeKind elem_ty, int elem_sid,
                         bool is_mut);
int rs_intern_enumerate_iter(RsModule *mod, RsTypeKind elem_type, int elem_sid, bool items_are_refs,
                             bool is_mut);
void rs_ast_dump(const RsModule *mod, FILE *out);

/* Track environment variables expanded by env!/option_env! so cfpkg can
 * include their values in build fingerprints. The dependency file path comes
 * from CF_RUST_ENV_DEPFILE (one variable name per line, append mode). */
void rs_emit_crate_metadata(const RsModule *mod, const char *path);
void rs_env_dep_reset(void);
void rs_env_dep_record(const char *name);
void rs_env_dep_write(void);

/* Lexer (lex.c) */
int rs_hex_val(char c);
const char *rs_raw_string_end(const char *p, const char **content, size_t *len);
void rs_lex_init(RsLexer *lex, const char *src);
void rs_lex_next(RsLexer *lex);
const char *rs_tok_name(RsTokKind kind);

/* Parser (parse.c) */
void rs_set_parse_path(const char *path);
void rs_set_crate_graph_path(const char *path);
void rs_set_cfg_specs(const char *const *specs, size_t count);
void rs_add_cfg_spec(const char *spec);
extern const char *s_mb_cur_crate;
extern size_t s_mb_cur_crate_len;
void rs_set_test_mode(int enabled);
void rs_parse_module(const char *src, RsModule *mod);
void rs_parse_program(const char *source, const char *path, RsModule *mod);

/* Per-crate cache/trust support for dependency checking. */
int rs_module_crate_index(int module_id);
int rs_module_mangle_id(int module_id);
int rs_module_crate_count(void);
int rs_module_crate_order(int position);
const char *rs_module_crate_name(int crate, size_t *len);
bool rs_module_crate_trusted(int module_id);
bool rs_crate_trusted(int crate);
/* Resolve a probe type reference with optional `crate::module` qualifier
 * against the parsed module graph/declaration tables. Returns struct or
 * enum index, or -1 when no unique matching declaration exists. */
int rs_probe_find_type(const RsModule *mod, const char *qual, size_t qual_len,
                       const char *name, size_t name_len, bool want_enum);
int rs_virtual_resolve_deferred_probes(RsModule *mod, bool fail_unresolved);
void rs_check_virtual_unchecked(RsModule *mod);
bool rs_virtual_active(void);
void rs_virtual_deactivate(void);
void rs_virtual_provenance_reset(void);
bool rs_module_crate_active(int module_id);
bool rs_module_has_lower_crate(void);
int rs_set_lower_crate_by_name(const char *name);
bool rs_lower_crate_is_root(void);
void rs_set_crate_batch_export(bool enabled);
void rs_set_skip_consumer_check(bool enabled);
bool rs_module_crate_consumes_lower(int module_id);
bool rs_module_crate_in_lower_deps(int module_id);
bool rs_module_crate_external(int module_id);
bool rs_check_cache_active(void);
void rs_report_crate_done(int crate);

/* Generic function monomorphization (mono.c) */
void rs_mono_module(RsModule *mod);
void rs_mono_subst_const_block(RsModule *mod, RsBlock *b,
                                const size_t *const_args);
void rs_mono_rewrite_generic_trait_calls(RsModule *mod, RsBlock *b,
                                         const RsFn *tpl,
                                         const RsTypeKind *tp_types,
                                         const int *tp_sids, size_t argc);
void rs_mono_functions_from(RsModule *mod, size_t start);
void rs_set_part(int index, int count);
bool rs_eval_const_usize(RsModule *mod, const RsExpr *e, uint64_t *out);
bool rs_primitive_assoc_const_lookup(const char *tn, size_t tnl,
                                     const char *name, size_t nlen,
                                     uint64_t *out, RsTypeKind *out_ty);
void rs_activate_struct_instance(RsModule *mod, int sid);
void rs_activate_enum_instance(RsModule *mod, int eid);
void rs_activate_struct_instance_force(RsModule *mod, int sid);
void rs_activate_all_generic_impls(RsModule *mod);
bool rs_fn_filter_matches(const RsModule *mod, const RsFn *fn);
bool rs_const_filter_matches(const RsConstDef *cd);
void rs_infer_assoc_bound_params(RsModule *mod, const RsTypeParam *tps,
                                   size_t n, RsTypeKind *types, int *sids);
int rs_prepare_blanket_trait_call(RsModule *mod,
                                  const char *type_name, size_t type_len,
                                  const char *method_name, size_t method_len,
                                  int *out_fn_idx);
int rs_prepare_assoc_generic_call(RsModule *mod,
                                  const char *type_name, size_t type_len,
                                  const char *method_name, size_t method_len,
                                  const RsTypeKind *arg_types,
                                  const int *arg_sids, size_t arg_count,
                                  int *out_fn_idx);
int rs_instantiate_blanket_trait_default(RsModule *mod,
                                         const char *type_name,
                                         size_t type_len,
                                         const char *method_name,
                                         size_t method_len);
int rs_instantiate_any_trait_default(RsModule *mod,
                                         const char *type_name,
                                         size_t type_len,
                                         const char *method_name,
                                         size_t method_len);

/* Semantic check: scopes, mutability, types, arity, struct fields (check.c) */
void rs_check_module(RsModule *mod);
void rs_solve_bound_params(RsModule *mod, const RsTypeParam *tps,
                           size_t tpc, RsTypeKind *ltypes, int *lsids);
void rs_check_module_begin(RsModule *mod);
void rs_check_crate(RsModule *mod, int crate);

/* Init, move, and subset mutable-borrow analysis (borrow.c) */
void rs_borrow_check_module(RsModule *mod);
void rs_borrow_check_crate(RsModule *mod, int crate);

/* Constant folding pass (fold.c) */
void rs_fold_module(RsModule *mod);
void rs_fold_crate(RsModule *mod, int crate);

/* Direct netlist lowering (lower.c) */
void rs_lower_module(RsModule *mod, const char *path);

int rs_core_simd_type_bytes(const char *name, size_t len);
int rs_intern_core_simd_type(RsModule *mod, const char *name, size_t len);
#endif /* CF_MICRO_RUST_INTERNAL_H */
