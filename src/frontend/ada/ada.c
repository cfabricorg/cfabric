/* Procedural Ada subset. Lower to the C frontend, with one POSIX monitor
 * per protected object and one joinable thread per task. */
#include "cfabric_ir.h"
#include "cf_vec.h"
#include <ctype.h>
#include <stdarg.h>
#include <strings.h>

typedef CF_VEC(char) Text;
typedef enum { VAR, CONST_VALUE, REF, PROC, FUNC, ENTRY, OBJECT, PROTECTED_TYPE, TASK } Kind;
typedef struct {
    CfStr name;
    Kind kind;
    int owner, arity;
    int type;  /* Protected instance -> specification. A singleton names itself. */
    size_t init_start, init_len;
    unsigned refs;
    bool defined, exported, captures_outer;
} Symbol;

typedef struct {
    const char *cursor;
    CfStr tok;
    int line, depth, loops;
    Text globals, main, initializers, *out;
    /* AUDIT[ORANGE] ADA-10 (source): fixed 1024-symbol cap (fails cleanly on overflow) */
    Symbol symbols[1024];
    int count, scope, locals, object, routine;
    bool threads, barrier;
} Parser;

/* cf_die can unwind to a library caller. Release the generated text first. */
#define fail(p, ...) do { \
    free((p)->globals.data); \
    free((p)->initializers.data); \
    free((p)->main.data); \
    cf_die((p)->line, "Ada: " __VA_ARGS__); \
} while (0)

static void emit(Parser *p, const char *fmt, ...) {
    Text *t = p->out;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) fail(p, "formatting failed");
    char *data = cf_vec_reserve(t->data, &t->capacity, t->count + n + 1, 1);
    if (!data) fail(p, "out of memory");
    t->data = data;
    va_start(ap, fmt);
    vsnprintf(data + t->count, n + 1, fmt, ap);
    va_end(ap);
    t->count += n;
}

static void insert(Parser *p, size_t start, const char *prefix) {
    size_t end = p->out->count, len = strlen(prefix);
    emit(p, "%s", prefix);
    char *left = p->out->data + start;
    memmove(left + len, left, end - start);
    memcpy(left, prefix, len);
}

static bool same(CfStr a, CfStr b) {
    return a.len == b.len && !strncasecmp(a.ptr, b.ptr, a.len);
}

static bool at(Parser *p, const char *s) {
    return same(p->tok, cf_str_cstr(s));
}

static void next(Parser *p) {
    const char *s = p->cursor;
    for (;;) {
        while (isspace((unsigned char)*s)) p->line += *s++ == '\n';
        if (*s != '-' || s[1] != '-') break;
        while (*s && *s != '\n') s++;
    }
    const char *start = s;
    if (isalpha((unsigned char)*s)) {
        while (isalnum((unsigned char)*s) || *s == '_') s++;
    } else if (isdigit((unsigned char)*s)) {
        while (isdigit((unsigned char)*s) || *s == '_') s++;
        if (*s == '#') {
            s++;
            while (isxdigit((unsigned char)*s) || *s == '_') s++;
            if (*s != '#') fail(p, "missing closing #");
            s++;
        }
    } else if (*s == '"') {
        do {
            s++;
            while (*s && *s != '"' && *s != '\n') s++;
            if (*s != '"') fail(p, "unterminated string");
            s++;
        } while (*s == '"');
    } else if (*s) {
        s += (strchr(":/<>", *s) && s[1] == '=') || (*s == '.' && s[1] == '.') ? 2 : 1;
    }
    p->tok = cf_str_between(start, s);
    p->cursor = s;
}

static bool take(Parser *p, const char *s) {
    if (!at(p, s)) return false;
    next(p);
    return true;
}

static void need(Parser *p, const char *s) {
    if (!take(p, s)) fail(p, "expected '%s', got '%.*s'", s, CF_STR_FMT(p->tok));
}

/* AUDIT[RED] ADA-05 (verified): no reserved keyword table; 'if' accepted as identifier */
static CfStr name(Parser *p) {
    CfStr id = p->tok;
    if (!isalpha((unsigned char)*id.ptr)) fail(p, "expected identifier");
    next(p);
    return id;
}

static void finish(Parser *p, CfStr id) {
    need(p, "end");
    if (same(id, p->tok)) next(p);
    else if (!at(p, ";")) fail(p, "expected end %.*s", CF_STR_FMT(id));
    need(p, ";");
}

/* AUDIT[RED] ADA-03 (verified): erases all scalar types to int64_t with no type/range checks */
static void scalar(Parser *p) {
    if (!take(p, "integer") && !take(p, "natural") && !take(p, "positive") &&
        !take(p, "long_integer") && !take(p, "long_long_integer") && !take(p, "boolean"))
        fail(p, "unsupported type '%.*s'", CF_STR_FMT(p->tok));
}

static int find(Parser *p, CfStr id, int owner) {
    for (int i = p->count; i; i--)
        if (p->symbols[i].owner == owner && same(id, p->symbols[i].name)) return i;
    return 0;
}

static int declare(Parser *p, CfStr id, Kind kind, int owner) {
    if (find(p, id, owner) > p->scope) fail(p, "duplicate '%.*s'", CF_STR_FMT(id));
    if (p->count >= 1023) fail(p, "too many declarations");
    p->symbols[++p->count] = (Symbol){ .name = id, .kind = kind, .owner = owner };
    return p->count;
}

static int resolve(Parser *p, int *receiver) {
    if (receiver) *receiver = 0;
    CfStr id = name(p);
    int i = find(p, id, 0);
    if (p->object && (!p->routine || i <= p->locals)) {
        int field = find(p, id, p->object);
        if (field) i = field;
    }
    if (i && p->symbols[i].kind == PROTECTED_TYPE)
        fail(p, "expected an instance of '%.*s'", CF_STR_FMT(id));
    if (i && p->symbols[i].kind == OBJECT) {
        if (!receiver || !at(p, ".")) fail(p, "protected objects cannot be copied");
        *receiver = i;
        need(p, ".");
        id = name(p);
        i = find(p, id, p->symbols[i].type);
        if (i && p->symbols[i].kind < PROC) fail(p, "private protected component");
    }
    if (!i) fail(p, "unknown name '%.*s'", CF_STR_FMT(id));
    Symbol *s = &p->symbols[i];
    if (p->barrier && s->owner != p->object)
        fail(p, "entry barrier must use protected state");
    if (p->object && s->kind >= PROC)
        fail(p, "calls inside protected operations are unsupported");
    if (p->object && !p->routine && !s->owner && s->kind < PROC)
        p->symbols[p->object].captures_outer = true;
    if (p->routine && i <= p->locals && !s->owner && s->kind < PROC)
        fail(p, "capture of outer variables is unsupported");
    return i;
}

static void variable(Parser *p, int i, bool write) {
    Symbol *s = &p->symbols[i];
    if (s->kind >= PROC || (write && (s->kind == CONST_VALUE ||
        (s->owner && p->symbols[p->routine].kind == FUNC))))
        fail(p, "invalid %s of '%.*s'", write ? "write" : "read", CF_STR_FMT(s->name));
    if (s->owner) emit(p, "self->");
    emit(p, s->kind == REF ? "(*v%d)" : "v%d", i);
}

static void expr(Parser *p, int min);
static void call(Parser *p, int i, int receiver) {
    Symbol *s = &p->symbols[i];
    if (s->exported) emit(p, "%.*s(", CF_STR_FMT(s->name));
    else emit(p, "f%d(", i);
    if (receiver) emit(p, "&obj%d", receiver);
    int n = 0;
    if (take(p, "(")) {
        do {
            if (n >= s->arity) fail(p, "too many arguments");
            if (n || receiver) emit(p, ",");
            if (s->refs & (1u << n)) {
                emit(p, "&");
                variable(p, resolve(p, NULL), true);
            } else expr(p, 1);
            n++;
        } while (take(p, ","));
        need(p, ")");
    }
    if (n != s->arity) fail(p, "missing arguments");
    emit(p, ")");
}

static void number(Parser *p) {
    uint64_t value = 0;
    int base = 10;
    bool based = false, digit = false;
    for (size_t i = 0; i < p->tok.len; i++) {
        int c = tolower((unsigned char)p->tok.ptr[i]);
        if (c == '#') {
            if (based) break;
            if (value < 2 || value > 16) fail(p, "invalid base");
            base = (int)value;
            based = true;
            value = 0;
            digit = false;
        } else if (c != '_') {
            int d = c >= 'a' ? c - 'a' + 10 : c - '0';
            if (d >= base || value > (uint64_t)(INT64_MAX - d) / base)
                fail(p, "invalid integer");
            value = value * base + d;
            digit = true;
        }
    }
    if (!digit) fail(p, "missing digits");
    emit(p, "%lldLL", (long long)value);
    next(p);
}

static void expr(Parser *p, int min) {
    /* AUDIT[RED] ADA-06 (verified): relational ops are left-associative; 1 < 2 < 3 accepted */
    static const struct { const char *op, *c; int precedence; } ops[] = {
        /* AUDIT[ORANGE] ADA-09 (verified): and/or lower to bitwise &/| while xor lowers to != */
        {"and","&",1}, {"or","|",1}, {"xor","!=",1},
        {"=","==",2}, {"/=","!=",2}, {"<","<",2}, {">",">",2}, {"<=","<=",2}, {">=",">=",2},
        {"+","+",3}, {"-","-",3}, {"*","*",4}, {"/","/",4}, {"rem","%",4}, {"mod",NULL,4}
    };
    if (++p->depth > 128) fail(p, "nesting too deep");
    size_t start = p->out->count;
    if (take(p, "(")) {
        emit(p, "(");
        expr(p, 1);
        need(p, ")");
        emit(p, ")");
    /* AUDIT[RED] ADA-01 (verified): unary -/+ at prec 5 above mod/rem; -7 mod 3 yields 2 not -1 */
    } else if (at(p, "-") || at(p, "+") || at(p, "not")) {
        emit(p, "(%c", at(p, "not") ? '!' : *p->tok.ptr);
        next(p);
        expr(p, 5);
        emit(p, ")");
    } else if (take(p, "true")) emit(p, "1");
    else if (take(p, "false")) emit(p, "0");
    else if (isdigit((unsigned char)*p->tok.ptr)) number(p);
    else {
        int receiver;
        int i = resolve(p, &receiver);
        if (p->symbols[i].kind == FUNC) call(p, i, receiver);
        else variable(p, i, false);
    }
    for (;;) {
        size_t k = 0;
        while (k < sizeof(ops)/sizeof(*ops) && !at(p, ops[k].op)) k++;
        if (k == sizeof(ops)/sizeof(*ops) || ops[k].precedence < min) break;
        bool and_op = at(p, "and"), or_op = at(p, "or");
        next(p);
        const char *op = ops[k].c;
        if (and_op && take(p, "then")) op = "&&";
        if (or_op && take(p, "else")) op = "||";
        /* Wrap the left operand so Ada precedence survives C lowering. */
        insert(p, start, op ? "(" : "ada_mod(");
        emit(p, "%s", op ? op : ",");
        expr(p, ops[k].precedence + 1);
        emit(p, ")");
    }
    p->depth--;
}

static void output(Parser *p) {
    if (p->object) fail(p, "text I/O inside protected operations is unsupported");
    if (take(p, "ada")) { need(p, "."); need(p, "text_io"); need(p, "."); }
    else if (take(p, "text_io")) need(p, ".");
    if (take(p, "new_line")) {
        emit(p, "printf(\"\\n\");\n");
        return;
    }
    bool line = take(p, "put_line");
    if (!line) need(p, "put");
    need(p, "(");
    /* Keep a whole line together when several tasks write concurrently.
     * Format strings are generated here, never supplied by the program. */
    emit(p, "printf(\"");
    size_t pos = p->out->count;
    emit(p, "\"");
    do {
        if (*p->tok.ptr == '"') {
            insert(p, pos, "%s");
            pos += 2;
            emit(p, ",\"");
            for (size_t j = 1; j + 1 < p->tok.len; j++) {
                char c = p->tok.ptr[j];
                if (c == '"') j++;
                if (c == '"' || c == '\\') emit(p, "\\");
                emit(p, "%c", c);
            }
            emit(p, "\"");
            next(p);
        } else {
            /* AUDIT[ORANGE] ADA-07 (verified): omits Long_Integer/Long_Long_Integer for 'Image */
            bool image = at(p, "integer") || at(p, "natural") || at(p, "positive") || at(p, "boolean");
            bool boolean = at(p, "boolean");
            if (image) { next(p); need(p, "'"); need(p, "image"); need(p, "("); }
            insert(p, pos, boolean ? "%s" : "%lld");
            pos += boolean ? 2 : 4;
            emit(p, boolean ? ",(" : ",(long long)(");
            expr(p, 1);
            if (image) need(p, ")");
            emit(p, boolean ? ")?\"TRUE\":\"FALSE\"" : ")");
        }
    } while (take(p, "&"));
    need(p, ")");
    if (line) insert(p, pos, "\\n");
    emit(p, ");\n");
}

static void statements(Parser *p);

static void loop(Parser *p) {
    int saved = p->count, scope = p->scope;
    bool range = take(p, "for"), reverse = false;
    if (range) {
        CfStr id = name(p);
        need(p, "in");
        reverse = take(p, "reverse");
        emit(p, "{int64_t lo%d=", saved);
        expr(p, 1);
        need(p, "..");
        emit(p, ",hi%d=", saved);
        expr(p, 1);
        p->scope = saved;
        int i = declare(p, id, CONST_VALUE, 0);
        /* Stop at the last value before incrementing past the type limit. */
        emit(p, ";if(lo%d<=hi%d){int64_t v%d=%s%d;while(1){\n",
             saved, saved, i, reverse ? "hi" : "lo", saved);
    } else if (take(p, "while")) {
        emit(p, "while(");
        expr(p, 1);
        emit(p, "){\n");
    } else emit(p, "while(1){\n");
    need(p, "loop");
    p->loops++;
    statements(p);
    p->loops--;
    need(p, "end");
    need(p, "loop");
    if (range) {
        int i = saved + 1;
        emit(p, "if(v%d==%s%d) break; v%d%s;}}}\n", i, reverse ? "lo" : "hi",
             saved, i, reverse ? "--" : "++");
    } else emit(p, "}\n");
    p->count = saved;
    p->scope = scope;
}

static void statements(Parser *p) {
    if (++p->depth > 128) fail(p, "nesting too deep");
    while (!at(p, "end") && !at(p, "else") && !at(p, "elsif")) {
        if (CF_DEBUG) emit(p, CF_DEBUG_MARK, 1u, (unsigned)p->line);
        if (take(p, "if")) {
            for (;;) {
                emit(p, "if(");
                expr(p, 1);
                need(p, "then");
                emit(p, "){\n");
                statements(p);
                emit(p, "}");
                if (!take(p, "elsif")) break;
                emit(p, "else ");
            }
            if (take(p, "else")) {
                emit(p, "else {\n");
                statements(p);
                emit(p, "}");
            }
            need(p, "end");
            need(p, "if");
        } else if (at(p, "for") || at(p, "while") || at(p, "loop")) loop(p);
        else if (take(p, "exit")) {
            if (!p->loops) fail(p, "exit outside loop");
            if (take(p, "when")) {
                emit(p, "if(");
                expr(p, 1);
                emit(p, ")");
            }
            emit(p, "break;\n");
        } else if (take(p, "return")) {
            if (p->symbols[p->routine].kind == FUNC) {
                emit(p, "result=");
                expr(p, 1);
                emit(p, ";");
            }
            emit(p, "goto done;\n");
        } else if (at(p, "put_line") || at(p, "put") || at(p, "new_line") ||
                   at(p, "ada") || at(p, "text_io")) output(p);
        else if (!take(p, "null")) {
            int receiver;
            int i = resolve(p, &receiver);
            if (p->symbols[i].kind == PROC || p->symbols[i].kind == ENTRY) call(p, i, receiver);
            else {
                variable(p, i, true);
                need(p, ":=");
                emit(p, "=");
                expr(p, 1);
            }
            emit(p, ";\n");
        }
        need(p, ";");
    }
    p->depth--;
}

/* Main's objects are visible to task bodies. Local objects live on the
 * calling thread's stack and are finalized on every return path. */
static void instance(Parser *p, int i, int type) {
    Symbol *spec = &p->symbols[type];
    Symbol *obj = &p->symbols[i];
    if (p->routine && spec->captures_outer)
        fail(p, "local protected initializer cannot capture outer variables");
    /* AUDIT[GREEN] ADA-12 (source): independent protected instance with mutex/condvar cleanup */
    obj->kind = OBJECT;
    obj->type = type;
    if (i != type) obj->defined = true;
    if (!p->routine) p->out = &p->globals;
    emit(p, "%sstruct protected%d obj%d;\n", p->routine ? "" : "static ", type, i);
    if (!p->routine) p->out = &p->main;
    emit(p, "{struct protected%d *self=&obj%d;\n"
            "if(pthread_mutex_init(&self->lock,0) || pthread_cond_init(&self->changed,0)) abort();\n",
            type, i);
    /* Replay the field initializers in declaration order with this receiver.
     * Earlier fields referenced by a default belong to this same instance. */
    if (spec->init_len)
        emit(p, "%.*s", (int)spec->init_len, p->initializers.data + spec->init_start);
    emit(p, "}\n");
}

static void finalize_instances(Parser *p, int base) {
    for (int i = p->count; i > base; i--) {
        if (p->symbols[i].kind == OBJECT)
            emit(p, "pthread_cond_destroy(&obj%d.changed); pthread_mutex_destroy(&obj%d.lock);\n", i, i);
    }
}

static void declaration(Parser *p, int owner) {
    int first = p->count + 1;
    /* AUDIT[ORANGE] ADA-11 (source): grouped initializer replay backtracks raw token pointers */
    do { declare(p, name(p), VAR, owner); } while (take(p, ","));
    need(p, ":");
    int type = find(p, p->tok, 0);
    if (type && p->symbols[type].kind == PROTECTED_TYPE) {
        if (p->object) fail(p, "nested protected objects are unsupported");
        next(p);
        if (at(p, ":=")) fail(p, "protected objects cannot be copied");
        need(p, ";");
        for (int i = first; i <= p->count; i++) instance(p, i, type);
        return;
    }
    bool constant = take(p, "constant");
    if (!constant || !at(p, ":=")) scalar(p);
    bool init = take(p, ":=");
    if (constant && !init) fail(p, "constant requires initializer");
    /* Elaborate private data before task activation, including expressions
     * that depend on other fields. Evaluate a grouped initializer per name. */
    CfStr start = p->tok;
    int line = p->line, last = p->count;
    p->count = first - 1;
    for (int i = first; i <= last; i++) {
        if (constant) p->symbols[i].kind = CONST_VALUE;
        if (owner) {
            emit(p, "int64_t v%d;\n", i);
            p->out = &p->initializers;
        }
        emit(p, "%sv%d=", owner ? "self->" : "int64_t ", i);
        if (init) {
            p->tok = start;
            p->cursor = start.ptr + start.len;
            p->line = line;
            expr(p, 1);
        } else emit(p, "0");
        emit(p, ";\n");
        if (owner) p->out = &p->globals;
    }
    p->count = last;
    need(p, ";");
}

static Kind operation(Parser *p) {
    if (take(p, "function")) return FUNC;
    if (take(p, "entry")) return ENTRY;
    need(p, "procedure");
    return PROC;
}

static void signature(Parser *p, Symbol *s) {
    int base = p->count;
    if (take(p, "(")) {
        do {
            int first = p->count + 1;
            do {
                if (p->count - base >= 32) fail(p, "too many parameters");
                declare(p, name(p), CONST_VALUE, 0);
            } while (take(p, ","));
            need(p, ":");
            take(p, "in");
            if (take(p, "out")) {
                if (s->kind == FUNC) fail(p, "function parameters must be in");
                for (int i = first; i <= p->count; i++) {
                    p->symbols[i].kind = REF;
                    s->refs |= 1u << (i - base - 1);
                }
            }
            scalar(p);
        } while (take(p, ";"));
        need(p, ")");
    }
    s->arity = p->count - base;
    if (s->kind == FUNC) { need(p, "return"); scalar(p); }
}

static void threads(Parser *p) {
    if (g_cf.target_arch == ARCH_WASM || (g_cf.cli_flags & (CLI_VERILOG | CLI_BARE_METAL)))
        fail(p, "tasks and protected objects require a native POSIX target");
    if (!p->threads) emit(p, "#include <pthread.h>\n#include <stdlib.h>\n");
    p->threads = true;
}

static void body(Parser *p, int i) {
    Symbol *s = &p->symbols[i];
    if (s->defined) fail(p, "duplicate body");
    s->defined = true;
    p->routine = i;
    p->locals = p->count;
    p->scope = p->count;
    if (s->kind == TASK) emit(p, "static void *f%d(void *arg){\n", i);
    else {
        Symbol sig = { .kind = s->kind };
        signature(p, &sig);
        /* AUDIT[RED] ADA-04 (verified): conformance checks only (arity, refs), not names/types/modes */
        if (s->owner && (sig.arity != s->arity || sig.refs != s->refs))
            fail(p, "protected operation signature mismatch");
        s->arity = sig.arity;
        s->refs = sig.refs;
        if (s->exported) emit(p, "int64_t %.*s(", CF_STR_FMT(s->name));
        else emit(p, "static %s f%d(", s->kind == FUNC ? "int64_t" : "void", i);
        if (s->owner) emit(p, "struct protected%d *self", s->owner);
        for (int j = 0; j < sig.arity; j++)
            emit(p, "%sint64_t %sv%d", j || s->owner ? "," : "",
                 sig.refs & (1u << j) ? "*" : "", p->scope + j + 1);
        emit(p, sig.arity || s->owner ? "){\n" : "void){\n");
        /* AUDIT[RED] ADA-02 (verified): missing return silently falls through returning 0 */
        if (s->kind == FUNC) emit(p, "int64_t result=0;\n");
    }
    /* All returns go through done. A guard is checked under the same lock
     * as its update, including after spurious wakeups or a competing call. */
    int obj = s->owner;
    if (obj) emit(p, "pthread_mutex_lock(&self->lock);\n");
    if (s->kind == ENTRY) {
        need(p, "when");
        emit(p, "while(!(");
        p->barrier = true;
        expr(p, 1);
        p->barrier = false;
        emit(p, ")) pthread_cond_wait(&self->changed,&self->lock);\n");
    }
    need(p, "is");
    while (!at(p, "begin")) declaration(p, 0);
    need(p, "begin");
    statements(p);
    finish(p, s->name);
    emit(p, "done:;\n");
    if (obj) {
        if (s->kind != FUNC) emit(p, "pthread_cond_broadcast(&self->changed);\n");
        emit(p, "pthread_mutex_unlock(&self->lock);\n");
    }
    finalize_instances(p, p->locals);
    if (s->kind == FUNC) emit(p, "return result;\n");
    if (s->kind == TASK) emit(p, "return 0;\n");
    emit(p, "}\n");
    p->count = p->scope;
    p->locals = p->scope = p->routine = 0;
}

static void protected_object(Parser *p) {
    threads(p);
    bool defining = take(p, "body");
    bool is_type = !defining && take(p, "type");
    CfStr id = name(p);
    int obj = defining ? find(p, id, 0) : declare(p, id, is_type ? PROTECTED_TYPE : OBJECT, 0);
    Symbol *spec = &p->symbols[obj];
    if (!obj || (spec->kind != PROTECTED_TYPE && spec->kind != OBJECT) || spec->defined)
        fail(p, "expected declared protected object or type");
    need(p, "is");
    p->object = obj;
    if (!defining) {
        emit(p, "struct protected%d {pthread_mutex_t lock; pthread_cond_t changed;\n", obj);
        while (!at(p, "private") && !at(p, "end")) {
            Kind k = operation(p);
            int i = declare(p, name(p), k, obj);
            p->scope = p->count;
            signature(p, &p->symbols[i]);
            p->count = p->scope;
            p->scope = 0;
            need(p, ";");
        }
        spec->init_start = p->initializers.count;
        if (take(p, "private")) while (!at(p, "end")) declaration(p, obj);
        spec->init_len = p->initializers.count - spec->init_start;
        emit(p, "};\n");
        if (!is_type) instance(p, obj, obj);
    } else {
        p->symbols[obj].defined = true;
        while (!at(p, "end")) {
            Kind k = operation(p);
            int i = find(p, name(p), obj);
            if (!i || p->symbols[i].kind != k) fail(p, "undeclared protected operation");
            body(p, i);
        }
    }
    finish(p, id);
    p->object = 0;
}

static void context(Parser *p) {
    while (take(p, "with") || take(p, "use")) {
        do {
            name(p);
            while (take(p, ".")) name(p);
        } while (take(p, ","));
        need(p, ";");
    }
}

static void program(Parser *p) {
    CfStr id = name(p);
    need(p, "is");
    p->out = &p->main;
    emit(p, "int main(void){\n");
    while (!at(p, "begin")) {
        p->out = &p->globals;
        if (take(p, "protected")) protected_object(p);
        else if (take(p, "task")) {
            threads(p);
            if (take(p, "body")) {
                int i = find(p, name(p), 0);
                if (!i || p->symbols[i].kind != TASK) fail(p, "undeclared task");
                body(p, i);
            } else {
                declare(p, name(p), TASK, 0);
                need(p, ";");
            }
        } else if (at(p, "function") || at(p, "procedure")) {
            Kind k = operation(p);
            body(p, declare(p, name(p), k, 0));
        } else {
            p->out = &p->main;
            declaration(p, 0);
        }
    }
    need(p, "begin");
    p->out = &p->main;
    for (int i = 1; i <= p->count; i++) {
        Symbol *s = &p->symbols[i];
        if (s->kind >= PROC && !s->defined)
            fail(p, "missing body for '%.*s'", CF_STR_FMT(s->name));
        if (s->kind == TASK)
            emit(p, "pthread_t t%d; if(pthread_create(&t%d,0,f%d,0)) abort();\n", i, i, i);
    }
    statements(p);
    finish(p, id);
    emit(p, "done:;\n");
    for (int i = 1; i <= p->count; i++)
        if (p->symbols[i].kind == TASK) emit(p, "if(pthread_join(t%d,0)) abort();\n", i);
    finalize_instances(p, 0);
    emit(p, "return 0;}\n");
}

void ada_compile_pipeline(const char *source) {
    Parser parser = { .cursor = source, .line = 1 };
    Parser *p = &parser;
    p->out = &p->globals;
    emit(p, "#include <stdint.h>\n#include <stdio.h>\n"
                /* AUDIT[ORANGE] ADA-08 (source): ada_mod lacks zero-divisor and INT64_MIN % -1 guard */
            "static int64_t ada_mod(int64_t a,int64_t b){int64_t r=a%%b;"
            "return r && ((r<0)!=(b<0)) ? r+b : r;}\n");
    next(p);
    context(p);
    while (take(p, "function")) {
        int i = declare(p, name(p), FUNC, 0);
        p->symbols[i].exported = true;
        body(p, i);
        context(p);
    }
    if (take(p, "procedure")) program(p);
    else if (!p->count) fail(p, "expected procedure or function");
    if (p->tok.len) fail(p, "unexpected '%.*s'", CF_STR_FMT(p->tok));
    p->out = &p->globals;
    if (p->main.data) emit(p, "%s", p->main.data);
    free(p->initializers.data);
    free(p->main.data);
    cf_compile_pipeline(p->globals.data);
    free(p->globals.data);
}
