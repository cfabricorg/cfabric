#include "chapel.h"
#include "internal.h"
#include "cfabric_ir.h"
#include <stdarg.h>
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

static const char *ctype(Type type) {
    static const char *const names[] = {"", "void", "_Bool", "int", "long long", "float", "double"};
    return names[type];
}

static void proc_name(Parser *p, Symbol *s) {
    if (s->exported) emit(p, "%s", s->name.text);
    else emit(p, "ch_proc%d", s->id);
}

static void expr(Parser *p, Expr *e) {
    const char *text = e->token.text;
    switch (e->kind) {
    case LITERAL:
        if (e->type == BOOL) emit(p, "%d", !strcmp(text, "true"));
        else if (e->type == I64) emit(p, "%lldLL", strtoll(text, NULL, 10));
        else emit(p, "%s", text);
        break;
    case VARIABLE: emit(p, "v%d", e->symbol->id); break;
    case UNARY:
    case CAST:
        if (e->kind == CAST) emit(p, "((%s)(", ctype(e->type));
        else emit(p, "(%s(", text);
        expr(p, e->left);
        emit(p, "))");
        break;
    case BINARY:
        emit(p, "(");
        expr(p, e->left);
        emit(p, " %s ", text);
        expr(p, e->right);
        emit(p, ")");
        break;
    case CALL:
        proc_name(p, e->symbol);
        emit(p, "(");
        for (Expr *a = e->left; a; a = a->next) {
            if (a != e->left) emit(p, ", ");
            expr(p, a);
        }
        emit(p, ")");
        break;
    }
}

static void statements(Parser *p, Stmt *s);

static void block(Parser *p, Stmt *s) {
    emit(p, "{\n");
    statements(p, s);
    emit(p, "}\n");
}

static void range_loop(Parser *p, Stmt *s) {
    int id = s->symbol->id;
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
}

static void statements(Parser *p, Stmt *s) {
    for (; s; s = s->next) {
        Symbol *sym = s->symbol;
        switch (s->kind) {
        case DECL:
            emit(p, "%s v%d = ", ctype(sym->type), sym->id);
            if (s->value) expr(p, s->value);
            else emit(p, "0");
            emit(p, ";\n");
            break;
        case ASSIGN:
            emit(p, "v%d %s ", sym->id, s->token.text);
            expr(p, s->value);
            emit(p, ";\n");
            break;
        case OUTPUT:
            if (s->value->type == BOOL) {
                emit(p, "printf(\"%%s\\n\", ");
                expr(p, s->value);
                emit(p, " ? \"true\" : \"false\");\n");
            } else {
                emit(p, s->value->type >= F32 ? "printf(\"%%g\\n\", (double)(" :
                                                "printf(\"%%lld\\n\", (long long)(");
                expr(p, s->value);
                emit(p, "));\n");
            }
            break;
        case IF_STMT:
        case WHILE_STMT:
            emit(p, "%s (", s->kind == IF_STMT ? "if" : "while");
            expr(p, s->value);
            emit(p, ") ");
            block(p, s->body);
            if (s->other) {
                emit(p, "else ");
                block(p, s->other);
            }
            break;
        case FOR_STMT: range_loop(p, s); break;
        case BLOCK: block(p, s->body); break;
        case RETURN_STMT:
        case CALL_STMT:
            if (s->kind == RETURN_STMT) emit(p, "return ");
            if (s->value) expr(p, s->value);
            emit(p, ";\n");
            break;
        case PROCEDURE: ch_error(p, s->token, "nested procedure");
        }
    }
}

void ch_lower(Parser *p) {
    emit(p, "extern int printf(const char *, ...);\n");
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
        emit(p, "%s ", ctype(sym->type));
        proc_name(p, sym);
        emit(p, "(");
        if (!sym->params) emit(p, "void");
        for (Symbol *a = sym->params; a; a = a->next_param) {
            if (a != sym->params) emit(p, ", ");
            emit(p, "%s v%d", ctype(a->type), a->id);
        }
        emit(p, ") ");
        block(p, fn->body);
    }
    if (!entry && !p->main && library) return;
    emit(p, "int main(void) {\n");
    if (entry) {
        if (entry->type != VOID_TYPE) emit(p, "return ");
        proc_name(p, entry);
        emit(p, "();\n");
    } else statements(p, p->main);
    emit(p, "return 0;\n}\n");
}

void chapel_compile_pipeline(const char *source) {
    Parser p = {.cursor = source, .line_start = source, .line = 1};
    ch_parse(&p);
    ch_lower(&p);
    cf_compile_pipeline(p.code);
    ch_destroy(&p);
}
