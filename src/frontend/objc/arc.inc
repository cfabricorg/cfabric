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

typedef struct {
    unsigned name, level;
    char lifetime;
} ObjLocal;

static char oc_qualifier(unsigned i) {
    if (oc_is(i,"__weak")) return 'w';
    if (oc_is(i,"__strong")) return 's';
    if (oc_is(i,"__unsafe_unretained")) return 'u';
    if (oc_is(i,"__autoreleasing")) return 'a';
    return 0;
}

/* A capitalized typedef can be a C struct such as NSRect. */
static bool oc_object_class(unsigned type) {
    const char *builtin[] = {"NSObject","NSString","NSArray","NSNumber","NSValue",
                             "NSDictionary","NSMutableArray","NSMutableDictionary"};
    for (unsigned j = 0; j < sizeof(builtin)/sizeof(*builtin); j++)
        if (oc_is(type,builtin[j])) return true;
    for (unsigned j = 0; j < oc_end; j++)
        if ((oc_at(j,"interface") || oc_at(j,"class")) && oc_same(j+2,type)) return true;
    return false;
}

static char oc_local(const ObjLocal *locals, unsigned n, unsigned i) {
    if (oc_kind(i) != TOK_IDENT || oc_kind(i-1) == TOK_DOT ||
        oc_kind(i-1) == TOK_ARROW || oc_kind(i+1) == TOK_COLON) return 0;
    while (n--) if (oc_same(locals[n].name,i)) return locals[n].lifetime;
    return 0;
}

/* Never read the storage of a registered weak reference directly. */
static void oc_arc_expr(const ObjLocal *locals, unsigned n, unsigned a, unsigned b) {
    for (; a < b; a++) {
        if (oc_local(locals,n,a) == 'w') {
            oc_emit("objc_loadWeak(&"); oc_copy(a,a+1); oc_emit(")");
        } else oc_copy(a,a+1);
    }
}

static void oc_arc_value(const ObjLocal *locals, unsigned n, char life, unsigned a, unsigned b) {
    if (a == b) { oc_emit("0"); return; }
    bool owned = oc_owned(a,b);
    const char *wrap = NULL;
    if (life == 's' && !owned) wrap = "objc_retain";
    else if (life != 's' && owned) wrap = "objc_autorelease";
    else if (life == 'a') wrap = "objc_retainAutorelease";
    if (wrap) oc_emit("%s(",wrap);
    oc_arc_expr(locals,n,a,b);
    if (wrap) oc_emit(")");
}

static void objc_expand_arc(void) {
    oc_end = g_cf.tok_count;
    /* Check source sends before generating retain/release calls and before
     * skipping initializer tokens. A unary selector follows a receiver. */
    for (unsigned j = 1; j+1 < oc_end; j++) {
        if (oc_kind(j+1) != TOK_RBRACK ||
            (oc_kind(j-1) != TOK_IDENT && oc_kind(j-1) != TOK_RBRACK &&
             oc_kind(j-1) != TOK_RPAREN)) continue;
        if (oc_is(j,"retain") || oc_is(j,"release") || oc_is(j,"autorelease") ||
            oc_is(j,"retainCount") || oc_is(j,"dealloc"))
            cf_die(g_cf.tokens[j].line, "explicit memory management is forbidden under ARC");
    }
    ObjLocal locals[512];
    unsigned n = 0, depth = 0;
    oc_line = 1;
    oc_emit("extern void *objc_retain(void *); extern void objc_release(void *);"
            "extern void *objc_autorelease(void *); extern void *objc_retainAutorelease(void *);"
            "extern void *objc_storeWeak(void **,void *); extern void *objc_loadWeak(void **);"
            "extern void objc_destroyWeak(void **);"
            "static void __cf_drop_strong(void **p) { objc_release(*p); }"
            "static void __cf_assign_strong(void **p, void *v) { void *old=*p; *p=v; objc_release(old); }");
    for (unsigned i = 0; i < oc_end; i++) {
        int k = oc_kind(i);
        oc_line = g_cf.tokens[i].line;
        /* Ivar ownership is resolved with property synthesis. */
        if (oc_at(i,"interface")) {
            unsigned start = i;
            while (i < oc_end && !oc_at(i,"end")) i++;
            if (i == oc_end) cf_die(oc_line,"unterminated Objective-C interface");
            oc_copy(start,i+2);
            i++;
            continue;
        }
        if (k == TOK_LBRACE) depth++;
        if (k == TOK_RBRACE && depth) {
            depth--;
            while (n && locals[n-1].level > depth) n--;
        }
        bool stmt = i && depth && (oc_kind(i-1) == TOK_SEMI || oc_kind(i-1) == TOK_LBRACE ||
                                   oc_kind(i-1) == TOK_RBRACE);
        if (stmt && k == TOK_IDENT) {
            char life = oc_qualifier(i);
            unsigned type = i + !!life, endtype = type;
            if (oc_is(type,"id") || oc_is(type,"Class")) endtype++;
            else if (oc_kind(type+1) == TOK_STAR && oc_object_class(type)) endtype += 2;
            if (endtype > type) {
                char post = oc_qualifier(endtype);
                if (life && post) cf_die(oc_line,"multiple ARC lifetime qualifiers");
                if (!life) life = post ? post : 's';
                unsigned name = endtype + !!post;
                if (oc_kind(name) == TOK_IDENT &&
                    (oc_kind(name+1) == TOK_ASSIGN || oc_kind(name+1) == TOK_SEMI)) {
                    if (n == 512) cf_die(oc_line, "too many ARC locals");
                    unsigned end = oc_expr_end(name+1);
                    oc_copy(type,endtype); oc_copy(name,name+1);
                    if (life == 's') oc_emit("__attribute__((cleanup(__cf_drop_strong)))");
                    if (life == 'w') {
                        oc_emit("__attribute__((cleanup(objc_destroyWeak))) = 0; objc_storeWeak(&");
                        oc_copy(name,name+1); oc_emit(",");
                    } else oc_emit("=");
                    oc_arc_value(locals,n,life,name+1 == end ? end : name+2,end);
                    if (life == 'w') oc_emit(")");
                    locals[n++] = (ObjLocal){name,depth,life};
                    i = end-1;
                    continue;
                }
            }
        }
        char life = oc_local(locals,n,i);
        /* AUDIT[BLACK] OBJC-01 (source): ARC assign rewrite gated on stmt; if(c) x=y skips retain/release */
        if (life && stmt && oc_kind(i+1) == TOK_ASSIGN) {
            unsigned end = oc_expr_end(i+2);
            if (life == 's' || life == 'w') {
                oc_emit(life == 's' ? "__cf_assign_strong(&" : "objc_storeWeak(&");
                oc_copy(i,i+1); oc_emit(",");
            } else oc_copy(i,i+2);
            oc_arc_value(locals,n,life,i+2,end);
            if (life == 's' || life == 'w') oc_emit(")");
            i = end-1;
        /* AUDIT[BLACK] OBJC-02 (source): ARC return only matches bare ident; return (x) causes UAF */
        } else if (k == TOK_KW_RETURN && oc_local(locals,n,i+1) == 's' && oc_kind(i+2)==TOK_SEMI) {
            oc_emit("return objc_retainAutorelease("); oc_copy(i+1,i+2); oc_emit(")");
            i++;
        } else oc_arc_expr(locals,n,i,i+1);
    }
    g_cf.tok_count -= oc_end;
    memmove(g_cf.tokens,g_cf.tokens+oc_end,g_cf.tok_count*sizeof(Token));
}
