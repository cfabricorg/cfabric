#include "py_internal.h"
#include "cf_str.h"
#include "policy.h"
#include "frontend/diag.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    PyTokenVec tv;
    size_t pos;
    PyProgram *prog;
    PyModule *mod;
} Parser;

static char *dup_str(const char *s, size_t n) {
    char *p = (char *)malloc(n + 1);
    if (!p) cf_micro_diag_error_at(0, 0, "python: out of memory");
    if (n) memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

static char *read_text_file(const char *path) {
    cf_safe_check_read(path, "module", 0);
    FILE *f = cf_safe_fopen(path);
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 0) { fclose(f); return NULL; }
    rewind(f);
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[got] = '\0';
    return buf;
}

static PyToken *peek(Parser *p) { return &p->tv.items[p->pos]; }
static PyToken *peek_at(Parser *p, size_t off) {
    size_t idx = p->pos + off;
    if (idx >= p->tv.count) idx = p->tv.count - 1;
    return &p->tv.items[idx];
}
static PyToken *advance(Parser *p) {
    PyToken *t = &p->tv.items[p->pos];
    if (p->pos + 1 < p->tv.count) p->pos++;
    return t;
}
static bool match(Parser *p, PyTokKind k) {
    if (peek(p)->kind == k) { advance(p); return true; }
    return false;
}
static PyToken *expect(Parser *p, PyTokKind k, const char *what) {
    PyToken *t = peek(p);
    if (t->kind != k)
        cf_micro_diag_error_at(t->line, t->col, "python: expected %s", what);
    return advance(p);
}

static PyExpr *new_expr(PyExprKind kind, int line, int col) {
    PyExpr *e = (PyExpr *)calloc(1, sizeof(*e));
    if (!e) cf_micro_diag_error_at(line, col, "python: out of memory");
    e->kind = kind;
    e->line = line;
    e->col = col;
    return e;
}

static PyStmt *new_stmt(PyStmtKind kind, int line, int col) {
    PyStmt *s = (PyStmt *)calloc(1, sizeof(*s));
    if (!s) cf_micro_diag_error_at(line, col, "python: out of memory");
    s->kind = kind;
    s->line = line;
    s->col = col;
    return s;
}

static int skip_type_ann_ex(Parser *p, uint8_t *out_width) {
    int is_flt = 0;
    uint8_t width = 0;
    int toks = 0;
    int depth = 0;
    while (peek(p)->kind != PY_TOK_EOF) {
        PyToken *tk = peek(p);
        PyTokKind k = tk->kind;
        if (k == PY_TOK_LPAREN || k == PY_TOK_LBRACKET) { depth++; toks++; advance(p); continue; }
        if ((k == PY_TOK_RPAREN || k == PY_TOK_RBRACKET) && depth > 0) { depth--; toks++; advance(p); continue; }
        if (depth == 0 && (k == PY_TOK_COMMA || k == PY_TOK_RPAREN || k == PY_TOK_EQ ||
                           k == PY_TOK_NEWLINE || k == PY_TOK_COLON))
            break;
        if (toks == 0 && depth == 0 && k == PY_TOK_IDENT) {
            if (CF_STR_EQ_LIT(tk->text, tk->len, "float")) is_flt = 1;
            else if (CF_STR_EQ_LIT(tk->text, tk->len, "i8")) width = 8;
            else if (CF_STR_EQ_LIT(tk->text, tk->len, "i16")) width = 16;
            else if (CF_STR_EQ_LIT(tk->text, tk->len, "i32")) width = 32;
            else if (CF_STR_EQ_LIT(tk->text, tk->len, "i64")) width = 64;
        } else {
            is_flt = 0;
            width = 0;
        }
        toks++;
        advance(p);
    }
    if (out_width) *out_width = (toks == 1) ? width : 0;
    return is_flt && toks == 1;
}

static int skip_type_ann_is_float(Parser *p) {
    return skip_type_ann_ex(p, NULL);
}

static void skip_type_ann(Parser *p) {
    (void)skip_type_ann_is_float(p);
}

static PyExpr *parse_expr(Parser *p);
static PyExpr *parse_or(Parser *p);
static PyStmt *parse_stmt(Parser *p);

static PyExpr *parse_primary(Parser *p) {
    PyToken *t = peek(p);
    if (t->kind == PY_TOK_INT) {
        advance(p);
        PyExpr *e = new_expr(PY_EXPR_INT, t->line, t->col);
        e->int_val = t->int_val;
        if (t->int_val < 0) {
            e->str_val = dup_str(t->text, t->len);
            e->str_len = t->len;
        }
        return e;
    }
    if (t->kind == PY_TOK_FLOAT) {
        advance(p);
        PyExpr *e = new_expr(PY_EXPR_FLOAT, t->line, t->col);
        e->float_val = t->float_val;
        return e;
    }
    if (t->kind == PY_TOK_KW_TRUE || t->kind == PY_TOK_KW_FALSE) {
        advance(p);
        PyExpr *e = new_expr(PY_EXPR_BOOL, t->line, t->col);
        e->int_val = (t->kind == PY_TOK_KW_TRUE) ? 1 : 0;
        return e;
    }
    if (t->kind == PY_TOK_KW_NONE) {
        advance(p);
        return new_expr(PY_EXPR_NONE, t->line, t->col);
    }
    if (t->kind == PY_TOK_STR) {
        advance(p);
        PyExpr *e = new_expr(PY_EXPR_STR, t->line, t->col);
        e->str_val = dup_str(t->str_val ? t->str_val : "", t->str_len);
        e->str_len = t->str_len;
        e->int_val = t->int_val; /* 1 if f-string */
        return e;
    }
    if (t->kind == PY_TOK_IDENT) {
        advance(p);
        PyExpr *e = new_expr(PY_EXPR_IDENT, t->line, t->col);
        e->name = dup_str(t->text, t->len);
        return e;
    }
    if (t->kind == PY_TOK_LPAREN) {
        advance(p);
        if (peek(p)->kind == PY_TOK_RPAREN) {
            advance(p);
            return new_expr(PY_EXPR_LIST, t->line, t->col);
        }
        PyExpr *e = parse_expr(p);
        if (match(p, PY_TOK_COMMA)) {
            PyExpr *tup = new_expr(PY_EXPR_LIST, t->line, t->col);
            size_t cap = 4;
            tup->args = (PyExpr **)malloc(cap * sizeof(PyExpr *));
            tup->args[tup->arg_count++] = e;
            while (peek(p)->kind != PY_TOK_RPAREN && peek(p)->kind != PY_TOK_EOF) {
                PyExpr *elem = parse_expr(p);
                if (tup->arg_count == cap) {
                    cap *= 2;
                    tup->args = (PyExpr **)realloc(tup->args, cap * sizeof(PyExpr *));
                }
                tup->args[tup->arg_count++] = elem;
                if (!match(p, PY_TOK_COMMA)) break;
            }
            expect(p, PY_TOK_RPAREN, "')'");
            return tup;
        }
        expect(p, PY_TOK_RPAREN, "')'");
        return e;
    }
    if (t->kind == PY_TOK_LBRACKET) {
        advance(p);
        if (peek(p)->kind == PY_TOK_RBRACKET) {
            advance(p);
            return new_expr(PY_EXPR_LIST, t->line, t->col);
        }
        PyExpr *first = parse_expr(p);
        if (match(p, PY_TOK_KW_FOR)) {
            PyToken *var = expect(p, PY_TOK_IDENT, "comprehension variable");
            expect(p, PY_TOK_KW_IN, "'in'");
            PyExpr *iter = parse_or(p);
            PyExpr *cond = NULL;
            if (match(p, PY_TOK_KW_IF)) cond = parse_expr(p);
            expect(p, PY_TOK_RBRACKET, "']'");
            PyExpr *lc = new_expr(PY_EXPR_LISTCOMP, t->line, t->col);
            lc->a = first;
            lc->b = iter;
            lc->c = cond;
            lc->name = dup_str(var->text, var->len);
            return lc;
        }
        PyExpr *e = new_expr(PY_EXPR_LIST, t->line, t->col);
        size_t cap = 4;
        e->args = (PyExpr **)malloc(cap * sizeof(*e->args));
        e->args[e->arg_count++] = first;
        while (match(p, PY_TOK_COMMA)) {
            if (peek(p)->kind == PY_TOK_RBRACKET) break;
            PyExpr *item = parse_expr(p);
            if (e->arg_count == cap) {
                cap *= 2;
                e->args = (PyExpr **)realloc(e->args, cap * sizeof(*e->args));
            }
            e->args[e->arg_count++] = item;
        }
        expect(p, PY_TOK_RBRACKET, "']'");
        return e;
    }
    if (t->kind == PY_TOK_LBRACE) {
        advance(p);
        if (peek(p)->kind == PY_TOK_RBRACE) {
            advance(p);
            return new_expr(PY_EXPR_DICT, t->line, t->col);
        }
        PyExpr *first = parse_expr(p);
        if (match(p, PY_TOK_COLON)) {
            PyExpr *val = parse_expr(p);
            PyExpr *d = new_expr(PY_EXPR_DICT, t->line, t->col);
            size_t cap = 8;
            d->args = (PyExpr **)malloc(cap * sizeof(*d->args));
            d->args[d->arg_count++] = first;
            d->args[d->arg_count++] = val;
            while (match(p, PY_TOK_COMMA)) {
                if (peek(p)->kind == PY_TOK_RBRACE) break;
                PyExpr *k = parse_expr(p);
                expect(p, PY_TOK_COLON, "':'");
                PyExpr *v = parse_expr(p);
                if (d->arg_count + 2 > cap) {
                    cap *= 2;
                    d->args = (PyExpr **)realloc(d->args, cap * sizeof(*d->args));
                }
                d->args[d->arg_count++] = k;
                d->args[d->arg_count++] = v;
            }
            expect(p, PY_TOK_RBRACE, "'}'");
            return d;
        }
        PyExpr *s = new_expr(PY_EXPR_SET, t->line, t->col);
        size_t cap = 4;
        s->args = (PyExpr **)malloc(cap * sizeof(*s->args));
        s->args[s->arg_count++] = first;
        while (match(p, PY_TOK_COMMA)) {
            if (peek(p)->kind == PY_TOK_RBRACE) break;
            PyExpr *item = parse_expr(p);
            if (s->arg_count == cap) {
                cap *= 2;
                s->args = (PyExpr **)realloc(s->args, cap * sizeof(*s->args));
            }
            s->args[s->arg_count++] = item;
        }
        expect(p, PY_TOK_RBRACE, "'}'");
        return s;
    }
    cf_micro_diag_error_at(t->line, t->col, "python: unexpected token in expression");
    return NULL;
}

static PyExpr *parse_postfix(Parser *p) {
    PyExpr *e = parse_primary(p);
    for (;;) {
        PyToken *t = peek(p);
        if (t->kind == PY_TOK_LPAREN) {
            advance(p);
            PyExpr *call = new_expr(PY_EXPR_CALL, t->line, t->col);
            call->a = e;
            size_t cap = 0;
            while (peek(p)->kind != PY_TOK_RPAREN && peek(p)->kind != PY_TOK_EOF) {
                char *kw = NULL;
                if (peek(p)->kind == PY_TOK_IDENT && peek_at(p, 1)->kind == PY_TOK_EQ) {
                    PyToken *kt = advance(p);
                    advance(p);
                    kw = dup_str(kt->text, kt->len);
                }
                PyExpr *arg = parse_expr(p);
                if (call->arg_count == cap) {
                    cap = cap ? cap * 2 : 4;
                    call->args = (PyExpr **)realloc(call->args, cap * sizeof(*call->args));
                    call->arg_names = (char **)realloc(call->arg_names, cap * sizeof(*call->arg_names));
                }
                call->arg_names[call->arg_count] = kw;
                call->args[call->arg_count++] = arg;
                if (!match(p, PY_TOK_COMMA)) break;
            }
            expect(p, PY_TOK_RPAREN, "')'");
            e = call;
        } else if (t->kind == PY_TOK_DOT) {
            advance(p);
            PyToken *id = expect(p, PY_TOK_IDENT, "attribute name");
            PyExpr *attr = new_expr(PY_EXPR_ATTR, t->line, t->col);
            attr->a = e;
            attr->name = dup_str(id->text, id->len);
            e = attr;
        } else if (t->kind == PY_TOK_LBRACKET) {
            advance(p);
            PyExpr *start = NULL, *stop = NULL, *step = NULL;
            if (peek(p)->kind == PY_TOK_COLON) {
                advance(p);
                if (peek(p)->kind != PY_TOK_COLON && peek(p)->kind != PY_TOK_RBRACKET)
                    stop = parse_expr(p);
                if (match(p, PY_TOK_COLON) && peek(p)->kind != PY_TOK_RBRACKET)
                    step = parse_expr(p);
                expect(p, PY_TOK_RBRACKET, "']'");
                PyExpr *sl = new_expr(PY_EXPR_SLICE, t->line, t->col);
                sl->a = e; sl->b = start; sl->c = stop;
                if (step) {
                    sl->args = (PyExpr **)malloc(sizeof(*sl->args));
                    sl->args[0] = step;
                    sl->arg_count = 1;
                }
                e = sl;
            } else {
                start = parse_expr(p);
                if (match(p, PY_TOK_COLON)) {
                    if (peek(p)->kind != PY_TOK_COLON && peek(p)->kind != PY_TOK_RBRACKET)
                        stop = parse_expr(p);
                    if (match(p, PY_TOK_COLON) && peek(p)->kind != PY_TOK_RBRACKET)
                        step = parse_expr(p);
                    expect(p, PY_TOK_RBRACKET, "']'");
                    PyExpr *sl = new_expr(PY_EXPR_SLICE, t->line, t->col);
                    sl->a = e; sl->b = start; sl->c = stop;
                    if (step) {
                        sl->args = (PyExpr **)malloc(sizeof(*sl->args));
                        sl->args[0] = step;
                        sl->arg_count = 1;
                    }
                    e = sl;
                } else {
                    expect(p, PY_TOK_RBRACKET, "']'");
                    PyExpr *ix = new_expr(PY_EXPR_INDEX, t->line, t->col);
                    ix->a = e; ix->b = start;
                    e = ix;
                }
            }
        } else {
            break;
        }
    }
    return e;
}

static PyExpr *parse_power(Parser *p);

static PyExpr *parse_unary(Parser *p) {
    PyToken *t = peek(p);
    /* AUDIT[RED] PY-14 (source): silently strips await; async/asyncio/argparse are no-op stubs */
    if (t->kind == PY_TOK_IDENT && CF_STR_EQ_LIT(t->text, t->len, "await")) {
        advance(p);
        return parse_unary(p);
    }
    if (t->kind == PY_TOK_MINUS || t->kind == PY_TOK_PLUS || t->kind == PY_TOK_TILDE) {
        advance(p);
        PyExpr *e = new_expr(PY_EXPR_UNARY, t->line, t->col);
        e->op = t->kind;
        e->a = parse_unary(p);
        return e;
    }
    return parse_power(p);
}

static PyExpr *parse_power(Parser *p) {
    PyExpr *left = parse_postfix(p);
    if (peek(p)->kind == PY_TOK_DBLSTAR) {
        PyToken *t = advance(p);
        PyExpr *e = new_expr(PY_EXPR_BIN, t->line, t->col);
        e->op = t->kind;
        e->a = left;
        e->b = parse_unary(p);
        return e;
    }
    return left;
}

static PyExpr *parse_mul(Parser *p) {
    PyExpr *left = parse_unary(p);
    while (peek(p)->kind == PY_TOK_STAR || peek(p)->kind == PY_TOK_SLASH ||
           peek(p)->kind == PY_TOK_DBLSLASH || peek(p)->kind == PY_TOK_PERCENT) {
        PyToken *t = advance(p);
        PyExpr *e = new_expr(PY_EXPR_BIN, t->line, t->col);
        e->op = t->kind;
        e->a = left;
        e->b = parse_unary(p);
        left = e;
    }
    return left;
}

static PyExpr *parse_add(Parser *p) {
    PyExpr *left = parse_mul(p);
    while (peek(p)->kind == PY_TOK_PLUS || peek(p)->kind == PY_TOK_MINUS) {
        PyToken *t = advance(p);
        PyExpr *e = new_expr(PY_EXPR_BIN, t->line, t->col);
        e->op = t->kind;
        e->a = left;
        e->b = parse_mul(p);
        left = e;
    }
    return left;
}

static PyExpr *parse_shift(Parser *p) {
    PyExpr *left = parse_add(p);
    while (peek(p)->kind == PY_TOK_LSHIFT || peek(p)->kind == PY_TOK_RSHIFT) {
        PyToken *t = advance(p);
        PyExpr *e = new_expr(PY_EXPR_BIN, t->line, t->col);
        e->op = t->kind;
        e->a = left;
        e->b = parse_add(p);
        left = e;
    }
    return left;
}

static PyExpr *parse_bitand(Parser *p) {
    PyExpr *left = parse_shift(p);
    while (peek(p)->kind == PY_TOK_AMP) {
        PyToken *t = advance(p);
        PyExpr *e = new_expr(PY_EXPR_BIN, t->line, t->col);
        e->op = t->kind;
        e->a = left;
        e->b = parse_shift(p);
        left = e;
    }
    return left;
}

static PyExpr *parse_bitxor(Parser *p) {
    PyExpr *left = parse_bitand(p);
    while (peek(p)->kind == PY_TOK_CARET) {
        PyToken *t = advance(p);
        PyExpr *e = new_expr(PY_EXPR_BIN, t->line, t->col);
        e->op = t->kind;
        e->a = left;
        e->b = parse_bitand(p);
        left = e;
    }
    return left;
}

static PyExpr *parse_bitor(Parser *p) {
    PyExpr *left = parse_bitxor(p);
    while (peek(p)->kind == PY_TOK_PIPE) {
        PyToken *t = advance(p);
        PyExpr *e = new_expr(PY_EXPR_BIN, t->line, t->col);
        e->op = t->kind;
        e->a = left;
        e->b = parse_bitxor(p);
        left = e;
    }
    return left;
}

static bool is_cmp_op(PyTokKind k) {
    return k == PY_TOK_EQEQ || k == PY_TOK_NEQ || k == PY_TOK_LT ||
           k == PY_TOK_LE || k == PY_TOK_GT || k == PY_TOK_GE ||
           k == PY_TOK_KW_IN;
}

static PyExpr *parse_cmp(Parser *p) {
    PyExpr *left = parse_bitor(p);
    PyExpr *chain = NULL;
    PyExpr *prev_rhs = left;
    for (;;) {
        bool neg_in = false;
        PyToken *t = NULL;
        PyTokKind op = 0;
        if (peek(p)->kind == PY_TOK_KW_NOT && peek_at(p, 1)->kind == PY_TOK_KW_IN) {
            t = advance(p);
            advance(p);
            op = PY_TOK_KW_IN;
            neg_in = true;
        } else if (is_cmp_op(peek(p)->kind)) {
            t = advance(p);
            op = t->kind;
        } else {
            break;
        }
        PyExpr *rhs = parse_bitor(p);
        PyExpr *cmp = new_expr(PY_EXPR_CMP, t->line, t->col);
        cmp->op = op;
        /* AUDIT[RED] PY-16 (source): reuses prev_rhs AST node, evaluating chained cmp operand twice */
        cmp->a = prev_rhs;
        cmp->b = rhs;
        if (neg_in) {
            PyExpr *neg = new_expr(PY_EXPR_UNARY, t->line, t->col);
            neg->op = PY_TOK_KW_NOT;
            neg->a = cmp;
            cmp = neg;
        }
        if (!chain) {
            chain = cmp;
        } else {
            PyExpr *conj = new_expr(PY_EXPR_BOOLOP, t->line, t->col);
            conj->op = PY_TOK_KW_AND;
            conj->a = chain;
            conj->b = cmp;
            chain = conj;
        }
        prev_rhs = rhs;
    }
    return chain ? chain : left;
}

static PyExpr *parse_not(Parser *p) {
    if (peek(p)->kind == PY_TOK_KW_NOT) {
        PyToken *t = advance(p);
        PyExpr *e = new_expr(PY_EXPR_UNARY, t->line, t->col);
        e->op = PY_TOK_KW_NOT;
        e->a = parse_not(p);
        return e;
    }
    return parse_cmp(p);
}

static PyExpr *parse_and(Parser *p) {
    PyExpr *left = parse_not(p);
    while (peek(p)->kind == PY_TOK_KW_AND) {
        PyToken *t = advance(p);
        PyExpr *e = new_expr(PY_EXPR_BOOLOP, t->line, t->col);
        e->op = PY_TOK_KW_AND;
        e->a = left;
        e->b = parse_not(p);
        left = e;
    }
    return left;
}

static PyExpr *parse_or(Parser *p) {
    PyExpr *left = parse_and(p);
    while (peek(p)->kind == PY_TOK_KW_OR) {
        PyToken *t = advance(p);
        PyExpr *e = new_expr(PY_EXPR_BOOLOP, t->line, t->col);
        e->op = PY_TOK_KW_OR;
        e->a = left;
        e->b = parse_and(p);
        left = e;
    }
    return left;
}

static PyExpr *parse_expr(Parser *p) {
    if (peek(p)->kind == PY_TOK_KW_LAMBDA) {
        PyToken *t = advance(p);
        PyExpr *e = new_expr(PY_EXPR_LAMBDA, t->line, t->col);
        size_t pcap = 0;
        while (peek(p)->kind != PY_TOK_COLON && peek(p)->kind != PY_TOK_EOF) {
            PyToken *pt = expect(p, PY_TOK_IDENT, "lambda parameter");
            if (e->param_count == pcap) {
                pcap = pcap ? pcap * 2 : 4;
                e->params = (char **)realloc(e->params, pcap * sizeof(*e->params));
            }
            e->params[e->param_count++] = dup_str(pt->text, pt->len);
            if (!match(p, PY_TOK_COMMA)) break;
        }
        expect(p, PY_TOK_COLON, "':'");
        e->a = parse_expr(p);
        return e;
    }
    PyExpr *e = parse_or(p);
    if (peek(p)->kind == PY_TOK_KW_IF) {
        PyToken *t = advance(p);
        PyExpr *cond = parse_or(p);
        expect(p, PY_TOK_KW_ELSE, "'else'");
        PyExpr *else_e = parse_expr(p);
        PyExpr *tern = new_expr(PY_EXPR_TERNARY, t->line, t->col);
        tern->a = cond;
        tern->b = e;
        tern->c = else_e;
        return tern;
    }
    return e;
}

static void parse_suite(Parser *p, PyStmt ***out_body, size_t *out_count) {
    size_t cap = 0;
    *out_body = NULL;
    *out_count = 0;
    expect(p, PY_TOK_NEWLINE, "newline");
    expect(p, PY_TOK_INDENT, "indented block");
    while (peek(p)->kind != PY_TOK_DEDENT && peek(p)->kind != PY_TOK_EOF) {
        while (match(p, PY_TOK_NEWLINE)) {}
        if (peek(p)->kind == PY_TOK_DEDENT || peek(p)->kind == PY_TOK_EOF) break;
        PyStmt *s = parse_stmt(p);
        if (!s) continue;
        if (*out_count == cap) {
            cap = cap ? cap * 2 : 8;
            *out_body = (PyStmt **)realloc(*out_body, cap * sizeof(**out_body));
        }
        (*out_body)[(*out_count)++] = s;
    }
    match(p, PY_TOK_DEDENT);
}

static bool is_aug_assign(PyTokKind k) {
    return k == PY_TOK_PLUSEQ || k == PY_TOK_MINUSEQ || k == PY_TOK_STAREQ || k == PY_TOK_DBLSTAREQ ||
           k == PY_TOK_SLASHEQ || k == PY_TOK_DBLSLASHEQ || k == PY_TOK_PERCENTEQ ||
           k == PY_TOK_AMPEQ || k == PY_TOK_PIPEEQ || k == PY_TOK_CARETEQ ||
           k == PY_TOK_LSHIFTEQ || k == PY_TOK_RSHIFTEQ;
}

static PyModule *find_loaded_mod(PyProgram *prog, const char *name) {
    for (size_t i = 0; i < prog->mod_count; i++) {
        if (!strcmp(prog->mods[i]->mod_name, name)) return prog->mods[i];
    }
    return NULL;
}

static void ensure_module_loaded(Parser *p, const char *mod_name) {
    if (!strcmp(mod_name, "math") || !strcmp(mod_name, "sys") ||
        !strcmp(mod_name, "time") || !strcmp(mod_name, "random") ||
        !strcmp(mod_name, "os") || !strcmp(mod_name, "string") ||
        !strcmp(mod_name, "hashlib") || !strcmp(mod_name, "binascii") ||
        !strcmp(mod_name, "re") || !strcmp(mod_name, "json") ||
        !strcmp(mod_name, "argparse") || !strcmp(mod_name, "asyncio") ||
        !strcmp(mod_name, "typing") || !strcmp(mod_name, "cf_http"))
        return; /* built-in direct-IR stdlib module */
    if (find_loaded_mod(p->prog, mod_name)) return;
    const char *src_path = NULL;
    const char *pkg_root = NULL;
    for (size_t i = 0; i < p->prog->graph_count; i++) {
        if (!strcmp(p->prog->graph[i].name, mod_name)) {
            src_path = p->prog->graph[i].source_path;
            pkg_root = p->prog->graph[i].pkg_root;
            break;
        }
    }
    char fallback[1024];
    if (!src_path && p->mod->path) {
        const char *slash = strrchr(p->mod->path, '/');
        if (slash) {
            size_t dlen = (size_t)(slash - p->mod->path);
            snprintf(fallback, sizeof(fallback), "%.*s/%s.py", (int)dlen, p->mod->path, mod_name);
        } else {
            snprintf(fallback, sizeof(fallback), "%s.py", mod_name);
        }
        src_path = fallback;
    }
    if (!src_path) return;
    char *src = read_text_file(src_path);
    if (!src) {
        cf_micro_diag_error_at(peek(p)->line, peek(p)->col,
                               "python: cannot import module '%s' (%s)", mod_name, src_path);
        return;
    }
    py_parse_module(p->prog, mod_name, src, src_path, pkg_root, false);
    free(src);
}

static PyStmt *parse_stmt(Parser *p) {
    PyToken *t = peek(p);
    uint8_t dec_flags = 0;
    while (t->kind == PY_TOK_AT) {
        advance(p);
        PyToken *dt = peek(p);
        if (dt->kind == PY_TOK_IDENT) {
            if (CF_STR_EQ_LIT(dt->text, dt->len, "staticmethod")) dec_flags |= PY_DEC_STATICMETHOD;
            else if (CF_STR_EQ_LIT(dt->text, dt->len, "classmethod")) dec_flags |= PY_DEC_CLASSMETHOD;
            else if (CF_STR_EQ_LIT(dt->text, dt->len, "property")) dec_flags |= PY_DEC_PROPERTY;
            else if (CF_STR_EQ_LIT(dt->text, dt->len, "hw")) dec_flags |= PY_DEC_HW;
            else if (CF_STR_EQ_LIT(dt->text, dt->len, "cfabric_extern")) dec_flags |= PY_DEC_CF_EXTERN;
            else if (CF_STR_EQ_LIT(dt->text, dt->len, "cfabric_export")) dec_flags |= PY_DEC_CF_EXPORT;
            else {
                advance(p);
                if (peek(p)->kind == PY_TOK_DOT) {
                    advance(p);
                    PyToken *sub = peek(p);
                    if (sub->kind == PY_TOK_IDENT && CF_STR_EQ_LIT(sub->text, sub->len, "setter"))
                        dec_flags |= PY_DEC_SETTER;
                }
            }
        }
        while (peek(p)->kind != PY_TOK_NEWLINE && peek(p)->kind != PY_TOK_EOF) advance(p);
        match(p, PY_TOK_NEWLINE);
        t = peek(p);
    }
    if (t->kind == PY_TOK_KW_PASS) {
        advance(p);
        match(p, PY_TOK_NEWLINE);
        return new_stmt(PY_STMT_PASS, t->line, t->col);
    }
    if (t->kind == PY_TOK_KW_BREAK) {
        advance(p);
        match(p, PY_TOK_NEWLINE);
        return new_stmt(PY_STMT_BREAK, t->line, t->col);
    }
    if (t->kind == PY_TOK_KW_CONTINUE) {
        advance(p);
        match(p, PY_TOK_NEWLINE);
        return new_stmt(PY_STMT_CONTINUE, t->line, t->col);
    }
    if (t->kind == PY_TOK_KW_RETURN) {
        advance(p);
        PyStmt *s = new_stmt(PY_STMT_RETURN, t->line, t->col);
        if (peek(p)->kind != PY_TOK_NEWLINE && peek(p)->kind != PY_TOK_EOF)
            s->expr = parse_expr(p);
        match(p, PY_TOK_NEWLINE);
        return s;
    }
    if (t->kind == PY_TOK_KW_YIELD) {
        advance(p);
        PyStmt *s = new_stmt(PY_STMT_YIELD, t->line, t->col);
        if (peek(p)->kind != PY_TOK_NEWLINE && peek(p)->kind != PY_TOK_EOF)
            s->expr = parse_expr(p);
        match(p, PY_TOK_NEWLINE);
        return s;
    }
    if (t->kind == PY_TOK_KW_NONLOCAL || t->kind == PY_TOK_KW_GLOBAL) {
        PyStmtKind kind = (t->kind == PY_TOK_KW_NONLOCAL) ? PY_STMT_NONLOCAL : PY_STMT_GLOBAL;
        advance(p);
        PyStmt *s = new_stmt(kind, t->line, t->col);
        size_t cap = 0;
        do {
            PyToken *id = expect(p, PY_TOK_IDENT, "variable name");
            if (s->import_count == cap) {
                cap = cap ? cap * 2 : 4;
                s->imports = (PyImportItem *)realloc(s->imports, cap * sizeof(*s->imports));
            }
            s->imports[s->import_count].name = dup_str(id->text, id->len);
            s->imports[s->import_count].alias = NULL;
            s->import_count++;
        } while (match(p, PY_TOK_COMMA));
        match(p, PY_TOK_NEWLINE);
        return s;
    }
    if (t->kind == PY_TOK_KW_RAISE) {
        advance(p);
        PyStmt *s = new_stmt(PY_STMT_RAISE, t->line, t->col);
        if (peek(p)->kind != PY_TOK_NEWLINE && peek(p)->kind != PY_TOK_EOF)
            s->expr = parse_expr(p);
        match(p, PY_TOK_NEWLINE);
        return s;
    }
    if (t->kind == PY_TOK_KW_WITH) {
        advance(p);
        PyStmt *s = new_stmt(PY_STMT_WITH, t->line, t->col);
        s->expr = parse_expr(p);
        if (match(p, PY_TOK_KW_AS)) {
            PyToken *an = expect(p, PY_TOK_IDENT, "context manager variable");
            s->name = dup_str(an->text, an->len);
        }
        expect(p, PY_TOK_COLON, "':'");
        parse_suite(p, &s->else_body, &s->else_count);
        return s;
    }
    if (t->kind == PY_TOK_KW_TRY) {
        advance(p);
        expect(p, PY_TOK_COLON, "':'");
        PyStmt *s = new_stmt(PY_STMT_TRY, t->line, t->col);
        /* branches[0] = try body; branches[1..] = except handlers (cond holds ExcType expr) */
        s->branches = (PyBranch *)calloc(1, sizeof(PyBranch));
        s->branch_count = 1;
        parse_suite(p, &s->branches[0].body, &s->branches[0].body_count);
        while (peek(p)->kind == PY_TOK_KW_EXCEPT) {
            advance(p);
            size_t idx = s->branch_count++;
            s->branches = (PyBranch *)realloc(s->branches, s->branch_count * sizeof(PyBranch));
            memset(&s->branches[idx], 0, sizeof(PyBranch));
            if (peek(p)->kind != PY_TOK_COLON) {
                s->branches[idx].cond = parse_expr(p);
                if (match(p, PY_TOK_KW_AS)) {
                    PyToken *an = expect(p, PY_TOK_IDENT, "exception alias");
                    s->alias = dup_str(an->text, an->len);
                }
            }
            expect(p, PY_TOK_COLON, "':'");
            parse_suite(p, &s->branches[idx].body, &s->branches[idx].body_count);
        }
        if (match(p, PY_TOK_KW_ELSE)) {
            expect(p, PY_TOK_COLON, "':'");
            /* store optional else in imports/expr? Keep simple: skip into try tail or skip */
            PyStmt **eb = NULL; size_t ec = 0;
            parse_suite(p, &eb, &ec);
            size_t orig = s->branches[0].body_count;
            s->branches[0].body = (PyStmt **)realloc(s->branches[0].body, (orig + ec) * sizeof(PyStmt *));
            for (size_t i = 0; i < ec; i++) s->branches[0].body[orig + i] = eb[i];
            s->branches[0].body_count = orig + ec;
            free(eb);
        }
        if (match(p, PY_TOK_KW_FINALLY)) {
            expect(p, PY_TOK_COLON, "':'");
            parse_suite(p, &s->else_body, &s->else_count);
        }
        return s;
    }
    if (t->kind == PY_TOK_KW_ASSERT) {
        advance(p);
        PyStmt *s = new_stmt(PY_STMT_ASSERT, t->line, t->col);
        s->expr = parse_expr(p);
        if (match(p, PY_TOK_COMMA))
            s->expr2 = parse_expr(p);
        match(p, PY_TOK_NEWLINE);
        return s;
    }
    if (t->kind == PY_TOK_KW_IMPORT) {
        advance(p);
        PyStmt *s = new_stmt(PY_STMT_IMPORT, t->line, t->col);
        PyToken *m = expect(p, PY_TOK_IDENT, "module name");
        char *mname = dup_str(m->text, m->len);
        char *alias = dup_str(m->text, m->len);
        if (match(p, PY_TOK_KW_AS)) {
            PyToken *a = expect(p, PY_TOK_IDENT, "alias");
            free(alias);
            alias = dup_str(a->text, a->len);
        }
        s->name = mname;
        s->alias = alias;
        p->mod->mod_aliases = (PyImportItem *)realloc(
            p->mod->mod_aliases, (p->mod->mod_alias_count + 1) * sizeof(*p->mod->mod_aliases));
        p->mod->mod_aliases[p->mod->mod_alias_count].name = dup_str(mname, strlen(mname));
        p->mod->mod_aliases[p->mod->mod_alias_count].alias = dup_str(alias, strlen(alias));
        p->mod->mod_alias_count++;
        ensure_module_loaded(p, mname);
        match(p, PY_TOK_NEWLINE);
        return s;
    }
    if (t->kind == PY_TOK_KW_FROM) {
        advance(p);
        PyStmt *s = new_stmt(PY_STMT_FROM_IMPORT, t->line, t->col);
        PyToken *m = expect(p, PY_TOK_IDENT, "module name");
        s->name = dup_str(m->text, m->len);
        expect(p, PY_TOK_KW_IMPORT, "'import'");
        size_t cap = 0;
        do {
            PyToken *sym = expect(p, PY_TOK_IDENT, "imported name");
            char *sname = dup_str(sym->text, sym->len);
            char *salias = dup_str(sym->text, sym->len);
            if (match(p, PY_TOK_KW_AS)) {
                PyToken *a = expect(p, PY_TOK_IDENT, "alias");
                free(salias);
                salias = dup_str(a->text, a->len);
            }
            if (s->import_count == cap) {
                cap = cap ? cap * 2 : 4;
                s->imports = (PyImportItem *)realloc(s->imports, cap * sizeof(*s->imports));
            }
            s->imports[s->import_count].name = sname;
            s->imports[s->import_count].alias = salias;
            s->import_count++;

            p->mod->sym_imports = realloc(
                p->mod->sym_imports, (p->mod->sym_import_count + 1) * sizeof(*p->mod->sym_imports));
            p->mod->sym_imports[p->mod->sym_import_count].local_name = dup_str(salias, strlen(salias));
            p->mod->sym_imports[p->mod->sym_import_count].target_mod = dup_str(s->name, strlen(s->name));
            p->mod->sym_imports[p->mod->sym_import_count].target_sym = dup_str(sname, strlen(sname));
            p->mod->sym_import_count++;
        } while (match(p, PY_TOK_COMMA));
        ensure_module_loaded(p, s->name);
        match(p, PY_TOK_NEWLINE);
        return s;
    }
    if (t->kind == PY_TOK_KW_DEF ||
        (t->kind == PY_TOK_IDENT && CF_STR_EQ_LIT(t->text, t->len, "async") &&
         p->pos + 1 < p->tv.count && p->tv.items[p->pos + 1].kind == PY_TOK_KW_DEF)) {
        int is_async = 0;
        if (t->kind == PY_TOK_IDENT) {
            is_async = 1;
            advance(p);
            t = peek(p);
        }
        advance(p);
        PyToken *fn = expect(p, PY_TOK_IDENT, "function name");
        PyStmt *s = new_stmt(PY_STMT_DEF, t->line, t->col);
        s->op = is_async;
        s->dec_flags = dec_flags;
        s->name = dup_str(fn->text, fn->len);
        expect(p, PY_TOK_LPAREN, "'('");
        size_t pcap = 0;
        while (peek(p)->kind != PY_TOK_RPAREN && peek(p)->kind != PY_TOK_EOF) {
            PyToken *pt = expect(p, PY_TOK_IDENT, "parameter name");
            if (s->param_count == pcap) {
                pcap = pcap ? pcap * 2 : 4;
                s->params = (char **)realloc(s->params, pcap * sizeof(*s->params));
                s->defaults = (PyExpr **)realloc(s->defaults, pcap * sizeof(*s->defaults));
            }
            s->params[s->param_count] = dup_str(pt->text, pt->len);
            s->defaults[s->param_count] = NULL;
            if (match(p, PY_TOK_COLON)) {
                uint8_t pw = 0;
                if (skip_type_ann_ex(p, &pw) && s->param_count < 32)
                    s->param_float_mask |= (1u << s->param_count);
                if (pw && s->param_count < 32)
                    s->param_widths[s->param_count] = pw;
            }
            if (match(p, PY_TOK_EQ)) s->defaults[s->param_count] = parse_expr(p);
            s->param_count++;
            if (!match(p, PY_TOK_COMMA)) break;
        }
        expect(p, PY_TOK_RPAREN, "')'");
        if (match(p, PY_TOK_ARROW)) {
            uint8_t rw = 0;
            if (skip_type_ann_ex(p, &rw))
                s->ret_is_float = 1;
            if (rw)
                s->ret_width = rw;
        }
        expect(p, PY_TOK_COLON, "':'");
        parse_suite(p, &s->else_body, &s->else_count);
        return s;
    }
    if (t->kind == PY_TOK_KW_CLASS) {
        advance(p);
        PyToken *cn = expect(p, PY_TOK_IDENT, "class name");
        PyStmt *s = new_stmt(PY_STMT_CLASS, t->line, t->col);
        s->name = dup_str(cn->text, cn->len);
        if (match(p, PY_TOK_LPAREN)) {
            size_t bcap = 0;
            while (peek(p)->kind != PY_TOK_RPAREN && peek(p)->kind != PY_TOK_EOF) {
                PyExpr *be = parse_expr(p);
                if (!s->expr) s->expr = be;
                if (be && be->kind == PY_EXPR_IDENT) {
                    if (s->param_count == bcap) {
                        bcap = bcap ? bcap * 2 : 4;
                        s->params = (char **)realloc(s->params, bcap * sizeof(*s->params));
                    }
                    s->params[s->param_count++] = dup_str(be->name, strlen(be->name));
                }
                if (!match(p, PY_TOK_COMMA)) break;
            }
            expect(p, PY_TOK_RPAREN, "')'");
        }
        expect(p, PY_TOK_COLON, "':'");
        parse_suite(p, &s->else_body, &s->else_count);
        return s;
    }
    if (t->kind == PY_TOK_KW_IF) {
        advance(p);
        PyStmt *s = new_stmt(PY_STMT_IF, t->line, t->col);
        s->branches = (PyBranch *)calloc(1, sizeof(PyBranch));
        s->branch_count = 1;
        s->branches[0].cond = parse_expr(p);
        expect(p, PY_TOK_COLON, "':'");
        parse_suite(p, &s->branches[0].body, &s->branches[0].body_count);
        while (peek(p)->kind == PY_TOK_KW_ELIF) {
            advance(p);
            size_t idx = s->branch_count++;
            s->branches = (PyBranch *)realloc(s->branches, s->branch_count * sizeof(PyBranch));
            memset(&s->branches[idx], 0, sizeof(PyBranch));
            s->branches[idx].cond = parse_expr(p);
            expect(p, PY_TOK_COLON, "':'");
            parse_suite(p, &s->branches[idx].body, &s->branches[idx].body_count);
        }
        if (match(p, PY_TOK_KW_ELSE)) {
            expect(p, PY_TOK_COLON, "':'");
            parse_suite(p, &s->else_body, &s->else_count);
        }
        return s;
    }
    if (t->kind == PY_TOK_KW_WHILE) {
        advance(p);
        PyStmt *s = new_stmt(PY_STMT_WHILE, t->line, t->col);
        s->expr = parse_expr(p);
        expect(p, PY_TOK_COLON, "':'");
        parse_suite(p, &s->else_body, &s->else_count);
        return s;
    }
    if (t->kind == PY_TOK_KW_FOR) {
        advance(p);
        PyToken *var = expect(p, PY_TOK_IDENT, "loop variable");
        char *unpack_names[16];
        size_t unpack_count = 0;
        unpack_names[unpack_count++] = dup_str(var->text, var->len);
        while (match(p, PY_TOK_COMMA)) {
            PyToken *v2 = expect(p, PY_TOK_IDENT, "loop variable");
            if (unpack_count < 16)
                unpack_names[unpack_count++] = dup_str(v2->text, v2->len);
        }
        expect(p, PY_TOK_KW_IN, "'in'");
        PyExpr *iter = parse_expr(p);
        if (unpack_count == 1 &&
            iter->kind == PY_EXPR_CALL && iter->a && iter->a->kind == PY_EXPR_IDENT &&
            !strcmp(iter->a->name, "range") && iter->arg_count >= 1 && iter->arg_count <= 3) {
            PyStmt *s = new_stmt(PY_STMT_FOR_RANGE, t->line, t->col);
            s->name = unpack_names[0];
            if (iter->arg_count == 1) {
                s->expr = new_expr(PY_EXPR_INT, t->line, t->col);
                s->expr->int_val = 0;
                s->expr2 = iter->args[0];
            } else {
                s->expr = iter->args[0];
                s->expr2 = iter->args[1];
                if (iter->arg_count == 3) s->expr3 = iter->args[2];
            }
            expect(p, PY_TOK_COLON, "':'");
            parse_suite(p, &s->else_body, &s->else_count);
            return s;
        }
        PyStmt *s = new_stmt(PY_STMT_FOR_ITER, t->line, t->col);
        s->name = unpack_count == 1 ? unpack_names[0] : dup_str("__cf_unpack_tmp", 15);
        s->expr = iter;
        expect(p, PY_TOK_COLON, "':'");
        PyStmt **body = NULL;
        size_t body_count = 0;
        parse_suite(p, &body, &body_count);
        if (unpack_count > 1) {
            PyStmt **nb = (PyStmt **)malloc((body_count + unpack_count) * sizeof(*nb));
            for (size_t ui = 0; ui < unpack_count; ui++) {
                PyStmt *as = new_stmt(PY_STMT_ASSIGN, t->line, t->col);
                as->name = unpack_names[ui];
                PyExpr *idx = new_expr(PY_EXPR_INDEX, t->line, t->col);
                idx->a = new_expr(PY_EXPR_IDENT, t->line, t->col);
                idx->a->name = dup_str("__cf_unpack_tmp", 15);
                idx->b = new_expr(PY_EXPR_INT, t->line, t->col);
                idx->b->int_val = (int64_t)ui;
                as->expr = idx;
                nb[ui] = as;
            }
            if (body && body_count > 0)
                memcpy(nb + unpack_count, body, body_count * sizeof(*nb));
            free(body);
            s->else_body = nb;
            s->else_count = body_count + unpack_count;
        } else {
            s->else_body = body;
            s->else_count = body_count;
        }
        return s;
    }

    /* Simple assignment / annotated assignment / augmented assignment / index assignment / expr */
    if (t->kind == PY_TOK_IDENT && peek_at(p, 1)->kind == PY_TOK_COLON) {
        advance(p);
        advance(p);
        skip_type_ann(p);
        if (match(p, PY_TOK_EQ)) {
            PyStmt *s = new_stmt(PY_STMT_ASSIGN, t->line, t->col);
            s->name = dup_str(t->text, t->len);
            s->expr = parse_expr(p);
            match(p, PY_TOK_NEWLINE);
            return s;
        }
        match(p, PY_TOK_NEWLINE);
        return new_stmt(PY_STMT_PASS, t->line, t->col);
    }
    if (t->kind == PY_TOK_IDENT && peek_at(p, 1)->kind == PY_TOK_COMMA) {
        size_t save = p->pos;
        char *names[16];
        size_t nc = 0;
        bool ok = true;
        while (nc < 16) {
            if (peek(p)->kind != PY_TOK_IDENT) { ok = false; break; }
            PyToken *id = advance(p);
            names[nc++] = dup_str(id->text, id->len);
            if (!match(p, PY_TOK_COMMA)) break;
        }
        if (ok && match(p, PY_TOK_EQ)) {
            PyStmt *s = new_stmt(PY_STMT_TUPLE_ASSIGN, t->line, t->col);
            s->params = (char **)malloc(nc * sizeof(*s->params));
            memcpy(s->params, names, nc * sizeof(*s->params));
            s->param_count = nc;
            s->defaults = (PyExpr **)malloc(nc * sizeof(*s->defaults));
            size_t vc = 0;
            do {
                if (vc < nc) s->defaults[vc++] = parse_expr(p);
                else (void)parse_expr(p);
            } while (match(p, PY_TOK_COMMA));
            s->else_count = vc;
            match(p, PY_TOK_NEWLINE);
            return s;
        }
        for (size_t i = 0; i < nc; i++) free(names[i]);
        p->pos = save;
    }
    if (t->kind == PY_TOK_IDENT && peek_at(p, 1)->kind == PY_TOK_EQ) {
        advance(p);
        advance(p);
        PyStmt *s = new_stmt(PY_STMT_ASSIGN, t->line, t->col);
        s->name = dup_str(t->text, t->len);
        s->expr = parse_expr(p);
        match(p, PY_TOK_NEWLINE);
        return s;
    }
    if (t->kind == PY_TOK_IDENT && is_aug_assign(peek_at(p, 1)->kind)) {
        advance(p);
        PyToken *op = advance(p);
        PyStmt *s = new_stmt(PY_STMT_AUG_ASSIGN, t->line, t->col);
        s->name = dup_str(t->text, t->len);
        s->op = op->kind;
        s->expr = parse_expr(p);
        match(p, PY_TOK_NEWLINE);
        return s;
    }

    PyExpr *lhs = parse_expr(p);
    if (lhs->kind == PY_EXPR_ATTR && match(p, PY_TOK_EQ)) {
        PyStmt *s = new_stmt(PY_STMT_ATTR_ASSIGN, t->line, t->col);
        s->expr = lhs->a;
        s->name = dup_str(lhs->name, strlen(lhs->name));
        s->expr2 = parse_expr(p);
        match(p, PY_TOK_NEWLINE);
        return s;
    }
    if (lhs->kind == PY_EXPR_INDEX && match(p, PY_TOK_EQ)) {
        PyStmt *s = new_stmt(PY_STMT_INDEX_ASSIGN, t->line, t->col);
        s->expr = lhs->a;
        s->expr2 = lhs->b;
        s->expr3 = parse_expr(p);
        match(p, PY_TOK_NEWLINE);
        return s;
    }
    PyStmt *s = new_stmt(PY_STMT_EXPR, t->line, t->col);
    s->expr = lhs;
    match(p, PY_TOK_NEWLINE);
    return s;
}

void py_load_pkg_graph(PyProgram *prog, const char *graph_path) {
    char *text = read_text_file(graph_path);
    if (!text) return;
    char *line = text;
    while (*line) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        if (CF_CSTR_PREFIX(line, "root ")) {
            free(prog->root_name);
            prog->root_name = dup_str(line + 5, strlen(line + 5));
        } else if (CF_CSTR_PREFIX(line, "module ")) {
            char *name = line + 7;
            char *sp1 = strchr(name, ' ');
            if (sp1) {
                *sp1 = '\0';
                char *src = sp1 + 1;
                char *sp2 = strchr(src, ' ');
                char *root = "";
                if (sp2) { *sp2 = '\0'; root = sp2 + 1; }
                prog->graph = (PyGraphEntry *)realloc(
                    prog->graph, (prog->graph_count + 1) * sizeof(*prog->graph));
                prog->graph[prog->graph_count].name = dup_str(name, strlen(name));
                prog->graph[prog->graph_count].source_path = dup_str(src, strlen(src));
                prog->graph[prog->graph_count].pkg_root = dup_str(root, strlen(root));
                prog->graph_count++;
            }
        }
        if (!nl) break;
        line = nl + 1;
    }
    free(text);
}

PyModule *py_parse_module(PyProgram *prog, const char *mod_name,
                          const char *source, const char *path,
                          const char *pkg_root, bool is_root) {
    PyModule *existing = find_loaded_mod(prog, mod_name);
    if (existing) return existing;

    PyModule *mod = (PyModule *)calloc(1, sizeof(*mod));
    if (!mod) cf_micro_diag_error_at(0, 0, "python: out of memory");
    mod->mod_name = dup_str(mod_name, strlen(mod_name));
    mod->path = path ? dup_str(path, strlen(path)) : dup_str("<stdin>", 7);
    mod->pkg_root = pkg_root ? dup_str(pkg_root, strlen(pkg_root)) : NULL;
    mod->is_root = is_root;
    if (prog->mod_count < 64) prog->mods[prog->mod_count++] = mod;

    Parser p;
    memset(&p, 0, sizeof(p));
    p.prog = prog;
    p.mod = mod;
    py_lex(source, path, &p.tv);

    while (peek(&p)->kind != PY_TOK_EOF) {
        while (match(&p, PY_TOK_NEWLINE)) {}
        if (peek(&p)->kind == PY_TOK_EOF) break;
        PyStmt *s = parse_stmt(&p);
        if (!s) continue;
        if (mod->stmt_count == mod->stmt_cap) {
            mod->stmt_cap = mod->stmt_cap ? mod->stmt_cap * 2 : 16;
            mod->stmts = (PyStmt **)realloc(mod->stmts, mod->stmt_cap * sizeof(*mod->stmts));
        }
        mod->stmts[mod->stmt_count++] = s;
    }
    py_tokens_free(&p.tv);
    return mod;
}

/* AUDIT[ORANGE] PY-18 (source): leaks all PyModule/PyStmt/PyExpr AST allocations */
void py_program_free(PyProgram *prog) {
    for (size_t i = 0; i < prog->graph_count; i++) {
        free(prog->graph[i].name);
        free(prog->graph[i].source_path);
        free(prog->graph[i].pkg_root);
    }
    free(prog->graph);
    free(prog->root_name);
}
