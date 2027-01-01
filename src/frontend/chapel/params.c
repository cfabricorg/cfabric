#include "internal.h"
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Evaluate the scalar subset on the host. Keep integer comparisons exact
 * and round at each operation of the declared floating-point width. */
typedef struct {
    long long i;
    double f;
} Value;

static Value convert(Parser *p, Expr *e, Value v, Type from, Type to) {
    if (to == BOOL) v.i = from >= F32 ? v.f != 0 : v.i != 0;
    else if (to >= F32) {
        if (from < F32) v.f = (double)v.i;
        if (to == F32) v.f = (float)v.f;
        if (!isfinite(v.f)) ch_error(p, e->token, "non-finite real param");
    } else {
        if (from >= F32) {
            if (!(v.f >= -0x1p63 && v.f < 0x1p63))
                ch_error(p, e->token, "integer param out of range");
            v.i = (long long)v.f;
        }
        if (to == I32 && (v.i < INT_MIN || v.i > INT_MAX))
            ch_error(p, e->token, "int(32) param out of range");
    }
    return v;
}

static Value evaluate(Parser *p, Expr *e) {
    const char *op = e->token.text;
    Type type = e->type;
    Value v = {0};
    if (e->kind == LITERAL) {
        if (type == BOOL) v.i = !strcmp(op, "true");
        else if (type >= F32) v.f = strtod(op, NULL);
        else v.i = strtoll(op, NULL, 10);
    } else if (e->kind == UNARY || e->kind == CAST) {
        v = convert(p, e, evaluate(p, e->left), e->left->type, type);
        if (e->kind == UNARY) {
            if (*op == '!') v.i = !v.i;
            if (*op == '~') v.i = ~v.i;
            if (*op == '-') {
                if (type >= F32) v.f = -v.f;
                else if (v.i == LLONG_MIN) ch_error(p, e->token, "integer param overflow");
                else v.i = -v.i;
            }
        }
    } else if (e->kind == BINARY) {
        Type common = e->left->type > e->right->type ? e->left->type : e->right->type;
        bool logical = !strcmp(op, "&&") || !strcmp(op, "||");
        Value a = convert(p, e, evaluate(p, e->left), e->left->type, common);
        if (logical && ((*op == '&' && !a.i) || (*op == '|' && a.i))) return a;
        Value b = convert(p, e, evaluate(p, e->right), e->right->type, common);
        if (logical) return b;
        if (type == BOOL) {
            if (!strcmp(op, "&")) v.i = a.i & b.i;
            else if (!strcmp(op, "|")) v.i = a.i | b.i;
#define COMPARE(c) if (!strcmp(op, #c)) v.i = common >= F32 ? a.f c b.f : a.i c b.i
            COMPARE(==);
            COMPARE(!=);
            COMPARE(<);
            COMPARE(>);
            COMPARE(<=);
            COMPARE(>=);
#undef COMPARE
        } else if (type >= F32) {
            if (*op == '+') v.f = a.f + b.f;
            if (*op == '-') v.f = a.f - b.f;
            if (!strcmp(op, "**")) v.f = pow(a.f, b.f);
            else if (*op == '*') v.f = a.f * b.f;
            if (type == BOOL) { /* logical ops handled above */ }
            if (*op == '/') {
                if (!b.f) ch_error(p, e->token, "division by zero in param");
                v.f = a.f / b.f;
            }
        } else if (!strcmp(op, "&") || !strcmp(op, "|") || !strcmp(op, "^") ||
                   !strcmp(op, "<<") || !strcmp(op, ">>")) {
            v.i = !strcmp(op, "&") ? (a.i & b.i) : !strcmp(op, "|") ? (a.i | b.i) :
                  !strcmp(op, "^") ? (a.i ^ b.i) : !strcmp(op, "<<") ? (a.i << b.i) : (a.i >> b.i);
        } else if (!strcmp(op, "**")) {
            if (b.i < 0) v.i = a.i == 1 ? 1 : a.i == -1 ? ((b.i & 1) ? -1 : 1) : 0;
            else {
                v.i = 1;
                for (long long base = a.i, e2 = b.i; e2; e2 >>= 1) {
                    /* AUDIT[RED] CHPL-12 (source): unguarded host C UB on param <</>>/signed ** */
                    if (e2 & 1) v.i *= base;
                    if (e2 >> 1) base *= base;
                }
            }
        } else {
            if ((*op == '+' && __builtin_add_overflow(a.i, b.i, &v.i)) ||
                (*op == '-' && __builtin_sub_overflow(a.i, b.i, &v.i)) ||
                (*op == '*' && __builtin_mul_overflow(a.i, b.i, &v.i)))
                ch_error(p, e->token, "integer param overflow");
            if (*op == '/' || *op == '%') {
                if (!b.i) ch_error(p, e->token, "division by zero in param");
                if (a.i == LLONG_MIN && b.i == -1) ch_error(p, e->token, "integer param overflow");
                v.i = *op == '/' ? a.i / b.i : a.i % b.i;
            }
        }
    } else ch_error(p, e->token, "expected scalar param expression");
    return convert(p, e, v, type, type);
}

static Expr *literal(Parser *p, Lexeme token, Type type, Value v) {
    Expr *result = ch_alloc(p, sizeof(*result));
    result->kind = LITERAL;
    result->type = type;
    result->depth = 1;
    result->token = token;
    char *text = ch_alloc(p, 40);
    result->token.text = text;
    if (type == BOOL) result->token.text = v.i ? "true" : "false";
    else if (type >= F32) snprintf(text, 40, "%.17e", v.f);
    else snprintf(text, 40, "%lld", v.i);
    result->token.kind = type == BOOL ? IDENT : type >= F32 ? REAL : INTEGER;
    return result;
}

Expr *ch_eval(Parser *p, Expr *e, Type type) {
    Value v = convert(p, e, evaluate(p, e), e->type, type);
    return literal(p, e->token, type, v);
}

Expr *ch_index_param(Parser *p, Lexeme name, long long value) {
    return literal(p, name, I64, (Value){.i = value});
}
