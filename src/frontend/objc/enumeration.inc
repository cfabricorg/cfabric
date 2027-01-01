/* Keep the user's body as one C for statement so break and continue have
 * their ordinary targets. The compound literal lives in the enclosing scope. */
/* AUDIT[ORANGE] OBJC-15 (source): for-in misses pre-declared vars and runs after objc_expand_arc */
static void objc_expand_enumeration(void) {
    oc_end = g_cf.tok_count;
    bool used = false;
    unsigned start = 0;
    for (unsigned i = 0; i + 4 < oc_end; i++) {
        if (oc_kind(i) != TOK_KW_FOR || oc_kind(i+1) != TOK_LPAREN) continue;
        unsigned in = i+3;
        if (oc_kind(in) == TOK_STAR) in++;
        if (oc_kind(in) != TOK_IDENT || !oc_is(in+1, "in")) continue;
        unsigned close = oc_close(i+1, TOK_LPAREN, TOK_RPAREN);
        if (close <= in+2) cf_die(g_cf.tokens[i].line, "missing fast enumeration collection");
        oc_line = g_cf.tokens[i].line;
        if (!used) {
            /* The first eight words are NSFastEnumerationState on Apple LP64. */
            oc_emit("struct __cf_enum { unsigned long state; void **items; unsigned long *mutations;"
                    "unsigned long extra[5]; void *buf[16]; void *collection;"
                    "unsigned long next, count, version; };");
            used = true;
        }
        oc_copy(start, i);
        char name[128];
        oc_name(in, name, sizeof(name));
        oc_emit("for (id __cf_it_%u = __cf_enum_begin(&(struct __cf_enum){0},(", i);
        oc_copy(in+2, close);
        oc_emit(")), %s = __cf_enum_next(__cf_it_%u); %s; %s = __cf_enum_next(__cf_it_%u))",
                name, i, name, name, i);
        start = close+1;
        i = close;
    }
    if (!used) return;
    oc_copy(start, oc_end);
    oc_emit("extern void objc_enumerationMutation(id);"
            "static id __cf_enum_begin(struct __cf_enum *it, id c) { it->collection=c; return it; }"
            "static id __cf_enum_next(struct __cf_enum *it) {"
            " if (it->next == it->count) {"
            "   int first = it->count == 0;"
            "   it->count = [it->collection countByEnumeratingWithState:it objects:it->buf count:16];"
            "   if (!it->count) return 0;"
            "   if (first) it->version = *it->mutations;"
            "   it->next = 0;"
            " }"
            " if (it->version != *it->mutations) objc_enumerationMutation(it->collection);"
            " return it->items[it->next++]; }");
    g_cf.tok_count -= oc_end;
    memmove(g_cf.tokens, g_cf.tokens + oc_end, g_cf.tok_count * sizeof(Token));
}
