/* C types, declarators and declaration attributes. */
#include "c_synth_internal.h"
#include "c_preprocess.h"
#include "c_virtual_decls.h"

#include <stdio.h>
#include <stdlib.h>

static CF_SCRATCH(CType, s_typedefs, MAX_TYPEDEFS);
static bool         s_enum_incomplete[MAX_TYPEDEFS];
static uint32_t     s_typedef_count;
static bool         s_warned_about_attributes;
/* Canonical `_Complex float/double/long double` records for this TU. */
static int          s_complex_ids[4] = {-1, -1, -1, -1};

typedef struct {
    uint16_t inner;
    uint8_t depth;
} VolatileQualifier;

static CF_SCRATCH(VolatileQualifier, s_volatile_quals, UINT16_MAX + 1u);
static uint16_t s_volatile_count;

bool cf_decl_has_volatile_types(void) {
    return s_volatile_count != 0;
}

bool cf_volatile_qualified(CType type) {
    return type.volatile_quals && s_volatile_quals[type.volatile_quals].depth == type.ptr_depth;
}

void cf_qualify_volatile(CType *type) {
    if (cf_volatile_qualified(*type)) return;
    for (uint16_t i = s_volatile_count; i; i--) {
        const VolatileQualifier *qualifier = &s_volatile_quals[i];
        if (qualifier->inner == type->volatile_quals && qualifier->depth == type->ptr_depth) {
            type->volatile_quals = i;
            return;
        }
    }
    if (s_volatile_count == UINT16_MAX) cf_die((int)cur_line(), "too many volatile-qualified types");
    s_volatile_quals[++s_volatile_count] = (VolatileQualifier){(uint16_t)type->volatile_quals, type->ptr_depth};
    type->volatile_quals = s_volatile_count;
}

void cf_unqualify_volatile(CType *type) {
    if (cf_volatile_qualified(*type)) type->volatile_quals = s_volatile_quals[type->volatile_quals].inner;
}

typedef struct {
    char name[10];
    uint8_t base;
} BuiltinTypedef;

/* Group by spelling length from six to nine bytes. */
static const BuiltinTypedef s_builtin_typedefs[][6] = {
    {{"int8_t", TY_I8}, {"size_t", TY_U64}},
    {{"uint8_t", TY_U8}, {"int16_t", TY_I16}, {"int32_t", TY_I32}, {"int64_t", TY_I64},
     {"ssize_t", TY_I64}},
    {{"uint16_t", TY_U16}, {"uint32_t", TY_U32}, {"uint64_t", TY_U64}, {"intptr_t", TY_I64}},
    {{"uintptr_t", TY_U64}, {"ptrdiff_t", TY_I64}},
};

static bool lookup_typedef(CfStr name, CType *type) {
    /* A declaration in this unit can override a built-in alias. */
    if (s_typedef_count) {
        int idx = cf_synth_find_symbol(SYM_TYPEDEF, name);
        if (idx >= 0) {
            *type = s_typedefs[idx];
            return true;
        }
    }
    if (cf_str_eq(name, CF_STR_LIT("bool"))) {
        *type = make_type(TY_BOOL);
        return true;
    }
    if (cf_str_eq(name, CF_STR_LIT("va_list")) ||
        cf_str_eq(name, CF_STR_LIT("__builtin_va_list"))) {
        *type = builtin_va_list_type();
        return true;
    }
    if (cf_str_eq(name, CF_STR_LIT("wchar_t"))) {
        uint32_t size = cf_wchar_size();
        bool uns = cf_wchar_is_unsigned();
        *type = make_type(size == 2 ? (uns ? TY_U16 : TY_I16)
                                    : (uns ? TY_U32 : TY_I32));
        return true;
    }
    if (cf_str_eq(name, CF_STR_LIT("wint_t"))) {
        *type = make_type(cf_wchar_size() == 2 ? TY_U16 : cf_wint_is_unsigned() ? TY_U32 : TY_I32);
        return true;
    }
    /* Half-precision storage types are approximated by float on targets
     * where the backend has no native 16-bit floating-point type. */
    if (cf_str_eq(name, CF_STR_LIT("_Float16")) ||
        cf_str_eq(name, CF_STR_LIT("__fp16"))) {
        *type = make_type(TY_F32);
        return true;
    }
    if (cf_str_eq(name, CF_STR_LIT("_Float32"))) {
        *type = make_type(TY_F32);
        return true;
    }
    if (cf_str_eq(name, CF_STR_LIT("_Float64"))) {
        *type = make_type(TY_F64);
        return true;
    }
    if (cf_str_eq(name, CF_STR_LIT("_Float128")) ||
        cf_str_eq(name, CF_STR_LIT("__float128"))) {
        *type = long_double_type();
        return true;
    }
    /* Common BSD/GNU shorthand aliases used by legacy code. */
    if (cf_str_eq(name, CF_STR_LIT("ulong"))) {
        *type = make_type(cf_long_size() == 8 ? TY_U64 : TY_U32);
        return true;
    }
    if (cf_str_eq(name, CF_STR_LIT("uint"))) {
        *type = cf_int_type(true);
        return true;
    }
    if (cf_str_eq(name, CF_STR_LIT("ushort"))) {
        *type = make_type(TY_U16);
        return true;
    }
    if (name.len < 6 || name.len > 9 || name.ptr[name.len - 2] != '_' || name.ptr[name.len - 1] != 't')
        return false;
    const BuiltinTypedef *aliases = s_builtin_typedefs[name.len - 6];
    for (size_t i = 0; i < sizeof(s_builtin_typedefs[0]) / sizeof(*aliases) && aliases[i].base; i++) {
        if (memcmp(name.ptr, aliases[i].name, name.len) == 0) {
            uint8_t base = aliases[i].base;
            if (cf_target_ilp32()) {
                if (cf_str_eq(name, CF_STR_LIT("size_t")) ||
                    cf_str_eq(name, CF_STR_LIT("uintptr_t")))
                    base = TY_U32;
                else if (cf_str_eq(name, CF_STR_LIT("ssize_t")) ||
                         cf_str_eq(name, CF_STR_LIT("intptr_t")) ||
                         cf_str_eq(name, CF_STR_LIT("ptrdiff_t")))
                    base = TY_I32;
                else if (cf_str_eq(name, CF_STR_LIT("wchar_t")))
                    base = TY_I16;
            } else if (cf_target_int16() || cf_target_pdp11() ||
                       g_cf.target_arch == ARCH_6809) {
                /* 16-bit targets: size_t and pointers are 16 bits wide. */
                if (cf_str_eq(name, CF_STR_LIT("size_t")) ||
                    cf_str_eq(name, CF_STR_LIT("uintptr_t")))
                    base = TY_U16;
                else if (cf_str_eq(name, CF_STR_LIT("ssize_t")) ||
                         cf_str_eq(name, CF_STR_LIT("intptr_t")) ||
                         cf_str_eq(name, CF_STR_LIT("ptrdiff_t")))
                    base = TY_I16;
                else if (cf_str_eq(name, CF_STR_LIT("wchar_t")))
                    base = TY_U16;
            }
            *type = make_type(base);
            return true;
        }
    }
    return false;
}

void cf_decl_reset(void) {
    s_typedef_count = 0;
    memset(s_enum_incomplete, 0, sizeof(s_enum_incomplete));
    s_volatile_count = 0;
    s_warned_about_attributes = false;
    s_complex_ids[0] = s_complex_ids[1] = s_complex_ids[2] = s_complex_ids[3] = -1;
}

bool cf_decl_warned_about_attributes(void) {
    return s_warned_about_attributes;
}

/* Array decay yields a pointer to the element, which may itself be an array. */
CType cf_ptr_to(CType t) {
    return addr_of_type(t.is_array && !t.ptr_to_arr ? cf_array_element(t) : t);
}

CType cf_deref_type(CType t) {
    if (t.is_array && !t.ptr_to_arr) return cf_array_element(t);
    if (t.ptr_depth) {
        if (atomic_object(t)) t.atomic_level = 0;
        cf_unqualify_volatile(&t);
        t.ptr_depth--;
        if (t.ptr_depth < 31) t.const_quals &= (1u << (t.ptr_depth + 1)) - 1u;
        if (t.ptr_to_arr) t.ptr_to_arr--;
        return t;
    }
    cf_die((int)cur_line(), "cannot dereference non-pointer type");
    return t;
}

void cf_decl_apply_dims(CType *ty, uint32_t length) {
    if (ty->ptr_to_arr) cf_die((int)cur_line(), "array of pointers to arrays is unsupported");
    if (ty->is_array) ty->inner_shape = cf_array_dimension(ty->array_len, ty->inner_shape, (int)cur_line());
    ty->is_array = 1;
    ty->array_len = length;
}

/* Compatibility of two declarations of the same object or parameter (C99
 * 6.2.7).  An omitted array bound is completed by a later declaration and is
 * therefore compatible with any bound. */
bool cf_type_compatible(CType a, CType b) {
    if (a.base != b.base || a.ptr_depth != b.ptr_depth ||
        a.is_array != b.is_array || a.ptr_to_arr != b.ptr_to_arr ||
        a.atomic_level != b.atomic_level || a.fn_sig != b.fn_sig)
        return false;
    if (!a.is_array) return true;
    if (a.array_len && b.array_len && a.array_len != b.array_len) return false;
    if (a.inner_shape == b.inner_shape) return true;
    CF_CHECK_STACK();
    return cf_type_compatible(cf_array_element(a), cf_array_element(b));
}

static void add_typedef(CfStr name, CType t) {
    int idx = s_typedef_count ? cf_synth_find_symbol(SYM_TYPEDEF, name) : -1;
    /* An inner typedef shadows a visible outer one with a fresh slot; the
     * outer alias stays intact for the enclosing scope. */
    if (idx >= 0 && cf_synth_in_block_scope() &&
        !cf_synth_symbol_in_current_scope(SYM_TYPEDEF, name))
        idx = -1;
    if (idx < 0) {
        if (s_typedef_count >= MAX_TYPEDEFS) cf_die((int)cur_line(), "too many typedefs");
        idx = (int)s_typedef_count++;
        cf_synth_add_symbol(SYM_TYPEDEF, idx, name);
    }
    s_typedefs[idx] = t;
}

CType cf_objc_named_type(const char *name) {
    CType t;
    if (!lookup_typedef(cf_str_cstr(name), &t)) cf_die(cur_line(), "missing Objective-C type '%s'", name);
    return t;
}

void cf_declare_objc_class(CfStr name) {
    if (s_typedef_count && cf_synth_find_symbol(SYM_TYPEDEF, name) >= 0)
        cf_die(cur_line(), "duplicate Objective-C class name");
    add_typedef(name, (CType){.base = TY_VOID});
}

/* Only a block-scope automatic object may take a run-time bound; every other
 * declarator context (parameters, members, typedefs, globals, static storage)
 * still requires a constant expression. */
bool cf_array_bound_vla_allowed;
static bool s_pending_vla_bound;
static uint32_t s_pending_vla_start;

bool cf_take_array_bound_vla(uint32_t *bound_start) {
    bool pending = s_pending_vla_bound;
    s_pending_vla_bound = false;
    if (pending && bound_start) *bound_start = s_pending_vla_start;
    return pending;
}

bool cf_parse_array_dimensions(CType *type, bool parameter) {
    bool volatile_pointer = false;
    uint32_t lengths[64];
    size_t count = 0;
    while (peek_kind() == TOK_LBRACK) {
        if (count == sizeof(lengths) / sizeof(*lengths))
            cf_die((int)cur_line(), "too many array dimensions");
        cf_token_pos++;
        bool minimum = false;
        if (parameter && !count) {
            while (is_type_qualifier(peek_kind()) || (!minimum && peek_kind() == TOK_KW_STATIC)) {
                if (peek_kind() == TOK_KW_STATIC) minimum = true;
                if (peek_kind() == TOK_KW_VOLATILE) volatile_pointer = true;
                cf_token_pos++;
            }
        }
        if (minimum && peek_kind() == TOK_RBRACK)
            cf_die((int)cur_line(), "static array parameter requires a bound");
        if (count && peek_kind() == TOK_RBRACK)
            cf_die((int)cur_line(), "only the outer array dimension can omit its size");
        if (parameter && !count && peek_kind() == TOK_STAR) {
            /* `T x[qualifiers *]` is a variably modified parameter type with
             * an unspecified bound; it adjusts to a pointer just like T x[]. */
            if (minimum)
                cf_die((int)cur_line(), "static array parameter requires a bound");
            cf_token_pos++;
            expect_tok(TOK_RBRACK, "']' after '*' array parameter");
            lengths[count++] = 0;
            continue;
        }
        if (peek_kind() == TOK_RBRACK) {
            lengths[count++] = 0;
        } else {
            uint32_t start = cf_token_pos;
            bool previous = cf_const_expr_in_array_bound(true);
            cf_array_bound_probe_begin();
            int64_t bound = cf_parse_const_expr();
            bool variable = cf_array_bound_probe_end();
            (void)cf_const_expr_in_array_bound(previous);
            if (variable) {
                /* Hand the bound back unevaluated: the declaration path
                 * synthesizes it where the object is defined. */
                if (!cf_array_bound_vla_allowed)
                    cf_die((int)cur_line(), "a variable-length array is only supported "
                                            "for an automatic block-scope object");
                if (count)
                    cf_die((int)cur_line(), "only the outermost array dimension may "
                                            "have a run-time bound");
                s_pending_vla_bound = true;
                s_pending_vla_start = start;
                cf_token_pos = start;
                lengths[count++] = 0;
                break;
            }
            if (bound < 0 || bound > (int64_t)UINT32_MAX)
                cf_die((int)cur_line(), "array bound %lld out of range", (long long)bound);
            lengths[count++] = (uint32_t)bound;
        }
        expect_tok(TOK_RBRACK, "']'");
    }
    while (count) cf_decl_apply_dims(type, lengths[--count]);
    return volatile_pointer;
}

uint32_t cf_required_alignment(CType type) {
    /* An array's alignment is its element's, whatever its bound (flexible
     * trailing arrays such as crypto_tfm.__crt_ctx[] included); only an
     * incomplete element type is rejected. */
    if (type.is_array && !type.ptr_to_arr)
        return cf_required_alignment(cf_array_element(type));
    if (!type.ptr_depth && (type.base == TY_VOID ||
         (type.base >= TY_STRUCT_BASE && !type_record(type)->defined)))
        cf_die((int)cur_line(), "alignof requires a complete object type");
    return cf_type_align(type);
}

uint8_t cf_merge_visibility(uint8_t old, uint8_t next) {
    if (old && next && old != next) cf_die((int)cur_line(), "conflicting visibility attributes");
    return next ? next : old;
}

static uint8_t parse_visibility(void) {
    expect_tok(TOK_LPAREN, "'(' after visibility");
    if (peek_kind() != TOK_STR) cf_die((int)cur_line(), "visibility expects a string");
    CfStr name = cf_c_metadata_text(cur_tok());
    cf_token_pos++;
    expect_tok(TOK_RPAREN, "')' after visibility");
    if (cf_str_eq(name, CF_STR_LIT("default"))) return VIS_DEFAULT;
    if (cf_str_eq(name, CF_STR_LIT("hidden"))) return VIS_HIDDEN;
    if (cf_str_eq(name, CF_STR_LIT("protected"))) return VIS_PROTECTED;
    if (cf_str_eq(name, CF_STR_LIT("internal"))) return VIS_INTERNAL;
    cf_die((int)cur_line(), "unknown visibility '%.*s'", CF_STR_FMT(name));
    return VIS_UNSET;
}

/* Register variable asm label: asm("rsp") after a declarator name.
 * Returns the x86 physical register number, or -1 when absent. */
int cf_parse_register_asm_label(void) {
    if (!tok_is_ident_eq(cur_tok(), CF_STR_LIT("asm")) &&
        !tok_is_ident_eq(cur_tok(), CF_STR_LIT("__asm__")) &&
        !tok_is_ident_eq(cur_tok(), CF_STR_LIT("__asm")))
        return -1;
    cf_token_pos++;
    expect_tok(TOK_LPAREN, "'(' after asm");
    if (peek_kind() != TOK_STR)
        cf_die((int)cur_line(), "register asm label expects a string");
    CfStr name = cf_c_metadata_text(cur_tok());
    cf_token_pos++;
    expect_tok(TOK_RPAREN, "')' after register asm label");
    while (name.len && name.ptr[0] == '%') { name.ptr++; name.len--; }
    if (g_cf.target_arch != ARCH_X64 && g_cf.target_arch != ARCH_X86)
        cf_die((int)cur_line(), "register asm variables are not supported on this target yet");
    static const struct { const char *n; int r; } regs[] = {
        {"rax",0},{"rcx",1},{"rdx",2},{"rbx",3},{"rsp",4},{"rbp",5},{"rsi",6},{"rdi",7},
        {"eax",0},{"ecx",1},{"edx",2},{"ebx",3},{"esp",4},{"ebp",5},{"esi",6},{"edi",7},
        {"r8",8},{"r9",9},{"r10",10},{"r11",11},{"r12",12},{"r13",13},{"r14",14},{"r15",15},
        {"r8d",8},{"r9d",9},{"r10d",10},{"r11d",11},{"r12d",12},{"r13d",13},{"r14d",14},{"r15d",15},
        {"ax",0},{"cx",1},{"dx",2},{"bx",3},{"sp",4},{"bp",5},{"si",6},{"di",7},
        {"al",0},{"cl",1},{"dl",2},{"bl",3},{"sil",6},{"dil",7},
        {"r8w",8},{"r9w",9},{"r10w",10},{"r11w",11},{"r12w",12},{"r13w",13},{"r14w",14},{"r15w",15},
        {"r8b",8},{"r9b",9},{"r10b",10},{"r11b",11},{"r12b",12},{"r13b",13},{"r14b",14},{"r15b",15},
    };
    for (size_t i = 0; i < sizeof(regs) / sizeof(regs[0]); i++)
        if (cf_str_eq(name, cf_str_cstr(regs[i].n))) return regs[i].r;
    cf_die((int)cur_line(), "unknown register '%.*s' in register asm label", CF_STR_FMT(name));
    return -1;
}

static void parse_alignment_spec(DeclAttributes *attrs, bool standard) {
    expect_tok(TOK_LPAREN, "'(' before alignment");
    int64_t value = standard && cf_is_type_start(cf_token_pos) ? (int64_t)cf_required_alignment(cf_parse_type_name())
                                                    : cf_parse_const_expr();
    expect_tok(TOK_RPAREN, "')' after alignment");
    if (standard && value == 0) return;
    int limit = 1 << 20;
    if (value < 1 || value > limit || (value & (value - 1)))
        cf_die((int)cur_line(), "alignment must be a power of two from 1 to %d", limit);
    if (value > (int64_t)attrs->alignment) attrs->alignment = (uint32_t)value;
}

static void parse_nonnull(DeclAttributes *attrs) {
    if (peek_kind() != TOK_LPAREN) {
        attrs->nonnull_all = true;
        return;
    }
    cf_token_pos++;
    if (peek_kind() == TOK_RPAREN) {
        cf_token_pos++;
        attrs->nonnull_all = true;
        return;
    }
    for (;;) {
        int64_t index = cf_parse_const_expr();
        if (index >= 1 && index <= MAX_CALL_ARGS) {
            unsigned param = (unsigned)index - 1;
            attrs->nullability.nonnull_params[param / 64] |= UINT64_C(1) << (param % 64);
        }
        if (peek_kind() != TOK_COMMA) break;
        cf_token_pos++;
    }
    expect_tok(TOK_RPAREN, "')' after nonnull arguments");
}

static void skip_attribute_arguments(void) {
    if (peek_kind() != TOK_LPAREN) return;
    unsigned depth = 1;
    cf_token_pos++;
    while (depth) {
        uint16_t k = peek_kind();
        if (k == TOK_EOF) cf_die((int)cur_line(), "unterminated attribute arguments");
        if (k == TOK_LPAREN) depth++;
        else if (k == TOK_RPAREN) depth--;
        cf_token_pos++;
    }
}

static bool is_ignored_declspec(CfStr name) {
    static const char *const ignored[] = {
        "dllexport", "noreturn", "nothrow", "restrict", "noalias", "selectany", "deprecated",
        "allocator", "novtable", "safebuffers", "no_sanitize_address", "empty_bases", "spectre",
    };
    for (size_t i = 0; i < sizeof(ignored) / sizeof(ignored[0]); i++)
        if (cf_str_eq(name, cf_str_cstr(ignored[i]))) return true;
    return false;
}

/* MSVC's __declspec(a b(...), c): space- or comma-separated attributes. */
static void parse_declspec(DeclAttributes *attrs) {
    cf_token_pos++;
    expect_tok(TOK_LPAREN, "'(' after __declspec");
    while (peek_kind() != TOK_RPAREN) {
        const Token *attribute = cur_tok();
        if (attribute->kind != TOK_IDENT &&
            (attribute->kind < TOK_KW_VOID || attribute->kind > TOK_KW_NULL))
            cf_die((int)attribute->line, "expected __declspec attribute name");
        CfStr name = tok_name(attribute);
        cf_token_pos++;
        if (cf_str_eq(name, CF_STR_LIT("align"))) {
            if (!attrs) cf_die((int)attribute->line, "__declspec(align) is not allowed here");
            parse_alignment_spec(attrs, false);
            attrs->declspec_alignment = attrs->alignment;
        } else if (cf_str_eq(name, CF_STR_LIT("noinline"))) {
            if (attrs) attrs->no_inline = true;
        } else if (cf_str_eq(name, CF_STR_LIT("dllimport"))) {
            if (attrs) attrs->dll_import = true;
        } else if (is_ignored_declspec(name)) {
            skip_attribute_arguments();
        } else {
            cf_die((int)attribute->line, "unsupported __declspec attribute '%.*s'", CF_STR_FMT(name));
        }
        if (peek_kind() == TOK_COMMA) cf_token_pos++;
    }
    expect_tok(TOK_RPAREN, "')' after __declspec");
}

void cf_parse_gnu_attributes(DeclAttributes *attrs) {
    do {
        if (tok_is_ident_eq(cur_tok(), CF_STR_LIT("__declspec"))) {
            parse_declspec(attrs);
            continue;
        }
        cf_token_pos++;
        expect_tok(TOK_LPAREN, "'(' after __attribute__");
        expect_tok(TOK_LPAREN, "'(' before attribute list");
        while (peek_kind() != TOK_RPAREN) {
            const Token *attribute = cur_tok();
            if (attribute->kind != TOK_IDENT &&
                (attribute->kind < TOK_KW_VOID || attribute->kind > TOK_KW_NULL))
                cf_die((int)attribute->line, "expected attribute name");
            CfStr name = tok_name(attribute);
            if (name.len > 4 && !memcmp(name.ptr, "__", 2) &&
                !memcmp(name.ptr + name.len - 2, "__", 2))
                name = cf_str(name.ptr + 2, name.len - 4);
            cf_token_pos++;
            if (cf_str_eq(name, CF_STR_LIT("cleanup")) && attrs) {
                expect_tok(TOK_LPAREN, "'(' after cleanup");
                if (peek_kind() != TOK_IDENT)
                    cf_die((int)cur_line(), "cleanup attribute expects a function name");
                CfStr cfn = tok_name(cur_tok());
                cf_token_pos++;
                expect_tok(TOK_RPAREN, "')' after cleanup function");
                if (cfn.len >= 128)
                    cf_die((int)cur_line(), "cleanup function name too long");
                char tmp[128];
                memcpy(tmp, cfn.ptr, cfn.len);
                tmp[cfn.len] = 0;
                attrs->cleanup_fn = cf_store_literal(tmp, cfn.len + 1) + 1;
            } else if (cf_str_eq(name, CF_STR_LIT("aligned")) && attrs) {
                parse_alignment_spec(attrs, false);
            } else if (cf_str_eq(name, CF_STR_LIT("transparent_union")) && attrs) {
                attrs->transparent_union = true;
            } else if (cf_str_eq(name, CF_STR_LIT("packed")) && attrs) {
                attrs->packed = true;
            } else if (cf_str_eq(name, CF_STR_LIT("visibility")) && attrs) {
                attrs->visibility = cf_merge_visibility(attrs->visibility, parse_visibility());
            } else if (cf_str_eq(name, CF_STR_LIT("weak")) &&
                       ((g_cf.cli_flags & CLI_HOSTED_OBJ) || (cf_target_windows() && cf_link_active()) ||
                        (cf_target_darwin() && g_cf.target_arch == ARCH_X64 && (g_cf.cli_flags & CLI_HOSTED_EXE)))) {
                if (attrs) attrs->weak = true;
            } else if (cf_str_eq(name, CF_STR_LIT("noinline"))) {
                if (attrs) attrs->no_inline = true;
            } else if (cf_str_eq(name, CF_STR_LIT("always_inline"))) {
                if (attrs) { attrs->inline_hint = true; attrs->always_inline = true; }
            } else if (cf_str_eq(name, CF_STR_LIT("pure"))) {
                if (attrs) attrs->pure = true;
            } else if (cf_str_eq(name, CF_STR_LIT("interrupt"))) {
                if (attrs) attrs->interrupt = true;
                if (peek_kind() == TOK_LPAREN) {
                    cf_token_pos++;
                    if (peek_kind() != TOK_STR)
                        cf_die((int)cur_line(), "interrupt attribute expects a string kind");
                    CfStr kind = cf_c_metadata_text(cur_tok());
                    cf_token_pos++;
                    expect_tok(TOK_RPAREN, "')' after interrupt kind");
                    if (attrs) {
                        if (cf_str_eq(kind, CF_STR_LIT("irq"))) attrs->interrupt_kind = 1;
                        else if (cf_str_eq(kind, CF_STR_LIT("undef"))) attrs->interrupt_kind = 2;
                        else if (cf_str_eq(kind, CF_STR_LIT("svc"))) attrs->interrupt_kind = 3;
                        else if (cf_str_eq(kind, CF_STR_LIT("abt"))) attrs->interrupt_kind = 4;
                        else if (cf_str_eq(kind, CF_STR_LIT("sync"))) attrs->interrupt_kind = 5;
                        else cf_die((int)cur_line(), "unknown interrupt kind '%.*s'", CF_STR_FMT(kind));
                    }
                }
            } else if (cf_str_eq(name, CF_STR_LIT("dllimport"))) {
                if (attrs) attrs->dll_import = true;
            } else if (cf_str_eq(name, CF_STR_LIT("nonnull")) && attrs) {
                parse_nonnull(attrs);
            } else if (cf_str_eq(name, CF_STR_LIT("returns_nonnull")) && attrs &&
                       peek_kind() != TOK_LPAREN) {
                attrs->nullability.returns_nonnull = true;
            } else if (cf_str_eq(name, CF_STR_LIT("alias")) && attrs) {
                expect_tok(TOK_LPAREN, "'(' after alias");
                if (peek_kind() != TOK_STR)
                    cf_die((int)attribute->line, "alias attribute expects a string literal");
                CfStr text = cf_c_metadata_text(cur_tok());
                cf_token_pos++;
                expect_tok(TOK_RPAREN, "')' after alias target");
                if (!text.len)
                    cf_die((int)attribute->line, "empty alias target");
                attrs->alias_target = (uint32_t)(text.ptr - g_cf.str_pool) + 1;
            } else if (cf_str_eq(name, CF_STR_LIT("section")) && attrs) {
                expect_tok(TOK_LPAREN, "'(' after section");
                if (peek_kind() != TOK_STR)
                    cf_die((int)attribute->line, "section attribute expects a string literal");
                CfStr text = cf_c_metadata_text(cur_tok());
                cf_token_pos++;
                expect_tok(TOK_RPAREN, "')' after section name");
                if (!text.len)
                    cf_die((int)attribute->line, "empty section name");
                for (size_t i = 0; i < text.len; i++) {
                    unsigned char c = (unsigned char)text.ptr[i];
                    if (c < 0x20 || c == '"' || c == '\\')
                        cf_die((int)attribute->line, "invalid character in section name");
                }
                uint32_t off = (uint32_t)(text.ptr - g_cf.str_pool) + 1;
                if (attrs->section &&
                    strcmp(g_cf.str_pool + off - 1, g_cf.str_pool + attrs->section - 1) != 0)
                    cf_die((int)attribute->line, "conflicting section attributes");
                attrs->section = off;
            } else {
                if (!(cf_str_eq(name, CF_STR_LIT("unused")) ||
                      cf_str_eq(name, CF_STR_LIT("deprecated")) ||
                      cf_str_eq(name, CF_STR_LIT("warn_unused_result")) ||
                      cf_str_eq(name, CF_STR_LIT("format")) ||
                      cf_str_eq(name, CF_STR_LIT("nonnull")) ||
                      cf_str_eq(name, CF_STR_LIT("returns_nonnull")) ||
                      cf_str_eq(name, CF_STR_LIT("nothrow")) ||
                      cf_str_eq(name, CF_STR_LIT("dllexport")) ||
                      cf_str_eq(name, CF_STR_LIT("malloc")) ||
                      cf_str_eq(name, CF_STR_LIT("alloc_size")) ||
                      cf_str_eq(name, CF_STR_LIT("pure")) ||
                      cf_str_eq(name, CF_STR_LIT("alias")) ||
                       cf_str_eq(name, CF_STR_LIT("section")) ||
                      /* Accepted because they do not change code generation
                       * here: control flow never falls out of a `noreturn`
                       * function, `used` only controls pruning, and
                       * `always_inline` matches the default inliner. */
                      cf_str_eq(name, CF_STR_LIT("noreturn")) ||
                      cf_str_eq(name, CF_STR_LIT("used")) ||
                      cf_str_eq(name, CF_STR_LIT("always_inline")) ||
                      /* Ignored uniformly for both definitions and calls, so
                       * caller and callee still agree on the cdecl ABI. */
                      cf_str_eq(name, CF_STR_LIT("regparm")))) {
                    s_warned_about_attributes = true;
                    fprintf(stderr, "cfabric: line %u: warning: ignoring unsupported declaration attribute '%.*s'\n",
                            attribute->line, CF_STR_FMT(name));
                }
                skip_attribute_arguments();
            }
            if (peek_kind() != TOK_COMMA) break;
            cf_token_pos++;
        }
        expect_tok(TOK_RPAREN, "')' after attribute list");
        expect_tok(TOK_RPAREN, "')' after __attribute__");
    } while (is_attribute(cur_tok()));
}

bool cf_is_type_start(uint32_t pos) {
    uint16_t k = g_cf.tokens[pos].kind;
    switch (k) {
    case TOK_KW_VOID: case TOK_KW_BOOL: case TOK_KW_CHAR: case TOK_KW_SHORT:
    case TOK_KW_INT: case TOK_KW_LONG: case TOK_KW_SIGNED: case TOK_KW_UNSIGNED:
    case TOK_KW_FLOAT: case TOK_KW_DOUBLE: case TOK_KW_STRUCT: case TOK_KW_UNION:
    case TOK_KW_ENUM: case TOK_KW_CONST: case TOK_KW_STATIC: case TOK_KW_EXTERN: case TOK_VIRTUAL_EXTERN:
    case TOK_KW_INLINE: case TOK_KW_RESTRICT: case TOK_KW_VOLATILE:
    case TOK_KW_REGISTER: case TOK_KW_ATOMIC: case TOK_KW_ALIGNAS:
    case TOK_KW_COMPLEX:
        return true;
    case TOK_IDENT: {
        CfStr name = tok_name(&g_cf.tokens[pos]);
        CType type;
        return is_attribute(&g_cf.tokens[pos]) ||
               ((cf_str_eq(name, CF_STR_LIT("typeof")) || cf_str_eq(name, CF_STR_LIT("__typeof__")) ||
                 cf_str_eq(name, CF_STR_LIT("__typeof"))) &&
                g_cf.tokens[pos + 1].kind == TOK_LPAREN) ||
               cf_str_eq(name, CF_STR_LIT("_Thread_local")) ||
               cf_str_eq(name, CF_STR_LIT("__thread")) ||
               (g_cf.c_std == 23 && (cf_str_eq(name, CF_STR_LIT("thread_local")) ||
                                     cf_str_eq(name, CF_STR_LIT("constexpr")) ||
                                     cf_str_eq(name, CF_STR_LIT("_BitInt")))) ||
               cf_str_eq(name, CF_STR_LIT("_Noreturn")) ||
               (cf_str_eq(name, CF_STR_LIT("__extension__")) &&
                (g_cf.tokens[pos + 1].kind == TOK_KW_TYPEDEF ||
                 cf_is_type_start(pos + 1))) ||
               cf_str_eq(name, CF_STR_LIT("__auto_type")) ||
               cf_str_eq(name, CF_STR_LIT("__int128")) ||
               cf_str_eq(name, CF_STR_LIT("__int128_t")) ||
               cf_str_eq(name, CF_STR_LIT("__uint128_t")) ||
               cf_str_eq(name, CF_STR_LIT("auto")) ||
               (lookup_typedef(name, &type) && cf_synth_find_local(name) < 0);
    }
    default:
        return false;
    }
}

/* Merge declarator-prefix attributes into the object's attributes: set
 * fields override, alignment keeps the maximum, flags accumulate. */
static void merge_declarator_attrs(DeclAttributes *dst, const DeclAttributes *src) {
    if (src->section) dst->section = src->section;
    if (src->alias_target) dst->alias_target = src->alias_target;
    if (src->cleanup_fn && !dst->cleanup_fn) dst->cleanup_fn = src->cleanup_fn;
    if (src->alignment > dst->alignment) dst->alignment = src->alignment;
    if (src->declspec_alignment) dst->declspec_alignment = src->declspec_alignment;
    if (src->visibility) dst->visibility = src->visibility;
    dst->packed |= src->packed;
    dst->no_inline |= src->no_inline;
    dst->inline_hint |= src->inline_hint;
    dst->always_inline |= src->always_inline;
    dst->pure |= src->pure;
    dst->interrupt |= src->interrupt;
    if (src->interrupt_kind) dst->interrupt_kind = src->interrupt_kind;
    dst->weak |= src->weak;
    dst->thread_local |= src->thread_local;
    dst->dll_import |= src->dll_import;
    dst->nonnull_all |= src->nonnull_all;
    if (src->asm_reg) dst->asm_reg = src->asm_reg;
}

void cf_parse_pointer_stars(CType *type, DeclAttributes *attrs) {
    /* Attribute groups between the pointer stars (or after the last star,
     * before the declarator name) belong to the declared object, exactly
     * like attribute groups after the name: collect them into *attrs when
     * the caller provides one instead of discarding them.  This is the
     * `static void *__used __section(".discard.addressable") name` form.
     * Groups after a non-final star apply to the intermediate pointer
     * type, not the object, so they are discarded (as GCC does). */
    while (tok_is_ident_eq(cur_tok(), CF_STR_LIT("__seg_gs")) ||
           tok_is_ident_eq(cur_tok(), CF_STR_LIT("__seg_fs")))
        cf_token_pos++;
    while (peek_kind() == TOK_STAR) {
        cf_token_pos++;
        *type = addr_of_type(*type);
        while (is_type_qualifier(peek_kind()) || peek_kind() == TOK_KW_ATOMIC ||
               tok_is_ident_eq(cur_tok(), CF_STR_LIT("__seg_gs")) ||
               tok_is_ident_eq(cur_tok(), CF_STR_LIT("__seg_fs"))) {
            if (peek_kind() == TOK_KW_ATOMIC) qualify_atomic(type);
            if (peek_kind() == TOK_KW_VOLATILE) cf_qualify_volatile(type);
            if (peek_kind() == TOK_KW_CONST) cf_qualify_const(type);
            cf_token_pos++;
        }
        if (attrs) {
            DeclAttributes tmp = {0};
            uint32_t line = cur_line();
            parse_attributes(&tmp);
            if (tmp.declspec_alignment)
                cf_die((int)line, "__declspec(align) is not allowed here");
            if (peek_kind() != TOK_STAR) merge_declarator_attrs(attrs, &tmp);
        } else {
            parse_attributes(NULL);
        }
    }
}

static bool resolve_virtual_type(VirtualDeclType spec, CType *type) {
    static const CfStr aliases[] = {
        CF_STR_INIT("size_t"), CF_STR_INIT("ssize_t"), CF_STR_INIT("FILE"),
        CF_STR_INIT("va_list"), CF_STR_INIT("wchar_t"), CF_STR_INIT("int32_t"),
        CF_STR_INIT("uint32_t"), CF_STR_INIT("int64_t"), CF_STR_INIT("uint64_t"),
    };
    if (spec.base < TY_STRUCT_BASE) {
        /* Virtual prototypes spell plain `int`/`unsigned int` as TY_I32/TY_U32. */
        if (cf_target_int16() && (spec.base == TY_I32 || spec.base == TY_U32))
            *type = cf_int_type(spec.base == TY_U32);
        else
            *type = make_type(spec.base);
    } else if (spec.base == VTYPE_LONG_DOUBLE) {
        *type = long_double_type();
    } else {
        if (!lookup_typedef(aliases[spec.base - VTYPE_SIZE], type)) return false;
        if (type->is_array || type->fn_sig || type->atomic_level ||
            type->ptr_depth > UINT8_MAX - spec.stars) return false;
    }
    type->ptr_depth += spec.stars;
    return true;
}

bool cf_virtual_signature(const VirtualPrototype *proto, FnSig *sig) {
    if (!resolve_virtual_type(proto->result, &sig->ret_type)) return false;
    CType params[sizeof(proto->params) / sizeof(*proto->params)];
    for (uint8_t i = 0; i < proto->num_params; i++) {
        if (!resolve_virtual_type(proto->params[i], &params[i])) return false;
    }
    sig->num_params = proto->num_params;
    sig->is_variadic = proto->variadic;
    sig->no_prototype = 0;
    sig->param_offset = 0;
    if (sig->num_params) {
        sig->param_offset = cf_reserve_param_types(sig->num_params);
        memcpy(g_cf.param_types + sig->param_offset, params, sig->num_params * sizeof(*params));
    }
    return true;
}

static bool same_fn_param_types(FnSig a, FnSig b) {
    if (!a.num_params || a.param_offset == b.param_offset) return true;
    const CType *left = g_cf.param_types + a.param_offset;
    const CType *right = g_cf.param_types + b.param_offset;
    if (!memcmp(left, right, a.num_params * sizeof(*left))) return true;
    if (!cf_decl_has_volatile_types()) return false;
    for (uint8_t i = 0; i < a.num_params; i++) {
        CType l = left[i], r = right[i];
        cf_unqualify_volatile(&l);
        cf_unqualify_volatile(&r);
        if (memcmp(&l, &r, sizeof(l))) return false;
    }
    return true;
}

uint16_t cf_register_fn_sig(FnSig sig) {
    for (uint32_t i = 0; i < g_cf.fn_sig_count; i++) {
        const FnSig *entry = &g_cf.fn_sigs[i];
        if (entry->num_params == sig.num_params && entry->is_variadic == sig.is_variadic &&
            entry->no_prototype == sig.no_prototype &&
            memcmp(&entry->ret_type, &sig.ret_type, sizeof(CType)) == 0 &&
            same_fn_param_types(*entry, sig)) {
            return (uint16_t)(i + 1);
        }
    }
    return cf_append_fn_sig(sig, (int)cur_line());
}

static CType parse_declarator_suffix(CType type, CfStr *names);
static CType parse_group_declarator(CType type, CfStr *out_name, CfStr *names);

CfStr cf_parse_declarator_name(CType *type, bool parameter) {
    uint32_t first = cf_token_pos;
    while (peek_kind() == TOK_LPAREN) cf_token_pos++;
    uint32_t parens = cf_token_pos - first;
    if (peek_kind() != TOK_IDENT) {
        cf_token_pos = first;
        return (CfStr){0};
    }
    CfStr name = tok_name(cur_tok());
    cf_token_pos++;
    /* A parenthesized declarator may carry its array suffix inside the
     * parentheses: `static const char *(azHelp[])`.  Apply it to the type
     * before closing the grouping parens. */
    if (peek_kind() == TOK_LBRACK) cf_parse_array_dimensions(type, parameter);
    while (parens--) expect_tok(TOK_RPAREN, "')' after declarator name");
    return name;
}

FnSig cf_parse_fn_parameters(CType ret_ty, CfStr *names) {
    CF_CHECK_STACK();
    if (is_function_type(ret_ty)) {
        /* The declarator name is already consumed.  A function-typedef base
         * type (`typedef int F(int); F f, g;`) ends the declarator at ';',
         * ',', ')' (abstract/grouped), or at an attribute/asm label that the
         * caller consumes before checking those terminators. */
        bool done = peek_kind() == TOK_SEMI || peek_kind() == TOK_COMMA || peek_kind() == TOK_RPAREN ||
                    (peek_kind() == TOK_IDENT && is_attribute(cur_tok())) ||
                    tok_is_ident_eq(cur_tok(), CF_STR_LIT("asm")) ||
                    tok_is_ident_eq(cur_tok(), CF_STR_LIT("__asm__")) ||
                    tok_is_ident_eq(cur_tok(), CF_STR_LIT("__asm"));
        if (!done) {
            cf_die((int)cur_line(), "%s", peek_kind() == TOK_ASSIGN ? "a function cannot be initialized"
                                                                    : "function type alias is only allowed in a function declaration");
        }
        return g_cf.fn_sigs[ret_ty.fn_sig - 1];
    }
    reject_unsupported_long_double(ret_ty, "return value");
    expect_tok(TOK_LPAREN, "'(' before parameters");
    FnSig sig = {.ret_type = ret_ty};
    CType params[MAX_CALL_ARGS];
    CfStr old_names[MAX_CALL_ARGS];
    memset(old_names, 0, sizeof(old_names));
    uint32_t saved_scope = cf_synth_scope_enter();
    bool old_style = false;
    bool empty_unspecified = peek_kind() == TOK_RPAREN;
    if (peek_kind() == TOK_KW_VOID && g_cf.tokens[cf_token_pos + 1].kind == TOK_RPAREN) {
        cf_token_pos++;
    } else if (peek_kind() != TOK_RPAREN) {
        if (!cf_is_type_start(cf_token_pos) && peek_kind() != TOK_ELLIPSIS) {
            /* Old-style (K&R) identifier list in a function definition or
             * declaration.  Parameters default to int until the following
             * parameter declarations refine their types. */
            old_style = true;
            for (;;) {
                if (peek_kind() != TOK_IDENT)
                    cf_die((int)cur_line(), "expected parameter name");
                CfStr name = tok_name(cur_tok());
                cf_token_pos++;
                if (sig.num_params == MAX_CALL_ARGS)
                    cf_die((int)cur_line(), "too many parameters (max %d)", MAX_CALL_ARGS);
                for (uint8_t i = 0; i < sig.num_params; i++)
                    if (cf_str_eq(old_names[i], name))
                        cf_die((int)cur_line(), "redefinition of parameter '%.*s'",
                               CF_STR_FMT(name));
                old_names[sig.num_params] = name;
                if (names) names[sig.num_params] = name;
                params[sig.num_params++] = cf_int_type(false);
                if (peek_kind() != TOK_COMMA) break;
                cf_token_pos++;
            }
        } else {
        for (;;) {
            if (peek_kind() == TOK_ELLIPSIS) { sig.is_variadic = 1; cf_token_pos++; break; }
            if (sig.num_params == MAX_CALL_ARGS)
                cf_die((int)cur_line(), "too many parameters (max %d)", MAX_CALL_ARGS);
            CType pt = parse_type_spec(NULL, NULL);
            if (peek_kind() == TOK_STAR) cf_parse_pointer_stars(&pt, NULL);
            CfStr name = {0};
            CType fnptr;
            if (peek_kind() == TOK_LPAREN && cf_try_parse_fn_ptr_decl(pt, &name, &fnptr, NULL)) {
                pt = fnptr;
            } else {
                if (peek_kind() == TOK_IDENT) {
                    name = tok_name(cur_tok());
                    cf_token_pos++;
                    if (peek_kind() == TOK_LPAREN)
                        pt = parse_declarator_suffix(pt, NULL);
                } else if (peek_kind() == TOK_LPAREN) {
                    uint16_t after = g_cf.tokens[cf_token_pos + 1].kind;
                    if (after == TOK_RPAREN || after == TOK_ELLIPSIS ||
                        cf_is_type_start(cf_token_pos + 1)) {
                        /* Function parameter declarator with abstract parameter
                         * list: `int f(int (), int)`. */
                        pt = parse_declarator_suffix(pt, NULL);
                    } else {
                        /* Parenthesized/grouped abstract declarator such as
                         * `int (int x)`, `int ([4])` or `int (*[4])(int)`. */
                        pt = parse_group_declarator(pt, &name, NULL);
                    }
                }
            }
            bool volatile_pointer = cf_parse_array_dimensions(&pt, true);
            if (pt.is_array && !pt.ptr_to_arr) {
                pt = cf_ptr_to(pt);
                if (volatile_pointer) cf_qualify_volatile(&pt);
            } else if (is_function_type(pt)) {
                pt.ptr_depth++;
            }
            cf_unqualify_const_top(&pt);
            parse_attributes(NULL);
            if (names && name.len) {
                for (uint8_t i = 0; i < sig.num_params; i++)
                    if (names[i].len && cf_str_eq(names[i], name))
                        cf_die((int)cur_line(), "redefinition of parameter '%.*s'",
                               CF_STR_FMT(name));
            }
            if (names) names[sig.num_params] = name;
            reject_unsupported_long_double(pt, "parameter");
            params[sig.num_params++] = pt;
            if (peek_kind() != TOK_COMMA) break;
            cf_token_pos++;
        }
        }
    }
    expect_tok(TOK_RPAREN, "')' after parameter list");
    sig.no_prototype = (old_style || empty_unspecified) ? 1u : 0u;
    if (old_style) {
        /* K&R parameter declarations between the parameter list and the
         * function body (or the terminating semicolon of a declaration). */
        while (cf_is_type_start(cf_token_pos) && !is_attribute(cur_tok())) {
            DeclAttributes dattr = {0};
            bool dext = false, dstat = false;
            CType dbase = cf_parse_type_spec_attrs(&dext, &dstat, &dattr);
            if (peek_kind() == TOK_SEMI)
                cf_die((int)cur_line(), "expected parameter name in old-style declaration");
            for (;;) {
                CType pty = dbase;
                cf_parse_pointer_stars(&pty, NULL);
                CfStr pname = {0};
                if (is_fn_ptr_declarator()) {
                    CType fpt;
                    cf_try_parse_fn_ptr_decl(pty, &pname, &fpt, NULL);
                    pty = fpt;
                } else if (peek_kind() == TOK_IDENT) {
                    pname = tok_name(cur_tok());
                    cf_token_pos++;
                    if (peek_kind() == TOK_LPAREN)
                        pty = parse_declarator_suffix(pty, NULL);
                } else {
                    cf_die((int)cur_line(), "expected parameter name in old-style declaration");
                }
                bool volatile_pointer = cf_parse_array_dimensions(&pty, true);
                if (pty.is_array && !pty.ptr_to_arr) {
                    pty = cf_ptr_to(pty);
                    if (volatile_pointer) cf_qualify_volatile(&pty);
                } else if (is_function_type(pty)) {
                    pty.ptr_depth++;
                }
                cf_unqualify_const_top(&pty);
                parse_attributes(NULL);
                int idx = -1;
                for (uint8_t i = 0; i < sig.num_params; i++)
                    if (cf_str_eq(old_names[i], pname)) { idx = i; break; }
                if (idx < 0)
                    cf_die((int)cur_line(), "declaration for parameter '%.*s' not in parameter list",
                           CF_STR_FMT(pname));
                params[idx] = pty;
                reject_unsupported_long_double(pty, "parameter");
                if (peek_kind() == TOK_COMMA) { cf_token_pos++; continue; }
                expect_tok(TOK_SEMI, "';' after parameter declaration");
                break;
            }
        }
    }
    cf_synth_parameter_scope_set(cf_synth_scope_current());
    cf_synth_scope_leave(saved_scope);
    if (sig.num_params) {
        sig.param_offset = cf_reserve_param_types(sig.num_params);
        memcpy(g_cf.param_types + sig.param_offset, params, sig.num_params * sizeof(params[0]));
    }
    return sig;
}

/* ---- Parenthesized declarators ------------------------------------------
 * `T * (D) S` gives D the type "S applied to pointer to T": the suffixes
 * after a parenthesized declarator bind before the declarator inside it.  So
 * the parser skips the group, applies the suffixes, then returns to parse the
 * group with that type, and so on inwards.  This covers functions returning
 * function pointers or pointers to arrays, arrays of such pointers, and
 * abstract declarators in type names. */

/* Returns the position after the ')' that closes the '(' at `pos`. */
static uint32_t skip_group(uint32_t pos) {
    uint32_t depth = 0;
    do {
        uint16_t kind = g_cf.tokens[pos].kind;
        if (kind == TOK_EOF) cf_die((int)cur_line(), "expected ')' in declarator");
        if (kind == TOK_LPAREN) depth++;
        else if (kind == TOK_RPAREN) depth--;
        pos++;
    } while (depth);
    return pos;
}

/* Applies a parameter list, which makes a function returning `type`, or
 * array dimensions.  `names` receives the parameter names: suffixes are
 * parsed from the outside in, so the last list parsed, whose names stay, is
 * that of the function the declarator names. */
static CType parse_declarator_suffix(CType type, CfStr *names) {
    if (peek_kind() == TOK_LPAREN) {
        if (is_function_type(type)) cf_die((int)cur_line(), "function cannot return a function");
        if (type.is_array && !type.ptr_to_arr) cf_die((int)cur_line(), "function cannot return an array");
        FnSig sig = cf_parse_fn_parameters(type, names);
        CType function = make_type(TY_VOID);
        function.fn_sig = cf_register_fn_sig(sig);
        if (peek_kind() == TOK_LPAREN) cf_die((int)cur_line(), "function cannot return a function");
        if (peek_kind() == TOK_LBRACK) cf_die((int)cur_line(), "function cannot return an array");
        return function;
    }
    if (peek_kind() == TOK_LBRACK) {
        if (is_function_type(type)) cf_die((int)cur_line(), "array of functions is not allowed");
        cf_parse_array_dimensions(&type, false);
        if (peek_kind() == TOK_LPAREN) cf_die((int)cur_line(), "array of functions is not allowed");
    }
    return type;
}

/* Inside a group, '(' opens another group unless it starts a parameter list:
 * `((*f))`, `((f))` but not `(int)` or `(T)` for a typedef name T. */
static bool group_follows(void) {
    if (peek_kind() != TOK_LPAREN) return false;
    uint32_t next = cf_skip_attribute_groups(cf_token_pos + 1);
    if (g_cf.tokens[next].kind == TOK_STAR || g_cf.tokens[next].kind == TOK_LPAREN) return true;
    return g_cf.tokens[next].kind == TOK_IDENT && !is_attribute(&g_cf.tokens[next]) && !cf_is_type_start(next);
}

/* The declarator inside a group: stars, then a nested group or a name, then
 * suffixes.  The name may be absent, as in a type name. */
static CType parse_inner_declarator(CType type, CfStr *out_name, CfStr *names) {
    parse_attributes(NULL);
    cf_parse_pointer_stars(&type, NULL);
    parse_attributes(NULL);
    if (group_follows()) return parse_group_declarator(type, out_name, names);
    if (peek_kind() == TOK_IDENT && !is_attribute(cur_tok())) {
        if (out_name) *out_name = tok_name(cur_tok());
        cf_token_pos++;
    }
    return parse_declarator_suffix(type, names);
}

static CType parse_group_declarator(CType type, CfStr *out_name, CfStr *names) {
    CF_CHECK_STACK();
    uint32_t inner = cf_token_pos + 1;
    cf_token_pos = skip_group(cf_token_pos);
    type = parse_declarator_suffix(type, names);
    uint32_t end = cf_token_pos;
    cf_token_pos = inner;
    type = parse_inner_declarator(type, out_name, names);
    expect_tok(TOK_RPAREN, "')' in declarator");
    cf_token_pos = end;
    return type;
}

/* Parses a declarator that opens with '(' after the specifiers and stars,
 * such as `(*name[N])(params)` or `(*name(params))(params)`.  The result is
 * a function type when the name declares a function; `names` (may be NULL)
 * then receives its parameter names. */
bool cf_try_parse_fn_ptr_decl(CType ret_ty, CfStr *out_name, CType *out_ty, CfStr *names) {
    if (!is_fn_ptr_declarator()) return false;
    if (out_name) *out_name = (CfStr){0};
    *out_ty = parse_group_declarator(ret_ty, out_name, names);
    return true;
}

static uint32_t alloc_record(void) {
    if (g_cf.struct_count >= MAX_STRUCTS) cf_die((int)cur_line(), "too many structs/unions");
    uint32_t id = g_cf.struct_count++;
    StructDef *record = &g_cf.structs[id];
    /* Reuse the backing storage when compiling the next translation unit. */
    *record = (StructDef){.fields = record->fields, .field_capacity = record->field_capacity};
    return id;
}

static void add_record_field(StructDef *record, StructField field) {
    if (record->num_fields == record->field_capacity) {
        if (record->num_fields == UINT16_MAX) cf_die((int)cur_line(), "too many struct/union fields");
        uint32_t capacity = record->field_capacity ? 2u * record->field_capacity : 8u;
        if (capacity > UINT16_MAX) capacity = UINT16_MAX;
        StructField *fields = realloc(record->fields, capacity * sizeof(*fields));
        if (!fields) cf_die((int)cur_line(), "cannot grow struct/union fields");
        record->fields = fields;
        record->field_capacity = (uint16_t)capacity;
    }
    record->fields[record->num_fields++] = field;
}

/* The canonical `_Complex T` record for this translation unit.  C99 6.2.5p13
 * gives it the representation of an array of two T, real part first, so it is
 * an ordinary two-field record: storage, initialization and the internal
 * aggregate calling convention all apply unchanged. */
CType cf_complex_type(CType element) {
    int index = ty_is_f32(element) ? 0 : ty_is_quad(element) ? 2
              : element.unsupported_long_double ? 3 : 1;
    if (s_complex_ids[index] < 0) {
        uint32_t sid = alloc_record();
        StructDef *record = &g_cf.structs[sid];
        snprintf(record->name, sizeof(record->name), "__cf_complex_%s",
                 index == 0 ? "float" : (index == 2 || index == 3) ? "ldouble" : "double");
        record->defined = 1;
        record->is_union = false;
        record->complex_element = (uint8_t)element.base;
        record->size = 2u * cf_type_size(element);
        record->align = cf_type_align(element);
        add_record_field(record, (StructField){
            .name = CF_STR_LIT("__re"), .type = element, .offset = 0});
        add_record_field(record, (StructField){
            .name = CF_STR_LIT("__im"), .type = element,
            .offset = cf_type_size(element)});
        s_complex_ids[index] = (int)sid;
    }
    return make_type((uint16_t)(TY_STRUCT_BASE + (uint32_t)s_complex_ids[index]));
}

static void parse_struct_body(int sid, bool is_union, DeclAttributes attrs) {
    StructDef *sd = &g_cf.structs[sid];
    sd->num_fields = 0;
    sd->size  = 0;
    bool have_named = false;

    expect_tok(TOK_LBRACE, "'{' in struct/union");
    while (peek_kind() != TOK_RBRACE && peek_kind() != TOK_EOF) {
        if (cf_is_static_assert()) {
            cf_parse_static_assert();
            continue;
        }
        if (peek_kind() == TOK_SEMI) {
            cf_token_pos++;
            continue;
        }
        DeclAttributes declaration = {0};
        CType fbase = cf_parse_type_spec_attrs(NULL, NULL, &declaration);
        for (;;) {
            CType ft = fbase;
            cf_parse_pointer_stars(&ft, &declaration);
            CfStr fname = {0};
            bool flexible = false;
            if (is_fn_ptr_declarator()) {
                CType fpt;
                cf_try_parse_fn_ptr_decl(ft, &fname, &fpt, NULL);
                ft = fpt;
                if (is_function_type(ft)) cf_die((int)cur_line(), "field declared as a function");
            } else if (peek_kind() == TOK_IDENT) {
                fname = tok_name(cur_tok());
                cf_token_pos++;
                flexible = peek_kind() == TOK_LBRACK && g_cf.tokens[cf_token_pos + 1].kind == TOK_RBRACK;
                cf_parse_array_dimensions(&ft, false);
            }
            if (!ft.ptr_depth) reject_unsupported_long_double(ft, "struct or union member");
            uint8_t bit_size = 0;
            if (peek_kind() == TOK_COLON) {
                cf_token_pos++;
                if (atomic_object(ft) || ty_is_ptr_or_arr(ft) || ty_is_struct(ft) ||
                    ty_is_float(ft) || ft.base == TY_VOID)
                    cf_die((int)cur_line(), "bit-field requires an integer type");
                int64_t width = cf_parse_const_expr();
                if (width < 0 || width > (ft.base == TY_BOOL ? 1 : (int64_t)cf_type_size(ft) * 8) ||
                    (!width && fname.len))
                    cf_die((int)cur_line(), "invalid bit-field width %lld", (long long)width);
                bit_size = (uint8_t)(width + 1);
            } else if (!fname.len) {
                const StructDef *record = ty_is_struct(ft) ? type_record(ft) : NULL;
                if (!record || !record->defined || strncmp(record->name, "__anon_", 7))
                    cf_die((int)cur_line(), "expected struct/union field name");
            }
            DeclAttributes field = declaration;
            parse_attributes(&field);
            if (flexible && (is_union || !have_named || peek_kind() != TOK_SEMI ||
                             g_cf.tokens[cf_token_pos + 1].kind != TOK_RBRACE))
                cf_die((int)cur_line(), "flexible array must be the last member of a struct with another named member");
            if (fname.len || ty_is_struct(ft)) have_named = true;
            if (fname.len) {
                for (uint16_t i = 0; i < sd->num_fields; i++)
                    if (sd->fields[i].name.len && cf_str_eq(sd->fields[i].name, fname))
                        cf_die((int)cur_line(), "duplicate member '%.*s'", CF_STR_FMT(fname));
            }
            if (!flexible && !ft.ptr_depth &&
                (ft.base == TY_VOID ||
                 (ft.base >= TY_STRUCT_BASE && !type_record(ft)->defined)))
                cf_die((int)cur_line(), "field '%.*s' has incomplete type", CF_STR_FMT(fname));
            add_record_field(sd, (StructField){
                .name = fname, .type = ft, .alignment = field.alignment, .packed = field.packed,
                .bit_size = bit_size,
            });

            if (peek_kind() == TOK_COMMA) { cf_token_pos++; continue; }
            break;
        }
        expect_tok(TOK_SEMI, "';' after struct/union field");
    }
    expect_tok(TOK_RBRACE, "'}' after struct/union body");
    parse_attributes(&attrs);

    uint64_t bits = 0;
    bool align_unnamed = g_cf.target_arch == ARCH_ARM64 && !cf_target_darwin();
    /* Windows (MSVC, and MinGW by default): a bit-field takes a storage unit
     * of its type, which the following bit-fields of the same size share
     * while they fit. */
    bool ms_bitfields = cf_target_windows();
    uint64_t unit_start = 0, unit_bits = 0, unit_used = 0;
    sd->align = attrs.alignment ? attrs.alignment : 1;
    for (uint16_t i = 0; i < sd->num_fields; i++) {
        StructField *field = &sd->fields[i];
        bool packed = attrs.packed || field->packed;
        uint32_t align = packed ? 1 : cf_type_align(field->type);
        if (field->alignment > align) align = field->alignment;
        if (atomic_object(field->type) && align < cf_type_align(field->type))
            cf_die((int)cur_line(), "atomic field requires natural alignment");
        uint64_t field_bits = (uint64_t)cf_type_size(field->type) * 8;
        uint64_t start = is_union ? 0 : bits;
        uint32_t align_bits = align * 8;
        if (field->name.len || is_anonymous_member(field) || align_unnamed) {
            if (align > sd->align) sd->align = align;
        }
        if (ms_bitfields && field->bit_size) {
            unsigned width = field->bit_size - 1;
            if (!width) {
                if (unit_bits) start = (start + align_bits - 1) & ~((uint64_t)align_bits - 1);
                unit_bits = 0;
            } else if (!is_union && unit_bits == field_bits && unit_used + width <= unit_bits) {
                start = unit_start + unit_used;
                unit_used += width;
            } else {
                start = (start + align_bits - 1) & ~((uint64_t)align_bits - 1);
                unit_start = start;
                unit_bits = field_bits;
                unit_used = width;
            }
            field->offset = (uint32_t)(start / 8);
            field->bit_shift = (uint8_t)(start % 8);
            uint64_t end = unit_bits ? unit_start + unit_bits : start;
            if (!is_union || end > bits) bits = end;
            continue;
        }
        unit_bits = 0;
        if (field->bit_size) {
            unsigned width = field->bit_size - 1;
            if (!width) align_bits = cf_type_align(field->type) * 8;
            if (!width || field->alignment || (!packed && (start % align_bits) + width > field_bits))
                start = (start + align_bits - 1) & ~((uint64_t)align_bits - 1);
            if (!is_union || packed || !width) field_bits = width;
        } else {
            start = (start + align_bits - 1) & ~((uint64_t)align_bits - 1);
        }
        field->offset = (uint32_t)(start / 8);
        field->bit_shift = (uint8_t)(start % 8);
        uint64_t end = start + field_bits;
        if (is_union) {
            if (end > bits) bits = end;
        } else {
            bits = end;
        }
    }
    uint64_t size = ((bits + 7) / 8 + sd->align - 1) & ~((uint64_t)sd->align - 1);
    if (size > UINT32_MAX) cf_die((int)cur_line(), "record type is too large");
    sd->size = (uint32_t)size;
    sd->is_union = is_union;
    sd->defined = 1;
}

/* C11 `_Static_assert` (and the `static_assert` macro from <assert.h>, which
 * expands to it).  It is a declaration, so it may appear at file scope, at
 * block scope, or inside a struct/union body. */
bool cf_is_static_assert(void) {
    return peek_kind() == TOK_IDENT &&
           (tok_is_ident_eq(cur_tok(), CF_STR_LIT("_Static_assert")) ||
            tok_is_ident_eq(cur_tok(), CF_STR_LIT("static_assert")));
}

void cf_parse_static_assert(void) {
    uint32_t line = cur_line();
    cf_token_pos++;
    expect_tok(TOK_LPAREN, "'(' after static assertion");
    int64_t condition = cf_parse_const_expr();
    CfStr message = CF_STR_LIT("static assertion failed");
    if (peek_kind() == TOK_COMMA) {
        cf_token_pos++;
        if (peek_kind() != TOK_STR)
            cf_die((int)cur_line(), "static assertion requires a string literal");
        const Token *text = cur_tok();
        if (!condition) message = cf_c_metadata_text(text);
        cf_token_pos++;
        /* Adjacent string literals are concatenated; only the message is
         * needed, so consume the rest without rebuilding the text. */
        while (peek_kind() == TOK_STR) cf_token_pos++;
    }
    expect_tok(TOK_RPAREN, "')' after static assertion");
    expect_tok(TOK_SEMI, "';' after static assertion");
    if (!condition)
        cf_die((int)line, "static assertion failed: %.*s", CF_STR_FMT(message));
}

/* The type an enum takes: MSVC always makes it int; GCC and Clang the first
 * of unsigned int, int, unsigned long and long that holds its values. */
/* MSVC makes every enum int; GCC and Clang, also MinGW's, take unsigned int
 * where no enumerator is negative, and wider types where needed. */
static CType enum_type(int64_t min, int64_t max) {
    if (cf_target_int16()) {
        /* When int is 16 bits: an enumerator range that fits int uses it, a
         * non-negative range up to 65535 uses unsigned int, and larger values
         * widen to long (32-bit). */
        if (min >= -32768 && max <= 32767) return make_type(TY_I16);
        if (min >= 0 && max <= 65535) return make_type(TY_U16);
        if (min >= 0 && max <= (int64_t)UINT32_MAX) return make_type(TY_U32);
        return make_type(TY_I32);
    }
    if (cf_target_windows() && !CF_HOST_MINGW) return make_type(TY_I32);
    if (min >= 0) return make_type(max <= (int64_t)UINT32_MAX ? TY_U32 : TY_U64);
    return make_type(min >= INT32_MIN && max <= INT32_MAX ? TY_I32 : TY_I64);
}

static CType parse_enum_body(int64_t *out_min, int64_t *out_max) {
    expect_tok(TOK_LBRACE, "'{' in enum");
    int64_t next_val = 0, min = 0, max = 0;
    bool first = true;
    uint32_t first_enumerator = cf_synth_enum_mark();
    while (peek_kind() != TOK_RBRACE && peek_kind() != TOK_EOF) {
        /* `true`, `false` and `NULL` are lexed as keywords, but C allows them
         * as ordinary identifiers -- real code does `enum { false, true }`
         * (Doom's doomtype.h does exactly that). Accept them as constant
         * names; the keyword's val/len still point at the source text. */
        uint16_t nk = peek_kind();
        if (nk != TOK_IDENT && nk != TOK_KW_TRUE && nk != TOK_KW_FALSE && nk != TOK_KW_NULL)
            cf_die((int)cur_line(), "expected enum constant");
        CfStr ename = tok_name(cur_tok());
        cf_token_pos++;
        if (peek_kind() == TOK_ASSIGN) {
            cf_token_pos++;
            next_val = cf_parse_const_expr();
        }
        if (cf_synth_enum_defined_since(first_enumerator, ename) ||
            (cf_synth_in_block_scope() &&
             cf_synth_symbol_in_current_scope(SYM_ENUM, ename)))
            cf_die((int)cur_line(), "redefinition of enumerator '%.*s'", CF_STR_FMT(ename));
        if (first || next_val < min) min = next_val;
        if (first || next_val > max) max = next_val;
        first = false;
        cf_synth_add_enum(ename, next_val++);
        if (peek_kind() == TOK_COMMA) cf_token_pos++;
    }
    expect_tok(TOK_RBRACE, "'}' after enum");
    if (out_min) *out_min = min;
    if (out_max) *out_max = max;
    return enum_type(min, max);
}

/* Enum tags share the typedef table's storage, under their own symbol kind. */
static void add_enum_tag(CfStr tag, CType type) {
    int idx = cf_synth_find_symbol(SYM_ENUM_TAG, tag);
    if (idx < 0 || (cf_synth_in_block_scope() && !cf_synth_symbol_in_current_scope(SYM_ENUM_TAG, tag))) {
        if (s_typedef_count >= MAX_TYPEDEFS) cf_die((int)cur_line(), "too many typedefs");
        idx = (int)s_typedef_count++;
        cf_synth_add_symbol(SYM_ENUM_TAG, (uint32_t)idx, tag);
    }
    s_typedefs[idx] = type;
}

CType cf_parse_type_spec_attrs(bool *out_is_extern, bool *out_is_static, DeclAttributes *attrs) {
    CF_CHECK_STACK();
    if (out_is_extern) *out_is_extern = false;
    if (out_is_static) *out_is_static = false;

    bool is_unsigned = false;
    bool is_signed = false;
    int  long_cnt = 0;
    bool is_short = false, is_char = false;
    bool is_void = false, is_bool = false, is_float = false, is_double = false;
    bool got_base = false, named_type = false, atomic = false, is_volatile = false;
    bool is_const = false, is_complex = false, integer_base = false;
    CType res;

    for (;;) {
        parse_attributes(attrs);
        /* MSVC: a dllimport object declaration is not a definition. */
        if (attrs && attrs->dll_import && out_is_extern) *out_is_extern = true;
        uint16_t k = peek_kind();
        if (k == TOK_KW_INLINE) {
            if (attrs) attrs->inline_hint = true;
            cf_token_pos++;
            continue;
        }
        if (is_type_qualifier(k) || k == TOK_KW_REGISTER) {
            if (k == TOK_KW_VOLATILE) is_volatile = true;
            if (k == TOK_KW_CONST) is_const = true;
            cf_token_pos++;
            continue;
        }
        if (k == TOK_KW_EXTERN || k == TOK_VIRTUAL_EXTERN) {
            if (out_is_extern) *out_is_extern = true;
            cf_token_pos++;
            continue;
        }
        if (k == TOK_KW_STATIC) { if (out_is_static) *out_is_static = true; cf_token_pos++; continue; }
        if (tok_is_ident_eq(cur_tok(), CF_STR_LIT("auto"))) { cf_token_pos++; continue; }
        if (tok_is_ident_eq(cur_tok(), CF_STR_LIT("__extension__"))) { cf_token_pos++; continue; }
        /* Named address-space qualifiers (GCC __seg_gs/__seg_fs): the
         * kernel percpu headers emit them inside typeof() type names
         * under CONFIG_SMP + CONFIG_CC_HAS_NAMED_AS. Treat as no-ops. */
        if (tok_is_ident_eq(cur_tok(), CF_STR_LIT("__seg_gs")) ||
            tok_is_ident_eq(cur_tok(), CF_STR_LIT("__seg_fs"))) { cf_token_pos++; continue; }
        if (g_cf.c_std == 23 && tok_is_ident_eq(cur_tok(), CF_STR_LIT("constexpr"))) {
            cf_token_pos++;
            continue;
        }
        if (g_cf.c_std == 23 && tok_is_ident_eq(cur_tok(), CF_STR_LIT("_BitInt"))) {
            cf_token_pos++;
            expect_tok(TOK_LPAREN, "'(' after _BitInt");
            int64_t bits = cf_parse_const_expr();
            expect_tok(TOK_RPAREN, "')' after _BitInt");
            if (bits <= 8)       is_char = true;
            else if (bits <= 16) is_short = true;
            else if (bits > 32)  long_cnt = 2;
            got_base = true;
            continue;
        }
        if (tok_is_ident_eq(cur_tok(), CF_STR_LIT("_Noreturn"))) {
            cf_token_pos++;
            continue;
        }
        if (tok_is_ident_eq(cur_tok(), CF_STR_LIT("_Thread_local")) ||
            tok_is_ident_eq(cur_tok(), CF_STR_LIT("__thread")) ||
            (g_cf.c_std == 23 && tok_is_ident_eq(cur_tok(), CF_STR_LIT("thread_local")))) {
            if (!attrs ||
                (g_cf.target_arch != ARCH_X64 && g_cf.target_arch != ARCH_ARM64 &&
                 g_cf.target_arch != ARCH_RV64 && g_cf.target_arch != ARCH_ARM32 &&
                 g_cf.target_arch != ARCH_RV32 && g_cf.target_arch != ARCH_X86))
                cf_die((int)cur_line(),
                       "_Thread_local requires x86-64, AArch64 or RV64 output");
            attrs->thread_local = true;
            cf_token_pos++;
            continue;
        }
        if (k == TOK_KW_ALIGNAS) {
            if (!attrs) cf_die((int)cur_line(), "_Alignas requires an object declaration");
            cf_token_pos++;
            parse_alignment_spec(attrs, true);
            continue;
        }
        if (k == TOK_KW_ATOMIC) {
            cf_token_pos++;
            if (peek_kind() == TOK_LPAREN && !got_base && !named_type) {
                cf_token_pos++;
                res = cf_parse_type_name();
                expect_tok(TOK_RPAREN, "')' after _Atomic type");
                named_type = true;
            }
            atomic = true;
            continue;
        }
        if (k == TOK_IDENT && tok_is_ident_eq(cur_tok(), CF_STR_LIT("__auto_type"))) {
            /* Deduce from the initializer: scan ahead for the declarator's
             * top-level '=' and speculatively type its expression. */
            uint32_t save = cf_token_pos;
            int depth = 0;
            uint32_t p = save + 1;
            bool found = false;
            for (; p < g_cf.tok_count; p++) {
                uint16_t tk = g_cf.tokens[p].kind;
                if (tk == TOK_LPAREN || tk == TOK_LBRACE || tk == TOK_LBRACK) depth++;
                else if (tk == TOK_RPAREN || tk == TOK_RBRACE || tk == TOK_RBRACK) depth--;
                else if (depth == 0 && tk == TOK_ASSIGN) { found = true; break; }
                else if (depth == 0 && tk == TOK_SEMI) break;
            }
            if (!found)
                cf_die((int)cur_line(), "__auto_type requires an initializer");
            cf_token_pos = p + 1;
            res = cf_synth_auto_type_operand();
            cf_token_pos = save + 1;
            named_type = true;
            continue;
        }
        if (k == TOK_IDENT && tok_is_ident_eq(cur_tok(), CF_STR_LIT("__int128"))) {
            cf_token_pos++;
            res = make_type(is_unsigned ? TY_U128 : TY_I128);
            named_type = true;
            continue;
        }
        if (k == TOK_IDENT && tok_is_ident_eq(cur_tok(), CF_STR_LIT("__int128_t"))) {
            cf_token_pos++;
            res = make_type(is_unsigned ? TY_U128 : TY_I128);
            named_type = true;
            continue;
        }
        if (k == TOK_IDENT && tok_is_ident_eq(cur_tok(), CF_STR_LIT("__uint128_t"))) {
            cf_token_pos++;
            res = make_type(TY_U128);
            named_type = true;
            continue;
        }
        if ((tok_is_ident_eq(cur_tok(), CF_STR_LIT("typeof")) ||
             tok_is_ident_eq(cur_tok(), CF_STR_LIT("__typeof__")) ||
             tok_is_ident_eq(cur_tok(), CF_STR_LIT("__typeof"))) && !got_base && !named_type) {
            cf_token_pos++;
            res = cf_synth_typeof_operand();
            named_type = true;
            continue;
        }
        if (named_type) break;
        if (k == TOK_KW_UNSIGNED) { is_unsigned = true; integer_base = true; got_base = true; cf_token_pos++; continue; }
        if (k == TOK_KW_SIGNED || k == TOK_KW_INT) { if (k == TOK_KW_SIGNED) is_signed = true; integer_base = true; got_base = true; cf_token_pos++; continue; }
        if (k == TOK_KW_SHORT)    { is_short    = true; integer_base = true; got_base = true; cf_token_pos++; continue; }
        if (k == TOK_KW_LONG)     { long_cnt++;         integer_base = true; got_base = true; cf_token_pos++; continue; }
        if (k == TOK_KW_CHAR)     { is_char     = true; integer_base = true; got_base = true; cf_token_pos++; continue; }
        if (k == TOK_KW_VOID)     { is_void     = true; integer_base = true; got_base = true; cf_token_pos++; continue; }
        if (k == TOK_KW_BOOL)     { is_bool     = true; integer_base = true; got_base = true; cf_token_pos++; continue; }
        if (k == TOK_KW_FLOAT)    { is_float    = true; got_base = true; cf_token_pos++; continue; }
        if (k == TOK_KW_DOUBLE)   { is_double   = true; got_base = true; cf_token_pos++; continue; }
        if (k == TOK_KW_COMPLEX)  { is_complex  = true; got_base = true; cf_token_pos++; continue; }

        if ((k == TOK_KW_STRUCT || k == TOK_KW_UNION) && !got_base) {
            bool is_union = (k == TOK_KW_UNION);
            cf_token_pos++;
            DeclAttributes record = {0};
            if (attrs) record.alignment = attrs->declspec_alignment;
            parse_attributes(&record);
            char anon_name[48];
            CfStr sname;
            if (peek_kind() == TOK_IDENT) {
                sname = tok_name(cur_tok());
                cf_token_pos++;
            } else {
                int len = snprintf(anon_name, sizeof(anon_name),
                                   is_union ? "__anon_union_%u" : "__anon_struct_%u", g_cf.struct_count);
                sname = cf_str(anon_name, (size_t)len);
            }
            bool definition = peek_kind() == TOK_LBRACE;
            bool introduces = definition || peek_kind() == TOK_SEMI;
            int sid = cf_synth_find_symbol(SYM_STRUCT, sname);
            /* A declaration that introduces a tag in an inner block shadows
             * a visible outer tag; a mere type reference still uses the
             * outer one. */
            if (sid >= 0 && introduces && cf_synth_in_block_scope() &&
                !cf_synth_symbol_in_current_scope(SYM_STRUCT, sname))
                sid = -1;
            if (sid >= 0 && definition && g_cf.structs[sid].defined)
                cf_die((int)cur_line(), "redefinition of %s '%.*s'",
                       is_union ? "union" : "struct", CF_STR_FMT(sname));
            if (sid < 0) {
                sid = (int)alloc_record();
                cf_synth_add_symbol(SYM_STRUCT, sid, cf_str_terminate(g_cf.structs[sid].name, sname));
            }
            if (definition) {
                parse_struct_body(sid, is_union, record);
                if (record.transparent_union)
                    g_cf.structs[sid].transparent_union = true;
            }
            res = make_type((uint16_t)(TY_STRUCT_BASE + sid));
            named_type = true;
            continue;
        }

        if (k == TOK_KW_ENUM && !got_base) {
            cf_token_pos++;
            CfStr tag = {0};
            if (peek_kind() == TOK_IDENT) {
                tag = tok_name(cur_tok());
                cf_token_pos++;
            }
            if (peek_kind() == TOK_LBRACE) {
                int64_t emin = 0, emax = 0;
                res = parse_enum_body(&emin, &emax);
                {
                    /* Trailing __packed on an enum definition shrinks its
                     * type to the smallest integer holding every enumerator. */
                    DeclAttributes after = {0};
                    if (is_attribute(cur_tok())) {
                        parse_attributes(&after);
                        if (after.packed) {
                            if (attrs) attrs->packed = true;
                            if (emin >= 0)
                                res = make_type(emax <= 0xFF ? TY_U8 : emax <= 0xFFFF ? TY_U16
                                              : emax <= 0xFFFFFFFFLL ? TY_U32 : TY_U64);
                            else if (emin >= -128 && emax <= 127) res = make_type(TY_I8);
                            else if (emin >= -32768 && emax <= 32767) res = make_type(TY_I16);
                            else if (emin >= INT32_MIN && emax <= INT32_MAX) res = make_type(TY_I32);
                            else res = make_type(TY_I64);
                        }
                    }
                }
                if (tag.len) {
                    int prior = cf_synth_find_symbol(SYM_ENUM_TAG, tag);
                    bool visible = prior >= 0 &&
                        !(cf_synth_in_block_scope() &&
                          !cf_synth_symbol_in_current_scope(SYM_ENUM_TAG, tag));
                    if (visible && s_enum_incomplete[prior]) {
                        s_enum_incomplete[prior] = false;
                        /* Complete a forward-declared tag with a type that
                         * agrees with the placeholder already used in earlier
                         * prototypes when the enumerators fit in int. */
                        if (emin >= INT32_MIN && emax <= INT32_MAX)
                            res = make_type(TY_I32);
                    }
                    add_enum_tag(tag, res);
                    int idx = cf_synth_find_symbol(SYM_ENUM_TAG, tag);
                    if (idx >= 0) s_enum_incomplete[idx] = false;
                }
            } else if (tag.len) {
                int idx = cf_synth_find_symbol(SYM_ENUM_TAG, tag);
                bool visible = idx >= 0 &&
                    !(peek_kind() == TOK_SEMI && cf_synth_in_block_scope() &&
                      !cf_synth_symbol_in_current_scope(SYM_ENUM_TAG, tag));
                if (!visible) {
                    res = make_type(TY_I32);
                    add_enum_tag(tag, res);
                    idx = cf_synth_find_symbol(SYM_ENUM_TAG, tag);
                    if (idx >= 0) s_enum_incomplete[idx] = true;
                } else {
                    res = s_typedefs[idx];
                }
            } else {
                res = cf_int_type(false);
            }
            named_type = true;
            continue;
        }

        if (k == TOK_IDENT && !got_base) {
            CfStr name = tok_name(cur_tok());
            if (lookup_typedef(name, &res)) {
                cf_token_pos++;
                named_type = true;
                continue;
            }
        }
        break;
    }

    if (named_type) {
        if (is_complex) cf_die((int)cur_line(), "_Complex cannot be combined with a typedef name");
        if (atomic) qualify_atomic(&res);
        if (is_volatile) cf_qualify_volatile(&res);
        if (is_const) cf_qualify_const(&res);
        return res;
    }
    if (!got_base) {
        cf_die((int)cur_line(), "expected type specifier");
    }
    if (is_complex) {
        /* `long double _Complex` sets both `integer_base` (from `long`) and
         * `is_double`; any other integer specifier is an invalid complex type. */
        if (integer_base && !is_double)
            cf_die((int)cur_line(), "_Complex requires float, double or long double");
        CType element = is_float ? make_type(TY_F32)
                      : is_double ? (long_cnt ? long_double_type() : make_type(TY_F64))
                      : make_type(TY_F64);
        res = cf_complex_type(element);
        if (atomic) qualify_atomic(&res);
        if (is_volatile) cf_qualify_volatile(&res);
        if (is_const) cf_qualify_const(&res);
        return res;
    }
    if (is_void)        res = make_type(TY_VOID);
    else if (is_bool)   res = make_type(TY_BOOL);
    else if (is_float)  res = make_type(TY_F32);
    else if (is_double) res = long_cnt ? long_double_type() : make_type(TY_F64);
    else if (is_char)   res = make_type((is_unsigned || (!is_signed && cf_char_is_unsigned())) ? TY_U8 : TY_I8);
    else if (is_short)  res = make_type(is_unsigned ? TY_U16 : TY_I16);
    else if (long_cnt >= 1) {
        /* LP64: `long` is 64-bit.  ILP32 (Xtensa), LLP64 (Windows x64) and
         * ILP16 (8086 DOS): `long` is 32-bit and only `long long` is 64-bit. */
        if (cf_target_int16() && long_cnt >= 2)
            cf_die((int)cur_line(), "16-bit target: 64-bit 'long long' is not supported yet");
        bool wide = long_cnt >= 2 || cf_long_size() == 8;
        if (wide) res = make_type(is_unsigned ? TY_U64 : TY_I64);
        else      res = make_type(is_unsigned ? TY_U32 : TY_I32);
    }
    else                res = is_unsigned ? make_type(cf_target_int16() ? TY_U16 : TY_U32)
                                           : make_type(cf_target_int16() ? TY_I16 : TY_I32);
    if (atomic) qualify_atomic(&res);
    if (is_volatile) cf_qualify_volatile(&res);
    if (is_const) cf_qualify_const(&res);
    return res;
}

CType cf_parse_type_name(void) {
    CType t = parse_type_spec(NULL, NULL);
    cf_parse_pointer_stars(&t, NULL);
    if (is_fn_ptr_declarator() ||
        (peek_kind() == TOK_LPAREN &&
         is_attribute(&g_cf.tokens[cf_token_pos + 1])))
        return parse_group_declarator(t, NULL, NULL);
    cf_parse_array_dimensions(&t, false);
    return t;
}

void cf_parse_typedef_decl(void) {
    cf_token_pos++; /* 'typedef' */
    DeclAttributes common = {0};
    CType type = cf_parse_type_spec_attrs(NULL, NULL, &common);
    for (;;) {
        CType base = type;
        DeclAttributes attrs = common;
        cf_parse_pointer_stars(&base, NULL);
        CfStr alias;
        if (is_fn_ptr_declarator()) {
            CType fpt;
            cf_try_parse_fn_ptr_decl(base, &alias, &fpt, NULL);
            base = fpt;
        } else {
            alias = cf_parse_declarator_name(&base, false);
            if (!alias.len) cf_die((int)cur_line(), "expected typedef alias name");
            if (peek_kind() == TOK_LPAREN) {
                FnSig sig = cf_parse_fn_parameters(base, NULL);
                base = make_type(TY_VOID);
                base.fn_sig = cf_register_fn_sig(sig);
            }
            cf_parse_array_dimensions(&base, false);
        }
        parse_attributes(&attrs);
        if (attrs.transparent_union && ty_is_struct(base))
            g_cf.structs[base.base - TY_STRUCT_BASE].transparent_union = true;
        if (attrs.packed)
            cf_die((int)cur_line(), "packed attribute must be applied to a struct, union or field");
        if (attrs.alignment) {
            /* GCC allows a typedef to raise alignment above the scalar's
             * natural alignment (e.g. __aligned(16) on a u64 typedef). */
            base.alignment = attrs.alignment;
        }
        add_typedef(alias, base);
        if (peek_kind() != TOK_COMMA) break;
        cf_token_pos++;
    }
    expect_tok(TOK_SEMI, "';' after typedef");
}

#ifdef CF_EMBED
const CfScratch cf_scratch_c_decl[] = {
    CF_SCRATCH_ENTRY(s_typedefs),
    CF_SCRATCH_ENTRY(s_volatile_quals),
    {NULL, 0}
};
#endif
