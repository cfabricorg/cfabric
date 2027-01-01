/* Erase lightweight generics after preprocessing. The runtime sees the same
 * object pointer regardless of a container's compile-time element type. */
static void objc_prepare_types(void) {
    oc_end = g_cf.tok_count;
    unsigned start = 0, callback = 0, limit = 0;
    for (unsigned j = 0; j+6 < oc_end; j++) {
        if (oc_kind(j) == TOK_KW_VOID && oc_kind(j+2) == TOK_CARET && oc_is(j+5,"BOOL")) {
            oc_line = g_cf.tokens[j].line;
            oc_emit("typedef void *__cf_bool_block;"
                    "struct __cf_handler { void *isa; int flags,reserved; void (*invoke)(void *,unsigned char); };"
                    "static void __cf_call_bool(struct __cf_handler *h,unsigned char b) { h->invoke(h,b); }");
            break;
        }
    }
    for (unsigned i = 0; i < oc_end; i++) {
        oc_line = g_cf.tokens[i].line;
        /* AUDIT[RED] OBJC-05 (source): hardcodes void(^)(BOOL) only; 5 generic classes; rewrites C .class */
        if (oc_kind(i) == TOK_KW_VOID && oc_kind(i+1) == TOK_LPAREN &&
            oc_kind(i+2) == TOK_CARET && oc_kind(i+3) == TOK_RPAREN &&
            oc_kind(i+4) == TOK_LPAREN && oc_is(i+5,"BOOL") && oc_kind(i+6) == TOK_RPAREN &&
            oc_kind(i+7) == TOK_RPAREN && oc_kind(i+8) == TOK_IDENT) {
            oc_copy(start,i);
            oc_emit("__cf_bool_block");
            callback = i+8;
            limit = callback+1;
            while (limit < oc_end && oc_kind(limit) != TOK_LBRACE && oc_kind(limit) != TOK_SEMI) limit++;
            if (oc_kind(limit) == TOK_LBRACE) limit = oc_close(limit,TOK_LBRACE,TOK_RBRACE);
            start = i+7;
            i += 6;
        } else if (i > callback && i < limit && oc_same(i,callback) && oc_kind(i+1) == TOK_LPAREN) {
            oc_copy(start,i);
            oc_emit("__cf_call_bool("); oc_copy(i,i+1); oc_emit(",");
            start = i+2;
            i++;
        } else if ((oc_is(i, "NSArray") || oc_is(i,"NSMutableArray") || oc_is(i,"NSDictionary") ||
             oc_is(i,"NSMutableDictionary") || oc_is(i,"id")) && oc_kind(i+1) == TOK_LT) {
            oc_copy(start,i+1);
            i = oc_close(i+1,TOK_LT,TOK_GT);
            start = i+1;
        } else if (oc_kind(i) == TOK_IDENT && oc_kind(i+1) == TOK_DOT && oc_is(i+2,"class") &&
                   isupper((unsigned char)g_cf.pp_buf[g_cf.tokens[i].val])) {
            oc_copy(start,i);
            oc_emit("["); oc_copy(i,i+1); oc_emit("class]");
            i += 2;
            start = i+1;
        }
    }
    if (!start) return;
    oc_copy(start,oc_end);
    g_cf.tok_count -= oc_end;
    memmove(g_cf.tokens,g_cf.tokens+oc_end,g_cf.tok_count*sizeof(Token));
}
