/* Compile operations on heterogeneous values with CFabric's own C frontend.
 * Only emit runtime sections used by this program. No interpreter or files. */
#include "mpl_values.inc"

typedef struct {
    char *data;
    size_t len, cap;
} MplCode;

typedef struct {
    MplCode body, globals;
    bool arrays, hashes, shell, lines, dirs, argv;
    unsigned serial;
} MplDynamic;

static char *mpl_fmt(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static char *mpl_fmt(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) mpl_die(0, "cannot format expression");
    char *s = mpl_alloc((size_t)n + 1);
    va_start(ap, fmt);
    vsnprintf(s, (size_t)n + 1, fmt, ap);
    va_end(ap);
    return s;
}

static void mpl_add(MplCode *b, const char *s) {
    size_t n = strlen(s);
    if (b->len + n + 1 > b->cap) {
        b->cap = 2 * (b->len + n + 1024);
        char *data = mpl_alloc(b->cap);
        if (b->len) memcpy(data, b->data, b->len);
        b->data = data;
    }
    memcpy(b->data + b->len, s, n + 1);
    b->len += n;
}

static char *mpl_quoted(CfStr s) {
    char *buf = mpl_alloc(s.len * 4 + 3), *p = buf;
    *p++ = '"';
    for (size_t i = 0; i < s.len; i++) {
        unsigned c = (unsigned char)s.ptr[i];
        if (c >= 32 && c < 127 && c != '"' && c != '\\' && c != '?') *p++ = c;
        else p += sprintf(p, "\\%03o", c);
    }
    *p++ = '"';
    *p = 0;
    return buf;
}

static char *mpl_name(MplDynamic *d, CfStr s, char sigil) {
    if (sigil == '%') d->hashes = true;
    if (sigil == '@') d->arrays = true;
    if (sigil == '@' && (MPL_IS(s, "@ARGV") || MPL_IS(s, "$ARGV"))) d->argv = true;
    return mpl_fmt("%c_%.*s", sigil == '%' ? 'h' : sigil == '@' ? 'a' : 'v',
                   (int)s.len - 1, s.ptr + 1);
}

static const char *mpl_value(MplDynamic *d, MplExpr *e);

static bool mpl_is_list(MplExpr *e) {
    return e && ((e->kind == MPL_E_VAR && e->text.ptr[0] == '@') ||
        e->kind == MPL_E_LIST || (e->kind == MPL_E_CALL &&
        (MPL_IS(e->text, "keys") || MPL_IS(e->text, "values") || MPL_IS(e->text, "sort"))));
}

static const char *mpl_items(MplDynamic *d, MplExpr *e) {
    d->arrays = true;
    if (e->kind == MPL_E_VAR && e->text.ptr[0] == '@')
        return mpl_fmt("&%s", mpl_name(d, e->text, '@'));
    if (e->kind == MPL_E_CALL && e->nargs == 1) {
        MplExpr *a = e->args[0];
        if (MPL_IS(e->text, "sort")) return mpl_fmt("sorted(%s)", mpl_items(d, a));
        if ((MPL_IS(e->text, "keys") || MPL_IS(e->text, "values")) &&
            a->kind == MPL_E_VAR && a->text.ptr[0] == '%')
            return mpl_fmt("entries(&%s,%d)", mpl_name(d, a->text, '%'), MPL_IS(e->text, "values"));
    }
    if (e->kind == MPL_E_READ || e->kind == MPL_E_READDIR) {
        char *name = mpl_fmt("list%u", d->serial++);
        mpl_add(&d->body, mpl_fmt("Array %s={0};{V item;while((item=%s)!=0)push(&%s,item);}\n",
                                  name, mpl_value(d, e), name));
        return mpl_fmt("&%s", name);
    }
    if (e->kind == MPL_E_LIST) {
        char *name = mpl_fmt("list%u", d->serial++);
        mpl_add(&d->body, mpl_fmt("Array %s={0};\n", name));
        for (unsigned i = 0; i < e->nargs; i++)
            mpl_add(&d->body, mpl_fmt("push(&%s,%s);\n", name, mpl_value(d, e->args[i])));
        return mpl_fmt("&%s", name);
    }
    mpl_die(e->line, "expected an array or list");
}

static const char *mpl_access(MplDynamic *d, MplExpr *e, bool write) {
    if (e->kind == MPL_E_VAR && e->text.ptr[0] == '$') {
        if (MPL_IS(e->text, "$?")) {
            d->shell = true;
            return "status";
        }
        return mpl_name(d, e->text, '$');
    }
    if (e->kind != MPL_E_INDEX) mpl_die(e->line, "expected a scalar or indexed element");
    const char *key = mpl_value(d, e->a);
    if (e->num)
        return mpl_fmt(write ? "(*bucket(&%s,%s,1))->value" : "get(&%s,%s)",
                       mpl_name(d, e->text, '%'), key);
    return mpl_fmt(write ? "*element(&%s,(V)number(%s),1)" : "at(&%s,(V)number(%s))",
                   mpl_name(d, e->text, '@'), key);
}

static const char *mpl_dynamic_call(MplDynamic *d, MplExpr *e) {
    CfStr f = e->text;
    MplExpr *a = e->nargs ? e->args[0] : NULL;
    if (MPL_IS(f, "push") || MPL_IS(f, "unshift")) {
        if (e->nargs < 2) mpl_die(e->line, "expected an array and a value");
        const char *array = mpl_items(d, a);
        MplCode code = {0};
        mpl_add(&code, "(");
        for (unsigned i = 1; i < e->nargs; i++) {
            unsigned k = MPL_IS(f, "push") ? i : e->nargs - i;
            mpl_add(&code, mpl_fmt("%s%.*s(%s,%s)", i > 1 ? "," : "", CF_STR_FMT(f),
                                   array, mpl_value(d, e->args[k])));
        }
        mpl_add(&code, ")");
        return code.data;
    }
    if (MPL_IS(f, "join") && e->nargs == 2)
        return mpl_fmt("join(%s,%s)", mpl_value(d, a), mpl_items(d, e->args[1]));
    if (e->nargs == 1) {
        if (MPL_IS(f, "pop") || MPL_IS(f, "shift"))
            return mpl_fmt("%.*s(%s)", CF_STR_FMT(f), mpl_items(d, a));
        if (MPL_IS(f, "delete") || MPL_IS(f, "exists")) {
            if (a->kind != MPL_E_INDEX || !a->num) mpl_die(e->line, "expected a hash element");
            return mpl_fmt(MPL_IS(f, "delete") ? "erase(&%s,%s)" : "integer(*bucket(&%s,%s,0)!=0)",
                           mpl_name(d, a->text, '%'), mpl_value(d, a->a));
        }
        if (MPL_IS(f, "chomp")) return mpl_fmt("trim(&%s)", mpl_access(d, a, true));
        if (MPL_IS(f, "system") || MPL_IS(f, "qx")) {
            d->shell = true;
            return mpl_fmt("run_command(%s,%d)", mpl_value(d, a), MPL_IS(f, "qx"));
        }
        if (MPL_IS(f, "scalar")) return mpl_value(d, a);
        if (MPL_IS(f, "length")) return mpl_fmt("integer(strlen(text(%s)))", mpl_value(d, a));
        if (MPL_IS(f, "defined")) return mpl_fmt("integer((%s)!=0)", mpl_value(d, a));
        if (MPL_IS(f, "int")) return mpl_fmt("integer((V)number(%s))", mpl_value(d, a));
    }
    for (unsigned i = 0; i < g_unit.prog->nsubs; i++) {
        MplSub *sub = &g_unit.prog->subs[i];
        if (!cf_str_eq(f, sub->name)) continue;
        if (e->nargs != sub->nparams) mpl_die(e->line, "wrong argument count");
        MplCode call = {0};
        mpl_add(&call, mpl_fmt("sub%u(", i));
        for (unsigned j = 0; j < e->nargs; j++) {
            if (j) mpl_add(&call, ",");
            mpl_add(&call, mpl_value(d, e->args[j]));
        }
        mpl_add(&call, ")");
        return call.data;
    }
    mpl_die(e->line, "unknown function or wrong arguments for '%.*s'", CF_STR_FMT(f));
}

static const char *mpl_dyn_stream(CfStr s) {
    if (MPL_IS(s, "STDIN")) return "stdin";
    if (MPL_IS(s, "STDERR")) return "stderr";
    if (!s.len || MPL_IS(s, "STDOUT")) return "stdout";
    return mpl_fmt("fp_%.*s", (int)s.len - (s.ptr[0] == '$'), s.ptr + (s.ptr[0] == '$'));
}

static const char *mpl_value(MplDynamic *d, MplExpr *e) {
    if (!e) return "0";
    if (mpl_is_list(e)) return mpl_fmt("integer((%s)->len)", mpl_items(d, e));
    CfStr op = e->text;
    switch (e->kind) {
    case MPL_E_NUM: return mpl_fmt("integer(%lldLL)", (long long)e->num);
    case MPL_E_REAL: return mpl_fmt("numeric(%.*s)", CF_STR_FMT(op));
    case MPL_E_STR: return mpl_fmt("string(%s)", mpl_quoted(op));
    case MPL_E_VAR:
        if (MPL_IS(op, "undef")) return "0";
        if (op.ptr[0] == '%') return mpl_fmt("integer(%s.len)", mpl_name(d, op, '%'));
        /* fall through */
    case MPL_E_INDEX: return mpl_access(d, e, false);
    case MPL_E_READDIR:
        d->dirs = true;
        return mpl_fmt("read_name(%s)", mpl_dyn_stream(op));
    case MPL_E_READ:
        d->lines = true;
        return mpl_fmt("read_line(%s)", mpl_dyn_stream(op));
    case MPL_E_MATCH: return mpl_fmt("integer(strstr(text(v__),%s)!=0)", mpl_quoted(op));
    case MPL_E_CALL: return mpl_dynamic_call(d, e);
    case MPL_E_INCDEC:
        return mpl_fmt("change(&%s,%d,%d)", mpl_access(d, e->a, true),
                       MPL_IS(op, "++") ? 1 : -1, (int)e->num);
    case MPL_E_ASSIGN: {
        const char *dest = mpl_access(d, e->a, true), *src = mpl_value(d, e->b);
        if (MPL_IS(op, "=")) return mpl_fmt("(%s=%s)", dest, src);
        return mpl_fmt("update(&%s,%s,'%c')", dest, src, op.ptr[0]);
    }
    case MPL_E_UNARY:
        if (MPL_IS(op, "!")) return mpl_fmt("integer(!truth(%s))", mpl_value(d, e->a));
        if (MPL_IS(op, "~")) return mpl_fmt("integer(~(V)number(%s))", mpl_value(d, e->a));
        return mpl_fmt("numeric(%cnumber(%s))", op.ptr[0], mpl_value(d, e->a));
    case MPL_E_TERNARY:
        return mpl_fmt("(truth(%s)?%s:%s)", mpl_value(d, e->a), mpl_value(d, e->b), mpl_value(d, e->c));
    case MPL_E_OP: {
        const char *a = mpl_value(d, e->a), *b = mpl_value(d, e->b);
        if (MPL_IS(op, ".")) return mpl_fmt("cat(%s,%s)", a, b);
        if (MPL_IS(op, "eq") || MPL_IS(op, "ne"))
            return mpl_fmt("integer(strcmp(text(%s),text(%s))%s0)", a, b, MPL_IS(op, "eq") ? "==" : "!=");
        if (MPL_IS(op, "&&") || MPL_IS(op, "||")) {
            char *tmp = mpl_fmt("temp%u", d->serial++);
            mpl_add(&d->body, mpl_fmt("V %s;\n", tmp));
            return mpl_fmt("(truth(%s=%s)?%s:%s)", tmp, a, MPL_IS(op, "&&") ? b : tmp,
                           MPL_IS(op, "&&") ? tmp : b);
        }
        if (MPL_IS(op, "%")) return mpl_fmt("integer((V)number(%s)%%(V)number(%s))", a, b);
        if (MPL_IS(op, "**")) mpl_die(e->line, "exponentiation is unsupported with dynamic values");
        return mpl_fmt("numeric(number(%s)%.*snumber(%s))", a, CF_STR_FMT(op), b);
    }
    default: mpl_die(e->line, "unsupported expression with dynamic values");
    }
}

static void mpl_declare(MplDynamic *d, CfStr var, bool global) {
    char sigil = var.ptr[0];
    const char *type = sigil == '@' ? "Array" : sigil == '%' ? "Map" : "V";
    const char *name = mpl_name(d, var, sigil);
    if (global) mpl_add(&d->globals, mpl_fmt("static %s %s;\n", type, name));
    else mpl_add(&d->body, mpl_fmt("%s %s={0};\n", type, name));
}

static void mpl_initialize(MplDynamic *d, CfStr var, MplExpr *e) {
    char sigil = var.ptr[0];
    const char *name = mpl_name(d, var, sigil);
    MplCode *out = &d->body;
    if (sigil == '$') {
        mpl_add(out, mpl_fmt("%s=%s;\n", name, mpl_value(d, e)));
    } else if (sigil == '%') {
        if (e->kind != MPL_E_LIST || e->nargs % 2)
            mpl_die(e->line, "hash initializer requires key/value pairs");
        mpl_add(out, mpl_fmt("%s.len=0;%s.cap=0;\n", name, name));
        for (unsigned i = 0; i < e->nargs; i += 2)
            mpl_add(out, mpl_fmt("(*bucket(&%s,%s,1))->value=%s;\n", name,
                                 mpl_value(d, e->args[i]), mpl_value(d, e->args[i+1])));
    } else if (mpl_is_list(e) || e->kind == MPL_E_READ || e->kind == MPL_E_READDIR) {
        mpl_add(out, mpl_fmt("copy_array(&%s,%s);\n", name, mpl_items(d, e)));
    } else {
        mpl_add(out, mpl_fmt("%s.len=0;push(&%s,%s);\n", name, name, mpl_value(d, e)));
    }
}

static void mpl_statements(MplDynamic *d, MplStmt **stmts, unsigned count, bool global) {
    MplCode *out = &d->body;
    for (unsigned i = 0; i < count; i++) {
        MplStmt *s = stmts[i];
        MplExpr *e = s->e;
        switch (s->kind) {
        case MPL_S_DECL:
            if (e && e->kind == MPL_E_VAR && MPL_IS(e->text, "@_")) break;
            for (unsigned j = 0; j < s->nnames; j++) {
                mpl_declare(d, s->names[j], global);
                if (!e) continue;
                if (s->nnames == 1) mpl_initialize(d, s->text, e);
                else if (e->kind == MPL_E_LIST && j < e->nargs)
                    mpl_initialize(d, s->names[j], e->args[j]);
                else mpl_die(s->line, "expected matching initializer list");
            }
            break;
        case MPL_S_EXPR:
            if (e->kind == MPL_E_ASSIGN && e->a->kind == MPL_E_VAR &&
                e->a->text.ptr[0] != '$' && MPL_IS(e->text, "="))
                mpl_initialize(d, e->a->text, e->b);
            else mpl_add(out, mpl_fmt("%s;\n", mpl_value(d, e)));
            break;
        case MPL_S_PRINT: {
            const char *stream = mpl_dyn_stream(s->handle);
            if (mpl_is_list(e)) {
                unsigned k = d->serial++;
                mpl_add(out, mpl_fmt("{Array *p%u=%s;for(V i=0;i<p%u->len;i++)output(%s,at(p%u,i));}\n",
                                     k, mpl_items(d, e), k, stream, k));
            } else mpl_add(out, mpl_fmt("output(%s,%s);\n", stream, e ? mpl_value(d, e) : "v__"));
            if (MPL_IS(s->text, "say")) mpl_add(out, mpl_fmt("fputc(10,%s);\n", stream));
            break;
        }
        case MPL_S_BLOCK:
            mpl_add(out, "{\n");
            mpl_statements(d, s->body, s->nbody, false);
            mpl_add(out, "}\n");
            break;
        case MPL_S_WHILE: case MPL_S_IF: {
            bool loop = s->kind == MPL_S_WHILE;
            const char *cond = mpl_value(d, e);
            if (loop && (e->kind == MPL_E_READ || e->kind == MPL_E_READDIR)) cond = mpl_fmt("((v__=%s)!=0)", cond);
            else if (loop && e->kind == MPL_E_ASSIGN &&
                     (e->b->kind == MPL_E_READ || e->b->kind == MPL_E_READDIR)) {
                if (e->a->kind == MPL_E_VAR && e->a->num) mpl_declare(d, e->a->text, false);
                cond = mpl_fmt("(%s!=0)", cond);
            } else cond = mpl_fmt("truth(%s)", cond);
            mpl_add(out, mpl_fmt("%s(%s){\n", loop ? "while" : "if", cond));
            mpl_statements(d, s->body, s->nbody, false);
            mpl_add(out, "}\n");
            for (unsigned j = 0; j < s->nels; j++) {
                mpl_add(out, "else ");
                mpl_statements(d, s->els + j, 1, false);
            }
            break;
        }
        case MPL_S_FOR: {
            unsigned k = d->serial++;
            const char *items = mpl_items(d, e);
            mpl_add(out, mpl_fmt("{Array *p%u=%s;for(V i%u=0;i%u<p%u->len;i%u++){V %s=at(p%u,i%u);\n",
                                 k, items, k, k, k, k, mpl_name(d, s->text, '$'), k, k));
            mpl_statements(d, s->body, s->nbody, false);
            mpl_add(out, "}}\n");
            break;
        }
        case MPL_S_RETURN: mpl_add(out, mpl_fmt("return %s;\n", mpl_value(d, e))); break;
        case MPL_S_LOOPCTRL:
            if (MPL_IS(s->text, "next")) mpl_add(out, "continue;\n");
            else if (MPL_IS(s->text, "last")) mpl_add(out, "break;\n");
            else if (MPL_IS(s->text, "die"))
                mpl_add(out, mpl_fmt("output(stderr,%s);release();exit(255);\n", mpl_value(d, e)));
            else mpl_add(out, mpl_fmt("{int code=(int)number(%s);release();exit(code);}\n", mpl_value(d, e)));
            break;
        case MPL_S_OPENDIR: {
            d->dirs = true;
            const char *fp = mpl_dyn_stream(s->handle);
            mpl_add(out, mpl_fmt("void *%s=%s(text(%s));\n", fp,
                                 mpl_inode64() ? "opendir$INODE64" : "opendir", mpl_value(d, e)));
            mpl_add(out, mpl_fmt("if(!%s){output(stderr,%s);release();exit(1);}\n",
                                 fp, mpl_value(d, s->error)));
            break;
        }
        case MPL_S_CLOSEDIR:
            d->dirs = true;
            mpl_add(out, mpl_fmt("closedir(%s);\n", mpl_dyn_stream(s->handle)));
            break;
        case MPL_S_OPEN: {
            const char *fp = mpl_dyn_stream(s->handle);
            const char *mode = MPL_IS(s->text, "<") ? "r" : MPL_IS(s->text, ">") ? "w" :
                               MPL_IS(s->text, ">>") ? "a" : NULL;
            if (!mode) mpl_die(s->line, "unsupported open mode");
            mpl_add(out, mpl_fmt("FILE *%s=fopen(text(%s),\"%s\");\n", fp, mpl_value(d, e), mode));
            mpl_add(out, mpl_fmt("if(!%s){output(stderr,%s);release();exit(255);}\n",
                                 fp, mpl_value(d, s->error)));
            break;
        }
        case MPL_S_CLOSE: mpl_add(out, mpl_fmt("fclose(%s);\n", mpl_dyn_stream(s->handle))); break;
        default: mpl_die(s->line, "unsupported statement with dynamic values");
        }
    }
}

static void mpl_dynamic_program(MplProgram *p) {
    if (p->externs) mpl_die(p->externs->line, "cannot combine extern declarations with dynamic values");
    MplDynamic d = {0};
    mpl_add(&d.globals, "static V v__;\n");
    for (unsigned i = 0; i < p->nsubs; i++) {
        MplSub *sub = &p->subs[i];
        MplCode sig = {0};
        mpl_add(&sig, mpl_fmt("static V sub%u(", i));
        for (unsigned j = 0; j < sub->nparams; j++)
            mpl_add(&sig, mpl_fmt("%sV %s", j ? "," : "", mpl_name(&d, sub->params[j], '$')));
        mpl_add(&sig, sub->nparams ? ")" : "void)");
        mpl_add(&d.globals, mpl_fmt("%s;\n", sig.data));
        mpl_add(&d.body, mpl_fmt("%s{\n", sig.data));
        mpl_statements(&d, sub->body, sub->nbody, false);
        mpl_add(&d.body, "return 0;}\n");
    }
    MplCode subs = d.body;
    d.body = (MplCode){0};
    mpl_statements(&d, p->top, p->ntop, true);
    MplCode code = {0};
    mpl_add(&code, mpl_values);
    if (d.arrays || d.hashes) mpl_add(&code, mpl_arrays);
    if (d.hashes) mpl_add(&code, mpl_hashes);
    if (d.dirs) {
        const char *symbol;
        unsigned offset = mpl_dir_layout(0, &symbol);
        mpl_add(&code, mpl_fmt("extern void *%s(const char *); extern int closedir(void *);"
                              "extern char *%s(void *);"
                              "static V read_name(void *dir){char *p=%s(dir);return p?string(p+%u):0;}\n",
                              mpl_inode64() ? "opendir$INODE64" : "opendir", symbol, symbol, offset));
    }
    if (d.lines) mpl_add(&code, mpl_lines);
    if (d.shell) mpl_add(&code, mpl_shell);
    mpl_add(&code, d.globals.data);
    if (subs.len) mpl_add(&code, subs.data);
    if (d.argv)
        mpl_add(&code, "int main(int argc,char **argv){Array a_ARGV={0};"
                       "for(int i=1;i<argc;i++)push(&a_ARGV,string(argv[i]));\n");
    else mpl_add(&code, "int main(void){\n");
    if (d.body.len) mpl_add(&code, d.body.data);
    mpl_add(&code, "release();return 0;}\n");
    cf_compile_pipeline(code.data);
}
