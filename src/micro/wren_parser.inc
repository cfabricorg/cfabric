/* MicroWren recursive-descent parser.  Included by micro_wren.c. */

static const WToken *w_peek(WParser *p) {
    return &p->tokens[p->pos < p->count ? p->pos : p->count - 1];
}

static bool w_at(WParser *p, WTokenKind kind) {
    return w_peek(p)->kind == kind;
}

static const WToken *w_take(WParser *p) {
    const WToken *t = w_peek(p);
    if (p->pos < p->count - 1) p->pos++;
    return t;
}

static bool w_match(WParser *p, WTokenKind kind) {
    if (!w_at(p, kind)) return false;
    w_take(p);
    return true;
}

static void w_expect(WParser *p, WTokenKind kind, const char *what) {
    if (!w_at(p, kind)) {
        const WToken *t = w_peek(p);
        w_error(t->line, t->col, "expected %s", what);
    }
    w_take(p);
}

static char *w_tok_text(WArena *a, const WToken *t) {
    return w_strndup(a, t->text ? t->text : "", t->len);
}

static WExpr *w_new_expr(WParser *p, WExprKind kind, const WToken *t) {
    WExpr *e = (WExpr *)w_alloc(p->arena, sizeof(*e));
    e->kind = kind;
    e->line = t->line;
    e->col = t->col;
    e->type = w_type_unknown();
    return e;
}

static WStmt *w_new_stmt(WParser *p, WStmtKind kind, const WToken *t) {
    WStmt *s = (WStmt *)w_alloc(p->arena, sizeof(*s));
    s->kind = kind;
    s->line = t->line;
    s->col = t->col;
    return s;
}

static WLocal *w_new_local(WParser *p, const WToken *name, int line, int col) {
    WLocal *l = (WLocal *)w_alloc(p->arena, sizeof(*l));
    l->name = w_tok_text(p->arena, name);
    l->id = p->program->next_local_id++;
    l->type = w_type_unknown();
    l->line = line;
    l->col = col;
    return l;
}

static void w_program_add_stmt(WParser *p, WStmt *s) {
    WProgram *pr = p->program;
    if (pr->ntop == pr->captop) {
        int ncap = pr->captop ? pr->captop * 2 : 16;
        pr->top = (WStmt **)w_array_grow(p->arena, pr->top,
                                         (size_t)pr->ntop, (size_t)ncap,
                                         sizeof(*pr->top));
        pr->captop = ncap;
    }
    pr->top[pr->ntop++] = s;
}

static void w_program_add_class(WParser *p, WClass *c) {
    WProgram *pr = p->program;
    if (pr->nclasses == pr->capclasses) {
        int ncap = pr->capclasses ? pr->capclasses * 2 : 8;
        pr->classes = (WClass **)w_array_grow(p->arena, pr->classes,
                                              (size_t)pr->nclasses,
                                              (size_t)ncap,
                                              sizeof(*pr->classes));
        pr->capclasses = ncap;
    }
    pr->classes[pr->nclasses++] = c;
}

static void w_class_add_method(WParser *p, WClass *c, WMethod *m) {
    if (c->nmethods == c->capmethods) {
        int ncap = c->capmethods ? c->capmethods * 2 : 8;
        c->methods = (WMethod *)w_array_grow(p->arena, c->methods,
                                             (size_t)c->nmethods,
                                             (size_t)ncap,
                                             sizeof(*c->methods));
        c->capmethods = ncap;
    }
    m->owner = c;
    c->methods[c->nmethods++] = *m;
}

static void w_block_add(WParser *p, WStmt *block, WStmt *s) {
    if (block->as.block.n == 0) {
        block->as.block.items = (WStmt **)w_alloc(p->arena, sizeof(WStmt *) * 8);
    } else if ((block->as.block.n % 8) == 0) {
        int oldn = block->as.block.n;
        int newcap = oldn + 8;
        block->as.block.items = (WStmt **)w_array_grow(p->arena,
                                                       block->as.block.items,
                                                       (size_t)oldn,
                                                       (size_t)newcap,
                                                       sizeof(WStmt *));
    }
    block->as.block.items[block->as.block.n++] = s;
}

static WExpr *w_parse_expression(WParser *p);
static WStmt *w_parse_statement_internal(WParser *p);

static bool w_can_start_expr(WTokenKind k) {
    switch (k) {
        case T_IDENT: case T_INT: case T_FLOAT: case T_STRING:
        case T_TRUE: case T_FALSE: case T_NULL: case T_THIS:
        case T_LPAREN: case T_BANG: case T_MINUS: case T_PLUS: case T_TILDE:
            return true;
        default:
            return false;
    }
}

static WExpr *w_parse_call_args(WParser *p, const WToken *at, WExpr *callee) {
    WExpr *call = w_new_expr(p, WE_CALL, at);
    call->as.call.callee = callee;
    WExpr *args[64];
    int n = 0;
    w_expect(p, T_LPAREN, "'('");
    if (!w_at(p, T_RPAREN)) {
        for (;;) {
            if (n >= (int)(sizeof(args) / sizeof(args[0])))
                w_error(w_peek(p)->line, w_peek(p)->col, "too many call arguments");
            args[n++] = w_parse_expression(p);
            if (!w_match(p, T_COMMA)) break;
        }
    }
    w_expect(p, T_RPAREN, "')' after call arguments");
    call->as.call.nargs = n;
    if (n) {
        call->as.call.args = (WExpr **)w_alloc(p->arena, (size_t)n * sizeof(WExpr *));
        memcpy(call->as.call.args, args, (size_t)n * sizeof(WExpr *));
    }
    return call;
}

static WExpr *w_parse_primary(WParser *p) {
    const WToken *t = w_take(p);
    WExpr *e = NULL;
    switch (t->kind) {
        case T_INT:
            e = w_new_expr(p, WE_INT, t);
            e->as.ival = t->ival;
            return e;
        case T_FLOAT:
            e = w_new_expr(p, WE_FLOAT, t);
            e->as.fval = t->fval;
            return e;
        case T_TRUE:
            e = w_new_expr(p, WE_BOOL, t);
            e->as.bval = true;
            return e;
        case T_FALSE:
            e = w_new_expr(p, WE_BOOL, t);
            e->as.bval = false;
            return e;
        case T_STRING:
            e = w_new_expr(p, WE_STRING, t);
            e->as.sval = t->sval;
            return e;
        case T_NULL:
            e = w_new_expr(p, WE_NULL, t);
            return e;
        case T_THIS:
            e = w_new_expr(p, WE_THIS, t);
            return e;
        case T_IDENT:
            if (p->native_mode && t->len == 5 && memcmp(t->text, "super", 5) == 0) {
                e = w_new_expr(p, WE_SUPER, t);
                return e;
            }
            if (t->len && t->text[0] == '_') {
                e = w_new_expr(p, WE_FIELD, t);
                e->as.name = w_tok_text(p->arena, t);
                return e;
            }
            e = w_new_expr(p, WE_VAR, t);
            e->as.name = w_tok_text(p->arena, t);
            return e;
        case T_LPAREN:
            e = w_parse_expression(p);
            w_expect(p, T_RPAREN, "')'");
            return e;
        case T_LBRACKET:
            w_error(t->line, t->col, "list literals are outside the supported Wren subset");
        default:
            w_error(t->line, t->col, "expected an expression");
    }
}

static WExpr *w_parse_postfix(WParser *p) {
    WExpr *e = w_parse_primary(p);
    for (;;) {
        if (w_at(p, T_DOT)) {
            const WToken *dot = w_take(p);
            const WToken *name = w_peek(p);
            if (name->kind != T_IDENT && name->kind != T_IS) {
                w_error(name->line, name->col,
                        "expected a method or getter name after '.'");
            }
            w_take(p);
            WExpr *m = w_new_expr(p, WE_MEMBER, dot);
            m->as.member.obj = e;
            m->as.member.name = w_tok_text(p->arena, name);
            e = m;
        } else if (w_at(p, T_LPAREN)) {
            const WToken *at = w_peek(p);
            e = w_parse_call_args(p, at, e);
        } else if (w_at(p, T_LBRACKET)) {
            const WToken *at = w_peek(p);
            w_error(at->line, at->col, "indexing and subscript methods are outside the supported Wren subset");
        } else {
            break;
        }
    }
    return e;
}

static WExpr *w_parse_unary(WParser *p) {
    const WToken *t = w_peek(p);
    if (t->kind == T_BANG || t->kind == T_MINUS || t->kind == T_PLUS ||
        t->kind == T_TILDE) {
        w_take(p);
        WExpr *e = w_new_expr(p, WE_UNARY, t);
        e->as.unary.op = t->kind == T_BANG ? WU_NOT :
                         t->kind == T_TILDE ? WU_BITNOT : WU_NEG;
        e->as.unary.operand = w_parse_unary(p);
        /* Unary '+' is just a grouping no-op. */
        return t->kind == T_PLUS ? e->as.unary.operand : e;
    }
    return w_parse_postfix(p);
}

static WExpr *w_bin(WParser *p, WBinOp op, WExpr *l, WExpr *r, const WToken *at) {
    WExpr *e = w_new_expr(p, WE_BINARY, at);
    e->as.binary.op = op;
    e->as.binary.left = l;
    e->as.binary.right = r;
    return e;
}

static WExpr *w_parse_mul(WParser *p) {
    WExpr *e = w_parse_unary(p);
    for (;;) {
        const WToken *t = w_peek(p);
        WBinOp op;
        if (t->kind == T_STAR) op = WB_MUL;
        else if (t->kind == T_SLASH) op = WB_DIV;
        else if (t->kind == T_PERCENT) op = WB_MOD;
        else break;
        w_take(p);
        e = w_bin(p, op, e, w_parse_unary(p), t);
    }
    return e;
}

static WExpr *w_parse_add(WParser *p) {
    WExpr *e = w_parse_mul(p);
    for (;;) {
        const WToken *t = w_peek(p);
        WBinOp op;
        if (t->kind == T_PLUS) op = WB_ADD;
        else if (t->kind == T_MINUS) op = WB_SUB;
        else break;
        w_take(p);
        e = w_bin(p, op, e, w_parse_mul(p), t);
    }
    return e;
}

static WExpr *w_parse_range(WParser *p) {
    WExpr *e = w_parse_add(p);
    for (;;) {
        const WToken *t = w_peek(p);
        WBinOp op;
        if (t->kind == T_DOTDOT) op = WB_RANGE;
        else if (t->kind == T_DOTDOTDOT) op = WB_RANGE_EXCL;
        else break;
        w_take(p);
        e = w_bin(p, op, e, w_parse_add(p), t);
    }
    return e;
}

static WExpr *w_parse_shift(WParser *p) {
    WExpr *e = w_parse_range(p);
    for (;;) {
        const WToken *t = w_peek(p);
        WBinOp op;
        if (t->kind == T_SHL) op = WB_SHL;
        else if (t->kind == T_SHR) op = WB_SHR;
        else break;
        w_take(p);
        e = w_bin(p, op, e, w_parse_range(p), t);
    }
    return e;
}

static WExpr *w_parse_bitand(WParser *p) {
    WExpr *e = w_parse_shift(p);
    while (w_at(p, T_AMP)) {
        const WToken *t = w_take(p);
        e = w_bin(p, WB_BITAND, e, w_parse_shift(p), t);
    }
    return e;
}

static WExpr *w_parse_bitxor(WParser *p) {
    WExpr *e = w_parse_bitand(p);
    while (w_at(p, T_CARET)) {
        const WToken *t = w_take(p);
        e = w_bin(p, WB_BITXOR, e, w_parse_bitand(p), t);
    }
    return e;
}

static WExpr *w_parse_bitor(WParser *p) {
    WExpr *e = w_parse_bitxor(p);
    while (w_at(p, T_PIPE)) {
        const WToken *t = w_take(p);
        e = w_bin(p, WB_BITOR, e, w_parse_bitxor(p), t);
    }
    return e;
}

static WExpr *w_parse_comparison(WParser *p) {
    WExpr *e = w_parse_bitor(p);
    for (;;) {
        const WToken *t = w_peek(p);
        WBinOp op;
        if (t->kind == T_LT) op = WB_LT;
        else if (t->kind == T_LE) op = WB_LE;
        else if (t->kind == T_GT) op = WB_GT;
        else if (t->kind == T_GE) op = WB_GE;
        else if (t->kind == T_IS)
            w_error(t->line, t->col, "'is' type tests and inheritance are outside the supported Wren subset");
        else break;
        w_take(p);
        e = w_bin(p, op, e, w_parse_bitor(p), t);
    }
    return e;
}

static WExpr *w_parse_equality(WParser *p) {
    WExpr *e = w_parse_comparison(p);
    for (;;) {
        const WToken *t = w_peek(p);
        WBinOp op;
        if (t->kind == T_EQ) op = WB_EQ;
        else if (t->kind == T_NE) op = WB_NE;
        else break;
        w_take(p);
        e = w_bin(p, op, e, w_parse_comparison(p), t);
    }
    return e;
}

static WExpr *w_parse_and(WParser *p) {
    WExpr *e = w_parse_equality(p);
    while (w_at(p, T_ANDAND)) {
        const WToken *t = w_take(p);
        e = w_bin(p, WB_AND, e, w_parse_equality(p), t);
    }
    return e;
}

static WExpr *w_parse_or(WParser *p) {
    WExpr *e = w_parse_and(p);
    while (w_at(p, T_OROR)) {
        const WToken *t = w_take(p);
        e = w_bin(p, WB_OR, e, w_parse_and(p), t);
    }
    return e;
}

static WExpr *w_parse_ternary(WParser *p) {
    WExpr *e = w_parse_or(p);
    if (w_at(p, T_QUESTION)) {
        const WToken *q = w_take(p);
        WExpr *t = w_new_expr(p, WE_TERNARY, q);
        t->as.ternary.cond = e;
        t->as.ternary.then_e = w_parse_expression(p);
        w_expect(p, T_COLON, "':' in conditional expression");
        t->as.ternary.else_e = w_parse_expression(p);
        return t;
    }
    return e;
}

static WExpr *w_parse_assignment(WParser *p) {
    WExpr *e = w_parse_ternary(p);
    const WToken *t = w_peek(p);
    bool compound = true;
    WBinOp op = WB_ADD;
    switch (t->kind) {
        case T_ASSIGN: compound = false; break;
        case T_PLUS_EQ: op = WB_ADD; break;
        case T_MINUS_EQ: op = WB_SUB; break;
        case T_STAR_EQ: op = WB_MUL; break;
        case T_SLASH_EQ: op = WB_DIV; break;
        case T_PERCENT_EQ: op = WB_MOD; break;
        default: return e;
    }
    w_take(p);
    WExpr *a = w_new_expr(p, compound ? WE_COMPOUND : WE_ASSIGN, t);
    a->as.assign.target = e;
    a->as.assign.op = op;
    a->as.assign.compound = compound;
    a->as.assign.value = w_parse_assignment(p);
    return a;
}

static WExpr *w_parse_expression(WParser *p) {
    return w_parse_assignment(p);
}

static WStmt *w_parse_block(WParser *p) {
    const WToken *open = w_peek(p);
    w_expect(p, T_LBRACE, "'{'");
    WStmt *block = w_new_stmt(p, WS_BLOCK, open);
    while (!w_at(p, T_RBRACE)) {
        if (w_at(p, T_EOF))
            w_error(open->line, open->col, "unterminated block (missing '}')");
        if (w_match(p, T_SEMI)) continue;
        WStmt *s = NULL;
        if (w_at(p, T_CLASS))
            w_error(w_peek(p)->line, w_peek(p)->col,
                    "class declarations are only supported at module scope in this Wren profile");
        /* Parse one statement through the shared statement parser. */
        s = w_parse_statement_internal(p);
        w_block_add(p, block, s);
    }
    w_expect(p, T_RBRACE, "'}'");
    return block;
}

static WStmt *w_parse_body(WParser *p) {
    if (w_at(p, T_LBRACE)) return w_parse_block(p);
    return w_parse_statement_internal(p);
}

static WStmt *w_parse_statement_internal(WParser *p) {
    const WToken *t = w_peek(p);
    switch (t->kind) {
        case T_VAR: {
            w_take(p);
            const WToken *name = w_peek(p);
            w_expect(p, T_IDENT, "a variable name after 'var'");
            WStmt *s = w_new_stmt(p, WS_VAR, t);
            s->as.var.local = w_new_local(p, name, name->line, name->col);
            if (!w_match(p, T_ASSIGN))
                w_error(name->line, name->col,
                        "variables in this Wren profile need an initializer ('var x = ...')");
            s->as.var.init = w_parse_expression(p);
            w_match(p, T_SEMI);
            return s;
        }
        case T_IF: {
            w_take(p);
            w_expect(p, T_LPAREN, "'(' after 'if'");
            WExpr *cond = w_parse_expression(p);
            w_expect(p, T_RPAREN, "')' after if condition");
            WStmt *s = w_new_stmt(p, WS_IF, t);
            s->as.ifs.cond = cond;
            s->as.ifs.then_s = w_parse_body(p);
            if (w_match(p, T_ELSE)) s->as.ifs.else_s = w_parse_body(p);
            return s;
        }
        case T_WHILE: {
            w_take(p);
            w_expect(p, T_LPAREN, "'(' after 'while'");
            WExpr *cond = w_parse_expression(p);
            w_expect(p, T_RPAREN, "')' after while condition");
            WStmt *s = w_new_stmt(p, WS_WHILE, t);
            s->as.whiles.cond = cond;
            s->as.whiles.body = w_parse_body(p);
            return s;
        }
        case T_FOR: {
            w_take(p);
            w_expect(p, T_LPAREN, "'(' after 'for'");
            const WToken *var = w_peek(p);
            w_expect(p, T_IDENT, "a loop variable name");
            w_expect(p, T_IN, "'in' in for loop");
            WExpr *range = w_parse_expression(p);
            w_expect(p, T_RPAREN, "')' after for range");
            if (range->kind != WE_BINARY ||
                (range->as.binary.op != WB_RANGE &&
                 range->as.binary.op != WB_RANGE_EXCL)) {
                w_error(var->line, var->col,
                        "for loops in this Wren profile currently require an integer range (a..b)");
            }
            WStmt *s = w_new_stmt(p, WS_FOR, t);
            s->as.fors.local = w_new_local(p, var, var->line, var->col);
            s->as.fors.start = range->as.binary.left;
            s->as.fors.end = range->as.binary.right;
            s->as.fors.exclusive = range->as.binary.op == WB_RANGE_EXCL;
            s->as.fors.body = w_parse_body(p);
            return s;
        }
        case T_BREAK: {
            w_take(p);
            w_match(p, T_SEMI);
            return w_new_stmt(p, WS_BREAK, t);
        }
        case T_CONTINUE: {
            w_take(p);
            w_match(p, T_SEMI);
            return w_new_stmt(p, WS_CONTINUE, t);
        }
        case T_RETURN: {
            w_take(p);
            WStmt *s = w_new_stmt(p, WS_RETURN, t);
            const WToken *next = w_peek(p);
            if (!w_at(p, T_RBRACE) && !w_at(p, T_SEMI) && !w_at(p, T_EOF) &&
                next->line == t->line && w_can_start_expr(next->kind)) {
                s->as.ret = w_parse_expression(p);
            }
            w_match(p, T_SEMI);
            return s;
        }
        case T_LBRACE:
            return w_parse_block(p);
        case T_IMPORT:
            w_error(t->line, t->col, "modules and import are outside the supported Wren subset");
        case T_CLASS:
            w_error(t->line, t->col,
                    "class declarations are only supported at module scope in this Wren profile");
        default: {
            WStmt *s = w_new_stmt(p, WS_EXPR, t);
            s->as.expr.expr = w_parse_expression(p);
            w_match(p, T_SEMI);
            return s;
        }
    }
}

static bool w_is_operator_token(WTokenKind k) {
    switch (k) {
        case T_PLUS: case T_MINUS: case T_STAR: case T_SLASH: case T_PERCENT:
        case T_LT: case T_LE: case T_GT: case T_GE: case T_EQ: case T_NE:
        case T_BANG: case T_TILDE: case T_AMP: case T_PIPE: case T_CARET:
        case T_SHL: case T_SHR: case T_IS:
            return true;
        default:
            return false;
    }
}

static WMethod *w_parse_method(WParser *p, WClass *cls, bool is_static) {
    const WToken *start = w_peek(p);
    WMethod *m = (WMethod *)w_alloc(p->arena, sizeof(*m));
    m->line = start->line;
    m->col = start->col;
    m->owner = cls;
    m->ret = w_type_unknown();
    m->id = p->program->next_method_id++;
    m->is_static = is_static;

    if (w_match(p, T_CONSTRUCT)) {
        if (is_static)
            w_error(start->line, start->col, "'static' cannot be used on a constructor");
        const WToken *name = w_peek(p);
        w_expect(p, T_IDENT, "a constructor name after 'construct'");
        m->kind = WM_CTOR;
        m->name = w_tok_text(p->arena, name);
    } else if (p->native_mode && w_is_operator_token(w_peek(p)->kind)) {
        const WToken *op = w_take(p);
        m->name = w_tok_text(p->arena, op);
        m->kind = WM_METHOD;
        if (w_at(p, T_LBRACE)) {
            /* Prefix operator expression body: `- { expr }`. */
            w_expect(p, T_LBRACE, "'{'");
            const WToken *at = w_peek(p);
            WExpr *expr = w_parse_expression(p);
            w_expect(p, T_RBRACE, "'}' after operator expression");
            WStmt *ret = w_new_stmt(p, WS_RETURN, at);
            ret->as.ret = expr;
            WStmt *block = w_new_stmt(p, WS_BLOCK, start);
            block->as.block.items = (WStmt **)w_alloc(p->arena, sizeof(WStmt *));
            block->as.block.items[0] = ret;
            block->as.block.n = 1;
            m->nparams = 0;
            m->body = block;
            return m;
        }
    } else {
        const WToken *name = w_peek(p);
        if (name->kind != T_IDENT)
            w_error(name->line, name->col,
                    "operator methods are outside the supported Wren subset");
        w_take(p);
        m->name = w_tok_text(p->arena, name);
        if (w_at(p, T_ASSIGN)) {
            if (!p->native_mode)
                w_error(w_peek(p)->line, w_peek(p)->col,
                        "setters are outside the supported Wren subset; assign through a method");
            w_take(p);
            m->kind = WM_SETTER;
        } else if (w_at(p, T_LBRACE)) {
            m->kind = WM_GETTER;
        } else {
            m->kind = WM_METHOD;
        }
        if (m->kind != WM_SETTER && !w_at(p, T_LPAREN) && !w_at(p, T_LBRACE))
            w_error(w_peek(p)->line, w_peek(p)->col,
                    "expected '(' or '{' after method name");
    }

    if (m->kind != WM_GETTER) {
        w_expect(p, T_LPAREN, "'(' after method name");
        WParam params[64];
        int np = 0;
        if (!w_at(p, T_RPAREN)) {
            for (;;) {
                const WToken *pn = w_peek(p);
                w_expect(p, T_IDENT, "a parameter name");
                if (np >= (int)(sizeof(params) / sizeof(params[0])))
                    w_error(pn->line, pn->col, "too many method parameters");
                params[np].name = w_tok_text(p->arena, pn);
                params[np].local = w_new_local(p, pn, pn->line, pn->col);
                params[np].line = pn->line;
                params[np].col = pn->col;
                np++;
                if (!w_match(p, T_COMMA)) break;
            }
        }
        w_expect(p, T_RPAREN, "')' after parameter list");
        if (m->kind == WM_SETTER && np != 1)
            w_error(m->line, m->col, "a setter must take exactly one parameter");
        m->nparams = np;
        if (np) {
            m->params = (WParam *)w_alloc(p->arena, (size_t)np * sizeof(WParam));
            memcpy(m->params, params, (size_t)np * sizeof(WParam));
        }
        if (p->native_mode && m->kind != WM_CTOR && w_at(p, T_LBRACE)) {
            const WToken *open = w_peek(p);
            const WToken *first = &p->tokens[(p->pos + 1 < p->count) ? p->pos + 1 : p->count - 1];
            if (first->line == open->line && first->kind != T_RETURN && first->kind != T_RBRACE) {
                w_take(p); /* { */
                const WToken *at = w_peek(p);
                WExpr *expr = w_parse_expression(p);
                w_expect(p, T_RBRACE, "'}' after expression body");
                WStmt *ret = w_new_stmt(p, WS_RETURN, at);
                ret->as.ret = expr;
                WStmt *block = w_new_stmt(p, WS_BLOCK, open);
                block->as.block.items = (WStmt **)w_alloc(p->arena, sizeof(WStmt *));
                block->as.block.items[0] = ret;
                block->as.block.n = 1;
                m->body = block;
            } else {
                m->body = w_parse_block(p);
            }
        } else {
            m->body = w_parse_block(p);
        }
    } else {
        w_expect(p, T_LBRACE, "'{'");
        m->getter_expr = w_parse_expression(p);
        w_expect(p, T_RBRACE, "'}' after getter expression");
    }
    return m;
}

static WStmt *w_parse_class_stmt(WParser *p) {
    const WToken *kw = w_peek(p);
    w_expect(p, T_CLASS, "'class'");
    const WToken *name = w_peek(p);
    w_expect(p, T_IDENT, "a class name");
    char *parent_name = NULL;
    if (w_at(p, T_IS)) {
        if (!p->native_mode)
            w_error(w_peek(p)->line, w_peek(p)->col,
                    "inheritance is outside the supported Wren subset");
        w_take(p);
        const WToken *pn = w_peek(p);
        w_expect(p, T_IDENT, "a superclass name after 'is'");
        parent_name = w_tok_text(p->arena, pn);
    }
    WClass *c = (WClass *)w_alloc(p->arena, sizeof(*c));
    c->name = w_tok_text(p->arena, name);
    c->parent_name = parent_name;
    c->line = name->line;
    c->col = name->col;
    c->id = p->program->nclasses;
    w_expect(p, T_LBRACE, "'{' after class name");
    while (!w_at(p, T_RBRACE)) {
        if (w_at(p, T_EOF))
            w_error(c->line, c->col, "unterminated class '%s'", c->name);
        if (w_match(p, T_SEMI)) continue;
        if (w_at(p, T_FOREIGN))
            w_error(w_peek(p)->line, w_peek(p)->col,
                    "foreign classes and methods are outside the supported Wren subset");
        bool is_static = w_match(p, T_STATIC);
        if (w_at(p, T_FOREIGN))
            w_error(w_peek(p)->line, w_peek(p)->col,
                    "foreign methods are outside the supported Wren subset");
        WMethod *m = w_parse_method(p, c, is_static);
        w_class_add_method(p, c, m);
    }
    w_expect(p, T_RBRACE, "'}' after class body");
    w_program_add_class(p, c);
    WStmt *s = w_new_stmt(p, WS_CLASS, kw);
    s->as.cls = c;
    return s;
}

static WProgram *w_parse_mode(const char *src, WArena *arena, bool native_mode) {
    WToken *tokens = NULL;
    int ntokens = 0;
    w_lex(src, arena, &tokens, &ntokens);

    WProgram *pr = (WProgram *)w_alloc(arena, sizeof(*pr));
    WParser p;
    memset(&p, 0, sizeof(p));
    p.arena = arena;
    p.program = pr;
    p.tokens = tokens;
    p.count = ntokens;
    p.native_mode = native_mode;

    while (!w_at(&p, T_EOF)) {
        if (w_match(&p, T_SEMI)) continue;
        WStmt *s;
        if (w_at(&p, T_CLASS)) {
            s = w_parse_class_stmt(&p);
        } else if (w_at(&p, T_IMPORT)) {
            w_error(w_peek(&p)->line, w_peek(&p)->col,
                    "modules and import are outside the supported Wren subset");
        } else {
            s = w_parse_statement_internal(&p);
        }
        w_program_add_stmt(&p, s);
    }
    free(tokens);
    return pr;
}

static inline WProgram *w_parse(const char *src, WArena *arena) {
    return w_parse_mode(src, arena, false);
}
