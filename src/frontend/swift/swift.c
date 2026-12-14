/* Swift -> CFabric IR, directly: the minimal Int subset (S1).
 *
 * No C emission and no VM: a function is a CFabric core, a local or parameter
 * is a flop slot, if/while are labels and branches, and calls are ordinary
 * OP_CORE_CALL/OP_ARG nodes (recursion works on the host's own stack). Int is
 * 64-bit, matching swiftc, so checksums compare bit for bit.
 *
 * Supported: func name(_ a: Int, ...) -> Int { ... }, let/var with reassignment,
 * if/else, while, return, print(expr), integer literals and + - * / % and
 * comparisons. Everything else is a diagnostic naming the token; swiftc is the
 * oracle for the subset (tools/oracle.py). */
#include "frontend/frontend.h"
#include "cfabric_ir.h"
#include "cf_str.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum { SW_EOF, SW_ID, SW_INT, SW_SYM } SwKind;

typedef struct {
    SwKind kind;
    char text[64];
    long long value;
    int line;
} SwToken;

typedef struct {
    const char *src;
    int pos, line;
    SwToken t;
} SwLexer;

typedef struct {
    char name[48];
    unsigned slot;
} SwVar;

typedef struct {
    char name[48];
    unsigned core;
    unsigned arity;
} SwFunc;

typedef struct {
    SwLexer lex;
    IPCore *core;
    SwVar vars[128];
    unsigned var_count;
    SwFunc funcs[64];
    unsigned func_count;
    unsigned main_core;
    const char *path;
} SwiftParser;

static uint16_t sw_node(uint8_t op, uint8_t flags, uint8_t aux,
                        uint16_t a, uint16_t b, uint16_t c, int32_t imm) {
    if (g_cf.node_count >= MAX_NODES)
        cf_die(0, "swift: netlist node limit exceeded");
    return cf_ir_append(op, flags, aux, a, b, c, imm);
}

static uint16_t sw_const(int64_t value) {
    return sw_node(OP_CONST, FLAG_PURE | (value >= 0 ? FLAG_NONNEG : 0), 0,
                   WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)cf_add_const(value));
}

static unsigned sw_new_slot(IPCore *core) {
    if (core->num_locals >= MAX_LOCALS)
        cf_die(0, "swift: too many local slots in one function");
    cf_flop_count(core, 0);
    return cf_add_core_slot(core, (FlopSlot){0});
}

static uint16_t sw_read_slot(unsigned slot) {
    return sw_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                   (int32_t)slot);
}

static void sw_write_slot(unsigned slot, uint16_t value) {
    sw_node(OP_FFLOP_WR, 0, 0, value, WIRE_NONE, WIRE_NONE, (int32_t)slot);
}

/* --- lexer --------------------------------------------------------------- */

static int sw_is_id_start(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}
static int sw_is_id(char c) {
    return sw_is_id_start(c) || (c >= '0' && c <= '9');
}

static void sw_next(SwLexer *l) {
    SwToken *t = &l->t;
    memset(t, 0, sizeof(*t));
    for (;;) {
        while (l->src[l->pos] == ' ' || l->src[l->pos] == '\t' ||
               l->src[l->pos] == '\r' || l->src[l->pos] == '\n') {
            if (l->src[l->pos] == '\n') l->line++;
            l->pos++;
        }
        if (l->src[l->pos] == '/' && l->src[l->pos + 1] == '/') {
            while (l->src[l->pos] && l->src[l->pos] != '\n') l->pos++;
            continue;
        }
        break;
    }
    t->line = l->line;
    char c = l->src[l->pos];
    if (!c) { t->kind = SW_EOF; return; }
    if (sw_is_id_start(c)) {
        int n = 0;
        while (sw_is_id(l->src[l->pos])) {
            if (n < 63) t->text[n++] = l->src[l->pos];
            l->pos++;
        }
        t->text[n] = 0;
        t->kind = SW_ID;
        return;
    }
    if (c >= '0' && c <= '9') {
        long long value = 0;
        int n = 0;
        while (l->src[l->pos] >= '0' && l->src[l->pos] <= '9') {
            value = value * 10 + (l->src[l->pos] - '0');
            if (n < 63) t->text[n++] = l->src[l->pos];
            l->pos++;
        }
        t->text[n] = 0;
        t->value = value;
        t->kind = SW_INT;
        return;
    }
    static const char *two[] = {"->", "==", "!=", "<=", ">=", "&&", "||", NULL};
    for (int i = 0; two[i]; i++) {
        if (l->src[l->pos] == two[i][0] && l->src[l->pos + 1] == two[i][1]) {
            t->text[0] = two[i][0]; t->text[1] = two[i][1]; t->text[2] = 0;
            l->pos += 2;
            t->kind = SW_SYM;
            return;
        }
    }
    t->text[0] = c; t->text[1] = 0;
    l->pos++;
    t->kind = SW_SYM;
}

static uint16_t sw_expr(SwiftParser *p, int minprec);

static void sw_expect_sym(SwiftParser *p, const char *text) {
    if (p->lex.t.kind != SW_SYM || strcmp(p->lex.t.text, text) != 0)
        cf_die(p->lex.t.line, "swift: expected '%s', found '%s'", text,
               p->lex.t.text[0] ? p->lex.t.text : "end of file");
    sw_next(&p->lex);
}

static void sw_expect_id(SwiftParser *p, const char *what) {
    if (p->lex.t.kind != SW_ID)
        cf_die(p->lex.t.line, "swift: expected %s, found '%s'", what,
               p->lex.t.text[0] ? p->lex.t.text : "end of file");
    sw_next(&p->lex);
}

static int sw_accept_sym(SwiftParser *p, const char *text) {
    if (p->lex.t.kind == SW_SYM && strcmp(p->lex.t.text, text) == 0) {
        sw_next(&p->lex);
        return 1;
    }
    return 0;
}

/* --- IR helpers ---------------------------------------------------------- */

static int sw_printf(void) {
    for (unsigned i = 0; i < g_cf.extern_count; i++)
        if (strcmp(g_cf.externs[i].name, "printf") == 0) return (int)i;
    if (g_cf.extern_count == MAX_EXTERNS)
        cf_die(0, "swift: too many native symbols");
    unsigned id = g_cf.extern_count++;
    CType format = {.base = TY_I8, .ptr_depth = 1};
    ExternFn *e = &g_cf.externs[id];
    *e = (ExternFn){.ret_type = (CType){.base = TY_I32}, .num_params = 1,
                    .is_variadic = 1,
                    .param_offset = cf_reserve_param_types(1)};
    cf_str_terminate(e->name, CF_STR_LIT("printf"));
    g_cf.param_types[e->param_offset] = format;
    (void)format;
    return (int)id;
}

static void sw_print(SwiftParser *p, uint16_t value) {
    int id = sw_printf();
    uint32_t format = cf_store_literal("%lld\n", 6);
    uint16_t address = sw_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE,
                               WIRE_NONE, WIRE_NONE, (int32_t)format);
    uint16_t a0 = sw_node(OP_ARG, 0, 0, address, WIRE_NONE, WIRE_NONE, 8);
    g_cf.nodes[a0].next = UINT16_MAX;
    uint16_t a1 = sw_node(OP_ARG, 0, 1, value, WIRE_NONE, WIRE_NONE, 8);
    g_cf.nodes[a1].next = 0;
    uint16_t call = sw_node(OP_EXTERN_CALL, 0, 2, WIRE_NONE, WIRE_NONE, WIRE_NONE, id);
    g_cf.nodes[call].next = 1;
    p->core->has_calls = true;
}

static SwVar *sw_var(SwiftParser *p, const char *name, int line) {
    for (unsigned i = p->var_count; i > 0; i--)
        if (strcmp(p->vars[i - 1].name, name) == 0) return &p->vars[i - 1];
    cf_die(line, "swift: unknown variable '%s'", name);
}

static SwFunc *sw_func(SwiftParser *p, const char *name) {
    for (unsigned i = 0; i < p->func_count; i++)
        if (strcmp(p->funcs[i].name, name) == 0) return &p->funcs[i];
    return NULL;
}

static uint16_t sw_call(SwiftParser *p, SwFunc *f, const uint16_t *args,
                        unsigned nargs, int line) {
    if (nargs != f->arity)
        cf_die(line, "swift: '%s' expects %u arguments, got %u", f->name,
               f->arity, nargs);
    for (unsigned i = 0; i < nargs; i++) {
        uint16_t arg = sw_node(OP_ARG, 0, (uint8_t)i, args[i], WIRE_NONE,
                               WIRE_NONE, 8);
        g_cf.nodes[arg].next = UINT16_MAX;
    }
    uint16_t call = sw_node(OP_CORE_CALL, 0, (uint8_t)nargs, WIRE_NONE,
                            WIRE_NONE, WIRE_NONE, (int32_t)f->core);
    p->core->has_calls = true;
    return call;
}

/* --- expressions --------------------------------------------------------- */

static int sw_precedence(const char *op) {
    if (!strcmp(op, "||")) return 1;
    if (!strcmp(op, "&&")) return 2;
    if (!strcmp(op, "==") || !strcmp(op, "!=")) return 3;
    if (!strcmp(op, "<") || !strcmp(op, "<=") || !strcmp(op, ">") || !strcmp(op, ">=")) return 4;
    if (!strcmp(op, "+") || !strcmp(op, "-")) return 5;
    if (!strcmp(op, "*") || !strcmp(op, "/") || !strcmp(op, "%")) return 6;
    return 0;
}

static uint16_t sw_primary(SwiftParser *p) {
    SwToken tok = p->lex.t;
    if (tok.kind == SW_INT) {
        sw_next(&p->lex);
        return sw_const(tok.value);
    }
    if (tok.kind == SW_SYM && strcmp(tok.text, "(") == 0) {
        sw_next(&p->lex);
        uint16_t value = sw_expr(p, 1);
        sw_expect_sym(p, ")");
        return value;
    }
    if (tok.kind == SW_ID) {
        if (!strcmp(tok.text, "true")) { sw_next(&p->lex); return sw_const(1); }
        if (!strcmp(tok.text, "false")) { sw_next(&p->lex); return sw_const(0); }
        sw_next(&p->lex);
        if (sw_accept_sym(p, "(")) {
            SwFunc *f = sw_func(p, tok.text);
            if (!f) cf_die(tok.line, "swift: unknown function '%s'", tok.text);
            uint16_t args[64];
            unsigned nargs = 0;
            if (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ")"))) {
                for (;;) {
                    if (nargs == 64) cf_die(tok.line, "swift: too many arguments");
                    args[nargs++] = sw_expr(p, 1);
                    if (!sw_accept_sym(p, ",")) break;
                }
            }
            sw_expect_sym(p, ")");
            return sw_call(p, f, args, nargs, tok.line);
        }
        return sw_read_slot(sw_var(p, tok.text, tok.line)->slot);
    }
    cf_die(tok.line, "swift: expected an expression, found '%s'",
           tok.text[0] ? tok.text : "end of file");
}

static uint16_t sw_unary(SwiftParser *p) {
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "-")) {
        sw_next(&p->lex);
        uint16_t value = sw_unary(p);
        uint16_t zero = sw_const(0);
        return sw_node(OP_SUB, FLAG_PURE, 0, zero, value, WIRE_NONE, 0);
    }
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "!")) {
        sw_next(&p->lex);
        uint16_t value = sw_unary(p);
        uint16_t zero = sw_const(0);
        return sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, value, zero,
                       WIRE_NONE, 0);
    }
    return sw_primary(p);
}

static uint16_t sw_binary(uint16_t left, const char *op, uint16_t right, int line) {
    if (!strcmp(op, "+")) return sw_node(OP_ADD, FLAG_PURE, 0, left, right, WIRE_NONE, 0);
    if (!strcmp(op, "-")) return sw_node(OP_SUB, FLAG_PURE, 0, left, right, WIRE_NONE, 0);
    if (!strcmp(op, "*")) return sw_node(OP_MUL, FLAG_PURE, 0, left, right, WIRE_NONE, 0);
    if (!strcmp(op, "/")) return sw_node(OP_SDIV, FLAG_PURE, 0, left, right, WIRE_NONE, 0);
    if (!strcmp(op, "%")) return sw_node(OP_SMOD, FLAG_PURE, 0, left, right, WIRE_NONE, 0);
    uint8_t cc = CC_EQ;
    if (!strcmp(op, "<")) cc = CC_LT;
    else if (!strcmp(op, "<=")) cc = CC_LE;
    else if (!strcmp(op, ">")) cc = CC_GT;
    else if (!strcmp(op, ">=")) cc = CC_GE;
    else if (!strcmp(op, "==")) cc = CC_EQ;
    else if (!strcmp(op, "!=")) cc = CC_NE;
    else cf_die(line, "swift: unsupported operator '%s'", op);
    return sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, cc, left, right, WIRE_NONE, 0);
}

static uint16_t sw_expr(SwiftParser *p, int minprec) {
    uint16_t left = sw_unary(p);
    for (;;) {
        if (p->lex.t.kind != SW_SYM) break;
        int prec = sw_precedence(p->lex.t.text);
        if (prec < minprec) break;
        SwToken op = p->lex.t;
        if (!strcmp(op.text, "&&") || !strcmp(op.text, "||"))
            cf_die(op.line, "swift: short-circuit '%s' is not in the subset", op.text);
        sw_next(&p->lex);
        uint16_t right = sw_expr(p, prec + 1);
        left = sw_binary(left, op.text, right, op.line);
    }
    return left;
}

/* --- statements ---------------------------------------------------------- */

static void sw_stmt(SwiftParser *p);

static void sw_block(SwiftParser *p) {
    sw_expect_sym(p, "{");
    unsigned saved = p->var_count;
    while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}"))) {
        if (p->lex.t.kind == SW_EOF)
            cf_die(p->lex.t.line, "swift: unterminated block");
        sw_stmt(p);
    }
    sw_expect_sym(p, "}");
    p->var_count = saved;
}

static void sw_if(SwiftParser *p) {
    uint16_t cond = sw_expr(p, 1);
    uint32_t else_label = cf_new_label(p->lex.t.line);
    uint32_t end_label = cf_new_label(p->lex.t.line);
    sw_node(OP_BRZ, 0, 0, cond, WIRE_NONE, WIRE_NONE, (int32_t)else_label);
    sw_block(p);
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "else")) {
        sw_next(&p->lex);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end_label);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)else_label);
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "if")) {
            sw_next(&p->lex);
            sw_if(p);
        } else {
            sw_block(p);
        }
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end_label);
    } else {
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)else_label);
    }
}

typedef struct {
    int pos, line;
    SwToken t;
} SwSave;

static void sw_stmt(SwiftParser *p) {
    SwToken tok = p->lex.t;
    if (tok.kind == SW_SYM && !strcmp(tok.text, ";")) {
        sw_next(&p->lex);
        return;
    }
    if (tok.kind == SW_ID && !strcmp(tok.text, "return")) {
        sw_next(&p->lex);
        uint16_t value = sw_expr(p, 1);
        (void)sw_accept_sym(p, ";");
        sw_node(OP_RET, 0, 0, value, WIRE_NONE, WIRE_NONE, 0);
        return;
    }
    if (tok.kind == SW_ID && !strcmp(tok.text, "if")) {
        sw_next(&p->lex);
        sw_if(p);
        return;
    }
    if (tok.kind == SW_ID && !strcmp(tok.text, "while")) {
        sw_next(&p->lex);
        uint32_t start = cf_new_label(tok.line);
        uint32_t end = cf_new_label(tok.line);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)start);
        uint16_t cond = sw_expr(p, 1);
        sw_node(OP_BRZ, 0, 0, cond, WIRE_NONE, WIRE_NONE, (int32_t)end);
        sw_block(p);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)start);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
        return;
    }
    if (tok.kind == SW_ID && (!strcmp(tok.text, "let") || !strcmp(tok.text, "var"))) {
        sw_next(&p->lex);
        if (p->lex.t.kind != SW_ID) cf_die(p->lex.t.line, "swift: expected a name");
        SwToken name = p->lex.t;
        sw_next(&p->lex);
        if (sw_accept_sym(p, ":")) {
            sw_expect_id(p, "a type");
        }
        sw_expect_sym(p, "=");
        uint16_t value = sw_expr(p, 1);
        (void)sw_accept_sym(p, ";");
        if (p->var_count == 128) cf_die(name.line, "swift: too many variables");
        unsigned slot = sw_new_slot(p->core);
        sw_write_slot(slot, value);
        strcpy(p->vars[p->var_count].name, name.text);
        p->vars[p->var_count].slot = slot;
        p->var_count++;
        return;
    }
    if (tok.kind == SW_ID && !strcmp(tok.text, "print")) {
        sw_next(&p->lex);
        sw_expect_sym(p, "(");
        uint16_t value = sw_expr(p, 1);
        sw_expect_sym(p, ")");
        (void)sw_accept_sym(p, ";");
        sw_print(p, value);
        return;
    }
    /* Assignment or expression statement. */
    if (tok.kind == SW_ID) {
        SwSave save = {p->lex.pos, p->lex.line, p->lex.t};
        SwToken name = p->lex.t;
        sw_next(&p->lex);
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "=")) {
            sw_next(&p->lex);
            uint16_t value = sw_expr(p, 1);
            (void)sw_accept_sym(p, ";");
            sw_write_slot(sw_var(p, name.text, name.line)->slot, value);
            return;
        }
        p->lex.pos = save.pos;
        p->lex.line = save.line;
        p->lex.t = save.t;
    }
    (void)sw_expr(p, 1);
    (void)sw_accept_sym(p, ";");
}

/* --- functions and top level -------------------------------------------- */

static void sw_function(SwiftParser *p) {
    int line = p->lex.t.line;
    sw_next(&p->lex);                        /* func */
    if (p->lex.t.kind != SW_ID) cf_die(p->lex.t.line, "swift: expected a function name");
    SwToken name = p->lex.t;
    if (sw_func(p, name.text)) cf_die(line, "swift: duplicate function '%s'", name.text);
    if (p->func_count == 64) cf_die(line, "swift: too many functions");
    SwFunc *f = &p->funcs[p->func_count++];
    memset(f, 0, sizeof(*f));
    strcpy(f->name, name.text);
    f->core = g_cf.core_count++;
    sw_next(&p->lex);

    char params[16][48];
    unsigned arity = 0;
    sw_expect_sym(p, "(");
    while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ")"))) {
        if (p->lex.t.kind != SW_ID && !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "_")))
            cf_die(p->lex.t.line, "swift: expected a parameter name");
        SwToken first = p->lex.t;
        sw_next(&p->lex);
        SwToken pname = first;
        if (!strcmp(first.text, "_") || p->lex.t.kind == SW_ID) {
            if (p->lex.t.kind != SW_ID) cf_die(p->lex.t.line, "swift: expected a parameter name");
            pname = p->lex.t;
            sw_next(&p->lex);
        }
        sw_expect_sym(p, ":");
        sw_expect_id(p, "a parameter type");
        if (arity == 16) cf_die(line, "swift: too many parameters");
        strcpy(params[arity++], pname.text);
        if (!sw_accept_sym(p, ",")) break;
    }
    sw_expect_sym(p, ")");
    if (sw_accept_sym(p, "->")) sw_expect_id(p, "a return type");

    IPCore *core = &g_cf.cores[f->core];
    cf_reset_core(core);
    strcpy(core->name, name.text);
    if (!strcmp(name.text, "main")) {
        /* A user function named main would collide with the script entry. */
        cf_die(line, "swift: define functions other than main; top-level code is the entry");
    }
    core->is_defined = true;
    core->is_static = true;
    core->ret_type = (CType){.base = TY_I64};
    core->num_params = (uint8_t)arity;
    f->arity = arity;
    core->param_offset = cf_reserve_param_types((uint8_t)arity);
    for (unsigned i = 0; i < arity; i++)
        g_cf.param_types[core->param_offset + i] = (CType){.base = TY_I64};
    for (unsigned i = 0; i < arity; i++) (void)sw_new_slot(core);

    IPCore *saved_core = p->core;
    unsigned saved_vars = p->var_count;
    p->core = core;
    p->var_count = 0;
    core->start_node = g_cf.node_count;
    for (unsigned i = 0; i < arity; i++) {
        strcpy(p->vars[p->var_count].name, params[i]);
        p->vars[p->var_count].slot = i;
        p->var_count++;
    }
    sw_block(p);
    sw_node(OP_CONST, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
            (int32_t)cf_add_const(0));
    sw_node(OP_RET, 0, 0, (uint16_t)(g_cf.node_count - 1), WIRE_NONE, WIRE_NONE, 0);
    core->end_node = g_cf.node_count;
    p->core = saved_core;
    p->var_count = saved_vars;
}

void swift_compile_pipeline(const char *source, const char *path) {
    int64_t start = cf_now_ns();
    SwiftParser p;
    memset(&p, 0, sizeof(p));
    p.lex.src = source;
    p.lex.pos = 0;
    p.lex.line = 1;
    p.path = path;
    sw_next(&p.lex);

    cf_reset_ir();
    g_cf.str_used = 0;
    g_cf.diagnostic_file = path;

    /* The entry core exists first so a top-level print can refer to it; its
     * nodes are emitted after the function bodies, so its range stays one
     * contiguous block. */
    p.main_core = g_cf.core_count++;
    IPCore *main = &g_cf.cores[p.main_core];
    cf_reset_core(main);
    strcpy(main->name, "main");
    main->is_defined = true;
    main->ret_type = (CType){.base = TY_I32};
    g_cf.main_core_id = (int32_t)p.main_core;

    int main_started = 0;
    while (p.lex.t.kind != SW_EOF) {
        if (p.lex.t.kind == SW_ID && !strcmp(p.lex.t.text, "func")) {
            sw_function(&p);
            continue;
        }
        if (!main_started) {
            main->start_node = g_cf.node_count;
            main_started = 1;
        }
        p.core = main;
        sw_stmt(&p);
    }
    if (!main_started) main->start_node = g_cf.node_count;
    uint16_t zero = sw_const(0);
    p.core = main;
    sw_node(OP_RET, 0, 0, zero, WIRE_NONE, WIRE_NONE, 0);
    main->end_node = g_cf.node_count;

    int64_t parsed = cf_now_ns();
    cf_codegen(start, parsed, cf_now_ns());
}
