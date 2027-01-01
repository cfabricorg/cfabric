#ifndef CFABRIC_C_SYNTH_INTERNAL_H
#define CFABRIC_C_SYNTH_INTERNAL_H

#include "cfabric_ir.h"
#include "c_preprocess.h"

#include <string.h>

typedef enum {
    SYM_TYPEDEF, SYM_STRUCT, SYM_ENUM, SYM_ENUM_TAG, SYM_GLOBAL, SYM_CORE, SYM_EXTERN, SYM_COUNT
} SymKind;

typedef struct {
    uint32_t alignment;
    uint32_t declspec_alignment;  /* MSVC: also aligns a struct defined after it */
    uint8_t visibility;
    bool packed;
    bool no_inline;
    bool inline_hint;
    bool always_inline;
    bool pure;
    bool interrupt;  /* __attribute__((interrupt)): hardware trap entry wrapper */
    uint8_t interrupt_kind; /* ARM32: 0 generic, 1 "irq", 2 "undef" */
    bool weak;
    bool thread_local;
    bool dll_import;
    bool nonnull_all;
    FnNullability nullability;
    uint32_t section;   /* __attribute__((section("..."))): string-pool offset + 1, or 0 */
    uint32_t alias_target; /* __attribute__((alias("..."))): target name offset + 1, or 0 */
    int32_t  asm_reg;   /* register asm("...") label: physical register + 1, or 0 */
    uint32_t cleanup_fn; /* __cleanup__(fn): string-pool offset + 1, or 0 */
    bool transparent_union; /* __transparent_union__ on a union typedef */
} DeclAttributes;

static inline bool type_is_transparent_union(CType t) {
    return ty_is_struct(t) && g_cf.structs[t.base - TY_STRUCT_BASE].transparent_union;
}

/* Interfaces shared by the declaration parser and expression/body lowering. */
extern uint32_t cf_token_pos;
#if CF_FRONTEND_CHECKED_C
void cf_synth_checked_c(void);
#endif

static inline bool uses_arm_va_record(void) { return cf_ir_uses_arm_va_record(); }

/* x86-64 and s390x SysV use a one-element array of records. */
static inline bool uses_sysv_va_record(void) {
    return (cf_abi_arch() == ARCH_X64 || cf_abi_arch() == ARCH_S390X) && !cf_target_windows();
}

static inline CType builtin_va_list_type(void) {
    if (uses_sysv_va_record()) return (CType){.base = TY_ARM_VA_LIST, .is_array = 1, .array_len = 1};
    return uses_arm_va_record() ? (CType){.base = TY_ARM_VA_LIST}
                                : (CType){.base = TY_I8, .ptr_depth = 1};
}

static inline const StructDef *type_record(CType type) {
    return type.base == TY_ARM_VA_LIST ? cf_va_list_record()
                                      : &g_cf.structs[type.base - TY_STRUCT_BASE];
}

static inline bool is_anonymous_member(const StructField *field) {
    return !field->name.len && ty_is_struct(field->type);
}

void cf_decl_reset(void);
bool cf_decl_warned_about_attributes(void);
void cf_synth_add_symbol(SymKind kind, uint32_t id, CfStr name);
bool synth_const_wire_value(uint16_t w, int64_t *out, int depth);
uint16_t cf_synth_callsite_count(int32_t cid);
void cf_synth_add_enum(CfStr name, int64_t value);
uint32_t cf_synth_enum_mark(void);
bool cf_synth_enum_defined_since(uint32_t mark, CfStr name);
int cf_synth_find_symbol(SymKind kind, CfStr name);
/* Block scopes for tags, typedefs and enumerators.  `enter` returns the
 * previous scope id for `leave`. */
uint32_t cf_synth_scope_enter(void);
void cf_synth_scope_leave(uint32_t saved);
bool cf_synth_in_block_scope(void);
uint32_t cf_synth_scope_current(void);
void cf_synth_parameter_scope_set(uint32_t scope);
uint32_t cf_synth_parameter_scope(void);
bool cf_synth_symbol_in_current_scope(SymKind kind, CfStr name);
int cf_synth_find_local(CfStr name);
int64_t cf_parse_const_expr(void);
/* True while the constant-expression parser is evaluating an array bound, so
 * an identifier can be reported as a VLA rather than as a generic
 * non-constant expression.  Returns the previous state. */
bool cf_const_expr_in_array_bound(bool enable);

/* Block-scope `T a[n]` may take a run-time bound.  The declarator parser first
 * probes the bound as a constant expression; a non-constant identifier is
 * reported instead of diagnosed (cf_array_bound_probe_end), and the tokens are
 * left in place for the declaration path to synthesize as a live expression.
 * `cf_array_bound_vla_allowed` is set for that one declarator. */
extern bool cf_array_bound_vla_allowed;
void cf_array_bound_probe_begin(void);
bool cf_array_bound_probe_end(void);
/* Consumes the pending variable-length bound: true and its first token when the
 * last dimension parsed was not a constant expression. */
bool cf_take_array_bound_vla(uint32_t *bound_start);
/* Dynamic stack storage (OP_ALLOCA): checks the target supports it and marks
 * the core as lowering SP during the body. */
void cf_require_dynamic_stack(int line);
bool cf_is_static_assert(void);
void cf_parse_static_assert(void);

CType cf_complex_type(CType element);
CType cf_ptr_to(CType type);
CType cf_deref_type(CType type);
void cf_decl_apply_dims(CType *type, uint32_t length);
bool cf_type_compatible(CType a, CType b);
uint32_t cf_required_alignment(CType type);
uint8_t cf_merge_visibility(uint8_t old, uint8_t next);
void cf_parse_gnu_attributes(DeclAttributes *attrs);
bool cf_is_type_start(uint32_t pos);
CType cf_parse_type_spec_attrs(bool *out_is_extern, bool *out_is_static, DeclAttributes *attrs);
CType cf_parse_type_name(void);
CType cf_synth_typeof_operand(void);   /* GNU typeof operand (token just past the keyword) */
int cf_parse_register_asm_label(void); /* asm("reg") after a declarator: phys reg or -1 */
CType cf_synth_auto_type_operand(void); /* __auto_type: type of the initializer expression at the cursor */
CfStr cf_parse_declarator_name(CType *type, bool parameter);
void cf_parse_pointer_stars(CType *type, DeclAttributes *attrs);
bool cf_parse_array_dimensions(CType *type, bool parameter);
bool cf_decl_has_volatile_types(void);
bool cf_volatile_qualified(CType type);
void cf_qualify_volatile(CType *type);
void cf_unqualify_volatile(CType *type);
FnSig cf_parse_fn_parameters(CType ret_ty, CfStr *names);
bool cf_try_parse_fn_ptr_decl(CType ret_ty, CfStr *out_name, CType *out_ty, CfStr *names);
void cf_parse_typedef_decl(void);
CType cf_objc_named_type(const char *name);
void cf_declare_objc_class(CfStr name);

uint16_t cf_register_fn_sig(FnSig sig);

static inline Token *cur_tok(void) { return &g_cf.tokens[cf_token_pos]; }
static inline uint16_t peek_kind(void) { return g_cf.tokens[cf_token_pos].kind; }
static inline uint32_t cur_line(void) { return g_cf.tokens[cf_token_pos].line; }

static inline CfStr tok_text(const Token *t) {
    return cf_str(g_cf.pp_buf + t->val, t->len);
}

static inline CfStr tok_name(const Token *t) {
    if (t->len >= CF_IDENT_SIZE) cf_die((int)t->line, "identifier exceeds %d bytes", CF_IDENT_SIZE - 1);
    return tok_text(t);
}

static inline bool tok_is_ident_eq(const Token *t, CfStr name) {
    return t->kind == TOK_IDENT && cf_str_eq(tok_text(t), name);
}

static inline void expect_tok(uint16_t kind, const char *what) {
    if (peek_kind() != kind) {
        /* AUDIT[GREY] C-18 (source): single-pass fail-fast cf_die ignores --max-errors/--recover-check */
        cf_die((int)cur_line(), "expected %s", what);
    }
    cf_token_pos++;
}

static inline CType make_type(uint16_t base) {
    CType t;
    memset(&t, 0, sizeof(t));
    t.base = base;
    return t;
}

/* The target's binary128 or x87 format where the host has it; elsewhere
 * double, marked where the target's format is another so that it stays out
 * of the ABI. */
static inline CType long_double_type(void) {
    if (cf_uses_quad()) return make_type(TY_F128);
    CType t = make_type(TY_F64);
    t.unsupported_long_double = cf_long_double_unsupported();
    return t;
}

static inline void reject_unsupported_long_double(CType t, const char *construct) {
    if (t.unsupported_long_double)
        cf_die((int)cur_line(), "long double %s is not supported: this target's long double is %s",
               construct, cf_unsupported_long_double_format());
}

/* The C machine word integer type (`long`, `size_t`, `ptrdiff_t`).  On ILP32
 * targets that is 32 bits even though 64-bit integers exist; on the 16-bit
 * DOS target it is the 16-bit int. */
static inline CType word_int_type(bool is_unsigned) {
    if (cf_target_int16()) return make_type(is_unsigned ? TY_U16 : TY_I16);
    if (cf_target_ilp32()) return make_type(is_unsigned ? TY_U32 : TY_I32);
    return make_type(is_unsigned ? TY_U64 : TY_I64);
}

/* The target's plain `int`/`unsigned int` type. */
static inline CType cf_int_type(bool is_unsigned) {
    if (cf_target_int16()) return make_type(is_unsigned ? TY_U16 : TY_I16);
    return make_type(is_unsigned ? TY_U32 : TY_I32);
}

/* Canonical CType for a wide integer on this target. */
static inline CType cf_wide_int_type(bool is_unsigned) {
    if (cf_target_int16()) return make_type(is_unsigned ? TY_U32 : TY_I32);
    return make_type(is_unsigned ? TY_U64 : TY_I64);
}

static inline void cf_qualify_const(CType *type) {
    if (type->ptr_depth < 31) type->const_quals |= 1u << type->ptr_depth;
}

static inline void cf_unqualify_const_top(CType *type) {
    if (type->ptr_depth < 31) type->const_quals &= ~(1u << type->ptr_depth);
}

static inline bool cf_const_qualified(CType type) {
    return type.ptr_depth < 31 && (type.const_quals & (1u << type.ptr_depth)) != 0;
}

static inline bool atomic_object(CType type) {
    return (!type.is_array || type.ptr_to_arr) && type.atomic_level == type.ptr_depth + 1;
}

static inline void qualify_atomic(CType *type) {
    if (type->atomic_level || type->is_array ||
        (!type->ptr_depth && (type->base == TY_VOID || type->base >= TY_F32)))
        cf_die((int)cur_line(), "_Atomic requires a single qualifier on an integer or pointer type");
    if ((g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64 &&
         g_cf.target_arch != ARCH_X86) || (g_cf.cli_flags & CLI_VERILOG))
        cf_die((int)cur_line(), "atomic objects require ARM64, x86-64 or IA-32");
    type->atomic_level = type->ptr_depth + 1;
}

static inline CType addr_of_type(CType t) {
    if (t.ptr_depth == UINT8_MAX || (t.is_array && t.ptr_to_arr == 15))
        cf_die((int)cur_line(), "pointer nesting is too deep");
    t.ptr_depth++;
    if (t.is_array) t.ptr_to_arr++;
    return t;
}

/* GNU __attribute__ or MSVC __declspec. */
static inline bool is_attribute(const Token *tok) {
    if (tok->kind != TOK_IDENT) return false;
    switch (tok->len) {
    case sizeof("__declspec") - 1:
        return memcmp(tok_text(tok).ptr, "__declspec", sizeof("__declspec") - 1) == 0;
    case sizeof("__attribute__") - 1:
        return memcmp(tok_text(tok).ptr, "__attribute__", sizeof("__attribute__") - 1) == 0;
    case sizeof("__attribute") - 1:
        return memcmp(tok_text(tok).ptr, "__attribute", sizeof("__attribute") - 1) == 0;
    default:
        return false;
    }
}

static inline void parse_attributes(DeclAttributes *attrs) {
    if (is_attribute(cur_tok())) cf_parse_gnu_attributes(attrs);
}

static inline bool is_string_token(const Token *t) {
    return t->kind == TOK_STR || t->kind == TOK_WSTR;
}

/* The element type of a string literal: char, or that of its prefix. */
static inline CType string_element_type(const Token *t) {
    if (t->kind == TOK_WSTR) return make_type((uint16_t)((uint64_t)t->val >> 32));
    return make_type(cf_char_is_unsigned() ? TY_U8 : TY_I8);
}

static inline uint32_t string_pool_offset(const Token *t) {
    return (uint32_t)t->val;
}

/* Code unit `i` of a string literal, its terminator included. */
static inline uint32_t string_unit(const Token *t, uint32_t i) {
    const uint8_t *units = (const uint8_t *)g_cf.str_pool + string_pool_offset(t);
    if (t->kind == TOK_STR) return units[i];
    uint32_t size = cf_type_size(string_element_type(t));
    units += (size_t)i * size;
    uint32_t value = 0;
    for (uint32_t j = 0; j < size; j++) {
        uint32_t byte = cf_target_big_endian() ? size - 1u - j : j;
        value |= (uint32_t)units[byte] << (8u * j);
    }
    return value;
}

static inline bool is_type_qualifier(uint16_t kind) {
    return kind == TOK_KW_CONST || kind == TOK_KW_RESTRICT || kind == TOK_KW_VOLATILE;
}

static inline bool is_function_type(CType type) {
    return type.fn_sig && !type.ptr_depth;
}

/* Index just past any attribute groups (`__attribute__((...))`) at `pos`. */
static inline uint32_t cf_skip_attribute_groups(uint32_t pos) {
    while (is_attribute(&g_cf.tokens[pos])) {
        pos++;
        if (g_cf.tokens[pos].kind == TOK_LPAREN) {
            int depth = 0;
            do {
                if (g_cf.tokens[pos].kind == TOK_EOF) break;
                if (g_cf.tokens[pos].kind == TOK_LPAREN) depth++;
                else if (g_cf.tokens[pos].kind == TOK_RPAREN) depth--;
                pos++;
            } while (depth > 0);
        }
    }
    return pos;
}

/* A parenthesized declarator: `(*...)` or `((...))`, optionally with a
 * leading attribute group: `(__attribute__((ms_abi)) *f)(...)`. */
static inline bool is_fn_ptr_declarator(void) {
    if (peek_kind() != TOK_LPAREN) return false;
    uint32_t next = cf_skip_attribute_groups(cf_token_pos + 1);
    return g_cf.tokens[next].kind == TOK_STAR || g_cf.tokens[next].kind == TOK_LPAREN;
}

static inline CType parse_type_spec(bool *out_is_extern, bool *out_is_static) {
    return cf_parse_type_spec_attrs(out_is_extern, out_is_static, NULL);
}

#endif
