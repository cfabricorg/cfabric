/* Compile operations on heterogeneous values with CFabric's own C frontend.
 * Only emit runtime sections used by this program. No interpreter or files. */
#include "mpl_values.inc"
#include "re_dfa.h"

typedef struct MplRegex {
    struct MplRegex *next;
    CfStr pattern;
    bool fold, span;
    unsigned id;
} MplRegex;

typedef struct {
    char *data;
    size_t len, cap;
} MplCode;

typedef struct MplLoopFlag {
    struct MplLoopFlag *next;
    CfStr name;
    const char *predicate;
} MplLoopFlag;

typedef struct {
    MplCode body, globals;
    MplRegex *regexes;
    bool binary_io, file_tests, runtime_regex, command_lines, count_lines, count_pattern, count_files;
    bool arrays, hashes, shell, lines, dirs, argv, objects, in_sub, collect_lines;
    bool spans, format_lines, buffered, append, parallel_lines;
    MplExpr *joined;
    MplExpr *entry_test, *borrowed_read;
    const char *entry_dir;
    CfStr counter, borrowed_name;
    MplLoopFlag *loop_flags;
    const char *native_counter;
    CfStr package, methods[MPL_MAX_FUNCS];
    unsigned nmethods;
    unsigned sub_id, pattern_arg[MPL_MAX_FUNCS];
    bool pattern_fold[MPL_MAX_FUNCS];
    unsigned fixed_arg[MPL_MAX_FUNCS], fold_arg[MPL_MAX_FUNCS];
    unsigned serial, unit;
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

static bool mpl_literal_bytes(CfReLiteral *lit, CfStr pattern) {
    char *scratch = memchr(pattern.ptr, '\\', pattern.len) ? mpl_alloc(pattern.len) : NULL;
    return cf_re_literal_bytes(lit, pattern.ptr, pattern.len, scratch);
}

static void mpl_literal_match(MplCode *code, CfReLiteral lit) {
    const char *value = mpl_quoted(cf_str(lit.text, lit.len));
    if (!lit.anchored && !lit.end) {
        mpl_add(code, mpl_fmt("return find_bytes(p,end-p,%s,%zu)!=0;}\n", value, lit.len));
    } else {
        mpl_add(code, "size_t n=end-p;");
        if (lit.end) mpl_add(code, "if(n && p[n-1]==10)n--;");
        mpl_add(code, mpl_fmt("return n%s%zu && !memcmp(%s,%s,%zu);}\n",
                             lit.anchored && lit.end ? "==" : ">=", lit.len,
                             lit.anchored ? "p" : mpl_fmt("p+(n-%zu)", lit.len), value, lit.len));
    }
}

/* Unanchored searches always restart, so they cannot reach state zero.
 * Precompute row offsets for hot scans. Every live offset is below
 * 128 * 256, leaving bit 15 for terminal acceptance. */
static void mpl_offset_match(MplCode *code, const CfReDfa *re) {
    unsigned n = re->width * re->count;
    char *rows = mpl_alloc(6*n+1), *p = rows;
    for (unsigned i = 0; i < n; i++) {
        unsigned s = re->next[i];
        p += sprintf(p, "%u,", s >= 128 ? 32768 : s * re->width);
    }
    mpl_add(code, mpl_fmt("static const unsigned short step[%u]={%s};"
                          "unsigned s=%u;while(s<32768 && p<end){"
                          "s=step[s+map[(unsigned char)*p]];p++;}return s>=32768;}\n",
                          n, rows, re->width));
}

static void mpl_shift_and(MplCode *code, const CfReShift *shift) {
    char *table = mpl_alloc(256*12+1), *at = table;
    for (unsigned c = 0; c < 256; c++) at += sprintf(at, "%uu,", shift->mask[c]);
    mpl_add(code, mpl_fmt("static const unsigned mask[256]={%s};unsigned s=0;"
                          "while(p<end){s=((s<<1)|%uu)&mask[(unsigned char)*p];"
                          "if(s&%uu)return 1;p++;}return 0;}\n",
                          table, shift->starts, shift->ends));
}

/* Generate one matcher per pattern, flag set and subject representation. */
static unsigned mpl_regex(MplDynamic *d, MplExpr *e, bool span) {
    bool fold = e->num & MPL_RE_FOLD;
    for (MplRegex *m = d->regexes; m; m = m->next)
        if (m->fold == fold && m->span == span && cf_str_eq(m->pattern, e->text)) return m->id;
    MplRegex *m = mpl_alloc(sizeof(*m));
    *m = (MplRegex){d->regexes, e->text, fold, span, d->serial++};
    d->regexes = m;
    MplCode *code = &d->globals;
    if (span) mpl_add(code, mpl_fmt("static int span%u(const char *p,const char *end){", m->id));
    else mpl_add(code, mpl_fmt("static int match%u(Str *subject){"
                                "const char *p=subject->ptr,*end=p+subject->len;", m->id));
    CfReLiteral lit;
    if (!fold && mpl_literal_bytes(&lit, e->text)) {
        mpl_literal_match(code, lit);
        return m->id;
    }
    CfReDfa re;
    CfReShift shift;
    bool compact = (g_cf.cli_flags & CLI_DENSITY) != 0;
    const char *error = cf_re_compile_plan(&re, e->text.ptr, e->text.len, fold, CF_RE_BYTES, compact ? NULL : &shift);
    if (error) mpl_die(e->line, "invalid regex: %s", error);
    if (!re.end && re.initial >= 128) {
        mpl_add(code, "return 1;}\n");
        return m->id;
    }
    if (re.min_len) mpl_add(code, mpl_fmt("if(end-p<%u)return 0;", re.min_len));
    if (re.first_byte) {
        if (re.anchored)
            mpl_add(code, mpl_fmt("if((unsigned char)*p!=%u)return 0;", re.first_byte));
        else
            mpl_add(code, mpl_fmt("p=memchr(p,%u,end-p-%u);if(!p)return 0;", re.first_byte, re.min_len-1));
    }
    bool search = !re.anchored && !re.end && !compact;
    if (search && shift.starts) {
        mpl_shift_and(code, &shift);
        return m->id;
    }
    mpl_add(code, mpl_fmt("const unsigned char *map=(const unsigned char *)%s;",
                          mpl_quoted(cf_str((const char *)re.classes, 256))));
    if (search && re.width * re.count <= 4096) {
        mpl_offset_match(code, &re);
        return m->id;
    }
    mpl_add(code, mpl_fmt("unsigned s=%u;"
                          "const unsigned char *step=(const unsigned char *)%s;"
                          "while(s){", re.initial,
                          mpl_quoted(cf_str((const char *)re.next, re.width * re.count))));
    if (re.end) mpl_add(code, "if(s>=128 && (p==end || (p+1==end && *p==10)))return 1;");
    else mpl_add(code, "if(s>=128)return 1;");
    mpl_add(code, mpl_fmt("if(p==end)return 0;s=step[(s&127)*%u+map[(unsigned char)*p++]];}return 0;}\n", re.width));
    return m->id;
}

/* AUDIT[BLACK] PERL-07 (source): omits package name in mangling; our $x collides across packages */
static char *mpl_name(MplDynamic *d, CfStr s, char sigil) {
    if (sigil == '%') d->hashes = true;
    if (sigil == '@') d->arrays = true;
    if (sigil == '@' && (MPL_IS(s, "@ARGV") || MPL_IS(s, "$ARGV"))) d->argv = true;
    if (d->unit && !MPL_IS(s, "$_") && !MPL_IS(s, "@_") && !MPL_IS(s, "@ARGV") && !MPL_IS(s, "$ARGV"))
        return mpl_fmt("u%u_%c_%.*s", d->unit, sigil == '%' ? 'h' : sigil == '@' ? 'a' : 'v',
                       (int)s.len - 1, s.ptr + 1);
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

static bool mpl_native_counter(MplDynamic *d, MplExpr *e) {
    return d->native_counter && e->kind == MPL_E_VAR && cf_str_eq(e->text, d->counter);
}

static const char *mpl_access(MplDynamic *d, MplExpr *e, bool write) {
    if (e->kind == MPL_E_VAR && e->text.ptr[0] == '$') {
        if (MPL_IS(e->text, "$?")) {
            d->shell = true;
            return "status";
        }
        return mpl_name(d, e->text, '$');
    }
    if (e->kind == MPL_E_FIELD && e->b) {
        d->objects = true;
        const char *obj = mpl_value(d, e->a), *key = mpl_value(d, e->b);
        return mpl_fmt(write ? "(*bucket(&object(%s)->fields,%s,1))->value" :
                               "get(&object(%s)->fields,%s)", obj, key);
    }
    if (e->kind != MPL_E_INDEX) mpl_die(e->line, "expected a scalar or indexed element");
    if (!e->num && mpl_native_counter(d, e->a))
        return mpl_fmt(write ? "*element(&%s,%s,1)" : "at(&%s,%s)",
                       mpl_name(d, e->text, '@'), d->native_counter);
    const char *key = mpl_value(d, e->a);
    if (e->num && MPL_IS(e->text, "$ENV")) {
        if (write) mpl_die(e->line, "environment access is read-only");
        return mpl_fmt("environment(%s)", key);
    }
    if (e->num)
        return mpl_fmt(write ? "(*bucket(&%s,%s,1))->value" : "get(&%s,%s)",
                       mpl_name(d, e->text, '%'), key);
    return mpl_fmt(write ? "*element(&%s,(V)number(%s),1)" : "at(&%s,(V)number(%s))",
                   mpl_name(d, e->text, '@'), key);
}

/* A caller can offer a compiled pattern even through a forwarding
 * subroutine. Each scan still checks the value and flags before use. */
static unsigned mpl_scalar_parameter(MplDynamic *d, MplExpr *e) {
    if (!d->in_sub || !e || e->kind != MPL_E_VAR) return 0;
    MplSub *sub = &g_unit.prog->subs[d->sub_id];
    for (unsigned j = 0; j < sub->nparams && sub->params[j].ptr[0] == '$'; j++)
        if (cf_str_eq(sub->params[j], e->text)) return j+1;
    return 0;
}

static void mpl_pattern_parameter(MplDynamic *d, MplExpr *pattern, bool fold,
                                  MplExpr *fixed_flag, MplExpr *fold_flag) {
    unsigned id = d->sub_id;
    if (!d->in_sub || d->pattern_arg[id]) return;
    d->pattern_arg[id] = mpl_scalar_parameter(d, pattern);
    d->pattern_fold[id] = fold;
    d->fixed_arg[id] = mpl_scalar_parameter(d, fixed_flag);
    d->fold_arg[id] = mpl_scalar_parameter(d, fold_flag);
}

static MplExpr *mpl_actual(MplExpr *e, unsigned arg) {
    return arg && arg <= e->nargs ? e->args[arg-1] : NULL;
}

/* Keep @_ on the caller's stack. The comma expressions sequence each
 * actual once, including a receiver with side effects. */
static const char *mpl_invoke(MplDynamic *d, MplExpr *e, unsigned id) {
    MplCode call = {0};
    if (!e->a && d->pattern_arg[id] && d->pattern_arg[id] <= e->nargs)
        mpl_pattern_parameter(d, mpl_actual(e, d->pattern_arg[id]), d->pattern_fold[id],
                              mpl_actual(e, d->fixed_arg[id]), mpl_actual(e, d->fold_arg[id]));
    unsigned k = d->serial++, n = e->nargs + (e->a != NULL);
    mpl_add(&d->body, mpl_fmt("V args%u[%u];\n", k, n ? n : 1));
    mpl_add(&call, "(");
    for (unsigned i = 0; i < n; i++) {
        MplExpr *arg = e->a && !i ? e->a : e->args[i - (e->a != NULL)];
        mpl_add(&call, mpl_fmt("args%u[%u]=%s,", k, i, mpl_value(d, arg)));
    }
    mpl_add(&call, mpl_fmt("%s%u(%u,args%u))", e->a ? "method" : "sub", id, n, k));
    return call.data;
}

/* Resolve literal sub names at compile time. Evaluate scalar arguments once
 * in order and flatten an optional trailing array into the worker's @_. */
static const char *mpl_thread_create(MplDynamic *d, MplExpr *e) {
    if (!e->nargs || e->args[0]->kind != MPL_E_STR)
        mpl_die(e->line, "threads->create expects a literal subroutine name");
    CfStr name = e->args[0]->text;
    unsigned id = mpl_sub_id(g_unit.prog, d->package, name);
    if (id == g_unit.prog->nsubs) mpl_die(e->line, "unknown thread subroutine '%.*s'", CF_STR_FMT(name));
    unsigned k = d->serial++, n = e->nargs - 1;
    const char *tail = "0";
    if (n && mpl_is_list(e->args[n])) tail = mpl_items(d, e->args[n--]);
    MplCode call = {0};
    mpl_add(&d->body, mpl_fmt("V args%u[%u];\n", k, n ? n : 1));
    mpl_add(&call, "(");
    for (unsigned i = 0; i < n; i++) {
        if (mpl_is_list(e->args[i+1])) mpl_die(e->line, "only the final thread argument can be an array");
        mpl_add(&call, mpl_fmt("args%u[%u]=%s,", k, i, mpl_value(d, e->args[i+1])));
    }
    const char *plan = "0";
    unsigned arg = d->pattern_arg[id];
    if (arg && arg <= n) {
        unsigned fixed = d->fixed_arg[id], fold = d->fold_arg[id];
        const char *mode = d->pattern_fold[id] ? "1" : "0";
        if (fold && fold <= n) mode = mpl_fmt("truth(args%u[%u])", k, fold-1);
        if (fixed && fixed <= n) mode = mpl_fmt("truth(args%u[%u])?MATCH_FIXED:%s", k, fixed-1, mode);
        plan = mpl_fmt("job_pattern(args%u[%u],%s)", k, arg-1, mode);
    }
    mpl_add(&call, mpl_fmt("start_job(sub%u,%u,args%u,%s,%s))", id, n, k, tail, plan));
    return call.data;
}

static const char *mpl_method(MplDynamic *d, MplExpr *e) {
    if (g_unit.prog->queues) {
        bool create = MPL_IS(e->text, "new") && e->a->kind == MPL_E_STR && MPL_IS(e->a->text, "Thread::Queue");
        if (!e->nargs && (MPL_IS(e->text, "dequeue_nb") || MPL_IS(e->text, "dequeue")))
            return mpl_fmt("dequeue(%s,0,1,%d)", mpl_value(d, e->a), MPL_IS(e->text, "dequeue"));
        if (!e->nargs && MPL_IS(e->text, "limit"))
            return mpl_fmt("queue_limit(%s,0,0)", mpl_value(d, e->a));
        if (!e->nargs && MPL_IS(e->text, "end"))
            return mpl_fmt("queue_end(%s)", mpl_value(d, e->a));
        if (create || MPL_IS(e->text, "enqueue")) {
            if (create && !e->nargs) return "new_queue()";
            unsigned k = d->serial++;
            MplCode call = {0};
            mpl_add(&d->body, mpl_fmt("V queue%u,items%u[%u];\n", k, k, e->nargs ? e->nargs : 1));
            mpl_add(&call, mpl_fmt("(queue%u=%s,", k, create ? "new_queue()" : mpl_value(d, e->a)));
            for (unsigned i = 0; i < e->nargs; i++) {
                if (mpl_is_list(e->args[i])) mpl_die(e->line, "queue arguments must be scalars");
                mpl_add(&call, mpl_fmt("items%u[%u]=%s,", k, i, mpl_value(d, e->args[i])));
            }
            mpl_add(&call, mpl_fmt("enqueue(queue%u,items%u,%u)", k, k, e->nargs));
            if (create) mpl_add(&call, mpl_fmt(",queue%u", k));
            mpl_add(&call, ")");
            return call.data;
        }
    }
    if (g_unit.prog->threads) {
        if (MPL_IS(e->text, "create") && e->a->kind == MPL_E_STR && MPL_IS(e->a->text, "threads"))
            return mpl_thread_create(d, e);
        if (MPL_IS(e->text, "join") && !e->nargs)
            return mpl_fmt("join_job(%s)", mpl_value(d, e->a));
    }
    d->objects = true;
    unsigned i = 0;
    while (i < d->nmethods && !cf_str_eq(d->methods[i], e->text)) i++;
    if (i == d->nmethods) {
        if (i >= MPL_MAX_FUNCS) mpl_die(e->line, "too many methods");
        d->methods[d->nmethods++] = e->text;
    }
    return mpl_invoke(d, e, i);
}

static const char *mpl_dyn_stream(CfStr s) {
    if (MPL_IS(s, "STDIN")) return "stdin";
    if (MPL_IS(s, "STDERR")) return "stderr";
    if (!s.len || MPL_IS(s, "STDOUT")) return "stdout";
    return mpl_fmt("fp_%.*s", (int)s.len - (s.ptr[0] == '$'), s.ptr + (s.ptr[0] == '$'));
}

/* Literal descriptors and unmodified input lines are non-null strings.
 * Keep their pointers typed through consumers instead of rechecking tags. */
static bool mpl_known_string(MplDynamic *d, MplExpr *e) {
    return e->kind == MPL_E_STR || (e->kind == MPL_E_VAR && d->borrowed_name.len &&
                                   cf_str_eq(e->text, d->borrowed_name));
}

static const char *mpl_bytes(MplDynamic *d, MplExpr *e) {
    return mpl_fmt(mpl_known_string(d, e) ? "((Str *)(%s))" : "bytes(%s)", mpl_value(d, e));
}

/* No concatenated bytes escape a length query. Evaluate each operand
 * once, keeping the same byte counts for embedded NULs and undef. */
static const char *mpl_length(MplDynamic *d, MplExpr *e) {
    if (e->kind == MPL_E_STR) return mpl_fmt("((size_t)%zu)", e->text.len);
    if (e->kind == MPL_E_OP && MPL_IS(e->text, ".")) {
        const char *a = mpl_length(d, e->a), *b = mpl_length(d, e->b);
        return mpl_fmt("(%s+%s)", a, b);
    }
    if (mpl_known_string(d, e)) return mpl_fmt("(%s->len)", mpl_bytes(d, e));
    return mpl_fmt("byte_length(%s)", mpl_value(d, e));
}

/* Dynamic scalars can represent 32-bit integers exactly. Keep raw pointers
 * and wide integer ABIs on the typed direct path. */
static const char *mpl_native_type(CType t, int line) {
    if (mpl_is_string(t)) return "const char *";
    if (!t.ptr_depth) {
        switch (t.base) {
        case TY_VOID: return "void";
        case TY_I8: return "int8_t";
        case TY_U8: return "uint8_t";
        case TY_I16: return "int16_t";
        case TY_U16: return "uint16_t";
        case TY_I32: return "int32_t";
        case TY_U32: return "uint32_t";
        }
    }
    mpl_die(line, "dynamic externs support str, integers up to 32 bits and void results");
}

static void mpl_native_declarations(MplCode *code, MplExtern *fn) {
    for (; fn; fn = fn->next) {
        if (memchr(fn->name.ptr, ':', fn->name.len))
            mpl_die(fn->line, "expected a C symbol name");
        mpl_add(code, mpl_fmt("extern %s %.*s(", mpl_native_type(fn->result, fn->line), CF_STR_FMT(fn->name)));
        if (!fn->arity) mpl_add(code, "void");
        for (unsigned i = 0; i < fn->arity; i++) {
            if (i) mpl_add(code, ",");
            mpl_add(code, mpl_native_type(fn->params[i], fn->line));
        }
        mpl_add(code, ");\n");
    }
}

/* Sequence conversions before the call. Each C string needs independent
 * storage because cstr() reuses a single scratch buffer. */
static const char *mpl_native_call(MplDynamic *d, MplExpr *e) {
    MplExtern *fn = mpl_external(g_unit.prog->externs, e->text);
    if (fn->arity != e->nargs)
        mpl_die(e->line, "%.*s takes %u arguments", CF_STR_FMT(fn->name), fn->arity);
    unsigned k = d->serial++;
    MplCode call = {0};
    mpl_add(&call, "(");
    for (unsigned i = 0; i < fn->arity; i++) {
        CType t = fn->params[i];
        mpl_add(&d->body, mpl_fmt("%s arg%u_%u;\n", mpl_native_type(t, e->line), k, i));
        mpl_add(&call, mpl_fmt("arg%u_%u=%s(%s),", k, i, mpl_is_string(t) ? "native_text" : "(int64_t)number",
                               mpl_value(d, e->args[i])));
    }
    bool text = mpl_is_string(fn->result);
    bool empty = !text && fn->result.base == TY_VOID;
    if (!empty) mpl_add(&call, text ? "native_result(" : "numeric(");
    mpl_add(&call, mpl_fmt("%.*s(", CF_STR_FMT(fn->name)));
    for (unsigned i = 0; i < fn->arity; i++)
        mpl_add(&call, mpl_fmt("%sarg%u_%u", i ? "," : "", k, i));
    mpl_add(&call, empty ? "),0)" : ")))");
    return call.data;
}

static const char *mpl_dynamic_call(MplDynamic *d, MplExpr *e) {
    CfStr f = e->text;
    MplExpr *a = e->nargs ? e->args[0] : NULL;
    if (MPL_IS(f, "read") && e->nargs == 3 && a->kind == MPL_E_VAR) {
        d->binary_io = true;
        return mpl_fmt("read_bytes(%s,&%s,%s)", mpl_dyn_stream(a->text),
                       mpl_access(d, e->args[1], true), mpl_value(d, e->args[2]));
    }
    if (MPL_IS(f, "unpack") && e->nargs == 2 && a->kind == MPL_E_STR) {
        CfStr fmt = a->text;
        unsigned offset = 0;
        size_t i = 0;
        if (fmt.len && fmt.ptr[0] == 'x') {
            i++;
            while (i < fmt.len && fmt.ptr[i] >= '0' && fmt.ptr[i] <= '9') {
                if (offset > 100000000) mpl_die(e->line, "unpack offset too large");
                offset = 10*offset + fmt.ptr[i++] - '0';
            }
            if (i == 1) offset = 1;
        }
        if (i+1 != fmt.len || !strchr("CnN", fmt.ptr[i])) mpl_die(e->line, "expected [xN]C, n or N in unpack");
        unsigned width = fmt.ptr[i] == 'C' ? 1 : fmt.ptr[i] == 'n' ? 2 : 4;
        d->binary_io = true;
        return mpl_fmt("unpack_uint(%s,%u,%u)", mpl_value(d, e->args[1]), offset, width);
    }
    if (MPL_IS(f, "cf_match_span") && e->nargs == 5) {
        d->spans = d->runtime_regex = true;
        unsigned id = d->serial++;
        mpl_add(&d->globals, mpl_fmt("static MPL_TLS SpanPattern span%u;\n", id));
        return mpl_fmt("match_position(&span%u,%s,%s,%s,%s,&%s)", id, mpl_bytes(d, a),
            mpl_value(d, e->args[1]), mpl_value(d, e->args[2]), mpl_value(d, e->args[3]),
            mpl_access(d, e->args[4], true));
    }
    if (MPL_IS(f, "substr") && (e->nargs == 2 || e->nargs == 3))
        return mpl_fmt("substring(%s,number(%s),%s)", mpl_bytes(d, a),
            mpl_value(d, e->args[1]), e->nargs == 3 ? mpl_fmt("number(%s)", mpl_value(d, e->args[2])) : "1e30");
    if (MPL_IS(f, "index") && e->nargs == 3)
        return mpl_fmt("find_from(%s,%s,number(%s))", mpl_bytes(d, a),
            mpl_bytes(d, e->args[1]), mpl_value(d, e->args[2]));
    if (MPL_IS(f, "index") && e->nargs == 2)
        return mpl_fmt("find_text(%s,%s)", mpl_bytes(d, a), mpl_bytes(d, e->args[1]));
    if (MPL_IS(f, "bless") && e->nargs == 2) {
        d->objects = true;
        return mpl_fmt("bless(%s,%s)", mpl_value(d, a), mpl_value(d, e->args[1]));
    }
    if (MPL_IS(f, "ref") && e->nargs == 1) {
        d->objects = true;
        return mpl_fmt("ref_name(%s)", mpl_value(d, a));
    }
    if (MPL_IS(f, "shift") && !e->nargs) {
        d->arrays = true;
        if (!d->in_sub) d->argv = true;
        return d->in_sub ? "shift(&a__)" : "shift(&a_ARGV)";
    }
    /* AUDIT[BLACK] PERL-09 (verified): push @a,@b pushes length; unshift evaluates args right-to-left */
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
            const char *map, *key;
            if (a->kind == MPL_E_FIELD && a->b) {
                d->objects = true;
                map = mpl_fmt("&object(%s)->fields", mpl_value(d, a->a));
                key = mpl_value(d, a->b);
            } else if (a->kind == MPL_E_INDEX && a->num) {
                map = mpl_fmt("&%s", mpl_name(d, a->text, '%'));
                key = mpl_value(d, a->a);
            } else mpl_die(e->line, "expected a hash element");
            return mpl_fmt(MPL_IS(f, "delete") ? "erase(%s,%s)" : "integer(*bucket(%s,%s,0)!=0)",
                           map, key);
        }
        if (MPL_IS(f, "chomp")) return mpl_fmt("trim(&%s)", mpl_access(d, a, true));
        if (MPL_IS(f, "system") || MPL_IS(f, "qx")) {
            d->shell = true;
            return mpl_fmt("run_command(%s,%d)", mpl_value(d, a), MPL_IS(f, "qx"));
        }
        if (MPL_IS(f, "scalar")) return mpl_value(d, a);
        if (MPL_IS(f, "length")) return mpl_fmt("integer(%s)", mpl_length(d, a));
        if (MPL_IS(f, "defined")) return mpl_fmt("integer((%s)!=0)", mpl_value(d, a));
        if (MPL_IS(f, "int")) return mpl_fmt("integer((V)number(%s))", mpl_value(d, a));
    }
    CfStr package = d->package, name = f;
    for (size_t j = f.len; j > 1; j--) {
        if (f.ptr[j-1] != ':') continue;
        package = cf_str(f.ptr, j-2);
        name = cf_str(f.ptr+j, f.len-j);
        break;
    }
    unsigned id = mpl_sub_id(g_unit.prog, package, name);
    if (id < g_unit.prog->nsubs) return mpl_invoke(d, e, id);
    mpl_die(e->line, "unknown function or wrong arguments for '%.*s'", CF_STR_FMT(f));
}

static bool mpl_comparison(CfStr op) {
    return MPL_IS(op, "==") || MPL_IS(op, "!=") || MPL_IS(op, "<") ||
           MPL_IS(op, ">") || MPL_IS(op, "<=") || MPL_IS(op, ">=");
}

/* In numeric context undef and tagged zero both decode to zero. A small
 * operand makes integer comparison exact even if the other operand would
 * round when converted to double. Keep double semantics for two wide values. */
typedef enum { MPL_DYNAMIC, MPL_WORD, MPL_SMALL } MplNumber;

static MplNumber mpl_number_kind(MplDynamic *d, MplExpr *e) {
    if (mpl_native_counter(d, e)) return MPL_SMALL;
    if (mpl_is_list(e)) return MPL_WORD;
    CfStr op = e->text;
    switch (e->kind) {
    case MPL_E_NUM:
        return e->num >= INT32_MIN && e->num <= INT32_MAX ? MPL_SMALL : MPL_WORD;
    case MPL_E_MATCH: return MPL_SMALL;
    case MPL_E_OP:
        if (mpl_comparison(op) || MPL_IS(op, "eq") || MPL_IS(op, "ne")) return MPL_SMALL;
        break;
    case MPL_E_UNARY:
        if (MPL_IS(op, "!")) return MPL_SMALL;
        break;
    case MPL_E_CALL:
        if (e->nargs == 1) {
            if (MPL_IS(op, "scalar")) return mpl_number_kind(d, e->args[0]);
            if (MPL_IS(op, "defined") || MPL_IS(op, "chomp")) return MPL_SMALL;
            if (MPL_IS(op, "length") || MPL_IS(op, "int")) return MPL_WORD;
        }
        if (e->nargs == 2 && MPL_IS(op, "index")) return MPL_WORD;
        if (e->nargs == 2 && MPL_IS(op, "unpack") && e->args[0]->kind == MPL_E_STR)
            return MPL_SMALL;
        if (e->nargs == 3 && MPL_IS(op, "read") && e->args[0]->kind == MPL_E_VAR)
            return MPL_SMALL;
        break;
    default: break;
    }
    return MPL_DYNAMIC;
}

static const char *mpl_word(MplDynamic *d, MplExpr *e) {
    if (mpl_native_counter(d, e)) return d->native_counter;
    if (e->kind == MPL_E_NUM && e->num >= -1073741824 && e->num <= 1073741823)
        return mpl_fmt("((V)%lld)", (long long)e->num);
    if (mpl_is_list(e)) return mpl_fmt("((%s)->len)", mpl_items(d, e));
    if (e->kind == MPL_E_CALL && e->nargs == 1 && MPL_IS(e->text, "scalar"))
        return mpl_word(d, e->args[0]);
    return mpl_fmt("((V)(%s)>>1)", mpl_value(d, e));
}

/* Emit a predicate directly when the consumer only branches. In value
 * context && and || still have to return the selected original scalar. */
static const char *mpl_condition(MplDynamic *d, MplExpr *e) {
    CfStr op = e->text;
    if (e->kind == MPL_E_VAR) {
        for (MplLoopFlag *f = d->loop_flags; f; f = f->next)
            if (f->predicate && cf_str_eq(f->name, op)) return f->predicate;
    }
    if (mpl_native_counter(d, e)) return d->native_counter;
    if (e->kind == MPL_E_UNARY && MPL_IS(op, "!"))
        return mpl_fmt("(!(%s))", mpl_condition(d, e->a));
    if (e->kind == MPL_E_OP) {
        if (MPL_IS(op, "&&") || MPL_IS(op, "||")) {
            const char *left = mpl_condition(d, e->a);
            return mpl_fmt("((%s)%.*s(%s))", left, CF_STR_FMT(op), mpl_condition(d, e->b));
        }
        if (MPL_IS(op, "eq") || MPL_IS(op, "ne")) {
            const char *a = mpl_bytes(d, e->a), *b = mpl_bytes(d, e->b);
            return mpl_fmt("(%sequal(%s,%s))", MPL_IS(op, "eq") ? "" : "!", a, b);
        }
        if (mpl_comparison(op)) {
            MplNumber left = mpl_number_kind(d, e->a), right = mpl_number_kind(d, e->b);
            if (left && right && (left == MPL_SMALL || right == MPL_SMALL)) {
                const char *a = mpl_word(d, e->a), *b = mpl_word(d, e->b);
                return mpl_fmt("(%s%.*s%s)", a, CF_STR_FMT(op), b);
            }
            const char *a = mpl_value(d, e->a), *b = mpl_value(d, e->b);
            return mpl_fmt("(number(%s)%.*snumber(%s))", a, CF_STR_FMT(op), b);
        }
    }
    if (e->kind == MPL_E_MATCH) {
        const char *subject = e->a ? mpl_bytes(d, e->a) : "bytes(v__)";
        const char *negate = e->num & MPL_RE_NEGATE ? "!" : "";
        if (e->b) {
            d->runtime_regex = true;
            unsigned id = d->serial++;
            mpl_add(&d->globals, mpl_fmt("static MPL_TLS Pattern pattern%u;\n", id));
            const char *hit = mpl_fmt("search_pattern(&pattern%u,%s,%s,%d)", id,
                                      mpl_value(d, e->b), subject, !!(e->num & MPL_RE_FOLD));
            return *negate ? mpl_fmt("(!(%s))", hit) : hit;
        }
        return mpl_fmt("(%smatch%u(%s))", negate, mpl_regex(d, e, false), subject);
    }
    if (e->kind == MPL_E_CALL && e->nargs == 1) {
        if (MPL_IS(op, "defined")) {
            if (mpl_known_string(d, e->args[0]) || mpl_native_counter(d, e->args[0])) return "1";
            return mpl_fmt("((%s)!=0)", mpl_value(d, e->args[0]));
        }
        if (MPL_IS(op, "length")) return mpl_fmt("(%s!=0)", mpl_length(d, e->args[0]));
        if (MPL_IS(op, "scalar")) return mpl_condition(d, e->args[0]);
    }
    if (mpl_is_list(e)) return mpl_fmt("((%s)->len!=0)", mpl_items(d, e));
    return mpl_fmt("truth(%s)", mpl_value(d, e));
}

static const char *mpl_value(MplDynamic *d, MplExpr *e) {
    if (!e) return "0";
    if (mpl_native_counter(d, e)) return mpl_fmt("integer(%s)", d->native_counter);
    if (mpl_is_list(e)) return mpl_fmt("integer((%s)->len)", mpl_items(d, e));
    CfStr op = e->text;
    switch (e->kind) {
    /* AUDIT[BLACK] PERL-05 (verified): >=2^62 literals silently wrap negative in tagged V */
    case MPL_E_NUM: return mpl_fmt("integer(%lldLL)", (long long)e->num);
    case MPL_E_REAL: return mpl_fmt("numeric(%.*s)", CF_STR_FMT(op));
    case MPL_E_STR: {
        unsigned id = d->serial++;
        mpl_add(&d->globals, mpl_fmt("static const Str lit%u={%s,%zu};\n", id, mpl_quoted(op), op.len));
        return mpl_fmt("((V)&lit%u)", id);
    }
    case MPL_E_VAR:
        if (MPL_IS(op, "undef")) return "0";
        if (op.ptr[0] == '%') return mpl_fmt("integer(%s.len)", mpl_name(d, op, '%'));
        /* fall through */
    case MPL_E_INDEX: return mpl_access(d, e, false);
    case MPL_E_READDIR:
        d->dirs = true;
        return mpl_fmt("read_name(&%s)", mpl_dyn_stream(op));
    case MPL_E_READ:
        d->lines = true;
        return mpl_fmt("%s(%s)", e == d->borrowed_read ? "borrow_line" : "read_line", mpl_dyn_stream(op));
    case MPL_E_MATCH: return mpl_fmt("integer(%s)", mpl_condition(d, e));
    case MPL_E_METHOD: return mpl_method(d, e);
    case MPL_E_FIELD: return mpl_access(d, e, false);
    case MPL_E_HASHREF: {
        d->objects = true;
        const char *ref = "new_object()";
        for (unsigned i = 0; i < e->nargs; i += 2)
            ref = mpl_fmt("pair_field(%s,%s,%s)", ref, mpl_value(d, e->args[i]),
                          mpl_value(d, e->args[i+1]));
        return ref;
    }
    case MPL_E_EXTERN: return mpl_native_call(d, e);
    case MPL_E_CALL: return mpl_dynamic_call(d, e);
    case MPL_E_INCDEC:
        return mpl_fmt("change(&%s,%d,%d)", mpl_access(d, e->a, true),
                       MPL_IS(op, "++") ? 1 : -1, (int)e->num);
    case MPL_E_ASSIGN: {
        if (g_unit.prog->queues && MPL_IS(op, "=") && e->a->kind == MPL_E_METHOD &&
            !e->a->nargs && MPL_IS(e->a->text, "limit"))
            return mpl_fmt("queue_limit(%s,%s,1)", mpl_value(d, e->a->a), mpl_value(d, e->b));
        const char *dest = mpl_access(d, e->a, true), *src = mpl_value(d, e->b);
        if (MPL_IS(op, "=")) return mpl_fmt("(%s=%s)", dest, src);
        if (MPL_IS(op, ".=")) {
            d->append = true;
            return mpl_fmt("append(&%s,%s)", dest, src);
        }
        return mpl_fmt("update(&%s,%s,'%c')", dest, src, op.ptr[0]);
    }
    case MPL_E_UNARY:
        if (op.len == 2 && op.ptr[0] == '-') {
            d->file_tests = true;
            if (e == d->entry_test)
                return mpl_fmt("entry_link(&%s,%s)", d->entry_dir, mpl_value(d, e->a));
            if (e->a->kind == MPL_E_VAR && MPL_IS(e->a->text, "STDIN") &&
                (op.ptr[1] == 'p' || op.ptr[1] == 'f'))
                return mpl_fmt("stdin_test('%c')", op.ptr[1]);
            if (op.ptr[1] == 'B' && e->a->kind == MPL_E_VAR && e->a->text.ptr[0] != '$' &&
                !MPL_IS(e->a->text, "_"))
                return mpl_fmt("binary_stream(%s)", mpl_dyn_stream(e->a->text));
            if (e->a->kind == MPL_E_VAR && MPL_IS(e->a->text, "_")) {
                if (op.ptr[1] != 'f' && op.ptr[1] != 'd')
                    mpl_die(e->line, "only -f and -d support the cached stat result");
                return mpl_fmt("mode_test('%c')", op.ptr[1]);
            }
            return mpl_fmt("file_test(%s,'%c')", mpl_value(d, e->a), op.ptr[1]);
        }
        if (MPL_IS(op, "!")) return mpl_fmt("integer(%s)", mpl_condition(d, e));
        if (MPL_IS(op, "~")) return mpl_fmt("integer(~(V)number(%s))", mpl_value(d, e->a));
        return mpl_fmt("numeric(%cnumber(%s))", op.ptr[0], mpl_value(d, e->a));
    case MPL_E_TERNARY:
        return mpl_fmt("((%s)?%s:%s)", mpl_condition(d, e->a), mpl_value(d, e->b), mpl_value(d, e->c));
    case MPL_E_OP: {
        if (mpl_comparison(op) || MPL_IS(op, "eq") || MPL_IS(op, "ne"))
            return mpl_fmt("integer(%s)", mpl_condition(d, e));
        const char *a = mpl_value(d, e->a), *b = mpl_value(d, e->b);
        if (MPL_IS(op, ".")) return mpl_fmt("cat(%s,%s)", a, b);
        if (MPL_IS(op, "&&") || MPL_IS(op, "||")) {
            char *tmp = mpl_fmt("temp%u", d->serial++);
            mpl_add(&d->body, mpl_fmt("V %s;\n", tmp));
            return mpl_fmt("(truth(%s=%s)?%s:%s)", tmp, a, MPL_IS(op, "&&") ? b : tmp,
                           MPL_IS(op, "&&") ? tmp : b);
        }
        /* AUDIT[RED] PERL-13 (source): dynamic % uses C signed % (not Perl floored mod) with no /0 guard */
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
    if (global) mpl_add(&d->globals, mpl_fmt("static MPL_TLS %s %s;\n", type, name));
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
    } else if (e->kind == MPL_E_CALL && MPL_IS(e->text, "qx") && e->nargs == 1) {
        d->lines = d->shell = d->command_lines = true;
        mpl_add(out, mpl_fmt("copy_array(&%s,command_lines(%s));\n", name, mpl_value(d, e->args[0])));
    } else if (mpl_is_list(e) || e->kind == MPL_E_READ || e->kind == MPL_E_READDIR) {
        mpl_add(out, mpl_fmt("copy_array(&%s,%s);\n", name, mpl_items(d, e)));
    } else {
        mpl_add(out, mpl_fmt("%s.len=0;push(&%s,%s);\n", name, name, mpl_value(d, e)));
    }
}

static MplStmt *mpl_single_statement(MplStmt *s) {
    if (s->nbody != 1) return NULL;
    MplStmt *body = s->body[0];
    if (body->kind != MPL_S_BLOCK) return body;
    return body->nbody == 1 ? body->body[0] : NULL;
}

/* A lexical line can borrow getline's storage when the entire body only
 * inspects or prints it. Another read, a user call or a store that could
 * outlive the iteration needs the normal owning reader. */
static bool mpl_line_expr(MplExpr *e) {
    if (!e) return true;
    switch (e->kind) {
    case MPL_E_NUM: case MPL_E_REAL: case MPL_E_VAR: case MPL_E_STR:
        return true;
    case MPL_E_OP: case MPL_E_MATCH: case MPL_E_TERNARY: case MPL_E_UNARY:
        return mpl_line_expr(e->a) && mpl_line_expr(e->b) && mpl_line_expr(e->c);
    case MPL_E_CALL:
        if (e->nargs == 2 && MPL_IS(e->text, "index"))
            return mpl_line_expr(e->args[0]) && mpl_line_expr(e->args[1]);
        return e->nargs == 1 && (MPL_IS(e->text, "length") || MPL_IS(e->text, "defined")) &&
               mpl_line_expr(e->args[0]);
    default: return false;
    }
}

/* The read-only expression subset above excludes user calls and hidden
 * writes. Collect scalar conditions, cancelling any that are declared
 * or written anywhere in the loop, regardless of traversal order. */
static void mpl_loop_flag(MplLoopFlag **flags, CfStr name, bool written) {
    if (name.ptr[0] != '$' || MPL_IS(name, "$_") || MPL_IS(name, "$?")) return;
    for (MplLoopFlag *f = *flags; f; f = f->next) {
        if (!cf_str_eq(f->name, name)) continue;
        if (written) f->predicate = NULL;
        return;
    }
    MplLoopFlag *f = mpl_alloc(sizeof(*f));
    *f = (MplLoopFlag){*flags, name, written ? NULL : ""};
    *flags = f;
}

static void mpl_loop_conditions(MplLoopFlag **flags, MplExpr *e, bool condition) {
    if (!e) return;
    if (e->kind == MPL_E_VAR && condition) mpl_loop_flag(flags, e->text, false);
    bool logical = condition && e->kind == MPL_E_OP && (MPL_IS(e->text, "&&") || MPL_IS(e->text, "||"));
    mpl_loop_conditions(flags, e->a, logical || e->kind == MPL_E_TERNARY ||
                        (e->kind == MPL_E_UNARY && MPL_IS(e->text, "!")));
    mpl_loop_conditions(flags, e->b, logical);
    mpl_loop_conditions(flags, e->c, false);
    for (unsigned j = 0; j < e->nargs; j++) mpl_loop_conditions(flags, e->args[j], false);
}

static bool mpl_line_body(MplStmt **stmts, unsigned count, CfStr line, MplLoopFlag **flags) {
    for (unsigned i = 0; i < count; i++) {
        MplStmt *s = stmts[i];
        MplExpr *e = s->e;
        switch (s->kind) {
        case MPL_S_DECL:
            if (!s->decl_my || s->nnames != 1 || s->text.ptr[0] != '$' ||
                cf_str_eq(s->text, line) || !mpl_line_expr(e)) return false;
            mpl_loop_flag(flags, s->text, true);
            break;
        case MPL_S_IF: case MPL_S_BLOCK:
            if (!mpl_line_expr(e) || !mpl_line_body(s->body, s->nbody, line, flags) ||
                !mpl_line_body(s->els, s->nels, line, flags)) return false;
            break;
        case MPL_S_PRINT: case MPL_S_LOOPCTRL:
            if (!mpl_line_expr(e)) return false;
            break;
        case MPL_S_EXPR:
            if ((e->kind == MPL_E_INCDEC || e->kind == MPL_E_ASSIGN) &&
                e->a->kind == MPL_E_VAR && cf_str_eq(e->a->text, line)) return false;
            if (e->kind != MPL_E_INCDEC && !(e->kind == MPL_E_ASSIGN &&
                MPL_IS(e->text, "=") && e->b->kind == MPL_E_NUM)) return false;
            if (e->a->kind != MPL_E_VAR) return false;
            mpl_loop_flag(flags, e->a->text, true);
            break;
        default: return false;
        }
        mpl_loop_conditions(flags, e, s->kind == MPL_S_IF);
    }
    return true;
}

/* Only pass a dirent to a test reached directly from readdir, through
 * simple filters and path construction. A call could change the directory
 * or consume another entry. The runtime also checks the actual path. */
static bool mpl_entry_expr(MplExpr *e) {
    if (!e) return true;
    switch (e->kind) {
    case MPL_E_VAR: case MPL_E_NUM: case MPL_E_STR: return true;
    case MPL_E_UNARY: return MPL_IS(e->text, "!") && mpl_entry_expr(e->a);
    case MPL_E_MATCH: case MPL_E_TERNARY: case MPL_E_OP:
        return mpl_entry_expr(e->a) && mpl_entry_expr(e->b) && mpl_entry_expr(e->c);
    default: return false;
    }
}

static void mpl_entry_hint(MplDynamic *d, MplStmt *loop) {
    MplExpr *read = loop->e;
    if (read->kind == MPL_E_ASSIGN && MPL_IS(read->text, "=") && read->a->kind == MPL_E_VAR)
        read = read->b;
    if (read->kind != MPL_E_READDIR || loop->nbody != 1 ||
        (g_cf.target_os != CF_OS_DARWIN && g_cf.target_os != CF_OS_LINUX)) return;
    MplStmt *block = loop->body[0];
    if (block->kind != MPL_S_BLOCK) return;
    for (unsigned i = 0; i < block->nbody; i++) {
        MplStmt *s = block->body[i];
        MplExpr *e = s->e;
        if (s->kind == MPL_S_DECL && mpl_entry_expr(e)) continue;
        if (s->kind != MPL_S_IF) return;
        if (e->kind == MPL_E_UNARY && MPL_IS(e->text, "-l") && e->a->kind == MPL_E_VAR &&
            e->a->text.ptr[0] == '$') {
            d->entry_test = e;
            d->entry_dir = mpl_dyn_stream(read->text);
            return;
        }
        MplStmt *skip = mpl_single_statement(s);
        if (s->nels || !skip || skip->kind != MPL_S_LOOPCTRL || !MPL_IS(skip->text, "next") ||
            !mpl_entry_expr(e)) return;
    }
}

/* Reuse one block scanner per bounded constant matcher. */
static unsigned mpl_count_span(MplDynamic *d, MplExpr *match) {
    MplRegex *previous = d->regexes;
    unsigned id = mpl_regex(d, match, true);
    if (previous == d->regexes) return id;
    mpl_add(&d->globals, mpl_fmt("static V scan%u(void *ctx,const char *p,const char *end,int invert,Collector *out){", id));
    CfReLiteral lit;
    if (!(match->num & MPL_RE_FOLD) && mpl_literal_bytes(&lit, match->text) && lit.len) {
        const char *text = mpl_quoted(cf_str(lit.text, lit.len));
        if (lit.anchored || lit.end)
            mpl_add(&d->globals, mpl_fmt("if(!invert)return count_anchored(p,end,%s,%zu,%d,%d,out);",
                                          text, lit.len, lit.anchored, lit.end));
        else mpl_add(&d->globals, mpl_fmt("if(!invert)return count_literal(p,end,%s,%zu,%u,%u,out);",
                                          text, lit.len, lit.probe_a, lit.probe_b));
    }
    mpl_add(&d->globals, mpl_fmt(mpl_count_constant, id));
    return id;
}

/* A local array used once before returning join("", @array) can become
 * a byte buffer if its sole use is a supported push. Reject shadowing,
 * indexing and early returns that would bypass buffer finalization. */
static bool mpl_join_expr(MplExpr *e, CfStr name, MplExpr **use) {
    if (!e) return true;
    if (e->kind == MPL_E_INDEX && !e->num && e->text.len == name.len &&
        !memcmp(e->text.ptr+1, name.ptr+1, name.len-1)) return false;
    if (e->kind == MPL_E_VAR && cf_str_eq(e->text, name)) {
        if (*use) return false;
        *use = e;
    }
    for (unsigned i = 0; i < e->nargs; i++)
        if (!mpl_join_expr(e->args[i], name, use)) return false;
    return mpl_join_expr(e->a, name, use) && mpl_join_expr(e->b, name, use) &&
           mpl_join_expr(e->c, name, use);
}

static bool mpl_join_body(MplStmt **body, unsigned n, CfStr name, MplExpr **use) {
    for (unsigned i = 0; i < n; i++) {
        MplStmt *s = body[i];
        if (s->kind == MPL_S_RETURN) return false;
        for (unsigned j = 0; j < s->nnames; j++)
            if (cf_str_eq(s->names[j], name)) return false;
        if (!mpl_join_expr(s->e, name, use) || !mpl_join_expr(s->error, name, use) ||
            !mpl_join_body(s->body, s->nbody, name, use) ||
            !mpl_join_body(s->els, s->nels, name, use)) return false;
    }
    return true;
}

static MplExpr *mpl_join_source(MplSub *sub) {
    unsigned n = sub->nbody;
    if (n < 3 || sub->body[n-1]->kind != MPL_S_RETURN) return NULL;
    MplExpr *e = sub->body[n-1]->e;
    if (!e || e->kind != MPL_E_CALL || !MPL_IS(e->text, "join") || e->nargs != 2 ||
        e->args[0]->kind != MPL_E_STR || e->args[0]->text.len || e->args[1]->kind != MPL_E_VAR) return NULL;
    CfStr name = e->args[1]->text;
    if (name.ptr[0] != '@' || MPL_IS(name, "@_") || MPL_IS(name, "@ARGV")) return NULL;
    for (unsigned i = 0; i+1 < n; i++) {
        MplStmt *s = sub->body[i];
        if (s->kind != MPL_S_DECL || !s->decl_my || s->nnames != 1 || s->e || !cf_str_eq(s->text, name))
            continue;
        MplExpr *use = NULL;
        if (mpl_join_body(sub->body+i+1, n-i-2, name, &use)) return use;
    }
    return NULL;
}

typedef struct {
    MplExpr *read, *match, *counter, *array;
    MplExpr *fixed, *fold, *invert;
    bool topic, printing;
    MplExpr *prefix, *number;
    MplExpr *chunk, *sink;
    unsigned threshold;
} MplCount;

static bool mpl_chunk_length(MplExpr *e, CfStr var) {
    return e->kind == MPL_E_CALL && MPL_IS(e->text, "length") && e->nargs == 1 &&
           e->args[0]->kind == MPL_E_VAR && cf_str_eq(e->args[0]->text, var);
}

static MplExpr *mpl_chunk_send(MplStmt *s, CfStr var) {
    if (!s || s->kind != MPL_S_EXPR) return NULL;
    MplExpr *e = s->e;
    if (e->kind != MPL_E_METHOD || !MPL_IS(e->text, "enqueue") || e->nargs != 1 ||
        e->a->kind != MPL_E_VAR || e->a->text.ptr[0] != '$' ||
        e->args[0]->kind != MPL_E_VAR || !cf_str_eq(e->args[0]->text, var)) return NULL;
    return e->a;
}

/* Recognize a private scalar appended to once per match, sent and reset
 * at a byte threshold. Keep each complete record in one queue message. */
static bool mpl_chunk_body(MplStmt *block, MplCount *loop, MplExpr **parts, unsigned n) {
    if (!g_unit.prog->queues || block->body[1]->kind != MPL_S_EXPR) return false;
    MplExpr *append = block->body[1]->e;
    if (append->kind != MPL_E_ASSIGN || !MPL_IS(append->text, ".=") ||
        append->a->kind != MPL_E_VAR || append->a->text.ptr[0] != '$') return false;
    CfStr var = append->a->text;
    MplStmt *guard = block->body[2];
    if (guard->kind != MPL_S_IF || guard->nels || guard->nbody != 1 ||
        guard->e->kind != MPL_E_OP || !MPL_IS(guard->e->text, ">=") ||
        !mpl_chunk_length(guard->e->a, var) || guard->e->b->kind != MPL_E_NUM ||
        guard->e->b->num <= 0 || guard->e->b->num > 65536) return false;
    MplStmt *flush = guard->body[0];
    if (flush->kind != MPL_S_BLOCK || flush->nbody != 2 || flush->body[1]->kind != MPL_S_EXPR) return false;
    MplExpr *sink = mpl_chunk_send(flush->body[0], var), *reset = flush->body[1]->e;
    if (!sink || reset->kind != MPL_E_ASSIGN || !MPL_IS(reset->text, "=") ||
        reset->a->kind != MPL_E_VAR || !cf_str_eq(reset->a->text, var) ||
        reset->b->kind != MPL_E_STR || reset->b->text.len) return false;
    MplExpr *expr = append->b;
    while (--n) {
        if (expr->kind != MPL_E_OP || !MPL_IS(expr->text, ".")) return false;
        parts[n] = expr->b;
        expr = expr->a;
    }
    parts[0] = expr;
    loop->sink = sink;
    loop->chunk = append->a;
    loop->threshold = guard->e->b->num;
    return true;
}

/* Peel a loop-invariant choice between index, /i and an ordinary
 * match. Both regexes and index must read the same two scalars. */
static bool mpl_scalar_var(MplExpr *e) {
    return e && e->kind == MPL_E_VAR && e->text.ptr[0] == '$';
}

static MplExpr *mpl_scan_choice(MplExpr *e, MplCount *options) {
    if (e->kind == MPL_E_MATCH) return e;
    if (e->kind == MPL_E_OP && MPL_IS(e->text, "!=")) {
        MplExpr *flag = e->b;
        for (int i = 0; i < 2; i++) {
            if (flag->kind != MPL_E_UNARY || !MPL_IS(flag->text, "!")) return NULL;
            flag = flag->a;
        }
        if (!mpl_scalar_var(flag)) return NULL;
        options->invert = flag;
        e = e->a;
    }
    MplExpr *index = NULL;
    if (e->kind == MPL_E_TERNARY && e->b->kind == MPL_E_OP && MPL_IS(e->b->text, ">=")) {
        index = e->b->a;
        if (!mpl_scalar_var(e->a) || e->b->b->kind != MPL_E_NUM || e->b->b->num ||
            index->kind != MPL_E_CALL || !MPL_IS(index->text, "index") || index->nargs != 2 ||
            !mpl_scalar_var(index->args[0]) || !mpl_scalar_var(index->args[1])) return NULL;
        options->fixed = e->a;
        e = e->c;
    }
    MplExpr *fold = NULL;
    if (e->kind == MPL_E_TERNARY) {
        if (!mpl_scalar_var(e->a)) return NULL;
        options->fold = e->a;
        fold = e->b;
        e = e->c;
    }
    if (e->kind != MPL_E_MATCH || !mpl_scalar_var(e->a) || !mpl_scalar_var(e->b) ||
        (e->num & (MPL_RE_NEGATE | MPL_RE_FOLD))) return NULL;
    if (index && (!cf_str_eq(index->args[0]->text, e->a->text) ||
                  !cf_str_eq(index->args[1]->text, e->b->text))) return NULL;
    if (fold && (fold->kind != MPL_E_MATCH || !mpl_scalar_var(fold->a) || !mpl_scalar_var(fold->b) ||
                 (fold->num & (MPL_RE_NEGATE | MPL_RE_FOLD)) != MPL_RE_FOLD ||
                 !cf_str_eq(fold->a->text, e->a->text) || !cf_str_eq(fold->b->text, e->b->text))) return NULL;
    return e;
}

/* Fuse a regex test followed by an increment, a record push or a private
 * formatted join or print. Reject aliases, computed destinations and other effects. */
static bool mpl_count_body(MplDynamic *d, MplStmt *s, MplStmt *init, MplCount *loop, MplCount *options) {
    if (s->kind != MPL_S_WHILE) return false;
    MplExpr *read = s->e;
    bool topic = read->kind == MPL_E_READ;
    CfStr subject = CF_STR_LIT("$_");
    if (!topic) {
        if (read->kind != MPL_E_ASSIGN || !MPL_IS(read->text, "=") ||
            read->a->kind != MPL_E_VAR || !read->a->num || read->b->kind != MPL_E_READ)
            return false;
        subject = read->a->text;
        read = read->b;
    }
    MplStmt *test = mpl_single_statement(s);
    MplExpr *number = NULL;
    if (!test && init && init->decl_my && init->nnames == 1 &&
        init->e && init->e->kind == MPL_E_NUM && !init->e->num && s->nbody == 1) {
        MplStmt *block = s->body[0];
        if (block->kind != MPL_S_BLOCK || block->nbody != 2 || block->body[0]->kind != MPL_S_EXPR) return false;
        MplExpr *inc = block->body[0]->e;
        if (inc->kind != MPL_E_INCDEC || !MPL_IS(inc->text, "++") || inc->a->kind != MPL_E_VAR ||
            inc->a->text.ptr[0] != '$' || !cf_str_eq(inc->a->text, init->text) ||
            cf_str_eq(init->text, subject)) return false;
        number = inc->a;
        test = block->body[1];
    }
    if (!test || test->kind != MPL_S_IF || test->nels) return false;
    MplExpr *match = mpl_scan_choice(test->e, options);
    if (!match || (match->a && match->a->kind != MPL_E_VAR)) return false;
    CfStr target = match->a ? match->a->text : CF_STR_LIT("$_");
    if (!cf_str_eq(target, subject) || (match->b && cf_str_eq(match->b->text, subject))) return false;
    MplStmt *body = mpl_single_statement(test);
    if (!body && !topic && test->nbody == 1) {
        MplStmt *block = test->body[0];
        if (block->kind != MPL_S_BLOCK || block->nbody < 2 || block->body[0]->kind != MPL_S_EXPR) return false;
        MplExpr *trim = block->body[0]->e;
        if (trim->kind != MPL_E_CALL || !MPL_IS(trim->text, "chomp") || trim->nargs != 1 ||
            trim->args[0]->kind != MPL_E_VAR || !cf_str_eq(trim->args[0]->text, subject)) return false;
        unsigned n = number ? 5 : 3;
        MplExpr *parts[5], *counter = NULL;
        bool printing = block->body[1]->kind == MPL_S_PRINT;
        *loop = (MplCount){.read=read, .match=match, .number=number, .printing=printing};
        if (printing) {
            /* The parser splits a print list into one statement per operand. */
            if (block->nbody != n+1 && block->nbody != n+2) return false;
            for (unsigned i = 0; i < n; i++) {
                MplStmt *part = block->body[i+1];
                if (part->kind != MPL_S_PRINT || !MPL_IS(part->text, "print") || !part->e ||
                    (part->handle.len && !MPL_IS(part->handle, "STDOUT"))) return false;
                parts[i] = part->e;
            }
            if (block->nbody == n+2) {
                MplStmt *last = block->body[n+1];
                if (last->kind != MPL_S_EXPR || last->e->kind != MPL_E_INCDEC ||
                    !MPL_IS(last->e->text, "++")) return false;
                counter = last->e->a;
                if (counter->kind != MPL_E_VAR || counter->text.ptr[0] != '$' ||
                    cf_str_eq(counter->text, subject) || cf_str_eq(counter->text, parts[0]->text) ||
                    (number && cf_str_eq(counter->text, number->text)) ||
                    (match->b && cf_str_eq(counter->text, match->b->text))) return false;
            }
        } else if (block->nbody == 3) {
            if (!mpl_chunk_body(block, loop, parts, n)) return false;
            CfStr var = loop->chunk->text, sink = loop->sink->text;
            if (cf_str_eq(var, sink) || cf_str_eq(var, subject) || cf_str_eq(sink, subject) ||
                cf_str_eq(var, parts[0]->text) || (match->b && cf_str_eq(var, match->b->text)) ||
                (number && (cf_str_eq(number->text, var) || cf_str_eq(number->text, sink)))) return false;
        } else {
            if (block->nbody != 2 || block->body[1]->kind != MPL_S_EXPR) return false;
            MplExpr *push = block->body[1]->e;
            if (push->kind != MPL_E_CALL || !MPL_IS(push->text, "push") || push->nargs != n+1 ||
                push->args[0] != d->joined) return false;
            for (unsigned i = 0; i < n; i++) parts[i] = push->args[i+1];
        }
        if (parts[0]->kind != MPL_E_VAR || parts[0]->text.ptr[0] != '$' || cf_str_eq(parts[0]->text, subject) ||
            parts[n-2]->kind != MPL_E_VAR || !cf_str_eq(parts[n-2]->text, subject) ||
            parts[n-1]->kind != MPL_E_STR || !MPL_IS(parts[n-1]->text, "\n")) return false;
        if (number && (cf_str_eq(number->text, parts[0]->text) ||
                       (match->b && cf_str_eq(number->text, match->b->text)) ||
                       parts[1]->kind != MPL_E_VAR || !cf_str_eq(parts[1]->text, number->text) ||
                       parts[2]->kind != MPL_E_STR || !MPL_IS(parts[2]->text, ":"))) return false;
        loop->prefix = parts[0];
        loop->counter = counter;
        return true;
    }
    if (number || !body || body->kind != MPL_S_EXPR) return false;
    MplExpr *inc = body->e;
    if (inc->kind == MPL_E_CALL && MPL_IS(inc->text, "push") && inc->nargs == 2 &&
        inc->args[0]->kind == MPL_E_VAR && inc->args[0]->text.ptr[0] == '@' &&
        inc->args[1]->kind == MPL_E_VAR && cf_str_eq(inc->args[1]->text, subject)) {
        *loop = (MplCount){.read=read, .match=match, .array=inc->args[0], .topic=topic};
        return true;
    }
    if (inc->kind != MPL_E_INCDEC || !MPL_IS(inc->text, "++") || inc->a->kind != MPL_E_VAR ||
        inc->a->text.ptr[0] != '$' || cf_str_eq(inc->a->text, subject) ||
        (match->b && cf_str_eq(inc->a->text, match->b->text))) return false;
    *loop = (MplCount){.read=read, .match=match, .counter=inc->a, .topic=topic};
    return true;
}

static bool mpl_count_loop(MplDynamic *d, MplStmt *s, MplStmt *init, MplCount *loop) {
    MplCount options = {0};
    if (!mpl_count_body(d, s, init, loop, &options)) return false;
    MplExpr *flags[] = {options.fixed, options.fold, options.invert};
    MplExpr *writes[] = {loop->match->a, loop->counter, loop->number, loop->chunk};
    for (unsigned i = 0; i < 3; i++)
        for (unsigned j = 0; flags[i] && j < 4; j++)
            if (writes[j] && cf_str_eq(flags[i]->text, writes[j]->text)) return false;
    loop->fixed = options.fixed;
    loop->fold = options.fold;
    loop->invert = options.invert;
    return true;
}

static void mpl_emit_count(MplDynamic *d, MplCount loop, const char *fd, bool probe, CfStr limit) {
    d->count_lines = true;
    const char *source = fd ? mpl_fmt("0,%s,%d", fd, probe) :
                              mpl_fmt("%s,-1,0", mpl_dyn_stream(loop.read->text));
    MplExpr *match = loop.match;
    const char *scan;
    mpl_add(&d->body, "{");
    const char *dest;
    if (loop.prefix) {
        d->format_lines = true;
        if (loop.printing) mpl_add(&d->body, "LineBuffer result={0};result.printing=1;");
        else if (loop.sink) mpl_add(&d->body, mpl_fmt("LineBuffer result={0};result.sink=%s;result.limit=%u;",
                                                      mpl_value(d, loop.sink), loop.threshold));
        else d->buffered = true;
        if (loop.number) mpl_add(&d->body, "LineNumber line={0};result.number=&line;");
        mpl_add(&d->body, mpl_fmt("result.prefix=bytes(%s);Collector out={&result,format_line,%s};",
                                   mpl_value(d, loop.prefix), loop.number ? "&line" : "0"));
        dest = loop.counter ? mpl_fmt("&%s,&out", mpl_value(d, loop.counter)) : "0,&out";
    } else if (loop.array) {
        d->collect_lines = true;
        mpl_add(&d->body, mpl_fmt("Collector out={%s,save_line};", mpl_items(d, loop.array)));
        dest = "0,&out";
    } else {
        dest = mpl_fmt("&%s,0", mpl_value(d, loop.counter));
    }
    if (match->b) {
        unsigned id = d->serial++;
        d->runtime_regex = d->count_pattern = true;
        mpl_pattern_parameter(d, match->b, !!(match->num & MPL_RE_FOLD), loop.fixed, loop.fold);
        mpl_add(&d->globals, mpl_fmt("static MPL_TLS CountPattern pattern%u;\n", id));
        const char *mode = loop.fold ? mpl_condition(d, loop.fold) : (match->num & MPL_RE_FOLD) ? "1" : "0";
        if (loop.fixed) mode = mpl_fmt("(%s?MATCH_FIXED:%s)", mpl_condition(d, loop.fixed), mode);
        mpl_add(&d->body, mpl_fmt("Query q={&pattern%u,%s,%s,0};", id, mpl_value(d, match->b), mode));
        scan = "count_pattern,&q";
    } else {
        scan = mpl_fmt("scan%u,0", mpl_count_span(d, match));
    }
    const char *call = "count_lines";
    if (limit.len && fd && g_unit.prog->threads && cf_ptr_size() == 8 &&
        (g_cf.target_os == CF_OS_LINUX || g_cf.target_os == CF_OS_DARWIN) &&
        !loop.array && (!loop.prefix || loop.printing)) {
        d->parallel_lines = true;
        call = "parallel_lines";
        source = mpl_fmt("%s,%s,%d", mpl_name(d, limit, '$'), fd, probe);
    }
    const char *invert = loop.invert ? mpl_condition(d, loop.invert) : (match->num & MPL_RE_NEGATE) ? "1" : "0";
    mpl_add(&d->body, mpl_fmt("%s%s(%s,%s,%s,%s);", probe ? "int skip=" : "",
                               call, source, scan, invert, dest));
    if (loop.printing || loop.sink) mpl_add(&d->body, "flush_lines(&result);");
    if (fd) mpl_add(&d->body, mpl_fmt("close(%s);", fd));
    if (probe) mpl_add(&d->body, "if(skip)continue;");
    if (loop.number) mpl_add(&d->body, mpl_fmt("%s=numeric(line.value);", mpl_value(d, loop.number)));
    if (loop.topic) mpl_add(&d->body, "v__=0;"); /* Last read returns undef at EOF. */
    mpl_add(&d->body, "}\n");
}

/* Consume the entire lifetime of a read-only handle or leave stdio intact.
 * The only permitted guard is 'if (-B HANDLE) { close HANDLE; next; }'.
 * No intervening code may observe the descriptor, its position or the buffer. */
static unsigned mpl_count_file(MplDynamic *d, MplStmt **stmts, unsigned count, bool global, MplStmt *prev) {
    MplStmt *open = stmts[0];
    CfStr handle = open->handle;
    if (count < 3 || !MPL_IS(open->text, "<") || MPL_IS(handle, "STDIN") ||
        MPL_IS(handle, "STDOUT") || MPL_IS(handle, "STDERR") ||
        (open->error && open->error->kind != MPL_E_STR)) return 0;
    unsigned i = 1;
    MplStmt *guard = stmts[i];
    bool probe = guard->kind == MPL_S_IF;
    if (probe) {
        MplExpr *e = guard->e;
        if (global || guard->nels || guard->nbody != 1 || e->kind != MPL_E_UNARY ||
            !MPL_IS(e->text, "-B") || e->a->kind != MPL_E_VAR || handle.ptr[0] == '$' ||
            !cf_str_eq(e->a->text, handle)) return 0;
        MplStmt *block = guard->body[0];
        if (block->kind != MPL_S_BLOCK || block->nbody != 2 ||
            block->body[0]->kind != MPL_S_CLOSE || block->body[0]->error ||
            !cf_str_eq(block->body[0]->handle, handle) ||
            block->body[1]->kind != MPL_S_LOOPCTRL || !MPL_IS(block->body[1]->text, "next")) return 0;
        i++;
    }
    MplStmt *init = NULL;
    if (stmts[i]->kind == MPL_S_DECL) init = stmts[i++];
    if (i+1 >= count) return 0;
    MplCount loop;
    MplStmt *close = stmts[i+1];
    if (close->kind != MPL_S_CLOSE || close->error || !cf_str_eq(close->handle, handle) ||
        !mpl_count_loop(d, stmts[i], init, &loop) || !cf_str_eq(loop.read->text, handle)) return 0;
    if (init && !loop.number && (!loop.counter || init->nnames != 1 || !init->decl_my || !init->e || init->e->kind != MPL_E_NUM ||
                 !cf_str_eq(init->text, loop.counter->text))) return 0;

    if (loop.sink) {
        /* Prove the whole buffer lifetime, including the final partial send. */
        CfStr var = loop.chunk->text;
        if (global || !prev || prev->kind != MPL_S_DECL || !prev->decl_my || prev->nnames != 1 ||
            !cf_str_eq(prev->text, var) || !prev->e || prev->e->kind != MPL_E_STR || prev->e->text.len ||
            open->e->kind != MPL_E_VAR || cf_str_eq(open->e->text, var) ||
            cf_str_eq(handle, var) || count != i+3) return 0;
        MplStmt *tail = stmts[i+2];
        if (tail->kind != MPL_S_IF || tail->nels || !mpl_chunk_length(tail->e, var)) return 0;
        MplExpr *sink = mpl_chunk_send(mpl_single_statement(tail), var);
        if (!sink || !cf_str_eq(sink->text, loop.sink->text)) return 0;
    }
    d->count_files = true;
    const char *fd = mpl_fmt("fd%u", d->serial++);
    mpl_add(&d->body, mpl_fmt("int %s=open(cstr(%s),O_RDONLY);\n", fd, mpl_value(d, open->e)));
    mpl_add(&d->body, mpl_fmt("if(%s<0){output(stderr,%s);release();exit(255);}\n",
                               fd, mpl_value(d, open->error)));
    if (init) {
        mpl_declare(d, init->text, global);
        mpl_initialize(d, init->text, init->e);
    }
    mpl_emit_count(d, loop, fd, probe, open->parallel);
    return i+2+(loop.sink != NULL);
}

/* Keep a bounded induction variable in a machine word. Only a single
 * standalone step can write it. Calls that might read a global alias,
 * shadowing, and repeated steps in nested loops require normal storage. */
static bool mpl_counter_expr(MplExpr *e, CfStr name) {
    if (!e) return true;
    if (e->kind == MPL_E_METHOD) return false;
    if (e->kind == MPL_E_CALL) {
        CfStr f = e->text;
        bool unary = e->nargs == 1 && (MPL_IS(f, "length") || MPL_IS(f, "defined") ||
                                      MPL_IS(f, "scalar") || MPL_IS(f, "int"));
        if (!unary && !(e->nargs == 2 && MPL_IS(f, "index")) && !MPL_IS(f, "push")) return false;
    }
    if ((e->kind == MPL_E_ASSIGN || e->kind == MPL_E_INCDEC) &&
        e->a->kind == MPL_E_VAR && cf_str_eq(e->a->text, name)) return false;
    for (unsigned j = 0; j < e->nargs; j++)
        if (!mpl_counter_expr(e->args[j], name)) return false;
    return mpl_counter_expr(e->a, name) && mpl_counter_expr(e->b, name) &&
           mpl_counter_expr(e->c, name);
}

static bool mpl_counter_body(MplStmt **body, unsigned n, CfStr name, bool up, bool *step) {
    for (unsigned i = 0; i < n; i++) {
        MplStmt *s = body[i];
        if (s->kind == MPL_S_WHILE || s->kind == MPL_S_FOR || s->kind == MPL_S_RETURN) return false;
        for (unsigned j = 0; j < s->nnames; j++)
            if (cf_str_eq(s->names[j], name)) return false;
        MplExpr *e = s->e;
        if (s->kind == MPL_S_EXPR && e->kind == MPL_E_INCDEC &&
            e->a->kind == MPL_E_VAR && cf_str_eq(e->a->text, name)) {
            if (*step || up != MPL_IS(e->text, "++")) return false;
            *step = true;
            continue;
        }
        if (!mpl_counter_expr(e, name) || !mpl_counter_expr(s->error, name) ||
            !mpl_counter_body(s->body, s->nbody, name, up, step) ||
            !mpl_counter_body(s->els, s->nels, name, up, step)) return false;
    }
    return true;
}

static bool mpl_bounded_counter(MplStmt *init, MplStmt *loop) {
    MplExpr *test = loop->e;
    if (init->kind != MPL_S_DECL || !init->decl_my || init->nnames != 1 ||
        init->text.ptr[0] != '$' || MPL_IS(init->text, "$_") || MPL_IS(init->text, "$?") ||
        !init->e || init->e->kind != MPL_E_NUM || init->e->num < 0 || init->e->num > 1073741823 ||
        test->kind != MPL_E_OP || test->a->kind != MPL_E_VAR ||
        !cf_str_eq(test->a->text, init->text)) return false;
    bool up = MPL_IS(test->text, "<") || MPL_IS(test->text, "<=");
    if (!up && !MPL_IS(test->text, ">") && !MPL_IS(test->text, ">=")) return false;
    MplExpr *end = test->b;
    if (end->kind == MPL_E_CALL && end->nargs == 1 && MPL_IS(end->text, "scalar"))
        end = end->args[0];
    /* Array lengths are bounded by element()'s index limit. */
    if (end->kind == MPL_E_NUM) {
        if (end->num < 0 || end->num > 1073741823 - MPL_IS(test->text, "<=")) return false;
    } else if (end->kind != MPL_E_VAR || end->text.ptr[0] != '@') return false;
    bool step = false;
    return mpl_counter_body(loop->body, loop->nbody, init->text, up, &step) && step;
}

/* A scalar consumed by print and an optional constant flag update cannot
 * escape. A normal dequeue must keep its value alive for later aliases. */
static bool mpl_print_queue(MplDynamic *d, MplStmt *loop) {
    MplExpr *e = loop->e;
    if (!g_unit.prog->queues || e->kind != MPL_E_ASSIGN || !MPL_IS(e->text, "=") ||
        e->a->kind != MPL_E_VAR || !e->a->num || e->a->text.ptr[0] != '$' ||
        e->b->kind != MPL_E_METHOD || !MPL_IS(e->b->text, "dequeue") || e->b->nargs ||
        e->b->a->kind != MPL_E_VAR || cf_str_eq(e->b->a->text, e->a->text) ||
        loop->nbody != 1) return false;
    MplStmt *block = loop->body[0];
    if (block->kind != MPL_S_BLOCK || !block->nbody || block->nbody > 2) return false;
    MplStmt *print = block->body[0];
    if (print->kind != MPL_S_PRINT || print->handle.len || !MPL_IS(print->text, "print") ||
        !print->e || print->e->kind != MPL_E_VAR || !cf_str_eq(print->e->text, e->a->text)) return false;
    MplExpr *flag = NULL;
    if (block->nbody == 2) {
        if (block->body[1]->kind != MPL_S_EXPR) return false;
        flag = block->body[1]->e;
        if (flag->kind != MPL_E_ASSIGN || !MPL_IS(flag->text, "=") || flag->b->kind != MPL_E_NUM ||
            flag->a->kind != MPL_E_VAR || flag->a->text.ptr[0] != '$' ||
            cf_str_eq(flag->a->text, e->a->text)) return false;
    }
    mpl_add(&d->body, mpl_fmt("while(print_queued(%s)){%s;}\n", mpl_value(d, e->b->a),
                              flag ? mpl_value(d, flag) : ""));
    return true;
}

static void mpl_statements(MplDynamic *d, MplStmt **stmts, unsigned count, bool global) {
    MplCode *out = &d->body;
    for (unsigned i = 0; i < count; i++) {
        MplStmt *s = stmts[i];
        if (global) {
            d->unit = s->unit;
            d->package = s->package;
        }
        MplExpr *e = s->e;
        switch (s->kind) {
        case MPL_S_DECL:
            if (g_unit.prog->queues && e && e->kind == MPL_E_METHOD &&
                (MPL_IS(e->text, "dequeue_nb") || MPL_IS(e->text, "dequeue")) &&
                e->nargs == 1 && e->args[0]->kind == MPL_E_NUM && e->args[0]->num == s->nnames) {
                unsigned k = d->serial++;
                mpl_add(out, mpl_fmt("V batch%u[%u];dequeue(%s,batch%u,%u,%d);\n",
                                     k, s->nnames, mpl_value(d, e->a), k, s->nnames, MPL_IS(e->text, "dequeue")));
                for (unsigned j = 0; j < s->nnames; j++) {
                    if (s->names[j].ptr[0] != '$') mpl_die(s->line, "dequeue expects scalar destinations");
                    mpl_declare(d, s->names[j], global);
                    mpl_add(out, mpl_fmt("%s=batch%u[%u];\n", mpl_name(d, s->names[j], '$'), k, j));
                }
                break;
            }
            for (unsigned j = 0; j < s->nnames; j++) {
                CfStr var = s->names[j];
                /* AUDIT[BLACK] PERL-08 (verified): declares v_x={0} before RHS; my $x=$x+1 reads 0 */
                mpl_declare(d, var, global);
                if (!e) continue;
                if (d->in_sub && e->kind == MPL_E_VAR && MPL_IS(e->text, "@_")) {
                    char sigil = var.ptr[0];
                    const char *name = mpl_name(d, var, sigil);
                    if (sigil == '$') mpl_add(out, mpl_fmt("%s=at(&a__,%u);\n", name, j));
                    else if (sigil == '%')
                        mpl_add(out, mpl_fmt("for(V j=%u;j<a__.len;j+=2)"
                                            "(*bucket(&%s,at(&a__,j),1))->value=at(&a__,j+1);\n", j, name));
                    else mpl_add(out, mpl_fmt("for(V j=%u;j<a__.len;j++)push(&%s,a__.items[j]);\n", j, name));
                    continue;
                }
                if (s->nnames == 1) mpl_initialize(d, s->text, e);
                else if (e->kind == MPL_E_LIST && j < e->nargs)
                    mpl_initialize(d, s->names[j], e->args[j]);
                else mpl_die(s->line, "expected matching initializer list");
            }
            break;
        case MPL_S_EXPR:
            if (e->kind == MPL_E_INCDEC && mpl_native_counter(d, e->a))
                mpl_add(out, mpl_fmt("%s%.*s;\n", d->native_counter, CF_STR_FMT(e->text)));
            else if (e->kind == MPL_E_ASSIGN && e->a->kind == MPL_E_VAR &&
                e->a->text.ptr[0] != '$' && MPL_IS(e->text, "="))
                mpl_initialize(d, e->a->text, e->b);
            else mpl_add(out, mpl_fmt("%s;\n", mpl_value(d, e)));
            break;
        case MPL_S_PRINT: {
            const char *stream = mpl_dyn_stream(s->handle);
            if (mpl_is_list(e)) {
                unsigned k = d->serial++;
                mpl_add(out, mpl_fmt("{Array *p%u=%s;for(V i=0;i<p%u->len;i++)output(%s,p%u->items[i]);}\n",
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
            MplCount scan;
            if (loop && mpl_print_queue(d, s)) break;
            /* Keep interactive print loops on getline. A block read can
             * otherwise wait for more input before emitting a response. */
            if (loop && mpl_count_loop(d, s, NULL, &scan) && !scan.printing && !scan.sink) {
                mpl_emit_count(d, scan, NULL, false, (CfStr){0});
                break;
            }
            bool native = loop && i && (!global || stmts[i-1]->unit == s->unit) &&
                          mpl_bounded_counter(stmts[i-1], s);
            if (native) {
                d->counter = stmts[i-1]->text;
                d->native_counter = mpl_fmt("counter%u", d->serial++);
                mpl_add(out, mpl_fmt("{V %s=%lld;\n", d->native_counter, (long long)stmts[i-1]->e->num));
            }
            if (loop) mpl_entry_hint(d, s);
            MplLoopFlag *flags = NULL;
            if (loop && e->kind == MPL_E_ASSIGN && MPL_IS(e->text, "=") &&
                e->a->kind == MPL_E_VAR && e->a->num && e->b->kind == MPL_E_READ &&
                mpl_line_body(s->body, s->nbody, e->a->text, &flags)) {
                mpl_loop_flag(&flags, e->a->text, true);
                for (MplLoopFlag *f = flags; f; f = f->next) {
                    if (!f->predicate) continue;
                    f->predicate = mpl_fmt("flag%u", d->serial++);
                    mpl_add(out, mpl_fmt("int %s=truth(%s);\n", f->predicate, mpl_name(d, f->name, '$')));
                }
                d->loop_flags = flags;
                d->borrowed_read = e->b;
                d->borrowed_name = e->a->text;
            }
            const char *cond;
            /* AUDIT[RED] PERL-14 (source): while(my $x) leaks to enclosing C scope; if(my $x) undeclared */
            if (loop && e->kind == MPL_E_ASSIGN && e->a->kind == MPL_E_VAR && e->a->num)
                mpl_declare(d, e->a->text, false);
            if (loop && (e->kind == MPL_E_READ || e->kind == MPL_E_READDIR)) cond = mpl_fmt("((v__=%s)!=0)", mpl_value(d, e));
            else if (loop && e->kind == MPL_E_ASSIGN &&
                     (e->b->kind == MPL_E_READ || e->b->kind == MPL_E_READDIR)) {
                cond = mpl_fmt("(%s!=0)", mpl_value(d, e));
            } else cond = mpl_condition(d, e);
            mpl_add(out, mpl_fmt("%s(%s){\n", loop ? "while" : "if", cond));
            mpl_statements(d, s->body, s->nbody, false);
            mpl_add(out, "}\n");
            if (loop) {
                d->loop_flags = NULL;
                d->borrowed_read = NULL;
                d->borrowed_name = (CfStr){0};
            }
            if (native) {
                mpl_add(out, mpl_fmt("%s=integer(%s);}\n", mpl_name(d, d->counter, '$'), d->native_counter));
                d->native_counter = NULL;
            }
            for (unsigned j = 0; j < s->nels; j++) {
                mpl_add(out, "else ");
                mpl_statements(d, s->els + j, 1, false);
            }
            break;
        }
        case MPL_S_FOR: {
            unsigned k = d->serial++;
            const char *items = mpl_items(d, e);
            /* The loop guard proves this load is in bounds. Reload both
             * length and storage each iteration since the body may resize it. */
            /* AUDIT[RED] PERL-15 (source): for my $x (@a) copies instead of aliasing; for (@a) shadows $_ */
            mpl_add(out, mpl_fmt("{Array *p%u=%s;for(V i%u=0;i%u<p%u->len;i%u++){V %s=p%u->items[i%u];\n",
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
            mpl_add(out, mpl_fmt("Directory %s={0};%s.root=bytes(%s);%s.stream=%s(cstr((V)%s.root));\n",
                                 fp, fp, mpl_value(d, e), fp, mpl_inode64() ? "opendir$INODE64" : "opendir", fp));
            mpl_add(out, mpl_fmt("if(!%s.stream){output(stderr,%s);release();exit(1);}\n",
                                 fp, mpl_value(d, s->error)));
            break;
        }
        case MPL_S_CLOSEDIR:
            d->dirs = true;
            mpl_add(out, mpl_fmt("closedir(%s.stream);\n", mpl_dyn_stream(s->handle)));
            break;
        case MPL_S_OPEN: {
            unsigned consumed = mpl_count_file(d, stmts+i, count-i, global, i ? stmts[i-1] : NULL);
            if (consumed) {
                i += consumed-1;
                break;
            }
            const char *fp = mpl_dyn_stream(s->handle);
            const char *mode = MPL_IS(s->text, "<") ? "r" : MPL_IS(s->text, ">") ? "w" :
                               MPL_IS(s->text, ">>") ? "a" : NULL;
            if (!mode) mpl_die(s->line, "unsupported open mode");
            mpl_add(out, mpl_fmt("FILE *%s=fopen(cstr(%s),\"%s\");\n", fp, mpl_value(d, e), mode));
            mpl_add(out, mpl_fmt("if(!%s){output(stderr,%s);release();exit(255);}\n",
                                 fp, mpl_value(d, s->error)));
            break;
        }
        case MPL_S_CLOSE: mpl_add(out, mpl_fmt("fclose(%s);\n", mpl_dyn_stream(s->handle))); break;
        default: mpl_die(s->line, "unsupported statement with dynamic values");
        }
    }
}

/* Only generate dispatchers for names used at a call site. A bounded
 * parent walk makes a cyclic @ISA fail instead of looping forever. */
static void mpl_dispatchers(MplCode *code, MplDynamic *d, MplProgram *p) {
    for (unsigned k = 0; k < d->nmethods; k++) {
        CfStr name = d->methods[k];
        mpl_add(code, mpl_fmt("static V method%u(V n,V *args){V pkg=class_name(args[0]);"
                              "for(int i=0;i<=%u;i++){\n", k, p->nbases));
        for (unsigned i = 0; i < p->nsubs; i++) {
            MplSub *sub = &p->subs[i];
            if (cf_str_eq(name, sub->name))
                mpl_add(code, mpl_fmt("if(named(pkg,%s,%zu))return sub%u(n,args);\n",
                                      mpl_quoted(sub->package), sub->package.len, i));
        }
        if (MPL_IS(name, "isa"))
            mpl_add(code, "if(n==2&&equal(bytes(pkg),bytes(args[1])))return integer(1);\n");
        for (unsigned i = 0; i < p->nbases; i++) {
            mpl_add(code, mpl_fmt("if(named(pkg,%s,%zu)){pkg=view(%s,%zu);continue;}\n",
                                  mpl_quoted(p->bases[i].name), p->bases[i].name.len,
                                  mpl_quoted(p->bases[i].parent), p->bases[i].parent.len));
        }
        mpl_add(code, "break;}\n");
        if (MPL_IS(name, "isa")) mpl_add(code, "return integer(0);}\n");
        else mpl_add(code, mpl_fmt("fprintf(stderr,\"Unknown method %%s for %%s\\n\",%s,"
                                   "cstr(class_name(args[0])));exit(255);return 0;}\n", mpl_quoted(name)));
    }
}

static void mpl_dynamic_program(MplProgram *p) {

    MplDynamic d = {0};
    mpl_native_declarations(&d.globals, p->externs);
    mpl_add(&d.globals, "static MPL_TLS V v__;\n");
    for (unsigned i = 0; i < p->nsubs; i++) {
        MplSub *sub = &p->subs[i];
        d.sub_id = i;
        d.package = sub->package;
        d.unit = sub->unit;
        d.in_sub = d.arrays = true;
        mpl_add(&d.globals, mpl_fmt("static V sub%u(V n,V *args);\n", i));
        mpl_add(&d.body, mpl_fmt("static V sub%u(V n,V *args){Array a__={args,n,n};\n", i));
        for (unsigned j = 0; !sub->inferred && j < sub->nparams; j++)
            mpl_add(&d.body, mpl_fmt("V %s=at(&a__,%u);\n", mpl_name(&d, sub->params[j], '$'), j));
        unsigned n = sub->nbody;
        d.joined = mpl_join_source(sub);
        d.buffered = false;
        if (n && sub->body[n-1]->kind == MPL_S_EXPR) {
            mpl_statements(&d, sub->body, n-1, false);
            mpl_add(&d.body, mpl_fmt("return %s;\n", mpl_value(&d, sub->body[n-1]->e)));
        } else if (d.joined) {
            MplCode outer = d.body;
            d.body = (MplCode){0};
            mpl_statements(&d, sub->body, n-1, false);
            if (d.buffered) mpl_add(&outer, "LineBuffer result={0};");
            mpl_add(&outer, d.body.data);
            d.body = outer;
            if (d.buffered) mpl_add(&d.body, "return finish_buffer(&result);\n");
            else mpl_statements(&d, sub->body+n-1, 1, false);
            d.joined = NULL;
        } else mpl_statements(&d, sub->body, n, false);
        mpl_add(&d.body, "return 0;}\n");
    }
    d.in_sub = false;
    d.package = CF_STR_LIT("main");
    MplCode subs = d.body;
    d.body = (MplCode){0};
    mpl_statements(&d, p->top, p->ntop, true);
    MplCode code = {0};
    mpl_add(&code, g_cf.no_free ? "#define MPL_NO_FREE 1\n" : "#define MPL_NO_FREE 0\n");
    if (p->threads) {
        mpl_require_stdio(0);
        d.arrays = true;
        mpl_add(&code, "#define MPL_TLS _Thread_local\nstatic void finish_jobs(void);\n#define MPL_FINISH() finish_jobs()\n");
    } else mpl_add(&code, "#define MPL_TLS\n#define MPL_FINISH() ((void)0)\n");
    mpl_add(&code, cf_target_big_endian() ? "#define MPL_WORD_SEARCH 0\n" : "#define MPL_WORD_SEARCH 1\n");
    if (!g_cf.no_simd && (g_cf.target_arch == ARCH_ARM64 || g_cf.target_arch == ARCH_X64) &&
        !(g_cf.cli_flags & (CLI_VERILOG | CLI_GPU_RUN | CLI_GPU_DUMP | CLI_DENSITY)))
        mpl_add(&code, "#define MPL_VECTOR_SEARCH 1\n");
    mpl_add(&code, mpl_values);
    if (p->externs) mpl_add(&code, mpl_native_strings);
    if (d.append) mpl_add(&code, mpl_append);
    if (d.objects) d.hashes = true;
    if (d.arrays || d.hashes) mpl_add(&code, mpl_arrays);
    if (d.hashes) mpl_add(&code, mpl_hashes);
    if (d.objects) mpl_add(&code, mpl_objects);
    if (d.dirs) {
        const char *symbol;
        unsigned offset = mpl_dir_layout(0, &symbol);
        mpl_add(&code, mpl_fmt("extern void *%s(const char *); extern int closedir(void *);"
                              "extern char *%s(void *);"
                              "typedef struct {void *stream;Str *root;const char *name;size_t name_len;} Directory;"
                              "static V read_name(Directory *dir){char *p=%s(dir->stream);"
                              "if(!p)return 0;dir->name=p+%u;dir->name_len=strlen(dir->name);return copy_bytes(dir->name,dir->name_len);}\n",
                              mpl_inode64() ? "opendir$INODE64" : "opendir", symbol, symbol, offset));
    }
    if (d.binary_io) mpl_add(&code, mpl_binary_io);
    if (d.lines) mpl_add(&code, mpl_lines);
    if (d.shell) mpl_add(&code, mpl_shell);
    if (d.command_lines) mpl_add(&code, mpl_command_lines);
    if (d.file_tests) mpl_add(&code, mpl_file_tests);
    if (d.entry_test) mpl_add(&code, mpl_entry_link);
    if (d.runtime_regex) mpl_add(&code, mpl_runtime_regex);
    if (d.spans) mpl_add(&code, mpl_spans);
    if (d.count_files) {
        /* Inlined syscalls return -1 without setting errno. */
        mpl_add(&code, g_cf.inline_syscalls ? "#define MPL_INTERRUPTED 0\n" :
                "#include <errno.h>\n#define MPL_INTERRUPTED (errno == EINTR)\n");
        mpl_add(&code, mpl_fd_reader);
    }
    if (d.count_lines) mpl_add(&code, mpl_count_lines);
    if (d.collect_lines) mpl_add(&code, mpl_collect_lines);
    if (p->queues) {
        mpl_add(&code, "#define MPL_QUEUES 1\n");
        mpl_add(&code, mpl_queues);
    }
    if (d.parallel_lines && d.format_lines) mpl_add(&code, mpl_range_turns);
    if (d.format_lines) mpl_add(&code, mpl_format_lines);
    if (p->threads || d.count_pattern) mpl_add(&code, "static MPL_TLS void *inherited_pattern;\n");
    if (d.count_pattern) mpl_add(&code, mpl_count_pattern);
    if (d.parallel_lines) {
        if (d.count_pattern) mpl_add(&code, "#define MPL_RANGE_QUERY 1\n");
        mpl_add(&code, mpl_parallel_lines);
    }
    if (p->threads) {
        mpl_add(&code, p->queues ? "#define MPL_FINISH_QUEUES() finish_queues()\n" :
                                   "#define MPL_FINISH_QUEUES() ((void)0)\n");
        mpl_add(&code, mpl_threads);
    }
    if (p->threads && d.count_pattern) mpl_add(&code, mpl_job_pattern);
    mpl_add(&code, d.globals.data);
    mpl_dispatchers(&code, &d, p);
    if (subs.len) mpl_add(&code, subs.data);
    if (d.argv)
        mpl_add(&code, "int main(int argc,char **argv){Array a_ARGV={0};"
                       "for(int i=1;i<argc;i++)push(&a_ARGV,view(argv[i],strlen(argv[i])));\n");
    else mpl_add(&code, "int main(void){\n");
    if (d.body.len) mpl_add(&code, d.body.data);
    mpl_add(&code, "release();return 0;}\n");
    cf_compile_pipeline(code.data);
}
