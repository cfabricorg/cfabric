#include "internal.h"
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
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

static Symbol *find_symbol(Parser *p, Lexeme name) {
    for (Symbol *s = p->symbols; s; s = s->previous)
        if (!strcmp(s->name.text, name.text)) return s;
    return NULL;
}

static Symbol *lookup(Parser *p, Lexeme name) {
    Symbol *s = find_symbol(p, name);
    if (!s) ch_error(p, name, "unknown or unsupported name '%s'", name.text);
    if (s->alias) ch_error(p, name, "type '%s' used as a value", name.text);
    return s;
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
    if (e->type == STRING || type == STRING) {
        if (e->type == STRING && type == STRING) return;
        ch_error(p, e->token, "incompatible string value");
    }
    if (e->type <= VOID_TYPE || (type == BOOL) != (e->type == BOOL))
        ch_error(p, e->token, "incompatible value type");
    if (type < e->type && !(type == I32 && e->kind == LITERAL &&
        e->type == I64 && strtoll(e->token.text, NULL, 10) >= -2147483648LL &&
        strtoll(e->token.text, NULL, 10) <= 2147483647))
        ch_error(p, e->token, "narrowing conversion requires an explicit cast");
}

static Expr *expression(Parser *p, int min);
static Expr *reference(Parser *p, Symbol *s, Lexeme t, bool lhs);

static Domain *domain_literal(Parser *p);
static Domain *named_domain(Parser *p);
static Stmt *comprehension_loop(Parser *p, Symbol *array, Expr *comp, Domain *shape);
#include "slices.inc"

static Expr *packed_input(Parser *p) {
    Lexeme name = identifier(p);
    Symbol *w = lookup(p, name);
    if (w->type != U16 || !w->immutable || (!w->pointer && !(p->function && p->function->inline_proc)))
        ch_error(p, name, "expected c_ptrConst(uint(16)) input");
    return reference(p, w, name, false);
}

static void mark_format(Parser *p, Expr *load, Symbol *format) {
    Symbol *input = load->symbol;
    if (input->conversion && strcmp(input->conversion->name.text, format->name.text))
        ch_error(p, load->token, "conflicting packed formats for one input");
    input->conversion = format;
}

/* Substitution can duplicate expressions. Reject side effects and unbounded
 * expansion. Match formals by binding, independent of caller shadowing. */
static void check_inline_value(Parser *p, Expr *e) {
    if (!e) return;
    if (++p->inline_nodes > 1000000) ch_error(p, e->token, "inline expansion limit exceeded");
    if (e->kind == CALL || e->kind == REDUCE)
        ch_error(p, e->token, "inline expressions cannot contain calls or reductions");
    check_inline_value(p, e->left);
    check_inline_value(p, e->right);
}

static Expr *substitute(Parser *p, Expr *body, Symbol *formal, Expr *actual) {
    if (!body) return NULL;
    Symbol *sym = body->symbol;
    if (body->kind == VARIABLE || body->kind == INDEX) {
        Symbol *arg = formal;
        Expr *value = actual;
        while (arg && arg != sym) {
            arg = arg->next_param;
            value = value->next;
        }
        if (!arg) ch_error(p, body->token, "unsupported inline capture");
        if (body->kind == VARIABLE) {
            Expr *copy = ch_alloc(p, sizeof(*copy));
            *copy = *value;
            copy->next = NULL;
            return copy;
        }
        sym = value->symbol;
    }
    Expr *left = substitute(p, body->left, formal, actual);
    Expr *right = substitute(p, body->right, formal, actual);
    Expr *e = node(p, body->kind, body->token, body->type, left, right);
    e->symbol = sym;
    if (e->kind == PACKED_LOAD) mark_format(p, left, sym);
    return e;
}

/* Generic calls collect compile-time arguments first. Save the source
 * positions of typed arguments until their formal types are known. */
typedef struct Actual {
    Scanner start;
    Type type;
    Expr *value;
    Symbol *array;
    struct Actual *next, *next_runtime;
} Actual;

static Symbol *specialize(Parser *p, struct Generic *generic, Actual **runtime);

static bool uses_formal(Expr *e, Symbol *params) {
    if (!e) return false;
    if (e->kind == VARIABLE)
        for (Symbol *a = params; a; a = a->next_param)
            if (e->symbol == a) return true;
    return uses_formal(e->left, params) || uses_formal(e->right, params) ||
           uses_formal(e->cond, params) || uses_formal(e->next, params);
}

static Expr *call(Parser *p, Symbol *s) {
    expect(p, "(");
    Actual *runtime = NULL;
    bool generic = s->generic != NULL;
    if (generic) s = specialize(p, s->generic, &runtime);
    if (s->param_result) {
        if (!generic) expect(p, ")");
        if (!s->param) ch_error(p, s->name, "recursive parameter procedure");
        return node(p, LITERAL, s->param->token, s->param->type, NULL, NULL);
    }
    Scanner resume = ch_position(p);
    if (s->inline_proc && !s->inline_body) ch_error(p, s->name, "recursive inline procedure");
    Expr *e = node(p, CALL, s->name, s->type, NULL, NULL);
    e->symbol = s;
    Expr **tail = &e->left;
    Symbol *actual = NULL;
    for (Symbol *arg = s->params; arg; arg = arg->next_param) {
        if (generic) ch_restore_source(p, runtime->start);
        else if (arg != s->params && !take(p, ",")) {
            if (!arg->default_value) expect(p, ",");
        }
        if (!generic && arg->default_value && at(p, ")")) {
            if (uses_formal(arg->default_value, s->params))
                ch_error(p, arg->name, "default argument cannot reference another formal");
            *tail = arg->default_value;
            tail = &(*tail)->next;
            continue;
        }
        if (arg->view) ch_error(p, arg->name, "view exports require a host descriptor");
        if (runtime && runtime->value) {
            *tail = runtime->value;
        } else if (arg->pointer) {
            Lexeme t = identifier(p);
            Symbol *a = lookup(p, t);
            if (a->view || !a->pointer || a->type != arg->type || (a->immutable && !arg->immutable))
                ch_error(p, t, "incompatible C pointer argument");
            *tail = node(p, ARRAY_ARG, t, a->type, NULL, NULL);
            (*tail)->symbol = a;
            if (take(p, "+")) {
                if (s->inline_proc) ch_error(p, t, "inline pointer arguments require a direct input");
                Expr *offset = expression(p, 1);
                check_value(p, I64, offset);
                (*tail)->left = offset;
            }
        } else if (arg->domain) {
            Lexeme t = p->token;
            Symbol *a = runtime ? runtime->array : NULL;
            if (!a) {
                a = lookup(p, identifier(p));
                if (a->domain && a->type && at(p, "[")) a = subscript(p, a, NULL);
            }
            if (!a->domain || a->domain->rank != arg->domain->rank || a->type != arg->type)
                ch_error(p, t, "expected matching rank-%s array argument", arg->domain->rank == 1 ? "one" : "two");
            if (a->immutable && !arg->immutable)
                ch_error(p, t, "cannot pass constant array to ref formal");
            /* Forwarded formals may later receive a column view. */
            if (a->borrowed) arg->strided = true;
            if (!actual) actual = a;
            conform(p, actual, a, true);
            *tail = node(p, ARRAY_ARG, t, a->type, NULL, NULL);
            (*tail)->symbol = a;
        } else if (arg->borrowed && !arg->pointer && !arg->domain) {
            Lexeme t = p->token;
            Symbol *a = lookup(p, identifier(p));
            if (a->domain || a->pointer || a->borrowed || a->type != arg->type ||
                (a->immutable && !arg->immutable))
                ch_error(p, t, "expected a matching variable for ref formal");
            *tail = node(p, VARIABLE, t, a->type, NULL, NULL);
            (*tail)->symbol = a;
        } else if (arg->type == U16) {
            *tail = packed_input(p);
        } else {
            *tail = expression(p, 1);
            check_value(p, arg->type, *tail);
            if (s->inline_proc && (*tail)->type != arg->type)
                *tail = node(p, CAST, (*tail)->token, arg->type, *tail, NULL);
        }
        if (s->inline_proc) check_inline_value(p, *tail);
        if (runtime) {
            if (!runtime->value && !runtime->array && !at(p, ",") && !at(p, ")"))
                ch_error(p, p->token, "unexpected token in argument to '%s'", s->name.text);
            runtime = runtime->next_runtime;
        }
        tail = &(*tail)->next;
    }
    if (generic) ch_restore_source(p, resume);
    else expect(p, ")");
    if (s->inline_proc) {
        Expr *value = substitute(p, s->inline_body, s->params, e->left);
        check_inline_value(p, value);
        return value;
    }
    return e;
}

/* A full axis of an exported descriptor supplies an implicit reduction
 * index. Reuse the indexed IR so SIMD and GPU matching see the same dot. */
static Expr *view_element(Parser *p, Symbol *s, Expr *e) {
    bool bracket = take(p, "[");
    if (!bracket && s->view->rank != 1) ch_error(p, e->token, "expected rank-one view operand");
    int retained = 0;
    for (int i = 0; i < s->view->rank; i++) {
        if (i) expect(p, ",");
        Expr *index;
        if (!bracket || take(p, "..")) {
            if (++retained > 1) ch_error(p, e->token, "expected one full axis in view reduction");
            Expr *extent = s->view->hi[i];
            if (!p->reduction) {
                p->reduction = ch_alloc(p, sizeof(Symbol));
                p->reduction->id = ++p->next_id;
                p->reduction->type = I64;
                p->reduction->immutable = true;
                p->view_extent = extent;
            }
            if (!p->view_extent || p->view_extent->symbol != extent->symbol)
                ch_error(p, e->token, "view reduction requires a common extent");
            index = node(p, VARIABLE, e->token, I64, NULL, NULL);
            index->symbol = p->reduction;
        } else {
            index = expression(p, 1);
            check_value(p, I64, index);
        }
        if (i) e->right = index;
        else e->left = index;
    }
    if (bracket) expect(p, "]");
    e->kind = INDEX;
    return e;
}

static Expr *string_method(Parser *p, Expr *base, Lexeme t) {
    expect(p, ".");
    if (!at(p, "find") && !at(p, "count") && !at(p, "startsWith") &&
        !at(p, "endsWith") && !at(p, "strip"))
        ch_error(p, p->token, "unsupported string method");
    Lexeme method = pop(p);
    p->str_ops |= !strcmp(method.text, "find") ? STR_FIND :
                  !strcmp(method.text, "count") ? STR_COUNT :
                  !strcmp(method.text, "strip") ? STR_STRIP :
                  !strcmp(method.text, "startsWith") ? STR_STARTS : STR_ENDS;
    expect(p, "(");
    if (!strcmp(method.text, "strip")) {
        expect(p, ")");
        return node(p, STRING_METHOD, method, STRING, base, NULL);
    }
    Expr *arg = expression(p, 1);
    check_value(p, STRING, arg);
    expect(p, ")");
    bool boolean = !strcmp(method.text, "startsWith") || !strcmp(method.text, "endsWith");
    return node(p, STRING_METHOD, method, boolean ? BOOL : I64, base, arg);
}

static Expr *reference(Parser *p, Symbol *s, Lexeme t, bool lhs) {
    if (s->type == STRING && !s->domain) {
        if (at(p, ".")) {
            Scanner dot = ch_position(p);
            pop(p);
            bool method = at(p, "find") || at(p, "count") || at(p, "startsWith") ||
                          at(p, "endsWith") || at(p, "strip");
            Expr *str = node(p, VARIABLE, t, STRING, NULL, NULL);
            str->symbol = s;
            if (method) {
                ch_restore_source(p, dot);
                return string_method(p, str, t);
            }
            if (take(p, "size")) {
                p->str_ops |= STR_LEN;
                return node(p, STRING_LENGTH, t, I64, str, NULL);
            }
            ch_error(p, p->token, "unsupported string property");
        }
        if (take(p, "[")) {
            Expr *index = expression(p, 1);
            check_value(p, I64, index);
            expect(p, "]");
            p->str_ops |= STR_INDEX;
            Expr *str = node(p, VARIABLE, t, STRING, NULL, NULL);
            str->symbol = s;
            return node(p, STRING_INDEX, t, STRING, str, index);
        }
    }
    if (s->domain && take(p, ".")) {
        if (take(p, "domain")) expect(p, ".");
        if (!take(p, "size")) {
            bool low = take(p, "low"), high = !low && take(p, "high");
            if (!low && !high) ch_error(p, p->token, "unsupported domain property");
            if (s->domain->rank != 1) ch_error(p, t, "expected a rank-one domain");
            Expr *bound = low ? s->domain->lo[0] : s->domain->hi[0];
            if (!bound) {
                Expr *node_bound = node(p, DOMAIN_BOUND, t, I64, NULL, NULL);
                node_bound->symbol = s;
                node_bound->ordinal = low ? 0 : 1;
                return node_bound;
            }
            if (!low && !s->domain->inclusive[0]) {
                Lexeme minus = {.kind = PUNCT, .text = "-", .line = t.line, .column = t.column};
                Lexeme one = {.kind = INTEGER, .text = "1", .line = t.line, .column = t.column};
                bound = node(p, BINARY, minus, I64, bound, node(p, LITERAL, one, I64, NULL, NULL));
            }
            return bound;
        }
        Expr *size = node(p, ARRAY_SIZE, t, I64, NULL, NULL);
        size->symbol = s;
        return size;
    }
    if (s->type == UNKNOWN) ch_error(p, t, "expected scalar or array");
    Expr *e = node(p, VARIABLE, t, s->type, NULL, NULL);
    e->symbol = s;
    if (s->pointer) {
        if (p->reducing && s->view) return view_element(p, s, e);
        expect(p, "[");
        e->kind = INDEX;
        e->left = expression(p, 1);
        check_value(p, I64, e->left);
        if (s->view && s->view->rank == 2) {
            expect(p, ",");
            e->right = expression(p, 1);
            check_value(p, I64, e->right);
        }
        expect(p, "]");
        return e;
    }
    if (!s->domain) return e;
    if (at(p, "[")) {
        Symbol *slice = subscript(p, s, e);
        if (!slice) {
            if (p->promotion) ch_error(p, t, "unsupported indexed operand in array promotion");
            return e;
        }
        e->symbol = s = slice;
        if (take(p, ".")) {
            if (lhs) ch_error(p, t, "cannot modify slice properties");
            if (take(p, "rank")) return ch_index_param(p, t, s->domain->rank);
            expect(p, "size");
            e->kind = ARRAY_SIZE;
            e->type = I64;
            return e;
        }
    }
    if (!p->reducing && !p->promotion && p->infer_array) p->promotion = s;
    if (p->promotion) conform(p, p->promotion, s, false);
    else if (p->reducing) {
        if (p->view_extent) ch_error(p, t, "view reduction requires a common extent");
        if (!p->reduction) p->reduction = s;
        conform(p, p->reduction, s, false);
    } else if (!s->slice || !lhs) ch_error(p, t, "expected array indices");
    return e;
}

static bool constant(Expr *e) {
    switch (e->kind) {
    case LITERAL: return e->type != STRING;
    case UNARY: case CAST: return constant(e->left);
    case BINARY: return constant(e->left) && constant(e->right);
    default: return false;
    }
}

static bool param_condition(Parser *p, Expr *test) {
    check_value(p, BOOL, test);
    if (!constant(test)) ch_error(p, test->token, "expected a param condition");
    return !strcmp(ch_eval(p, test, BOOL)->token.text, "true");
}

/* Inactive branches can reference different types and packed conversions.
 * Consume their tokens without resolving names or changing any bindings. */
static void skip_group(Parser *p) {
    enter(p);
    const char *end = at(p, "{") ? "}" : at(p, "[") ? "]" : ")";
    pop(p);
    while (!take(p, end)) {
        if (p->token.kind == END || at(p, "}") || at(p, "]") || at(p, ")"))
            ch_error(p, p->token, "expected '%s' in inactive branch", end);
        if (at(p, "{") || at(p, "[") || at(p, "(")) skip_group(p);
        else pop(p);
    }
    p->depth--;
}

static void skip_expr(Parser *p) {
    enter(p);
    Lexeme start = p->token;
    while (p->token.kind != END && !at(p, "where") && !at(p, "then") && !at(p, "else") &&
           !at(p, "do") && !at(p, ";") && !at(p, ",") && !at(p, ")") &&
           !at(p, "]") && !at(p, "{") && !at(p, "}")) {
        if (take(p, "if")) {
            skip_expr(p);
            expect(p, "then");
            skip_expr(p);
            expect(p, "else");
            skip_expr(p);
        } else if (at(p, "(") || at(p, "[")) skip_group(p);
        else pop(p);
    }
    if (p->token.text == start.text) ch_error(p, start, "expected expression in inactive branch");
    p->depth--;
}

static void skip_statement(Parser *p) {
    enter(p);
    if (at(p, "{")) skip_group(p);
    else if (take(p, "if")) {
        skip_expr(p);
        if (!at(p, "{")) expect(p, "then");
        skip_statement(p);
        if (take(p, "else")) skip_statement(p);
    } else if (take(p, "for") || take(p, "forall") || take(p, "foreach") || take(p, "while")) {
        skip_expr(p);
        if (!at(p, "{")) expect(p, "do");
        skip_statement(p);
    } else {
        while (!take(p, ";")) {
            if (p->token.kind == END || at(p, "}") || at(p, ")") || at(p, "]"))
                ch_error(p, p->token, "expected ';' in inactive branch");
            if (at(p, "{") || at(p, "(") || at(p, "[")) skip_group(p);
            else pop(p);
        }
    }
    p->depth--;
}

static Type type_expr(Parser *p) {
    if (take(p, "if")) {
        enter(p);
        bool test = param_condition(p, expression(p, 1));
        expect(p, "then");
        Type chosen = UNKNOWN;
        if (test) chosen = type_expr(p);
        else skip_expr(p);
        expect(p, "else");
        if (test) skip_expr(p);
        else chosen = type_expr(p);
        p->depth--;
        return chosen;
    }
    if (take(p, "bool")) return BOOL;
    if (at(p, "string")) { pop(p); p->strings = true; return STRING; }
    Lexeme name = identifier(p);
    bool real = !strcmp(name.text, "real"), packed = !strcmp(name.text, "uint");
    if (!real && !packed && strcmp(name.text, "int")) {
        Symbol *s = find_symbol(p, name);
        if (s && !s->alias && !s->procedure && s->type && (!s->pointer || s->view) && take(p, ".")) {
            expect(p, s->domain || s->view ? "eltType" : "type");
            return s->type;
        }
        if (!s || !s->alias) ch_error(p, name, "unsupported type '%s'", name.text);
        return s->type;
    }
    long long width = 64;
    if (take(p, "(")) {
        Expr *e = expression(p, 1);
        if (!constant(e) || (e->type != I32 && e->type != I64))
            ch_error(p, name, "type width requires an integer param");
        width = strtoll(ch_eval(p, e, I64)->token.text, NULL, 10);
        expect(p, ")");
    }
    if (packed && width == 16) return U16;
    if (packed || (width != 32 && width != 64))
        ch_error(p, name, "unsupported type '%s(%lld)'", name.text, width);
    return real ? (width == 32 ? F32 : F64) : (width == 32 ? I32 : I64);
}

/* Follow aliases before enforcing the packed-storage restriction. */
static Type parse_type(Parser *p) {
    Lexeme name = p->token;
    Type type = type_expr(p);
    if (type == U16) ch_error(p, name, "uint(16) requires read-only packed storage");
    return type;
}

static bool fold_operator(Parser *p) {
    return at(p, "+") || at(p, "*") || at(p, "max") || at(p, "min") || at(p, "&&") || at(p, "||");
}

/* The standard Types module is in scope by default. Fold predicates
 * when resolving an overload, including the element type of a view. */
static Expr *type_predicate(Parser *p) {
    Lexeme name = p->token;
    bool bits = at(p, "numBits");
    if (!bits && !at(p, "isNumericType") && !at(p, "isIntegralType") && !at(p, "isRealType") &&
        !at(p, "isIntType") && !at(p, "isUintType") && !at(p, "isBoolType")) return NULL;
    pop(p);
    expect(p, "(");
    Type t = type_expr(p);
    expect(p, ")");
    if (bits) {
        if (t == BOOL) ch_error(p, name, "numBits requires a numeric type");
        return ch_index_param(p, name, t == U16 ? 16 : t == I32 || t == F32 ? 32 : 64);
    }
    bool integer = t == I32 || t == I64;
    bool yes = !strcmp(name.text, "isNumericType") ? t != BOOL :
               !strcmp(name.text, "isIntegralType") ? integer || t == U16 :
               !strcmp(name.text, "isRealType") ? t == F32 || t == F64 :
               !strcmp(name.text, "isIntType") ? integer :
               !strcmp(name.text, "isUintType") ? t == U16 : t == BOOL;
    name.text = yes ? "true" : "false";
    return node(p, LITERAL, name, BOOL, NULL, NULL);
}

static Expr *primary(Parser *p) {
    Lexeme t = p->token;
    if (take(p, "if")) {
        Expr *test = expression(p, 1);
        check_value(p, BOOL, test);
        expect(p, "then");
        if (constant(test)) {
            bool value = param_condition(p, test);
            Expr *chosen = NULL;
            if (value) chosen = expression(p, 1);
            else skip_expr(p);
            expect(p, "else");
            if (!value) return expression(p, 1);
            skip_expr(p);
            return chosen;
        }
        Expr *a = expression(p, 1);
        expect(p, "else");
        Expr *b = expression(p, 1);
        if (a->type != b->type || a->type <= VOID_TYPE)
            ch_error(p, t, "conditional branches must share one type");
        Expr *e = node(p, TERNARY, t, a->type, a, b);
        e->cond = test;
        return e;
    }
    if (take(p, "(")) {
        Expr *e = expression(p, 1);
        if (!take(p, ",")) {
            expect(p, ")");
            return e;
        }
        Expr *head = e, **tail = &e->next;
        int count = 1;
        do {
            Expr *item = expression(p, 1);
            if (item->type <= VOID_TYPE)
                ch_error(p, item->token, "unsupported tuple element");
            *tail = item;
            tail = &item->next;
            count++;
        } while (take(p, ","));
        expect(p, ")");
        Expr *tuple = node(p, TUPLE_LITERAL, t, UNKNOWN, head, NULL);
        tuple->ordinal = count;
        return tuple;
    }
    if (take(p, "[")) {
        Scanner content = ch_position(p);
        int depth = 0;
        bool comprehension = false;
        Scanner for_token = content;
        while (p->token.kind != END) {
            if (at(p, "(") || at(p, "[") || at(p, "{")) depth++;
            else if (at(p, ")") || at(p, "}")) depth--;
            else if (at(p, "]")) {
                if (depth == 0) break;
                depth--;
            } else if (depth == 0 && at(p, "for")) {
                for_token = ch_position(p);
                pop(p);
                if (p->token.kind == IDENT) {
                    pop(p);
                    if (at(p, "in")) { comprehension = true; break; }
                }
                continue;
            }
            pop(p);
        }
        if (comprehension) {
            ch_restore_source(p, for_token);
            expect(p, "for");
            Lexeme index = identifier(p);
            expect(p, "in");
            Expr *lo = expression(p, 1);
            bool inclusive = take(p, "..");
            if (!inclusive) expect(p, "..<");
            Expr *hi = expression(p, 1);
            check_value(p, I64, lo);
            check_value(p, I64, hi);
            expect(p, "]");
            Scanner after = ch_position(p);
            int scope = p->scope;
            Symbol *saved = p->symbols;
            p->scope = p->next_id;
            Symbol *iv = bind(p, index, I64, true);
            ch_restore_source(p, content);
            Expr *body = expression(p, 1);
            p->symbols = saved;
            p->scope = scope;
            ch_restore_source(p, after);
            Expr *e = node(p, COMPREHENSION, t, body->type, body, lo);
            e->cond = hi;
            e->symbol = iv;
            e->inclusive = inclusive;
            return e;
        }
        ch_restore_source(p, content);
        Expr *head = NULL, **tail = &head;
        Type elem = UNKNOWN;
        int count = 0;
        if (!take(p, "]")) {
            do {
                Expr *item = expression(p, 1);
                if (item->type <= VOID_TYPE)
                    ch_error(p, item->token, "unsupported array literal element");
                if (elem == UNKNOWN) elem = item->type;
                else if (elem != item->type)
                    ch_error(p, item->token, "array literal elements must share one type");
                *tail = item;
                tail = &item->next;
                count++;
            } while (take(p, ","));
            expect(p, "]");
        }
        if (elem == UNKNOWN) ch_error(p, t, "expected a nonempty array literal");
        Expr *literal = node(p, ARRAY_LITERAL, t, elem, head, NULL);
        literal->ordinal = count;
        return literal;
    }
    if (fold_operator(p)) {
        Scanner start = ch_position(p);
        pop(p);
        if (take(p, "reduce")) {
            bool logical = *t.text == '&' || *t.text == '|';
            if (p->reducing || p->promotion) ch_error(p, t, "nested reduction is unsupported");
            bool comprehension = false;
            if (at(p, "[")) {
                Scanner bracket = ch_position(p);
                pop(p);
                if (p->token.kind == IDENT) {
                    Scanner after = ch_position(p);
                    pop(p);
                    comprehension = at(p, "in");
                    if (comprehension) ch_restore_source(p, after);
                }
                if (!comprehension) ch_restore_source(p, bracket);
            }
            if (comprehension) {
                Lexeme index = identifier(p);
                expect(p, "in");
                expect(p, "0");
                expect(p, "..<");
                Expr *bound = expression(p, 1);
                check_value(p, I64, bound);
                expect(p, "]");
                int scope = p->scope;
                p->scope = p->next_id;
                Symbol *iv = bind(p, index, I64, true);
                p->reducing = true;
                Expr *body = expression(p, 1);
                if ((logical ? body->type != BOOL : body->type < I32) || p->reduction)
                    ch_error(p, t, "expected scalar comprehension element");
                p->reducing = false;
                p->symbols = iv->previous;
                p->scope = scope;
                Expr *r = node(p, REDUCE, t, body->type, body, bound);
                r->symbol = iv;
                return r;
            }
            p->reducing = true;
            Expr *arg = expression(p, 11);
            p->reducing = false;
            if (arg->kind == ARRAY_LITERAL && !p->reduction && arg->left && constant(arg->left)) {
                Expr *acc = NULL;
                for (Expr *item = arg->left; item; item = item->next) {
                    if (!constant(item) || item->type != arg->left->type)
                        ch_error(p, item->token, "expected constant reduction elements");
                    if (!acc) acc = item;
                    /* AUDIT[BLACK] CHPL-03 (verified): max/min reduce [1,5,3] ignored by ch_eval -> prints 0 */
                    else acc = node(p, BINARY, t, arg->left->type, acc, item);
                }
                return ch_eval(p, acc, arg->left->type);
            }
            if (!p->reduction || (logical ? arg->type != BOOL : arg->type < I32))
                ch_error(p, t, "expected compatible array reduction");
            Expr *r = node(p, REDUCE, t, arg->type, arg, p->view_extent);
            p->view_extent = NULL;
            r->symbol = p->reduction;
            p->reduction = NULL;
            return r;
        }
        ch_restore_source(p, start);
    }
    if (take(p, "-") || take(p, "+") || take(p, "!") || take(p, "~")) {
        Expr *arg = expression(p, 11);
        if (arg->type <= VOID_TYPE || arg->type == STRING ||
            (arg->type == BOOL) != (*t.text == '!') ||
            (*t.text == '~' && arg->type > I64))
            ch_error(p, t, "invalid unary operand");
        return node(p, UNARY, t, arg->type, arg, NULL);
    }
    if (take(p, "true") || take(p, "false")) return node(p, LITERAL, t, BOOL, NULL, NULL);
    if (t.kind == STRING_LIT) {
        pop(p);
        p->strings = true;
        Expr *literal = node(p, LITERAL, t, STRING, NULL, NULL);
        if (at(p, ".")) {
            Scanner dot = ch_position(p);
            pop(p);
            bool method = at(p, "find") || at(p, "count") || at(p, "startsWith") ||
                          at(p, "endsWith") || at(p, "strip");
            if (method) {
                ch_restore_source(p, dot);
                return string_method(p, literal, t);
            }
            if (take(p, "size")) {
                p->str_ops |= STR_LEN;
                return node(p, STRING_LENGTH, t, I64, literal, NULL);
            }
            ch_error(p, p->token, "unsupported string property");
        }
        if (take(p, "[")) {
            Expr *index = expression(p, 1);
            check_value(p, I64, index);
            expect(p, "]");
            p->str_ops |= STR_INDEX;
            return node(p, STRING_INDEX, t, STRING, literal, index);
        }
        return literal;
    }
    if (t.kind == INTEGER || t.kind == REAL) {
        pop(p);
        if (t.kind == INTEGER) {
            errno = 0;
            strtoll(t.text, NULL, 10);
            if (errno) ch_error(p, t, "integer literal out of range");
        }
        return node(p, LITERAL, t, t.kind == INTEGER ? I64 : F64, NULL, NULL);
    }
    if ((p->math && (take(p, "sqrt") || take(p, "exp") || take(p, "sin") || take(p, "cos") ||
                     take(p, "tan") || take(p, "log") || take(p, "log2") || take(p, "log10") ||
                     take(p, "atan2") || take(p, "pow"))) ||
        take(p, "abs") || take(p, "floor") || take(p, "ceil") || take(p, "round") || take(p, "trunc")) {
        expect(p, "(");
        Expr *x = expression(p, 1);
        Expr *y = NULL;
        if (!strcmp(t.text, "pow") || !strcmp(t.text, "atan2")) {
            expect(p, ",");
            y = expression(p, 1);
        }
        expect(p, ")");
        bool absolute = !strcmp(t.text, "abs");
        if (absolute ? (x->type < I32 || x->type > F64) : (x->type != F32 && x->type != F64))
            ch_error(p, t, "expected numeric argument");
        if (y && y->type != x->type) ch_error(p, t, "expected matching real arguments");
        p->math_used = true;
        return node(p, MATH_CALL, t, x->type, x, y);
    }
    if (take(p, "max") || take(p, "min")) {
        expect(p, "(");
        Expr *a = expression(p, 1);
        expect(p, ",");
        Expr *b = expression(p, 1);
        expect(p, ")");
        if (a->type < I32 || a->type != b->type)
            ch_error(p, t, "expected matching numeric operands");
        bool maximum = !strcmp(t.text, "max");
        /* AUDIT[BLACK] CHPL-02 (source): STRING==8 passes <I32 check -> OOB write p->max_used[8] */
        (maximum ? p->max_used : p->min_used)[a->type] = true;
        return node(p, maximum ? MAXIMUM : MINIMUM, t, a->type, a, b);
    }
    /* Type equality is a param expression. Resolve it while the
     * definition's type arguments and inferred formals are in scope. */
    Symbol *type_name = find_symbol(p, t);
    if (!type_name) {
        Expr *predicate = type_predicate(p);
        if (predicate) return predicate;
    }
    Type lhs = UNKNOWN;
    if ((type_name && type_name->alias) || at(p, "int") || at(p, "real") ||
        at(p, "bool") || at(p, "uint")) lhs = type_expr(p);
    else if (type_name && !type_name->procedure && (!type_name->pointer || type_name->view)) {
        Scanner saved = ch_position(p);
        pop(p);
        Domain *d = type_name->domain ? type_name->domain : type_name->view;
        if (take(p, ".")) {
            if (d && take(p, "rank")) return ch_index_param(p, t, d->rank);
            if (type_name->type && take(p, d ? "eltType" : "type")) lhs = type_name->type;
        }
        if (!lhs) ch_restore_source(p, saved);
    }
    if (lhs) {
        bool equal = take(p, "==");
        if (!equal && !take(p, "!=")) ch_error(p, t, "type '%s' used as a value", t.text);
        Type rhs = type_expr(p);
        t.text = (lhs == rhs) == equal ? "true" : "false";
        return node(p, LITERAL, t, BOOL, NULL, NULL);
    }
    Symbol *s = lookup(p, identifier(p));
    if (s->is_tuple) {
        expect(p, "(");
        Expr *index = expression(p, 1);
        if (!constant(index) || (index->type != I32 && index->type != I64))
            ch_error(p, index->token, "tuple index must be an integer param");
        long long at_index = strtoll(ch_eval(p, index, I64)->token.text, NULL, 10);
        expect(p, ")");
        Symbol *elem = s->tuple_elements;
        for (long long k = 0; elem && k < at_index; k++) elem = elem->tuple_next;
        if (!elem) ch_error(p, t, "tuple index out of bounds");
        Expr *result = node(p, VARIABLE, t, elem->type, NULL, NULL);
        result->symbol = elem;
        return result;
    }
    if (s->intrinsic) {
        expect(p, "(");
        Expr *load = packed_input(p);
        expect(p, ")");
        mark_format(p, load, s);
        Expr *value = node(p, PACKED_LOAD, t, F32, load, NULL);
        value->symbol = s;
        return value;
    }
    if (s->param && !s->procedure)
        return node(p, LITERAL, s->param->token, s->type, NULL, NULL);
    if (s->type == U16)
        ch_error(p, t, "uint(16) storage requires a packed conversion");
    if (s->procedure) {
        if (!s->inline_proc && !s->param_result && (p->promotion || p->reducing))
            ch_error(p, t, "unsupported procedure call in promoted expression");
        return call(p, s);
    }
    return reference(p, s, t, false);
}

static int precedence(Parser *p) {
    if (at(p, "||")) return 1;
    if (at(p, "&&")) return 2;
    if (at(p, "==") || at(p, "!=")) return 3;
    if (at(p, "<") || at(p, ">") || at(p, "<=") || at(p, ">=")) return 4;
    if (at(p, "|")) return 5;
    if (at(p, "^")) return 6;
    if (at(p, "&")) return 7;
    if (at(p, "<<") || at(p, ">>")) return 8;
    if (at(p, "+") || at(p, "-")) return 9;
    if (at(p, "*") || at(p, "/") || at(p, "%")) return 10;
    if (at(p, "**")) return 11;
    return 0;
}

static Expr *expression(Parser *p, int min) {
    enter(p);
    Expr *a = primary(p);
    while (a->type == STRING && at(p, ".")) {
        Scanner dot = ch_position(p);
        pop(p);
        bool method = at(p, "find") || at(p, "count") || at(p, "startsWith") ||
                      at(p, "endsWith") || at(p, "strip");
        if (method) {
            ch_restore_source(p, dot);
            a = string_method(p, a, a->token);
        } else if (take(p, "size")) {
            if (a->kind == STRING_INDEX) {
                /* Indexing yields a single-character string. */
                Lexeme one = {.kind = INTEGER, .text = "1", .line = a->token.line,
                              .column = a->token.column};
                a = node(p, LITERAL, one, I64, NULL, NULL);
            } else {
                p->str_ops |= STR_LEN;
                a = node(p, STRING_LENGTH, a->token, I64, a, NULL);
            }
        } else ch_error(p, p->token, "unsupported string property");
    }
    while (take(p, ":")) {
        Lexeme colon = p->token;
        Type target = parse_type(p);
        if (a->type == STRING && target >= I32 && target <= F64) p->str_ops |= STR_FROMSTR;
        if (target == STRING && a->type >= I32 && a->type <= F64) p->str_ops |= STR_TOSTR;
        if (a->type == BOOL && target == STRING) ch_error(p, colon, "unsupported bool to string cast");
        if (a->type == STRING && target == BOOL) ch_error(p, colon, "unsupported string to bool cast");
        a = node(p, CAST, a->token, target, a, NULL);
    }
    for (int level; (level = precedence(p)) >= min;) {
        Lexeme op = pop(p);
        if (!strcmp(op.text, "**")) p->pow_used = true;
        Expr *b = expression(p, !strcmp(op.text, "**") ? level : level + 1);
        if (a->type == STRING || b->type == STRING) {
            bool concat = !strcmp(op.text, "+");
            bool equal = !strcmp(op.text, "==") || !strcmp(op.text, "!=") ||
                         !strcmp(op.text, "<") || !strcmp(op.text, ">") ||
                         !strcmp(op.text, "<=") || !strcmp(op.text, ">=");
            if (a->type != STRING || b->type != STRING || (!concat && !equal))
                ch_error(p, op, "invalid operands for '%s'", op.text);
            p->str_ops |= concat ? STR_CAT : STR_CMP;
            a = node(p, BINARY, op, concat ? STRING : BOOL, a, b);
            continue;
        }
        Type type = a->type > b->type ? a->type : b->type;
        bool logical = !strcmp(op.text, "&&") || !strcmp(op.text, "||");
        bool bitwise = !strcmp(op.text, "&") || !strcmp(op.text, "|") || !strcmp(op.text, "^");
        bool bitlogical = !strcmp(op.text, "&") || !strcmp(op.text, "|");
        bool shift = !strcmp(op.text, "<<") || !strcmp(op.text, ">>");
        if (a->type <= VOID_TYPE || b->type <= VOID_TYPE ||
            a->type == STRING || b->type == STRING ||
            (a->type == BOOL) != (b->type == BOOL) ||
            (logical && type != BOOL) ||
            (level > 4 && type == BOOL && !(bitlogical && level >= 5 && level <= 7)) ||
            (level == 4 && type == BOOL) ||
            ((bitwise || shift || !strcmp(op.text, "%")) && type > I64))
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
            while (*tail) tail = &(*tail)->next;
        }
    }
    p->scope = scope;
    p->symbols = saved;
    return head;
}

static Domain *domain_literal(Parser *p) {
    Domain *d = ch_alloc(p, sizeof(*d));
    d->id = ++p->next_id;
    do {
        int axis = d->rank++;
        if (axis >= MAX_RANK) ch_error(p, p->token, "unsupported domain rank");
        d->lo[axis] = expression(p, 1);
        d->inclusive[axis] = take(p, "..");
        if (!d->inclusive[axis]) expect(p, "..<");
        d->hi[axis] = expression(p, 1);
        check_value(p, I64, d->lo[axis]);
        check_value(p, I64, d->hi[axis]);
    } while (take(p, ","));
    p->arrays = true;
    return d;
}

static Domain *named_domain(Parser *p) {
    if (p->token.kind != IDENT) return NULL;
    for (Symbol *s = p->symbols; s; s = s->previous) {
        if (!at(p, s->name.text)) continue;
        if (s->type != UNKNOWN || !s->domain) return NULL;
        /* `D.low` and friends are range bounds, not a bare domain. */
        Scanner saved = ch_position(p);
        pop(p);
        if (at(p, ".")) { ch_restore_source(p, saved); return NULL; }
        return s->domain;
    }
    return NULL;
}

static const char *setting(Parser *p, Lexeme name) {
    const char *value = NULL;
    for (int i = 0; i < p->options->count; i++) {
        const char *arg = p->options->settings[i];
        if (p->module) {
            size_t prefix = strlen(p->module->name);
            if (!strncmp(arg, p->module->name, prefix) && arg[prefix] == '.') arg += prefix + 1;
        }
        size_t n = strcspn(arg, "=");
        if (strlen(name.text) != n || strncmp(name.text, arg, n)) continue;
        if (p->configured[i] || value) ch_error(p, name, "duplicate setting for '%s'", name.text);
        p->configured[i] = true;
        value = arg[n] ? arg + n + 1 : "true";
    }
    return value;
}

static void type_alias(Parser *p, bool config) {
    Lexeme name = identifier(p);
    expect(p, "=");
    Type type = type_expr(p);
    const char *override = config ? setting(p, name) : NULL;
    if (override) {
        Scanner saved = ch_switch_source(p, override);
        type = type_expr(p);
        if (p->token.kind != END) ch_error(p, name, "invalid type setting for '%s'", name.text);
        ch_restore_source(p, saved);
    }
    expect(p, ";");
    bind(p, name, type, true)->alias = true;
}

static const char *scan_prefix(Parser *p) {
    if (!fold_operator(p)) return NULL;
    Scanner saved = ch_position(p);
    Lexeme op = pop(p);
    if (take(p, "scan")) return op.text;
    ch_restore_source(p, saved);
    return NULL;
}

static void declaration(Parser *p, Stmt *s, bool config) {
    bool immutable = !at(p, "var");
    bool param = at(p, "param");
    pop(p);
    Lexeme name = identifier(p);
    const char *override = config ? setting(p, name) : NULL;
    typedef struct Name { Lexeme token; struct Name *next; } Name;
    Name *first = NULL, **next = &first;
    while (take(p, ",")) {
        *next = ch_alloc(p, sizeof(Name));
        (*next)->token = identifier(p);
        next = &(*next)->next;
    }
    Type type = UNKNOWN;
    Domain *shape = NULL;
    if (take(p, ":")) {
        if (take(p, "[")) {
            shape = named_domain(p);
            if (!shape) shape = s->domain = domain_literal(p);
            expect(p, "]");
        }
        type = parse_type(p);
    }
    Symbol *operand = NULL;
    const char *scan = NULL;
    if (take(p, "=")) {
        if (p->gpu_module && take(p, "createSharedArray")) {
            if (first || param || type || !p->forall_scope)
                ch_error(p, name, "expected a GPU loop shared array declaration");
            expect(p, "(");
            Type elem = parse_type(p);
            if (elem < I32) ch_error(p, name, "expected numeric shared elements");
            expect(p, ",");
            Expr *n = expression(p, 1);
            if (!constant(n) || (n->type != I32 && n->type != I64))
                ch_error(p, n->token, "shared array size must be an integer param");
            long long count = strtoll(ch_eval(p, n, I64)->token.text, NULL, 10);
            int bytes = elem == I32 || elem == F32 ? 4 : 8;
            if (count < 1 || count > 16384 / bytes) ch_error(p, name, "expected 1..16384 shared bytes");
            expect(p, ")");
            s->kind = SHARED_ARRAY;
            s->symbol = bind(p, name, elem, false);
            s->symbol->pointer = s->symbol->shared = true;
            s->value = ch_index_param(p, name, bytes * count);
            return;
        }
        if (first) ch_error(p, name, "expected a single initialized declaration");
        if (!type && take(p, "{")) {
            if (!immutable || first) ch_error(p, name, "only single constant domains are supported");
            shape = s->domain = domain_literal(p);
            expect(p, "}");
        } else {
            p->infer_array = !param && (!type || shape);
            if (p->infer_array) scan = scan_prefix(p);
            s->value = expression(p, 1);
            p->infer_array = false;
            operand = p->promotion;
            p->promotion = NULL;
            if (operand && !shape) shape = operand->domain;
            if (scan && (!operand || shape->rank != 1 ||
                ((*scan == '&' || *scan == '|') != (s->value->type == BOOL))))
                ch_error(p, name, "expected rank-one scan operand");
            if (override) {
                Scanner saved = ch_switch_source(p, override);
                s->value = expression(p, 1);
                if (p->token.kind != END) ch_error(p, name, "invalid setting for '%s'", name.text);
                ch_restore_source(p, saved);
            }
            if (!type) type = s->value->type;
            if (!shape && s->value->kind == ARRAY_LITERAL) {
                shape = ch_alloc(p, sizeof(*shape));
                shape->id = ++p->next_id;
                shape->rank = 1;
                shape->lo[0] = ch_index_param(p, name, 0);
                shape->hi[0] = ch_index_param(p, name, s->value->ordinal - 1);
                shape->inclusive[0] = true;
                s->domain = shape;
                p->arrays = true;
            }
            if (param) {
                if (!constant(s->value)) ch_error(p, name, "expected scalar param expression");
                s->value = ch_eval(p, s->value, s->value->type);
            }
            check_value(p, type, s->value);
        }
    } else if (!type || immutable) ch_error(p, name, "expected initializer");
    if (first && !shape) ch_error(p, name, "multiple declarations require an array type");
    s->symbol = bind(p, name, type, immutable);
    s->symbol->domain = shape;
    if (param) {
        if (shape) ch_error(p, name, "expected scalar param expression");
        if (s->value->type != type) s->value = ch_eval(p, s->value, type);
        s->symbol->param = s->value;
    }
    s->kind = DECL;
    if (shape && s->value) {
        Stmt **tail = &s->next;
        if (s->value->kind == COMPREHENSION) {
            if (operand || scan || first) ch_error(p, name, "unsupported comprehension initializer");
            if (!type) type = s->value->left->type;
            *tail = comprehension_loop(p, s->symbol, s->value, shape);
            tail = &(*tail)->next;
            s->value = NULL;
        } else {
            if (operand && shape != operand->domain) {
                if (shape->rank != operand->domain->rank) ch_error(p, name, "array initializer rank mismatch");
                *tail = ch_alloc(p, sizeof(Stmt));
                **tail = (Stmt){.kind=CHECK_SHAPE, .symbol=s->symbol, .domain=operand->domain};
                tail = &(*tail)->next;
            }
            *tail = ch_alloc(p, sizeof(Stmt));
            **tail = (Stmt){.kind=ASSIGN, .symbol=s->symbol, .value=s->value, .scan=scan, .token=name};
            (*tail)->token.text = "=";
            s->value = NULL;
        }
    }
    Symbol *last = s->symbol;
    for (Name *a = first; a; a = a->next) {
        last->next_array = bind(p, a->token, type, immutable);
        last = last->next_array;
        last->domain = shape;
    }
}

/* A selected branch or unrolled iteration can expose its statements to
 * grid matching. Retain the block when arrays need scope-exit cleanup. */
static Stmt *scoped_statements(Parser *p, Stmt *head) {
    for (Stmt *d = head; d; d = d->next) {
        if (d->kind == DECL && d->symbol->domain) {
            Stmt *block = ch_alloc(p, sizeof(*block));
            block->kind = BLOCK;
            block->body = head;
            block->token = d->token;
            return block;
        }
    }
    return head;
}

static long long param_integer(Parser *p) {
    Expr *e = expression(p, 1);
    if (!constant(e) || (e->type != I32 && e->type != I64))
        ch_error(p, e->token, "for param requires integer parameter bounds and stride");
    return strtoll(ch_eval(p, e, I64)->token.text, NULL, 10);
}

static Stmt *param_loop(Parser *p) {
    Lexeme name = identifier(p);
    expect(p, "in");
    long long lo = param_integer(p);
    bool inclusive = take(p, "..");
    if (!inclusive) expect(p, "..<");
    long long hi = param_integer(p);
    long long step = take(p, "by") ? param_integer(p) : 1;
    if (!step) ch_error(p, name, "for param stride cannot be zero");
    bool single = take(p, "do");
    if (!single && !at(p, "{")) ch_error(p, p->token, "expected 'do' or '{'");
    if (lo > hi || (!inclusive && lo == hi)) {
        skip_statement(p);
        return NULL;
    }

    /* Use the distance to the final iteration, even for ranges that span
     * the entire signed type. Never advance the index past the last one. */
    if (!inclusive) hi--;
    unsigned long long span = (unsigned long long)hi - (unsigned long long)lo;
    unsigned long long stride = step < 0 ? 0ULL - (unsigned long long)step : (unsigned long long)step;
    unsigned long long last = span / stride;
    if (last >= 4096 || p->unrolled_iterations + last >= 16384)
        ch_error(p, name, "for param expansion limit exceeded");
    p->unrolled_iterations += (unsigned)last + 1;

    Scanner start = ch_position(p);
    Symbol *saved = p->symbols;
    int scope = p->scope;
    Stmt *head = NULL, **tail = &head;
    long long index = step < 0 ? hi : lo;
    for (unsigned i = 0; ; i++) {
        ch_restore_source(p, start);
        p->scope = p->next_id;
        Symbol *iv = bind(p, name, I64, true);
        iv->param = ch_index_param(p, name, index);
        *tail = scoped_statements(p, body(p, single));
        while (*tail) tail = &(*tail)->next;
        p->symbols = saved;
        p->scope = scope;
        if (i == last) break;
        index += step;
    }
    return head;
}

static const char *reduce_intent(Parser *p, Symbol *variable) {
    for (Intent *i = p->intents; i; i = i->next)
        if (i->variable == variable) return i->op;
    return NULL;
}

static void loop_intents(Parser *p) {
    expect(p, "(");
    do {
        if (!fold_operator(p)) ch_error(p, p->token, "expected reduction operator");
        Lexeme op = pop(p);
        expect(p, "reduce");
        Symbol *variable = lookup(p, identifier(p));
        bool logical = *op.text == '&' || *op.text == '|';
        if (variable->immutable || variable->domain || variable->pointer || variable->element_of ||
            logical != (variable->type == BOOL) || reduce_intent(p, variable))
            ch_error(p, variable->name, "expected unique mutable scalar reduction variable");
        Intent *intent = ch_alloc(p, sizeof(*intent));
        *intent = (Intent){variable, op.text, p->intents};
        p->intents = intent;
    } while (take(p, ","));
    expect(p, ")");
}

#include "iterators.inc"

static void loop(Parser *p, Stmt *s) {
    s->kind = FOR_STMT;
    enum { MAX_ZIP = 16 };
    bool tuple = take(p, "(");
    Lexeme names[MAX_ZIP];
    Symbol *inputs[MAX_ZIP] = {0};
    int count = 0;
    do {
        if (count == MAX_ZIP) ch_error(p, p->token, "too many zip components");
        names[count++] = identifier(p);
    } while (tuple && take(p, ","));
    if (tuple) expect(p, ")");
    expect(p, "in");
    Symbol *iterator = find_symbol(p, p->token);
    Stmt *yield = NULL;
    if (iterator && (iterator->serial || iterator->standalone)) {
        if (tuple) ch_error(p, names[0], "expected scalar iterator index");
        yield = iterator_range(p, s, iterator);
    } else if (take(p, "zip")) {
        expect(p, "(");
        Symbol **components = ch_alloc(p, count * sizeof(Symbol *));
        Domain *synthetic = NULL, *previous = NULL;
        Symbol *reference = NULL;
        for (int i = 0; i < count; i++) {
            if (i) expect(p, ",");
            Symbol *known = p->token.kind == IDENT ? find_symbol(p, p->token) : NULL;
            Symbol *a = NULL;
            if (known && known->domain && !known->procedure) {
                a = lookup(p, identifier(p));
                if (a->type && at(p, "[")) a = subscript(p, a, NULL);
                if (!a->type && a->domain->rank != 1)
                    ch_error(p, a->name, "zip requires scalar indices");
                if (!a->domain->synthetic) {
                    if (reference) conform(p, reference, a, false);
                    else reference = a;
                }
            } else {
                /* Ranges inside zip become synthetic domains with a
                 * synthetic symbol so the existing element lowering works. */
                Domain *d = ch_alloc(p, sizeof(*d));
                d->id = ++p->next_id;
                d->rank = 1;
                d->synthetic = true;
                d->lo[0] = expression(p, 1);
                d->inclusive[0] = take(p, "..");
                if (!d->inclusive[0]) expect(p, "..<");
                d->hi[0] = expression(p, 1);
                check_value(p, I64, d->lo[0]);
                check_value(p, I64, d->hi[0]);
                p->arrays = true;
                if (previous) previous->next = d;
                else synthetic = d;
                previous = d;
                a = ch_alloc(p, sizeof(*a));
                a->domain = d;
            }
            components[i] = inputs[i] = a;
        }
        expect(p, ")");
        s->domain = inputs[0]->domain;
        s->zip_domains = synthetic;
        s->zip_components = components;
        s->zip_count = count;
    } else if (p->token.kind == STRING_LIT) {
        Lexeme literal = pop(p);
        p->strings = true;
        s->chars = true;
        s->value = node(p, LITERAL, literal, STRING, NULL, NULL);
    } else if (find_symbol(p, p->token) && find_symbol(p, p->token)->type == STRING &&
               !find_symbol(p, p->token)->procedure) {
        Symbol *str = lookup(p, identifier(p));
        s->chars = true;
        s->value = node(p, VARIABLE, s->token, STRING, NULL, NULL);
        s->value->symbol = str;
    } else if (take(p, "{")) {
        s->domain = domain_literal(p);
        expect(p, "}");
        Stmt *decl = ch_alloc(p, sizeof(*decl));
        decl->kind = DECL;
        decl->symbol = ch_alloc(p, sizeof(Symbol));
        decl->symbol->domain = decl->domain = s->domain;
        before_statement(p, decl);
    } else {
        s->domain = named_domain(p);
        Symbol *a = find_symbol(p, p->token);
        if (!s->domain && a && a->domain && a->type) {
            Scanner start = ch_position(p);
            pop(p);
            /* A subscript may instead start a scalar range bound.
             * Look ahead without binding or evaluating its selectors. */
            if (at(p, "[")) skip_group(p);
            bool domain = take(p, ".") && take(p, "domain");
            bool elements = at(p, "do") || at(p, "{") || at(p, "with");
            ch_restore_source(p, start);
            if (elements) {
                pop(p);
                if (at(p, "[")) a = subscript(p, a, NULL);
                s->domain = a->domain;
                if (domain) {
                    expect(p, ".");
                    expect(p, "domain");
                } else {
                    if (tuple) ch_error(p, a->name, "expected scalar array element");
                    inputs[0] = a;
                }
            }
        }
    }
    if (!s->domain && !s->value) {
        if (tuple) ch_error(p, names[0], "expected rectangular domain");
        s->value = expression(p, 1);
        s->inclusive = take(p, "..");
        if (!s->inclusive) expect(p, "..<");
        if (take(p, "#")) s->count = expression(p, 1);
        else {
            s->high = expression(p, 1);
            if (take(p, "#")) s->count = expression(p, 1);
        }
        if (take(p, "by")) s->step = expression(p, 1);
        check_value(p, I64, s->value);
        if (s->high) check_value(p, I64, s->high);
        if (s->count) check_value(p, I64, s->count);
        if (s->step) check_value(p, I64, s->step);
    } else if (s->domain && !inputs[0] && s->domain->rank != count)
        ch_error(p, names[0], "domain rank mismatch");
    int scope = p->scope, capture = p->forall_scope;
    Symbol *saved = p->symbols;
    p->scope = p->next_id;
    Intent *saved_intents = p->intents;
    if (strcmp(s->token.text, "for")) {
        p->intents = NULL;
        p->forall_scope = p->next_id;
    }
    if (take(p, "with")) {
        if (strcmp(s->token.text, "forall")) ch_error(p, s->token, "reduce intents require forall");
        loop_intents(p);
    }
    for (int i = 0; i < count; i++) {
        Symbol *a = inputs[i];
        Symbol *iv = s->chars ? bind(p, names[i], STRING, true)
                              : bind(p, names[i], a && a->type ? a->type : I64, !a || !a->type || a->immutable);
        if (yield) yield->symbol = iv;
        else if (!i) s->symbol = iv;
        if (a) {
            iv->element_of = a;
            iv->ordinal = s->symbol->id;
        } else {
            iv->iteration = s->domain;
            iv->axis = i;
            s->indices[i] = iv;
        }
    }
    bool saved_parallel = p->loop_parallel;
    int saved_depth = p->loop_depth;
    p->loop_parallel = strcmp(s->token.text, "for") != 0;
    p->loop_depth = p->loop_parallel ? 1 : p->loop_depth + 1;
    s->body = body(p, take(p, "do"));
    p->loop_depth = saved_depth;
    p->loop_parallel = saved_parallel;
    if (yield) { yield->next = s->body; s->body = yield; }
    p->symbols = saved;
    p->scope = scope;
    p->forall_scope = capture;
    p->intents = saved_intents;
}

static Stmt *parse_statement(Parser *p);
static bool array_operand(Expr *e);

/* Lower an array comprehension as a domain loop storing each element. */
static Stmt *comprehension_loop(Parser *p, Symbol *array, Expr *comp, Domain *shape) {
    if (shape->rank != 1) ch_error(p, comp->token, "comprehension requires a rank-one domain");
    Symbol *iv = comp->symbol;
    iv->iteration = shape;
    iv->axis = 0;
    Stmt *loop = ch_alloc(p, sizeof(*loop));
    loop->kind = FOR_STMT;
    loop->domain = shape;
    loop->indices[0] = loop->symbol = iv;
    loop->token = comp->token;
    Stmt *store = ch_alloc(p, sizeof(*store));
    store->kind = ASSIGN;
    store->symbol = array;
    store->token = (Lexeme){.kind = PUNCT, .text = "="};
    Expr *idx = node(p, VARIABLE, comp->token, I64, NULL, NULL);
    idx->symbol = iv;
    Expr *target = node(p, INDEX, comp->token, array->type, idx, NULL);
    target->symbol = array;
    store->target = target;
    store->value = comp->left;
    loop->body = store;
    return loop;
}

/* Whole arrays are printable in writeln/write argument lists. */
static Expr *output_value(Parser *p) {
    if (p->token.kind == IDENT) {
        Symbol *s = find_symbol(p, p->token);
        if (s && s->domain && s->type && !s->procedure) {
            Scanner saved = ch_position(p);
            Lexeme t = pop(p);
            if (at(p, ")") || at(p, ",")) {
                Expr *e = node(p, VARIABLE, t, s->type, NULL, NULL);
                e->symbol = s;
                return e;
            }
            ch_restore_source(p, saved);
        }
    }
    return expression(p, 1);
}

/* Scalar var/const declarations, including `var a = 1, b = 2;` and
 * `var a, b: int = 0;`. Arrays and params stay with declaration(). */
static bool scalar_declaration(Parser *p, Stmt *s) {
    if (p->token.kind != IDENT) return false;
    Scanner saved = ch_position(p);
    bool immutable = !at(p, "var");
    if (at(p, "param")) return false;
    pop(p);
    typedef struct Item { Lexeme name; Expr *value; struct Item *next; } Item;
    Item *head = NULL, **tail = &head;
    Type shared = UNKNOWN;
    Expr *shared_value = NULL;
    Lexeme name = identifier(p);
    if (take(p, "=")) {
        if (at(p, "{") || at(p, "createSharedArray")) {
            ch_restore_source(p, saved);
            return false;
        }
        if (fold_operator(p)) {
            Scanner op = ch_position(p);
            pop(p);
            bool scan = at(p, "scan");
            p->cursor = op.cursor; p->line_start = op.line_start; p->line = op.line;
            p->token = op.token;
            if (scan) { ch_restore_source(p, saved); return false; }
        }
        bool saved_infer = p->infer_array;
        p->infer_array = true;
        Expr *value = expression(p, 1);
        p->infer_array = saved_infer;
        if (value->kind == COMPREHENSION && !at(p, ",") && !p->promotion && !array_operand(value)) {
            Type elem_type = value->left->type;
            if (elem_type <= VOID_TYPE)
                ch_error(p, value->token, "unsupported comprehension element");
            Domain *shape = ch_alloc(p, sizeof(*shape));
            shape->id = ++p->next_id;
            shape->rank = 1;
            shape->lo[0] = value->right;
            shape->hi[0] = value->cond;
            shape->inclusive[0] = value->inclusive;
            p->arrays = true;
            Symbol *array = bind(p, name, elem_type, immutable);
            array->domain = shape;
            s->kind = DECL;
            s->symbol = array;
            s->domain = shape;
            s->token = name;
            s->next = comprehension_loop(p, array, value, shape);
            return true;
        }
        if (value->kind == TUPLE_LITERAL && !p->promotion && !array_operand(value) && !at(p, ",")) {
            for (Expr *item = value->left; item; item = item->next)
                if (item->type <= VOID_TYPE)
                    ch_error(p, item->token, "unsupported tuple element");
            Symbol *tuple = bind(p, name, UNKNOWN, immutable);
            tuple->is_tuple = true;
            Symbol **elink = &tuple->tuple_elements;
            Stmt *prev = NULL;
            int index = 0;
            for (Expr *item = value->left; item; item = item->next, index++) {
                char buf[96];
                snprintf(buf, sizeof(buf), "%s$%d", name.text, index);
                char *text = ch_alloc(p, strlen(buf) + 1);
                if (!text) ch_error(p, name, "out of memory");
                strcpy(text, buf);
                Lexeme ename = {.kind = IDENT, .text = text, .line = name.line, .column = name.column};
                Symbol *elem = bind(p, ename, item->type, immutable);
                *elink = elem;
                elink = &elem->tuple_next;
                Stmt *d = prev ? ch_alloc(p, sizeof(*d)) : s;
                if (prev) prev->next = d;
                d->kind = DECL;
                d->symbol = elem;
                d->value = item;
                d->token = name;
                prev = d;
            }
            return true;
        }
        if (!at(p, ",") || value->kind == ARRAY_LITERAL || p->promotion || array_operand(value)) {
            p->promotion = NULL;
            ch_restore_source(p, saved);
            return false;
        }
        Item *it = ch_alloc(p, sizeof(*it));
        it->name = name;
        it->value = value;
        *tail = it;
        tail = &it->next;
        while (take(p, ",")) {
            Lexeme n = identifier(p);
            expect(p, "=");
            Expr *v = expression(p, 1);
            Item *j = ch_alloc(p, sizeof(*j));
            j->name = n;
            j->value = v;
            *tail = j;
            tail = &j->next;
        }
    } else {
        if (!at(p, ",")) { ch_restore_source(p, saved); return false; }
        Item *it = ch_alloc(p, sizeof(*it));
        it->name = name;
        *tail = it;
        tail = &it->next;
        while (take(p, ",")) {
            Item *j = ch_alloc(p, sizeof(*j));
            j->name = identifier(p);
            *tail = j;
            tail = &j->next;
        }
        if (!take(p, ":") || at(p, "[")) { ch_restore_source(p, saved); return false; }
        shared = parse_type(p);
        if (take(p, "=")) shared_value = expression(p, 1);
    }
    Stmt *prev = NULL;
    for (Item *it = head; it; it = it->next) {
        Expr *value = it->value ? it->value : shared_value;
        Type type = shared;
        if (!type) {
            if (!value || value->type <= VOID_TYPE)
                ch_error(p, it->name, "expected an initializer or type");
            type = value->type;
        }
        if (immutable && !value) ch_error(p, it->name, "expected initializer");
        if (value) check_value(p, type, value);
        Stmt *d = prev ? ch_alloc(p, sizeof(*d)) : s;
        if (prev) prev->next = d;
        d->kind = DECL;
        d->symbol = bind(p, it->name, type, immutable);
        d->value = value;
        d->token = it->name;
        prev = d;
    }
    return true;
}

static Stmt *statement(Parser *p) {
    Stmt *saved = p->prelude;
    p->prelude = NULL;
    Stmt *s = ref_declaration(p) ? NULL : parse_statement(p);
    before_statement(p, s);
    s = p->prelude;
    p->prelude = saved;
    return s;
}

static bool array_operand(Expr *e) {
    return e && ((e->kind == VARIABLE && e->symbol->domain) || array_operand(e->left) || array_operand(e->right));
}

/* Destructure a location reduction without constructing an array of tuples. */
/* Location reductions and tuple destructuring share `(a, b) = ...`. */
/* AUDIT[RED] CHPL-10 (source): tuple decl/assign silently drops excess RHS elements */
static bool location_decl(Parser *p, Stmt *s) {
    if (!at(p, "var") && !at(p, "const")) return false;
    Scanner saved = ch_position(p);
    bool readonly = !strcmp(pop(p).text, "const");
    if (!take(p, "(")) { ch_restore_source(p, saved); return false; }
    Lexeme names[8];
    int count = 0;
    do {
        if (count == 8) { ch_restore_source(p, saved); return false; }
        names[count++] = identifier(p);
    } while (take(p, ","));
    expect(p, ")");
    expect(p, "=");
    if (at(p, "maxloc") || at(p, "minloc")) {
        if (count != 2) ch_error(p, names[0], "location reduction requires two names");
        s->kind = LOCATE;
        s->token = pop(p);
        expect(p, "reduce");
        expect(p, "zip");
        expect(p, "(");
        Symbol *a = lookup(p, identifier(p));
        if (!a->domain || a->domain->rank != 1 || a->type < I32)
            ch_error(p, a->name, "expected rank-one numeric array");
        expect(p, ",");
        Symbol *d = lookup(p, identifier(p));
        if (d->type) { expect(p, "."); expect(p, "domain"); }
        if (d->domain != a->domain) ch_error(p, d->name, "location reduction requires the array's domain");
        expect(p, ")");
        s->symbol = bind(p, names[0], a->type, readonly);
        s->indices[0] = bind(p, names[1], I64, readonly);
        s->indices[1] = a;
        return true;
    }
    Expr *items[8];
    Symbol *tuple = p->token.kind == IDENT ? find_symbol(p, p->token) : NULL;
    if (tuple && tuple->is_tuple) {
        pop(p);
        if (at(p, "(")) ch_error(p, p->token, "unsupported tuple expression");
        int k = 0;
        for (Symbol *e = tuple->tuple_elements; e && k < count; e = e->tuple_next, k++) {
            Expr *v = node(p, VARIABLE, names[k], e->type, NULL, NULL);
            v->symbol = e;
            items[k] = v;
        }
        if (k != count) ch_error(p, names[0], "tuple element count mismatch");
    } else {
        Expr *rhs = expression(p, 1);
        if (rhs->kind != TUPLE_LITERAL) ch_error(p, rhs->token, "expected a tuple initializer");
        int k = 0;
        for (Expr *e = rhs->left; e && k < count; e = e->next) items[k++] = e;
        if (k != count) ch_error(p, names[0], "tuple element count mismatch");
    }
    Stmt *prev = NULL;
    for (int i = 0; i < count; i++) {
        if (items[i]->type <= VOID_TYPE)
            ch_error(p, names[i], "unsupported tuple element");
        Stmt *d = prev ? ch_alloc(p, sizeof(*d)) : s;
        if (prev) prev->next = d;
        d->kind = DECL;
        d->symbol = bind(p, names[i], items[i]->type, readonly);
        d->value = items[i];
        d->token = names[i];
        prev = d;
    }
    return true;
}

/* `(a, b) = rhs;` snapshots the right-hand side before storing. Targets
 * may be scalars or array elements, so swaps work like Chapel. */
static bool tuple_assignment(Parser *p, Stmt *s) {
    if (!at(p, "(")) return false;
    Scanner saved = ch_position(p);
    pop(p);
    Expr *targets[8];
    int count = 0;
    do {
        if (count == 8 || p->token.kind != IDENT) { ch_restore_source(p, saved); return false; }
        targets[count++] = expression(p, 1);
    } while (take(p, ","));
    if (count < 2 || !take(p, ")") || !take(p, "=")) {
        ch_restore_source(p, saved);
        return false;
    }
    for (int i = 0; i < count; i++) {
        Expr *t = targets[i];
        Symbol *sym = t->symbol;
        bool element = t->kind == INDEX && sym && sym->domain && sym->type;
        bool scalar = t->kind == VARIABLE && sym && !sym->domain;
        if (!sym || sym->immutable || sym->is_tuple || sym->procedure || (!element && !scalar))
            ch_error(p, t->token, "expected mutable scalar or array element targets");
    }
    Expr *items[8];
    Symbol *tuple = p->token.kind == IDENT ? find_symbol(p, p->token) : NULL;
    if (tuple && tuple->is_tuple) {
        pop(p);
        int k = 0;
        for (Symbol *e = tuple->tuple_elements; e && k < count; e = e->tuple_next, k++) {
            Expr *v = node(p, VARIABLE, targets[k]->token, e->type, NULL, NULL);
            v->symbol = e;
            items[k] = v;
        }
        if (k != count) ch_error(p, targets[0]->token, "tuple element count mismatch");
    } else {
        Expr *rhs = expression(p, 1);
        if (rhs->kind != TUPLE_LITERAL) ch_error(p, rhs->token, "expected a tuple initializer");
        int k = 0;
        for (Expr *e = rhs->left; e && k < count; e = e->next) items[k++] = e;
        if (k != count) ch_error(p, targets[0]->token, "tuple element count mismatch");
    }
    for (int i = 0; i < count; i++)
        if (items[i]->type != targets[i]->type)
            ch_error(p, targets[i]->token, "tuple element type mismatch");
    Symbol *temps[8];
    Stmt *first = NULL, **link = &first;
    for (int i = 0; i < count; i++) {
        Symbol *temp = ch_alloc(p, sizeof(*temp));
        temp->id = ++p->next_id;
        temp->type = targets[i]->type;
        temps[i] = temp;
        Stmt *d = ch_alloc(p, sizeof(*d));
        d->kind = DECL;
        d->symbol = temp;
        d->value = items[i];
        d->token = targets[i]->token;
        *link = d;
        link = &d->next;
    }
    for (int i = 0; i < count; i++) {
        Stmt *a = ch_alloc(p, sizeof(*a));
        a->kind = ASSIGN;
        a->symbol = targets[i]->symbol;
        a->token = (Lexeme){.kind = PUNCT, .text = "="};
        a->target = targets[i];
        Expr *rhs = node(p, VARIABLE, targets[i]->token, targets[i]->type, NULL, NULL);
        rhs->symbol = temps[i];
        a->value = rhs;
        *link = a;
        link = &a->next;
    }
    Stmt *rest = first->next;
    *s = *first;
    s->next = rest;
    return true;
}

static void gpu_attributes(Parser *p, Stmt *s) {
    while (take(p, "@")) {
        expect(p, "gpu");
        expect(p, ".");
        Lexeme attr = identifier(p);
        bool block = !strcmp(attr.text, "blockSize");
        if (!block && strcmp(attr.text, "itersPerThread")) ch_error(p, attr, "unsupported GPU attribute");
        unsigned *setting = block ? &s->block_size : &s->iterations;
        if (*setting) ch_error(p, attr, "duplicate GPU attribute");
        expect(p, "(");
        Expr *e = expression(p, 1);
        if (!constant(e) || (e->type != I32 && e->type != I64))
            ch_error(p, attr, "GPU attribute requires an integer param");
        long long value = strtoll(ch_eval(p, e, I64)->token.text, NULL, 10);
        if (value <= 0 || value > (block ? 1024 : INT32_MAX))
            ch_error(p, attr, "invalid GPU attribute value");
        *setting = value;
        expect(p, ")");
    }
    if (!at(p, "forall") && !at(p, "foreach")) ch_error(p, p->token, "expected GPU forall or foreach");
}

static Stmt *parse_statement(Parser *p) {
    enter(p);
    Stmt *s = ch_alloc(p, sizeof(*s));
    if (at(p, "@")) gpu_attributes(p, s);
    s->token = p->token;
    if (take(p, "type")) {
        type_alias(p, false);
        p->depth--;
        return NULL;
    }
    if (at(p, "{")) {
        s->kind = BLOCK;
        s->body = body(p, false);
    } else if (take(p, "select")) {
        Expr *selector = expression(p, 1);
        if (selector->type < I32 || selector->type == BOOL || selector->type > I64)
            ch_error(p, s->token, "select requires an integer selector");
        Symbol *temp = ch_alloc(p, sizeof(*temp));
        temp->id = ++p->next_id;
        temp->type = selector->type;
        s->kind = SELECT_STMT;
        s->symbol = temp;
        s->value = selector;
        expect(p, "{");
        Stmt *head = NULL, **link = &head;
        while (!take(p, "}")) {
            if (p->token.kind == END) ch_error(p, p->token, "missing '}'");
            if (take(p, "when")) {
                Expr *cond = NULL;
                do {
                    Lexeme ct = p->token;
                    Expr *c = expression(p, 1);
                    check_value(p, selector->type, c);
                    Expr *var = node(p, VARIABLE, ct, selector->type, NULL, NULL);
                    var->symbol = temp;
                    Expr *eq = node(p, BINARY, (Lexeme){.kind = PUNCT, .text = "=="}, BOOL, var, c);
                    cond = cond ? node(p, BINARY, (Lexeme){.kind = PUNCT, .text = "||"}, BOOL, cond, eq) : eq;
                } while (take(p, ","));
                Stmt *ifstmt = ch_alloc(p, sizeof(*ifstmt));
                ifstmt->kind = IF_STMT;
                ifstmt->value = cond;
                ifstmt->token = s->token;
                take(p, "do");
                ifstmt->body = body(p, true);
                *link = ifstmt;
                link = &ifstmt->other;
            /* AUDIT[BLACK] CHPL-04 (source): empty select otherwise {} dereferences NULL -> SIGSEGV */
            } else if (take(p, "otherwise")) {
                take(p, "do");
                *link = body(p, true);
                link = &(*link)->next;
            } else ch_error(p, p->token, "expected when or otherwise");
        }
        s->body = head;
        take(p, ";");
        p->depth--;
        return s;
    } else if (take(p, "do")) {
        s->kind = WHILE_STMT;
        s->post = true;
        p->loop_depth++;
        s->body = body(p, true);
        p->loop_depth--;
        expect(p, "while");
        s->value = expression(p, 1);
        check_value(p, BOOL, s->value);
        expect(p, ";");
        p->depth--;
        return s;
    } else if (take(p, "on")) {
        s->kind = ON_GPU;
        expect(p, "here");
        expect(p, ".");
        expect(p, "gpus");
        expect(p, "[");
        Expr *device = expression(p, 1);
        if (!constant(device) || (device->type != I32 && device->type != I64))
            ch_error(p, device->token, "expected a GPU ordinal known at compile time");
        s->value = ch_eval(p, device, I32);
        expect(p, "]");
        s->body = body(p, false);
    } else if (take(p, "for") || take(p, "forall") || take(p, "foreach")) {
        if (take(p, "param")) {
            if (strcmp(s->token.text, "for")) ch_error(p, s->token, "expected serial for param");
            Stmt *expanded = param_loop(p);
            p->depth--;
            return expanded;
        }
        loop(p, s);
    } else if (take(p, "if") || take(p, "while")) {
        s->kind = !strcmp(s->token.text, "if") ? IF_STMT : WHILE_STMT;
        s->value = expression(p, 1);
        check_value(p, BOOL, s->value);
        bool single = take(p, s->kind == IF_STMT ? "then" : "do");
        if (s->kind == IF_STMT && constant(s->value)) {
            bool test = param_condition(p, s->value);
            if (!single && !at(p, "{")) ch_error(p, p->token, "expected 'then' or '{'");
            if (test) s->body = body(p, single);
            else skip_statement(p);
            if (take(p, "else")) {
                if (test) skip_statement(p);
                else s->body = body(p, true);
            }
            p->depth--;
            return scoped_statements(p, s->body);
        }
        if (s->kind == WHILE_STMT) p->loop_depth++;
        s->body = body(p, single);
        if (s->kind == WHILE_STMT) p->loop_depth--;
        if (s->kind == IF_STMT && take(p, "else")) s->other = body(p, true);
    } else {
        if (p->gpu_module && take(p, "syncThreads")) {
            expect(p, "(");
            expect(p, ")");
            s->kind = SYNC_THREADS;
        } else if (location_decl(p, s)) { /* location or tuple destructuring */ }
        else if (tuple_assignment(p, s)) { /* snapshot tuple assignment */ }
        else if (at(p, "var") || at(p, "const") || at(p, "param")) {
            if (!scalar_declaration(p, s)) declaration(p, s, false);
        }
        else if (take(p, "writeln") || take(p, "write")) {
            s->kind = OUTPUT;
            s->newline = !strcmp(s->token.text, "writeln");
            expect(p, "(");
            Expr **tail = &s->value;
            if (!take(p, ")")) {
                do {
                    Expr *item = output_value(p);
                    if (item->type <= VOID_TYPE) ch_error(p, s->token, "expected scalar");
                    *tail = item;
                    tail = &item->next;
                } while (take(p, ","));
                expect(p, ")");
            }
        } else if (take(p, "readln")) {
            s->kind = READ_STMT;
            p->read_used = true;
            expect(p, "(");
            Lexeme name = identifier(p);
            Symbol *v = lookup(p, name);
            if (v->immutable || v->domain || v->pointer || v->is_tuple || v->procedure ||
                (v->type != I32 && v->type != I64 && v->type != F32 && v->type != F64 &&
                 v->type != BOOL && v->type != STRING))
                ch_error(p, name, "readln requires a mutable scalar variable");
            s->symbol = v;
            expect(p, ")");
        } else if (take(p, "halt")) {
            s->kind = HALT_STMT;
            p->halt_used = true;
            expect(p, "(");
            if (!take(p, ")")) {
                s->value = expression(p, 1);
                if (s->value->type != STRING) ch_error(p, s->token, "halt requires a string argument");
                expect(p, ")");
            }
        } else if (take(p, "break") || take(p, "continue")) {
            if (!p->loop_depth || p->loop_parallel)
                ch_error(p, s->token, "expected break or continue inside a serial loop");
            s->kind = s->token.text[0] == 'b' ? BREAK_STMT : CONTINUE_STMT;
        } else if (take(p, "return")) {
            if (!p->function) ch_error(p, s->token, "return outside procedure");
            if (p->forall_scope) ch_error(p, s->token, "cannot return from forall");
            s->kind = RETURN_STMT;
            s->symbol = p->symbols; /* Live arrays to release after evaluating the result. */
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
            if (sym->intrinsic || sym->inline_proc || sym->param_result)
                ch_error(p, s->token, "expected inline or packed conversion in expression");
            if (sym->procedure) {
                s->kind = CALL_STMT;
                s->value = call(p, sym);
            } else {
                if (sym->immutable) ch_error(p, s->token, "cannot modify '%s'", sym->name.text);
                s->accumulate = reduce_intent(p, sym);
                if (!s->accumulate && sym->id <= p->forall_scope && !sym->domain && !sym->pointer)
                    ch_error(p, s->token, "cannot modify default scalar forall capture");
                bool promoted = sym->domain && !at(p, "[") && !at(p, ".");
                if (promoted) p->promotion = sym;
                else {
                    s->target = reference(p, sym, s->token, true);
                    if (s->target->kind == VARIABLE && s->target->symbol->domain) {
                        sym = p->promotion = s->target->symbol;
                        s->target = NULL;
                    }
                }
                if (s->target && s->target->kind == ARRAY_SIZE)
                    ch_error(p, s->token, "cannot modify array size");
                s->kind = ASSIGN;
                s->symbol = sym;
                s->token = p->token;
                if (s->accumulate) {
                    if (take(p, "reduce")) expect(p, "=");
                    else if (!((!strcmp(s->accumulate, "+") && take(p, "+=")) ||
                               (!strcmp(s->accumulate, "*") && take(p, "*="))))
                        ch_error(p, s->token, "expected reduce= or matching compound assignment");
                } else if (!take(p, "=") && !take(p, "+=") && !take(p, "-=") &&
                    !take(p, "*=") && !take(p, "/=")) ch_error(p, p->token, "expected assignment");
                if (p->promotion) s->scan = scan_prefix(p);
                if (s->scan && (sym->domain->rank != 1 || strcmp(s->token.text, "=")))
                    ch_error(p, s->token, "scan requires a rank-one array assignment");
                s->value = expression(p, 1);
                check_value(p, sym->type, s->value);
                if (s->scan) {
                    bool logical = *s->scan == '&' || *s->scan == '|';
                    if (logical != (s->value->type == BOOL) || !array_operand(s->value))
                        ch_error(p, s->token, "expected compatible scan operand");
                }
                p->promotion = NULL;
            }
        }
        expect(p, ";");
    }
    p->depth--;
    if (s->kind == DECL && s->symbol->param) return NULL;
    return s;
}

static bool returns(Stmt *s) {
    for (; s; s = s->next) {
        if (s->kind == RETURN_STMT) return true;
        if ((s->kind == BLOCK || s->kind == SELECT_STMT) && returns(s->body)) return true;
        if (s->kind == IF_STMT && returns(s->body) && returns(s->other)) return true;
    }
    return false;
}

static void add_function(Parser *p, Stmt *fn) {
    if (p->last_function) p->last_function->next = fn;
    else p->functions = fn;
    p->last_function = fn;
}

/* Bind formals in order so defaults and types can use earlier params.
 * Report whether the effective specialization key changed. */
static bool procedure_formals(Parser *p, Symbol *fn, Actual *args) {
    bool exported = fn->exported, inline_proc = fn->inline_proc;
    bool changed = false;
    expect(p, "(");
    Symbol **next = &fn->params;
    Domain *query = NULL;
    if (!take(p, ")")) {
        do {
            Actual *actual = args;
            if (args) args = args->next;
            if (take(p, "param")) {
                Lexeme arg = identifier(p);
                Type type = take(p, ":") ? parse_type(p) : UNKNOWN;
                Expr *value = actual->value;
                if (take(p, "=")) {
                    if (value) skip_expr(p);
                    else value = expression(p, 1);
                }
                if (!value || !constant(value))
                    ch_error(p, arg, "expected a compile-time value for param '%s'", arg.text);
                if (!type) type = value->type;
                if (!actual->value) value = ch_eval(p, value, value->type);
                check_value(p, type, value);
                if (value->type != type) value = ch_eval(p, value, type);
                if (actual->value != value) {
                    actual->value = value;
                    actual->type = type;
                    changed = true;
                }
                bind(p, arg, type, true)->param = value;
                continue;
            }
            if (take(p, "type")) {
                Lexeme arg = identifier(p);
                bind(p, arg, actual->type, true)->alias = true;
                continue;
            }
            bool readonly = take(p, "const");
            bool ref = take(p, "ref");
            Lexeme arg = identifier(p);
            if (actual && !at(p, ":")) {
                if (ref || !actual->value || actual->type <= VOID_TYPE)
                    ch_error(p, arg, "expected a scalar generic argument");
                *next = bind(p, arg, actual->type, true);
                next = &(*next)->next_param;
                continue;
            }
            expect(p, ":");
            Domain *shape = NULL;
            bool defines = false;
            if (p->ctypes && (at(p, "c_ptr") || at(p, "c_ptrConst"))) {
                if (ref) ch_error(p, arg, "unsupported ref pointer");
                bool pointee_const = at(p, "c_ptrConst");
                if (inline_proc && !pointee_const) ch_error(p, arg, "inline inputs must be read-only");
                pop(p);
                expect(p, "(");
                Type elem = pointee_const ? type_expr(p) : parse_type(p);
                expect(p, ")");
                *next = bind(p, arg, elem, pointee_const);
                (*next)->pointer = true;
                next = &(*next)->next_param;
                continue;
            }
            if (take(p, "[")) {
                if (inline_proc) ch_error(p, arg, "unsupported inline array formal");
                if (exported) {
                    if (!ref) ch_error(p, arg, "exported view requires ref or const ref");
                    Domain *view = ch_alloc(p, sizeof(*view));
                    do {
                        if (view->rank >= MAX_RANK) ch_error(p, arg, "unsupported view rank");
                        expect(p, "0");
                        expect(p, "..<");
                        Lexeme extent = identifier(p);
                        Symbol *dim = lookup(p, extent);
                        if (dim->pointer || dim->procedure || dim->domain || dim->type != I32)
                            ch_error(p, extent, "view extent requires an int(32) argument");
                        view->hi[view->rank++] = reference(p, dim, extent, false);
                    } while (take(p, ","));
                    expect(p, "]");
                    Type elem = type_expr(p);
                    *next = bind(p, arg, elem, readonly);
                    (*next)->pointer = true;
                    (*next)->view = view;
                    next = &(*next)->next_param;
                    continue;
                }
                defines = take(p, "?");
                if (defines) {
                    if (query) ch_error(p, arg, "only one queried domain per procedure is supported");
                    Symbol *d = bind(p, identifier(p), UNKNOWN, true);
                    query = ch_alloc(p, sizeof(*query));
                    query->id = d->id;
                    query->rank = actual && actual->array ? actual->array->domain->rank : 1;
                    d->domain = query;
                    shape = query;
                } else {
                    shape = named_domain(p);
                    if (!shape || shape != query) ch_error(p, arg, "expected queried domain");
                }
                expect(p, "]");
                p->arrays = true;
            }
            Type type;
            if (take(p, "?")) {
                if (!actual || actual->type <= VOID_TYPE)
                    ch_error(p, arg, "expected a type query argument");
                type = actual->type;
                bind(p, identifier(p), type, true)->alias = true;
            } else type = inline_proc ? type_expr(p) : parse_type(p);
            *next = bind(p, arg, type, readonly || !ref);
            (*next)->domain = shape;
            /* Default array intent is const ref, like a borrowed view. */
            (*next)->borrowed = ref || shape != NULL;
            (*next)->query = defines;
            if (take(p, "=")) {
                if (args || shape)
                    ch_error(p, arg, "default argument requires a concrete scalar formal");
                Expr *value = expression(p, 1);
                check_value(p, type, value);
                (*next)->default_value = value;
            }
            next = &(*next)->next_param;
        } while (take(p, ","));
        expect(p, ")");
    }
    return changed;
}

static void procedure_result(Parser *p, Symbol *fn) {
    Lexeme name = fn->name;
    fn->param_result = take(p, "param");
    if (fn->param_result && (fn->params || fn->exported))
        ch_error(p, name, "parameter procedure requires compile-time arguments and cannot be exported");
    if (take(p, ":")) fn->type = parse_type(p);
}

static void procedure_body(Parser *p, Symbol *fn) {
    Lexeme name = fn->name;
    Stmt *s = ch_alloc(p, sizeof(*s));
    s->kind = PROCEDURE;
    s->symbol = fn;
    s->token = name;
    s->body = body(p, take(p, "do"));
    if (!fn->type) fn->type = VOID_TYPE;
    if (fn->type != VOID_TYPE && !returns(s->body))
        ch_error(p, name, "procedure may finish without returning a value");
    if (fn->param_result) {
        Stmt *ret = s->body;
        if (!ret || ret->next || ret->kind != RETURN_STMT || !ret->value || !constant(ret->value))
            ch_error(p, name, "expected a single param return expression");
        fn->param = ch_eval(p, ret->value, fn->type);
    } else if (fn->inline_proc) {
        Stmt *ret = s->body;
        if (!ret || ret->next || ret->kind != RETURN_STMT || !ret->value)
            ch_error(p, name, "inline helper requires a single return expression");
        check_inline_value(p, ret->value);
        fn->inline_body = ret->value;
        if (fn->type != ret->value->type)
            fn->inline_body = node(p, CAST, name, fn->type, ret->value, NULL);
    } else add_function(p, s);
}

#include "specialize.inc"

static bool config_declaration(Parser *p, Stmt **out);

static Module *load_module(Parser *p, Lexeme name) {
    for (Module *m = p->modules; m; m = m->next) {
        if (strcmp(m->name, name.text)) continue;
        if (m->loading) ch_error(p, name, "cyclic use of module '%s'", name.text);
        return m;
    }
    enter(p);
    Module *m = ch_alloc(p, sizeof(*m));
    m->name = name.text;
    m->loading = true;
    m->next = p->modules;
    p->modules = m;
    const char *source = ch_module_source(p, name, m);

    /* Each configuration module has its own scope. Neither the importer's
     * symbols nor another module's private uses leak into this one. */
    Module *parent = p->module;
    Symbol *saved = p->symbols;
    int scope = p->scope;
    bool ctypes = p->ctypes, math = p->math, gpu = p->gpu_module;
    p->ctypes = p->math = p->gpu_module = false;
    p->symbols = NULL;
    p->scope = p->next_id;
    p->module = m;
    Scanner scanner = ch_switch_source(p, source);
    bool wrapped = take(p, "module");
    if (wrapped) {
        expect(p, name.text);
        expect(p, "{");
    }
    while (config_declaration(p, NULL)) {}
    if (wrapped) expect(p, "}");
    if (p->token.kind != END)
        ch_error(p, p->token, "expected a configuration declaration or inline procedure");
    m->symbols = p->symbols;
    m->loading = false;
    ch_restore_source(p, scanner);
    p->gpu_module = gpu;
    p->module = parent;
    p->ctypes = ctypes;
    p->math = math;
    p->symbols = saved;
    p->scope = scope;
    p->depth--;
    return m;
}

static void import_symbol(Parser *p, Module *m, Symbol *s) {
    Symbol *existing = find_symbol(p, s->name);
    if (existing && existing->imported == m) return;
    if (existing) ch_error(p, p->token, "conflicting import '%s' from %s", s->name.text, m->name);
    Symbol *local = bind(p, s->name, s->type, true);
    local->param = s->param;
    local->alias = s->alias;
    local->intrinsic = s->intrinsic;
    local->procedure = s->procedure;
    local->inline_proc = s->inline_proc;
    local->param_result = s->param_result;
    local->inline_body = s->inline_body;
    local->params = s->params;
    local->generic = s->generic;
    local->imported = m;
}

static void use_module(Parser *p) {
    Module *m = load_module(p, identifier(p));
    if (take(p, "only")) {
        do {
            Lexeme name = identifier(p);
            Symbol *s = m->symbols;
            while (s && (s->imported || strcmp(s->name.text, name.text))) s = s->previous;
            if (!s) ch_error(p, name, "module '%s' has no '%s'", m->name, name.text);
            import_symbol(p, m, s);
        } while (take(p, ","));
    } else {
        for (Symbol *s = m->symbols; s; s = s->previous)
            if (!s->imported) import_symbol(p, m, s);
    }
    expect(p, ";");
}

/* CFabric-specific metadata. Parse with the regular scanner, including
 * module resolution. Only the explicit tuning discovery pass collects it. */
static void tune_declaration(Parser *p) {
    if (take(p, "cfabric")) expect(p, ".");
    expect(p, "tune");
    expect(p, "(");
    Expr *values[CH_TUNE_VARIANTS];
    int count = 0;
    do {
        if (count == CH_TUNE_VARIANTS) ch_error(p, p->token, "too many @tune choices");
        if (at(p, ")")) ch_error(p, p->token, "expected @tune value");
        Expr *e = expression(p, 1);
        if (!constant(e)) ch_error(p, e->token, "@tune requires compile-time values");
        values[count++] = ch_eval(p, e, e->type);
    } while (take(p, ","));
    expect(p, ")");
    if (!take(p, "config") || !at(p, "param"))
        ch_error(p, p->token, "@tune requires a config param");
    Stmt decl = {0};
    declaration(p, &decl, true);
    expect(p, ";");
    Symbol *s = decl.symbol;
    char axis[CH_TUNE_VARIANTS * CH_TUNE_SETTING];
    int n = snprintf(axis, sizeof(axis), "%s%s%s", p->module ? p->module->name : "",
                     p->module ? "." : "", s->name.text);
    int prefix = n;
    for (int i = 0; i < count; i++) {
        check_value(p, s->type, values[i]);
        values[i] = ch_eval(p, values[i], s->type);
        const char *value = values[i]->token.text;
        if (prefix + 1 + strlen(value) >= CH_TUNE_SETTING)
            ch_error(p, s->name, "@tune setting too long");
        for (int j = 0; j < i; j++)
            if (!strcmp(values[j]->token.text, value)) ch_error(p, s->name, "duplicate @tune value");
        n += snprintf(axis + n, sizeof(axis) - n, "%c%s", i ? ',' : '=', value);
    }
    ChapelTuneSpace *space = p->tune_space;
    if (space) {
        if (space->count == CH_TUNE_AXES) ch_error(p, s->name, "too many @tune axes");
        strcpy(space->axes[space->count++], axis);
    }
}

void chapel_tune_space(const char *source, const char *path, const ChapelOptions *options, ChapelTuneSpace *space) {
    Parser p = {.options = options, .path = path, .cursor = source, .line_start = source, .line = 1,
                .tune_space = space};
    ch_parse(&p);
    ch_destroy(&p);
}

static bool config_declaration(Parser *p, Stmt **out) {
    if (at(p, "@")) {
        Scanner saved = ch_position(p);
        pop(p);
        if (at(p, "gpu")) { ch_restore_source(p, saved); return false; }
        tune_declaration(p);
        return true;
    }
    bool config = take(p, "config");
    if (at(p, "param")) {
        Stmt decl = {0};
        declaration(p, &decl, config);
        expect(p, ";");
    } else if (take(p, "type")) {
        type_alias(p, config);
    } else if (config && (at(p, "const") || at(p, "var"))) {
        if (!out) ch_error(p, p->token, "config constants require module scope");
        Stmt *decl = ch_alloc(p, sizeof(*decl));
        declaration(p, decl, true);
        expect(p, ";");
        *out = decl;
    } else if (config) ch_error(p, p->token, "expected config param, const or type");
    else if (take(p, "inline")) {
        expect(p, "proc");
        procedure(p, false, true);
    } else if (take(p, "extern")) {
        expect(p, "proc");
        Lexeme name = p->token;
        bool half = take(p, "__builtin_cfabric_fp16");
        if (!half) expect(p, "__builtin_cfabric_bf16");
        expect(p, "(");
        identifier(p);
        expect(p, ":");
        if (type_expr(p) != U16) ch_error(p, name, "packed conversion requires uint(16)");
        expect(p, ")");
        expect(p, ":");
        if (parse_type(p) != F32) ch_error(p, name, "packed conversion returns real(32)");
        expect(p, ";");
        Symbol *conversion = bind(p, name, F32, true);
        conversion->procedure = true;
        conversion->intrinsic = true;
    } else if (take(p, "use")) {
        if (take(p, "CTypes")) p->ctypes = true;
        else if (take(p, "Types") || take(p, "IO") || take(p, "Sort") || take(p, "Random") ||
                 take(p, "Time") || take(p, "Memory") || take(p, "String")) { /* accepted */ }
        else if (take(p, "GPU")) p->gpu_module = true;
        else if (take(p, "Math")) p->math = p->math_used = true;
        else {
            use_module(p);
            return true;
        }
        expect(p, ";");
    } else return false;
    return true;
}

void ch_parse(Parser *p) {
    ch_scan(p);
    Stmt **main = &p->main;
    bool wrapped = take(p, "module");
    if (wrapped) {
        identifier(p);
        expect(p, "{");
    }
    while (p->token.kind != END && !(wrapped && at(p, "}"))) {
        Stmt *cfg = NULL;
        if (config_declaration(p, &cfg)) {
            if (cfg) { *main = cfg; while (*main) main = &(*main)->next; }
            continue;
        }
        if (take(p, "iter")) { iterator_decl(p); continue; }
        bool exported = take(p, "export");
        if (exported || at(p, "proc")) {
            expect(p, "proc");
            procedure(p, exported, false);
        } else {
            *main = statement(p);
            while (*main) main = &(*main)->next;
        }
    }
    if (wrapped) expect(p, "}");
    if (p->token.kind != END) ch_error(p, p->token, "expected one top-level module");
    for (int i = 0; i < p->options->count; i++)
        if (!p->configured[i])
            ch_error(p, p->token, "unknown config setting '%s'", p->options->settings[i]);
}
