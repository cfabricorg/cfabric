/* Typed block literals. A literal uses the Apple stack block layout, including
 * copy/dispose helpers for captured objects. The invoke function takes the
 * hidden block pointer followed by the declared parameters. */
typedef struct {
    unsigned type, name;
    unsigned object;
} ObjCapture;

typedef struct {
    unsigned start, body, end, ncap, params, last, scope, limit;
    char name[64];
    ObjCapture cap[32];
} ObjBlock;

static bool oc_same(unsigned a, unsigned b) {
    if (oc_kind(a) != TOK_IDENT || oc_kind(b) != TOK_IDENT) return false;
    Token x = g_cf.tokens[a], y = g_cf.tokens[b];
    return x.len == y.len && !memcmp(g_cf.pp_buf+x.val, g_cf.pp_buf+y.val, x.len);
}

static bool oc_scalar(unsigned i) {
    switch (oc_kind(i)) {
    case TOK_KW_LONG: case TOK_KW_CHAR: case TOK_KW_DOUBLE: case TOK_KW_INT:
    case TOK_KW_FLOAT: case TOK_KW_BOOL: case TOK_KW_UNSIGNED: return true;
    default: return oc_is(i, "NSInteger") || oc_is(i,"NSUInteger") || oc_is(i,"BOOL");
    }
}

static void oc_captures(ObjBlock *b, unsigned fn) {
    for (unsigned j = fn; j+1 < b->start; j++) {
        if (j && oc_kind(j-1) != TOK_LPAREN && oc_kind(j-1) != TOK_COMMA &&
            oc_kind(j-1) != TOK_LBRACE && oc_kind(j-1) != TOK_SEMI &&
            oc_kind(j-1) != TOK_KW_CONST) continue;
        unsigned object = oc_is(j, "id") ? 3 : oc_is(j, "__cf_bool_block") ? 7 : 0;
        unsigned name = j+1;
        /* AUDIT[BLACK] OBJC-03 (source): marks ANY Ident* (FILE*, NSRect*) as BLOCK_FIELD_IS_OBJECT -> crash */
        if (oc_kind(j) == TOK_IDENT && oc_kind(j+1) == TOK_STAR) {
            object = 3;
            name++;
        } else if (oc_kind(j+1) == TOK_STAR && oc_scalar(j)) name++;
        else if (!object && !oc_scalar(j)) continue;
        if (oc_kind(name) != TOK_IDENT) continue;
        bool referenced = false;
        for (unsigned k = b->body+1; k < b->end; k++)
            if (oc_same(k, name) && oc_kind(k-1) != TOK_DOT && oc_kind(k+1) != TOK_COLON)
                referenced = true;
        for (unsigned k = b->params; k < b->last; k++) if (oc_same(k,name)) referenced = false;
        if (!referenced) continue;
        if (b->ncap == 32) cf_die(oc_line, "too many Objective-C block captures");
        for (unsigned k = 0; k < b->ncap; k++)
            if (oc_same(name, b->cap[k].name)) cf_die(oc_line, "ambiguous shadowed block capture");
        b->cap[b->ncap++] = (ObjCapture){j, name, object};
    }
}

static void oc_block_helpers(ObjBlock *b) {
    unsigned key = b->start;
    oc_emit("struct __cf_b%u { void *isa; int flags, reserved; void *invoke; void *descriptor;", key);
    for (unsigned k = 0; k < b->ncap; k++) {
        oc_copy(b->cap[k].type,b->cap[k].name);
        oc_emit("v%u;", k);
    }
    oc_emit("}; static void __cf_copy%u(struct __cf_b%u *to, struct __cf_b%u *from) {", key,key,key);
    for (unsigned k = 0; k < b->ncap; k++)
        if (b->cap[k].object) oc_emit("_Block_object_assign(&to->v%u, from->v%u, %u);", k,k,b->cap[k].object);
    oc_emit("} static void __cf_drop%u(struct __cf_b%u *from) {", key,key);
    for (unsigned k = 0; k < b->ncap; k++)
        if (b->cap[k].object) oc_emit("_Block_object_dispose(from->v%u, %u);", k,b->cap[k].object);
    oc_emit("} static struct __cf_descriptor __cf_desc%u = {0, sizeof(struct __cf_b%u),"
            "(void *)__cf_copy%u,(void *)__cf_drop%u}; static", key,key,key,key);
    if (*b->name) oc_copy(key, key+1);
    else oc_emit("void");
    oc_emit("__cf_invoke%u(struct __cf_b%u *ctx", key,key);
    if (b->params < b->last && oc_kind(b->params) != TOK_KW_VOID) {
        oc_emit(",");
        oc_copy(b->params, b->last);
    }
    oc_emit(") {");
    for (unsigned k = 0; k < b->ncap; k++) {
        if (!b->cap[k].object) oc_emit("const");
        oc_copy(b->cap[k].type,b->cap[k].name+1);
        oc_emit("=ctx->v%u;",k);
    }
    oc_copy(b->body+1, b->end);
    oc_emit("}");
}

static void objc_expand_captures(void) {
    oc_end = g_cf.tok_count;
    unsigned fn = 0, depth = 0, n = 0;
    ObjBlock blocks[64];
    for (unsigned i = 0; i+9 < oc_end; i++) {
        if (!depth && (oc_kind(i) == TOK_SEMI || oc_at(i,"end"))) fn = i + (oc_kind(i)==TOK_SEMI ? 1 : 2);
        if (oc_kind(i) == TOK_LBRACE) depth++;
        if (oc_kind(i) == TOK_RBRACE && depth && !--depth) {
            for (unsigned j = 0; j < n; j++) if (blocks[j].scope == fn) blocks[j].limit = i;
            fn = i+1;
        }
        /* AUDIT[RED] OBJC-06 (source): blocks only parse after ':' or 1-tok decl; no __block; direct invoke */
        bool literal = depth && i && oc_kind(i-1) == TOK_COLON && oc_kind(i) == TOK_CARET;
        if (!literal && (!depth || oc_kind(i+1) != TOK_LPAREN || oc_kind(i+2) != TOK_CARET ||
            oc_kind(i+3) != TOK_IDENT || oc_kind(i+4) != TOK_RPAREN || oc_kind(i+5) != TOK_LPAREN)) continue;
        unsigned eq = literal ? i-1 : oc_close(i+5,TOK_LPAREN,TOK_RPAREN)+1;
        if (!literal && (oc_kind(eq) != TOK_ASSIGN || oc_kind(eq+1) != TOK_CARET)) continue;
        oc_line = g_cf.tokens[i].line;
        if (n == 64) cf_die(oc_line,"too many Objective-C blocks");
        ObjBlock *b = &blocks[n];
        *b = (ObjBlock){.start=i, .scope=fn, .limit=oc_end};
        if (!literal) oc_name(i+3,b->name,sizeof(b->name));
        unsigned p = eq+2;
        if (oc_scalar(p) || oc_kind(p) == TOK_KW_VOID) p++;
        if (oc_kind(p) == TOK_LPAREN) {
            b->params = p+1;
            b->last = oc_close(p,TOK_LPAREN,TOK_RPAREN);
            p = b->last+1;
        }
        b->body = p;
        b->end = oc_close(p,TOK_LBRACE,TOK_RBRACE);
        oc_captures(b,fn);
        if (!b->ncap && !b->params && oc_kind(i) == TOK_KW_VOID) continue;
        if (!n) oc_emit("extern void *_NSConcreteStackBlock[32];"
                        "extern void _Block_object_assign(void *,void *,int);"
                        "extern void _Block_object_dispose(void *,int);"
                        "struct __cf_descriptor {unsigned long reserved,size; void *copy,*dispose;};");
        n++;
        i = b->end;
    }
    if (!n) return;
    /* Helpers must precede the enclosing function. Re-emit its local block
     * declarations and direct calls with their hidden context argument. */
    for (unsigned i = 0; i < oc_end; i++) {
        for (unsigned j = 0; j < n; j++)
            if (blocks[j].scope == i) oc_block_helpers(&blocks[j]);
        bool handled = false;
        for (unsigned j = 0; j < n; j++) {
            ObjBlock *b = &blocks[j];
            unsigned key = b->start;
            if (i == key) {
                if (*b->name) oc_emit("struct __cf_b%u *%s =",key,b->name);
                oc_emit("&(struct __cf_b%u){_NSConcreteStackBlock,33554432,0,"
                        "(void *)__cf_invoke%u,&__cf_desc%u",key,key,key);
                for (unsigned k = 0; k < b->ncap; k++) {
                    oc_emit(",");
                    oc_copy(b->cap[k].name,b->cap[k].name+1);
                }
                oc_emit("}");
                i = b->end;
                handled = true;
                break;
            }
            if (i > b->end && i < b->limit && oc_is(i,b->name) && oc_kind(i+1)==TOK_LPAREN) {
                oc_emit("__cf_invoke%u(%s%s",key,b->name,oc_kind(i+2)==TOK_RPAREN ? "" : ",");
                i++;
                handled = true;
                break;
            }
        }
        if (!handled) oc_copy(i,i+1);
    }
    g_cf.tok_count -= oc_end;
    memmove(g_cf.tokens,g_cf.tokens+oc_end,g_cf.tok_count*sizeof(Token));
}
