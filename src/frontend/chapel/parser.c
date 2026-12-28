#include "internal.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

static bool at(Parser *p, const char *s) { return !strcmp(p->token.text, s); }

static Lexeme pop(Parser *p) {
    Lexeme t = p->token;
    ch_scan(p);
    return t;
}

static bool take(Parser *p, const char *s) {
    if (!at(p, s)) return false;
    pop(p);
    return true;
}

static void expect(Parser *p, const char *s) {
    if (!take(p, s)) ch_error(p, p->token, "expected '%s', got '%s'", s, p->token.text);
}

static Lexeme identifier(Parser *p) {
    if (p->token.kind != IDENT) ch_error(p, p->token, "expected identifier");
    return pop(p);
}

static Symbol *lookup(Parser *p, Lexeme name) {
    for (Symbol *s = p->symbols; s; s = s->previous)
        if (!strcmp(s->name.text, name.text)) return s;
    ch_error(p, name, "unknown or unsupported name '%s'", name.text);
}

static Symbol *bind(Parser *p, Lexeme name, Type type, bool immutable) {
    for (Symbol *s = p->symbols; s && s->id > p->scope; s = s->previous)
        if (!strcmp(s->name.text, name.text)) ch_error(p, name, "duplicate '%s'", name.text);
    Symbol *s = ch_alloc(p, sizeof(*s));
    s->name = name;
    s->id = ++p->next_id;
    s->type = type;
    s->immutable = immutable;
    s->previous = p->symbols;
    p->symbols = s;
    return s;
}

static Type parse_type(Parser *p) {
    if (take(p, "bool")) return BOOL;
    bool real = take(p, "real");
    if (!real && !take(p, "int")) ch_error(p, p->token, "unsupported type '%s'", p->token.text);
    bool narrow = false;
    if (take(p, "(")) {
        narrow = take(p, "32");
        if (!narrow) expect(p, "64");
        expect(p, ")");
    }
    return real ? (narrow ? F32 : F64) : (narrow ? I32 : I64);
}

static void enter(Parser *p) {
    if (++p->depth > 128) ch_error(p, p->token, "nesting limit exceeded");
}

static Expr *node(Parser *p, ExprKind kind, Lexeme t, Type type, Expr *a, Expr *b) {
    Expr *e = ch_alloc(p, sizeof(*e));
    e->kind = kind;
    e->token = t;
    e->type = type;
    e->left = a;
    e->right = b;
    e->depth = 1 + (a ? a->depth : 0);
    if (b && b->depth >= e->depth) e->depth = b->depth + 1;
    if (e->depth > 128) ch_error(p, t, "expression nesting limit exceeded");
    return e;
}

static void check_value(Parser *p, Type type, Expr *e) {
    if (e->type <= VOID_TYPE || (type == BOOL) != (e->type == BOOL))
        ch_error(p, e->token, "incompatible value type");
    if (type < e->type && !(type == I32 && e->kind == LITERAL &&
        e->type == I64 && strtoll(e->token.text, NULL, 10) <= 2147483647))
        ch_error(p, e->token, "narrowing conversion requires an explicit cast");
}

static Expr *expression(Parser *p, int min);

static Expr *call(Parser *p, Symbol *s) {
    Expr *e = node(p, CALL, s->name, s->type, NULL, NULL);
    e->symbol = s;
    expect(p, "(");
    Expr **tail = &e->left;
    for (Symbol *arg = s->params; arg; arg = arg->next_param) {
        if (arg != s->params) expect(p, ",");
        *tail = expression(p, 1);
        check_value(p, arg->type, *tail);
        tail = &(*tail)->next;
    }
    expect(p, ")");
    return e;
}

static Expr *primary(Parser *p) {
    Lexeme t = p->token;
    if (take(p, "(")) {
        Expr *e = expression(p, 1);
        expect(p, ")");
        return e;
    }
    if (take(p, "-") || take(p, "+") || take(p, "!")) {
        Expr *arg = expression(p, 7);
        if (arg->type <= VOID_TYPE || (arg->type == BOOL) != (*t.text == '!'))
            ch_error(p, t, "invalid unary operand");
        return node(p, UNARY, t, arg->type, arg, NULL);
    }
    if (take(p, "true") || take(p, "false")) return node(p, LITERAL, t, BOOL, NULL, NULL);
    if (t.kind == INTEGER || t.kind == REAL) {
        pop(p);
        if (t.kind == INTEGER) {
            errno = 0;
            strtoll(t.text, NULL, 10);
            if (errno) ch_error(p, t, "integer literal out of range");
        }
        return node(p, LITERAL, t, t.kind == INTEGER ? I64 : F64, NULL, NULL);
    }
    Symbol *s = lookup(p, identifier(p));
    if (s->procedure) return call(p, s);
    Expr *e = node(p, VARIABLE, t, s->type, NULL, NULL);
    e->symbol = s;
    return e;
}

static int precedence(Parser *p) {
    if (at(p, "||")) return 1;
    if (at(p, "&&")) return 2;
    if (at(p, "==") || at(p, "!=")) return 3;
    if (at(p, "<") || at(p, ">") || at(p, "<=") || at(p, ">=")) return 4;
    if (at(p, "+") || at(p, "-")) return 5;
    if (at(p, "*") || at(p, "/") || at(p, "%")) return 6;
    return 0;
}

static Expr *expression(Parser *p, int min) {
    enter(p);
    Expr *a = primary(p);
    while (take(p, ":")) a = node(p, CAST, a->token, parse_type(p), a, NULL);
    for (int level; (level = precedence(p)) >= min;) {
        Lexeme op = pop(p);
        Expr *b = expression(p, level + 1);
        Type type = a->type > b->type ? a->type : b->type;
        if (a->type <= VOID_TYPE || b->type <= VOID_TYPE ||
            (a->type == BOOL) != (b->type == BOOL) ||
            (level < 3 && type != BOOL) || (level > 3 && type == BOOL) ||
            (*op.text == '%' && type > I64))
            ch_error(p, op, "invalid operands for '%s'", op.text);
        a = node(p, BINARY, op, level <= 4 ? BOOL : type, a, b);
    }
    p->depth--;
    return a;
}

static Stmt *statement(Parser *p);

static Stmt *body(Parser *p, bool single) {
    int scope = p->scope;
    Symbol *saved = p->symbols;
    p->scope = p->next_id;
    Stmt *head = NULL, **tail = &head;
    if (single && !at(p, "{")) head = statement(p);
    else {
        expect(p, "{");
        while (!take(p, "}")) {
            if (p->token.kind == END) ch_error(p, p->token, "missing '}'");
            *tail = statement(p);
            tail = &(*tail)->next;
        }
    }
    p->scope = scope;
    p->symbols = saved;
    return head;
}

static void declaration(Parser *p, Stmt *s) {
    bool immutable = !at(p, "var");
    pop(p);
    Lexeme name = identifier(p);
    Type type = take(p, ":") ? parse_type(p) : UNKNOWN;
    if (take(p, "=")) {
        s->value = expression(p, 1);
        if (!type) type = s->value->type;
        check_value(p, type, s->value);
    } else if (!type || immutable) ch_error(p, name, "expected initializer");
    s->symbol = bind(p, name, type, immutable);
    s->kind = DECL;
}

static void loop(Parser *p, Stmt *s) {
    s->kind = FOR_STMT;
    Lexeme index = identifier(p);
    expect(p, "in");
    s->value = expression(p, 1);
    s->inclusive = take(p, "..");
    if (!s->inclusive) expect(p, "..<");
    s->high = expression(p, 1);
    check_value(p, I64, s->value);
    check_value(p, I64, s->high);
    int scope = p->scope;
    Symbol *saved = p->symbols;
    p->scope = p->next_id;
    s->symbol = bind(p, index, I64, true);
    s->body = body(p, take(p, "do"));
    p->symbols = saved;
    p->scope = scope;
}

static Stmt *statement(Parser *p) {
    enter(p);
    Stmt *s = ch_alloc(p, sizeof(*s));
    s->token = p->token;
    if (at(p, "{")) {
        s->kind = BLOCK;
        s->body = body(p, false);
    } else if (take(p, "for") || take(p, "forall")) {
        loop(p, s);
    } else if (take(p, "if") || take(p, "while")) {
        s->kind = !strcmp(s->token.text, "if") ? IF_STMT : WHILE_STMT;
        s->value = expression(p, 1);
        check_value(p, BOOL, s->value);
        s->body = body(p, take(p, s->kind == IF_STMT ? "then" : "do"));
        if (s->kind == IF_STMT && take(p, "else")) s->other = body(p, true);
    } else {
        if (at(p, "var") || at(p, "const")) declaration(p, s);
        else if (take(p, "writeln")) {
            s->kind = OUTPUT;
            expect(p, "(");
            s->value = expression(p, 1);
            if (s->value->type <= VOID_TYPE) ch_error(p, s->token, "expected scalar");
            expect(p, ")");
        } else if (take(p, "return")) {
            if (!p->function) ch_error(p, s->token, "return outside procedure");
            s->kind = RETURN_STMT;
            if (!at(p, ";")) s->value = expression(p, 1);
            Type type = s->value ? s->value->type : VOID_TYPE;
            if (!p->function->type) p->function->type = type;
            if (type != p->function->type) {
                if (!s->value || p->function->type == VOID_TYPE)
                    ch_error(p, s->token, "inconsistent return");
                check_value(p, p->function->type, s->value);
            }
        } else {
            Symbol *sym = lookup(p, identifier(p));
            if (sym->procedure) {
                s->kind = CALL_STMT;
                s->value = call(p, sym);
            } else {
                if (sym->immutable) ch_error(p, s->token, "cannot modify '%s'", sym->name.text);
                s->kind = ASSIGN;
                s->symbol = sym;
                s->token = p->token;
                if (!take(p, "=") && !take(p, "+=") && !take(p, "-=") &&
                    !take(p, "*=") && !take(p, "/=")) ch_error(p, p->token, "expected assignment");
                s->value = expression(p, 1);
                check_value(p, sym->type, s->value);
            }
        }
        expect(p, ";");
    }
    p->depth--;
    return s;
}

static Stmt *procedure(Parser *p, bool exported) {
    Lexeme name = identifier(p);
    Symbol *fn = bind(p, name, UNKNOWN, true);
    fn->procedure = true;
    fn->exported = exported;
    p->function = fn;
    p->scope = p->next_id;
    Stmt *s = ch_alloc(p, sizeof(*s));
    s->kind = PROCEDURE;
    s->symbol = fn;
    s->token = name;
    expect(p, "(");
    Symbol **next = &fn->params;
    if (!take(p, ")")) {
        do {
            Lexeme arg = identifier(p);
            expect(p, ":");
            *next = bind(p, arg, parse_type(p), true);
            next = &(*next)->next_param;
        } while (take(p, ","));
        expect(p, ")");
    }
    if (take(p, ":")) fn->type = parse_type(p);
    s->body = body(p, false);
    if (!fn->type) fn->type = VOID_TYPE;
    p->symbols = fn;
    p->function = NULL;
    p->scope = 0;
    return s;
}

void ch_parse(Parser *p) {
    ch_scan(p);
    Stmt **fn = &p->functions, **main = &p->main;
    while (p->token.kind != END) {
        bool exported = take(p, "export");
        if (exported || at(p, "proc")) {
            expect(p, "proc");
            if (p->main) ch_error(p, p->token, "declare procedures before module statements");
            *fn = procedure(p, exported);
            fn = &(*fn)->next;
        } else {
            *main = statement(p);
            main = &(*main)->next;
        }
    }
}
