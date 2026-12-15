#if !defined(_WIN32) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif
#include "frontend/frontend.h"
#include "cfabric_ir.h"
#include "ts_runtime.h"
#include "ts_number.h"

#include <ctype.h>
#include <limits.h>
#include <stdlib.h>

enum {
    TS_NAME = 256, TS_NUM, TS_STRING, TS_CONSOLE, TS_FUNCTION, TS_EXPORT, TS_LET, TS_CONST, TS_RETURN,
    TS_IF, TS_ELSE, TS_WHILE, TS_TRUE, TS_FALSE, TS_NULL, TS_UNDEFINED, TS_VOID,
    TS_IMPORT, TS_INTERFACE, TS_EXTENDS, TS_DEFAULT,
    TS_FOR, TS_BREAK, TS_CONTINUE, TS_INC, TS_DEC, TS_ADD_ASSIGN, TS_SUB_ASSIGN,
    TS_TYPEOF, TS_OPTIONAL, TS_NULLISH, TS_THROW, TS_NEW, TS_ENUM,
    TS_SWITCH, TS_CASE, TS_VAR, TS_CLASS, TS_THIS, TS_TRY, TS_CATCH, TS_FINALLY, TS_DO,
    TS_AWAIT, TS_DELETE, TS_INSTANCEOF, TS_IN, TS_ARROW, TS_SPREAD, TS_NULLISH_ASSIGN,
    TS_TEMPLATE_HEAD, TS_TEMPLATE_MIDDLE, TS_TEMPLATE_END,
    TS_EQ, TS_NE, TS_LE, TS_GE, TS_AND, TS_OR, TS_UNSUPPORTED,
};

/* Stay within the eight ARM64 argument registers for each type. macOS uses
 * compact stack slots for small C parameters once those registers fill up. */
enum { TS_MAX_PARAMS = 8 };
enum { TS_TYPE_STRING = TY_U16, TS_TYPE_ANY = TY_U64, TS_TYPE_PARTS = TY_I8, TS_TYPE_CONCAT = 255 };

typedef struct {
    CfStr text;
    int kind;
    int line;
} TsToken;

typedef struct {
    TsToken token;
    const char *next;
    int next_line, previous_line;
    uint8_t template_count;
    uint16_t braces[16]; /* unmatched object/block braces per interpolation */
} TsLexer;

typedef struct {
    CfStr name;
    TsLexer body;
    uint32_t file;
    uint32_t first_default;
    uint8_t required;
} TsFunction;

typedef struct {
    uint32_t first_method;
    size_t prefix_len;
    uint32_t method_count;
} TsModule;

typedef struct {
    uint32_t param_offset;
    uint8_t count, result;
} TsSignature;

typedef struct {
    uint8_t type;
    uint16_t wire;
} TsValue;

typedef struct {
    TsValue left, right;
    uint32_t count;
} TsConcat;

typedef struct {
    CfStr name;
    uint16_t slot;
    uint8_t type;
    bool read_only;
} TsLocal;

typedef struct TsControl {
    unsigned first_local;
    uint32_t step, end;
    struct TsControl *outer;
    bool is_switch, has_break;
} TsControl;

typedef struct {
    TsLexer lex;
    IPCore *core;
    uint32_t file;
    TsControl *control;
    TsLocal locals[MAX_LOCALS];
    unsigned local_count;
    unsigned depth;
    bool syntax_only;
    uint32_t concat_count;
} TsParser;

/* Source slices, including parameter names, must survive both passes. */
enum { TS_MAX_FILES = 512, TS_IMPORT_BYTES = 4 * SRC_BUF_INITIAL_SIZE };
typedef struct {
    const char *path;
    bool loading, declaration;
} TsFile;

enum TsBindingKind { TS_TYPE, TS_FUNC, TS_NATIVE, TS_GLOBAL, TS_ENUM_OBJECT, TS_AMBIENT, TS_NAMESPACE, TS_BUILTIN };
typedef struct {
    CfStr name;
    uint32_t file, id;
    enum TsBindingKind kind;
    bool exported;
} TsBinding;

typedef struct {
    TsLexer lex;
    uint32_t file;
    int global; /* -1 for a call statement */
    uint8_t type;
    bool is_enum;
} TsInitializer;

static TsFile files[TS_MAX_FILES];
static char import_text[TS_IMPORT_BYTES];
static TsBinding bindings[MAX_CORES * 2];
/* An export alias neither creates a local name nor requires the declaration
 * to precede the export list. Resolve it once the file has been registered. */
typedef struct {
    uint32_t file;
    TsToken local, name;
    const TsBinding *binding;
} TsExport;
static TsExport exports[MAX_CORES * 2];
static uint32_t export_count;
static TsInitializer initializers[MAX_CORES];
static uint32_t file_count, import_used, binding_count, initializer_count;

/* Signatures and bodies are registered before lowering, so direct calls may
 * refer to functions declared later in the file. */
static TsFunction functions[MAX_CORES];
static TsToken defaults[MAX_CORES];
static uint32_t default_count;
static TsModule modules[MAX_CORES];
static uint16_t native_methods[MAX_EXTERNS];
static uint32_t module_count, method_count;
/* Concatenations stay in the frontend until their consumer is known. The
 * temporary array doubles as a traversal stack while flattening the tree. */
static TsConcat concats[MAX_NODES];
static TsValue concat_parts[MAX_NODES];

static bool digit(char c) { return c >= '0' && c <= '9'; }

static bool name_start(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$';
}

static int keyword(CfStr name) {
    static const struct { CfStr text; int kind; } words[] = {
        {CF_STR_INIT("function"), TS_FUNCTION}, {CF_STR_INIT("export"), TS_EXPORT},
        {CF_STR_INIT("let"), TS_LET}, {CF_STR_INIT("const"), TS_CONST},
        {CF_STR_INIT("return"), TS_RETURN}, {CF_STR_INIT("if"), TS_IF},
        {CF_STR_INIT("else"), TS_ELSE}, {CF_STR_INIT("while"), TS_WHILE},
        {CF_STR_INIT("true"), TS_TRUE}, {CF_STR_INIT("false"), TS_FALSE},
        {CF_STR_INIT("null"), TS_NULL}, {CF_STR_INIT("undefined"), TS_UNDEFINED},
        {CF_STR_INIT("void"), TS_VOID}, {CF_STR_INIT("console"), TS_CONSOLE},
        {CF_STR_INIT("import"), TS_IMPORT}, {CF_STR_INIT("interface"), TS_INTERFACE},
        {CF_STR_INIT("extends"), TS_EXTENDS}, {CF_STR_INIT("default"), TS_DEFAULT},
        {CF_STR_INIT("for"), TS_FOR}, {CF_STR_INIT("break"), TS_BREAK},
        {CF_STR_INIT("continue"), TS_CONTINUE},
        {CF_STR_INIT("typeof"), TS_TYPEOF},
        {CF_STR_INIT("throw"), TS_THROW}, {CF_STR_INIT("new"), TS_NEW},
        {CF_STR_INIT("enum"), TS_ENUM},
        {CF_STR_INIT("switch"), TS_SWITCH}, {CF_STR_INIT("case"), TS_CASE},
        {CF_STR_INIT("var"), TS_VAR}, {CF_STR_INIT("class"), TS_CLASS},
        {CF_STR_INIT("this"), TS_THIS}, {CF_STR_INIT("try"), TS_TRY},
        {CF_STR_INIT("catch"), TS_CATCH}, {CF_STR_INIT("finally"), TS_FINALLY},
        {CF_STR_INIT("do"), TS_DO}, {CF_STR_INIT("await"), TS_AWAIT},
        {CF_STR_INIT("delete"), TS_DELETE}, {CF_STR_INIT("instanceof"), TS_INSTANCEOF},
        {CF_STR_INIT("in"), TS_IN},
    };
    static const char *const reserved[] = {
        "debugger", "implements", "package", "private",
        "protected", "public", "static", "super", "with", "yield",
    };
    for (size_t i = 0; i < sizeof(words) / sizeof(*words); i++)
        if (cf_str_eq(name, words[i].text)) return words[i].kind;
    for (size_t i = 0; i < sizeof(reserved) / sizeof(*reserved); i++)
        if (cf_str_eq(name, cf_str_cstr(reserved[i]))) return TS_UNSUPPORTED;
    return TS_NAME;
}

static void advance(TsLexer *lex) {
    static const struct { CfStr text; int kind; } operators[] = {
        {CF_STR_INIT("=>"), TS_ARROW}, {CF_STR_INIT("..."), TS_SPREAD},
        {CF_STR_INIT("?" "?="), TS_NULLISH_ASSIGN},
        {CF_STR_INIT("==="), TS_EQ}, {CF_STR_INIT("!=="), TS_NE},
        {CF_STR_INIT("<="), TS_LE}, {CF_STR_INIT(">="), TS_GE},
        {CF_STR_INIT("&&"), TS_AND}, {CF_STR_INIT("||"), TS_OR},
        {CF_STR_INIT("++"), TS_INC}, {CF_STR_INIT("--"), TS_DEC},
        {CF_STR_INIT("+="), TS_ADD_ASSIGN}, {CF_STR_INIT("-="), TS_SUB_ASSIGN},
        {CF_STR_INIT("?."), TS_OPTIONAL}, {CF_STR_INIT("??"), TS_NULLISH},
    };
    const char *s = lex->next;
    int line = lex->next_line ? lex->next_line : lex->token.line;
    lex->previous_line = line;
    if (!lex->token.text.ptr && s[0] == '#' && s[1] == '!')
        while (*s && *s != '\n' && *s != '\r') s++;
    for (;;) {
        if (isspace((unsigned char)*s)) {
            line += *s == '\n' || (*s == '\r' && s[1] != '\n');
            s++;
        } else if (s[0] == '/' && s[1] == '/') {
            while (*s && *s != '\n' && *s != '\r') s++;
        } else if (s[0] == '/' && s[1] == '*') {
            int start_line = line;
            s += 2;
            while (*s && !(s[0] == '*' && s[1] == '/')) {
                line += *s == '\n' || (*s == '\r' && s[1] != '\n');
                s++;
            }
            if (!*s) cf_die(start_line, "TypeScript: unterminated block comment");
            s += 2;
        } else {
            break;
        }
    }

    const char *start = s;
    int kind = (unsigned char)*s;
    int start_line = line;
    bool resume = *s == '}' && lex->template_count && !lex->braces[lex->template_count - 1];
    if (*s == '`' || resume) {
        /* Each fragment has one delimiter at either end for decode_literal.
         * Keep interpolation braces out of the function-body scanner. */
        s++;
        if (resume) lex->template_count--;
        while (*s && *s != '`' && !(s[0] == '$' && s[1] == '{')) {
            if (*s == '\\' && s[1]) s++;
            line += *s == '\n' || (*s == '\r' && s[1] != '\n');
            s++;
        }
        if (!*s) cf_die(start_line, "TypeScript: unterminated template literal");
        kind = TS_TEMPLATE_END;
        if (*s++ == '$') {
            if (lex->template_count == sizeof(lex->braces) / sizeof(*lex->braces))
                cf_die(line, "TypeScript: template nesting limit exceeded");
            lex->braces[lex->template_count++] = 0;
            kind = resume ? TS_TEMPLATE_MIDDLE : TS_TEMPLATE_HEAD;
        }
    } else if (name_start(*s)) {
        do { s++; } while (name_start(*s) || digit(*s));
        kind = keyword(cf_str_between(start, s));
    } else if (*s == '\'' || *s == '"') {
        char quote = *s++;
        while (*s && *s != quote && *s != '\n' && *s != '\r') {
            if (*s == '\\' && s[1] && s[1] != '\n' && s[1] != '\r') s++;
            s++;
        }
        if (*s != quote) cf_die(line, "TypeScript: unterminated string literal");
        s++;
        kind = TS_STRING;
    } else if (*s == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
        if (!isxdigit((unsigned char)*s)) cf_die(line, "TypeScript: expected hexadecimal digits");
        while (isxdigit((unsigned char)*s)) s++;
        if (name_start(*s)) cf_die(line, "TypeScript: invalid hexadecimal literal");
        kind = TS_NUM;
    } else if (digit(*s) || (*s == '.' && digit(s[1]))) {
        if (*s == '0' && digit(s[1])) cf_die(line, "TypeScript: leading zero in decimal literal");
        while (digit(*s)) s++;
        if (*s == '.') {
            s++;
            while (digit(*s)) s++;
        }
        if (*s == 'e' || *s == 'E') {
            s++;
            if (*s == '+' || *s == '-') s++;
            if (!digit(*s)) cf_die(line, "TypeScript: expected digits in decimal exponent");
            while (digit(*s)) s++;
        }
        kind = TS_NUM;
    } else if (*s) {
        s++;
        for (size_t i = 0; i < sizeof(operators) / sizeof(*operators); i++) {
            CfStr op = operators[i].text;
            if (strncmp(start, op.ptr, op.len) != 0) continue;
            s = start + op.len;
            kind = operators[i].kind;
            break;
        }
    }
    if (lex->template_count) {
        uint16_t *depth = &lex->braces[lex->template_count - 1];
        if (!kind) cf_die(line, "TypeScript: unterminated template interpolation");
        if (kind == '{' && ++*depth == 0) cf_die(line, "TypeScript: too many nested braces");
        if (kind == '}') (*depth)--;
    }
    lex->token = (TsToken){cf_str_between(start, s), kind, start_line};
    if (kind == TS_TEMPLATE_HEAD || kind == TS_TEMPLATE_MIDDLE) s++; /* opening brace */
    lex->next_line = line;
    lex->next = s;
}

static bool take(TsParser *p, int kind) {
    if (p->lex.token.kind != kind) return false;
    advance(&p->lex);
    return true;
}

static void expect(TsParser *p, int kind, const char *what) {
    if (!take(p, kind)) cf_die(p->lex.token.line, "TypeScript: expected %s", what);
}

static TsToken name_token(TsParser *p) {
    TsToken name = p->lex.token;
    expect(p, TS_NAME, "an identifier");
    if (name.text.len >= CF_IDENT_SIZE) cf_die(name.line, "TypeScript: identifier too long");
    return name;
}

static void expect_word(TsParser *p, const char *word) {
    TsToken token = name_token(p);
    if (!cf_str_eq(token.text, cf_str_cstr(word))) cf_die(token.line, "TypeScript: expected '%s'", word);
}

static bool take_word(TsParser *p, CfStr word) {
    return p->lex.token.kind == TS_NAME && cf_str_eq(p->lex.token.text, word) && take(p, TS_NAME);
}

static const TsBinding *find_binding(uint32_t file, CfStr name) {
    for (uint32_t i = 0; i < binding_count; i++)
        if (bindings[i].file == file && cf_str_eq(bindings[i].name, name)) return &bindings[i];
    return NULL;
}

static const TsBinding *find_export(uint32_t file, CfStr name) {
    const TsBinding *binding = find_binding(file, name);
    if (binding && binding->exported) return binding;
    for (uint32_t i = 0; i < export_count; i++)
        if (exports[i].file == file && cf_str_eq(exports[i].name.text, name)) return exports[i].binding;
    return NULL;
}

static void bind_name(TsParser *p, TsToken name, enum TsBindingKind kind, uint32_t id, bool exported) {
    if (find_binding(p->file, name.text))
        cf_die(name.line, "TypeScript: duplicate binding '%.*s'", CF_STR_FMT(name.text));
    if (binding_count == sizeof(bindings) / sizeof(*bindings))
        cf_die(name.line, "TypeScript: too many module bindings");
    bindings[binding_count++] = (TsBinding){name.text, p->file, id, kind, exported};
}

static void skip_body(TsParser *p);
static void enter(TsParser *p);
static uint8_t parse_type(TsParser *p, bool allow_void, bool native_spec, bool allow_int32);

static void syntax_members(TsParser *p);
static void syntax_parameters(TsParser *p);
static void syntax_end(TsParser *p);

static uint8_t type_atom(TsParser *p, bool allow_void, bool native_spec, bool allow_int32) {
    TsToken tok = p->lex.token;
    if (allow_void && take(p, TS_VOID)) return TY_VOID;
    if (p->syntax_only && tok.kind == '(') {
        enter(p);
        syntax_parameters(p);
        expect(p, TS_ARROW, "'=>' after function type parameters");
        parse_type(p, true, false, false);
        p->depth--;
        return TS_TYPE_ANY;
    }
    if (!native_spec && take(p, '[')) {
        enter(p);
        while (p->lex.token.kind != ']') {
            parse_type(p, false, false, false);
            if (!take(p, ',')) break;
        }
        expect(p, ']', "']' after tuple type");
        p->depth--;
        return TS_TYPE_ANY;
    }
    if (!native_spec && tok.kind == '{') {
        if (p->syntax_only) syntax_members(p);
        else skip_body(p);
        return TS_TYPE_ANY;
    }
    if (!native_spec && (take(p, TS_UNDEFINED) || take(p, TS_NULL) || take(p, TS_STRING) ||
                         take(p, TS_NUM) || take(p, TS_TRUE) || take(p, TS_FALSE)))
        return TS_TYPE_ANY;
    if (take(p, TS_NAME)) {
        if (p->syntax_only) {
            while (take(p, '.')) name_token(p);
            if (take(p, '<')) {
                enter(p);
                do { parse_type(p, true, false, false); } while (take(p, ',') && p->lex.token.kind != '>');
                expect(p, '>', "'>' after type arguments");
                p->depth--;
            }
            return TS_TYPE_ANY;
        }
        if (cf_str_eq(tok.text, CF_STR_LIT("number"))) return TY_F64;
        if (cf_str_eq(tok.text, CF_STR_LIT("boolean"))) return TY_BOOL;
        if (!native_spec && cf_str_eq(tok.text, CF_STR_LIT("string"))) return TS_TYPE_STRING;
        if (!native_spec) {
            const TsBinding *binding = find_binding(p->file, tok.text);
            bool record = cf_str_eq(tok.text, CF_STR_LIT("Record"));
            if (record || cf_str_eq(tok.text, CF_STR_LIT("Array")) ||
                cf_str_eq(tok.text, CF_STR_LIT("ReadonlyArray"))) {
                enter(p);
                expect(p, '<', "'<' before type arguments");
                parse_type(p, false, false, false);
                if (record) {
                    expect(p, ',', "',' before Record value type");
                    parse_type(p, false, false, false);
                }
                expect(p, '>', "'>' after type arguments");
                p->depth--;
                return TS_TYPE_ANY;
            }
            if (cf_str_eq(tok.text, CF_STR_LIT("Buffer")) ||
                cf_str_eq(tok.text, CF_STR_LIT("any")) || cf_str_eq(tok.text, CF_STR_LIT("unknown")) ||
                (binding && (binding->kind == TS_TYPE || binding->kind == TS_ENUM_OBJECT))) return TS_TYPE_ANY;
        }
        if (allow_int32 && cf_str_eq(tok.text, CF_STR_LIT("Int32"))) return TY_I32;
    }
    cf_die(tok.line, "TypeScript: unsupported type '%.*s'", CF_STR_FMT(tok.text));
}

/* Structural types share the boxed representation of objects and JSON.
 * The native module ABI continues to accept only its scalar types. */
static uint8_t parse_type(TsParser *p, bool allow_void, bool native_spec, bool allow_int32) {
    if (native_spec) return type_atom(p, allow_void, true, allow_int32);
    uint8_t result = TY_VOID;
    bool compound = take(p, '|'); /* a multiline union can start with '|' */
    do {
        bool readonly = take_word(p, CF_STR_LIT("readonly"));
        uint8_t type = type_atom(p, allow_void, false, false);
        if (readonly && p->lex.token.kind != '[')
            cf_die(p->lex.token.line, "TypeScript: expected an array type after readonly");
        while (take(p, '[')) {
            expect(p, ']', "']' in array type");
            type = TS_TYPE_ANY;
        }
        result = compound ? TS_TYPE_ANY : type;
        compound = true;
    } while (take(p, '|'));
    return result;
}

static const char *type_name(uint8_t type) {
    switch (type) {
    case TY_BOOL: return "boolean";
    case TY_F64: return "number";
    case TS_TYPE_STRING: case TS_TYPE_CONCAT: return "string";
    case TS_TYPE_ANY: return "any";
    default: return "void";
    }
}

static void require_type(int line, uint8_t expected, uint8_t actual) {
    if (expected != actual)
        cf_die(line, "TypeScript: expected %s, got %s", type_name(expected), type_name(actual));
}

static int find_function(uint32_t file, CfStr name) {
    const TsBinding *binding = find_binding(file, name);
    return binding && binding->kind == TS_FUNC ? (int)binding->id : -1;
}

static const TsModule *find_module(uint32_t file, CfStr name) {
    const TsBinding *binding = find_binding(file, name);
    return binding && binding->kind == TS_NATIVE ? &modules[binding->id] : NULL;
}

static int find_extern(CfStr name) {
    for (uint32_t i = 0; i < g_cf.extern_count; i++)
        if (cf_str_eq(cf_str_cstr(g_cf.externs[i].name), name)) return (int)i;
    return -1;
}

static bool managed_type(uint8_t type) {
    return type == TS_TYPE_STRING || type == TS_TYPE_ANY;
}

static CType abi_type(uint8_t type) {
    return (CType){.base = type, .ptr_depth = managed_type(type) || type == TS_TYPE_PARTS};
}

static int register_extern(CfStr name, CType result, const CType *params, uint8_t count, int line) {
    if (find_function(0, name) >= 0)
        cf_die(line, "TypeScript: native symbol '%.*s' conflicts with a function", CF_STR_FMT(name));
    int id = find_extern(name);
    if (id >= 0) {
        const ExternFn *e = &g_cf.externs[id];
        if (e->ret_type.base != result.base || e->ret_type.ptr_depth != result.ptr_depth ||
            e->num_params != count)
            cf_die(line, "TypeScript: conflicting signatures for '%.*s'", CF_STR_FMT(name));
        for (uint8_t i = 0; i < count; i++) {
            CType previous = g_cf.param_types[e->param_offset + i];
            if (previous.base != params[i].base || previous.ptr_depth != params[i].ptr_depth)
                cf_die(line, "TypeScript: conflicting signatures for '%.*s'", CF_STR_FMT(name));
        }
        return id;
    }
    if (g_cf.extern_count == MAX_EXTERNS) cf_die(line, "TypeScript: too many native symbols");
    id = (int)g_cf.extern_count++;
    ExternFn *e = &g_cf.externs[id];
    *e = (ExternFn){.ret_type = result, .num_params = count,
                    .param_offset = cf_reserve_param_types(count)};
    cf_str_terminate(e->name, name);
    if (count) memcpy(g_cf.param_types + e->param_offset, params, count * sizeof(*params));
    return id;
}

static TsLocal *find_local(TsParser *p, CfStr name) {
    for (unsigned i = p->local_count; i > 0; i--)
        if (cf_str_eq(p->locals[i - 1].name, name)) return &p->locals[i - 1];
    return NULL;
}

static uint8_t value_flags(uint8_t type) {
    return type == TY_F64 ? FLAG_FLOAT : type == TY_BOOL ? FLAG_BOOL : 0;
}

static uint16_t emit(TsParser *p, uint8_t op, uint8_t flags, uint8_t aux,
                     uint16_t a, uint16_t b, int32_t imm) {
    if (g_cf.node_count >= MAX_NODES) cf_die(p->lex.token.line, "TypeScript: netlist node limit exceeded");
    return cf_ir_append(op, flags, aux, a, b, WIRE_NONE, imm);
}

static uint16_t op(TsParser *p, uint8_t kind, uint8_t flags, uint16_t a, uint16_t b) {
    return emit(p, kind, FLAG_PURE | flags, 0, a, b, 0);
}

static uint16_t constant(TsParser *p, uint8_t flags, int64_t bits) {
    return emit(p, OP_CONST, FLAG_PURE | flags, 0, WIRE_NONE, WIRE_NONE,
                (int32_t)cf_add_const(bits));
}

static uint16_t boolean_bit(TsParser *p, uint16_t wire) {
    return emit(p, OP_AND_IMM, FLAG_PURE | FLAG_BOOL, 0, wire, WIRE_NONE,
                (int32_t)cf_add_const(1));
}

static uint16_t slot(TsParser *p, uint8_t type) {
    if (p->core->num_locals >= MAX_LOCALS)
        cf_die(p->lex.token.line, "TypeScript: too many local slots");
    bool fp = type == TY_F64;
    cf_flop_count(p->core, fp);
    return cf_add_core_slot(p->core, (FlopSlot){.is_fp = fp});
}

static uint16_t read_slot(TsParser *p, uint8_t type, uint16_t index) {
    return emit(p, OP_FFLOP_RD, FLAG_PURE | value_flags(type), 0, WIRE_NONE, WIRE_NONE, index);
}

static void write_slot(TsParser *p, TsValue value, uint16_t index) {
    emit(p, OP_FFLOP_WR, value_flags(value.type), 0, value.wire, WIRE_NONE, index);
}

static uint32_t label(TsParser *p) { return cf_new_label(p->lex.token.line); }

static void branch(TsParser *p, uint8_t kind, uint16_t condition, uint32_t target) {
    emit(p, kind, 0, 0, condition, WIRE_NONE, (int32_t)target);
}

static void add_local(TsParser *p, TsToken name, uint8_t type, bool read_only) {
    const TsBinding *binding = find_binding(p->file, name.text);
    if (find_local(p, name.text) || (binding && binding->kind != TS_TYPE))
        cf_die(name.line, "TypeScript: duplicate or shadowing name '%.*s'", CF_STR_FMT(name.text));
    uint16_t index = slot(p, type);
    p->locals[p->local_count++] = (TsLocal){name.text, index, type, read_only};
}

static void enter(TsParser *p) {
    if (++p->depth > 128) cf_die(p->lex.token.line, "TypeScript: nesting limit exceeded");
}

static TsValue expression(TsParser *p, int min_precedence);
static TsValue materialize(TsParser *p, TsValue value);

static TsSignature call_signature(uint8_t kind, int id) {
    if (kind == OP_EXTERN_CALL) {
        const ExternFn *e = &g_cf.externs[id];
        return (TsSignature){e->param_offset, e->num_params, e->ret_type.base};
    }
    const IPCore *core = &g_cf.cores[id];
    return (TsSignature){core->param_offset, core->num_params, core->ret_type.base};
}

static TsValue emit_call(TsParser *p, uint8_t kind, int id, TsSignature sig, const TsValue *args) {
    uint16_t wires[TS_MAX_PARAMS];
    for (uint8_t i = 0; i < sig.count; i++) {
        wires[i] = args[i].wire;
        if (g_cf.param_types[sig.param_offset + i].base == TY_I32) {
            uint16_t integer = op(p, OP_FTOI, 0, wires[i], WIRE_NONE);
            wires[i] = op(p, OP_SXTW, 0, integer, WIRE_NONE);
        }
    }
    uint8_t gp = 0, fp = 0;
    for (uint8_t i = 0; i < sig.count; i++) {
        CType type = g_cf.param_types[sig.param_offset + i];
        bool number = type.base == TY_F64;
        uint16_t arg = emit(p, OP_ARG, value_flags(type.base), number ? fp++ : gp++, wires[i],
                            WIRE_NONE, (int32_t)cf_type_size(type));
        g_cf.nodes[arg].next = UINT16_MAX;
    }
    uint8_t type = sig.result;
    bool native_bool = kind == OP_EXTERN_CALL && type == TY_BOOL;
    uint16_t wire = emit(p, kind, native_bool ? 0 : value_flags(type), sig.count, WIRE_NONE, WIRE_NONE, id);
    p->core->has_calls = true;
    if (type == TY_I32) {
        wire = op(p, OP_SXTW, 0, wire, WIRE_NONE);
        return (TsValue){TY_F64, op(p, OP_ITOF, FLAG_FLOAT, wire, WIRE_NONE)};
    }
    if (native_bool) wire = boolean_bit(p, wire);
    return (TsValue){type, wire};
}

static TsValue runtime_call(TsParser *p, CfStr name, uint8_t result, const TsValue *args, uint8_t count) {
    CType types[TS_MAX_PARAMS];
    for (uint8_t i = 0; i < count; i++) types[i] = abi_type(args[i].type);
    int id = register_extern(name, abi_type(result), types, count, p->lex.token.line);
    return emit_call(p, OP_EXTERN_CALL, id, call_signature(OP_EXTERN_CALL, id), args);
}

static uint16_t string_address(TsParser *p, uint32_t offset) {
    return emit(p, OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, (int32_t)offset);
}

static bool string_is_literal(TsValue value) {
    return value.type == TS_TYPE_STRING && g_cf.nodes[value.wire].op == OP_STR_ADDR;
}

static void release_value(TsParser *p, TsValue value) {
    if (value.type == TS_TYPE_ANY)
        runtime_call(p, CF_STR_LIT("__cf_ts_any_release"), TY_VOID, &value, 1);
    else if (value.type == TS_TYPE_STRING && !string_is_literal(value))
        runtime_call(p, CF_STR_LIT("__cf_ts_string_release"), TY_VOID, &value, 1);
}

static TsValue retain_value(TsParser *p, TsValue value) {
    if (value.type == TS_TYPE_ANY)
        return runtime_call(p, CF_STR_LIT("__cf_ts_any_retain"), TS_TYPE_ANY, &value, 1);
    if (value.type == TS_TYPE_STRING && !string_is_literal(value))
        return runtime_call(p, CF_STR_LIT("__cf_ts_string_retain"), TS_TYPE_STRING, &value, 1);
    return value;
}

static void release_locals(TsParser *p, unsigned first) {
    for (unsigned i = p->local_count; i > first; i--) {
        const TsLocal *local = &p->locals[i - 1];
        if (managed_type(local->type))
            release_value(p, (TsValue){local->type, read_slot(p, local->type, local->slot)});
    }
}

static TsValue coerce(TsParser *p, int line, uint8_t expected, TsValue value) {
    value = materialize(p, value);
    if (expected == value.type) return value;
    CfStr helper = {0};
    if (expected == TS_TYPE_ANY) {
        switch (value.type) {
        case TY_F64: helper = CF_STR_LIT("__cf_ts_any_from_number"); break;
        case TY_BOOL: helper = CF_STR_LIT("__cf_ts_any_from_bool"); break;
        case TS_TYPE_STRING: helper = CF_STR_LIT("__cf_ts_any_from_string"); break;
        }
    } else if (value.type == TS_TYPE_ANY) {
        switch (expected) {
        case TY_F64: helper = CF_STR_LIT("__cf_ts_any_expect_number"); break;
        case TY_BOOL: helper = CF_STR_LIT("__cf_ts_any_expect_bool"); break;
        case TS_TYPE_STRING: helper = CF_STR_LIT("__cf_ts_any_expect_string"); break;
        }
    }
    if (!helper.ptr) {
        require_type(line, expected, value.type);
        return value;
    }
    TsValue converted = runtime_call(p, helper, expected, &value, 1);
    release_value(p, value);
    return converted;
}

static TsValue to_condition(TsParser *p, TsValue value, int line) {
    if (value.type == TY_BOOL) return value;
    value = coerce(p, line, TS_TYPE_ANY, value);
    TsValue result = runtime_call(p, CF_STR_LIT("__cf_ts_any_truthy"), TY_BOOL, &value, 1);
    release_value(p, value);
    return result;
}

static uint32_t allocate_literal(size_t length) {
    if (length > (INT32_MAX - sizeof(CfTsString)) / sizeof(uint16_t))
        cf_die(0, "TypeScript: string literal is too long");
    static const char zeroes[sizeof(uint64_t)] = {0};
    size_t padding = (0u - g_cf.str_used) % sizeof(zeroes);
    if (padding) cf_store_literal(zeroes, padding);
    uint32_t offset = cf_reserve_literal(sizeof(CfTsString) + length * sizeof(uint16_t));
    CfTsString *string = (CfTsString *)(g_cf.str_pool + offset);
    string->refs = 0;
    string->length = length;
    return offset;
}

static const CfTsString *literal_string(uint32_t offset) {
    return (const CfTsString *)(g_cf.str_pool + offset);
}

static uint32_t hex_escape(TsToken token, const char **at, const char *end, unsigned digits) {
    uint32_t value = 0;
    const char *start = *at;
    while (*at < end && (digits ? (size_t)(*at - start) < digits : **at != '}')) {
        unsigned char c = (unsigned char)*(*at)++;
        if (c >= '0' && c <= '9') c -= '0';
        else if (c >= 'a' && c <= 'f') c -= 'a' - 10;
        else if (c >= 'A' && c <= 'F') c -= 'A' - 10;
        else cf_die(token.line, "TypeScript: invalid hexadecimal string escape");
        value = value * 16 + c;
        if (value > 0x10ffff) cf_die(token.line, "TypeScript: invalid Unicode code point");
    }
    if (digits ? (size_t)(*at - start) != digits : (*at == start || *at == end))
        cf_die(token.line, "TypeScript: incomplete hexadecimal string escape");
    if (!digits) (*at)++;
    return value;
}

static uint32_t utf8_character(TsToken token, uint32_t c, const char **at, const char *end) {
    if (c < 0x80) return c;
    unsigned extra = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
    uint32_t value = c & (0x7f >> (extra + 1));
    if (c < 0xc2 || c > 0xf4 || (size_t)(end - *at) < extra)
        cf_die(token.line, "TypeScript: invalid UTF-8 in string literal");
    for (unsigned i = 0; i < extra; i++) {
        unsigned char byte = (unsigned char)*(*at)++;
        if ((byte & 0xc0) != 0x80) cf_die(token.line, "TypeScript: invalid UTF-8 in string literal");
        value = (value << 6) | (byte & 63);
    }
    if ((extra == 2 && value < 0x800) || (extra == 3 && value < 0x10000) ||
        (value >= 0xd800 && value <= 0xdfff) || value > 0x10ffff)
        cf_die(token.line, "TypeScript: invalid UTF-8 in string literal");
    return value;
}

static size_t decode_literal(TsToken token, uint16_t *text) {
    size_t length = 0;
    const char *at = token.text.ptr + 1, *end = at + token.text.len - 2;
    while (at < end) {
        uint32_t c = (unsigned char)*at++;
        if (c == '\\') {
            c = (unsigned char)*at++;
            switch (c) {
            case '\r': if (at < end && *at == '\n') at++; continue;
            case '\n': continue;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case 'n': c = '\n'; break;
            case 'r': c = '\r'; break;
            case 't': c = '\t'; break;
            case 'v': c = '\v'; break;
            case 'x': c = hex_escape(token, &at, end, 2); break;
            case 'u':
                if (at < end && *at == '{') {
                    at++;
                    c = hex_escape(token, &at, end, 0);
                } else {
                    c = hex_escape(token, &at, end, 4);
                }
                break;
            case '0':
                if (at < end && digit(*at))
                    cf_die(token.line, "TypeScript: invalid decimal escape in string literal");
                c = 0;
                break;
            case '1': case '2': case '3': case '4': case '5':
            case '6': case '7': case '8': case '9':
                cf_die(token.line, "TypeScript: invalid decimal escape in string literal");
            default: c = utf8_character(token, c, &at, end); break;
            }
        } else if (c == '\r') {
            if (at < end && *at == '\n') at++;
            c = '\n';
        } else {
            c = utf8_character(token, c, &at, end);
        }
        if (c > 0xffff) {
            c -= 0x10000;
            if (text) text[length] = (uint16_t)(0xd800 | (c >> 10));
            length++;
            c = 0xdc00 | (c & 1023);
        }
        if (text) text[length] = (uint16_t)c;
        length++;
    }
    return length;
}

static TsValue string_literal(TsParser *p, TsToken token) {
    size_t length = decode_literal(token, NULL);
    uint32_t offset = allocate_literal(length);
    CfTsString *string = (CfTsString *)(g_cf.str_pool + offset);
    decode_literal(token, string->text);
    return (TsValue){TS_TYPE_STRING, string_address(p, offset)};
}

static TsValue ascii_literal(TsParser *p, CfStr ascii) {
    uint32_t offset = allocate_literal(ascii.len);
    CfTsString *string = (CfTsString *)(g_cf.str_pool + offset);
    for (size_t i = 0; i < ascii.len; i++) string->text[i] = (unsigned char)ascii.ptr[i];
    return (TsValue){TS_TYPE_STRING, string_address(p, offset)};
}

static double decimal_literal(TsToken token) {
    char *end;
    double number = strtod(token.text.ptr, &end);
    if (end != token.text.ptr + token.text.len)
        cf_die(token.line, "TypeScript: invalid decimal literal");
    return number;
}

static uint16_t global_address(TsParser *p, uint32_t id) {
    return emit(p, OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, g_cf.globals[id].data_off);
}

static TsValue global_value(TsParser *p, uint32_t id) {
    return (TsValue){TS_TYPE_ANY, emit(p, OP_MEM_LD, 0, MEM_I64, global_address(p, id), WIRE_NONE, 0)};
}

static void check_runtime_binding(TsParser *p, TsToken name) {
    const TsBinding *binding = find_binding(p->file, name.text);
    if (binding && binding->kind == TS_AMBIENT)
        cf_die(name.line, "TypeScript: ambient '%.*s' requires a host implementation", CF_STR_FMT(name.text));
}

static bool variable(TsParser *p, CfStr name) {
    const TsBinding *binding = find_binding(p->file, name);
    return find_local(p, name) || (binding && (binding->kind == TS_GLOBAL || binding->kind == TS_ENUM_OBJECT));
}

static TsValue local_value(TsParser *p, TsToken name) {
    check_runtime_binding(p, name);
    TsLocal *local = find_local(p, name.text);
    if (local) return retain_value(p, (TsValue){local->type, read_slot(p, local->type, local->slot)});
    const TsBinding *binding = find_binding(p->file, name.text);
    if (binding && (binding->kind == TS_GLOBAL || binding->kind == TS_ENUM_OBJECT))
        return retain_value(p, global_value(p, binding->id));
    cf_die(name.line, "TypeScript: unknown variable '%.*s'", CF_STR_FMT(name.text));
}

static TsValue empty_value(TsParser *p, bool is_null) {
    TsValue arg = {TY_BOOL, constant(p, FLAG_BOOL | FLAG_NONNEG, is_null)};
    return runtime_call(p, CF_STR_LIT("__cf_ts_any_empty"), TS_TYPE_ANY, &arg, 1);
}

static TsValue object_key(TsParser *p) {
    TsToken token = p->lex.token;
    if (take(p, TS_STRING)) return string_literal(p, token);
    if (take(p, TS_NUM)) {
        char text[CF_TS_NUMBER_TEXT];
        size_t length = cf_ts_format_number(decimal_literal(token), text);
        return ascii_literal(p, cf_str_between(text, text + length));
    }
    if (!name_start(*token.text.ptr))
        cf_die(token.line, "TypeScript: expected an object property name");
    advance(&p->lex);
    return ascii_literal(p, token.text);
}

static void set_property(TsParser *p, TsValue object, TsValue key, TsValue value, int line) {
    TsValue args[] = {object, key, coerce(p, line, TS_TYPE_ANY, value)};
    runtime_call(p, CF_STR_LIT("__cf_ts_object_set"), TY_VOID, args, 3);
    release_value(p, args[2]);
}

static TsValue object_literal(TsParser *p) {
    TsValue object = runtime_call(p, CF_STR_LIT("__cf_ts_any_object"), TS_TYPE_ANY, NULL, 0);
    while (p->lex.token.kind != '}') {
        TsToken property = p->lex.token;
        TsValue key = object_key(p);
        TsValue value;
        if (take(p, ':')) value = expression(p, 1);
        else if (property.kind == TS_NAME) value = local_value(p, property);
        else cf_die(p->lex.token.line, "TypeScript: expected ':' after object property name");
        set_property(p, object, key, value, property.line);
        if (!take(p, ',')) break;
    }
    expect(p, '}', "'}' after object literal");
    return object;
}

static TsValue array_literal(TsParser *p) {
    TsValue array = runtime_call(p, CF_STR_LIT("__cf_ts_any_array"), TS_TYPE_ANY, NULL, 0);
    while (p->lex.token.kind != ']') {
        TsToken item = p->lex.token;
        TsValue value = item.kind == ',' ? empty_value(p, false) : expression(p, 1);
        TsValue args[] = {array, coerce(p, item.line, TS_TYPE_ANY, value)};
        runtime_call(p, CF_STR_LIT("__cf_ts_array_push"), TY_F64, args, 2);
        release_value(p, args[1]);
        if (!take(p, ',')) break;
    }
    expect(p, ']', "']' after array literal");
    return array;
}

static TsValue number_value(TsParser *p, double number);

static TsValue call_builtin(TsParser *p, CfStr helper, uint8_t result_type, TsValue *args, uint8_t count) {
    TsValue result = runtime_call(p, helper, result_type, args, count);
    for (uint8_t i = count; i; i--) release_value(p, args[i - 1]);
    return result;
}

static CfStr string_text(TsParser *p, const char *what);

static void utf8_encoding(TsParser *p) {
    int line = p->lex.token.line;
    CfStr enc = string_text(p, "a literal UTF-8 encoding");
    if (!cf_str_eq(enc, CF_STR_LIT("utf8")) && !cf_str_eq(enc, CF_STR_LIT("utf-8")))
        cf_die(line, "TypeScript: only 'utf8' and 'utf-8' encodings are supported");
    take(p, ',');
}

static TsValue call_method(TsParser *p, TsValue receiver, TsToken method) {
    TsValue args[3];
    CfStr helper;
    uint8_t count = 1, result = TS_TYPE_STRING;
    if (cf_str_eq(method.text, CF_STR_LIT("toString"))) {
        if (p->lex.token.kind != ')') utf8_encoding(p);
        args[0] = coerce(p, method.line, TS_TYPE_ANY, receiver);
        helper = CF_STR_LIT("__cf_ts_buffer_text");
    } else if (cf_str_eq(method.text, CF_STR_LIT("push"))) {
        args[0] = coerce(p, method.line, TS_TYPE_ANY, receiver);
        args[count++] = coerce(p, method.line, TS_TYPE_ANY, expression(p, 1));
        helper = CF_STR_LIT("__cf_ts_array_push");
        result = TY_F64;
    } else if (cf_str_eq(method.text, CF_STR_LIT("join"))) {
        args[0] = coerce(p, method.line, TS_TYPE_ANY, receiver);
        args[count++] = p->lex.token.kind == ')' ? ascii_literal(p, CF_STR_LIT(","))
            : coerce(p, method.line, TS_TYPE_STRING, expression(p, 1));
        helper = CF_STR_LIT("__cf_ts_array_join");
    } else if (cf_str_eq(method.text, CF_STR_LIT("filter"))) {
        args[0] = coerce(p, method.line, TS_TYPE_ANY, receiver);
        if (variable(p, CF_STR_LIT("Boolean")) || find_binding(p->file, CF_STR_LIT("Boolean")) ||
            !take_word(p, CF_STR_LIT("Boolean")))
            cf_die(method.line, "TypeScript: only filter(Boolean) is supported");
        helper = CF_STR_LIT("__cf_ts_array_filter_boolean");
        result = TS_TYPE_ANY;
    } else {
        args[0] = coerce(p, method.line, TS_TYPE_STRING, receiver);
        if (cf_str_eq(method.text, CF_STR_LIT("includes"))) {
            args[count++] = coerce(p, method.line, TS_TYPE_STRING, expression(p, 1));
            helper = CF_STR_LIT("__cf_ts_string_includes");
            result = TY_BOOL;
        } else if (cf_str_eq(method.text, CF_STR_LIT("slice"))) {
            args[count++] = p->lex.token.kind == ')' ? number_value(p, 0)
                : coerce(p, method.line, TY_F64, expression(p, 1));
            args[count++] = take(p, ',') && p->lex.token.kind != ')'
                ? coerce(p, method.line, TY_F64, expression(p, 1)) : number_value(p, DBL_MAX);
            helper = CF_STR_LIT("__cf_ts_string_slice");
        } else if (cf_str_eq(method.text, CF_STR_LIT("trim"))) {
            helper = CF_STR_LIT("__cf_ts_string_trim");
        } else {
            cf_die(method.line, "TypeScript: unsupported method '%.*s'", CF_STR_FMT(method.text));
        }
    }
    if (count > 1 || result == TS_TYPE_ANY) take(p, ',');
    expect(p, ')', "')' after method arguments");
    return call_builtin(p, helper, result, args, count);
}

static TsValue member_access(TsParser *p, TsValue value) {
    uint16_t result = WIRE_NONE;
    uint32_t end = 0;
    for (;;) {
        if (take(p, '!')) continue; /* non-null assertion */
        TsToken access = p->lex.token;
        bool optional = take(p, TS_OPTIONAL);
        if (optional) {
            /* A nullish receiver skips the entire remaining chain, including
             * computed keys and method arguments. Parentheses start a new one. */
            if (result == WIRE_NONE) {
                result = slot(p, TS_TYPE_ANY);
                end = label(p);
            }
            value = coerce(p, access.line, TS_TYPE_ANY, value);
            TsValue missing = runtime_call(p, CF_STR_LIT("__cf_ts_nullish"), TY_BOOL, &value, 1);
            uint32_t present = label(p);
            branch(p, OP_BRZ, missing.wire, present);
            release_value(p, value);
            write_slot(p, empty_value(p, false), result);
            branch(p, OP_JMP, WIRE_NONE, end);
            branch(p, OP_LABEL, WIRE_NONE, present);
        }
        TsValue key;
        if (take(p, '[')) {
            key = expression(p, 1);
            expect(p, ']', "']' after property index");
        } else if (optional || take(p, '.')) {
            TsToken name = p->lex.token;
            if (!name_start(*name.text.ptr))
                cf_die(name.line, "TypeScript: expected a property name after '.'");
            advance(&p->lex);
            if (take(p, '(')) {
                value = call_method(p, value, name);
                continue;
            }
            key = ascii_literal(p, name.text);
        } else break;
        TsValue args[2];
        args[0] = coerce(p, access.line, TS_TYPE_ANY, value);
        args[1] = coerce(p, access.line, TS_TYPE_ANY, key);
        value = call_builtin(p, CF_STR_LIT("__cf_ts_any_get"), TS_TYPE_ANY, args, 2);
    }
    if (result != WIRE_NONE) {
        write_slot(p, coerce(p, p->lex.token.line, TS_TYPE_ANY, value), result);
        branch(p, OP_LABEL, WIRE_NONE, end);
        return (TsValue){TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, result)};
    }
    return value;
}

static int find_method(const TsModule *module, TsToken method) {
    for (uint32_t i = 0; i < module->method_count; i++) {
        int id = native_methods[module->first_method + i];
        if (cf_str_eq(cf_str_cstr(g_cf.externs[id].name + module->prefix_len), method.text)) return id;
    }
    return -1;
}

static TsValue parse_json_call(TsParser *p) {
    TsToken method = name_token(p);
    CfStr helper;
    uint8_t input;
    if (cf_str_eq(method.text, CF_STR_LIT("parse"))) {
        helper = CF_STR_LIT("__cf_ts_json_parse");
        input = TS_TYPE_STRING;
    } else if (cf_str_eq(method.text, CF_STR_LIT("stringify"))) {
        helper = CF_STR_LIT("__cf_ts_json_stringify");
        input = TS_TYPE_ANY;
    } else {
        cf_die(method.line, "TypeScript: JSON supports parse() and stringify()");
    }
    expect(p, '(', "'(' before JSON argument");
    TsValue arg = coerce(p, method.line, input, expression(p, 1));
    take(p, ',');
    expect(p, ')', "')' after the JSON argument");
    TsValue result = runtime_call(p, helper, TS_TYPE_ANY, &arg, 1);
    release_value(p, arg);
    return result;
}

static TsValue number_value(TsParser *p, double number) {
    int64_t bits;
    memcpy(&bits, &number, sizeof(bits));
    return (TsValue){TY_F64, constant(p, FLAG_FLOAT, bits)};
}

static uint8_t literal_type(int kind) {
    switch (kind) {
    case TS_NUM: return TY_F64;
    case TS_TRUE: case TS_FALSE: return TY_BOOL;
    case TS_STRING: return TS_TYPE_STRING;
    case TS_NULL: case TS_UNDEFINED: return TS_TYPE_ANY;
    default: return TY_VOID;
    }
}

static TsValue literal_value(TsParser *p, TsToken tok) {
    switch (tok.kind) {
    case TS_NUM: return number_value(p, decimal_literal(tok));
    case TS_TRUE: case TS_FALSE:
        return (TsValue){TY_BOOL, constant(p, FLAG_BOOL | FLAG_NONNEG, tok.kind == TS_TRUE)};
    case TS_STRING: return string_literal(p, tok);
    case TS_NULL: case TS_UNDEFINED: return empty_value(p, tok.kind == TS_NULL);
    default: cf_die(tok.line, "TypeScript: expected a literal");
    }
}

/* Preserve the native signature. An omitted argument is supplied by the
 * caller. An explicitly passed boxed value defaults only for undefined. */
static TsValue apply_default(TsParser *p, TsValue arg, TsToken fallback) {
    if (arg.type != TS_TYPE_ANY || fallback.kind == TS_UNDEFINED) return arg;
    TsValue args[] = {arg, empty_value(p, false)};
    TsValue missing = runtime_call(p, CF_STR_LIT("__cf_ts_any_equal"), TY_BOOL, args, 2);
    release_value(p, args[1]);
    uint16_t index = slot(p, TS_TYPE_ANY);
    uint32_t end = label(p);
    write_slot(p, arg, index);
    branch(p, OP_BRZ, missing.wire, end);
    release_value(p, arg);
    write_slot(p, coerce(p, fallback.line, TS_TYPE_ANY, literal_value(p, fallback)), index);
    branch(p, OP_LABEL, WIRE_NONE, end);
    return (TsValue){TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, index)};
}

static TsValue parse_math_call(TsParser *p) {
    TsToken method = name_token(p);
    bool maximum = cf_str_eq(method.text, CF_STR_LIT("max"));
    if (!maximum && !cf_str_eq(method.text, CF_STR_LIT("min")))
        cf_die(method.line, "TypeScript: Math supports min() and max()");
    TsValue args[3];
    expect(p, '(', "'(' after Math method");
    args[0] = coerce(p, method.line, TY_F64, expression(p, 1));
    expect(p, ',', "',' before second Math argument");
    args[1] = coerce(p, method.line, TY_F64, expression(p, 1));
    take(p, ',');
    expect(p, ')', "')' after two Math arguments");
    args[2] = (TsValue){TY_BOOL, constant(p, FLAG_BOOL | FLAG_NONNEG, maximum)};
    return call_builtin(p, CF_STR_LIT("__cf_ts_math_extreme"), TY_F64, args, 3);
}

/* Built-in modules use the same export lookup as source files, including
 * aliases and re-exports. Only a call creates a runtime dependency. */
enum TsFsMethod { FS_EXISTS, FS_READ, FS_WRITE, FS_RENAME, FS_UNLINK };
static const char *const fs_methods[] = {
    [FS_EXISTS] = "existsSync", [FS_READ] = "readFileSync", [FS_WRITE] = "writeFileSync",
    [FS_RENAME] = "renameSync", [FS_UNLINK] = "unlinkSync",
};

static TsValue parse_fs_call(TsParser *p, uint32_t method, int line) {
    TsValue args[2];
    bool text = false;
    expect(p, '(', "'(' before node:fs arguments");
    args[0] = coerce(p, line, TS_TYPE_STRING, expression(p, 1));
    if (method == FS_WRITE || method == FS_RENAME) {
        expect(p, ',', "',' before second node:fs argument");
        args[1] = coerce(p, line, method == FS_WRITE ? TS_TYPE_ANY : TS_TYPE_STRING, expression(p, 1));
    }
    if (take(p, ',') && p->lex.token.kind != ')' && (method == FS_READ || method == FS_WRITE)) {
        utf8_encoding(p);
        text = true;
    }
    expect(p, ')', "')' after node:fs arguments");
    switch (method) {
    case FS_EXISTS: return call_builtin(p, CF_STR_LIT("__cf_ts_fs_exists"), TY_BOOL, args, 1);
    case FS_UNLINK: return call_builtin(p, CF_STR_LIT("__cf_ts_fs_unlink"), TY_VOID, args, 1);
    case FS_RENAME: return call_builtin(p, CF_STR_LIT("__cf_ts_fs_rename"), TY_VOID, args, 2);
    case FS_WRITE: return call_builtin(p, CF_STR_LIT("__cf_ts_fs_write"), TY_VOID, args, 2);
    default:
        args[0] = call_builtin(p, CF_STR_LIT("__cf_ts_fs_read"), TS_TYPE_ANY, args, 1);
        return text ? call_builtin(p, CF_STR_LIT("__cf_ts_buffer_text"), TS_TYPE_STRING, args, 1) : args[0];
    }
}

static TsValue parse_call(TsParser *p, TsToken name) {
    check_runtime_binding(p, name);
    uint8_t kind = OP_CORE_CALL;
    int id;
    const TsBinding *binding = find_binding(p->file, name.text);
    if (binding && binding->kind == TS_BUILTIN) return parse_fs_call(p, binding->id, name.line);
    if (binding && binding->kind == TS_NAMESPACE && take(p, '.')) {
        TsToken member = p->lex.token;
        if (!take(p, TS_DEFAULT)) member = name_token(p);
        const TsBinding *item = find_export(binding->id, member.text);
        if (!item) cf_die(member.line, "TypeScript: '%.*s' is not exported by '%.*s'",
                          CF_STR_FMT(member.text), CF_STR_FMT(name.text));
        if (item->kind == TS_BUILTIN) return parse_fs_call(p, item->id, member.line);
        if (item->kind == TS_GLOBAL || item->kind == TS_ENUM_OBJECT)
            return retain_value(p, global_value(p, item->id));
        if (item->kind != TS_FUNC) cf_die(member.line, "TypeScript: expected an exported function or constant");
        name = member;
        id = (int)item->id;
    } else if (take(p, '.')) {
        const TsModule *module = find_module(p->file, name.text);
        if (!module && cf_str_eq(name.text, CF_STR_LIT("JSON"))) return parse_json_call(p);
        if (!module && cf_str_eq(name.text, CF_STR_LIT("Math"))) return parse_math_call(p);
        if (!module) cf_die(name.line, "TypeScript: unknown native module '%.*s'", CF_STR_FMT(name.text));
        name = name_token(p);
        id = find_method(module, name);
        if (id < 0) cf_die(name.line, "TypeScript: unknown native method '%.*s'", CF_STR_FMT(name.text));
        kind = OP_EXTERN_CALL;
    } else {
        id = find_function(p->file, name.text);
        if (id < 0) cf_die(name.line, "TypeScript: unknown function '%.*s'", CF_STR_FMT(name.text));
    }
    expect(p, '(', "'(' before arguments");
    TsSignature sig = call_signature(kind, id);
    const TsFunction *fn = kind == OP_CORE_CALL ? &functions[id] : NULL;
    unsigned required = fn ? fn->required : sig.count;
    TsValue args[TS_MAX_PARAMS] = {0};
    unsigned count = 0;
    if (!take(p, ')')) {
        do {
            if (count == sig.count)
                cf_die(name.line, "TypeScript: too many arguments to '%.*s'", CF_STR_FMT(name.text));
            TsValue arg = expression(p, 1);
            if (count >= required)
                arg = apply_default(p, arg, defaults[fn->first_default + count - required]);
            uint8_t type = g_cf.param_types[sig.param_offset + count].base;
            args[count] = coerce(p, name.line, type == TY_I32 ? TY_F64 : type, arg);
            count++;
        } while (take(p, ',') && p->lex.token.kind != ')');
        expect(p, ')', "')' after arguments");
    }
    if (count < required)
        cf_die(name.line, "TypeScript: too few arguments to '%.*s'", CF_STR_FMT(name.text));
    for (; count < sig.count; count++) {
        TsToken fallback = defaults[fn->first_default + count - required];
        uint8_t type = g_cf.param_types[sig.param_offset + count].base;
        args[count] = coerce(p, name.line, type, literal_value(p, fallback));
    }
    TsValue result = emit_call(p, kind, id, sig, args);
    for (unsigned i = 0; i < count; i++) release_value(p, args[i]);
    return result;
}

static TsValue concatenate(TsParser *p, TsValue lhs, TsValue rhs, int line);

static TsValue template_literal(TsParser *p) {
    TsToken part = p->lex.token;
    TsValue value = string_literal(p, part);
    advance(&p->lex);
    while (part.kind != TS_TEMPLATE_END) {
        value = concatenate(p, value, expression(p, 1), part.line);
        part = p->lex.token;
        if (part.kind != TS_TEMPLATE_END && part.kind != TS_TEMPLATE_MIDDLE)
            cf_die(part.line, "TypeScript: expected '}' in template literal");
        if (part.text.len > 2) value = concatenate(p, value, string_literal(p, part), part.line);
        advance(&p->lex);
    }
    return value;
}

static TsValue operand(TsParser *p) {
    TsToken tok = p->lex.token;
    if (tok.kind == TS_TEMPLATE_HEAD || (tok.kind == TS_TEMPLATE_END && *tok.text.ptr == '`'))
        return template_literal(p);
    if (take(p, '(')) {
        TsValue value = expression(p, 1);
        expect(p, ')', "')'");
        return value;
    }
    if (take(p, '{')) return object_literal(p);
    if (take(p, '[')) return array_literal(p);
    if (take(p, TS_TYPEOF)) {
        TsValue arg = coerce(p, tok.line, TS_TYPE_ANY, expression(p, 7));
        return call_builtin(p, CF_STR_LIT("__cf_ts_typeof"), TS_TYPE_STRING, &arg, 1);
    }
    if (take(p, '-') || take(p, '+') || take(p, '!')) {
        /* Unary operators bind tighter than every binary operator. */
        TsValue value = expression(p, 7);
        uint8_t type = tok.kind == '!' ? TY_BOOL : TY_F64;
        if (tok.kind == '!') value = to_condition(p, value, tok.line);
        else value = coerce(p, tok.line, type, value);
        if (tok.kind != '+') value.wire = op(p, tok.kind == '!' ? OP_LNOT : OP_FNEG,
                                            value_flags(type), value.wire, WIRE_NONE);
        return value;
    }
    if (literal_type(tok.kind) != TY_VOID) {
        advance(&p->lex);
        return literal_value(p, tok);
    }
    if (tok.kind == TS_NAME) {
        TsToken name = name_token(p);
        if (p->lex.token.kind == '(' ||
            (p->lex.token.kind == '.' && !variable(p, name.text))) return parse_call(p, name);
        return local_value(p, name);
    }
    if (tok.kind == TS_FUNCTION) cf_die(tok.line, "TypeScript: function expressions are unsupported");
    cf_die(tok.line, "TypeScript: expected an expression");
}

static int precedence(int kind) {
    switch (kind) {
    case TS_NULLISH: case TS_OR: return 1;
    case TS_AND: return 2;
    case TS_EQ: case TS_NE: return 3;
    case '<': case '>': case TS_LE: case TS_GE: return 4;
    case '+': case '-': return 5;
    case '*': case '/': return 6;
    default: return 0;
    }
}

static uint16_t compare(TsParser *p, int kind, TsValue a, TsValue b) {
    if (a.type == TY_BOOL)
        return emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, kind == TS_EQ ? CC_EQ : CC_NE,
                    a.wire, b.wire, 0);

    if (kind == '<' || kind == TS_LE) {
        TsValue swap = a;
        a = b;
        b = swap;
    }
    bool equality = kind == TS_EQ || kind == TS_NE;
    uint8_t cc = (kind == '<' || kind == '>') ? CC_GT : CC_GE;
    /* GE and GT are false for NaN on both native backends. Keep the integer
     * result so a branch on false cannot invert the floating-point comparison. */
    uint16_t ordered = emit(p, OP_FCMP, FLAG_PURE | FLAG_BOOL, cc, a.wire, b.wire, 0);
    if (!equality) return boolean_bit(p, ordered);
    uint16_t reverse = emit(p, OP_FCMP, FLAG_PURE | FLAG_BOOL, CC_GE, b.wire, a.wire, 0);
    uint16_t result = op(p, OP_AND, FLAG_BOOL, ordered, reverse);
    return kind == TS_NE ? op(p, OP_LNOT, FLAG_BOOL, result, WIRE_NONE) : result;
}

static bool string_like(TsValue value) {
    return value.type == TS_TYPE_STRING || value.type == TS_TYPE_CONCAT;
}

static void check_string_conversion(TsValue value, int line) {
    if (value.type == TY_VOID) cf_die(line, "TypeScript: cannot convert void to string");
}

static uint32_t part_count(TsValue value) {
    return value.type == TS_TYPE_CONCAT ? concats[value.wire].count : 1;
}

static TsValue concatenate(TsParser *p, TsValue lhs, TsValue rhs, int line) {
    check_string_conversion(lhs, line);
    check_string_conversion(rhs, line);
    uint32_t count = part_count(lhs) + part_count(rhs);
    if (count > MAX_NODES || p->concat_count >= MAX_NODES)
        cf_die(line, "TypeScript: too many concatenation operands");
    uint16_t index = (uint16_t)p->concat_count++;
    concats[index] = (TsConcat){lhs, rhs, count};
    return (TsValue){TS_TYPE_CONCAT, index};
}

static uint32_t flatten_parts(TsValue value) {
    uint32_t count = part_count(value);
    uint32_t pending = count;
    concat_parts[--pending] = value;
    for (uint32_t i = 0; i < count; i++) {
        TsValue part = concat_parts[pending++];
        while (part.type == TS_TYPE_CONCAT) {
            const TsConcat *node = &concats[part.wire];
            concat_parts[--pending] = node->right;
            part = node->left;
        }
        concat_parts[i] = part;
    }
    return count;
}

static bool constant_part(TsValue part) {
    return string_is_literal(part) ||
           ((part.type == TY_BOOL || part.type == TY_F64) && g_cf.nodes[part.wire].op == OP_CONST);
}

static TsValue constant_part_string(TsParser *p, TsValue part) {
    if (part.type == TS_TYPE_STRING) return part;
    int64_t bits = g_cf.consts[g_cf.nodes[part.wire].imm];
    if (part.type == TY_BOOL) return ascii_literal(p, bits ? CF_STR_LIT("true") : CF_STR_LIT("false"));
    double number;
    memcpy(&number, &bits, sizeof(number));
    char text[CF_TS_NUMBER_TEXT];
    size_t length = cf_ts_format_number(number, text);
    return ascii_literal(p, cf_str(text, length));
}

static TsValue fold_parts(TsParser *p, uint32_t count) {
    for (uint32_t i = 0; i < count; i++)
        if (!constant_part(concat_parts[i])) return (TsValue){TY_VOID, WIRE_NONE};
    if (count == 1) return constant_part_string(p, concat_parts[0]);
    size_t length = 0;
    for (uint32_t i = 0; i < count; i++) {
        concat_parts[i] = constant_part_string(p, concat_parts[i]);
        const CfTsString *part = literal_string((uint32_t)g_cf.nodes[concat_parts[i].wire].imm);
        length += part->length;
    }
    uint32_t offset = allocate_literal(length);
    CfTsString *string = (CfTsString *)(g_cf.str_pool + offset);
    uint16_t *out = string->text;
    for (uint32_t i = 0; i < count; i++) {
        const CfTsString *part = literal_string((uint32_t)g_cf.nodes[concat_parts[i].wire].imm);
        memcpy(out, part->text, part->length * sizeof(*out));
        out += part->length;
    }
    return (TsValue){TS_TYPE_STRING, string_address(p, offset)};
}

static uint64_t runtime_part_kind(TsValue value) {
    switch (value.type) {
    case TS_TYPE_STRING: return CF_TS_PART_STRING;
    case TY_F64: return CF_TS_PART_NUMBER;
    case TY_BOOL: return CF_TS_PART_BOOLEAN;
    case TS_TYPE_ANY: return CF_TS_PART_ANY;
    }
    cf_die(0, "TypeScript: invalid concatenation operand");
}

static void store_part_word(TsParser *p, uint16_t base, int32_t offset, uint16_t wire, bool number) {
    uint16_t store = emit(p, OP_MEM_ST, number ? FLAG_FLOAT : 0, number ? MEM_F64 : MEM_I64,
                          base, WIRE_NONE, offset);
    g_cf.nodes[store].in2 = wire;
}

static TsValue emit_parts(TsParser *p, uint32_t count, bool log) {
    /* Operands are evaluated before filling the scratch area. Every consumer
     * in this function can reuse the same stack space. */
    uint32_t bytes = count * sizeof(CfTsStringPart);
    if (bytes > p->core->local_mem_bytes) p->core->local_mem_bytes = bytes;
    uint16_t base = emit(p, OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, 0);
    for (uint32_t i = 0; i < count; i++) {
        TsValue part = concat_parts[i];
        int32_t at = (int32_t)(i * sizeof(CfTsStringPart));
        uint16_t kind = constant(p, FLAG_NONNEG, (int64_t)runtime_part_kind(part));
        store_part_word(p, base, at + offsetof(CfTsStringPart, kind), kind, false);
        store_part_word(p, base, at + offsetof(CfTsStringPart, value), part.wire, part.type == TY_F64);
    }
    TsValue args[] = {{TS_TYPE_PARTS, base}, {TY_I64, constant(p, FLAG_NONNEG, count)}};
    CfStr name = log ? CF_STR_LIT("__cf_ts_log_parts") : CF_STR_LIT("__cf_ts_join_parts");
    TsValue result = runtime_call(p, name, log ? TY_VOID : TS_TYPE_STRING, args, 2);
    for (uint32_t i = count; i > 0; i--) release_value(p, concat_parts[i - 1]);
    return result;
}

static TsValue materialize(TsParser *p, TsValue value) {
    if (value.type != TS_TYPE_CONCAT) return value;
    uint32_t count = flatten_parts(value);
    TsValue folded = fold_parts(p, count);
    return folded.type == TS_TYPE_STRING ? folded : emit_parts(p, count, false);
}

static TsValue dynamic_binary(TsParser *p, TsToken token, TsValue lhs, TsValue rhs) {
    TsValue args[2];
    args[0] = coerce(p, token.line, TS_TYPE_ANY, lhs);
    args[1] = coerce(p, token.line, TS_TYPE_ANY, rhs);
    bool add = token.kind == '+';
    CfStr name = add ? CF_STR_LIT("__cf_ts_any_add") : CF_STR_LIT("__cf_ts_any_equal");
    TsValue result = runtime_call(p, name, add ? TS_TYPE_ANY : TY_BOOL, args, 2);
    release_value(p, args[1]);
    release_value(p, args[0]);
    if (token.kind == TS_NE) result.wire = op(p, OP_LNOT, FLAG_BOOL, result.wire, WIRE_NONE);
    return result;
}

static TsValue arithmetic(TsParser *p, TsToken token, TsValue lhs, TsValue rhs) {
    if (token.kind == '+') {
        if (string_like(lhs) || string_like(rhs)) return concatenate(p, lhs, rhs, token.line);
        if (lhs.type == TS_TYPE_ANY || rhs.type == TS_TYPE_ANY) return dynamic_binary(p, token, lhs, rhs);
    }
    lhs = coerce(p, token.line, TY_F64, lhs);
    rhs = coerce(p, token.line, TY_F64, rhs);
    uint8_t kind = token.kind == '+' ? OP_FADD : token.kind == '-' ? OP_FSUB :
                   token.kind == '*' ? OP_FMUL : OP_FDIV;
    return (TsValue){TY_F64, op(p, kind, FLAG_FLOAT, lhs.wire, rhs.wire)};
}

/* Logical operators return the selected operand. Each arm transfers one
 * owned value into the result slot, including when its operands differ in type. */
static TsValue short_circuit(TsParser *p, TsToken token, TsValue lhs, int prec) {
    bool nullish = token.kind == TS_NULLISH;
    TsValue test = lhs;
    if (nullish || lhs.type != TY_BOOL) {
        lhs = coerce(p, token.line, TS_TYPE_ANY, lhs);
        CfStr helper = nullish ? CF_STR_LIT("__cf_ts_nullish") : CF_STR_LIT("__cf_ts_any_truthy");
        test = runtime_call(p, helper, TY_BOOL, &lhs, 1);
    }
    uint32_t keep = label(p), end = label(p);
    branch(p, token.kind == TS_OR ? OP_BRNZ : OP_BRZ, test.wire, keep);
    release_value(p, lhs);
    TsValue rhs = expression(p, nullish ? 3 : prec + 1);
    uint8_t type = lhs.type == TY_BOOL && rhs.type == TY_BOOL ? TY_BOOL : TS_TYPE_ANY;
    uint16_t index = slot(p, type);
    write_slot(p, coerce(p, token.line, type, rhs), index);
    branch(p, OP_JMP, WIRE_NONE, end);
    branch(p, OP_LABEL, WIRE_NONE, keep);
    write_slot(p, coerce(p, token.line, type, lhs), index);
    branch(p, OP_LABEL, WIRE_NONE, end);
    return (TsValue){type, read_slot(p, type, index)};
}

static TsValue expression(TsParser *p, int min_precedence) {
    enter(p);
    TsValue lhs = member_access(p, operand(p));
    int logical = 0;
    for (;;) {
        if (min_precedence <= 4 && take_word(p, CF_STR_LIT("as"))) {
            if (!take(p, TS_CONST)) parse_type(p, false, false, false);
            continue;
        }
        TsToken tok = p->lex.token;
        int prec = precedence(tok.kind);
        if (prec < min_precedence) break;
        advance(&p->lex);
        if (prec <= 2) {
            if (logical && (logical == TS_NULLISH) != (tok.kind == TS_NULLISH))
                cf_die(tok.line, "TypeScript: parenthesize mixed nullish and logical operators");
            logical = tok.kind;
            lhs = short_circuit(p, tok, lhs, prec);
            continue;
        }

        TsValue rhs = expression(p, prec + 1);
        if (prec > 4) {
            lhs = arithmetic(p, tok, lhs, rhs);
        } else if (prec == 3 && (lhs.type == TS_TYPE_ANY || rhs.type == TS_TYPE_ANY)) {
            lhs = dynamic_binary(p, tok, lhs, rhs);
        } else if (prec == 3 && string_like(lhs) && string_like(rhs)) {
            TsValue args[2];
            args[0] = materialize(p, lhs);
            args[1] = materialize(p, rhs);
            lhs = runtime_call(p, CF_STR_LIT("__cf_ts_string_equal"), TY_BOOL, args, 2);
            release_value(p, args[1]);
            release_value(p, args[0]);
            if (tok.kind == TS_NE) lhs.wire = op(p, OP_LNOT, FLAG_BOOL, lhs.wire, WIRE_NONE);
        } else {
            uint8_t type = prec == 3 && lhs.type == TY_BOOL ? TY_BOOL : TY_F64;
            lhs = coerce(p, tok.line, type, lhs);
            rhs = coerce(p, tok.line, type, rhs);
            lhs = (TsValue){TY_BOOL, compare(p, tok.kind, lhs, rhs)};
        }
    }
    if (min_precedence == 1 && take(p, '?')) {
        int line = p->lex.token.line;
        TsValue test = to_condition(p, lhs, line);
        uint32_t otherwise = label(p), end = label(p);
        uint16_t index = slot(p, TS_TYPE_ANY);
        branch(p, OP_BRZ, test.wire, otherwise);
        write_slot(p, coerce(p, line, TS_TYPE_ANY, expression(p, 1)), index);
        expect(p, ':', "':' in conditional expression");
        branch(p, OP_JMP, WIRE_NONE, end);
        branch(p, OP_LABEL, WIRE_NONE, otherwise);
        write_slot(p, coerce(p, line, TS_TYPE_ANY, expression(p, 1)), index);
        branch(p, OP_LABEL, WIRE_NONE, end);
        lhs = (TsValue){TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, index)};
    }
    p->depth--;
    return lhs;
}

static bool statement(TsParser *p);

static void skip_to_closing(TsParser *p, int open, int close) {
    unsigned depth = 1;
    while (p->lex.token.kind) {
        if (p->lex.token.kind == open) depth++;
        if (p->lex.token.kind == close && --depth == 0) return;
        advance(&p->lex);
    }
}

static void console_log_start(TsParser *p) {
    expect(p, TS_CONSOLE, "'console'");
    expect(p, '.', "'.' after console");
    TsToken method = name_token(p);
    if (!cf_str_eq(method.text, CF_STR_LIT("log")))
        cf_die(method.line, "TypeScript: console supports only log()");
    expect(p, '(', "'(' after console.log");
}

static void console_log_end(TsParser *p) {
    expect(p, ')', "')' after console.log argument");
    expect(p, ';', "';' after console.log");
}

static uint32_t store_string(TsToken literal) {
    /* Copy the interior and its closing quote, which leaves room for NUL. */
    uint32_t offset = cf_store_literal(literal.text.ptr + 1, literal.text.len - 1);
    char *start = g_cf.str_pool + offset, *out = start;
    const char *end = start + literal.text.len - 2;
    for (const char *s = start; s < end; s++) {
        char c = *s;
        if (c == '\\') {
            switch (c = *++s) {
            case 'n': c = '\n'; break;
            case 'r': c = '\r'; break;
            case 't': c = '\t'; break;
            case '\\': case '\'': case '"': break;
            default: cf_die(literal.line, "TypeScript: unsupported string escape \\%c", c);
            }
        }
        *out++ = c;
    }
    *out = '\0';
    g_cf.str_used = offset + (uint32_t)(out - start) + 1;
    return offset;
}

static bool plain_log_literal(TsToken token) {
    for (size_t i = 1; i < token.text.len - 1; i++) {
        unsigned char c = (unsigned char)token.text.ptr[i];
        if (c >= 0x80) return false;
        if (c == '\\' && !strchr("nrt\\'\"", token.text.ptr[++i])) return false;
    }
    return true;
}

static void console_log(TsParser *p) {
    console_log_start(p);
    TsToken token = p->lex.token;
    if (token.kind == TS_STRING) {
        TsLexer next = p->lex;
        advance(&next);
        if (next.token.kind == ')' && plain_log_literal(token)) {
            /* Keep the native puts hook for a single C-compatible literal. */
            p->lex = next;
            console_log_end(p);
            CType pointer = {.base = TY_I8, .ptr_depth = 1};
            int id = register_extern(CF_STR_LIT("puts"), abi_type(TY_I32), &pointer, 1, token.line);
            TsValue text = {TY_I8, string_address(p, store_string(token))};
            emit_call(p, OP_EXTERN_CALL, id, call_signature(OP_EXTERN_CALL, id), &text);
            return;
        }
    }
    TsValue value = expression(p, 1);
    check_string_conversion(value, token.line);
    console_log_end(p);
    if (value.type != TS_TYPE_STRING) {
        uint32_t count = flatten_parts(value);
        value = fold_parts(p, count);
        if (value.type != TS_TYPE_STRING) {
            emit_parts(p, count, true);
            return;
        }
    }
    runtime_call(p, CF_STR_LIT("__cf_ts_string_log"), TY_VOID, &value, 1);
    release_value(p, value);
}

static void declaration(TsParser *p) {
    bool read_only = take(p, TS_CONST);
    if (!read_only) expect(p, TS_LET, "'let'");
    TsToken name = name_token(p);
    uint8_t type = take(p, ':') ? parse_type(p, false, false, false) : TY_VOID;
    expect(p, '=', "'=' in local declaration");
    TsValue value = expression(p, 1);
    if (value.type == TY_VOID) cf_die(name.line, "TypeScript: a local requires a value");
    value = type == TY_VOID ? materialize(p, value) : coerce(p, name.line, type, value);
    expect(p, ';', "';' after declaration");
    add_local(p, name, value.type, read_only);
    write_slot(p, value, p->locals[p->local_count - 1].slot);
}

static bool block(TsParser *p) {
    expect(p, '{', "'{'");
    unsigned first = p->local_count;
    bool returns = false;
    while (p->lex.token.kind && p->lex.token.kind != '}') {
        if (p->lex.token.kind == TS_CONST || p->lex.token.kind == TS_LET)
            declaration(p);
        else
            returns |= statement(p);
    }
    expect(p, '}', "'}'");
    if (!returns) release_locals(p, first);
    p->local_count = first;
    return returns;
}

static TsValue condition(TsParser *p) {
    int line = p->lex.token.line;
    expect(p, '(', "'(' before condition");
    TsValue value = to_condition(p, expression(p, 1), line);
    expect(p, ')', "')' after condition");
    return value;
}

static void update_local(TsParser *p, TsToken name) {
    TsLocal *local = find_local(p, name.text);
    if (!local) cf_die(name.line, "TypeScript: unknown variable '%.*s'", CF_STR_FMT(name.text));
    if (local->read_only)
        cf_die(name.line, "TypeScript: cannot assign to const '%.*s'", CF_STR_FMT(name.text));
    TsToken update = p->lex.token;
    TsValue value;
    if (take(p, '=')) {
        value = expression(p, 1);
    } else {
        bool unit = update.kind == TS_INC || update.kind == TS_DEC;
        if ((!unit && update.kind != TS_ADD_ASSIGN && update.kind != TS_SUB_ASSIGN) ||
            (unit && name.line != update.line))
            cf_die(update.line, "TypeScript: expected a local assignment or update");
        advance(&p->lex);
        TsValue lhs = local_value(p, name);
        TsValue rhs = unit ? number_value(p, 1) : expression(p, 1);
        if (unit) lhs = coerce(p, update.line, TY_F64, lhs);
        update.kind = update.kind == TS_INC || update.kind == TS_ADD_ASSIGN ? '+' : '-';
        value = arithmetic(p, update, lhs, rhs);
    }
    value = coerce(p, name.line, local->type, value);
    if (managed_type(local->type))
        release_value(p, (TsValue){local->type, read_slot(p, local->type, local->slot)});
    write_slot(p, value, local->slot);
}

static void lower_loop(TsParser *p, bool counted) {
    unsigned first = p->local_count;
    if (counted) {
        expect(p, '(', "'(' after for");
        if (p->lex.token.kind == TS_LET || p->lex.token.kind == TS_CONST) declaration(p);
        else if (!take(p, ';')) {
            update_local(p, name_token(p));
            expect(p, ';', "';' after for initializer");
        }
    }
    uint32_t head = label(p);
    TsControl loop = {.first_local = p->local_count, .step = head, .end = label(p), .outer = p->control};
    branch(p, OP_LABEL, WIRE_NONE, head);
    if (!counted || p->lex.token.kind != ';') {
        int line = p->lex.token.line;
        TsValue test = counted ? to_condition(p, expression(p, 1), line) : condition(p);
        branch(p, OP_BRZ, test.wire, loop.end);
    }
    if (counted) {
        expect(p, ';', "';' after for condition");
        /* Lay out the increment before the body to parse the header once.
         * Only fallthrough and continue execute it, never the first test. */
        if (!take(p, ')')) {
            uint32_t body = label(p);
            loop.step = label(p);
            branch(p, OP_JMP, WIRE_NONE, body);
            branch(p, OP_LABEL, WIRE_NONE, loop.step);
            update_local(p, name_token(p));
            expect(p, ')', "')' after for increment");
            branch(p, OP_JMP, WIRE_NONE, head);
            branch(p, OP_LABEL, WIRE_NONE, body);
        }
    }
    p->control = &loop;
    if (!statement(p)) branch(p, OP_JMP, WIRE_NONE, loop.step);
    p->control = loop.outer;
    branch(p, OP_LABEL, WIRE_NONE, loop.end);
    release_locals(p, first);
    p->local_count = first;
}

static bool lower_switch(TsParser *p) {
    int line = p->lex.token.line;
    expect(p, '(', "'(' after switch");
    TsValue subject = coerce(p, line, TS_TYPE_ANY, expression(p, 1));
    expect(p, ')', "')' after switch value");
    expect(p, '{', "'{' before cases");

    /* A hidden local owns the discriminant until the switch exits. Returns
     * and continues to an enclosing loop use the normal local cleanup. */
    unsigned first = p->local_count;
    uint16_t index = slot(p, TS_TYPE_ANY);
    write_slot(p, subject, index);
    p->locals[p->local_count++] = (TsLocal){.slot = index, .type = TS_TYPE_ANY, .read_only = true};
    TsControl control = {.first_local = p->local_count, .end = label(p), .outer = p->control,
                         .is_switch = true};
    p->control = &control;
    uint32_t test = label(p), fallback = control.end;
    branch(p, OP_JMP, WIRE_NONE, test);
    bool terminal = true;
    while (!take(p, '}')) {
        TsToken clause = p->lex.token;
        uint32_t body = label(p);
        /* Dispatch tests are interleaved with bodies in source order. A
         * fallthrough bypasses the next test and all of its side effects. */
        if (!terminal) branch(p, OP_JMP, WIRE_NONE, body);
        if (take(p, TS_CASE)) {
            branch(p, OP_LABEL, WIRE_NONE, test);
            TsValue key = expression(p, 1);
            TsValue value = {TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, index)};
            TsToken equality = {.kind = TS_EQ, .line = clause.line};
            TsValue match = dynamic_binary(p, equality, retain_value(p, value), key);
            test = label(p);
            branch(p, OP_BRZ, match.wire, test);
        } else if (take(p, TS_DEFAULT)) {
            if (fallback != control.end) cf_die(clause.line, "TypeScript: duplicate default clause");
            fallback = body;
        } else {
            cf_die(clause.line, "TypeScript: expected case or default in switch");
        }
        expect(p, ':', "':' after case or default");
        branch(p, OP_LABEL, WIRE_NONE, body);
        terminal = false;
        while (p->lex.token.kind != TS_CASE && p->lex.token.kind != TS_DEFAULT &&
               p->lex.token.kind != '}') {
            if (p->lex.token.kind == TS_LET || p->lex.token.kind == TS_CONST)
                cf_die(p->lex.token.line, "TypeScript: wrap case declarations in a block");
            terminal |= statement(p);
        }
    }
    if (!terminal) branch(p, OP_JMP, WIRE_NONE, control.end);
    branch(p, OP_LABEL, WIRE_NONE, test);
    branch(p, OP_JMP, WIRE_NONE, fallback);
    branch(p, OP_LABEL, WIRE_NONE, control.end);
    bool exits = terminal && fallback != control.end && !control.has_break;
    if (!exits) release_locals(p, first);
    p->local_count = first;
    p->control = control.outer;
    return exits;
}

static bool lower_statement(TsParser *p) {
    TsToken tok = p->lex.token;
    if (tok.kind == '{') return block(p);
    if (take(p, ';')) return false;
    if (tok.kind == TS_CONSOLE) {
        console_log(p);
        return false;
    }
    if (take(p, TS_THROW)) {
        if (p->lex.token.line != tok.line) cf_die(tok.line, "TypeScript: line break after throw");
        take(p, TS_NEW);
        if (variable(p, CF_STR_LIT("Error")) || find_function(p->file, CF_STR_LIT("Error")) >= 0)
            cf_die(tok.line, "TypeScript: throw requires the built-in Error");
        expect_word(p, "Error");
        expect(p, '(', "'(' after Error");
        TsValue message = coerce(p, tok.line, TS_TYPE_STRING, expression(p, 1));
        take(p, ',');
        expect(p, ')', "')' after error message");
        expect(p, ';', "';' after throw");
        runtime_call(p, CF_STR_LIT("__cf_ts_throw_error"), TY_VOID, &message, 1);
        return true;
    }
    if (take(p, TS_RETURN)) {
        TsValue value = {TY_VOID, WIRE_NONE};
        if (p->lex.token.kind != ';') {
            if (tok.line != p->lex.token.line)
                cf_die(tok.line, "TypeScript: a return value must start on the same line as 'return'");
            value = expression(p, 1);
        }
        value = coerce(p, tok.line, p->core->ret_type.base, value);
        expect(p, ';', "';' after return");
        release_locals(p, 0);
        emit(p, OP_RET, value_flags(value.type), 0,
             value.type == TY_VOID ? WIRE_NONE : value.wire, WIRE_NONE, 0);
        return true;
    }
    if (take(p, TS_IF)) {
        TsValue test = condition(p);
        uint32_t otherwise = label(p);
        branch(p, OP_BRZ, test.wire, otherwise);
        bool then_returns = statement(p);
        if (!take(p, TS_ELSE)) {
            branch(p, OP_LABEL, WIRE_NONE, otherwise);
            return false;
        }
        uint32_t end = then_returns ? otherwise : label(p);
        if (!then_returns) branch(p, OP_JMP, WIRE_NONE, end);
        branch(p, OP_LABEL, WIRE_NONE, otherwise);
        bool else_returns = statement(p);
        if (!then_returns) branch(p, OP_LABEL, WIRE_NONE, end);
        return then_returns && else_returns;
    }
    if (take(p, TS_SWITCH)) return lower_switch(p);
    if (take(p, TS_WHILE) || take(p, TS_FOR)) {
        lower_loop(p, tok.kind == TS_FOR);
        return false;
    }
    if (take(p, TS_BREAK) || take(p, TS_CONTINUE)) {
        TsControl *target = p->control;
        if (tok.kind == TS_CONTINUE)
            while (target && target->is_switch) target = target->outer;
        if (!target) cf_die(tok.line, "TypeScript: '%.*s' outside loop or switch", CF_STR_FMT(tok.text));
        expect(p, ';', "';' after loop control");
        if (tok.kind == TS_BREAK) target->has_break = true;
        release_locals(p, target->first_local);
        branch(p, OP_JMP, WIRE_NONE, tok.kind == TS_BREAK ? target->end : target->step);
        return true;
    }
    if (tok.kind == TS_NAME) {
        TsToken name = name_token(p);
        if ((p->lex.token.kind == '.' || p->lex.token.kind == TS_OPTIONAL) && variable(p, name.text)) {
            release_value(p, member_access(p, local_value(p, name)));
        } else if (p->lex.token.kind == '(' || p->lex.token.kind == '.') {
            release_value(p, parse_call(p, name));
        } else {
            update_local(p, name);
        }
        expect(p, ';', "';' after statement");
        return false;
    }
    cf_die(tok.line, "TypeScript: unsupported statement");
}

static bool statement(TsParser *p) {
    enter(p);
    bool returns = lower_statement(p);
    p->depth--;
    return returns;
}

static uint8_t parse_signature(TsParser *p, TsToken name, CfStr *names, CType *params,
                               uint8_t *count_out, bool native_spec, bool allow_int32) {
    uint8_t count = 0;
    uint32_t first_default = default_count;
    expect(p, '(', "'(' after function name");
    if (!take(p, ')')) {
        do {
            if (count >= TS_MAX_PARAMS)
                cf_die(name.line, "TypeScript: a function can have at most %d parameters", TS_MAX_PARAMS);
            TsToken param = name_token(p);
            for (uint8_t i = 0; i < count; i++)
                if (cf_str_eq(names[i], param.text))
                    cf_die(param.line, "TypeScript: duplicate parameter '%.*s'", CF_STR_FMT(param.text));
            names[count] = param.text;
            bool optional = !native_spec && take(p, '?');
            uint8_t type = TY_VOID;
            if (take(p, ':')) type = parse_type(p, false, native_spec, allow_int32);
            else if (native_spec || optional || p->lex.token.kind != '=')
                cf_die(param.line, "TypeScript: expected ':' before parameter type");
            if (optional || (!native_spec && take(p, '='))) {
                if (default_count == MAX_CORES)
                    cf_die(param.line, "TypeScript: too many parameter defaults");
                TsToken fallback = {.kind = TS_UNDEFINED, .line = param.line};
                if (optional) {
                    type = TS_TYPE_ANY;
                } else {
                    fallback = p->lex.token;
                    uint8_t inferred = literal_type(fallback.kind);
                    if (inferred == TY_VOID) cf_die(fallback.line, "TypeScript: expected a literal default");
                    if (type == TY_VOID) type = inferred;
                    else if (type != TS_TYPE_ANY) require_type(fallback.line, type, inferred);
                    advance(&p->lex);
                }
                defaults[default_count++] = fallback;
            } else if (default_count != first_default) {
                cf_die(param.line, "TypeScript: required parameter after optional parameter");
            }
            params[count++] = abi_type(type);
        } while (take(p, ',') && p->lex.token.kind != ')');
        expect(p, ')', "')' after parameters");
    }
    expect(p, ':', "':' before return type");
    *count_out = count;
    return parse_type(p, true, native_spec, allow_int32);
}

static void skip_body(TsParser *p) {
    expect(p, '{', "'{' at start of body");
    skip_to_closing(p, '{', '}');
    expect(p, '}', "'}' at end of body");
}

static CfStr string_text(TsParser *p, const char *what) {
    TsToken token = p->lex.token;
    expect(p, TS_STRING, what);
    return cf_str(token.text.ptr + 1, token.text.len - 2);
}

static CfStr import_path(TsParser *p) {
    expect_word(p, "from");
    CfStr path = string_text(p, "a module path");
    if (p->syntax_only) syntax_end(p);
    else expect(p, ';', "';' after import");
    return path;
}

static bool c_name(CfStr name) {
    for (size_t i = 0; i < name.len; i++) {
        char c = name.ptr[i];
        if (!(name_start(c) && c != '$') && !(i && digit(c))) return false;
    }
    return true;
}

static void module_path(const char *source_path, CfStr spec, int line, char *path, size_t capacity) {
    if (!((spec.len >= 2 && !memcmp(spec.ptr, "./", 2)) ||
          (spec.len >= 3 && !memcmp(spec.ptr, "../", 3))) || memchr(spec.ptr, '\\', spec.len))
        cf_die(line, "TypeScript: imports require a plain relative path");
    if (spec.len >= capacity) cf_die(line, "TypeScript: module path is too long");

    const char *slash = source_path ? strrchr(source_path, '/') : NULL;
    size_t dir_len = slash ? (size_t)(slash - source_path + 1) : 0;
    if (dir_len >= capacity) cf_die(line, "TypeScript: module path is too long");
    bool js = spec.len >= 3 && !memcmp(spec.ptr + spec.len - 3, ".js", 3);
    bool ts = spec.len >= 3 && !memcmp(spec.ptr + spec.len - 3, ".ts", 3);
    if (js) spec.len -= 3;
    int n = snprintf(path, capacity, "%.*s%.*s%s", (int)dir_len, dir_len ? source_path : "",
                     CF_STR_FMT(spec), ts ? "" : ".ts");
    if (n < 0 || (size_t)n >= capacity) cf_die(line, "TypeScript: module path is too long");
}

/* A default import alone does not distinguish an ordinary TypeScript file
 * from a native registry spec. Inspect the spec's own module imports. */
static bool native_spec_imports(TsParser *p) {
    TsLexer saved = p->lex;
    bool native = false;
    while (take(p, TS_IMPORT)) {
        bool type_only = take_word(p, CF_STR_LIT("type"));
        if (!take(p, '{')) break;
        skip_to_closing(p, '{', '}');
        if (!take(p, '}') || !take_word(p, CF_STR_LIT("from")) || p->lex.token.kind != TS_STRING)
            break;
        CfStr path = string_text(p, "module path");
        if (!cf_str_eq(path, CF_STR_LIT("cfabric:native"))) break;
        if (!type_only) {
            native = true;
            break;
        }
        if (!take(p, ';')) break;
    }
    p->lex = saved;
    return native;
}

static bool spec_imports(TsParser *p) {
    bool module = false, registry = false, int32 = false;
    while (take(p, TS_IMPORT)) {
        bool type_only = take_word(p, CF_STR_LIT("type"));
        expect(p, '{', "'{' in cfabric:native import");
        do {
            bool is_type = type_only || take_word(p, CF_STR_LIT("type"));
            TsToken binding = name_token(p);
            if (is_type && cf_str_eq(binding.text, CF_STR_LIT("NativeModule")) && !module) module = true;
            else if (is_type && cf_str_eq(binding.text, CF_STR_LIT("Int32")) && !int32) int32 = true;
            else if (!is_type && cf_str_eq(binding.text, CF_STR_LIT("NativeModuleRegistry")) && !registry)
                registry = true;
            else cf_die(binding.line, "TypeScript: invalid or duplicate cfabric:native import '%.*s'",
                        CF_STR_FMT(binding.text));
        } while (take(p, ',') && p->lex.token.kind != '}');
        expect(p, '}', "'}' after bindings");
        expect_word(p, "from");
        int line = p->lex.token.line;
        if (!cf_str_eq(string_text(p, "'cfabric:native'"), CF_STR_LIT("cfabric:native")))
            cf_die(line, "TypeScript: native module specs import from 'cfabric:native'");
        expect(p, ';', "';' after import");
    }
    if (!module || !registry)
        cf_die(p->lex.token.line, "TypeScript: native module specs require NativeModule and NativeModuleRegistry imports");
    return int32;
}

static CfStr spec_export(TsParser *p, TsToken interface) {
    expect(p, TS_EXPORT, "'export' before registry call");
    expect(p, TS_DEFAULT, "'default' before registry call");
    expect_word(p, "NativeModuleRegistry");
    expect(p, '.', "'.' before getEnforcing");
    expect_word(p, "getEnforcing");
    expect(p, '<', "'<' before interface name");
    TsToken binding = name_token(p);
    if (!cf_str_eq(binding.text, interface.text))
        cf_die(binding.line, "TypeScript: registry must use interface '%.*s'", CF_STR_FMT(interface.text));
    expect(p, '>', "'>' after interface name");
    expect(p, '(', "'(' before native symbol prefix");
    int line = p->lex.token.line;
    CfStr prefix = string_text(p, "a string prefix for native symbols");
    if (!c_name(prefix)) cf_die(line, "TypeScript: invalid C symbol prefix");
    take(p, ',');
    expect(p, ')', "')' after native symbol prefix");
    expect(p, ';', "';' after registry call");
    expect(p, 0, "end of native module spec");
    return prefix;
}

static void register_native_spec(TsParser *p) {
    if (module_count == MAX_CORES) cf_die(p->lex.token.line, "TypeScript: too many native imports");
    bool allow_int32 = spec_imports(p);
    expect(p, TS_EXPORT, "'export' before native module interface");
    expect(p, TS_INTERFACE, "'interface' in native module spec");
    TsToken interface = name_token(p);
    expect(p, TS_EXTENDS, "'extends NativeModule'");
    expect_word(p, "NativeModule");
    TsLexer body = p->lex;
    skip_body(p);
    take(p, ';');
    CfStr prefix = spec_export(p, interface);
    TsLexer end = p->lex;

    TsModule module = {.first_method = method_count, .prefix_len = prefix.len};
    p->lex = body;
    expect(p, '{', "'{' in native module interface");
    while (!take(p, '}')) {
        TsToken method = name_token(p);
        if (!c_name(method.text) || prefix.len + method.text.len >= CF_IDENT_SIZE)
            cf_die(method.line, "TypeScript: invalid C symbol for method '%.*s'", CF_STR_FMT(method.text));
        if (find_method(&module, method) >= 0)
            cf_die(method.line, "TypeScript: duplicate native method '%.*s'", CF_STR_FMT(method.text));
        CfStr names[TS_MAX_PARAMS];
        CType params[TS_MAX_PARAMS];
        uint8_t count;
        uint8_t result = parse_signature(p, method, names, params, &count, true, allow_int32);
        expect(p, ';', "';' after native method signature");
        if (method_count == MAX_EXTERNS) cf_die(method.line, "TypeScript: too many native methods");
        char symbol[CF_IDENT_SIZE];
        memcpy(symbol, prefix.ptr, prefix.len);
        memcpy(symbol + prefix.len, method.text.ptr, method.text.len);
        int id = register_extern(cf_str(symbol, prefix.len + method.text.len), abi_type(result),
                                 params, count, method.line);
        native_methods[method_count++] = (uint16_t)id;
        module.method_count++;
    }
    p->lex = end;
    TsToken binding = {CF_STR_LIT("default"), TS_DEFAULT, interface.line};
    bind_name(p, binding, TS_NATIVE, module_count, true);
    modules[module_count++] = module;
}

static void register_function(TsParser *p, bool exported, bool is_default) {
    expect(p, TS_FUNCTION, "a top-level function declaration");
    TsToken fallback = {CF_STR_LIT("default"), TS_DEFAULT, p->lex.token.line};
    bool anonymous = is_default && p->lex.token.kind == '(';
    TsToken name = anonymous ? fallback : name_token(p);
    if (!p->file && find_extern(name.text) >= 0)
        cf_die(name.line, "TypeScript: function '%.*s' conflicts with a native symbol", CF_STR_FMT(name.text));
    if (g_cf.core_count >= MAX_CORES)
        cf_die(name.line, "TypeScript: too many functions");

    CfStr names[TS_MAX_PARAMS];
    CType params[TS_MAX_PARAMS];
    uint8_t count;
    uint32_t first_default = default_count;
    uint8_t result = parse_signature(p, name, names, params, &count, false, false);
    bool is_main = !p->file && cf_str_eq(name.text, CF_STR_LIT("main"));
    if (is_main && (count || (result != TY_F64 && result != TY_VOID)))
        cf_die(name.line, "TypeScript: main must have no parameters and return number or void");

    uint32_t id = g_cf.core_count++;
    if (!anonymous) bind_name(p, name, TS_FUNC, id, exported && !is_default);
    if (is_default) bind_name(p, fallback, TS_FUNC, id, true);
    IPCore *core = &g_cf.cores[id];
    cf_reset_core(core);
    if (p->file) snprintf(core->name, sizeof(core->name), ".Lcf_ts_fn_%u", id);
    else cf_str_terminate(core->name, is_main ? CF_STR_LIT(".Lcf_ts_main") : name.text);
    core->is_static = is_main || p->file;
    core->no_fp_contract = true;
    core->ret_type = abi_type(result);
    core->num_params = count;
    core->param_offset = cf_reserve_param_types(count);
    if (count) memcpy(g_cf.param_types + core->param_offset, params, count * sizeof(*params));
    core->body_param_offset = cf_save_body_params(names, count);
    functions[id] = (TsFunction){.name = name.text, .body = p->lex, .file = p->file,
                                 .first_default = first_default,
                                 .required = (uint8_t)(count - (default_count - first_default))};
    skip_body(p);
}

static void lower_function(TsParser *p, uint32_t id) {
    p->concat_count = 0;
    p->lex = functions[id].body;
    p->file = functions[id].file;
    g_cf.diagnostic_file = files[p->file].path;
    IPCore *core = p->core = &g_cf.cores[id];
    core->start_node = g_cf.node_count;
    for (uint8_t i = 0; i < core->num_params; i++) {
        CfStr name = g_cf.body_params[core->body_param_offset + i].name;
        uint8_t type = g_cf.param_types[core->param_offset + i].base;
        add_local(p, (TsToken){name, TS_NAME, p->lex.token.line}, type, false);
        if (type == TY_BOOL) {
            /* The native ABI may leave the high bits of a bool argument unspecified. */
            uint16_t incoming = emit(p, OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, i);
            write_slot(p, (TsValue){TY_BOOL, boolean_bit(p, incoming)}, i);
        } else if (managed_type(type)) {
            TsValue incoming = {type, read_slot(p, type, i)};
            write_slot(p, retain_value(p, incoming), i);
        }
    }
    if (!statement(p)) {
        if (core->ret_type.base != TY_VOID)
            cf_die(functions[id].body.token.line, "TypeScript: '%.*s' can reach the end without returning a value",
                   CF_STR_FMT(functions[id].name));
        release_locals(p, 0);
        emit(p, OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, 0);
    }
    core->end_node = g_cf.node_count;
    p->local_count = 0;
}

static uint32_t file_order[TS_MAX_FILES], file_order_count;

static void register_file(TsParser *p, const char *source, uint32_t file);

/* Parse each dependency once. Source pointers stored in signatures, defaults
 * and bodies remain valid even after another file has been read. */
static uint32_t load_module(TsParser *p, CfStr spec, int line) {
    char relative[PATH_MAX], path[PATH_MAX];
    if (cf_str_eq(spec, CF_STR_LIT("node:fs")) || cf_str_eq(spec, CF_STR_LIT("fs"))) {
        for (uint32_t i = 1; i < file_count; i++)
            if (!strcmp(files[i].path, "node:fs")) return i;
        if (file_count == TS_MAX_FILES) cf_die(line, "TypeScript: too many imported files");
        uint32_t parent = p->file, id = file_count++;
        files[id] = (TsFile){.path = "node:fs"};
        p->file = id;
        bind_name(p, (TsToken){CF_STR_LIT("default"), TS_DEFAULT, line}, TS_NAMESPACE, id, true);
        for (uint32_t i = 0; i < sizeof(fs_methods) / sizeof(*fs_methods); i++) {
            TsToken name = {cf_str_cstr(fs_methods[i]), TS_NAME, line};
            bind_name(p, name, TS_BUILTIN, i, true);
        }
        p->file = parent;
        return id;
    }
    module_path(files[p->file].path, spec, line, relative, sizeof(relative));
    if (!realpath(relative, path)) cf_die(line, "TypeScript: cannot resolve module '%s'", relative);
    for (uint32_t i = 0; i < file_count; i++) {
        if (!files[i].path || strcmp(files[i].path, path)) continue;
        if (files[i].loading) cf_die(line, "TypeScript: circular import of '%s'", path);
        return i;
    }
    if (file_count == TS_MAX_FILES) cf_die(line, "TypeScript: too many imported files");
    size_t size = strlen(path) + 1;
    if (size >= sizeof(import_text) - import_used) cf_die(line, "TypeScript: import buffer full");
    uint32_t id = file_count++;
    files[id].path = memcpy(import_text + import_used, path, size);
    import_used += size;
    FILE *input = fopen(path, "rb");
    if (!input) cf_die(line, "TypeScript: cannot open module '%s'", path);
    char *text = import_text + import_used;
    size_t available = sizeof(import_text) - import_used;
    size_t length = fread(text, 1, available, input);
    bool failed = ferror(input);
    fclose(input);
    if (failed || memchr(text, 0, length)) cf_die(line, "TypeScript: cannot read module '%s'", path);
    if (length == available) cf_die(line, "TypeScript: import buffer full at '%s'", path);
    text[length] = 0;
    import_used += length + 1;
    enter(p);
    register_file(p, text, id);
    p->depth--;
    return id;
}

static void import_binding(TsParser *p, uint32_t module, CfStr spec, TsToken original, TsToken local) {
    if (!module) {
        bind_name(p, local, TS_TYPE, 0, false);
        return;
    }
    const TsBinding *binding = find_export(module, original.text);
    if (!binding)
        cf_die(original.line, "TypeScript: '%.*s' is not exported by '%.*s'",
               CF_STR_FMT(original.text), CF_STR_FMT(spec));
    bind_name(p, local, binding->kind, binding->id, false);
}

static void register_import(TsParser *p) {
    bool type_only = take_word(p, CF_STR_LIT("type"));
    TsToken local = {0};
    if (p->lex.token.kind == TS_NAME) local = name_token(p);
    bool named = !local.kind || take(p, ',');
    TsToken space = {0};
    if (named && take(p, '*')) {
        expect_word(p, "as");
        space = name_token(p);
        named = false;
    }
    TsLexer names = p->lex;
    if (named) {
        expect(p, '{', "'{' before imports");
        names = p->lex;
        skip_to_closing(p, '{', '}');
        expect(p, '}', "'}' after imports");
    }
    CfStr spec = import_path(p);
    uint32_t module = 0;
    if (!p->syntax_only && !type_only && (local.kind || space.kind))
        module = load_module(p, spec, local.kind ? local.line : space.line);
    if (!p->syntax_only && space.kind)
        bind_name(p, space, type_only ? TS_TYPE : TS_NAMESPACE, module, false);
    if (!p->syntax_only && local.kind) {
        TsToken original = {CF_STR_LIT("default"), TS_DEFAULT, local.line};
        import_binding(p, module, spec, original, local);
    }
    if (!named) return;
    TsLexer after = p->lex;
    p->lex = names;
    while (p->lex.token.kind != '}') {
        bool erased = type_only || take_word(p, CF_STR_LIT("type"));
        TsToken original = p->lex.token;
        if (!take(p, TS_DEFAULT)) original = name_token(p);
        TsToken name = original;
        if (take_word(p, CF_STR_LIT("as"))) name = name_token(p);
        else if (original.kind == TS_DEFAULT)
            cf_die(original.line, "TypeScript: default import requires a local name");
        if (!p->syntax_only) {
            if (!erased && !module) module = load_module(p, spec, original.line);
            import_binding(p, erased ? 0 : module, spec, original, name);
        }
        if (!take(p, ',')) break;
    }
    expect(p, '}', "'}' after imports");
    p->lex = after;
}

static void export_list(TsParser *p) {
    while (p->lex.token.kind != '}') {
        TsToken local = name_token(p), name = local;
        if (take_word(p, CF_STR_LIT("as"))) {
            name = p->lex.token;
            if (!take(p, TS_DEFAULT)) name_token(p);
        }
        if (!p->syntax_only) {
            if (export_count == sizeof(exports) / sizeof(*exports))
                cf_die(local.line, "TypeScript: too many exports");
            exports[export_count++] = (TsExport){p->file, local, name, NULL};
        }
        if (!take(p, ',')) break;
    }
    expect(p, '}', "'}' after exports");
    if (p->syntax_only) syntax_end(p);
    else expect(p, ';', "';' after exports");
}

static void register_constant(TsParser *p, TsToken name, bool exported, bool is_enum) {
    uint8_t type = TY_VOID;
    if (!is_enum && name.kind != TS_DEFAULT) {
        if (take(p, ':')) type = parse_type(p, false, false, false);
        expect(p, '=', "'=' in constant declaration");
    }
    if (g_cf.global_count >= MAX_GLOBALS || g_cf.data_used > DATA_ARENA_SIZE - 8)
        cf_die(name.line, "TypeScript: too many module constants");
    uint32_t id = g_cf.global_count++;
    GlobalVar *global = &g_cf.globals[id];
    *global = (GlobalVar){.type = abi_type(TS_TYPE_ANY), .data_off = g_cf.data_used,
                          .byte_size = 8, .alignment = 8, .is_static = true};
    snprintf(global->name, sizeof(global->name), ".Lcf_ts_const_%u", id);
    memset(g_cf.data_arena + g_cf.data_used, 0, 8);
    g_cf.data_used += 8;
    bind_name(p, name, is_enum ? TS_ENUM_OBJECT : TS_GLOBAL, id, exported);
    initializers[initializer_count++] = (TsInitializer){p->lex, p->file, (int)id, type, is_enum};
    if (is_enum) {
        skip_body(p);
        return;
    }
    while (p->lex.token.kind && p->lex.token.kind != ';') {
        int open = p->lex.token.kind;
        advance(&p->lex);
        if (open == '{' || open == '[' || open == '(') {
            int close = open == '{' ? '}' : open == '[' ? ']' : ')';
            skip_to_closing(p, open, close);
            expect(p, close, "end of initializer group");
        }
    }
    expect(p, ';', "';' after constant");
}

static void register_ambient(TsParser *p, bool exported) {
    if (!exported && take_word(p, CF_STR_LIT("module"))) {
        string_text(p, "an ambient module name");
        expect(p, ';', "';' after ambient module declaration");
        return;
    }
    if (!exported && take_word(p, CF_STR_LIT("global"))) {
        skip_body(p);
        return;
    }
    bool function = take(p, TS_FUNCTION);
    if (!function && !take(p, TS_VAR) && !take(p, TS_LET) && !take(p, TS_CONST))
        cf_die(p->lex.token.line, "TypeScript: unsupported ambient declaration");
    TsToken name = name_token(p);
    if (function) {
        expect(p, '(', "'(' after ambient function name");
        skip_to_closing(p, '(', ')');
        expect(p, ')', "')' after ambient function parameters");
    }
    expect(p, ':', "':' before ambient type");
    parse_type(p, function, false, false);
    expect(p, ';', "';' after ambient declaration");
    bind_name(p, name, TS_AMBIENT, 0, exported);
}

static void register_file(TsParser *p, const char *source, uint32_t file) {
    TsLexer saved = p->lex;
    uint32_t importer = p->file;
    files[file].loading = true;
    files[file].declaration = false;
    g_cf.diagnostic_file = files[file].path;
    p->file = file;
    p->lex = (TsLexer){.token.line = 1, .next = source};
    advance(&p->lex);
    if (p->lex.token.kind == TS_STRING &&
        (cf_str_eq(p->lex.token.text, CF_STR_LIT("\"use strict\"")) ||
         cf_str_eq(p->lex.token.text, CF_STR_LIT("'use strict'")))) {
        advance(&p->lex);
        expect(p, ';', "';' after directive");
        files[file].declaration = true;
    }
    if (file && native_spec_imports(p)) register_native_spec(p);
    while (p->lex.token.kind) {
        if (take(p, ';')) continue;
        if (take(p, TS_IMPORT)) {
            register_import(p);
            continue;
        }
        bool exported = take(p, TS_EXPORT);
        TsToken start = p->lex.token;
        bool is_default = exported && take(p, TS_DEFAULT);
        if (p->lex.token.kind == TS_FUNCTION) {
            register_function(p, exported, is_default);
        } else if (is_default) {
            if (initializer_count == MAX_CORES)
                cf_die(start.line, "TypeScript: too many module initializers");
            register_constant(p, start, true, false);
        } else if (exported && take(p, '{')) {
            export_list(p);
            files[file].declaration = true;
        } else if (take_word(p, CF_STR_LIT("declare"))) {
            register_ambient(p, exported);
            files[file].declaration = true;
        } else if (take(p, TS_INTERFACE)) {
            bind_name(p, name_token(p), TS_TYPE, 0, exported);
            if (take(p, TS_EXTENDS)) {
                do { name_token(p); } while (take(p, ','));
            }
            skip_body(p);
        } else if (take_word(p, CF_STR_LIT("type"))) {
            bind_name(p, name_token(p), TS_TYPE, 0, exported);
            expect(p, '=', "'=' in type alias");
            parse_type(p, false, false, false);
            expect(p, ';', "';' after type alias");
        } else {
            if (initializer_count == MAX_CORES)
                cf_die(p->lex.token.line, "TypeScript: too many module initializers");
            if (p->lex.token.kind == TS_ENUM || p->lex.token.kind == TS_CONST) {
                bool is_enum = p->lex.token.kind == TS_ENUM;
                advance(&p->lex);
                register_constant(p, name_token(p), exported, is_enum);
            } else if (!exported && (p->lex.token.kind == TS_CONSOLE || p->lex.token.kind == TS_NAME)) {
                initializers[initializer_count++] = (TsInitializer){p->lex, file, -1, TY_VOID, false};
                if (p->lex.token.kind == TS_CONSOLE) console_log_start(p);
                else {
                    name_token(p);
                    if (take(p, '.')) name_token(p);
                    expect(p, '(', "'(' in top-level call");
                }
                skip_to_closing(p, '(', ')');
                expect(p, ')', "')' after call");
                expect(p, ';', "';' after top-level call");
            } else {
                cf_die(p->lex.token.line, "TypeScript: unsupported top-level token '%.*s'",
                       CF_STR_FMT(p->lex.token.text));
            }
        }
    }
    for (uint32_t i = 0; i < export_count; i++) {
        TsExport *item = &exports[i];
        if (item->file != file) continue;
        if (find_export(file, item->name.text))
            cf_die(item->name.line, "TypeScript: duplicate export '%.*s'", CF_STR_FMT(item->name.text));
        item->binding = find_binding(file, item->local.text);
        if (!item->binding)
            cf_die(item->local.line, "TypeScript: unknown export '%.*s'", CF_STR_FMT(item->local.text));
    }
    files[file].loading = false;
    file_order[file_order_count++] = file;
    p->lex = saved;
    p->file = importer;
    g_cf.diagnostic_file = files[importer].path;
}

/* Numeric members install both directions. String members only map the
 * identifier to its value and cannot seed an implicit numeric successor. */
static TsValue enum_object(TsParser *p) {
    expect(p, '{', "'{' before enum members");
    TsValue object = runtime_call(p, CF_STR_LIT("__cf_ts_any_object"), TS_TYPE_ANY, NULL, 0);
    double next = 0;
    bool automatic = true;
    while (p->lex.token.kind != '}') {
        TsToken name = name_token(p);
        TsValue key = ascii_literal(p, name.text);
        bool explicit = take(p, '=');
        if (explicit && p->lex.token.kind == TS_STRING) {
            set_property(p, object, key, string_literal(p, p->lex.token), name.line);
            advance(&p->lex);
            automatic = false;
        } else {
            if (explicit) {
                bool negative = take(p, '-');
                TsToken number = p->lex.token;
                expect(p, TS_NUM, "a string or numeric enum literal");
                next = decimal_literal(number);
                if (negative) next = -next;
                automatic = true;
            } else if (!automatic) {
                cf_die(name.line, "TypeScript: enum member after string requires an initializer");
            }
            set_property(p, object, key, number_value(p, next), name.line);
            char text[CF_TS_NUMBER_TEXT];
            size_t length = cf_ts_format_number(next, text);
            set_property(p, object, ascii_literal(p, cf_str(text, length)), key, name.line);
            next++;
        }
        if (!take(p, ',')) break;
    }
    expect(p, '}', "'}' after enum members");
    return object;
}

static void lower_initializers(TsParser *p) {
    /* Dependencies run before their importers, even for an import appearing
     * after the first executable statement of the importing file. */
    for (uint32_t f = 0; f < file_order_count; f++) {
        p->file = file_order[f];
        g_cf.diagnostic_file = files[p->file].path;
        for (uint32_t i = 0; i < initializer_count; i++) {
            TsInitializer init = initializers[i];
            if (init.file != p->file) continue;
            p->lex = init.lex;
            if (init.global < 0) {
                statement(p);
            } else {
                int line = p->lex.token.line;
                TsValue value = init.is_enum ? enum_object(p) : expression(p, 1);
                if (!init.is_enum) expect(p, ';', "';' after constant");
                if (init.type != TY_VOID) value = coerce(p, line, init.type, value);
                value = coerce(p, line, TS_TYPE_ANY, value);
                store_part_word(p, global_address(p, init.global), 0, value.wire, false);
            }
        }
    }
}

static void lower_entry(TsParser *p, int id) {
    p->concat_count = 0;
    if (g_cf.core_count >= MAX_CORES) cf_die(0, "TypeScript: too many functions for a native entry point");
    if (find_extern(CF_STR_LIT("main")) >= 0) cf_die(0, "TypeScript: native symbol 'main' conflicts with the entry point");
    IPCore *core = p->core = &g_cf.cores[g_cf.core_count];
    cf_reset_core(core);
    strcpy(core->name, "main");
    core->no_fp_contract = true;
    core->ret_type = (CType){.base = TY_I32};
    core->start_node = g_cf.node_count;
    lower_initializers(p);
    TsValue value = id >= 0 ? emit_call(p, OP_CORE_CALL, id, call_signature(OP_CORE_CALL, id), NULL) :
                   (TsValue){TY_VOID, WIRE_NONE};
    for (uint32_t i = g_cf.global_count; i > 0; i--) {
        release_value(p, global_value(p, i - 1));
        store_part_word(p, global_address(p, i - 1), 0, constant(p, 0, 0), false);
    }
    uint16_t status = value.type == TY_VOID ? constant(p, FLAG_NONNEG, 0) : op(p, OP_FTOI, 0, value.wire, WIRE_NONE);
    emit(p, OP_RET, 0, 0, status, WIRE_NONE, 0);
    core->end_node = g_cf.node_count;
    g_cf.main_core_id = (int32_t)g_cf.core_count++;
}

#include "syntax.inc"

void ts_compile_pipeline(const char *source, const char *path) {
    int64_t start = cf_now_ns();
    cf_reset_ir();
    g_cf.str_used = 0;
    module_count = method_count = default_count = 0;
    file_count = 1;
    import_used = binding_count = export_count = initializer_count = file_order_count = 0;
    g_cf.diagnostic_file = path;
    if ((g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64) ||
        (g_cf.cli_flags & (CLI_VERILOG | CLI_BARE_METAL)))
        cf_die(0, "TypeScript: the experimental frontend requires an ARM64 or x86-64 native target");

    char canonical[PATH_MAX];
    files[0].path = path && realpath(path, canonical) ? canonical : path;
    TsParser p = {0};
    register_file(&p, source, 0);
    if (!g_cf.core_count && !initializer_count && !binding_count && !files[0].declaration)
        cf_die(1, "TypeScript: expected a declaration or console.log statement");
    int entry = find_function(0, CF_STR_LIT("main"));
    if (entry >= 0 && functions[entry].file) entry = -1;
    int64_t parsed = cf_now_ns();
    for (uint32_t id = 0; id < g_cf.core_count; id++) lower_function(&p, id);
    if (entry >= 0 || initializer_count) lower_entry(&p, entry);
    for (uint32_t id = 0; id < g_cf.core_count; id++) g_cf.cores[id].is_defined = true;
    cf_codegen(start, parsed, cf_now_ns());
    g_cf.diagnostic_file = NULL;
}
