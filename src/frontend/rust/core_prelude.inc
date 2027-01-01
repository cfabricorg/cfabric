/* Virtual `core::*` prelude intrinsics for Tier 26 (HLS-safe, zero heap).
 * Included by parse.c. Lowers directly to existing AST nodes so borrow,
 * mono, fold, and direct-IR lowering all handle them with zero extra IR ops. */

static RsExpr *cp_unit(RsArena *arena, RsSpan span) {
    RsExpr *e = rs_new_expr(arena, RS_EXPR_IF, span);
    RsExpr *c = rs_new_expr(arena, RS_EXPR_BOOL, span);
    c->type = RS_TY_BOOL;
    c->u.bool_val = true;
    e->type = RS_TY_VOID;
    e->u.if_expr.cond = c;
    e->u.if_expr.has_else = false;
    return e;
}

static const char *cp_temp_name(RsArena *arena, const char *prefix) {
    static unsigned s_cp_seq = 0;
    char *buf = (char *)rs_alloc(arena, 48);
    snprintf(buf, 48, "__cf_cp_%s_%u", prefix, ++s_cp_seq);
    return buf;
}

static RsStmt *cp_let_stmt(RsArena *arena, const char *name, RsExpr *init,
                           RsSpan span) {
    RsStmt *st = rs_new_stmt(arena, RS_STMT_LET, span);
    st->u.let_s.name = name;
    st->u.let_s.name_len = strlen(name);
    st->u.let_s.is_mut = false;
    st->u.let_s.type = RS_TY_INFER;
    st->u.let_s.struct_id = -1;
    st->u.let_s.elem_type = RS_TY_INFER;
    st->u.let_s.elem_struct_id = -1;
    st->u.let_s.init = init;
    return st;
}

static RsExpr *cp_var_expr(RsArena *arena, const char *name, RsSpan span) {
    RsExpr *v = rs_new_expr(arena, RS_EXPR_VAR, span);
    v->u.var.name = name;
    v->u.var.len = strlen(name);
    return v;
}

static RsStmt *cp_assign_from_expr(RsArena *arena, RsExpr *target,
                                   RsExpr *value, RsSpan span) {
    RsStmt *st = rs_new_stmt(arena, RS_STMT_ASSIGN, span);
    st->u.assign_s.op = RS_ASSIGN_EQ;
    st->u.assign_s.value = value;
    while (target && target->kind == RS_EXPR_IF &&
           target->u.if_expr.then_blk.count == 0 &&
           target->u.if_expr.then_blk.tail != NULL &&
           !target->u.if_expr.has_else)
        target = target->u.if_expr.then_blk.tail;
    if (target->kind == RS_EXPR_BORROW) target = target->u.borrow.expr;
    if (target->kind == RS_EXPR_VAR) {
        st->u.assign_s.name = target->u.var.name;
        st->u.assign_s.name_len = target->u.var.len;
    } else if (target->kind == RS_EXPR_FIELD &&
               target->u.field.base->kind == RS_EXPR_VAR) {
        st->u.assign_s.name = target->u.field.base->u.var.name;
        st->u.assign_s.name_len = target->u.field.base->u.var.len;
        st->u.assign_s.field = target->u.field.name;
        st->u.assign_s.field_len = target->u.field.name_len;
    } else if (target->kind == RS_EXPR_INDEX &&
               target->u.index.base->kind == RS_EXPR_VAR) {
        st->u.assign_s.name = target->u.index.base->u.var.name;
        st->u.assign_s.name_len = target->u.index.base->u.var.len;
        st->u.assign_s.index = target->u.index.index;
    } else if (target->kind == RS_EXPR_INDEX &&
               target->u.index.base->kind == RS_EXPR_FIELD &&
               target->u.index.base->u.field.base->kind == RS_EXPR_VAR) {
        st->u.assign_s.name = target->u.index.base->u.field.base->u.var.name;
        st->u.assign_s.name_len = target->u.index.base->u.field.base->u.var.len;
        st->u.assign_s.field = target->u.index.base->u.field.name;
        st->u.assign_s.field_len = target->u.index.base->u.field.name_len;
        st->u.assign_s.index = target->u.index.index;
    } else if (target->kind == RS_EXPR_INDEX) {
        RsExpr *b = rs_new_expr(arena, RS_EXPR_BORROW, span);
        b->u.borrow.is_mut = true;
        b->u.borrow.expr = target;
        st->u.assign_s.is_deref = true;
        st->u.assign_s.deref_target = b;
    } else if (target->kind == RS_EXPR_UNARY &&
               target->u.unary.op == RS_UN_DEREF) {
        st->u.assign_s.is_deref = true;
        st->u.assign_s.deref_target = target->u.unary.operand;
    } else if (is_lvalue_expr(target)) {
        st->u.assign_s.generic_target = true;
        st->u.assign_s.target = target;
        const RsExpr *rv = assign_root_var(target);
        if (rv) {
            st->u.assign_s.name = rv->u.var.name;
            st->u.assign_s.name_len = rv->u.var.len;
        }
    } else if (target->kind == RS_EXPR_METHOD_CALL ||
               target->kind == RS_EXPR_CALL ||
               target->kind == RS_EXPR_PATH) {
        st->u.assign_s.is_deref = true;
        st->u.assign_s.deref_target = target;
    } else {
        cf_micro_diag_error_at(span.line, span.col,
                               "core::mem target must be a variable, field, index, or deref");
    }
    return st;
}

static RsExpr *cp_unwrap_borrow(RsArena *arena, RsExpr *e) {
    while (e && e->kind == RS_EXPR_IF &&
           e->u.if_expr.then_blk.count == 0 &&
           e->u.if_expr.then_blk.tail != NULL &&
           !e->u.if_expr.has_else)
        e = e->u.if_expr.then_blk.tail;
    if (!e) return e;
    if (e->kind == RS_EXPR_BORROW) return e->u.borrow.expr;
    /* `mem::take(ref_param)` / `mem::replace(ref_param, ..)`: a non-borrow
     * argument of `&mut T` type must be dereferenced to form the place. */
    RsExpr *d = rs_new_expr(arena, RS_EXPR_UNARY, e->span);
    d->u.unary.op = RS_UN_DEREF;
    d->u.unary.operand = e;
    d->struct_id = -1;
    return d;
}

/* `offset_of!(Type, field[.field|.index]...)`, after the `!`. */
static RsExpr *cp_parse_offset_of(RsParser *p, RsSpan span) {
    RsArena *arena = &p->mod->arena;
    expect(p, RS_TOK_LPAREN);
    int tsid = -1, tesid = -1;
    RsTypeKind tety = RS_TY_INFER;
    size_t talen = 0;
    RsTypeKind tty = parse_type_full(p, &tsid, &tety, &tesid, &talen);
    RsExpr *of = rs_new_expr(arena, RS_EXPR_OFFSETOF, span);
    of->type = RS_TY_USIZE;
    of->struct_id = tsid;
    of->u.sizeof_elem = tety;
    of->elem_type = tty;
    of->elem_struct_id = tesid;
    of->array_len = talen;
    if (tty == RS_TY_ARRAY && s_last_array_len_param_idx >= 0)
        of->array_len_param1 = (size_t)s_last_array_len_param_idx + 1;
    RsFieldSel sels[16];
    size_t nsel = 0;
    while (match(p, RS_TOK_COMMA)) {
        if (cur(p)->kind == RS_TOK_RPAREN) break;
        for (;;) {
            RsFieldSel sel;
            memset(&sel, 0, sizeof(sel));
            if (cur(p)->kind == RS_TOK_INT) {
                sel.is_index = true;
                sel.index = (size_t)cur(p)->int_val;
                advance(p);
            } else {
                RsTok f = expect(p, RS_TOK_ID);
                sel.name = f.text;
                sel.name_len = f.text_len;
            }
            if (nsel < 16) sels[nsel++] = sel;
            if (!match(p, RS_TOK_DOT)) break;
        }
    }
    expect(p, RS_TOK_RPAREN);
    of->u.offset_of.sels = (RsFieldSel *)rs_alloc(arena,
                                                 nsel * sizeof(RsFieldSel));
    memcpy(of->u.offset_of.sels, sels, nsel * sizeof(RsFieldSel));
    of->u.offset_of.count = nsel;
    return of;
}

/* `size_of_val(x)` / `align_of_val(x)`, after the `!`. */
static RsExpr *cp_parse_size_of_val(RsParser *p, RsSpan span, bool is_size) {
    expect(p, RS_TOK_LPAREN);
    RsExpr *inner = parse_expr(p);
    expect(p, RS_TOK_RPAREN);
    RsExpr *sv = rs_new_expr(&p->mod->arena,
                             is_size ? RS_EXPR_SIZEOF_VAL : RS_EXPR_ALIGN_VAL,
                             span);
    sv->type = RS_TY_USIZE;
    sv->u.sizeof_val.expr = inner;
    return sv;
}

/* `addr_of!(place)` / `addr_of_mut!(place)`, after the `!`. */
static RsExpr *cp_parse_addr_of(RsParser *p, RsSpan span, bool is_mut) {
    expect(p, RS_TOK_LPAREN);
    RsExpr *inner = parse_expr(p);
    expect(p, RS_TOK_RPAREN);
    RsExpr *b = rs_new_expr(&p->mod->arena, RS_EXPR_BORROW, span);
    b->struct_id = -1;
    b->u.borrow.is_raw = true;
    b->u.borrow.is_mut = is_mut;
    b->u.borrow.expr = inner;
    return b;
}

/* Fully-qualified std/core/alloc paths often name a prelude type followed by
 * an associated item (`std::collections::HashMap::new`,
 * `std::ffi::OsString::from`, ...). Resolve that path through the same type
 * tables as bare `Type::item`, instead of letting generic prelude handling
 * drop the type and return the last argument. */
static RsExpr *cp_try_qualified_type_path(RsParser *p, RsTok root_tok,
                                      RsTok mod_tok) {
    RsArena *arena = &p->mod->arena;
    const char *segs[RS_MG_MAX_PATH];
    size_t lens[RS_MG_MAX_PATH];
    size_t nseg = 0;
    segs[nseg] = mod_tok.text;
    lens[nseg] = mod_tok.text_len;
    nseg++;
    bool tf[RS_MG_MAX_PATH] = {false};
    RsLexer lx = p->lex;
    while (nseg < RS_MG_MAX_PATH && lx.cur.kind == RS_TOK_COLONCOLON) {
        rs_lex_next(&lx);
        if (lx.cur.kind == RS_TOK_LT) {
            /* Turbofish attached to the previous path segment. */
            int depth = 1;
            while (depth > 0) {
                rs_lex_next(&lx);
                if (lx.cur.kind == RS_TOK_EOF) break;
                if (lx.cur.kind == RS_TOK_LT) depth++;
                else if (lx.cur.kind == RS_TOK_GT) depth--;
                else if (lx.cur.kind == RS_TOK_SHR) depth -= 2;
            }
            tf[nseg - 1] = true;
            if (lx.cur.kind != RS_TOK_EOF) rs_lex_next(&lx);
            continue;
        }
        if (lx.cur.kind != RS_TOK_ID) break;
        segs[nseg] = lx.cur.text;
        lens[nseg] = lx.cur.text_len;
        nseg++;
        rs_lex_next(&lx);
    }
    for (size_t i = nseg; i > 0; i--) {
        size_t ti = i - 1;
        if (ti + 1 >= nseg) continue; /* need an associated member after it */
        int sid = rs_find_struct(p->mod, segs[ti], lens[ti]);
        int eid = sid >= 0 ? -1 : rs_find_enum(p->mod, segs[ti], lens[ti]);
        bool pseudo_type = RS_STR_EQ(segs[ti], lens[ti], "OsStr") ||
                           RS_STR_EQ(segs[ti], lens[ti], "Path");
        if (sid < 0 && eid < 0 && !pseudo_type) continue;
        /* Consume the segments between the module prefix and the type. */
        for (size_t si = 1; si <= ti; si++) {
            expect(p, RS_TOK_COLONCOLON);
            expect(p, RS_TOK_ID);
        }
        RsTypeKind targs[8];
        int tsids[8];
        size_t tconsts[8] = {0};
        size_t targc = 0;
        if (tf[ti]) {
            expect(p, RS_TOK_COLONCOLON);
            targc = parse_type_arg_list(p, targs, tsids, tconsts);
        }
        if (sid >= 0 && targc > 0 &&
            p->mod->structs[sid].type_param_count > 0) {
            int inst = instantiate_generic_struct(p->mod, sid, targs, tsids,
                                                  tconsts, targc,
                                                  root_tok.span);
            if (inst >= 0) sid = inst;
        } else if (eid >= 0 && targc > 0 &&
                   p->mod->enums[eid].type_param_count > 0) {
            int inst = instantiate_generic_enum(p->mod, eid, targs, tsids,
                                                targc, root_tok.span);
            if (inst >= 0) eid = inst;
        }
        const char *type_name = sid >= 0
            ? p->mod->structs[sid].name
            : (eid >= 0 ? p->mod->enums[eid].name : segs[ti]);
        size_t type_len = sid >= 0
            ? p->mod->structs[sid].name_len
            : (eid >= 0 ? p->mod->enums[eid].name_len : lens[ti]);
        expect(p, RS_TOK_COLONCOLON);
        RsTok member = expect(p, RS_TOK_ID);
        RsExpr *e = rs_new_expr(arena, RS_EXPR_PATH, root_tok.span);
        e->struct_id = -1;
        e->u.path.type_name = type_name;
        e->u.path.type_len = type_len;
        e->u.path.member = member.text;
        e->u.path.member_len = member.text_len;
        if (cur(p)->kind == RS_TOK_LPAREN) {
            advance(p);
            e->u.path.is_call = true;
            parse_call_args_list(p, &e->u.path.args);
        }
        return e;
    }
    return NULL;
}

static RsExpr *cp_cmp_minmax(RsParser *p, RsSpan span, RsExpr *a,
                             RsExpr *b, bool is_min) {
    RsArena *arena = &p->mod->arena;
    const char *na = cp_temp_name(arena, "a");
    const char *nb = cp_temp_name(arena, "b");
    RsExpr *cond = rs_new_expr(arena, RS_EXPR_BINARY, span);
    cond->type = RS_TY_BOOL;
    cond->u.binary.op = is_min ? RS_BIN_LT : RS_BIN_GT;
    cond->u.binary.lhs = cp_var_expr(arena, na, span);
    cond->u.binary.rhs = cp_var_expr(arena, nb, span);
    RsExpr *sel = rs_new_expr(arena, RS_EXPR_IF, span);
    sel->type = RS_TY_INFER;
    sel->u.if_expr.cond = cond;
    sel->u.if_expr.has_else = true;
    sel->u.if_expr.then_blk.tail = cp_var_expr(arena, na, span);
    sel->u.if_expr.else_blk.tail = cp_var_expr(arena, nb, span);
    RsExpr *blk = cp_unit(arena, span);
    blk->type = RS_TY_INFER;
    rs_block_push(arena, &blk->u.if_expr.then_blk,
                  cp_let_stmt(arena, na, a, span));
    rs_block_push(arena, &blk->u.if_expr.then_blk,
                  cp_let_stmt(arena, nb, b, span));
    blk->u.if_expr.then_blk.tail = sel;
    blk->u.if_expr.has_else = true;
    blk->u.if_expr.else_blk.tail = a;
    return blk;
}

/* Called after consuming identifier "core" when next token is `::`. */
static RsExpr *try_parse_core_prelude(RsParser *p, RsTok core_tok) {
    RS_SHIM(RS_SHIM_PARSER_CORE_PRELUDE_PATHS, core_tok.span);
    RsArena *arena = &p->mod->arena;
    expect(p, RS_TOK_COLONCOLON);
    RsTok mod_tok = expect(p, RS_TOK_ID);
    RsTok fn_tok;
    if (RS_STR_EQ(mod_tok.text, mod_tok.text_len, "task") &&
        cur(p)->kind == RS_TOK_COLONCOLON) {
        RsLexer tlx = p->lex;
        rs_lex_next(&tlx);
        if (tlx.cur.kind == RS_TOK_ID && RS_STR_EQ(tlx.cur.text, tlx.cur.text_len, "Poll")) {
            rs_lex_next(&tlx);
            if (tlx.cur.kind == RS_TOK_COLONCOLON) {
                rs_lex_next(&tlx);
                if (tlx.cur.kind == RS_TOK_ID &&
                    ((RS_STR_EQ(tlx.cur.text, tlx.cur.text_len, "Ready")) ||
                     (RS_STR_EQ(tlx.cur.text, tlx.cur.text_len, "Pending")))) {
                    RsTok vtok = tlx.cur;
                    advance(p); /* :: */
                    advance(p); /* Poll */
                    advance(p); /* :: */
                    advance(p); /* Ready/Pending */
                    RsExpr *pe = rs_new_expr(arena, RS_EXPR_PATH, core_tok.span);
                    pe->struct_id = -1;
                    pe->u.path.type_name = "Poll";
                    pe->u.path.type_len = 4;
                    pe->u.path.member = vtok.text;
                    pe->u.path.member_len = vtok.text_len;
                    if (cur(p)->kind == RS_TOK_LPAREN) {
                        advance(p);
                        pe->u.path.is_call = true;
                        parse_call_args_list(p, &pe->u.path.args);
                    }
                    return pe;
                }
            }
        }
    }
    if (RS_STR_EQ(mod_tok.text, mod_tok.text_len, "panic") &&
        cur(p)->kind == RS_TOK_COLONCOLON) {
        RsLexer plx = p->lex;
        rs_lex_next(&plx);
        if (plx.cur.kind == RS_TOK_ID && RS_STR_EQ(plx.cur.text, plx.cur.text_len, "Location")) {
            rs_lex_next(&plx);
            if (plx.cur.kind == RS_TOK_COLONCOLON) {
                rs_lex_next(&plx);
                if (plx.cur.kind == RS_TOK_ID && RS_STR_EQ(plx.cur.text, plx.cur.text_len, "caller")) {
                    advance(p); /* :: */
                    advance(p); /* Location */
                    advance(p); /* :: */
                    advance(p); /* caller */
                    if (match(p, RS_TOK_LPAREN)) expect(p, RS_TOK_RPAREN);
                    int loc_sid = rs_find_struct(p->mod, "Location", 8);
                    if (loc_sid < 0)
                        loc_sid = intern_opaque_builtin_struct(p->mod, "Location", 8, 0);
                    RsExpr *d = rs_new_expr(arena, RS_EXPR_DEFAULT, core_tok.span);
                    d->type = RS_TY_PTR;
                    d->struct_id = rs_intern_ptr(p->mod, RS_TY_STRUCT, loc_sid, false);
                    d->elem_type = RS_TY_STRUCT;
                    d->elem_struct_id = loc_sid;
                    return d;
                }
            }
        }
    }
    if (cur(p)->kind == RS_TOK_COLONCOLON &&
        rs_parse_type_name(mod_tok.text, mod_tok.text_len) != RS_TY_INFER) {
        advance(p);
        fn_tok = expect(p, RS_TOK_ID);
        RsExpr *pe = rs_new_expr(arena, RS_EXPR_PATH, core_tok.span);
        pe->struct_id = -1;
        pe->u.path.type_name = mod_tok.text;
        pe->u.path.type_len = mod_tok.text_len;
        pe->u.path.member = fn_tok.text;
        pe->u.path.member_len = fn_tok.text_len;
        if (cur(p)->kind == RS_TOK_LPAREN) {
            advance(p);
            pe->u.path.is_call = true;
            parse_call_args_list(p, &pe->u.path.args);
        }
        return pe;
    }
    if (cur(p)->kind == RS_TOK_COLONCOLON) {
        RsExpr *qualified = cp_try_qualified_type_path(p, core_tok, mod_tok);
        if (qualified) return qualified;
    }
    if (RS_STR_EQ(core_tok.text, core_tok.text_len, "mem") &&
        cur(p)->kind == RS_TOK_COLONCOLON &&
        ((RS_STR_EQ(mod_tok.text, mod_tok.text_len, "ManuallyDrop")) ||
         (RS_STR_EQ(mod_tok.text, mod_tok.text_len, "MaybeUninit")))) {
        bool is_md = (RS_STR_EQ(mod_tok.text, mod_tok.text_len, "ManuallyDrop"));
        advance(p); /* :: */
        if (cur(p)->kind == RS_TOK_LT) {
            RsTypeKind _ta[8];
            int _ts[8];
            size_t _tc[8] = {0};
            (void)parse_type_arg_list(p, _ta, _ts, _tc);
            expect(p, RS_TOK_COLONCOLON);
        }
        RsTok method = expect(p, RS_TOK_ID);
        expect(p, RS_TOK_LPAREN);
        RsExpr *a = NULL, *b = NULL;
        if (cur(p)->kind != RS_TOK_RPAREN) {
            a = parse_expr(p);
            if (match(p, RS_TOK_COMMA) && cur(p)->kind != RS_TOK_RPAREN) {
                b = parse_expr(p);
                (void)match(p, RS_TOK_COMMA);
            }
        }
        expect(p, RS_TOK_RPAREN);
        (void)b;
        if (a && ((is_md && RS_STR_EQ(method.text, method.text_len, "new")) ||
                  (!is_md && ((RS_STR_EQ(method.text, method.text_len, "new")) ||
                              (RS_STR_EQ(method.text, method.text_len, "assume_init")))))) {
            return a;
        }
        if (a && is_md && RS_STR_EQ(method.text, method.text_len, "take")) {
            RsExpr *d = rs_new_expr(arena, RS_EXPR_UNARY, core_tok.span);
            d->u.unary.op = RS_UN_DEREF;
            d->u.unary.operand = a;
            d->struct_id = -1;
            return d;
        }
        RsExpr *blk = cp_unit(arena, core_tok.span);
        blk->type = (is_md && RS_STR_EQ(method.text, method.text_len, "drop")) ? RS_TY_VOID : RS_TY_INFER;
        return blk;
    }
    bool bare_mod = (RS_STR_EQ(core_tok.text, core_tok.text_len, "mem")) ||
                    (RS_STR_EQ(core_tok.text, core_tok.text_len, "ptr")) ||
                    (RS_STR_EQ(core_tok.text, core_tok.text_len, "str")) ||
                    (RS_STR_EQ(core_tok.text, core_tok.text_len, "cmp")) ||
                    (RS_STR_EQ(core_tok.text, core_tok.text_len, "marker"));
    bool turbofish_next = false;
    if (cur(p)->kind == RS_TOK_COLONCOLON) {
        RsLexer tlx = p->lex;
        rs_lex_next(&tlx);
        turbofish_next = (tlx.cur.kind == RS_TOK_LT);
    }
    if (bare_mod && (cur(p)->kind != RS_TOK_COLONCOLON || turbofish_next)) {
        fn_tok = mod_tok;
        mod_tok = core_tok;
    } else {
        expect(p, RS_TOK_COLONCOLON);
        fn_tok = expect(p, RS_TOK_ID);
    }
    /* core::any::type_name::<T>() -> &str */
    if (RS_STR_EQ(mod_tok.text, mod_tok.text_len, "any") &&
        RS_STR_EQ(fn_tok.text, fn_tok.text_len, "type_name") &&
        cur(p)->kind == RS_TOK_COLONCOLON) {
        advance(p); /* :: */
        expect(p, RS_TOK_LT);
        size_t start = cur(p)->span.pos;
        int tdepth = 1;
        while (cur(p)->kind != RS_TOK_EOF && tdepth > 0) {
            if (cur(p)->kind == RS_TOK_LT) tdepth++;
            else if (cur(p)->kind == RS_TOK_GT) tdepth--;
            else if (cur(p)->kind == RS_TOK_SHR)
                tdepth = tdepth > 2 ? tdepth - 2 : 0;
            if (tdepth == 0) break;
            advance(p);
        }
        size_t end = cur(p)->span.pos;
        expect(p, RS_TOK_GT);
        expect(p, RS_TOK_LPAREN);
        expect(p, RS_TOK_RPAREN);
        while (start < end && (p->lex.src[start] == ' ' ||
                               p->lex.src[start] == '\t' ||
                               p->lex.src[start] == '\n' ||
                               p->lex.src[start] == '\r')) start++;
        while (end > start && (p->lex.src[end - 1] == ' ' ||
                               p->lex.src[end - 1] == '\t' ||
                               p->lex.src[end - 1] == '\n' ||
                               p->lex.src[end - 1] == '\r')) end--;
        const char *tn_ptr = p->lex.src + start;
        size_t tn_len = end - start;
        if (RS_STR_EQ(tn_ptr, tn_len, "Self") &&
            s_impl_self_name && s_impl_self_len) {
            tn_ptr = s_impl_self_name;
            tn_len = s_impl_self_len;
        }
        RsExpr *te = rs_new_expr(arena, RS_EXPR_STR, core_tok.span);
        te->u.str_lit.ptr = tn_ptr;
        te->u.str_lit.len = tn_len;
        te->u.str_lit.is_raw = true;
        te->type = RS_TY_SLICE;
        te->elem_type = RS_TY_U8;
        te->elem_struct_id = -1;
        te->struct_id = rs_intern_slice(p->mod, RS_TY_U8, -1, false);
        return te;
    }
    bool is_mem = (RS_STR_EQ(mod_tok.text, mod_tok.text_len, "mem"));
    bool is_ptr = (RS_STR_EQ(mod_tok.text, mod_tok.text_len, "ptr"));
    bool is_cmp = (RS_STR_EQ(mod_tok.text, mod_tok.text_len, "cmp"));
    bool is_marker = (RS_STR_EQ(mod_tok.text, mod_tok.text_len, "marker"));

    /* core::mem::ManuallyDrop::{new,drop} and MaybeUninit helpers. */
    if (is_mem && cur(p)->kind == RS_TOK_COLONCOLON &&
        ((RS_STR_EQ(fn_tok.text, fn_tok.text_len, "ManuallyDrop")) ||
         (RS_STR_EQ(fn_tok.text, fn_tok.text_len, "MaybeUninit")))) {
        bool is_md = (RS_STR_EQ(fn_tok.text, fn_tok.text_len, "ManuallyDrop"));
        advance(p); /* :: */
        if (cur(p)->kind == RS_TOK_LT) {
            RsTypeKind _ta[8];
            int _ts[8];
            size_t _tc[8] = {0};
            (void)parse_type_arg_list(p, _ta, _ts, _tc);
            expect(p, RS_TOK_COLONCOLON);
        }
        RsTok method = expect(p, RS_TOK_ID);
        expect(p, RS_TOK_LPAREN);
        RsExpr *a = NULL, *b = NULL;
        if (cur(p)->kind != RS_TOK_RPAREN) {
            a = parse_expr(p);
            if (match(p, RS_TOK_COMMA) && cur(p)->kind != RS_TOK_RPAREN) {
                b = parse_expr(p);
                (void)match(p, RS_TOK_COMMA);
            }
        }
        expect(p, RS_TOK_RPAREN);
        if (a && ((is_md && RS_STR_EQ(method.text, method.text_len, "new")) ||
                  (!is_md && ((RS_STR_EQ(method.text, method.text_len, "new")) ||
                              (RS_STR_EQ(method.text, method.text_len, "assume_init")) ||
                              (RS_STR_EQ(method.text, method.text_len, "write")))))) {
            return a;
        }
        if (a && is_md && RS_STR_EQ(method.text, method.text_len, "take")) {
            RsExpr *d = rs_new_expr(arena, RS_EXPR_UNARY, core_tok.span);
            d->u.unary.op = RS_UN_DEREF;
            d->u.unary.operand = a;
            d->struct_id = -1;
            return d;
        }
        (void)b;
        if (!is_md && RS_STR_EQ(method.text, method.text_len, "write") && a && b)
            return cp_var_expr(arena, "", core_tok.span);
        RsExpr *blk = cp_unit(arena, core_tok.span);
        blk->type = (is_md && RS_STR_EQ(method.text, method.text_len, "drop")) ? RS_TY_VOID : RS_TY_INFER;
        return blk;
    }

    /* core::mem::size_of::<T>() / align_of::<T>() / needs_drop::<T>() */
    if (is_mem && cur(p)->kind == RS_TOK_COLONCOLON) {
        bool is_sz = (RS_STR_EQ(fn_tok.text, fn_tok.text_len, "size_of"));
        bool is_al = (RS_STR_EQ(fn_tok.text, fn_tok.text_len, "align_of")) ||
                     (RS_STR_EQ(fn_tok.text, fn_tok.text_len, "min_align_of")) ||
                     (RS_STR_EQ(fn_tok.text, fn_tok.text_len, "max_align_of"));
        bool is_nd = (RS_STR_EQ(fn_tok.text, fn_tok.text_len, "needs_drop"));
        if (is_sz || is_al || is_nd) {
            advance(p); /* :: */
            split_shl_to_lt(p); /* size_of::<<T as Trait>::Assoc>() */
            expect(p, RS_TOK_LT);
            int tsid = -1, tesid = -1;
            RsTypeKind tety = RS_TY_INFER;
            size_t talen = 0;
            RsTypeKind tty = parse_type_full(p, &tsid, &tety, &tesid, &talen);
            expect(p, RS_TOK_GT);
            expect(p, RS_TOK_LPAREN);
            expect(p, RS_TOK_RPAREN);
            if (is_sz) {
                RsExpr *sz = rs_new_expr(arena, RS_EXPR_SIZEOF, core_tok.span);
                sz->type = RS_TY_USIZE;
                sz->struct_id = tsid;
                sz->u.sizeof_elem = tety;
                sz->elem_type = tty;
                sz->elem_struct_id = tesid;
                sz->array_len = talen;
                if (tty == RS_TY_ARRAY && s_last_array_len_param_idx >= 0)
                    sz->array_len_param1 = (size_t)s_last_array_len_param_idx + 1;
                return sz;
            }
            if (is_al) {
                /* Deferred to lowering: T may still be a generic parameter
                 * here, so the layout is only known after monomorphization. */
                RsExpr *al = rs_new_expr(arena, RS_EXPR_ALIGNOF, core_tok.span);
                al->type = RS_TY_USIZE;
                al->struct_id = tsid;
                al->u.sizeof_elem = tety;
                al->elem_type = tty;
                al->elem_struct_id = tesid;
                al->array_len = talen;
                if (tty == RS_TY_ARRAY && s_last_array_len_param_idx >= 0)
                    al->array_len_param1 = (size_t)s_last_array_len_param_idx + 1;
                return al;
            }
            /* needs_drop: true only for structs with a Drop impl (checked conservatively) */
            RsExpr *nd = rs_new_expr(arena, RS_EXPR_BOOL, core_tok.span);
            nd->type = RS_TY_BOOL;
            nd->u.bool_val = false;
            if (tty == RS_TY_STRUCT && tsid >= 0) {
                const RsStructDef *sd = &p->mod->structs[tsid];
                char dname[160];
                snprintf(dname, sizeof(dname), "%.*s__drop", (int)sd->name_len, sd->name);
                for (size_t i = 0; i < p->mod->fn_count; i++) {
                    const RsFn *f = &p->mod->fns[i];
                    if (f->name_len == strlen(dname) &&
                        !memcmp(f->name, dname, f->name_len)) {
                        nd->u.bool_val = true;
                        break;
                    }
                }
            }
            return nd;
        }
    }

    /* core::mem::offset_of!(Type, field[.field|.index]...) */
    if (is_mem && cur(p)->kind == RS_TOK_BANG && RS_STR_EQ(fn_tok.text, fn_tok.text_len, "offset_of")) {
        advance(p); /* ! */
        return cp_parse_offset_of(p, core_tok.span);
    }

    /* core::mem::size_of_val(x) / align_of_val(x) */
    if (is_mem && (fn_tok.text_len == 11 || fn_tok.text_len == 12) &&
        ((RS_STR_EQ(fn_tok.text, fn_tok.text_len, "size_of_val")) ||
         (RS_STR_EQ(fn_tok.text, fn_tok.text_len, "align_of_val"))) &&
        cur(p)->kind == RS_TOK_LPAREN)
        return cp_parse_size_of_val(p, core_tok.span, fn_tok.text_len == 11);

    /* core::ptr::addr_of!(place) / addr_of_mut!(place) */
    if (is_ptr && cur(p)->kind == RS_TOK_BANG &&
        ((RS_STR_EQ(fn_tok.text, fn_tok.text_len, "addr_of")) ||
         (RS_STR_EQ(fn_tok.text, fn_tok.text_len, "addr_of_mut")))) {
        bool is_mut = fn_tok.text_len == 12;
        advance(p); /* ! */
        return cp_parse_addr_of(p, core_tok.span, is_mut);
    }

    /* core::ptr::null() / null_mut() without turbofish */
    if (is_ptr && cur(p)->kind == RS_TOK_LPAREN &&
        ((RS_STR_EQ(fn_tok.text, fn_tok.text_len, "null")) ||
         (RS_STR_EQ(fn_tok.text, fn_tok.text_len, "null_mut")))) {
        bool is_mut = (fn_tok.text_len == 8);
        advance(p);
        expect(p, RS_TOK_RPAREN);
        int pid = rs_intern_ptr(p->mod, RS_TY_U8, -1, is_mut);
        RsExpr *zero = rs_new_expr(arena, RS_EXPR_INT, core_tok.span);
        zero->type = RS_TY_USIZE;
        zero->u.int_lit.val = 0;
        RsExpr *cast = rs_new_expr(arena, RS_EXPR_CAST, core_tok.span);
        cast->type = RS_TY_PTR;
        cast->struct_id = pid;
        cast->u.cast.expr = zero;
        cast->u.cast.target = RS_TY_PTR;
        cast->u.cast.target_struct_id = pid;
        return cast;
    }

    /* core::ptr::null::<T>() / null_mut::<T>() */
    if (is_ptr && cur(p)->kind == RS_TOK_COLONCOLON &&
        ((RS_STR_EQ(fn_tok.text, fn_tok.text_len, "null")) ||
         (RS_STR_EQ(fn_tok.text, fn_tok.text_len, "null_mut")))) {
        bool is_mut = (fn_tok.text_len == 8);
        advance(p); /* :: */
        expect(p, RS_TOK_LT);
        int tsid = -1, tesid = -1;
        RsTypeKind tety = RS_TY_INFER;
        size_t talen = 0;
        RsTypeKind tty = parse_type_full(p, &tsid, &tety, &tesid, &talen);
        expect(p, RS_TOK_GT);
        expect(p, RS_TOK_LPAREN);
        expect(p, RS_TOK_RPAREN);
        int pid = rs_intern_ptr(p->mod, tty, tsid, is_mut);
        RsExpr *zero = rs_new_expr(arena, RS_EXPR_INT, core_tok.span);
        zero->type = RS_TY_USIZE;
        zero->u.int_lit.val = 0;
        RsExpr *cast = rs_new_expr(arena, RS_EXPR_CAST, core_tok.span);
        cast->type = RS_TY_PTR;
        cast->struct_id = pid;
        cast->u.cast.expr = zero;
        cast->u.cast.target = RS_TY_PTR;
        cast->u.cast.target_struct_id = pid;
        return cast;
    }

    /* core::marker::PhantomData::<T> */
    if (is_marker && RS_STR_EQ(fn_tok.text, fn_tok.text_len, "PhantomData")) {
        if (match(p, RS_TOK_COLONCOLON)) {
            expect(p, RS_TOK_LT);
            int tsid = -1, tesid = -1;
            RsTypeKind tety = RS_TY_INFER;
            size_t talen = 0;
            (void)parse_type_full(p, &tsid, &tety, &tesid, &talen);
            expect(p, RS_TOK_GT);
        }
        return cp_unit(arena, core_tok.span);
    }

    /* Value-form core::mem::take (e.g. .map(core::mem::take)) */
    if (is_mem && RS_STR_EQ(fn_tok.text, fn_tok.text_len, "take") &&
        cur(p)->kind != RS_TOK_LPAREN) {
        RsExpr *fn_val = rs_new_expr(arena, RS_EXPR_VAR, core_tok.span);
        fn_val->u.var.name = "core::mem::take";
        fn_val->u.var.len = 15;
        fn_val->type = RS_TY_INFER;
        fn_val->struct_id = -1;
        return fn_val;
    }

    /* Extra path segments on external/std associated functions. */
    while (cur(p)->kind == RS_TOK_COLONCOLON) {
        RsLexer plx = p->lex;
        rs_lex_next(&plx);
        if (plx.cur.kind == RS_TOK_LT) break;
        advance(p);
        if (cur(p)->kind != RS_TOK_ID) break;
        fn_tok = *cur(p);
        advance(p);
    }

    /* Optional turbofish on core intrinsics (e.g. mem::transmute::<A, B>). */
    bool tf_have = false;
    RsTypeKind tf_type = RS_TY_INFER;
    RsTypeKind tf_elem = RS_TY_INFER;

    int tf_esid = -1;

    size_t tf_alen = 0;
    int tf_sid = -1;
    if (cur(p)->kind == RS_TOK_COLONCOLON) {
        advance(p);
        if (match(p, RS_TOK_LT)) {
            if (is_mem) {
                for (;;) {
                    split_shl_to_lt(p);
                    int tsid = -1;
                    RsTypeKind tty = parse_type_full_ex(p, &tsid, &tf_elem, &tf_esid, &tf_alen, NULL);
                    tf_type = tty;
                    tf_sid = tsid;
                    tf_have = true;
                    if (!match(p, RS_TOK_COMMA)) break;
                }
                if (cur(p)->kind == RS_TOK_SHR) {
                    p->lex.cur.kind = RS_TOK_GT;
                    p->lex.cur.text_len = 1;
                    p->lex.cur.span.len = 1;
                }
                expect(p, RS_TOK_GT);
            } else {
                int depth = 1;
                while (depth > 0 && cur(p)->kind != RS_TOK_EOF) {
                    if (cur(p)->kind == RS_TOK_LT) depth++;
                    else if (cur(p)->kind == RS_TOK_GT) depth--;
                    else if (cur(p)->kind == RS_TOK_SHR) {
                        if (depth >= 2) depth -= 2;
                        else { p->lex.cur.kind = RS_TOK_GT; p->lex.cur.text_len = 1; depth = 0; break; }
                    }
                    advance(p);
                }
            }
        }
    }

    if (cur(p)->kind != RS_TOK_LPAREN) {
        RsExpr *ve = rs_new_expr(arena, RS_EXPR_VAR, core_tok.span);
        if (RS_STR_EQ(mod_tok.text, mod_tok.text_len, "path") &&
            RS_STR_EQ(fn_tok.text, fn_tok.text_len, "is_separator")) {
            ve->u.var.name = "__cf_path_is_separator";
            ve->u.var.len = 22;
        } else {
            ve->u.var.name = fn_tok.text;
            ve->u.var.len = fn_tok.text_len;
        }
        ve->struct_id = -1;
        ve->type = RS_TY_INFER;
        return ve;
    }

    /* Call-form core intrinsics */
    expect(p, RS_TOK_LPAREN);
    RsExpr *a = NULL, *b = NULL, *c3 = NULL;
    if (cur(p)->kind != RS_TOK_RPAREN) {
        a = parse_expr(p);
        if (match(p, RS_TOK_COMMA) && cur(p)->kind != RS_TOK_RPAREN) {
            b = parse_expr(p);
            if (match(p, RS_TOK_COMMA) && cur(p)->kind != RS_TOK_RPAREN) {
                c3 = parse_expr(p);
                while (match(p, RS_TOK_COMMA) && cur(p)->kind != RS_TOK_RPAREN)
                    (void)parse_expr(p);
            }
        }
    }
    expect(p, RS_TOK_RPAREN);

    if (is_mem && RS_STR_EQ(fn_tok.text, fn_tok.text_len, "take") && a) {
        RsExpr *dst = cp_unwrap_borrow(arena, a);
        const char *old_name = cp_temp_name(arena, "take");
        RsExpr *zero = rs_new_expr(arena, RS_EXPR_DEFAULT, core_tok.span);
        zero->type = RS_TY_INFER;
        zero->struct_id = -1;
        RsExpr *blk = cp_unit(arena, core_tok.span);
        blk->type = RS_TY_INFER;
        rs_block_push(arena, &blk->u.if_expr.then_blk,
                      cp_let_stmt(arena, old_name, dst, dst->span));
        rs_block_push(arena, &blk->u.if_expr.then_blk,
                      cp_assign_from_expr(arena, dst, zero, core_tok.span));
        blk->u.if_expr.then_blk.tail = cp_var_expr(arena, old_name, core_tok.span);
        blk->u.if_expr.has_else = true;
        blk->u.if_expr.else_blk.tail = zero;
        return blk;
    }
    if (RS_STR_EQ(mod_tok.text, mod_tok.text_len, "hint")) {
        if (RS_STR_EQ(fn_tok.text, fn_tok.text_len, "black_box") && a)
            return a;
        RsExpr *blk = cp_unit(arena, core_tok.span);
        blk->type = RS_TY_INFER;
        return blk;
    }
    if (is_mem && RS_STR_EQ(fn_tok.text, fn_tok.text_len, "transmute") && a) {
        RsExpr *cast = rs_new_expr(arena, RS_EXPR_CAST, core_tok.span);
        cast->u.cast.expr = a;
        cast->u.cast.target = tf_type;
        cast->u.cast.target_struct_id = tf_sid;
        cast->u.cast.transmute = true;
        cast->type = tf_type;
        cast->struct_id = tf_sid;
        cast->elem_type = tf_elem;

        cast->elem_struct_id = tf_esid;

        cast->array_len = tf_alen;
        return cast;
    }
    if (is_mem && RS_STR_EQ(fn_tok.text, fn_tok.text_len, "transmute_copy") && a) {
        RsExpr *cast = rs_new_expr(arena, RS_EXPR_CAST, core_tok.span);
        cast->u.cast.expr = a;
        cast->u.cast.target = tf_type;
        cast->u.cast.target_struct_id = tf_sid;
        cast->u.cast.transmute = true;
        cast->type = tf_type;
        cast->struct_id = tf_sid;
        cast->elem_type = tf_elem;

        cast->elem_struct_id = tf_esid;

        cast->array_len = tf_alen;
        return cast;
    }
    if (is_mem && RS_STR_EQ(fn_tok.text, fn_tok.text_len, "forget") && a) {
        RsExpr *blk = cp_unit(arena, core_tok.span);
        rs_block_push(arena, &blk->u.if_expr.then_blk,
                      cp_let_stmt(arena, cp_temp_name(arena, "fg"), a, a->span));
        return blk;
    }
    if (is_mem && RS_STR_EQ(fn_tok.text, fn_tok.text_len, "replace") && a && b) {
        RsExpr *dst = cp_unwrap_borrow(arena, a);
        RsExpr *place = rs_new_expr(arena, RS_EXPR_UNARY, core_tok.span);
        place->u.unary.op = RS_UN_DEREF;
        place->u.unary.operand = dst;
        place->struct_id = -1;
        const char *old_name = cp_temp_name(arena, "old");
        RsExpr *blk = cp_unit(arena, core_tok.span);
        blk->type = RS_TY_INFER;
        rs_block_push(arena, &blk->u.if_expr.then_blk,
                      cp_let_stmt(arena, old_name, place, a->span));
        rs_block_push(arena, &blk->u.if_expr.then_blk,
                      cp_assign_from_expr(arena, place, b, core_tok.span));
        RsExpr *old_ref = cp_var_expr(arena, old_name, core_tok.span);
        blk->u.if_expr.then_blk.tail = old_ref;
        blk->u.if_expr.has_else = true;
        blk->u.if_expr.else_blk.tail = b;
        return blk;
    }
    if (is_mem && RS_STR_EQ(fn_tok.text, fn_tok.text_len, "swap") && a && b) {
        RsExpr *lhs = cp_unwrap_borrow(arena, a);
        RsExpr *rhs = cp_unwrap_borrow(arena, b);
        const char *tmp_name = cp_temp_name(arena, "swp");
        RsExpr *blk = cp_unit(arena, core_tok.span);
        rs_block_push(arena, &blk->u.if_expr.then_blk,
                      cp_let_stmt(arena, tmp_name, lhs, lhs->span));
        rs_block_push(arena, &blk->u.if_expr.then_blk,
                      cp_assign_from_expr(arena, lhs, rhs, core_tok.span));
        rs_block_push(arena, &blk->u.if_expr.then_blk,
                      cp_assign_from_expr(arena, rhs, cp_var_expr(arena, tmp_name, core_tok.span),
                                          core_tok.span));
        return blk;
    }
    if (is_ptr &&
        (RS_STR_EQ(fn_tok.text, fn_tok.text_len, "eq") ||
         RS_STR_EQ(fn_tok.text, fn_tok.text_len, "ne")) && a && b) {
        /* Pointer address equality (not value equality on references). */
        bool is_eq = RS_STR_EQ(fn_tok.text, fn_tok.text_len, "eq");
        RsExpr *call = rs_new_expr(arena, RS_EXPR_CALL, core_tok.span);
        call->struct_id = -1;
        call->u.call.name = is_eq ? "__cf_ptr_eq" : "__cf_ptr_ne";
        call->u.call.name_len = is_eq ? 11 : 11;
        rs_expr_list_push(arena, &call->u.call.args, a);
        rs_expr_list_push(arena, &call->u.call.args, b);
        return call;
    }
    if (is_ptr && RS_STR_EQ(fn_tok.text, fn_tok.text_len, "read") && a) {
        RsExpr *d = rs_new_expr(arena, RS_EXPR_UNARY, core_tok.span);
        d->u.unary.op = RS_UN_DEREF;
        d->u.unary.operand = a;
        return d;
    }
    if (is_ptr &&
        (RS_STR_EQ(fn_tok.text, fn_tok.text_len, "copy") ||
         RS_STR_EQ(fn_tok.text, fn_tok.text_len, "copy_nonoverlapping") ||
         RS_STR_EQ(fn_tok.text, fn_tok.text_len, "write_bytes"))) {
        if (!a || !b || !c3) {
            RsExpr *blk = cp_unit(arena, core_tok.span);
            blk->type = RS_TY_VOID;
            return blk;
        }
        bool is_copy = RS_STR_EQ(fn_tok.text, fn_tok.text_len, "copy");
        bool is_write = RS_STR_EQ(fn_tok.text, fn_tok.text_len, "write_bytes");
        RsExpr *call = rs_new_expr(arena, RS_EXPR_CALL, core_tok.span);
        call->struct_id = -1;
        call->u.call.name = is_write ? "__cf_memset" : is_copy ? "__cf_memmove" : "__cf_memcpy";
        call->u.call.name_len = is_write ? sizeof("__cf_memset") - 1
                                          : is_copy ? sizeof("__cf_memmove") - 1
                                                    : sizeof("__cf_memcpy") - 1;
        if (is_write) {
            /* write_bytes(dst, val, count) -> memset(dst, val, count) */
            rs_expr_list_push(arena, &call->u.call.args, a);
            rs_expr_list_push(arena, &call->u.call.args, b);
            rs_expr_list_push(arena, &call->u.call.args, c3);
        } else {
            /* copy(src, dst, count) -> memcpy/memmove(dst, src, count) */
            rs_expr_list_push(arena, &call->u.call.args, b);
            rs_expr_list_push(arena, &call->u.call.args, a);
            rs_expr_list_push(arena, &call->u.call.args, c3);
        }
        return call;
    }
    if (is_ptr && RS_STR_EQ(fn_tok.text, fn_tok.text_len, "write") && a && b) {
        RsStmt *st = rs_new_stmt(arena, RS_STMT_ASSIGN, core_tok.span);
        st->u.assign_s.is_deref = true;
        st->u.assign_s.deref_target = a;
        st->u.assign_s.op = RS_ASSIGN_EQ;
        st->u.assign_s.value = b;
        RsExpr *blk = cp_unit(arena, core_tok.span);
        rs_block_push(arena, &blk->u.if_expr.then_blk, st);
        return blk;
    }
    if (is_cmp && ((RS_STR_EQ(fn_tok.text, fn_tok.text_len, "min")) ||
                   (RS_STR_EQ(fn_tok.text, fn_tok.text_len, "max"))) && a && b) {
        bool is_min = (fn_tok.text[1] == 'i');
        return cp_cmp_minmax(p, core_tok.span, a, b, is_min);
    }

    if (RS_STR_EQ(mod_tok.text, mod_tok.text_len, "io") &&
        !a && ((RS_STR_EQ(fn_tok.text, fn_tok.text_len, "stdout")) ||
               (RS_STR_EQ(fn_tok.text, fn_tok.text_len, "stderr")) ||
               (RS_STR_EQ(fn_tok.text, fn_tok.text_len, "stdin")))) {
        RsExpr *call = rs_new_expr(arena, RS_EXPR_CALL, core_tok.span);
        if (RS_STR_EQ(fn_tok.text, fn_tok.text_len, "stderr")) {
            call->u.call.name = "__cf_io_stderr";
            call->u.call.name_len = sizeof("__cf_io_stderr") - 1;
        } else if (RS_STR_EQ(fn_tok.text, fn_tok.text_len, "stdin")) {
            call->u.call.name = "__cf_io_stdin";
            call->u.call.name_len = sizeof("__cf_io_stdin") - 1;
        } else {
            call->u.call.name = "__cf_io_stdout";
            call->u.call.name_len = sizeof("__cf_io_stdout") - 1;
        }
        call->struct_id = -1;
        return call;
    }
    if (RS_STR_EQ(mod_tok.text, mod_tok.text_len, "future") &&
        RS_STR_EQ(fn_tok.text, fn_tok.text_len, "poll_fn") && a) {
        RsExpr *call = rs_new_expr(arena, RS_EXPR_CALL, core_tok.span);
        call->u.call.name = "poll_fn";
        call->u.call.name_len = 7;
        call->struct_id = -1;
        rs_expr_list_push(arena, &call->u.call.args, a);
        return call;
    }
    if (RS_STR_EQ(mod_tok.text, mod_tok.text_len, "iter") &&
        RS_STR_EQ(fn_tok.text, fn_tok.text_len, "from_fn") && a) {
        RsExpr *call = rs_new_expr(arena, RS_EXPR_CALL, core_tok.span);
        call->u.call.name = "__cf_from_fn";
        call->u.call.name_len = 12;
        call->struct_id = -1;
        rs_expr_list_push(arena, &call->u.call.args, a);
        return call;
    }
    if (RS_STR_EQ(mod_tok.text, mod_tok.text_len, "iter") &&
        RS_STR_EQ(fn_tok.text, fn_tok.text_len, "successors") && a && b) {
        RsExpr *call = rs_new_expr(arena, RS_EXPR_CALL, core_tok.span);
        call->u.call.name = "__cf_successors";
        call->u.call.name_len = 15;
        call->struct_id = -1;
        rs_expr_list_push(arena, &call->u.call.args, a);
        rs_expr_list_push(arena, &call->u.call.args, b);
        return call;
    }
    if (RS_STR_EQ(mod_tok.text, mod_tok.text_len, "iter") &&
        RS_STR_EQ(fn_tok.text, fn_tok.text_len, "once") && a) {
        RsExpr *call = rs_new_expr(arena, RS_EXPR_CALL, core_tok.span);
        call->u.call.name = "__cf_once";
        call->u.call.name_len = 9;
        call->struct_id = -1;
        rs_expr_list_push(arena, &call->u.call.args, a);
        return call;
    }
    if (RS_STR_EQ(mod_tok.text, mod_tok.text_len, "iter") &&
        RS_STR_EQ(fn_tok.text, fn_tok.text_len, "empty") && !a) {
        RsExpr *call = rs_new_expr(arena, RS_EXPR_CALL, core_tok.span);
        call->u.call.name = "__cf_iter_empty";
        call->u.call.name_len = 15;
        call->struct_id = -1;
        return call;
    }
    if (RS_STR_EQ(mod_tok.text, mod_tok.text_len, "iter") &&
        RS_STR_EQ(fn_tok.text, fn_tok.text_len, "repeat") && a) {
        RsExpr *call = rs_new_expr(arena, RS_EXPR_CALL, core_tok.span);
        call->u.call.name = "__cf_repeat";
        call->u.call.name_len = 11;
        call->struct_id = -1;
        rs_expr_list_push(arena, &call->u.call.args, a);
        return call;
    }
    if (RS_STR_EQ(mod_tok.text, mod_tok.text_len, "iter") &&
        RS_STR_EQ(fn_tok.text, fn_tok.text_len, "repeat_with") && a) {
        RsExpr *call = rs_new_expr(arena, RS_EXPR_CALL, core_tok.span);
        call->u.call.name = "__cf_repeat_with";
        call->u.call.name_len = 16;
        call->struct_id = -1;
        rs_expr_list_push(arena, &call->u.call.args, a);
        return call;
    }
    if (RS_STR_EQ(mod_tok.text, mod_tok.text_len, "ascii") &&
        RS_STR_EQ(fn_tok.text, fn_tok.text_len, "escape_default") && a) {
        RsExpr *call = rs_new_expr(arena, RS_EXPR_CALL, core_tok.span);
        call->u.call.name = "once";
        call->u.call.name_len = 4;
        call->struct_id = -1;
        rs_expr_list_push(arena, &call->u.call.args, a);
        return call;
    }
    if (RS_STR_EQ(mod_tok.text, mod_tok.text_len, "str") &&
        RS_STR_EQ(fn_tok.text, fn_tok.text_len, "from_utf8_unchecked") && a) {
        RsExpr *call = rs_new_expr(arena, RS_EXPR_CALL, core_tok.span);
        call->u.call.name = "__cf_str_from_utf8_unchecked";
        call->u.call.name_len = 28;
        call->struct_id = -1;
        rs_expr_list_push(arena, &call->u.call.args, a);
        return call;
    }
    if (RS_STR_EQ(mod_tok.text, mod_tok.text_len, "str") &&
        RS_STR_EQ(fn_tok.text, fn_tok.text_len, "from_utf8") && a) {
        RsExpr *call = rs_new_expr(arena, RS_EXPR_CALL, core_tok.span);
        call->u.call.name = "__cf_str_from_utf8";
        call->u.call.name_len = 18;
        call->struct_id = -1;
        rs_expr_list_push(arena, &call->u.call.args, a);
        return call;
    }
    if (is_mem && tf_have &&
        ((RS_STR_EQ(fn_tok.text, fn_tok.text_len, "zeroed")) ||
         (RS_STR_EQ(fn_tok.text, fn_tok.text_len, "uninit")))) {
        RsExpr *d = rs_new_expr(arena, RS_EXPR_DEFAULT, core_tok.span);
        d->type = tf_type;
        d->struct_id = tf_sid;
        return d;
    }
    if (RS_STR_EQ(mod_tok.text, mod_tok.text_len, "env") &&
        !a && ((RS_STR_EQ(fn_tok.text, fn_tok.text_len, "args")) ||
               (RS_STR_EQ(fn_tok.text, fn_tok.text_len, "args_os")))) {
        bool is_os_args = RS_STR_EQ(fn_tok.text, fn_tok.text_len, "args_os");

        RsExpr *call = rs_new_expr(arena, RS_EXPR_CALL, core_tok.span);

        call->u.call.name = is_os_args ? "__cf_env_args_os" : "__cf_env_args";

        call->u.call.name_len = is_os_args ? 16 : 13;

        call->struct_id = -1;

        return call;

    }

    if (RS_STR_EQ(mod_tok.text, mod_tok.text_len, "env") &&
        ((RS_STR_EQ(fn_tok.text, fn_tok.text_len, "vars")) ||
         (RS_STR_EQ(fn_tok.text, fn_tok.text_len, "vars_os")))) {
        bool is_os = RS_STR_EQ(fn_tok.text, fn_tok.text_len, "vars_os");
        RsExpr *call = rs_new_expr(arena, RS_EXPR_CALL, core_tok.span);
        call->u.call.name = is_os ? "__cf_env_vars_os" : "__cf_env_vars";
        call->u.call.name_len = is_os ? 16 : 13;
        call->struct_id = -1;
        return call;
    }
    if (RS_STR_EQ(mod_tok.text, mod_tok.text_len, "env") && a &&
        RS_STR_EQ(fn_tok.text, fn_tok.text_len, "split_paths")) {
        RsExpr *call = rs_new_expr(arena, RS_EXPR_CALL, core_tok.span);
        call->u.call.name = "__cf_env_split_paths";
        call->u.call.name_len = 20;
        call->struct_id = -1;
        rs_expr_list_push(arena, &call->u.call.args, a);
        return call;
    }
    if (RS_STR_EQ(mod_tok.text, mod_tok.text_len, "env") && a &&
        ((RS_STR_EQ(fn_tok.text, fn_tok.text_len, "var")) ||
         (RS_STR_EQ(fn_tok.text, fn_tok.text_len, "var_os")))) {
        bool is_os = fn_tok.text_len == 6;
        RsExpr *call = rs_new_expr(arena, RS_EXPR_CALL, core_tok.span);
        call->u.call.name = is_os ? "__cf_env_var_os" : "__cf_std_env_var";
        call->u.call.name_len = is_os ? 15 : 16;
        call->struct_id = -1;
        rs_expr_list_push(arena, &call->u.call.args, a);
        return call;
    }
    if (RS_STR_EQ(mod_tok.text, mod_tok.text_len, "thread") &&
        RS_STR_EQ(fn_tok.text, fn_tok.text_len, "spawn") && a) {
        RsExpr *call = rs_new_expr(arena, RS_EXPR_CALL, core_tok.span);
        call->u.call.name = "__cf_thread_spawn";
        call->u.call.name_len = 17;
        call->struct_id = -1;
        rs_expr_list_push(arena, &call->u.call.args, a);
        return call;
    }
    if (RS_STR_EQ(mod_tok.text, mod_tok.text_len, "thread") &&
        RS_STR_EQ(fn_tok.text, fn_tok.text_len, "panicking")) {
        /* std::thread::panicking() -> false (see __cf_thread_panicking
         * in check.c/lower_calls.inc). Arguments, if any, are parsed
         * and discarded above. */
        RsExpr *call = rs_new_expr(arena, RS_EXPR_CALL, core_tok.span);
        call->u.call.name = "__cf_thread_panicking";
        call->u.call.name_len = sizeof("__cf_thread_panicking") - 1;
        call->struct_id = -1;
        return call;
    }
    if (RS_STR_EQ(mod_tok.text, mod_tok.text_len, "process") &&
        RS_STR_EQ(fn_tok.text, fn_tok.text_len, "exit") && a) {
        RsExpr *call = rs_new_expr(arena, RS_EXPR_CALL, core_tok.span);
        call->u.call.name = "__cf_process_exit";
        call->u.call.name_len = 17;
        call->struct_id = -1;
        rs_expr_list_push(arena, &call->u.call.args, a);
        return call;
    }
    (void)mod_tok;
    if (a) { a->rvalue_temp = true; return a; }
    RsExpr *blk = cp_unit(arena, core_tok.span);
    blk->type = RS_TY_INFER;
    return blk;
}

/* Called after consuming identifier "alloc" when next token is `::`. */
static RsExpr *try_parse_alloc_prelude(RsParser *p, RsTok alloc_tok) {
    RS_SHIM(RS_SHIM_PARSER_CORE_PRELUDE_PATHS, alloc_tok.span);
    if (g_cf.cli_flags & CLI_VERILOG) {
        cf_micro_diag_error_at(alloc_tok.span.line, alloc_tok.span.col,
                               "alloc is not supported with --verilog");
    }
    RsArena *arena = &p->mod->arena;
    expect(p, RS_TOK_COLONCOLON);
    RsTok mod_tok = expect(p, RS_TOK_ID);
    expect(p, RS_TOK_COLONCOLON);
    RsTok fn_tok = expect(p, RS_TOK_ID);
    bool is_alloc_mod = (RS_STR_EQ(mod_tok.text, mod_tok.text_len, "alloc"));
    expect(p, RS_TOK_LPAREN);
    RsExpr *a = NULL, *b = NULL;
    if (cur(p)->kind != RS_TOK_RPAREN) {
        a = parse_expr(p);
        if (match(p, RS_TOK_COMMA) && cur(p)->kind != RS_TOK_RPAREN) {
            b = parse_expr(p);
            while (match(p, RS_TOK_COMMA) && cur(p)->kind != RS_TOK_RPAREN)
                (void)parse_expr(p);
        }
    }
    expect(p, RS_TOK_RPAREN);

    const char *cname = NULL;
    if (is_alloc_mod && RS_STR_EQ(fn_tok.text, fn_tok.text_len, "alloc_bytes") && a) {
        cname = "__cf_alloc_bytes";
    } else if (is_alloc_mod && RS_STR_EQ(fn_tok.text, fn_tok.text_len, "realloc_bytes") && a && b) {
        cname = "__cf_realloc_bytes";
    } else if (is_alloc_mod && RS_STR_EQ(fn_tok.text, fn_tok.text_len, "dealloc_bytes") && a) {
        cname = "__cf_dealloc_bytes";
    }
    if (cname) {
        RsExpr *call = rs_new_expr(arena, RS_EXPR_CALL, alloc_tok.span);
        call->u.call.name = cname;
        call->u.call.name_len = strlen(cname);
        rs_expr_list_push(arena, &call->u.call.args, a);
        if (b) rs_expr_list_push(arena, &call->u.call.args, b);
        return call;
    }
    (void)mod_tok;
    if (a) { a->rvalue_temp = true; return a; }
    RsExpr *blk = cp_unit(arena, alloc_tok.span);
    blk->type = RS_TY_INFER;
    return blk;
}
