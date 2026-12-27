/* A directly invoked, nonescaping void (^)(void) with no captures can use a
 * private C function. Keep the local declarator for normal scope checking.
 * Reject every other use: a function pointer is not an Apple block object. */
static void objc_lift_blocks(void) {
    unsigned depth = 0;
    uint32_t end = g_cf.tok_count;
    for (uint32_t i = 0; i + 10 < end; i++) {
        Token *t = g_cf.tokens + i;
        if (t->kind == TOK_LBRACE) depth++;
        if (t->kind == TOK_RBRACE && depth) depth--;
        if (!depth || t[0].kind != TOK_KW_VOID || t[1].kind != TOK_LPAREN ||
            t[2].kind != TOK_CARET || t[3].kind != TOK_IDENT || t[4].kind != TOK_RPAREN ||
            t[5].kind != TOK_LPAREN || t[6].kind != TOK_KW_VOID || t[7].kind != TOK_RPAREN ||
            t[8].kind != TOK_ASSIGN || t[9].kind != TOK_CARET || t[10].kind != TOK_LBRACE) continue;

        uint32_t line = t->line, body = i + 10, after = body + 1;
        unsigned nested = 1;
        for (; after < end && nested; after++) {
            if (g_cf.tokens[after].kind == TOK_LBRACE) nested++;
            if (g_cf.tokens[after].kind == TOK_RBRACE) nested--;
        }
        if (after >= end || g_cf.tokens[after].kind != TOK_SEMI)
            cf_die(line, "expected '};' after Objective-C block");
        nested = 1;
        for (uint32_t j = after + 1; j < end && nested; j++) {
            Token *use = &g_cf.tokens[j];
            if (use->kind == TOK_LBRACE) nested++;
            if (use->kind == TOK_RBRACE) nested--;
            if (use->kind != TOK_IDENT || use->len != t[3].len ||
                memcmp(g_cf.pp_buf + use->val, g_cf.pp_buf + t[3].val, use->len)) continue;
            if (j + 2 >= end || use[1].kind != TOK_LPAREN || use[2].kind != TOK_RPAREN ||
                g_cf.tokens[j - 1].kind == TOK_AMP)
                cf_die(use->line, "only direct calls to local Objective-C blocks are supported");
        }

        char name[64];
        int length = snprintf(name, sizeof(name), "__cf_objc_block_%u", i);
        size_t offset = s_pp_output.len;
        cf_pp_emit_str(name);
        pp_reserve(&s_pp_output, 1);
        s_pp_output.data[s_pp_output.len] = 0;
        g_cf.pp_buf = s_pp_output.data;
        t[2].kind = TOK_STAR;
        t[9] = (Token){.kind = TOK_IDENT, .line = line, .len = length, .val = offset};
        emit_tok(TOK_KW_STATIC, 0, line, 0);
        emit_tok(TOK_KW_VOID, 0, line, 0);
        emit_tok(TOK_IDENT, length, line, offset);
        emit_tok(TOK_LPAREN, 0, line, 0);
        emit_tok(TOK_KW_VOID, 0, line, 0);
        emit_tok(TOK_RPAREN, 0, line, 0);
        /* emit_tok may grow the token arena. Only retain indices across calls. */
        for (uint32_t j = body; j < after; j++) {
            Token token = g_cf.tokens[j];
            emit_tok(token.kind, token.len, token.line, token.val);
        }
        memmove(g_cf.tokens + body, g_cf.tokens + after, (g_cf.tok_count - after) * sizeof(Token));
        g_cf.tok_count -= after - body;
        end -= after - body;
        i = body;
    }
}
