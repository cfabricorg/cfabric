#include "fab.h"
#include "policy.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char name[64];
    char enum_name[64];
    int  nfields;
    char fnames[8][64];
    char ftypes[8][64];
} FabEnumVar;

typedef struct {
    char name[64];
    int  nfields;
    char fnames[16][64];
    char ftypes[16][128];
    char fdefs[16][128];
} FabStructDef;

typedef struct {
    char name[CF_IDENT_SIZE];
    int  owner;
    int  nparams;
    bool variadic;
    uint32_t decl_pos;
    char result[128];
    char pdefs[16][128];
} FabFnDef;

typedef struct {
    char type[128];
    bool lvalue;
} FabValue;

typedef struct {
    FabTok name;
    FabValue value;
} FabBinding;

typedef struct {
    FabTok  *toks;
    uint32_t debug_file;
    uint32_t count;
    uint32_t pos;
    char    *buf;
    size_t   len;
    size_t   cap;
    int      tmp_id;
    char     loaded_mods[32][128];
    int      loaded_mod_count;
    FabEnumVar enum_vars[64];
    int        enum_var_count;
    FabStructDef structs[32];
    int          struct_count;
    FabFnDef    *fns;
    size_t       fn_count;
    size_t       fn_capacity;
    FabBinding  *bindings;
    int          binding_count;
    const char  *self_type;
    const char  *it_type;
} FabParser;

static void sb_reserve(FabParser *p, size_t n) {
    if (p->len + n + 1 > p->cap) {
        p->cap = p->cap ? p->cap * 2 : 4096;
        while (p->len + n + 1 > p->cap) p->cap *= 2;
        p->buf = (char *)realloc(p->buf, p->cap);
        if (!p->buf) cf_die(0, "fab: out of memory");
    }
}

static void sb_append(FabParser *p, const char *s, size_t n) {
    sb_reserve(p, n);
    memcpy(p->buf + p->len, s, n);
    p->len += n;
    p->buf[p->len] = '\0';
}

static void sb_insert(FabParser *p, size_t pos, const char *s) {
    size_t n = strlen(s);
    sb_reserve(p, n);
    memmove(p->buf + pos + n, p->buf + pos, p->len - pos + 1);
    memcpy(p->buf + pos, s, n);
    p->len += n;
}

static void sb_printf(FabParser *p, const char *fmt, ...) {
    /* AUDIT[ORANGE] FAB-15 (source): fixed 1024-byte tmp buffer silently truncates output */
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n > 0) sb_append(p, tmp, (size_t)n);
}

static FabTok *peek(FabParser *p) { return &p->toks[p->pos]; }
static bool at(FabParser *p, FabTokKind k) { return peek(p)->kind == k; }
static bool ident_is(const FabTok *t, const char *s) {
    return t->kind == FAB_IDENT && strlen(s) == t->len && memcmp(t->ptr, s, t->len) == 0;
}
static bool at_ident(FabParser *p, const char *s) { return ident_is(peek(p), s); }
static FabTok *advance(FabParser *p) { return &p->toks[p->pos++]; }
static void expect(FabParser *p, FabTokKind k, const char *msg) {
    if (!at(p, k)) cf_die((int)peek(p)->line, "fab: expected %s", msg);
    p->pos++;
}

static void join_type(char *out, size_t out_sz, const char *left, const char *right, const FabTok *t) {
    size_t left_len = strlen(left);
    size_t right_len = strlen(right);
    if (left_len + right_len >= out_sz) cf_die((int)t->line, "fab: type name too long");
    /* The right-hand string can be the type already in out. */
    memmove(out + left_len, right, right_len + 1);
    memcpy(out, left, left_len);
}

static void map_type(FabParser *p, char *out, size_t out_sz) {
    FabTok *t = peek(p);
    if (at(p, FAB_STAR)) {
        advance(p);
        char inner[128];
        map_type(p, inner, sizeof(inner));
        /* AUDIT[BLACK] FAB-01 (verified): unconditionally emits restrict on all *T pointers */
        join_type(out, out_sz, inner, " * restrict", t);
        return;
    }
    if (at(p, FAB_LBRACK)) {
        advance(p);
        char inner[128];
        map_type(p, inner, sizeof(inner));
        expect(p, FAB_RBRACK, "']'");
        join_type(out, out_sz, "_fab_list_", strcmp(inner, "const char *") == 0 ? "cstr" : inner, t);
        return;
    }
    if (t->kind != FAB_IDENT) cf_die((int)t->line, "fab: expected type");
    advance(p);
    if (CF_STR_EQ_LIT(t->ptr, t->len, "Result") && at(p, FAB_LBRACK)) {
        advance(p);
        char ok_t[128], err_t[128] = "const char *";
        map_type(p, ok_t, sizeof(ok_t));
        if (at(p, FAB_COMMA)) {
            advance(p);
            map_type(p, err_t, sizeof(err_t));
        }
        expect(p, FAB_RBRACK, "']'");
        /* AUDIT[RED] FAB-06 (verified): ignores type args; hardcodes int64_t/const char* */
        snprintf(out, out_sz, "_fab_res_int64_t_cstr");
        return;
    }
    if (CF_STR_EQ_LIT(t->ptr, t->len, "stack")) {
        if (at(p, FAB_LBRACK)) {
            advance(p);
            char elem[128];
            map_type(p, elem, sizeof(elem));
            expect(p, FAB_RBRACK, "']'");
        }
        snprintf(out, out_sz, "_fab_stack_int64_t");
        return;
    }
    static const struct {
        CfStr name;
        const char *c_type;
    } k_prim_types[] = {
        { CF_STR_INIT("int"),   "int64_t" },
        { CF_STR_INIT("float"), "double" },
        { CF_STR_INIT("str"),   "const char *" },
        { CF_STR_INIT("cstr"),  "const char *" },
        { CF_STR_INIT("i32"),   "int32_t" },
        { CF_STR_INIT("i64"),   "int64_t" },
        { CF_STR_INIT("i8"),    "int8_t" },
        { CF_STR_INIT("i16"),   "int16_t" },
        { CF_STR_INIT("u32"),   "uint32_t" },
        { CF_STR_INIT("u64"),   "uint64_t" },
        { CF_STR_INIT("u8"),    "uint8_t" },
        { CF_STR_INIT("u16"),   "uint16_t" },
        { CF_STR_INIT("f32"),   "float" },
        { CF_STR_INIT("f64"),   "double" },
        { CF_STR_INIT("bool"),  "bool" },
        { CF_STR_INIT("void"),  "void" },
    };
    const char *mapped = NULL;
    CfStr tok_s = cf_str(t->ptr, t->len);
    for (size_t i = 0; i < sizeof(k_prim_types) / sizeof(k_prim_types[0]); i++) {
        if (cf_str_eq(tok_s, k_prim_types[i].name)) {
            mapped = k_prim_types[i].c_type;
            break;
        }
    }
    if (mapped) {
        snprintf(out, out_sz, "%s", mapped);
    } else {
        if (t->len >= out_sz) cf_die((int)t->line, "fab: type name too long");
        cf_str_terminate(out, cf_str(t->ptr, t->len));
    }
    if (at(p, FAB_QMARK)) {
        advance(p);
        join_type(out, out_sz, "_fab_opt_", strcmp(out, "const char *") == 0 ? "cstr" : out, t);
    }
}

static FabValue value_of(const char *type, bool lvalue) {
    FabValue value = {.lvalue = lvalue};
    snprintf(value.type, sizeof(value.type), "%s", type);
    return value;
}

static void bind_local(FabParser *p, const FabTok *name, const char *type) {
    if (p->self_type && ident_is(name, "self"))
        cf_die((int)name->line, "fab: 'self' is reserved inside a method");
    if (p->binding_count >= MAX_LOCALS)
        cf_die((int)name->line, "fab: too many local bindings");
    p->bindings[p->binding_count++] = (FabBinding){*name, value_of(type, true)};
}

static FabValue local_value(FabParser *p, const FabTok *name) {
    for (int i = p->binding_count - 1; i >= 0; i--) {
        FabBinding *binding = &p->bindings[i];
        if (binding->name.len == name->len && !memcmp(binding->name.ptr, name->ptr, name->len))
            return binding->value;
    }
    return value_of("", true);
}

static int find_struct(FabParser *p, const char *name) {
    for (int i = 0; i < p->struct_count; i++)
        if (!strcmp(p->structs[i].name, name)) return i;
    return -1;
}

static FabFnDef *find_function(FabParser *p, const FabTok *name, int owner) {
    for (size_t i = 0; i < p->fn_count; i++) {
        FabFnDef *fn = &p->fns[i];
        if (fn->owner == owner && ident_is(name, fn->name)) return fn;
    }
    return NULL;
}

static FabValue pointee_of(FabValue value) {
    char *star = strrchr(value.type, '*');
    if (!star) return (FabValue){0};
    while (star > value.type && star[-1] == ' ') star--;
    *star = '\0';
    value.lvalue = true;
    return value;
}

static FabValue field_value(FabParser *p, FabValue base, const FabTok *member) {
    int owner = find_struct(p, base.type);
    if (owner >= 0) {
        FabStructDef *def = &p->structs[owner];
        for (int i = 0; i < def->nfields; i++)
            if (ident_is(member, def->fnames[i]))
                return value_of(def->ftypes[i], base.lvalue);
    }
    if (CF_CSTR_PREFIX(base.type, "_fab_list_")) {
        if (ident_is(member, "len")) return value_of("int64_t", base.lvalue);
        if (ident_is(member, "data")) {
            FabValue value = {.lvalue = base.lvalue};
            const char *elem = base.type + 10;
            snprintf(value.type, sizeof(value.type), "%s *", !strcmp(elem, "cstr") ? "const char *" : elem);
            return value;
        }
    }
    return value_of("", base.lvalue);
}

static FabValue emit_expr(FabParser *p, const char *it_name);

static void emit_args(FabParser *p, const char *it_name, const FabFnDef *fn, int argc) {
    expect(p, FAB_LPAREN, "'('");
    while (!at(p, FAB_RPAREN) && !at(p, FAB_EOF)) {
        if (fn && !fn->variadic && argc == fn->nparams)
            cf_die((int)peek(p)->line, "fab: too many arguments to '%s'", fn->name);
        if (argc++) sb_append(p, ", ", 2);
        emit_expr(p, it_name);
        if (!at(p, FAB_COMMA)) break;
        advance(p);
    }
    expect(p, FAB_RPAREN, "')'");
    for (; fn && argc < fn->nparams; argc++) {
        const char *def = argc < 16 ? fn->pdefs[argc] : "";
        /* AUDIT[RED] FAB-08 (verified): missing args on free functions silently default to 0 */
        if (!def[0] && fn->owner >= 0)
            cf_die((int)p->toks[p->pos - 1].line, "fab: missing argument to '%s'", fn->name);
        if (argc) sb_append(p, ", ", 2);
        sb_printf(p, "%s", def[0] ? def : "0");
    }
}

static const char *stack_method(const FabTok *name) {
    if (ident_is(name, "push")) return "_fab_spush";
    if (ident_is(name, "dup")) return "_fab_sdup";
    if (ident_is(name, "swap")) return "_fab_sswap";
    if (ident_is(name, "drop")) return "_fab_sdrop";
    return NULL;
}

static void emit_receiver_call(FabParser *p, const char *it_name, size_t start,
                               FabValue value, const char *callee, const FabFnDef *fn,
                               bool address) {
    char prefix[CF_IDENT_SIZE + sizeof(value.type) + 32];
    /* A method needs addressable storage even when the receiver is a value. */
    bool temporary = address && !value.lvalue;
    if (temporary)
        snprintf(prefix, sizeof(prefix), "%s(&((%s[1]){", callee, value.type);
    else
        snprintf(prefix, sizeof(prefix), "%s(%s(", callee, address ? "&" : "");
    sb_insert(p, start, prefix);
    if (temporary) sb_append(p, "})[0]", 5);
    else sb_append(p, ")", 1);
    emit_args(p, it_name, fn, 1);
    sb_append(p, ")", 1);
}

static FabValue emit_postfix(FabParser *p, const char *it_name, size_t start, FabValue value) {
    for (;;) {
        if (at(p, FAB_LBRACK)) {
            advance(p);
            sb_append(p, "[", 1);
            emit_expr(p, it_name);
            expect(p, FAB_RBRACK, "']'");
            sb_append(p, "]", 1);
            value = pointee_of(value);
            continue;
        }
        if (at(p, FAB_LPAREN)) {
            sb_append(p, "(", 1);
            emit_args(p, it_name, NULL, 0);
            sb_append(p, ")", 1);
            value = (FabValue){0};
            continue;
        }
        if (!at(p, FAB_DOT)) return value;

        advance(p);
        FabTok *name = peek(p);
        expect(p, FAB_IDENT, "member name");
        FabValue field = field_value(p, value, name);
        if (at(p, FAB_LPAREN)) {
            if (field.type[0])
                cf_die((int)name->line, "fab: field '%.*s' is not callable", (int)name->len, name->ptr);
            int owner = find_struct(p, value.type);
            int pointer_owner = find_struct(p, pointee_of(value).type);
            FabFnDef *fn = owner >= 0 || pointer_owner >= 0
                ? find_function(p, name, owner >= 0 ? owner : pointer_owner) : NULL;
            const char *stack = !strcmp(value.type, "_fab_stack_int64_t") ? stack_method(name) : NULL;
            if (fn) {
                char callee[64];
                snprintf(callee, sizeof(callee), "_fab_method_%zu", (size_t)(fn - p->fns));
                emit_receiver_call(p, it_name, start, value, callee, fn, pointer_owner < 0);
                value = value_of(fn->result, false);
                continue;
            }
            if (stack) {
                emit_receiver_call(p, it_name, start, value, stack, NULL, true);
                value = value_of("void", false);
                continue;
            }

            fn = find_function(p, name, -1);
            if (fn && fn->nparams > 0) {
                emit_receiver_call(p, it_name, start, value, fn->name, fn, false);
                value = value_of(fn->result, false);
                continue;
            }
            if (owner >= 0 || pointer_owner >= 0)
                cf_die((int)name->line, "fab: unknown method '%.*s' for '%s'",
                       (int)name->len, name->ptr, p->structs[owner >= 0 ? owner : pointer_owner].name);
        }
        sb_printf(p, ".%.*s", (int)name->len, name->ptr);
        value = field;
    }
}

static FabValue emit_comptime(FabParser *p, const char *it_name) {
    FabParser tmp = *p;
    tmp.buf = NULL; tmp.len = 0; tmp.cap = 0;
    FabValue value = emit_expr(&tmp, it_name);
    p->pos = tmp.pos;
    if (!tmp.buf) return value;
    char *end;
    long long lhs = strtoll(tmp.buf, &end, 0);
    while (*end == ' ') end++;
    char op = *end;
    /* AUDIT[RED] FAB-11 (verified): only folds 2-literal +,-,*; silently falls back to runtime */
    if (op == '+' || op == '-' || op == '*') {
        long long rhs = strtoll(end + 1, &end, 0);
        while (*end == ' ') end++;
        if (!*end) {
            if (op == '+') lhs += rhs;
            else if (op == '-') lhs -= rhs;
            else lhs *= rhs;
            sb_printf(p, "%lld", lhs);
            free(tmp.buf);
            return value_of("int64_t", false);
        }
    }
    sb_append(p, tmp.buf, tmp.len);
    free(tmp.buf);
    return value;
}

static FabValue emit_ident(FabParser *p, const char *it_name, const FabTok *name) {
    if (it_name && ident_is(name, "it")) {
        sb_printf(p, "%s", it_name);
        return value_of(p->it_type ? p->it_type : "int64_t", true);
    }
    if (p->self_type && ident_is(name, "self")) {
        sb_append(p, "(*_fab_self)", 12);
        return value_of(p->self_type, true);
    }
    if (!at(p, FAB_LPAREN)) {
        sb_printf(p, "%.*s", (int)name->len, name->ptr);
        return local_value(p, name);
    }
    if (ident_is(name, "stack")) {
        advance(p);
        expect(p, FAB_RPAREN, "')'");
        const char *literal = "(_fab_stack_int64_t){ {0}, 0 }";
        sb_append(p, literal, strlen(literal));
        return value_of("_fab_stack_int64_t", false);
    }
    if (ident_is(name, "ok") || ident_is(name, "err")) {
        bool ok = ident_is(name, "ok");
        advance(p);
        sb_printf(p, "(_fab_res_int64_t_cstr){ .is_ok = %s, .%s_val = (",
                  ok ? "true" : "false", ok ? "ok" : "err");
        emit_expr(p, it_name);
        expect(p, FAB_RPAREN, "')'");
        sb_append(p, ") }", 3);
        return value_of("_fab_res_int64_t_cstr", false);
    }
    for (int i = 0; i < p->struct_count; i++) {
        FabStructDef *def = &p->structs[i];
        if (!ident_is(name, def->name)) continue;
        advance(p);
        sb_printf(p, "(%s){ ", def->name);
        int argc = 0;
        while (argc < def->nfields && !at(p, FAB_RPAREN) && !at(p, FAB_EOF)) {
            if (argc++) sb_append(p, ", ", 2);
            emit_expr(p, it_name);
            if (!at(p, FAB_COMMA)) break;
            advance(p);
        }
        expect(p, FAB_RPAREN, "')'");
        for (; argc < def->nfields; argc++) {
            if (argc) sb_append(p, ", ", 2);
            sb_printf(p, "%s", def->fdefs[argc][0] ? def->fdefs[argc] : "0");
        }
        sb_append(p, " }", 2);
        return value_of(def->name, false);
    }
    FabFnDef *fn = find_function(p, name, -1);
    sb_printf(p, "%.*s(", (int)name->len, name->ptr);
    emit_args(p, it_name, fn, 0);
    sb_append(p, ")", 1);
    return value_of(fn ? fn->result : "", false);
}

static bool expr_end(FabTokKind kind) {
    switch (kind) {
    case FAB_EOF: case FAB_NEWLINE: case FAB_DEDENT: case FAB_COMMA:
    case FAB_RPAREN: case FAB_RBRACK: case FAB_PIPE: case FAB_DOTDOT:
    case FAB_DOTDOTEQ: case FAB_ARROW: case FAB_COLON:
        return true;
    default:
        return false;
    }
}

static FabValue emit_expr(FabParser *p, const char *it_name) {
    FabValue result = {0};
    bool first = true;
    while (!expr_end(peek(p)->kind)) {
        size_t start = p->len;
        FabTok *t = advance(p);
        FabValue value = {0};
        bool atom = true;
        switch (t->kind) {
        case FAB_LPAREN:
            sb_append(p, "(", 1);
            value = emit_expr(p, it_name);
            while (at(p, FAB_COMMA)) {
                advance(p);
                sb_append(p, ", ", 2);
                value = emit_expr(p, it_name);
                value.lvalue = false;
            }
            expect(p, FAB_RPAREN, "')'");
            sb_append(p, ")", 1);
            break;
        case FAB_IDENT: {
            const char *op = NULL;
            if (ident_is(t, "bitor")) op = " | ";
            else if (ident_is(t, "not")) op = "!";
            else if (ident_is(t, "and")) op = " && ";
            else if (ident_is(t, "or")) op = " || ";
            if (op) {
                sb_append(p, op, strlen(op));
                atom = false;
            } else if (ident_is(t, "comptime")) {
                value = emit_comptime(p, it_name);
            } else {
                value = emit_ident(p, it_name, t);
            }
            break;
        }
        case FAB_INT:   sb_printf(p, "%lld", (long long)t->ival); break;
        case FAB_FLOAT: sb_printf(p, "%g", t->fval); break;
        case FAB_STR:   sb_printf(p, "\"%.*s\"", (int)t->len, t->ptr); break;
        case FAB_PLUS:       sb_append(p, " + ", 3); break;
        case FAB_PLUSPLUS:   sb_append(p, "++", 2); break;
        case FAB_PLUSEQ:     sb_append(p, " += ", 4); break;
        case FAB_MINUS:      sb_append(p, " - ", 3); break;
        case FAB_MINUSMINUS: sb_append(p, "--", 2); break;
        case FAB_MINUSEQ:    sb_append(p, " -= ", 4); break;
        case FAB_STAR:       sb_append(p, " * ", 3); break;
        case FAB_STAREQ:     sb_append(p, " *= ", 4); break;
        case FAB_SLASH:      sb_append(p, " / ", 3); break;
        case FAB_SLASHEQ:    sb_append(p, " /= ", 4); break;
        case FAB_PERCENT: sb_append(p, " % ", 3); break;
        case FAB_EQEQ:  sb_append(p, " == ", 4); break;
        case FAB_NEQ:   sb_append(p, " != ", 4); break;
        case FAB_LT:    sb_append(p, " < ", 3); break;
        case FAB_LE:    sb_append(p, " <= ", 4); break;
        case FAB_GT:    sb_append(p, " > ", 3); break;
        case FAB_GE:    sb_append(p, " >= ", 4); break;
        case FAB_BANG:  sb_append(p, "!", 1); break;
        case FAB_DOT:   sb_append(p, ".", 1); break;
        case FAB_EQ:    sb_append(p, " = ", 3); break;
        /* AUDIT[BLACK] FAB-03 (verified): silently drops unknown tokens (1 ? 2 -> 12) */
        default: break;
        }
        if (atom && (t->kind == FAB_LPAREN || t->kind == FAB_IDENT || t->kind == FAB_STR ||
                     t->kind == FAB_INT || t->kind == FAB_FLOAT)) {
            value = emit_postfix(p, it_name, start, value);
        }
        result = first ? value : (FabValue){0};
        first = false;
    }
    return result;
}

static uint32_t pipeline_start(FabParser *p, bool *in_indent) {
    uint32_t pos = p->pos;
    while (pos < p->count) {
        FabTokKind kind = p->toks[pos].kind;
        if (kind != FAB_NEWLINE && kind != FAB_INDENT) break;
        if (kind == FAB_INDENT) *in_indent = true;
        pos++;
    }
    return pos;
}

static void take_pipeline_expr(FabParser *p, size_t start, char *out, size_t cap) {
    CfStr text = start < p->len ? cf_str(p->buf + start, p->len - start) : CF_STR_LIT("0");
    cf_str_terminate(out, cf_str_clip(text, cap - 1));
    p->len = start;
    p->buf[start] = '\0';
}

static bool emit_stack_stage(FabParser *p, const char *receiver, const char *item) {
    const char *callee = stack_method(peek(p));
    if (!callee) return false;
    bool push = at_ident(p, "push");
    advance(p);
    if (push) {
        expect(p, FAB_LPAREN, "'(' after push");
        sb_printf(p, "%s(&(%s), ", callee, receiver);
        emit_expr(p, item);
        expect(p, FAB_RPAREN, "')'");
        sb_append(p, ");\n", 3);
    } else {
        if (at(p, FAB_LPAREN)) { advance(p); expect(p, FAB_RPAREN, "')'"); }
        sb_printf(p, "%s(&(%s));\n", callee, receiver);
    }
    return true;
}

static void emit_loop_pipeline(FabParser *p, const char *input, const char *range_end,
                               const char *source_type, bool in_indent, bool returns) {
    int id = p->tmp_id++;
    char acc[32], iv[32], mapped[32];
    snprintf(acc, sizeof(acc), "_fab_acc_%d", id);
    /* AUDIT[RED] FAB-10 (verified): hardcodes int64_t accumulator; truncates [float] sum */
    sb_printf(p, "int64_t %s = 0;\n", acc);

    const char *saved_it_type = p->it_type;
    int record = -1;
    if (range_end) {
        snprintf(iv, sizeof(iv), "_fab_i_%d", id);
        sb_printf(p, "for (int64_t %s = %s; %s < (%s); %s++) {\n", iv, input, iv, range_end, iv);
    } else {
        char idx[32];
        snprintf(idx, sizeof(idx), "_fab_idx_%d", id);
        snprintf(iv, sizeof(iv), "_fab_it_%d", id);
        if (CF_CSTR_PREFIX(source_type, "_fab_list_")) record = find_struct(p, source_type + 10);
        p->it_type = record >= 0 ? p->structs[record].name : "int64_t";
        sb_printf(p, "for (int64_t %s = 0; %s < (%s).len; %s++) {\n", idx, idx, input, idx);
        sb_printf(p, "%s %s = (%s).data[%s];\n", p->it_type, iv, input, idx);
    }

    const char *item = iv;
    int close_braces = 1;
    while (at(p, FAB_PIPE)) {
        advance(p);
        if (at_ident(p, "keep")) {
            advance(p);
            if (at_ident(p, "where")) advance(p);
            sb_append(p, "if (", 4);
            emit_expr(p, item);
            sb_append(p, ") {\n", 4);
            close_braces++;
        } else if (at_ident(p, "sum")) {
            if (record >= 0)
                cf_die((int)peek(p)->line, "fab: map struct values to integers before 'sum'");
            advance(p);
            sb_printf(p, "%s += %s;\n", acc, item);
        } else if (range_end) {
            cf_die((int)peek(p)->line, "fab: unknown pipeline stage");
        } else if (at_ident(p, "map")) {
            advance(p);
            expect(p, FAB_LPAREN, "'(' after map");
            if (record >= 0) {
                snprintf(mapped, sizeof(mapped), "_fab_mapped_%d", id);
                sb_printf(p, "int64_t %s = (", mapped);
            } else {
                sb_printf(p, "%s = (", item);
            }
            emit_expr(p, item);
            expect(p, FAB_RPAREN, "')'");
            sb_append(p, ");\n", 3);
            if (record >= 0) {
                item = mapped;
                p->it_type = "int64_t";
                record = -1;
            }
        } else if (at_ident(p, "count")) {
            advance(p);
            sb_printf(p, "%s += 1;\n", acc);
        } else if (!emit_stack_stage(p, input, item)) {
            cf_die((int)peek(p)->line, "fab: unknown pipeline stage");
        }
        while (at(p, FAB_NEWLINE)) advance(p);
    }
    if (in_indent && at(p, FAB_DEDENT)) advance(p);
    p->it_type = saved_it_type;
    for (int b = 0; b < close_braces; b++) sb_append(p, "}\n", 2);
    if (returns) sb_printf(p, "return %s;\n", acc);
}

static void emit_pipeline_or_expr(FabParser *p, bool returns) {
    size_t start = p->len;
    FabValue source = emit_expr(p, NULL);
    if (at(p, FAB_DOTDOT)) {
        advance(p);
        char begin[256], end[256];
        take_pipeline_expr(p, start, begin, sizeof(begin));
        emit_expr(p, NULL);
        take_pipeline_expr(p, start, end, sizeof(end));
        bool in_indent = false;
        p->pos = pipeline_start(p, &in_indent);
        emit_loop_pipeline(p, begin, end, source.type, in_indent, returns);
        return;
    }

    bool in_indent = false;
    uint32_t pipe = pipeline_start(p, &in_indent);
    if (p->len > start && pipe < p->count && p->toks[pipe].kind == FAB_PIPE) {
        p->pos = pipe;
        char input[256];
        take_pipeline_expr(p, start, input, sizeof(input));
        if (pipe + 1 < p->count && stack_method(&p->toks[pipe + 1])) {
            while (at(p, FAB_PIPE)) {
                advance(p);
                if (!emit_stack_stage(p, input, NULL))
                    cf_die((int)peek(p)->line, "fab: unknown stack stage");
                while (at(p, FAB_NEWLINE)) advance(p);
            }
            if (in_indent && at(p, FAB_DEDENT)) advance(p);
        } else {
            emit_loop_pipeline(p, input, NULL, source.type, in_indent, returns);
        }
        return;
    }

    if (returns) sb_insert(p, start, "return ");
    sb_append(p, ";\n", 2);
}

/* A typed initializer supplies the accumulator type. Recognize the binder
 * rather than reserving "sum", so ordinary calls still use emit_ident. */
static bool sum_axis(FabParser *p) {
    return p->pos + 1 < p->count && at(p, FAB_IDENT) && ident_is(&p->toks[p->pos + 1], "in");
}

static void emit_indexed_sum(FabParser *p, const FabTok *acc, const char *type) {
    if (strcmp(type, "float") && strcmp(type, "double") &&
        strcmp(type, "int32_t") && strcmp(type, "int64_t"))
        cf_die((int)acc->line, "fab: sum requires an f32, f64, i32 or i64 accumulator");
    advance(p); /* sum */
    advance(p); /* ( */
    /* The destination comes into scope only after the sum. Do not expose
     * the generated running total to the source expression. */
    for (uint32_t i = p->pos; i < p->count && p->toks[i].kind != FAB_NEWLINE; i++) {
        const FabTok *t = &p->toks[i];
        if (t->kind == FAB_IDENT && t->len == acc->len && !memcmp(t->ptr, acc->ptr, t->len) &&
            p->toks[i-1].kind != FAB_DOT)
            cf_die((int)t->line, "fab: sum cannot reference its own destination");
    }
    sb_append(p, "0;\n", 3);
    int scope = p->binding_count;
    do {
        const FabTok *index = advance(p);
        advance(p); /* in */
        if (local_value(p, index).type[0])
            cf_die((int)index->line, "fab: sum index shadows an existing binding");
        const FabTok *extent = peek(p);
        if (at(p, FAB_IDENT)) {
            FabValue dim = local_value(p, extent);
            if (strcmp(dim.type, "int32_t") && strcmp(dim.type, "int64_t"))
                cf_die((int)extent->line, "fab: sum extent must be an i32 or i64 binding");
        } else if (!at(p, FAB_INT) || extent->ival < 0) {
            cf_die((int)extent->line, "fab: expected a nonnegative literal or signed dimension after 'in'");
        }
        sb_append(p, "for (int64_t ", 13);
        sb_append(p, index->ptr, index->len);
        sb_append(p, " = 0; ", 6);
        sb_append(p, index->ptr, index->len);
        sb_append(p, " < ", 3);
        if (at(p, FAB_INT)) sb_printf(p, "%lld", (long long)extent->ival);
        else sb_append(p, extent->ptr, extent->len);
        advance(p);
        sb_printf(p, "; %.*s++) {\n", (int)index->len, index->ptr);
        bind_local(p, index, "int64_t");
        expect(p, FAB_COMMA, "',' after sum extent");
    } while (sum_axis(p));
    if (expr_end(peek(p)->kind)) cf_die((int)peek(p)->line, "fab: expected sum expression");
    sb_append(p, acc->ptr, acc->len);
    sb_append(p, " += ", 4);
    emit_expr(p, NULL);
    expect(p, FAB_RPAREN, "')' after sum expression");
    if (!at(p, FAB_NEWLINE) && !at(p, FAB_DEDENT) && !at(p, FAB_EOF))
        cf_die((int)peek(p)->line, "fab: indexed sum must be the entire initializer");
    sb_append(p, ";\n", 2);
    while (p->binding_count > scope) {
        sb_append(p, "}\n", 2);
        p->binding_count--;
    }
}

static void parse_block(FabParser *p) {
    expect(p, FAB_INDENT, "indented block");
    int binding_start = p->binding_count;
    /* AUDIT[RED] FAB-09 (verified): block-local defers[16] skipped on nested returns */
    char defers[16][256];
    int ndefer = 0;
    while (!at(p, FAB_DEDENT) && !at(p, FAB_EOF)) {
        if (at(p, FAB_NEWLINE)) { advance(p); continue; }
        if (CF_DEBUG) sb_printf(p, CF_DEBUG_MARK, p->debug_file, peek(p)->line);
        if (at_ident(p, "defer")) {
            advance(p);
            FabParser df = *p;
            df.buf = NULL; df.len = 0; df.cap = 0;
            emit_expr(&df, NULL);
            p->pos = df.pos;
            if (ndefer < 16 && df.buf) snprintf(defers[ndefer++], 256, "%s;\n", df.buf);
            free(df.buf);
            while (at(p, FAB_NEWLINE)) advance(p);
            continue;
        }
        if (at_ident(p, "return")) {
            advance(p);
            /* AUDIT[BLACK] FAB-02 (verified): defers run BEFORE return expr (use-after-free) */
            for (int di = ndefer - 1; di >= 0; di--) sb_append(p, defers[di], strlen(defers[di]));
            emit_pipeline_or_expr(p, true);
        } else if (at_ident(p, "break")) {
            advance(p);
            sb_append(p, "break;\n", 7);
        } else if (at_ident(p, "skip") || at_ident(p, "continue")) {
            advance(p);
            sb_append(p, "continue;\n", 10);
        } else if (at_ident(p, "while")) {
            advance(p);
            sb_append(p, "while (", 7);
            emit_expr(p, NULL);
            sb_append(p, ") {\n", 4);
            if (at(p, FAB_COLON)) advance(p);
            if (at(p, FAB_NEWLINE)) advance(p);
            parse_block(p);
            sb_append(p, "}\n", 2);
        } else if (at_ident(p, "for")) {
            advance(p);
            FabTok *var = peek(p);
            expect(p, FAB_IDENT, "loop variable");
            if (!at_ident(p, "in")) cf_die((int)peek(p)->line, "fab: expected 'in'");
            advance(p);
            /* Keep the initializer visible to counted-loop recognition. The
             * assignment already groups it. Emit directly so long bounds
             * survive intact and loop parsing needs no scratch buffers. */
            sb_printf(p, "for (int64_t %.*s = ", (int)var->len, var->ptr);
            emit_expr(p, NULL);
            bool inclusive = at(p, FAB_DOTDOTEQ);
            if (!at(p, FAB_DOTDOT) && !inclusive)
                cf_die((int)peek(p)->line, "fab: expected '..<', '..' or '..='");
            advance(p);
            sb_printf(p, "; %.*s %s (", (int)var->len, var->ptr, inclusive ? "<=" : "<");
            emit_expr(p, NULL);
            sb_printf(p, "); %.*s++) {\n", (int)var->len, var->ptr);
            if (at(p, FAB_COLON)) advance(p);
            if (at(p, FAB_NEWLINE)) advance(p);
            int loop_scope = p->binding_count;
            bind_local(p, var, "int64_t");
            parse_block(p);
            p->binding_count = loop_scope;
            sb_append(p, "}\n", 2);
        } else if (at_ident(p, "when")) {
            advance(p);
            FabTok *subj = peek(p);
            expect(p, FAB_IDENT, "when subject");
            while (at(p, FAB_NEWLINE)) advance(p);
            expect(p, FAB_INDENT, "indented when arms");
            int arm_idx = 0;
            bool has_wild = false, has_ok = false, has_err = false, has_some = false, has_none = false;
            while (!at(p, FAB_DEDENT) && !at(p, FAB_EOF)) {
                if (at(p, FAB_NEWLINE)) { advance(p); continue; }
                FabTok *pat = peek(p);
                expect(p, FAB_IDENT, "pattern");
                char pbuf[64];
                snprintf(pbuf, sizeof(pbuf), "%.*s", (int)pat->len, pat->ptr);
                FabEnumVar *ev = NULL;
                for (int ei = 0; ei < p->enum_var_count; ei++) {
                    if (strcmp(p->enum_vars[ei].name, pbuf) == 0) {
                        ev = &p->enum_vars[ei];
                        break;
                    }
                }
                FabTok *binds[8];
                int nbinds = 0;
                if (at(p, FAB_LPAREN)) {
                    advance(p);
                    while (!at(p, FAB_RPAREN) && !at(p, FAB_EOF) && nbinds < 8) {
                        binds[nbinds++] = peek(p);
                        expect(p, FAB_IDENT, "binding");
                        if (at(p, FAB_COMMA)) advance(p);
                        else break;
                    }
                    expect(p, FAB_RPAREN, "')'");
                }
                bool guarded = at_ident(p, "if");
                int arm_scope = p->binding_count;
                if (strcmp(pbuf, "_") == 0) {
                    sb_printf(p, "%s{\n", arm_idx > 0 ? "else " : "");
                } else if (strcmp(pbuf, "ok") == 0) {
                    sb_printf(p, "%sif (%.*s.is_ok) {\n", arm_idx > 0 ? "else " : "", (int)subj->len, subj->ptr);
                    if (nbinds > 0 && !(binds[0]->len == 1 && binds[0]->ptr[0] == '_')) {
                        bind_local(p, binds[0], "int64_t");
                        sb_printf(p, "int64_t %.*s = %.*s.ok_val;\n",
                                  (int)binds[0]->len, binds[0]->ptr, (int)subj->len, subj->ptr);
                    }
                } else if (strcmp(pbuf, "err") == 0) {
                    sb_printf(p, "%sif (!%.*s.is_ok) {\n", arm_idx > 0 ? "else " : "", (int)subj->len, subj->ptr);
                    if (nbinds > 0 && !(binds[0]->len == 1 && binds[0]->ptr[0] == '_')) {
                        bind_local(p, binds[0], "const char *");
                        sb_printf(p, "const char * %.*s = %.*s.err_val;\n",
                                  (int)binds[0]->len, binds[0]->ptr, (int)subj->len, subj->ptr);
                    }
                } else if (strcmp(pbuf, "some") == 0) {
                    sb_printf(p, "%sif (%.*s.has_val) {\n", arm_idx > 0 ? "else " : "", (int)subj->len, subj->ptr);
                    if (nbinds > 0 && !(binds[0]->len == 1 && binds[0]->ptr[0] == '_')) {
                        bind_local(p, binds[0], "int64_t");
                        sb_printf(p, "int64_t %.*s = %.*s.val;\n",
                                  (int)binds[0]->len, binds[0]->ptr, (int)subj->len, subj->ptr);
                    }
                } else if (strcmp(pbuf, "none") == 0) {
                    sb_printf(p, "%sif (!%.*s.has_val) {\n", arm_idx > 0 ? "else " : "", (int)subj->len, subj->ptr);
                } else if (ev) {
                    sb_printf(p, "%sif (%.*s.tag == %s_TAG_%s) {\n",
                              arm_idx > 0 ? "else " : "",
                              (int)subj->len, subj->ptr, ev->enum_name, ev->name);
                    for (int bi = 0; bi < nbinds && bi < ev->nfields; bi++) {
                        if (binds[bi]->len == 1 && binds[bi]->ptr[0] == '_') continue;
                        bind_local(p, binds[bi], ev->ftypes[bi]);
                        sb_printf(p, "%s %.*s = %.*s.u.%s.%s;\n",
                                  ev->ftypes[bi], (int)binds[bi]->len, binds[bi]->ptr,
                                  (int)subj->len, subj->ptr, ev->name, ev->fnames[bi]);
                    }
            } else {
                    cf_die((int)pat->line, "fab: unknown enum variant '%s'", pbuf);
                }
                arm_idx++;
                if (has_wild) {
                    fprintf(stderr, "fab: line %u: warning: unreachable 'when' arm after '_'\n", pat->line);
                }
                if (!guarded) {
                    if (strcmp(pbuf, "_") == 0) has_wild = true;
                    else if (strcmp(pbuf, "ok") == 0) has_ok = true;
                    else if (strcmp(pbuf, "err") == 0) has_err = true;
                    else if (strcmp(pbuf, "some") == 0) has_some = true;
                    else if (strcmp(pbuf, "none") == 0) has_none = true;
                }
                if (guarded) {
                    advance(p);
                    sb_append(p, "if (", 4);
                    emit_expr(p, NULL);
                    sb_append(p, ") {\n", 4);
                }
                expect(p, FAB_ARROW, "'->'");
                if (at(p, FAB_NEWLINE)) {
                    while (at(p, FAB_NEWLINE)) advance(p);
                    parse_block(p);
                } else if (at_ident(p, "return")) {
                    advance(p);
                    emit_pipeline_or_expr(p, true);
            } else {
                    emit_pipeline_or_expr(p, false);
                }
                if (guarded) sb_append(p, "}\n", 2);
                sb_append(p, "}\n", 2);
                p->binding_count = arm_scope;
                while (at(p, FAB_NEWLINE)) advance(p);
            }
            if (at(p, FAB_DEDENT)) advance(p);
            /* AUDIT[RED] FAB-12 (verified): no exhaustiveness check for user-defined enums */
            if (!has_wild) {
                if (has_ok && !has_err)
                    cf_die((int)subj->line, "fab: non-exhaustive when: missing unguarded 'err' arm");
                if (has_err && !has_ok)
                    cf_die((int)subj->line, "fab: non-exhaustive when: missing unguarded 'ok' arm");
                if (has_some && !has_none)
                    cf_die((int)subj->line, "fab: non-exhaustive when: missing unguarded 'none' arm");
                if (has_none && !has_some)
                    cf_die((int)subj->line, "fab: non-exhaustive when: missing unguarded 'some' arm");
            }
        } else if (at_ident(p, "cases")) {
            advance(p);
            while (at(p, FAB_NEWLINE)) advance(p);
            expect(p, FAB_INDENT, "indented cases table");
            FabTok *cols[16];
            int ncols = 0;
            while (!at(p, FAB_NEWLINE) && !at(p, FAB_EOF) && ncols < 16) {
                cols[ncols++] = peek(p);
                expect(p, FAB_IDENT, "column header");
                if (at(p, FAB_PIPE)) advance(p);
                else break;
            }
            while (at(p, FAB_NEWLINE)) advance(p);
            char rows[32][16][128];
            int nrows = 0;
            while (!at(p, FAB_DEDENT) && !at(p, FAB_EOF) && nrows < 32) {
                if (at(p, FAB_NEWLINE)) { advance(p); continue; }
                for (int c = 0; c < ncols; c++) {
                    FabParser cell = *p;
                    cell.buf = NULL; cell.len = 0; cell.cap = 0;
                    emit_expr(&cell, NULL);
                    p->pos = cell.pos;
                    snprintf(rows[nrows][c], 128, "%s", cell.buf ? cell.buf : "0");
                    free(cell.buf);
                    if (c + 1 < ncols) expect(p, FAB_PIPE, "'|'");
                }
                nrows++;
                while (at(p, FAB_NEWLINE)) advance(p);
            }
            if (at(p, FAB_DEDENT)) advance(p);
            advance(p);
            while (at(p, FAB_NEWLINE)) advance(p);
            uint32_t do_start = p->pos;
            uint32_t do_end = do_start;
            for (int r = 0; r < nrows; r++) {
                int row_scope = p->binding_count;
                sb_append(p, "{\n", 2);
                for (int c = 0; c < ncols; c++) {
                    /* AUDIT[ORANGE] FAB-21 (source): cases columns hardcode int64_t */
                    bind_local(p, cols[c], "int64_t");
                    sb_printf(p, "int64_t %.*s = (%s);\n",
                              (int)cols[c]->len, cols[c]->ptr, rows[r][c]);
                }
                p->pos = do_start;
                parse_block(p);
                p->binding_count = row_scope;
                do_end = p->pos;
                sb_append(p, "}\n", 2);
            }
            if (nrows == 0) {
                parse_block(p);
                do_end = p->pos;
            }
            p->pos = do_end;
        } else if (at_ident(p, "assert")) {
            advance(p);
            uint32_t aline = peek(p)->line;
            sb_append(p, "if (!(", 6);
            emit_expr(p, NULL);
            sb_printf(p, ")) { printf(\"FAIL: line %u\\n\"); return 1; }\n", aline);
        } else if (at_ident(p, "if")) {
            advance(p);
            sb_append(p, "if (", 4);
            emit_expr(p, NULL);
            sb_append(p, ") {\n", 4);
            expect(p, FAB_COLON, "':' after if");
            if (at(p, FAB_NEWLINE)) advance(p);
            parse_block(p);
            if (at_ident(p, "else")) {
                advance(p);
                expect(p, FAB_COLON, "':' after else");
                if (at(p, FAB_NEWLINE)) advance(p);
                sb_append(p, "} else {\n", 9);
                parse_block(p);
            }
            sb_append(p, "}\n", 2);
        } else if (at(p, FAB_LBRACK)) {
            advance(p);
            FabTok *vars[16];
            int nvars = 0;
            while (!at(p, FAB_RBRACK) && !at(p, FAB_EOF) && nvars < 16) {
                vars[nvars++] = peek(p);
                expect(p, FAB_IDENT, "destructuring variable");
                if (at(p, FAB_COMMA)) advance(p);
                else break;
            }
            expect(p, FAB_RBRACK, "']'");
            if (at(p, FAB_COLONEQ) || at(p, FAB_EQ)) advance(p);
            int id = p->tmp_id++;
            if (at(p, FAB_LBRACK)) {
                advance(p);
                sb_printf(p, "int64_t _fab_d_%d[] = {", id);
                int idx = 0;
                while (!at(p, FAB_RBRACK) && !at(p, FAB_EOF)) {
                    if (idx > 0) sb_append(p, ", ", 2);
                    emit_expr(p, NULL);
                    idx++;
                    if (at(p, FAB_COMMA)) advance(p);
                    else break;
                }
                expect(p, FAB_RBRACK, "']'");
                sb_append(p, "};\n", 3);
                for (int vi = 0; vi < nvars; vi++) {
                    if (vars[vi]->len == 1 && vars[vi]->ptr[0] == '_') continue;
                    sb_printf(p, "int64_t %.*s = _fab_d_%d[%d];\n",
                              (int)vars[vi]->len, vars[vi]->ptr, id, vi);
                }
            } else {
                sb_printf(p, "_fab_list_int64_t _fab_d_%d = ", id);
                emit_expr(p, NULL);
                sb_append(p, ";\n", 2);
                for (int vi = 0; vi < nvars; vi++) {
                    if (vars[vi]->len == 1 && vars[vi]->ptr[0] == '_') continue;
                    sb_printf(p, "int64_t %.*s = _fab_d_%d.data[%d];\n",
                              (int)vars[vi]->len, vars[vi]->ptr, id, vi);
                }
            }
            for (int vi = 0; vi < nvars; vi++)
                if (!ident_is(vars[vi], "_")) bind_local(p, vars[vi], "int64_t");
        } else if (p->pos + 1 < p->count && p->toks[p->pos + 1].kind == FAB_COLON &&
                   peek(p)->kind == FAB_IDENT) {
            FabTok *name = advance(p);
            advance(p); /* : */
            char vtype[128];
            map_type(p, vtype, sizeof(vtype));
            expect(p, FAB_EQ, "'='");
            bind_local(p, name, vtype);
            sb_printf(p, "%s %.*s = ", vtype, (int)name->len, name->ptr);
            if (at_ident(p, "sum") && p->pos + 3 < p->count &&
                p->toks[p->pos + 1].kind == FAB_LPAREN &&
                p->toks[p->pos + 2].kind == FAB_IDENT && ident_is(&p->toks[p->pos + 3], "in")) {
                emit_indexed_sum(p, name, vtype);
            } else if (CF_CSTR_PREFIX(vtype, "_fab_list_") && at(p, FAB_LBRACK)) {
                advance(p);
                int id = p->tmp_id++;
                const char *elem_t = "int64_t";
                if (strcmp(vtype, "_fab_list_double") == 0) elem_t = "double";
                else if (strcmp(vtype, "_fab_list_cstr") == 0) elem_t = "const char *";
                else if (strcmp(vtype, "_fab_list_int64_t") != 0) elem_t = vtype + 10;
                sb_printf(p, "{ 0 };\n%s _fab_arr_%d[] = {", elem_t, id);
                int cnt = 0;
                while (!at(p, FAB_RBRACK) && !at(p, FAB_EOF)) {
                    if (cnt > 0) sb_append(p, ", ", 2);
                    emit_expr(p, NULL);
                    cnt++;
                    if (at(p, FAB_COMMA)) advance(p);
                    else break;
                }
                expect(p, FAB_RBRACK, "']'");
                sb_printf(p, "};\n%.*s.data = _fab_arr_%d;\n%.*s.len = %d;\n",
                          (int)name->len, name->ptr, id, (int)name->len, name->ptr, cnt);
                while (at(p, FAB_NEWLINE)) advance(p);
            } else if (peek(p)->kind == FAB_IDENT && p->pos + 1 < p->count &&
                p->toks[p->pos + 1].kind == FAB_IDENT &&
                CF_STR_EQ_LIT(p->toks[p->pos + 1].ptr, p->toks[p->pos + 1].len, "with")) {
                FabTok *base = advance(p);
                advance(p); /* with */
                expect(p, FAB_LPAREN, "'(' after with");
                emit_ident(p, NULL, base);
                sb_append(p, ";\n", 2);
                while (!at(p, FAB_RPAREN) && !at(p, FAB_EOF)) {
                    FabTok *fld = peek(p);
                    expect(p, FAB_IDENT, "field name");
                    expect(p, FAB_COLON, "':'");
                    sb_printf(p, "%.*s.%.*s = ", (int)name->len, name->ptr, (int)fld->len, fld->ptr);
                    emit_expr(p, NULL);
                    sb_append(p, ";\n", 2);
                    if (at(p, FAB_COMMA)) advance(p);
                    else break;
                }
                expect(p, FAB_RPAREN, "')'");
                while (at(p, FAB_NEWLINE)) advance(p);
            } else {
                emit_pipeline_or_expr(p, false);
            }
        } else if (p->pos + 1 < p->count && p->toks[p->pos + 1].kind == FAB_COLONEQ) {
            FabTok *name = advance(p);
            advance(p); /* := */
            /* AUDIT[RED] FAB-05 (verified): := unconditionally binds int64_t (truncates 1.5) */
            bind_local(p, name, "int64_t");
            sb_printf(p, "int64_t %.*s = ", (int)name->len, name->ptr);
            emit_expr(p, NULL);
            sb_append(p, ";\n", 2);
        } else {
            emit_pipeline_or_expr(p, false);
        }
        while (at(p, FAB_NEWLINE)) advance(p);
    }
    if (at(p, FAB_DEDENT)) advance(p);
    for (int di = ndefer - 1; di >= 0; di--) sb_append(p, defers[di], strlen(defers[di]));
    p->binding_count = binding_start;
}

static void parse_top(FabParser *p);

static void parse_use(FabParser *p) {
    advance(p);
    char mod_path[128];
    size_t mlen = 0;
    FabTok *seg = peek(p);
    expect(p, FAB_IDENT, "module name");
    mlen += (size_t)snprintf(mod_path + mlen, sizeof(mod_path) - mlen, "%.*s", (int)seg->len, seg->ptr);
    while (at(p, FAB_DOT)) {
        advance(p);
        seg = peek(p);
        expect(p, FAB_IDENT, "module segment");
        mlen += (size_t)snprintf(mod_path + mlen, sizeof(mod_path) - mlen, "/%.*s", (int)seg->len, seg->ptr);
    }
    snprintf(mod_path + mlen, sizeof(mod_path) - mlen, ".fab");
    if (at(p, FAB_LPAREN)) {
        advance(p);
        while (!at(p, FAB_RPAREN) && !at(p, FAB_EOF)) {
            FabTok *item = peek(p);
            expect(p, FAB_IDENT, "import item");
            if (at_ident(p, "as")) {
                advance(p);
                FabTok *alias = peek(p);
                expect(p, FAB_IDENT, "import alias");
                /* AUDIT[RED] FAB-14 (source): emits unscoped #define aliases; loads whole module */
                sb_printf(p, "#define %.*s %.*s\n",
                          (int)alias->len, alias->ptr,
                          (int)item->len, item->ptr);
            }
            if (at(p, FAB_COMMA)) advance(p);
            else break;
        }
        expect(p, FAB_RPAREN, "')'");
    }
    bool already = false;
    for (int mi = 0; mi < p->loaded_mod_count; mi++) {
        if (strcmp(p->loaded_mods[mi], mod_path) == 0) { already = true; break; }
    }
    if (!already && p->loaded_mod_count < 32) {
        snprintf(p->loaded_mods[p->loaded_mod_count++], 128, "%s", mod_path);
        cf_safe_check_read(mod_path, "module", (int)seg->line);
        FILE *mf = cf_safe_fopen(mod_path);
        if (!mf) cf_die((int)seg->line, "fab: cannot open module '%s'", mod_path);
        fseek(mf, 0, SEEK_END);
        /* AUDIT[ORANGE] FAB-17 (source): ftell() cast to size_t without checking < 0 */
        long msz = ftell(mf);
        fseek(mf, 0, SEEK_SET);
        char *msrc = (char *)malloc((size_t)msz + 1);
        if (!msrc) cf_die((int)seg->line, "fab: out of memory");
        size_t nread = fread(msrc, 1, (size_t)msz, mf);
        msrc[nread] = '\0';
        fclose(mf);
        FabTok *saved_toks = p->toks;
        uint32_t saved_cnt = p->count;
        uint32_t saved_pos = p->pos;
        fab_lex(msrc, &p->toks, &p->count);
        p->pos = 0;
        uint32_t saved_file = p->debug_file;
        if (CF_DEBUG) p->debug_file = cf_debug_file(mod_path);
        parse_top(p);
        p->debug_file = saved_file;
        free(p->toks);
        free(msrc);
        p->toks = saved_toks;
        p->count = saved_cnt;
        p->pos = saved_pos;
    }
    while (at(p, FAB_NEWLINE)) advance(p);
}

static void parse_test(FabParser *p) {
    advance(p);
    FabTok *tname = peek(p);
    expect(p, FAB_STR, "test name string");
    while (at(p, FAB_NEWLINE)) advance(p);
    int tid = p->tmp_id++;
    sb_printf(p, "static int _fab_test_%d(void) {\n", tid);
    parse_block(p);
    sb_printf(p, "printf(\"[PASS] %.*s\\n\");\nreturn 0;\n}\n\n", (int)tname->len, tname->ptr);
}

static FabFnDef *register_function(FabParser *p, const FabTok *name, int owner) {
    if (owner >= 0 && find_function(p, name, owner))
        cf_die((int)name->line, "fab: duplicate method '%.*s'", (int)name->len, name->ptr);
    if (p->fn_count == p->fn_capacity) {
        size_t capacity = p->fn_capacity ? p->fn_capacity * 2 : 32;
        FabFnDef *fns = realloc(p->fns, capacity * sizeof(*fns));
        if (!fns) cf_die((int)name->line, "fab: out of memory");
        p->fns = fns;
        p->fn_capacity = capacity;
    }
    FabFnDef *fn = &p->fns[p->fn_count++];
    *fn = (FabFnDef){.owner = owner, .decl_pos = p->pos};
    snprintf(fn->name, sizeof(fn->name), "%.*s", (int)name->len, name->ptr);
    return fn;
}

static void skip_method(FabParser *p) {
    while (!at(p, FAB_NEWLINE) && !at(p, FAB_DEDENT) && !at(p, FAB_EOF)) advance(p);
    while (at(p, FAB_NEWLINE)) advance(p);
    if (!at(p, FAB_INDENT)) return;
    int depth = 1;
    advance(p);
    while (depth && !at(p, FAB_EOF)) {
        FabTokKind kind = advance(p)->kind;
        if (kind == FAB_INDENT) depth++;
        if (kind == FAB_DEDENT) depth--;
    }
}

static void parse_function(FabParser *p, FabFnDef *fn, bool declaration, bool is_extern) {
    FabTok *name = peek(p);
    expect(p, FAB_IDENT, "function name");
    expect(p, FAB_LPAREN, "'('");
    int binding_start = p->binding_count;
    bool method = fn && fn->owner >= 0;
    p->self_type = method ? p->structs[fn->owner].name : NULL;

    char params[512] = "";
    size_t plen = 0;
    int argc = 0;
    if (method) {
        plen = (size_t)snprintf(params, sizeof(params), "%s *_fab_self", p->self_type);
        argc = 1;
    }
    bool variadic = false;
    while (!at(p, FAB_RPAREN) && !at(p, FAB_EOF)) {
        bool ellipsis = at(p, FAB_ELLIPSIS);
        FabTok *param = advance(p);
        char type[128] = "int64_t";
        if (!ellipsis) {
            if (param->kind != FAB_IDENT) cf_die((int)param->line, "fab: expected parameter name");
            if (at(p, FAB_COLON)) {
                advance(p);
                map_type(p, type, sizeof(type));
            }
            bind_local(p, param, type);
            if (at(p, FAB_EQ)) {
                advance(p);
                FabParser def = *p;
                def.buf = NULL; def.len = 0; def.cap = 0;
                emit_expr(&def, NULL);
                p->pos = def.pos;
                if (fn && argc < 16 && def.buf) snprintf(fn->pdefs[argc], 128, "%s", def.buf);
                free(def.buf);
            }
            argc++;
        }

        int n = ellipsis
            ? snprintf(params + plen, sizeof(params) - plen, "%s...", plen ? ", " : "")
            : snprintf(params + plen, sizeof(params) - plen, "%s%s %.*s",
                       plen ? ", " : "", type, (int)param->len, param->ptr);
        if (n < 0 || (size_t)n >= sizeof(params) - plen)
            cf_die((int)param->line, "fab: parameter list too long");
        plen += (size_t)n;
        if (ellipsis) {
            variadic = true;
            break;
        }
        if (at(p, FAB_COMMA)) advance(p);
    }
    expect(p, FAB_RPAREN, "')'");

    char result[128];
    if (at(p, FAB_ARROW)) {
        advance(p);
        map_type(p, result, sizeof(result));
    } else {
        const char *type = !method && ident_is(name, "main") ? "int" : at(p, FAB_EQ) ? "int64_t" : "void";
        snprintf(result, sizeof(result), "%s", type);
    }
    if (fn) {
        fn->nparams = argc;
        fn->variadic = variadic;
        snprintf(fn->result, sizeof(fn->result), "%s", result);
    }

    if (CF_DEBUG) sb_printf(p, CF_DEBUG_MARK, p->debug_file, name->line);
    if (method)
        sb_printf(p, "static %s _fab_method_%zu(%s)", result, (size_t)(fn - p->fns), params);
    else
        sb_printf(p, "%s%s %.*s(%s)", is_extern ? "extern " : "", result,
                  (int)name->len, name->ptr, plen ? params : "void");

    if (declaration || is_extern) {
        sb_append(p, ";\n", 2);
    } else {
        sb_append(p, " {\n", 3);
        if (at(p, FAB_EQ)) {
            advance(p);
            while (at(p, FAB_NEWLINE)) advance(p);
            bool indented = at(p, FAB_INDENT);
            if (indented) advance(p);
            if (CF_DEBUG) sb_printf(p, CF_DEBUG_MARK, p->debug_file, peek(p)->line);
            emit_pipeline_or_expr(p, strcmp(result, "void") != 0);
            if (indented) {
                while (at(p, FAB_NEWLINE)) advance(p);
                expect(p, FAB_DEDENT, "end of expression body");
            }
        } else {
            expect(p, FAB_COLON, "':' or '='");
            while (at(p, FAB_NEWLINE)) advance(p);
            parse_block(p);
        }
        sb_append(p, "}\n\n", 3);
    }
    p->binding_count = binding_start;
    p->self_type = NULL;
}

static void parse_top(FabParser *p) {
    while (!at(p, FAB_EOF)) {
        if (at(p, FAB_NEWLINE)) { advance(p); continue; }
        if (at_ident(p, "use")) {
            parse_use(p);
            continue;
        }
        if (at_ident(p, "test")) {
            parse_test(p);
            continue;
        }
        /* AUDIT[ORANGE] FAB-18 (source): pub visibility modifier parsed and discarded */
        if (at_ident(p, "pub")) advance(p);
        if (at_ident(p, "enum")) {
            advance(p);
            FabTok *ename = peek(p);
            expect(p, FAB_IDENT, "enum name");
            while (at(p, FAB_NEWLINE)) advance(p);
            expect(p, FAB_INDENT, "indented enum variants");
            char enum_name[64];
            snprintf(enum_name, sizeof(enum_name), "%.*s", (int)ename->len, ename->ptr);

            typedef struct {
                char name[64];
                int nfields;
                char fnames[8][64];
                char ftypes[8][64];
            } EnumVar;
            EnumVar vars[32];
            int nvars = 0;

            while (!at(p, FAB_DEDENT) && !at(p, FAB_EOF) && nvars < 32) {
                if (at(p, FAB_NEWLINE)) { advance(p); continue; }
                FabTok *vname = peek(p);
                expect(p, FAB_IDENT, "variant name");
                EnumVar *v = &vars[nvars++];
                memset(v, 0, sizeof(*v));
                snprintf(v->name, sizeof(v->name), "%.*s", (int)vname->len, vname->ptr);
                if (at(p, FAB_LPAREN)) {
                    advance(p);
                    while (!at(p, FAB_RPAREN) && !at(p, FAB_EOF) && v->nfields < 8) {
                        FabTok *fn = peek(p);
                        expect(p, FAB_IDENT, "variant field name");
                        if (at(p, FAB_COLON)) {
                            advance(p);
                            map_type(p, v->ftypes[v->nfields], sizeof(v->ftypes[0]));
                            snprintf(v->fnames[v->nfields], sizeof(v->fnames[0]), "%.*s", (int)fn->len, fn->ptr);
            } else {
                            snprintf(v->ftypes[v->nfields], sizeof(v->ftypes[0]), "int64_t");
                            snprintf(v->fnames[v->nfields], sizeof(v->fnames[0]), "f%d", v->nfields);
                        }
                        v->nfields++;
                        if (at(p, FAB_COMMA)) advance(p);
                        else break;
                    }
                    expect(p, FAB_RPAREN, "')'");
                }
                while (at(p, FAB_NEWLINE)) advance(p);
            }
            if (at(p, FAB_DEDENT)) advance(p);
            for (int i = 0; i < nvars; i++) {
                if (p->enum_var_count < 64) {
                    FabEnumVar *dst = &p->enum_vars[p->enum_var_count++];
                    memset(dst, 0, sizeof(*dst));
                    snprintf(dst->name, sizeof(dst->name), "%s", vars[i].name);
                    snprintf(dst->enum_name, sizeof(dst->enum_name), "%s", enum_name);
                    dst->nfields = vars[i].nfields;
                    for (int j = 0; j < vars[i].nfields; j++) {
                        snprintf(dst->fnames[j], 64, "%s", vars[i].fnames[j]);
                        snprintf(dst->ftypes[j], 64, "%s", vars[i].ftypes[j]);
                    }
                }
            }
            sb_printf(p, "typedef enum {\n");
            for (int i = 0; i < nvars; i++) {
                sb_printf(p, "    %s_TAG_%s,\n", enum_name, vars[i].name);
            }
            sb_printf(p, "} %s_Tag;\n", enum_name);
            sb_printf(p, "typedef struct {\n    %s_Tag tag;\n    union {\n", enum_name);
            bool has_payload = false;
            for (int i = 0; i < nvars; i++) {
                if (vars[i].nfields > 0) {
                    has_payload = true;
                    sb_printf(p, "        struct { ");
                    for (int j = 0; j < vars[i].nfields; j++) {
                        sb_printf(p, "%s %s; ", vars[i].ftypes[j], vars[i].fnames[j]);
                    }
                    sb_printf(p, "} %s;\n", vars[i].name);
                }
            }
            if (!has_payload) sb_printf(p, "        int _unused;\n");
            sb_printf(p, "    } u;\n} %s;\n", enum_name);

            for (int i = 0; i < nvars; i++) {
                if (vars[i].nfields == 0) {
                    sb_printf(p, "#define %s ((%s){ .tag = %s_TAG_%s })\n",
                              vars[i].name, enum_name, enum_name, vars[i].name);
            } else {
                    sb_printf(p, "static inline %s %s(", enum_name, vars[i].name);
                    for (int j = 0; j < vars[i].nfields; j++) {
                        if (j > 0) sb_append(p, ", ", 2);
                        sb_printf(p, "%s _a%d", vars[i].ftypes[j], j);
                    }
                    sb_printf(p, ") { %s _r; _r.tag = %s_TAG_%s; ", enum_name, enum_name, vars[i].name);
                    for (int j = 0; j < vars[i].nfields; j++) {
                        sb_printf(p, "_r.u.%s.%s = _a%d; ", vars[i].name, vars[i].fnames[j], j);
                    }
                    sb_printf(p, "return _r; }\n");
                }
            }
            sb_append(p, "\n", 1);
            continue;
        }
        if (at_ident(p, "struct")) {
            advance(p);
            FabTok *sname = peek(p);
            expect(p, FAB_IDENT, "struct name");
            while (at(p, FAB_NEWLINE)) advance(p);
            expect(p, FAB_INDENT, "indented struct fields");
            sb_printf(p, "typedef struct {\n");
            FabStructDef *sd = (p->struct_count < 32) ? &p->structs[p->struct_count++] : NULL;
            int owner = sd ? (int)(sd - p->structs) : -1;
            size_t first_method = p->fn_count;
            if (sd) {
                memset(sd, 0, sizeof(*sd));
                snprintf(sd->name, sizeof(sd->name), "%.*s", (int)sname->len, sname->ptr);
            }
            while (!at(p, FAB_DEDENT) && !at(p, FAB_EOF)) {
                if (at(p, FAB_NEWLINE)) { advance(p); continue; }
                /* AUDIT[ORANGE] FAB-22 (source): struct body allows use/test directives */
                if (at_ident(p, "use")) {
                    parse_use(p);
                    continue;
                }
                if (at_ident(p, "test")) {
                    parse_test(p);
                    continue;
                }
                /* AUDIT[ORANGE] FAB-18 (source): pub visibility modifier parsed and discarded */
                if (at_ident(p, "pub")) advance(p);
                FabTok *fld = peek(p);
                /* AUDIT[ORANGE] FAB-23 (source): reads toks[pos+1] relying on EOF sentinel */
                if (fld->kind == FAB_IDENT && p->toks[p->pos + 1].kind == FAB_LPAREN) {
                    if (owner < 0) cf_die((int)fld->line, "fab: too many structs");
                    register_function(p, fld, owner);
                    skip_method(p);
                    continue;
                }
                expect(p, FAB_IDENT, "field name");
                expect(p, FAB_COLON, "':'");
                char ftype[128];
                map_type(p, ftype, sizeof(ftype));
                sb_printf(p, "    %s %.*s;\n", ftype, (int)fld->len, fld->ptr);
                /* AUDIT[ORANGE] FAB-16 (source): silently drops field metadata past cap 16 */
                int fi = (sd && sd->nfields < 16) ? sd->nfields++ : -1;
                if (fi >= 0) {
                    snprintf(sd->fnames[fi], 64, "%.*s", (int)fld->len, fld->ptr);
                    snprintf(sd->ftypes[fi], sizeof(sd->ftypes[fi]), "%s", ftype);
                }
                if (at(p, FAB_EQ)) {
                    advance(p);
                    FabParser skip = *p;
                    skip.buf = NULL; skip.len = 0; skip.cap = 0;
                    emit_expr(&skip, NULL);
                    p->pos = skip.pos;
                    /* AUDIT[RED] FAB-07 (verified): struct field defaults parsed and discarded */
                    free(skip.buf);
                }
                while (at(p, FAB_NEWLINE)) advance(p);
            }
            if (at(p, FAB_DEDENT)) advance(p);
            sb_printf(p, "} %.*s;\n", (int)sname->len, sname->ptr);
            sb_printf(p, "typedef struct { bool has_val; %.*s val; } _fab_opt_%.*s;\n",
                      (int)sname->len, sname->ptr, (int)sname->len, sname->ptr);
            sb_printf(p, "typedef struct { %.*s *data; int64_t len; } _fab_list_%.*s;\n\n",
                      (int)sname->len, sname->ptr, (int)sname->len, sname->ptr);
            uint32_t next_decl = p->pos;
            if (owner >= 0) {
                /* Sibling methods can call each other in any declaration order. */
                for (int pass = 0; pass < 2; pass++) {
                    for (size_t i = first_method; i < p->fn_count; i++) {
                        FabFnDef *method = &p->fns[i];
                        if (method->owner != owner) continue;
                        p->pos = method->decl_pos;
                        parse_function(p, method, pass == 0, false);
                    }
                }
            }
            p->pos = next_decl;
            continue;
        }
        bool is_extern = at_ident(p, "extern");
        if (is_extern) advance(p);
        FabFnDef *fn = is_extern ? NULL : register_function(p, peek(p), -1);
        parse_function(p, fn, false, is_extern);
    }
}

void fab_compile_pipeline(const char *src) {
    FabBinding bindings[MAX_LOCALS];
    FabParser p = {.bindings = bindings};
    fab_lex(src, &p.toks, &p.count);
    const char *prelude =
        "typedef signed char int8_t; typedef short int16_t; typedef int int32_t; typedef long long int64_t;\n"
        "typedef unsigned char uint8_t; typedef unsigned short uint16_t; typedef unsigned int uint32_t; typedef unsigned long long uint64_t;\n"
        "typedef _Bool bool;\n"
        "typedef struct { bool has_val; int64_t val; } _fab_opt_int64_t;\n"
        "typedef struct { bool has_val; double val; } _fab_opt_double;\n"
        "typedef struct { bool has_val; const char *val; } _fab_opt_cstr;\n"
        "typedef struct { bool is_ok; int64_t ok_val; const char *err_val; } _fab_res_int64_t_cstr;\n"
        "typedef struct { int64_t *data; int64_t len; } _fab_list_int64_t;\n"
        "typedef struct { int64_t data[256]; int64_t len; } _fab_stack_int64_t;\n"
        /* AUDIT[BLACK] FAB-04 (source): fixed data[256] stack has zero bounds checks */
        "static inline void _fab_spush(_fab_stack_int64_t *s, int64_t v) { s->data[s->len++] = v; }\n"
        "static inline int64_t _fab_spop(_fab_stack_int64_t *s) { return s->data[--s->len]; }\n"
        "static inline int64_t _fab_speek(_fab_stack_int64_t *s) { return s->data[s->len - 1]; }\n"
        "static inline void _fab_sdup(_fab_stack_int64_t *s) { s->data[s->len] = s->data[s->len - 1]; s->len++; }\n"
        "static inline void _fab_sswap(_fab_stack_int64_t *s) { int64_t t = s->data[s->len - 1]; s->data[s->len - 1] = s->data[s->len - 2]; s->data[s->len - 2] = t; }\n"
        "static inline void _fab_sdrop(_fab_stack_int64_t *s) { s->len--; }\n"
        "typedef struct { double *data; int64_t len; } _fab_list_double;\n"
        "typedef struct { const char **data; int64_t len; } _fab_list_cstr;\n"
        "extern int printf(const char *fmt, ...);\n"
        "static inline void print(const char *msg) { printf(\"%s\\n\", msg); }\n"
        "static inline void print_inline(const char *msg) { printf(\"%s\", msg); }\n\n";
    sb_append(&p, prelude, strlen(prelude));
    if (CF_DEBUG) p.debug_file = 1;
    parse_top(&p);
    free(p.fns);
    free(p.toks);
    cf_compile_pipeline(p.buf);
    free(p.buf);
}
