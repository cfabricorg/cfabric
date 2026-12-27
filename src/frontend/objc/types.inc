/* Erase lightweight generics after preprocessing. The runtime sees the same
 * object pointer regardless of a container's compile-time element type. */
static void objc_prepare_types(void) {
    oc_end = g_cf.tok_count;
    unsigned start = 0;
    for (unsigned i = 0; i < oc_end; i++) {
        oc_line = g_cf.tokens[i].line;
        if ((oc_is(i, "NSArray") || oc_is(i,"NSMutableArray") || oc_is(i,"NSDictionary") ||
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
