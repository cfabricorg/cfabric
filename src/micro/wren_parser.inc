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

static void w_skip_lines(WParser *p) {
    if (!p->native_mode) return;
    while (w_at(p, T_LINE)) w_take(p);
}

static bool w_match_lines(WParser *p) {
    if (!p->native_mode || !w_at(p, T_LINE)) return false;
    w_skip_lines(p);
    return true;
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
    e->native_resume_pc = -1;
    return e;
}

static WStmt *w_new_stmt(WParser *p, WStmtKind kind, const WToken *t) {
    WStmt *s = (WStmt *)w_alloc(p->arena, sizeof(*s));
    s->kind = kind;
    s->line = t->line;
    s->col = t->col;
    return s;
}

static void w_name_too_long(WParser *p, const WToken *name, const char *kind) {
    if (p->native_mode && w_native_diag)
        w_error_collect(name->line, name->col,
                        "%s name cannot be longer than 64 characters.", kind);
    else
        w_error(name->line, name->col,
                "%s name cannot be longer than 64 characters.", kind);
}

static WLocal *w_new_local(WParser *p, const WToken *name, int line, int col) {
    if (name->len > 64)
        w_name_too_long(p, name, "Variable");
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

typedef struct WAttrList WAttrList;
static WExpr *w_parse_expression(WParser *p);
static WExpr *w_parse_unary(WParser *p);
static WStmt *w_parse_statement_internal(WParser *p);
static WStmt *w_parse_class_stmt(WParser *p, WAttrList *class_attrs, bool nested);
static WStmt *w_parse_import_stmt(WParser *p, bool nested);
static WExpr *w_parse_interpolated_string(WParser *p, const WToken *t);
static WExpr *w_parse_closure_expr(WParser *p, const WToken *at);

static bool w_can_start_expr(WTokenKind k) {
    switch (k) {
        case T_IDENT: case T_INT: case T_FLOAT: case T_STRING:
        case T_TRUE: case T_FALSE: case T_NULL: case T_THIS:
        case T_LPAREN: case T_BANG: case T_MINUS: case T_PLUS: case T_TILDE:
        case T_LBRACKET: case T_LBRACE:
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
    w_skip_lines(p);
    if (!w_at(p, T_RPAREN)) {
        for (;;) {
            w_skip_lines(p);
            if (n >= (int)(sizeof(args) / sizeof(args[0])))
                w_error(w_peek(p)->line, w_peek(p)->col, "too many call arguments");
            args[n++] = w_parse_expression(p);
            if (!w_match(p, T_COMMA)) break;
        }
    }
    w_skip_lines(p);
    w_expect(p, T_RPAREN, "')' after call arguments");
    call->as.call.nargs = n;
    if (n) {
        call->as.call.args = (WExpr **)w_alloc(p->arena, (size_t)n * sizeof(WExpr *));
        memcpy(call->as.call.args, args, (size_t)n * sizeof(WExpr *));
    }
    return call;
}

static bool w_raw_has_interp(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '\\') { i++; continue; }
        if (s[i] == '%' && i + 1 < n && s[i + 1] == '(') return true;
    }
    return false;
}

static char *w_decode_raw_segment(WArena *a, const char *s, size_t n, int line, int col,
                                  size_t *out_len) {
    char *out = (char *)w_alloc(a, n + 1);
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c != '\\') { out[o++] = c; continue; }
        if (++i >= n) w_error(line, col, "unterminated escape in string");
        char e = s[i];
        switch (e) {
            case 'n': out[o++] = '\n'; break;
            case 't': out[o++] = '\t'; break;
            case 'r': out[o++] = '\r'; break;
            case 'b': out[o++] = '\b'; break;
            case 'f': out[o++] = '\f'; break;
            case 'v': out[o++] = '\v'; break;
            case '0': out[o++] = '\0'; break;
            case '%': out[o++] = '%'; break;
            case '"': out[o++] = '"'; break;
            case '\\': out[o++] = '\\'; break;
            case 'x': {
                int a1 = (i + 1 < n) ? w_hex_digit(s[i + 1]) : -1;
                int b1 = (i + 2 < n) ? w_hex_digit(s[i + 2]) : -1;
                if (a1 < 0 || b1 < 0) w_error(line, col, "invalid \\x escape");
                out[o++] = (char)((a1 << 4) | b1);
                i += 2;
                break;
            }
            case 'u': {
                if (i + 4 >= n) w_error(line, col, "invalid \\u escape");
                unsigned cp = w_parse_hex_escape(s + i + 1, 4, line, col);
                w_utf8_append(out, &o, cp);
                i += 4;
                break;
            }
            case 'U': {
                if (i + 8 >= n) w_error(line, col, "invalid \\U escape");
                unsigned cp = w_parse_hex_escape(s + i + 1, 8, line, col);
                w_utf8_append(out, &o, cp);
                i += 8;
                break;
            }
            default:
                w_error(line, col, "unsupported string escape '\\%c'", e);
        }
    }
    out[o] = '\0';
    if (out_len) *out_len = o;
    return out;
}

static void w_raw_advance_pos(const char *raw, size_t upto, int *line, int *col) {
    for (size_t i = 0; i < upto; i++) {
        if (raw[i] == '\n') { (*line)++; *col = 1; }
        else (*col)++;
    }
}

static WExpr *w_parse_interp_subexpr(WParser *p, const char *text, size_t len,
                                     int line, int col, const WToken *owner) {
    char *copy = w_strndup(p->arena, text, len);
    WToken *tokens = NULL;
    int ntokens = 0;
    w_lex(copy, p->arena, &tokens, &ntokens, true, false);
    for (int i = 0; i < ntokens; i++) {
        int ol = tokens[i].line;
        if (ol == 1) tokens[i].col += col - 1;
        tokens[i].line += line - 1;
    }
    WParser sp;
    memset(&sp, 0, sizeof(sp));
    sp.arena = p->arena;
    sp.program = p->program;
    sp.tokens = tokens;
    sp.count = ntokens;
    sp.native_mode = true;
    sp.interp_depth = p->interp_depth;
    WExpr *e = w_parse_expression(&sp);
    if (w_peek(&sp)->kind != T_EOF)
        w_error(owner->line, owner->col, "unexpected token in string interpolation");
    free(tokens);
    return e;
}

static WExpr *w_interp_append(WParser *p, WExpr *left, WExpr *right,
                              int line, int col) {
    if (!left) return right;
    WExpr *b = (WExpr *)w_alloc(p->arena, sizeof(WExpr));
    b->kind = WE_BINARY;
    b->line = line;
    b->col = col;
    b->type = w_type_unknown();
    b->as.binary.op = WB_ADD;
    b->as.binary.left = left;
    b->as.binary.right = right;
    return b;
}

static WExpr *w_parse_interpolated_string(WParser *p, const WToken *t) {
    const char *raw = t->text;
    size_t len = t->len;
    WExpr *result = NULL;
    size_t i = 0, seg = 0;
    int cur_line = t->line, cur_col = t->col + 1;
    while (i < len) {
        if (raw[i] == '\\') { i += 2; continue; }
        if (raw[i] == '%' && i + 1 < len && raw[i + 1] == '(') {
            if (i > seg) {
                int l = cur_line, c = cur_col;
                size_t slen = 0;
                char *sval = w_decode_raw_segment(p->arena, raw + seg, i - seg, l, c, &slen);
                int sl = t->line, sc = t->col;
                w_raw_advance_pos(raw, seg, &sl, &sc);
                WExpr *lit = (WExpr *)w_alloc(p->arena, sizeof(WExpr));
                lit->kind = WE_STRING;
                lit->line = sl;
                lit->col = sc;
                lit->type = w_type_unknown();
                lit->as.sval = sval;
                lit->slen = slen;
                result = w_interp_append(p, result, lit, sl, sc);
            }
            size_t expr_start = i + 2;
            size_t after = w_scan_interp_expr(raw, len, expr_start);
            if (after > len)
                w_error(p->tokens[p->count - 1].line, 1,
                        "unterminated string interpolation");
            size_t expr_end = after - 1;
            while (expr_start < expr_end && isspace((unsigned char)raw[expr_start])) expr_start++;
            while (expr_end > expr_start && isspace((unsigned char)raw[expr_end - 1])) expr_end--;
            if (expr_start == expr_end)
                w_error(p->tokens[p->count - 1].line, 1,
                        "empty string interpolation expression");
            int el = t->line, ec = t->col + 1;
            w_raw_advance_pos(raw, expr_start, &el, &ec);
            if (p->interp_depth >= 8)
                w_error(t->line, t->col, "Interpolation may only nest 8 levels deep.");
            p->interp_depth++;
            WExpr *expr = w_parse_interp_subexpr(p, raw + expr_start,
                                                 expr_end - expr_start, el, ec, t);
            p->interp_depth--;
            WExpr *getter = w_new_expr(p, WE_MEMBER, t);
            getter->line = el;
            getter->col = ec;
            getter->as.member.obj = expr;
            getter->as.member.name = w_strdup(p->arena, "toString");
            result = w_interp_append(p, result, getter, el, ec);
            i = after;
            seg = after;
            continue;
        }
        i++;
    }
    if (seg < len) {
        int sl = t->line, sc = t->col;
        w_raw_advance_pos(raw, seg, &sl, &sc);
        size_t slen = 0;
        char *sval = w_decode_raw_segment(p->arena, raw + seg, len - seg, sl, sc, &slen);
        WExpr *lit = (WExpr *)w_alloc(p->arena, sizeof(WExpr));
        lit->kind = WE_STRING;
        lit->line = sl;
        lit->col = sc;
        lit->type = w_type_unknown();
        lit->as.sval = sval;
        lit->slen = slen;
        result = w_interp_append(p, result, lit, sl, sc);
    }
    if (!result) {
        WExpr *empty = w_new_expr(p, WE_STRING, t);
        empty->as.sval = w_strdup(p->arena, "");
        empty->slen = 0;
        return empty;
    }
    return result;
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
            if (w_raw_has_interp(t->text, t->len)) {
                if (!p->native_mode)
                    w_error(t->line, t->col,
                            "string interpolation is outside the supported Wren subset");
                return w_parse_interpolated_string(p, t);
            }
            e = w_new_expr(p, WE_STRING, t);
            e->as.sval = t->sval;
            e->slen = t->slen;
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
            if (p->native_mode) e->parenthesized = true;
            return e;
        case T_LBRACKET: {
            if (!p->native_mode)
                w_error(t->line, t->col, "list literals are outside the supported Wren subset");
            e = w_new_expr(p, WE_LIST, t);
            WExpr **items = NULL;
            int n = 0, cap = 0;
            if (!p->native_mode) {
                if (!w_at(p, T_RBRACKET)) {
                    for (;;) {
                        if (n == cap) {
                            int ncap = cap ? cap * 2 : 4;
                            items = (WExpr **)w_array_grow(p->arena, items,
                                                           (size_t)n, (size_t)ncap,
                                                           sizeof(WExpr *));
                            cap = ncap;
                        }
                        items[n++] = w_parse_expression(p);
                        if (!w_match(p, T_COMMA)) break;
                        if (w_at(p, T_RBRACKET)) break;
                    }
                }
            } else {
                for (;;) {
                    w_skip_lines(p);
                    if (w_at(p, T_RBRACKET)) break;
                    if (n == cap) {
                        int ncap = cap ? cap * 2 : 4;
                        items = (WExpr **)w_array_grow(p->arena, items,
                                                       (size_t)n, (size_t)ncap,
                                                       sizeof(WExpr *));
                        cap = ncap;
                    }
                    items[n++] = w_parse_expression(p);
                    if (!w_match(p, T_COMMA)) break;
                }
                w_skip_lines(p);
            }
            w_expect(p, T_RBRACKET, "']' after list literal");
            e->as.list.items = items;
            e->as.list.count = n;
            return e;
        }
        case T_LBRACE: {
            if (!p->native_mode)
                w_error(t->line, t->col, "map literals are outside the supported Wren subset");
            e = w_new_expr(p, WE_MAP, t);
            WExpr **keys = NULL, **vals = NULL;
            int n = 0, cap = 0;
            if (!p->native_mode) {
                if (!w_at(p, T_RBRACE)) {
                    for (;;) {
                        if (n == cap) {
                            int ncap = cap ? cap * 2 : 4;
                            keys = (WExpr **)w_array_grow(p->arena, keys,
                                                          (size_t)n, (size_t)ncap,
                                                          sizeof(WExpr *));
                            vals = (WExpr **)w_array_grow(p->arena, vals,
                                                          (size_t)n, (size_t)ncap,
                                                          sizeof(WExpr *));
                            cap = ncap;
                        }
                        keys[n] = w_parse_unary(p);
                        w_expect(p, T_COLON, "':' in map literal");
                        vals[n] = w_parse_expression(p);
                        n++;
                        if (!w_match(p, T_COMMA)) break;
                        if (w_at(p, T_RBRACE)) break;
                    }
                }
            } else {
                for (;;) {
                    w_skip_lines(p);
                    if (w_at(p, T_RBRACE)) break;
                    if (n == cap) {
                        int ncap = cap ? cap * 2 : 4;
                        keys = (WExpr **)w_array_grow(p->arena, keys,
                                                      (size_t)n, (size_t)ncap,
                                                      sizeof(WExpr *));
                        vals = (WExpr **)w_array_grow(p->arena, vals,
                                                      (size_t)n, (size_t)ncap,
                                                      sizeof(WExpr *));
                        cap = ncap;
                    }
                    keys[n] = w_parse_unary(p);
                    w_expect(p, T_COLON, "':' in map literal");
                    w_skip_lines(p);
                    vals[n] = w_parse_expression(p);
                    n++;
                    if (!w_match(p, T_COMMA)) break;
                }
                w_skip_lines(p);
            }
            w_expect(p, T_RBRACE, "'}' after map literal");
            e->as.map.keys = keys;
            e->as.map.vals = vals;
            e->as.map.count = n;
            return e;
        }
        default:
            w_error(t->line, t->col, "expected an expression");
    }
}

static WExpr *w_parse_postfix(WParser *p) {
    WExpr *e = w_parse_primary(p);
    for (;;) {
        if (p->native_mode && w_at(p, T_LINE) &&
            p->tokens[(p->pos + 1 < p->count) ? p->pos + 1 : p->count - 1].kind == T_DOT) {
            w_take(p);
        }
        if (w_at(p, T_DOT)) {
            const WToken *dot = w_take(p);
            w_skip_lines(p);
            const WToken *name = w_peek(p);
            if (name->kind != T_IDENT && name->kind != T_IS) {
                w_error(name->line, name->col,
                        "expected a method or getter name after '.'");
            }
            if (name->kind == T_IDENT && name->len > 64)
                w_name_too_long(p, name, "Method");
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
            if (!p->native_mode)
                w_error(at->line, at->col, "indexing and subscript methods are outside the supported Wren subset");
            w_take(p);
            WExpr *indices[64];
            int nindices = 0;
            w_skip_lines(p);
            if (w_at(p, T_RBRACKET)) {
                const WToken *rb = w_take(p);
                w_error_collect(rb->line, rb->col, "expected an expression");
                w_skip_lines(p);
                w_expect(p, T_RBRACKET, "']' after index");
            }
            if (!p->native_mode) {
                for (;;) {
                    if (nindices >= 16)
                        w_error(w_peek(p)->line, w_peek(p)->col,
                                "Methods cannot have more than 16 parameters.");
                    indices[nindices++] = w_parse_expression(p);
                    if (!w_match(p, T_COMMA)) break;
                }
            } else {
                bool index_limit_reported = false;
                for (;;) {
                    w_skip_lines(p);
                    if (nindices >= 16) {
                        if (!index_limit_reported) {
                            w_error_collect(w_peek(p)->line, w_peek(p)->col,
                                            "Methods cannot have more than 16 parameters.");
                            index_limit_reported = true;
                        }
                        (void)w_parse_expression(p);
                    } else {
                        indices[nindices++] = w_parse_expression(p);
                    }
                    if (!w_match(p, T_COMMA)) break;
                }
                w_skip_lines(p);
            }
            w_expect(p, T_RBRACKET, "']' after index");
            WExpr *ix = w_new_expr(p, WE_INDEX, at);
            ix->as.index.obj = e;
            ix->as.index.nindices = nindices;
            ix->as.index.indices = (WExpr **)w_alloc(p->arena,
                                                      (size_t)nindices * sizeof(WExpr *));
            memcpy(ix->as.index.indices, indices, (size_t)nindices * sizeof(WExpr *));
            e = ix;
        } else if (p->native_mode && w_at(p, T_LBRACE) &&
                   p->pos > 0 && p->tokens[p->pos - 1].line == w_peek(p)->line &&
                   (e->kind == WE_CALL || e->kind == WE_VAR || e->kind == WE_MEMBER)) {
            const WToken *at = w_peek(p);
            WExpr *fn = w_parse_closure_expr(p, at);
            if (e->kind == WE_CALL) {
                int n = e->as.call.nargs;
                WExpr **args = (WExpr **)w_alloc(p->arena,
                                                 (size_t)(n + 1) * sizeof(WExpr *));
                if (n) memcpy(args, e->as.call.args, (size_t)n * sizeof(WExpr *));
                args[n] = fn;
                e->as.call.args = args;
                e->as.call.nargs = n + 1;
            } else {
                WExpr *call = w_new_expr(p, WE_CALL, at);
                call->as.call.callee = e;
                WExpr **args = (WExpr **)w_alloc(p->arena, sizeof(WExpr *));
                args[0] = fn;
                call->as.call.args = args;
                call->as.call.nargs = 1;
                e = call;
            }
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
        w_skip_lines(p);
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
        w_skip_lines(p);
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
        w_skip_lines(p);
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
        w_skip_lines(p);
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
        w_skip_lines(p);
        e = w_bin(p, op, e, w_parse_range(p), t);
    }
    return e;
}

static WExpr *w_parse_bitand(WParser *p) {
    WExpr *e = w_parse_shift(p);
    while (w_at(p, T_AMP)) {
        const WToken *t = w_take(p);
        w_skip_lines(p);
        e = w_bin(p, WB_BITAND, e, w_parse_shift(p), t);
    }
    return e;
}

static WExpr *w_parse_bitxor(WParser *p) {
    WExpr *e = w_parse_bitand(p);
    while (w_at(p, T_CARET)) {
        const WToken *t = w_take(p);
        w_skip_lines(p);
        e = w_bin(p, WB_BITXOR, e, w_parse_bitand(p), t);
    }
    return e;
}

static WExpr *w_parse_bitor(WParser *p) {
    WExpr *e = w_parse_bitxor(p);
    while (w_at(p, T_PIPE)) {
        const WToken *t = w_take(p);
        w_skip_lines(p);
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
        else if (t->kind == T_IS) {
            if (!p->native_mode)
                w_error(t->line, t->col, "'is' type tests and inheritance are outside the supported Wren subset");
            op = WB_IS;
        } else break;
        w_take(p);
        w_skip_lines(p);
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
        w_skip_lines(p);
        e = w_bin(p, op, e, w_parse_comparison(p), t);
    }
    return e;
}

static WExpr *w_parse_and(WParser *p) {
    WExpr *e = w_parse_equality(p);
    while (w_at(p, T_ANDAND)) {
        const WToken *t = w_take(p);
        w_skip_lines(p);
        e = w_bin(p, WB_AND, e, w_parse_equality(p), t);
    }
    return e;
}

static WExpr *w_parse_or(WParser *p) {
    WExpr *e = w_parse_and(p);
    while (w_at(p, T_OROR)) {
        const WToken *t = w_take(p);
        w_skip_lines(p);
        e = w_bin(p, WB_OR, e, w_parse_and(p), t);
    }
    return e;
}

static WExpr *w_parse_assignment(WParser *p);

static WExpr *w_parse_assign_tail(WParser *p, WExpr *e) {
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
    if (p->native_mode && e->parenthesized)
        w_error(t->line, t->col, "cannot assign to a parenthesized expression");
    if (e->kind == WE_INDEX && e->as.index.nindices >= 16)
        w_error(t->line, t->col,
                "Methods cannot have more than 16 parameters.");
    w_take(p);
    w_skip_lines(p);
    WExpr *a = w_new_expr(p, compound ? WE_COMPOUND : WE_ASSIGN, t);
    a->as.assign.target = e;
    a->as.assign.op = op;
    a->as.assign.compound = compound;
    a->as.assign.value = w_parse_assignment(p);
    return a;
}

static WExpr *w_parse_ternary_then(WParser *p) {
    /* The then branch binds above '?:' (as in Wren) but still allows an
     * assignment expression at its top level. */
    return w_parse_assign_tail(p, w_parse_or(p));
}

static WExpr *w_parse_ternary(WParser *p) {
    WExpr *e = w_parse_or(p);
    if (w_at(p, T_QUESTION)) {
        const WToken *q = w_take(p);
        w_skip_lines(p);
        WExpr *t = w_new_expr(p, WE_TERNARY, q);
        t->as.ternary.cond = e;
        t->as.ternary.then_e = w_parse_ternary_then(p);
        w_expect(p, T_COLON, "':' in conditional expression");
        w_skip_lines(p);
        t->as.ternary.else_e = w_parse_expression(p);
        return t;
    }
    return e;
}

static WExpr *w_parse_assignment(WParser *p) {
    return w_parse_assign_tail(p, w_parse_ternary(p));
}

static WExpr *w_parse_expression(WParser *p) {
    return w_parse_assignment(p);
}

static WStmt *w_parse_block_after_open(WParser *p, const WToken *open) {
    WStmt *block = w_new_stmt(p, WS_BLOCK, open);
    if (p->native_mode) {
        if (w_at(p, T_RBRACE)) {
            block->native_end_line = w_peek(p)->line;
            w_take(p);
            return block;
        }
        if (w_match_lines(p)) {
            if (w_at(p, T_RBRACE)) {
                block->native_end_line = w_peek(p)->line;
                w_take(p);
                return block;
            }
            while (!w_at(p, T_RBRACE)) {
                if (w_at(p, T_EOF))
                    w_error(open->line, open->col, "unterminated block (missing '}')");
                WStmt *s = w_parse_statement_internal(p);
                w_block_add(p, block, s);
                if (!w_at(p, T_LINE)) {
                    const WToken *t = w_peek(p);
                    w_error(t->line, t->col, "expected newline after statement");
                }
                w_skip_lines(p);
            }
            block->native_end_line = w_peek(p)->line;
            w_expect(p, T_RBRACE, "'}'");
            return block;
        }
        /* No newline after '{': single-expression block. */
        WStmt *s = w_new_stmt(p, WS_EXPR, w_peek(p));
        s->as.expr.expr = w_parse_expression(p);
        w_block_add(p, block, s);
        block->native_end_line = w_peek(p)->line;
        w_expect(p, T_RBRACE, "'}' after expression block");
        return block;
    }
    while (!w_at(p, T_RBRACE)) {
        if (w_at(p, T_EOF))
            w_error(open->line, open->col, "unterminated block (missing '}')");
        if (w_match(p, T_SEMI)) continue;
        /* Parse one statement through the shared statement parser. */
        WStmt *s = w_parse_statement_internal(p);
        w_block_add(p, block, s);
    }
    block->native_end_line = w_peek(p)->line;
    w_expect(p, T_RBRACE, "'}'");
    return block;
}

static WStmt *w_parse_block(WParser *p) {
    const WToken *open = w_peek(p);
    w_expect(p, T_LBRACE, "'{'");
    return w_parse_block_after_open(p, open);
}

static void w_program_add_closure(WParser *p, WClosure *cl) {
    WProgram *pr = p->program;
    if (pr->nclosures == pr->capclosures) {
        int ncap = pr->capclosures ? pr->capclosures * 2 : 8;
        pr->closures = (WClosure **)w_array_grow(p->arena, pr->closures,
                                                 (size_t)pr->nclosures,
                                                 (size_t)ncap,
                                                 sizeof(WClosure *));
        pr->capclosures = ncap;
    }
    pr->closures[pr->nclosures++] = cl;
}

static WExpr *w_parse_closure_expr(WParser *p, const WToken *at) {
    w_expect(p, T_LBRACE, "'{'");
    WClosure *cl = (WClosure *)w_alloc(p->arena, sizeof(*cl));
    cl->id = p->program->next_closure_id++;
    cl->line = at->line;
    cl->col = at->col;
    w_program_add_closure(p, cl);

    WParam params[64];
    int np = 0;
    if (w_match(p, T_PIPE)) {
        if (!w_at(p, T_PIPE)) {
            for (;;) {
                w_skip_lines(p);
                const WToken *pn = w_peek(p);
                w_expect(p, T_IDENT, "a parameter name");
                if (np >= 16)
                    w_error(pn->line, pn->col,
                            "Methods cannot have more than 16 parameters.");
                params[np].name = w_tok_text(p->arena, pn);
                params[np].local = w_new_local(p, pn, pn->line, pn->col);
                params[np].line = pn->line;
                params[np].col = pn->col;
                np++;
                if (!w_match(p, T_COMMA)) break;
            }
        }
        w_expect(p, T_PIPE, "'|' after function parameters");
    }
    cl->nparams = np;
    if (np) {
        cl->params = (WParam *)w_alloc(p->arena, (size_t)np * sizeof(WParam));
        memcpy(cl->params, params, (size_t)np * sizeof(WParam));
    }

    if (w_at(p, T_RBRACE)) {
        w_take(p);
        cl->body = w_new_stmt(p, WS_BLOCK, at);
    } else if (p->native_mode) {
        if (w_at(p, T_LINE)) {
            cl->body = w_parse_block_after_open(p, at);
        } else {
            const WToken *first = w_peek(p);
            WExpr *expr = w_parse_expression(p);
            w_expect(p, T_RBRACE, "'}' after function body");
            WStmt *block = w_new_stmt(p, WS_BLOCK, at);
            WStmt *ret = w_new_stmt(p, WS_RETURN, first);
            ret->as.ret = expr;
            block->as.block.items = (WStmt **)w_alloc(p->arena, sizeof(WStmt *));
            block->as.block.items[0] = ret;
            block->as.block.n = 1;
            cl->body = block;
        }
    } else {
        const WToken *prev = &p->tokens[p->pos - 1];
        const WToken *first = w_peek(p);
        if (first->line == prev->line && first->kind != T_RETURN &&
            w_can_start_expr(first->kind)) {
            WExpr *expr = w_parse_expression(p);
            w_expect(p, T_RBRACE, "'}' after function body");
            WStmt *block = w_new_stmt(p, WS_BLOCK, at);
            WStmt *ret = w_new_stmt(p, WS_RETURN, first);
            ret->as.ret = expr;
            block->as.block.items = (WStmt **)w_alloc(p->arena, sizeof(WStmt *));
            block->as.block.items[0] = ret;
            block->as.block.n = 1;
            cl->body = block;
        } else {
            cl->body = w_parse_block_after_open(p, at);
        }
    }
    WExpr *e = w_new_expr(p, WE_FN, at);
    e->as.fn = cl;
    return e;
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
            if (p->native_mode && name->len > 0 && name->text[0] == '_')
                w_error(name->line, name->col,
                        "field names starting with '_' cannot be used as variables");
            WStmt *s = w_new_stmt(p, WS_VAR, t);
            s->as.var.local = w_new_local(p, name, name->line, name->col);
            if (w_match(p, T_ASSIGN)) {
                w_skip_lines(p);
                s->as.var.init = w_parse_expression(p);
            } else
                s->as.var.init = w_new_expr(p, WE_NULL, name);
            if (!p->native_mode) w_match(p, T_SEMI);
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
            w_skip_lines(p);
            WExpr *range = w_parse_expression(p);
            w_expect(p, T_RPAREN, "')' after for range");
            WStmt *s = w_new_stmt(p, WS_FOR, t);
            s->as.fors.local = w_new_local(p, var, var->line, var->col);
            if (range->kind == WE_BINARY &&
                (range->as.binary.op == WB_RANGE ||
                 range->as.binary.op == WB_RANGE_EXCL)) {
                s->as.fors.start = range->as.binary.left;
                s->as.fors.end = range->as.binary.right;
                s->as.fors.exclusive = range->as.binary.op == WB_RANGE_EXCL;
            } else if (p->native_mode) {
                s->as.fors.collection = true;
                s->as.fors.iterable = range;
            } else {
                w_error(var->line, var->col,
                        "for loops in this Wren profile currently require an integer range (a..b)");
            }
            s->as.fors.body = w_parse_body(p);
            return s;
        }
        case T_BREAK: {
            w_take(p);
            if (!p->native_mode) w_match(p, T_SEMI);
            return w_new_stmt(p, WS_BREAK, t);
        }
        case T_CONTINUE: {
            w_take(p);
            if (!p->native_mode) w_match(p, T_SEMI);
            return w_new_stmt(p, WS_CONTINUE, t);
        }
        case T_RETURN: {
            w_take(p);
            WStmt *s = w_new_stmt(p, WS_RETURN, t);
            const WToken *next = w_peek(p);
            if (p->native_mode) {
                if (!w_at(p, T_RBRACE) && !w_at(p, T_EOF) && !w_at(p, T_LINE))
                    s->as.ret = w_parse_expression(p);
            } else if (!w_at(p, T_RBRACE) && !w_at(p, T_SEMI) && !w_at(p, T_EOF) &&
                       next->line == t->line && w_can_start_expr(next->kind)) {
                s->as.ret = w_parse_expression(p);
            }
            if (!p->native_mode) w_match(p, T_SEMI);
            return s;
        }
        case T_LBRACE:
            return w_parse_block(p);
        case T_IMPORT:
            if (p->native_mode)
                return w_parse_import_stmt(p, true);
            w_error(t->line, t->col,
                    "modules and import are outside the supported Wren subset");
        case T_CLASS:
            if (p->native_mode)
                return w_parse_class_stmt(p, NULL, true);
            w_error(t->line, t->col,
                    "class declarations are only supported at module scope in this Wren profile");
        default: {
            WStmt *s = w_new_stmt(p, WS_EXPR, t);
            s->as.expr.expr = w_parse_expression(p);
            if (!p->native_mode) w_match(p, T_SEMI);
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

static WMethod *w_parse_method(WParser *p, WClass *cls, bool is_static,
                               bool is_foreign) {
    const WToken *start = w_peek(p);
    WMethod *m = (WMethod *)w_alloc(p->arena, sizeof(*m));
    m->line = start->line;
    m->col = start->col;
    m->owner = cls;
    m->ret = w_type_unknown();
    m->id = p->program->next_method_id++;
    m->is_static = is_static;
    m->is_foreign = is_foreign;

    if (w_match(p, T_CONSTRUCT)) {
        if (is_static) {
            if (p->native_mode)
                w_error_collect(start->line, start->col,
                                "'static' cannot be used on a constructor");
            else
                w_error(start->line, start->col,
                        "'static' cannot be used on a constructor");
        }
        if (w_at(p, T_STATIC)) {
            const WToken *st = w_peek(p);
            if (p->native_mode) {
                w_take(p);
                w_error_collect(st->line, st->col,
                                "a constructor cannot be static");
            } else {
                w_error(st->line, st->col, "a constructor cannot be static");
            }
        }
        const WToken *name = w_peek(p);
        w_expect(p, T_IDENT, "a constructor name after 'construct'");
        if (name->len > 64)
            w_name_too_long(p, name, "Variable");
        m->kind = WM_CTOR;
        m->name = w_tok_text(p->arena, name);
    } else if (p->native_mode && w_at(p, T_LBRACKET)) {
        w_take(p); /* [ */
        w_skip_lines(p);
        WParam params[64];
        int np = 0;
        if (w_at(p, T_RBRACKET))
            w_error(w_peek(p)->line, w_peek(p)->col,
                    "subscript methods require at least one index parameter");
        for (;;) {
            w_skip_lines(p);
            const WToken *pn = w_peek(p);
            w_expect(p, T_IDENT, "a subscript parameter name");
            if (np >= 16)
                w_error(pn->line, pn->col,
                        "Methods cannot have more than 16 parameters.");
            params[np].name = w_tok_text(p->arena, pn);
            params[np].local = w_new_local(p, pn, pn->line, pn->col);
            params[np].line = pn->line;
            params[np].col = pn->col;
            np++;
            if (!w_match(p, T_COMMA)) break;
        }
        w_expect(p, T_RBRACKET, "']' after subscript parameters");
        bool subscript_setter = w_match(p, T_ASSIGN);
        if (subscript_setter) {
            w_expect(p, T_LPAREN, "'(' after '=' in subscript setter");
            const WToken *pn = w_peek(p);
            w_expect(p, T_IDENT, "a subscript setter parameter name");
            if (np >= 16)
                w_error(pn->line, pn->col,
                        "Methods cannot have more than 16 parameters.");
            params[np].name = w_tok_text(p->arena, pn);
            params[np].local = w_new_local(p, pn, pn->line, pn->col);
            params[np].line = pn->line;
            params[np].col = pn->col;
            np++;
            w_expect(p, T_RPAREN, "')' after subscript setter parameter");
            m->name = w_strdup(p->arena, "[]=");
        } else {
            m->name = w_strdup(p->arena, "[]");
        }
        m->kind = WM_METHOD;
        m->nparams = np;
        m->params = (WParam *)w_alloc(p->arena, (size_t)np * sizeof(WParam));
        memcpy(m->params, params, (size_t)np * sizeof(WParam));
        if (w_at(p, T_LBRACE) && p->native_mode) {
            const WToken *open = w_peek(p);
            const WToken *first = &p->tokens[(p->pos + 1 < p->count) ? p->pos + 1 : p->count - 1];
            if (first->kind != T_LINE && first->kind != T_RETURN &&
                first->kind != T_RBRACE) {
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
                return m;
            }
        }
        m->body = w_parse_block(p);
        return m;
    } else if (p->native_mode && w_is_operator_token(w_peek(p)->kind)) {
        const WToken *op = w_take(p);
        m->name = w_tok_text(p->arena, op);
        m->kind = WM_METHOD;
        if (w_at(p, T_LBRACE)) {
            /* Prefix operator expression body: `- { expr }`. */
            const WToken *open = w_peek(p);
            const WToken *first = &p->tokens[(p->pos + 1 < p->count) ? p->pos + 1 : p->count - 1];
            if (p->native_mode && (first->kind == T_LINE || first->kind == T_RBRACE)) {
                m->nparams = 0;
                m->body = w_parse_block(p);
                return m;
            }
            w_expect(p, T_LBRACE, "'{'");
            const WToken *at = w_peek(p);
            WExpr *expr = w_parse_expression(p);
            w_expect(p, T_RBRACE, "'}' after operator expression");
            WStmt *ret = w_new_stmt(p, WS_RETURN, at);
            ret->as.ret = expr;
            WStmt *block = w_new_stmt(p, WS_BLOCK, open);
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
        if (name->len > 64)
            w_name_too_long(p, name, "Method");
        m->name = w_tok_text(p->arena, name);
        if (w_at(p, T_ASSIGN)) {
            if (!p->native_mode)
                w_error(w_peek(p)->line, w_peek(p)->col,
                        "setters are outside the supported Wren subset; assign through a method");
            w_take(p);
            m->kind = WM_SETTER;
        } else if (is_foreign && !w_at(p, T_LPAREN) && !w_at(p, T_LBRACE)) {
            /* Foreign getter declarations have no body or parameter list. */
            m->kind = WM_GETTER;
        } else if (w_at(p, T_LBRACE)) {
            m->kind = WM_GETTER;
        } else {
            m->kind = WM_METHOD;
        }
        if (!is_foreign && m->kind != WM_SETTER &&
            !w_at(p, T_LPAREN) && !w_at(p, T_LBRACE)) {
            if (p->native_mode && w_native_diag) {
                const WToken *t = w_peek(p);
                w_native_lex_error_cap(t->line);
                w_error(t->line, t->col,
                        "expected '(' or '{' after method name");
            }
            w_error(w_peek(p)->line, w_peek(p)->col,
                    "expected '(' or '{' after method name");
        }
    }

    if (m->kind != WM_GETTER) {
        w_expect(p, T_LPAREN, "'(' after method name");
        w_skip_lines(p);
        WParam params[64];
        int np = 0;
        if (!w_at(p, T_RPAREN)) {
            for (;;) {
                w_skip_lines(p);
                const WToken *pn = w_peek(p);
                w_expect(p, T_IDENT, "a parameter name");
                if (np >= 16)
                    w_error(pn->line, pn->col,
                            "Methods cannot have more than 16 parameters.");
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
        if (is_foreign) {
            if (!p->native_mode)
                w_error(m->line, m->col,
                        "foreign classes and methods are outside the supported Wren subset");
            if (w_at(p, T_LBRACE))
                w_error(w_peek(p)->line, w_peek(p)->col,
                        "foreign method declarations cannot have a body");
            return m;
        }
        if (p->native_mode && m->kind != WM_CTOR && w_at(p, T_LBRACE)) {
            const WToken *open = w_peek(p);
            const WToken *first = &p->tokens[(p->pos + 1 < p->count) ? p->pos + 1 : p->count - 1];
            if (first->kind != T_LINE && first->kind != T_RETURN &&
                first->kind != T_RBRACE) {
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
        if (is_foreign)
            return m;
        const WToken *open = w_peek(p);
        w_expect(p, T_LBRACE, "'{'");
        if (w_at(p, T_RBRACE)) {
            w_take(p);
            m->getter_expr = w_new_expr(p, WE_NULL, start);
            return m;
        }
        if (p->native_mode) {
            if (w_at(p, T_LINE)) {
                m->body = w_parse_block_after_open(p, open);
                return m;
            }
            WExpr *expr = w_parse_expression(p);
            w_expect(p, T_RBRACE, "'}' after getter body");
            m->getter_expr = expr;
            return m;
        }
        uint16_t k = w_peek(p)->kind;
        bool stmt_body = (k == T_RETURN || k == T_VAR || k == T_IF ||
                          k == T_WHILE || k == T_FOR || k == T_BREAK ||
                          k == T_CONTINUE || k == T_CLASS || k == T_IMPORT);
        if (!stmt_body) {
            int saved = p->pos;
            WExpr *expr = w_parse_expression(p);
            if (w_at(p, T_RBRACE)) {
                w_take(p);
                m->getter_expr = expr;
                return m;
            }
            p->pos = saved;
        }
        m->body = w_parse_block_after_open(p, open);
    }
    return m;
}

typedef struct WAttrEntry {
    char *group;   /* NULL for ungrouped attributes */
    char *key;
    WExpr *value;
    int line, col;
} WAttrEntry;

struct WAttrList {
    WAttrEntry *items;
    int n, cap;
    int seen;
    int line, col;
};

typedef struct WAttrMethod {
    char *key;
    WExpr *map;
} WAttrMethod;

static WExpr *w_attr_new_expr(WParser *p, WExprKind kind, int line, int col) {
    WToken t;
    memset(&t, 0, sizeof(t));
    t.line = line;
    t.col = col;
    return w_new_expr(p, kind, &t);
}

static WExpr *w_attr_string_expr(WParser *p, const char *s, size_t len,
                                 int line, int col) {
    WExpr *e = w_attr_new_expr(p, WE_STRING, line, col);
    e->as.sval = w_strndup(p->arena, s, len);
    e->slen = len;
    return e;
}

static WExpr *w_attr_null_expr(WParser *p, int line, int col) {
    return w_attr_new_expr(p, WE_NULL, line, col);
}

static WExpr *w_take_lit_token(WParser *p, const WToken *t) {
    WExpr *e = NULL;
    switch (t->kind) {
        case T_TRUE:
            e = w_attr_new_expr(p, WE_BOOL, t->line, t->col);
            e->as.bval = true;
            break;
        case T_FALSE:
            e = w_attr_new_expr(p, WE_BOOL, t->line, t->col);
            e->as.bval = false;
            break;
        case T_NULL:
            e = w_attr_null_expr(p, t->line, t->col);
            break;
        case T_INT:
            e = w_attr_new_expr(p, WE_INT, t->line, t->col);
            e->as.ival = t->ival;
            break;
        case T_FLOAT:
            e = w_attr_new_expr(p, WE_FLOAT, t->line, t->col);
            e->as.fval = t->fval;
            break;
        case T_STRING:
            e = w_attr_new_expr(p, WE_STRING, t->line, t->col);
            e->as.sval = t->sval;
            e->slen = t->slen;
            break;
        case T_IDENT:
            e = w_attr_string_expr(p, t->text, t->len, t->line, t->col);
            break;
        default:
            w_error(t->line, t->col,
                    "Expect a Bool, Num, String or Identifier literal for an attribute value.");
    }
    return e;
}

static WExpr *w_parse_attr_value(WParser *p) {
    const WToken *t = w_peek(p);
    if (t->kind != T_TRUE && t->kind != T_FALSE && t->kind != T_NULL &&
        t->kind != T_INT && t->kind != T_FLOAT && t->kind != T_STRING &&
        t->kind != T_IDENT)
        w_error(t->line, t->col,
                "Expect a Bool, Num, String or Identifier literal for an attribute value.");
    w_take(p);
    return w_take_lit_token(p, t);
}

static void w_attr_list_add(WParser *p, WAttrList *l, char *group, char *key,
                            WExpr *value, int line, int col) {
    if (l->n == l->cap) {
        int ncap = l->cap ? l->cap * 2 : 8;
        l->items = (WAttrEntry *)w_array_grow(p->arena, l->items,
                                              (size_t)l->n, (size_t)ncap,
                                              sizeof(WAttrEntry));
        l->cap = ncap;
    }
    l->items[l->n].group = group;
    l->items[l->n].key = key;
    l->items[l->n].value = value;
    l->items[l->n].line = line;
    l->items[l->n].col = col;
    l->n++;
}

static void w_parse_attributes(WParser *p, WAttrList *list) {
    memset(list, 0, sizeof(*list));
    while (w_at(p, T_HASH)) {
        const WToken *hash = w_peek(p);
        if (list->seen == 0) { list->line = hash->line; list->col = hash->col; }
        w_take(p);
        list->seen++;
        bool runtime = w_match(p, T_BANG);
        const WToken *name = w_peek(p);
        w_expect(p, T_IDENT, "an attribute name after '#'");
        char *first_name = w_tok_text(p->arena, name);
        if (w_at(p, T_LPAREN)) {
            w_take(p);
            w_skip_lines(p);
            if (w_at(p, T_RPAREN))
                w_error(w_peek(p)->line, w_peek(p)->col,
                        "Expected attributes in group, group cannot be empty.");
            for (;;) {
                w_skip_lines(p);
                if (p->native_mode && w_at(p, T_RPAREN)) break;
                const WToken *key = w_peek(p);
                w_expect(p, T_IDENT, "a name for an attribute");
                WExpr *val = NULL;
                if (w_match(p, T_ASSIGN))
                    val = w_parse_attr_value(p);
                else
                    val = w_attr_null_expr(p, key->line, key->col);
                if (runtime)
                    w_attr_list_add(p, list, first_name,
                                    w_tok_text(p->arena, key), val,
                                    key->line, key->col);
                if (!w_match(p, T_COMMA)) break;
            }
            w_skip_lines(p);
            w_expect(p, T_RPAREN, "')' after grouped attributes");
        } else {
            WExpr *val = NULL;
            if (w_match(p, T_ASSIGN))
                val = w_parse_attr_value(p);
            else
                val = w_attr_null_expr(p, name->line, name->col);
            if (runtime)
                w_attr_list_add(p, list, NULL, first_name, val,
                                name->line, name->col);
        }
        if (p->native_mode) {
            if (!w_at(p, T_LINE)) {
                const WToken *t = w_peek(p);
                w_error(t->line, t->col, "expected newline after attribute");
            }
            w_skip_lines(p);
        }
    }
}

static bool w_attr_group_eq(const char *a, const char *b) {
    if (!a || !b) return a == b;
    return strcmp(a, b) == 0;
}

static WExpr *w_attrs_build_map(WParser *p, WAttrList *list) {
    if (!list || list->n == 0) return NULL;
    int n = list->n;
    WExpr **outer_keys = (WExpr **)w_alloc(p->arena, (size_t)n * sizeof(WExpr *));
    WExpr **outer_vals = (WExpr **)w_alloc(p->arena, (size_t)n * sizeof(WExpr *));
    int non = 0;
    for (int i = 0; i < n; i++) {
        WAttrEntry *e = &list->items[i];
        bool first_group = true;
        for (int j = 0; j < i; j++) {
            if (w_attr_group_eq(list->items[j].group, e->group)) {
                first_group = false;
                break;
            }
        }
        if (!first_group) continue;
        WExpr **inner_keys = (WExpr **)w_alloc(p->arena, (size_t)n * sizeof(WExpr *));
        WExpr **inner_vals = (WExpr **)w_alloc(p->arena, (size_t)n * sizeof(WExpr *));
        int ninner = 0;
        for (int k = i; k < n; k++) {
            WAttrEntry *ke = &list->items[k];
            if (!w_attr_group_eq(ke->group, e->group)) continue;
            bool first_key = true;
            for (int q = i; q < k; q++) {
                WAttrEntry *pe = &list->items[q];
                if (w_attr_group_eq(pe->group, e->group) &&
                    strcmp(pe->key, ke->key) == 0) {
                    first_key = false;
                    break;
                }
            }
            if (!first_key) continue;
            WExpr **vals = (WExpr **)w_alloc(p->arena, (size_t)n * sizeof(WExpr *));
            int nvals = 0;
            for (int q = k; q < n; q++) {
                WAttrEntry *ve = &list->items[q];
                if (w_attr_group_eq(ve->group, e->group) &&
                    strcmp(ve->key, ke->key) == 0)
                    vals[nvals++] = ve->value;
            }
            WExpr *list_expr = w_attr_new_expr(p, WE_LIST, ke->line, ke->col);
            list_expr->as.list.items = vals;
            list_expr->as.list.count = nvals;
            inner_keys[ninner] = w_attr_string_expr(p, ke->key, strlen(ke->key),
                                                    ke->line, ke->col);
            inner_vals[ninner] = list_expr;
            ninner++;
        }
        WExpr *inner_map = w_attr_new_expr(p, WE_MAP, e->line, e->col);
        inner_map->as.map.keys = inner_keys;
        inner_map->as.map.vals = inner_vals;
        inner_map->as.map.count = ninner;
        if (e->group)
            outer_keys[non] = w_attr_string_expr(p, e->group, strlen(e->group),
                                                 e->line, e->col);
        else
            outer_keys[non] = w_attr_null_expr(p, e->line, e->col);
        outer_vals[non] = inner_map;
        non++;
    }
    WExpr *outer = w_attr_new_expr(p, WE_MAP, list->line, list->col);
    outer->as.map.keys = outer_keys;
    outer->as.map.vals = outer_vals;
    outer->as.map.count = non;
    return outer;
}

static WExpr *w_methods_build_map(WParser *p, WAttrMethod *methods, int n,
                                  int line, int col) {
    if (n == 0) return NULL;
    WExpr **keys = (WExpr **)w_alloc(p->arena, (size_t)n * sizeof(WExpr *));
    WExpr **vals = (WExpr **)w_alloc(p->arena, (size_t)n * sizeof(WExpr *));
    for (int i = 0; i < n; i++) {
        keys[i] = w_attr_string_expr(p, methods[i].key,
                                     strlen(methods[i].key), line, col);
        vals[i] = methods[i].map;
    }
    WExpr *map = w_attr_new_expr(p, WE_MAP, line, col);
    map->as.map.keys = keys;
    map->as.map.vals = vals;
    map->as.map.count = n;
    return map;
}

static char *w_method_attr_str(WArena *a, const char *prefix,
                                const char *name, const char *suffix) {
    size_t n = strlen(prefix) + strlen(name) + (suffix ? strlen(suffix) : 0) + 1;
    char *out = (char *)w_alloc(a, n);
    snprintf(out, n, "%s%s%s", prefix, name, suffix ? suffix : "");
    return out;
}

static char *w_method_attr_key(WArena *a, WMethod *m) {
    const char *prefix = m->is_static ? "static " : "";
    if (m->kind == WM_CTOR) prefix = "init ";
    if (m->kind == WM_GETTER)
        return w_method_attr_str(a, prefix, m->name, NULL);
    if (m->kind == WM_SETTER)
        return w_method_attr_str(a, prefix, m->name, "=(_)");
    if (strcmp(m->name, "[]") == 0 || strcmp(m->name, "[]=") == 0) {
        int idx = m->nparams - (strcmp(m->name, "[]=") == 0 ? 1 : 0);
        const char *eqs = strcmp(m->name, "[]=") == 0 ? "=(_)" : "";
        size_t cap = strlen(m->name) + (size_t)idx * 2 + 16;
        char *out = (char *)w_alloc(a, cap);
        size_t at = 0;
        for (const char *q = prefix; *q; q++) out[at++] = *q;
        out[at++] = '[';
        for (int i = 0; i < idx; i++) { if (i) out[at++] = ','; out[at++] = '_'; }
        out[at++] = ']';
        for (const char *q = eqs; *q; q++) out[at++] = *q;
        out[at] = '\0';
        return out;
    }
    size_t cap = strlen(prefix) + strlen(m->name) + (size_t)m->nparams * 2 + 8;
    char *out = (char *)w_alloc(a, cap);
    size_t at = 0;
    for (const char *q = prefix; *q; q++) out[at++] = *q;
    for (const char *q = m->name; *q; q++) out[at++] = *q;
    out[at++] = '(';
    for (int i = 0; i < m->nparams; i++) {
        if (i) out[at++] = ',';
        out[at++] = '_';
    }
    out[at++] = ')';
    out[at] = '\0';
    return out;
}

static WStmt *w_parse_class_stmt(WParser *p, WAttrList *class_attrs, bool nested) {
    const WToken *kw = w_peek(p);
    bool is_foreign_class = false;
    if (p->native_mode && w_at(p, T_FOREIGN)) { is_foreign_class = true; w_take(p); }
    w_expect(p, T_CLASS, "'class'");
    const WToken *name = w_peek(p);
    if (!w_at(p, T_IDENT) && p->native_mode && w_native_diag &&
        p->pos + 1 < p->count && p->tokens[p->pos + 1].kind == T_DOT)
        w_native_lex_error_cap(name->line);
    w_expect(p, T_IDENT, "a class name");
    if (name->len > 64)
        w_name_too_long(p, name, "Variable");
    char *parent_name = NULL;
    bool parent_nonclass = false;
    if (w_at(p, T_IS)) {
        if (!p->native_mode)
            w_error(w_peek(p)->line, w_peek(p)->col,
                    "inheritance is outside the supported Wren subset");
        w_take(p);
        if (w_at(p, T_IDENT)) {
            const WToken *pn = w_take(p);
            parent_name = w_tok_text(p->arena, pn);
        } else if (w_at(p, T_INT) || w_at(p, T_FLOAT) || w_at(p, T_NULL) ||
                   w_at(p, T_TRUE) || w_at(p, T_FALSE) || w_at(p, T_STRING)) {
            w_take(p);
            parent_nonclass = true;
        } else {
            w_error(w_peek(p)->line, w_peek(p)->col,
                    "a superclass name after 'is'");
        }
    }
    WClass *c = (WClass *)w_alloc(p->arena, sizeof(*c));
    c->name = w_tok_text(p->arena, name);
    c->parent_name = parent_name;
    c->line = name->line;
    c->col = name->col;
    c->is_foreign = is_foreign_class;
    c->native_parent_nonclass = parent_nonclass;
    c->native_nested = nested;
    if (nested) c->native_local = w_new_local(p, name, name->line, name->col);
    c->native_attrs_self = w_attrs_build_map(p, class_attrs);
    c->id = p->program->next_class_id++;
    WAttrMethod *method_attrs = NULL;
    int nmethod_attrs = 0, capmethod_attrs = 0;
    w_expect(p, T_LBRACE, "'{' after class name");
    if (p->native_mode) w_skip_lines(p);
    while (!w_at(p, T_RBRACE)) {
        if (w_at(p, T_EOF))
            w_error(c->line, c->col, "unterminated class '%s'", c->name);
        if (!p->native_mode && w_match(p, T_SEMI)) continue;
        if (p->native_mode && w_at(p, T_LINE)) { w_skip_lines(p); continue; }
        bool had_mattrs = p->native_mode && w_at(p, T_HASH);
        WAttrList mattrs;
        memset(&mattrs, 0, sizeof(mattrs));
        if (had_mattrs) w_parse_attributes(p, &mattrs);
        if (had_mattrs && (w_at(p, T_RBRACE) || w_at(p, T_EOF)))
            w_error(mattrs.line, mattrs.col,
                    "Attributes can only specified before a class or a method");
        if (!p->native_mode && w_at(p, T_FOREIGN))
            w_error(w_peek(p)->line, w_peek(p)->col,
                    "foreign classes and methods are outside the supported Wren subset");
        bool is_foreign = p->native_mode && w_match(p, T_FOREIGN);
        bool is_static = w_match(p, T_STATIC);
        if (p->native_mode && !is_foreign && is_static && w_at(p, T_FOREIGN))
            w_error(w_peek(p)->line, w_peek(p)->col,
                    "'foreign' must precede 'static'");
        if (p->native_mode && (is_static || is_foreign) && w_at(p, T_LINE)) {
            const WToken *ln = w_peek(p);
            w_error_collect(ln->line, ln->col, "expected method definition");
            w_take(p);
            break;
        }
        if (!p->native_mode && w_at(p, T_FOREIGN))
            w_error(w_peek(p)->line, w_peek(p)->col,
                    "foreign methods are outside the supported Wren subset");
        WMethod *m = w_parse_method(p, c, is_static, is_foreign);
        if (mattrs.n > 0) {
            m->native_attrs_map = w_attrs_build_map(p, &mattrs);
            if (m->native_attrs_map) {
                if (nmethod_attrs == capmethod_attrs) {
                    int ncap = capmethod_attrs ? capmethod_attrs * 2 : 4;
                    method_attrs = (WAttrMethod *)w_array_grow(p->arena,
                                                               method_attrs,
                                                               (size_t)nmethod_attrs,
                                                               (size_t)ncap,
                                                               sizeof(WAttrMethod));
                    capmethod_attrs = ncap;
                }
                method_attrs[nmethod_attrs].key = w_method_attr_key(p->arena, m);
                method_attrs[nmethod_attrs].map = m->native_attrs_map;
                nmethod_attrs++;
            }
        }
        w_class_add_method(p, c, m);
        if (p->native_mode && !w_at(p, T_RBRACE)) {
            if (!w_at(p, T_LINE)) {
                const WToken *t = w_peek(p);
                w_error(t->line, t->col,
                        "expected newline after definition in class");
            }
            w_skip_lines(p);
        }
    }
    if (nmethod_attrs > 0)
        c->native_attrs_methods = w_methods_build_map(p, method_attrs,
                                                      nmethod_attrs,
                                                      c->line, c->col);
    w_expect(p, T_RBRACE, "'}' after class body");
    w_program_add_class(p, c);
    WStmt *s = w_new_stmt(p, WS_CLASS, kw);
    s->as.cls = c;
    return s;
}

static bool w_tok_ident_is(const WToken *t, const char *s) {
    size_t n = strlen(s);
    return t->kind == T_IDENT && t->len == n && memcmp(t->text, s, n) == 0;
}

static WStmt *w_parse_import_stmt(WParser *p, bool nested) {
    const WToken *kw = w_peek(p);
    w_expect(p, T_IMPORT, "'import'");
    w_skip_lines(p);
    const WToken *spec = w_peek(p);
    w_expect(p, T_STRING, "a module string after 'import'");
    if (w_raw_has_interp(spec->text, spec->len))
        w_error(spec->line, spec->col, "import module name cannot use interpolation");
    WStmt *s = w_new_stmt(p, WS_IMPORT, kw);
    s->as.import.module = spec->sval;
    s->as.import.nested = nested;
    WImportName names[64];
    int n = 0;
    if (w_match(p, T_FOR)) {
        for (;;) {
            w_skip_lines(p);
            const WToken *src = w_peek(p);
            w_expect(p, T_IDENT, "a name to import after 'for'");
            if (n >= (int)(sizeof(names) / sizeof(names[0])))
                w_error(src->line, src->col, "too many imported names");
            char *source_name = w_tok_text(p->arena, src);
            char *local_name = source_name;
            const WToken *local_tok = src;
            if (w_tok_ident_is(w_peek(p), "as")) {
                w_take(p);
                const WToken *dst = w_peek(p);
                w_expect(p, T_IDENT, "an alias name after 'as'");
                local_name = w_tok_text(p->arena, dst);
                local_tok = dst;
            }
            memset(&names[n], 0, sizeof(names[n]));
            names[n].source_name = source_name;
            names[n].local_name = local_name;
            if (nested)
                names[n].local = w_new_local(p, local_tok,
                                             local_tok->line, local_tok->col);
            n++;
            if (!w_match(p, T_COMMA)) break;
        }
    }
    if (n) {
        s->as.import.names = (WImportName *)w_alloc(p->arena,
                                                    (size_t)n * sizeof(WImportName));
        memcpy(s->as.import.names, names, (size_t)n * sizeof(WImportName));
    }
    s->as.import.nnames = n;
    return s;
}

static WProgram *w_parse_seeded(const char *src, WArena *arena, bool native_mode,
                                int *next_local, int *next_method,
                                int *next_closure, int *next_class) {
    WToken *tokens = NULL;
    int ntokens = 0;
    w_lex(src, arena, &tokens, &ntokens, native_mode, native_mode);

    WProgram *pr = (WProgram *)w_alloc(arena, sizeof(*pr));
    pr->next_local_id = next_local ? *next_local : 0;
    pr->next_method_id = next_method ? *next_method : 0;
    pr->next_closure_id = next_closure ? *next_closure : 0;
    pr->next_class_id = next_class ? *next_class : 0;
    WParser p;
    memset(&p, 0, sizeof(p));
    p.arena = arena;
    p.program = pr;
    p.tokens = tokens;
    p.count = ntokens;
    p.native_mode = native_mode;

    if (native_mode) w_skip_lines(&p);
    while (!w_at(&p, T_EOF)) {
        if (!native_mode && w_match(&p, T_SEMI)) continue;
        WAttrList attrs;
        memset(&attrs, 0, sizeof(attrs));
        bool had_attrs = native_mode && w_at(&p, T_HASH);
        if (had_attrs) w_parse_attributes(&p, &attrs);
        WStmt *s;
        if (w_at(&p, T_CLASS) || (native_mode && w_at(&p, T_FOREIGN))) {
            s = w_parse_class_stmt(&p, &attrs, false);
        } else if (had_attrs) {
            w_error(attrs.line, attrs.col,
                    "Attributes can only specified before a class or a method");
            return pr;
        } else if (w_at(&p, T_IMPORT)) {
            if (!native_mode)
                w_error(w_peek(&p)->line, w_peek(&p)->col,
                        "modules and import are outside the supported Wren subset");
            s = w_parse_import_stmt(&p, false);
        } else {
            s = w_parse_statement_internal(&p);
        }
        w_program_add_stmt(&p, s);
        if (native_mode && !w_match_lines(&p) && !w_at(&p, T_EOF)) {
            const WToken *t = w_peek(&p);
            if (t->kind == T_SEMI)
                w_error(t->line, t->col, "expected an expression");
            w_error(t->line, t->col, "expected end of file");
        }
    }
    if (native_mode && w_native_diag_errors) { w_flush_lex_diags(); exit(65); }
    if (next_local) *next_local = pr->next_local_id;
    if (next_method) *next_method = pr->next_method_id;
    if (next_closure) *next_closure = pr->next_closure_id;
    if (next_class) *next_class = pr->next_class_id;
    free(tokens);
    return pr;
}

static WProgram *w_parse_mode(const char *src, WArena *arena, bool native_mode) {
    return w_parse_seeded(src, arena, native_mode, NULL, NULL, NULL, NULL);
}

static inline WProgram *w_parse(const char *src, WArena *arena) {
    return w_parse_mode(src, arena, false);
}
