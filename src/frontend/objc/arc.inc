/* Automatic strong locals use the C cleanup path, which already handles
 * return, break, continue and ordinary lexical scope exits. */
static bool oc_owned(unsigned a, unsigned b) {
    if (oc_kind(a) != TOK_LBRACK) return false;
    unsigned sel = a+2;
    if (oc_kind(a+1) == TOK_LBRACK) sel = oc_close(a+1,TOK_LBRACK,TOK_RBRACK)+1;
    if (sel >= b || oc_kind(sel) != TOK_IDENT) return false;
    char name[128];
    oc_name(sel,name,sizeof(name));
    const char *families[] = {"alloc","init","new","copy","mutableCopy"};
    for (unsigned j = 0; j < 5; j++) {
        size_t len = strlen(families[j]);
        if (!strncmp(name,families[j],len) && !islower((unsigned char)name[len])) return true;
    }
    return false;
}

static unsigned oc_expr_end(unsigned i) {
    for (; i < oc_end; i++) {
        int k = oc_kind(i);
        if (k == TOK_SEMI) return i;
        if (k == TOK_LPAREN) i = oc_close(i,TOK_LPAREN,TOK_RPAREN);
        else if (k == TOK_LBRACK) i = oc_close(i,TOK_LBRACK,TOK_RBRACK);
        else if (k == TOK_LBRACE) i = oc_close(i,TOK_LBRACE,TOK_RBRACE);
        else if (k == TOK_COMMA || k == TOK_RBRACE) break;
    }
    cf_die(oc_line, "expected single ARC initialization or assignment");
    return i;
}

static void objc_expand_arc(void) {
    oc_end = g_cf.tok_count;
    unsigned names[512], levels[512], n = 0, depth = 0;
    oc_line = 1;
    oc_emit("extern void *objc_retain(void *); extern void objc_release(void *);"
            "extern void *objc_retainAutorelease(void *);"
            "static void __cf_drop_strong(void **p) { objc_release(*p); }"
            "static void __cf_assign_strong(void **p, void *v) { void *old=*p; *p=v; objc_release(old); }");
    for (unsigned i = 0; i < oc_end; i++) {
        int k = oc_kind(i);
        oc_line = g_cf.tokens[i].line;
        if (k == TOK_LBRACE) depth++;
        if (k == TOK_RBRACE && depth) {
            depth--;
            while (n && levels[n-1] > depth) n--;
        }
        bool stmt = i && depth && (oc_kind(i-1) == TOK_SEMI || oc_kind(i-1) == TOK_LBRACE ||
                                   oc_kind(i-1) == TOK_RBRACE);
        if (stmt && oc_kind(i) == TOK_IDENT) {
            unsigned name = i;
            if (oc_is(i,"id")) name++;
            else if (oc_kind(i+1) == TOK_STAR && isupper((unsigned char)g_cf.pp_buf[g_cf.tokens[i].val]))
                name += 2;
            if (name > i && oc_kind(name) == TOK_IDENT &&
                (oc_kind(name+1) == TOK_ASSIGN || oc_kind(name+1) == TOK_SEMI)) {
                if (n == 512) cf_die(oc_line, "too many ARC locals");
                names[n] = name;
                levels[n++] = depth;
                oc_copy(i,name+1);
                oc_emit("__attribute__((cleanup(__cf_drop_strong))) =");
                unsigned end = oc_expr_end(name+1);
                if (end == name+1) oc_emit("0");
                else {
                    if (!oc_owned(name+2,end)) oc_emit("objc_retain(");
                    oc_copy(name+2,end);
                    if (!oc_owned(name+2,end)) oc_emit(")");
                }
                i = end-1;
                continue;
            }
        }
        bool replaced = false;
        if (n && (k == TOK_KW_RETURN || (stmt && oc_kind(i+1) == TOK_ASSIGN))) {
            for (unsigned j = n; j-- > 0;) {
                if (k == TOK_KW_RETURN && oc_same(names[j],i+1) && oc_kind(i+2)==TOK_SEMI) {
                    oc_emit("return objc_retainAutorelease(");
                    oc_copy(i+1,i+2);
                    oc_emit(")");
                    i++;
                } else if (oc_same(names[j],i)) {
                    unsigned end = oc_expr_end(i+2);
                    bool owned = oc_owned(i+2,end);
                    oc_emit("__cf_assign_strong(&"); oc_copy(i,i+1);
                    oc_emit(owned ? "," : ",objc_retain(");
                    oc_copy(i+2,end);
                    oc_emit(owned ? ")" : "))");
                    i = end-1;
                } else continue;
                replaced = true;
                break;
            }
        }
        if (!replaced) oc_copy(i,i+1);
    }
    g_cf.tok_count -= oc_end;
    memmove(g_cf.tokens,g_cf.tokens+oc_end,g_cf.tok_count*sizeof(Token));
}
