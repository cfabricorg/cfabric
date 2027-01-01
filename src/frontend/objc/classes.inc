/* Lower method bodies to C functions before the C declaration pass. Original
 * tokens stay in the front of the arena until expansion finishes. Token and
 * spelling buffers can both move, so keep indices instead of pointers. */
#include <stdarg.h>
typedef struct {
    char name[64], parent[64];
    struct { char name[64], property[64], encoding, ownership; bool readonly, dynamic; unsigned type, end; } fields[64];
    unsigned nfield, nproto;
    char protocols[16][64];
    bool implemented;
} ObjClass;
typedef struct {
    char selector[128], encoding[128];
    bool meta;
    unsigned start, body, end;
} ObjImp;
static ObjClass oc_classes[128];
static ObjImp oc_methods[512];
static unsigned oc_nclass, oc_nmethod, oc_end, oc_line;

static int oc_kind(unsigned i) {
    return i < oc_end ? g_cf.tokens[i].kind : TOK_EOF;
}

static bool oc_is(unsigned i, const char *name) {
    if (oc_kind(i) != TOK_IDENT) return false;
    Token t = g_cf.tokens[i];
    return t.len == strlen(name) && !memcmp(g_cf.pp_buf + t.val, name, t.len);
}

static bool oc_at(unsigned i, const char *name) {
    return oc_kind(i) == TOK_OBJC_AT && oc_is(i + 1, name);
}

static void oc_name(unsigned i, char *out, size_t cap) {
    if (oc_kind(i) != TOK_IDENT) cf_die(oc_line, "expected Objective-C name");
    Token t = g_cf.tokens[i];
    if (t.len >= cap) cf_die(t.line, "Objective-C name too long");
    memcpy(out, g_cf.pp_buf + t.val, t.len);
    out[t.len] = 0;
}

static void oc_copy(unsigned a, unsigned b) {
    if (b > oc_end) cf_die(oc_line, "unexpected end of Objective-C declaration");
    for (; a < b; a++) {
        Token t = g_cf.tokens[a];
        emit_tok(t.kind, t.len, t.line, t.val);
    }
}

static void oc_emit(const char *fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    int len = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (len < 0 || (size_t)len >= sizeof(buf)) cf_die(oc_line, "Objective-C expansion too long");
    size_t off = s_pp_output.len;
    cf_pp_emit_str(buf);
    pp_reserve(&s_pp_output, 1);
    s_pp_output.data[s_pp_output.len] = 0;
    g_cf.pp_buf = s_pp_output.data;
    tokenize_text(g_cf.pp_buf, g_cf.pp_buf + off, g_cf.pp_buf + off + len,
                  (LexerCursor){.line = oc_line, .span_index = s_vdecl_span_count});
}

static unsigned oc_close(unsigned i, int left, int right) {
    if (oc_kind(i) != left) cf_die(oc_line, "expected Objective-C delimiter");
    unsigned depth = 1;
    while (++i < oc_end) {
        if (oc_kind(i) == left) depth++;
        if (oc_kind(i) == right && !--depth) return i;
    }
    cf_die(oc_line, "unterminated Objective-C declaration");
    return i;
}

static char oc_encoding(unsigned a, unsigned b) {
    if (a >= b) cf_die(oc_line, "empty Objective-C type");
    if (oc_kind(b - 1) == TOK_STAR || oc_is(a, "id") || oc_is(a, "instancetype")) return '@';
    if (oc_is(a, "Class")) return '#';
    if (oc_is(a, "SEL")) return ':';
    if (oc_is(a, "BOOL")) return 'B';
    if (oc_is(a, "NSInteger")) return 'q';
    if (oc_is(a, "NSUInteger")) return 'Q';
    if (oc_kind(a) == TOK_KW_VOID) return 'v';
    if (oc_kind(a) == TOK_KW_DOUBLE) return 'd';
    if (oc_kind(a) == TOK_KW_FLOAT) return 'f';
    /* AUDIT[RED] OBJC-07 (source): unsigned char/short misencoded as 4-byte 'I' in class_addIvar */
    bool uns = oc_kind(a) == TOK_KW_UNSIGNED;
    if (oc_kind(a + uns) == TOK_KW_LONG) return uns ? 'Q' : 'q';
    if (uns || oc_kind(a) == TOK_KW_INT) return uns ? 'I' : 'i';
    cf_die(oc_line, "unsupported Objective-C implementation type");
    return 0;
}

static bool oc_object_class(unsigned type);
static char oc_qualifier(unsigned i);
static unsigned oc_expr_end(unsigned i);
static bool oc_owned(unsigned a, unsigned b);

static bool oc_arc_object(unsigned a, unsigned b) {
    return find_macro(CF_STR_LIT("__CF_OBJC_ARC__")) >= 0 &&
           ((b == a+1 && (oc_is(a,"id") || oc_is(a,"Class"))) ||
            (b == a+2 && oc_kind(a+1) == TOK_STAR && oc_object_class(a)));
}

static void oc_field(ObjClass *cls, unsigned a, unsigned b, const char *name) {
    if (cls->nfield == 64) cf_die(oc_line, "too many Objective-C ivars");
    for (unsigned j = 0; j < cls->nfield; j++)
        if (!strcmp(cls->fields[j].name, name)) cf_die(oc_line, "duplicate Objective-C ivar");
    unsigned k = cls->nfield++;
    strcpy(cls->fields[k].name, name);
    cls->fields[k].type = a;
    cls->fields[k].end = b;
    cls->fields[k].encoding = oc_encoding(a, b);
    if (oc_arc_object(a,b)) cls->fields[k].ownership = 'r';
}

static void oc_access(ObjClass *cls, unsigned k) {
    oc_emit("(*(");
    oc_copy(cls->fields[k].type, cls->fields[k].end);
    oc_emit(" *)((char *)self + __cf_offset_%s_%u))", cls->name, k);
}

/* AUDIT[BLACK] OBJC-04 (verified): blind token ivar rewrite shadows params/locals; skips super ivars */
static bool oc_ivar(ObjClass *cls, unsigned *index) {
    unsigned i = *index;
    if (oc_kind(i) != TOK_IDENT || (i && (oc_kind(i-1) == TOK_DOT ||
        oc_kind(i-1) == TOK_ARROW)) || oc_kind(i+1) == TOK_COLON) return false;
    for (unsigned k = 0; k < cls->nfield; k++) {
        if (!cls->fields[k].dynamic && oc_is(i, cls->fields[k].name)) {
            char life = cls->fields[k].ownership;
            bool arc = life && find_macro(CF_STR_LIT("__CF_OBJC_ARC__")) >= 0;
            if (arc && oc_kind(i+1) == TOK_ASSIGN) {
                unsigned end = oc_expr_end(i+2);
                bool owned = oc_owned(i+2,end);
                oc_emit(life == 'w' ? "objc_storeWeak(&" : "__cf_assign_strong(&");
                oc_access(cls,k); oc_emit(",");
                if (life != 'w' && !owned) oc_emit("objc_retain(");
                if (life == 'w' && owned) oc_emit("objc_autorelease(");
                for (unsigned j = i+2; j < end; j++) {
                    if (!oc_ivar(cls,&j)) oc_copy(j,j+1);
                }
                if ((life == 'w') == owned) oc_emit(")");
                oc_emit(")");
                *index = end-1;
            } else {
                if (arc && life == 'w') oc_emit("objc_loadWeak(&");
                oc_access(cls,k);
                if (arc && life == 'w') oc_emit(")");
            }
            return true;
        }
    }
    return false;
}

/* Runtime-created classes do not automatically get the compiler's
 * hasCxxDtor flag. Run ARC field cleanup before chaining to the parent. */
static void oc_dealloc(ObjClass *cls) {
    for (unsigned k = cls->nfield; k-- > 0;) {
        char own = cls->fields[k].ownership;
        if (!own) continue;
        oc_emit(own == 'w' ? "objc_destroyWeak(&" : "objc_release(");
        oc_access(cls,k);
        oc_emit(");");
    }
    oc_emit("[__cf_super instance %s self dealloc];", cls->parent);
}

static unsigned oc_method(unsigned i, ObjClass *cls) {
    if (oc_nmethod == 512) cf_die(oc_line, "too many Objective-C implementations");
    unsigned index = oc_nmethod++;
    ObjImp *m = &oc_methods[index];
    *m = (ObjImp){.start = i, .meta = oc_kind(i) == TOK_PLUS};
    oc_line = g_cf.tokens[i].line;
    unsigned r = oc_close(i + 1, TOK_LPAREN, TOK_RPAREN);
    m->encoding[0] = oc_encoding(i + 2, r);
    strcpy(m->encoding + 1, "@:");
    oc_emit("static");
    oc_copy(i + 2, r);
    oc_emit("__cf_imp_%u(id self, SEL _cmd", index);
    i = r + 1;
    unsigned n = 3;
    char point[64] = "";
    do {
        size_t used = strlen(m->selector);
        oc_name(i++, m->selector + used, sizeof(m->selector) - used);
        if (oc_kind(i) != TOK_COLON) break;
        if (strlen(m->selector) + 1 >= sizeof(m->selector) || n + 1 >= sizeof(m->encoding))
            cf_die(oc_line, "Objective-C signature too long");
        strcat(m->selector, ":");
        unsigned e = oc_close(++i, TOK_LPAREN, TOK_RPAREN);
        /* NSPoint is two floating-point register arguments on Darwin LP64. */
        if (oc_is(i+1,"NSPoint") && e == i+2) {
            if (*point || n + sizeof("{CGPoint=dd}") > sizeof(m->encoding))
                cf_die(oc_line, "unsupported additional point argument");
            oc_name(e+1, point, sizeof(point));
            strcpy(m->encoding+n, "{CGPoint=dd}");
            n += strlen(m->encoding+n);
            oc_emit(", double __cf_x, double __cf_y");
            i = e+2;
            continue;
        }
        if (oc_is(i+1,"__cf_bool_block")) {
            if (n+2 >= sizeof(m->encoding)) cf_die(oc_line, "signature too long");
            m->encoding[n++] = '@';
            m->encoding[n++] = '?';
        } else m->encoding[n++] = oc_encoding(i + 1, e);
        oc_emit(",");
        oc_copy(i + 1, e);
        if (oc_kind(e + 1) != TOK_IDENT) cf_die(oc_line, "missing method parameter");
        oc_copy(e + 1, e + 2);
        i = e + 2;
    } while (oc_kind(i) == TOK_IDENT);
    m->body = i;
    m->end = oc_close(i, TOK_LBRACE, TOK_RBRACE) + 1;
    oc_emit(")");
    if (*point) oc_emit("{ NSPoint %s = {__cf_x,__cf_y};",point);
    for (unsigned j = m->body + (*point != 0); j < m->end; j++) {
        if (j == m->end-1 && !strcmp(m->selector,"dealloc") && find_macro(CF_STR_LIT("__CF_OBJC_ARC__")) >= 0)
            oc_dealloc(cls);
        if (oc_kind(j) == TOK_LBRACK && oc_is(j+1, "super")) {
            oc_emit("[__cf_super %s %s self", m->meta ? "meta" : "instance", cls->parent);
            j++;
        } else if (m->meta || !oc_ivar(cls, &j)) oc_copy(j, j + 1);
    }
    oc_emit("@__cf_methods %s", cls->name);
    oc_copy(m->start, m->body);
    oc_emit("; @end");
    return m->end;
}

static void oc_install(unsigned index) {
    ObjImp *m = &oc_methods[index];
    oc_emit("if (!class_addMethod(%s, sel_registerName(\"%s\"), (void *)__cf_imp_%u, \"%s\")) __cf_registration_error(\"cannot install Objective-C method\");",
            m->meta ? "object_getClass(c)" : "c", m->selector, index, m->encoding);
}

#include "properties.inc"
#include "protocols.inc"

static unsigned oc_implementation(unsigned i) {
    ObjClass *cls = NULL;
    for (unsigned j = 0; j < oc_nclass; j++)
        if (oc_is(i, oc_classes[j].name)) cls = &oc_classes[j];
    if (!cls || cls->implemented) cf_die(oc_line, "expected one implementation per declared class");
    cls->implemented = true;
    i++;
    while (oc_at(i,"synthesize") || oc_at(i,"dynamic")) i = oc_property_directive(cls,i);
    for (unsigned k = 0; k < cls->nfield; k++)
        oc_emit("static long __cf_offset_%s_%u;", cls->name, k);
    unsigned first = oc_nmethod;
    while (oc_kind(i) == TOK_PLUS || oc_kind(i) == TOK_MINUS) i = oc_method(i, cls);
    if (!oc_at(i, "end")) cf_die(oc_line, "expected @end after implementation");
    oc_synthesize(cls, first);
    oc_emit("static void __cf_register_%s(void) {"
            "Class parent = objc_getClass(\"%s\");"
            "if (!parent) __cf_registration_error(\"missing superclass %s\");"
            "Class c = objc_allocateClassPair(parent, \"%s\", 0);"
            "if (!c) __cf_registration_error(\"cannot allocate class %s\");",
            cls->name, cls->parent, cls->parent, cls->name, cls->name);
    for (unsigned k = 0; k < cls->nfield; k++) {
        if (cls->fields[k].dynamic) continue;
        char enc = cls->fields[k].encoding;
        unsigned shift = enc == 'B' ? 0 : strchr("iIf", enc) ? 2 : 3;
        oc_emit("if (!class_addIvar(c, \"%s\", %u, %u, \"%c\")) __cf_registration_error(\"cannot install Objective-C ivar\");",
                cls->fields[k].name, 1u << shift, shift, enc);
    }
    for (unsigned j = first; j < oc_nmethod; j++) oc_install(j);
    for (unsigned j = 0; j < cls->nproto; j++)
        oc_emit("{ id proto = objc_getProtocol(\"%s\");"
                "if (!proto || (!class_conformsToProtocol(c,proto) && !class_addProtocol(c,proto)))"
                "__cf_registration_error(\"cannot adopt protocol %s in %s\"); }",
                cls->protocols[j], cls->protocols[j], cls->name);
    oc_emit("objc_registerClassPair(c);");
    for (unsigned k = 0; k < cls->nfield; k++)
        if (!cls->fields[k].dynamic) oc_emit("__cf_offset_%s_%u = ivar_getOffset(class_getInstanceVariable(c, \"%s\"));",
                cls->name, k, cls->fields[k].name);
    oc_emit("}");
    return i + 2;
}

static void objc_expand_classes(void) {
    oc_end = g_cf.tok_count;
    bool needed = false;
    for (unsigned i = 0; i < oc_end; i++)
        if (oc_at(i, "implementation") || oc_at(i, "property") || oc_at(i, "protocol")) needed = true;
    if (!needed) return;
    oc_nclass = oc_nmethod = oc_nproto = 0;
    oc_line = 1;
    oc_emit("extern void *objc_getProtocol(const char *); extern void *objc_allocateProtocol(const char *);"
            "extern void objc_registerProtocol(void *); extern int class_addProtocol(void *, void *);"
            "extern int class_conformsToProtocol(void *,void *);"
            "extern void protocol_addProtocol(void *,void *); extern int puts(const char *); extern void exit(int);"
            "static void __cf_registration_error(const char *message) { puts(message); exit(1); }"
            "extern void protocol_addMethodDescription(void *,void *,const char *,int,int);"
            "extern void *sel_registerName(const char *);");
    unsigned depth = 0;
    bool prelude = false;
    for (unsigned i = 0; i < oc_end;) {
        oc_line = g_cf.tokens[i].line;
        if (oc_at(i, "protocol") && oc_kind(i+2) != TOK_LPAREN) {
            i = oc_protocol(i+2);
            continue;
        }
        if (oc_is(i, "id") && oc_kind(i+1) == TOK_LT) {
            oc_copy(i, i+1);
            i = oc_close(i+1, TOK_LT, TOK_GT) + 1;
            continue;
        }
        if (oc_at(i, "interface")) {
            if (oc_nclass == 128) cf_die(oc_line, "too many Objective-C classes");
            ObjClass *c = &oc_classes[oc_nclass++];
            *c = (ObjClass){.parent = "NSObject"};
            oc_name(i + 2, c->name, sizeof(c->name));
            unsigned next = i + 3;
            if (oc_kind(next) == TOK_COLON) {
                oc_name(next + 1, c->parent, sizeof(c->parent));
                next += 2;
            }
            oc_copy(i, next);
            i = oc_adoption(c, next);
            if (oc_kind(i) == TOK_LBRACE) {
                unsigned end = oc_close(i, TOK_LBRACE, TOK_RBRACE);
                for (i++; i < end; i++) {
                    unsigned type = i;
                    while (i < end && oc_kind(i) != TOK_SEMI) i++;
                    if (i == end || i <= type + 1) cf_die(oc_line, "expected ivar declaration");
                    char name[64];
                    oc_name(i-1, name, sizeof(name));
                    unsigned last = i-1;
                    char life = oc_qualifier(type);
                    if (life) type++;
                    else if ((life = oc_qualifier(last-1))) last--;
                    if (life && (life == 'a' || !oc_arc_object(type,last)))
                        cf_die(oc_line,"invalid Objective-C ivar lifetime");
                    oc_field(c, type, last, name);
                    if (life == 'w' || life == 'u')
                        c->fields[c->nfield-1].ownership = life == 'w' ? 'w' : 0;
                }
                i++;
            }
            while (!oc_at(i, "end") && i < oc_end) {
                if (oc_at(i, "property")) i = oc_property(c, i + 2);
                else { oc_copy(i, i + 1); i++; }
            }
            continue;
        }
        if (oc_at(i, "implementation")) {
            if (!prelude) {
                oc_emit("extern Class objc_getClass(const char *);"
                        "extern Class object_getClass(id); extern Class objc_allocateClassPair(Class,const char *,unsigned long);"
                        "extern void objc_registerClassPair(Class); extern int class_addMethod(Class,SEL,void *,const char *);"
                        "extern int class_addIvar(Class,const char *,unsigned long,unsigned char,const char *);"
                        "extern void *class_getInstanceVariable(Class,const char *); extern long ivar_getOffset(void *);"
                        "extern id objc_storeWeak(id *,id); extern id objc_loadWeak(id *); extern void objc_destroyWeak(id *);");
                prelude = true;
            }
            i = oc_implementation(i + 2);
            continue;
        }
        int k = oc_kind(i);
        oc_copy(i, i + 1);
        /* AUDIT[ORANGE] OBJC-12 (source): injects non-atomic __cf_register_classes at every top-level '){' */
        if (k == TOK_LBRACE && depth++ == 0 && i && oc_kind(i - 1) == TOK_RPAREN)
            oc_emit("__cf_register_classes();");
        if (k == TOK_RBRACE && depth) depth--;
        i++;
    }
    oc_emit("static void __cf_register_classes(void) { static int done; if (done) return; done = 1;");
    for (unsigned j = 0; j < oc_nproto; j++) oc_emit("__cf_protocol_init_%s();", oc_protocols[j]);
    for (unsigned j = 0; j < oc_nclass; j++)
        if (oc_classes[j].implemented) oc_emit("__cf_register_%s();", oc_classes[j].name);
    oc_emit("}");
    g_cf.tok_count -= oc_end;
    memmove(g_cf.tokens, g_cf.tokens + oc_end, g_cf.tok_count * sizeof(Token));
}
