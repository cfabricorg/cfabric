#include "micro_common.h"
#include "cfabric_ir.h"

#include <stdarg.h>

/* MicroJava -> C. Index the classes and signatures before emitting any bodies:
 * a receiver's declared type determines which members are visible, while its
 * runtime class selects the implementation of an overridden method. */
enum { J_CLASSES = 128, J_MEMBERS = 1024, J_PARAMS = 16, J_TOKENS = 65536, J_DEPTH = 128 };
enum {
    J_VOID = 0, J_INT = -1, J_LONG = -2, J_BOOL = -3, J_CHAR = -4,
    J_FLOAT = -5, J_DOUBLE = -6, J_STRING = -7, J_BYTE = -8, J_SHORT = -9,
    J_EXCEPTION = -10, J_LINKER = -11, J_LOOKUP = -12, J_HANDLE = -13,
    J_ARENA = -14, J_ADDRESS = -15, J_UNKNOWN = -16
}; /* Positive types index classes. */

typedef struct { CfStr text; int line, match, unit, package; } JToken;
typedef struct { int name, type, extra; bool fixed, written; } JVar;
typedef struct {
    int name, parent, body, ctor, interfaces;
    bool fixed, iface, functional;
    bool bases[J_CLASSES + 1];
} JClass;
typedef struct {
    int owner, name, type, body, count;
    bool shared, fixed, method, ctor, override, assigned, initialized, initializing;
    JVar params[J_PARAMS];
} JMember;
typedef struct {
    int type;
    const char *code;
    bool writable;
    int binding; /* local slot + 1 for effective-final checks */
    int blank; /* blank final field assignable in its constructor */
    bool exact; /* MethodHandle.invokeExact has a fixed result carrier */
} JValue;

typedef struct {
    int start, label;
    bool loop;
} JTarget;

typedef struct JCleanup {
    struct JCleanup *outer;
    int id, targets;
    unsigned char exits[J_DEPTH + 1];
} JCleanup;

static JToken tokens[J_TOKENS + 4];
static JClass classes[J_CLASSES + 1];
static JMember members[J_MEMBERS + 1];
static JVar locals[MAX_LOCALS];
static struct {
    MicroBuf *out;
    int pos, nclass, nmember, nlocal, entry, owner, method, handler;
    int depth, temp, argv, targets, ntokens, nlambda, ncapture;
    bool arrows;
    JCleanup *cleanup;
    JTarget target[J_DEPTH + 1];
    bool arrays;
    bool objects, exceptions, strings, ffm, wrapper, concat, static_init;
    size_t used;
} j;

/* Expression text is consumed at the end of each statement. */
static char expr_text[256 * 1024];
#define JERR(at, ...) cf_die(tokens[at].line, __VA_ARGS__)
#define NAME(at) CF_STR_FMT(tokens[at].text)
#define OUT(...) mb_printf(j.out, __VA_ARGS__)

static const char *format(const char *fmt, ...) {
    char *start = expr_text + j.used;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(start, sizeof(expr_text) - j.used, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof(expr_text) - j.used)
        JERR(j.pos, "Java expression too large");
    j.used += (size_t)n + 1;
    return start;
}

static bool at(int pos, const char *s) {
    return cf_str_eq(tokens[pos].text, cf_str_cstr(s));
}

static bool same(int a, int b) {
    return cf_str_eq(tokens[a].text, tokens[b].text);
}

static bool take(const char *s) {
    if (!at(j.pos, s)) return false;
    j.pos++;
    return true;
}

static void expect(const char *s) {
    if (!take(s)) JERR(j.pos, "Java: expected '%s', got '%.*s'", s, NAME(j.pos));
}

static bool identifier(int pos) {
    unsigned char c = (unsigned char)*tokens[pos].text.ptr;
    return isalpha(c) || c == '_' || c == '$';
}

static int name(void) {
    if (!identifier(j.pos)) JERR(j.pos, "Java: expected a name, got '%.*s'", NAME(j.pos));
    return j.pos++;
}

static void tokenize(const char *p, int unit) {
    int n = j.ntokens, line = 1, open = 0;
    bool plus = false, strings = false;
    while (*p) {
        if (isspace((unsigned char)*p)) { line += *p++ == '\n'; continue; }
        if (*p == '/' && p[1] == '/') {
            while (*p && *p != '\n') p++;
            continue;
        }
        if (*p == '/' && p[1] == '*') {
            p += 2;
            while (*p && !(*p == '*' && p[1] == '/')) line += *p++ == '\n';
            if (!*p) cf_die(line, "unclosed Java comment");
            p += 2;
            continue;
        }
        const char *start = p;
        char c = *p++;
        if (isalpha((unsigned char)c) || c == '_' || c == '$') {
            while (isalnum((unsigned char)*p) || *p == '_' || *p == '$') p++;
        } else if (isdigit((unsigned char)c)) {
            while (isalnum((unsigned char)*p) || *p == '.' || *p == '_') p++;
        } else if (c == '"' || c == '\'') {
            while (*p && *p != c && *p != '\n') {
                if (*p == '\\' && p[1]) p++;
                p++;
            }
            if (*p != c) cf_die(line, "unclosed Java literal");
            p++;
        } else if (c == '-' && *p == '>') {
            p++;
            j.arrows = j.objects = true;
        } else if ((*p == '=' && strchr("=!-+*/%<>&|^", c)) ||
                   (*p == c && strchr("+-&|<>", c))) {
            p++;
            if ((c == '<' || c == '>') && p[-1] == c && *p == '=') p++;
        }
        if (++n > J_TOKENS) cf_die(line, "too many Java tokens");
        tokens[n] = (JToken){cf_str_between(start, p), line, 0, unit, 0};
        if (strchr("([{", c)) {
            tokens[n].match = open;
            open = n;
        } else if (strchr(")]}", c)) {
            if (!open || *tokens[open].text.ptr != (c == ')' ? '(' : c - 2))
                cf_die(line, "unmatched '%c' in Java source", c);
            int prev = tokens[open].match;
            tokens[open].match = n;
            tokens[n].match = open;
            open = prev;
        }
        if (at(n, "new") && !at(n - 1, "throw")) j.objects = true;
        if (at(n, "throw") || at(n, "catch") || at(n, "finally")) j.exceptions = true;
        if (at(n, "assert") && g_cf.java_assertions) j.exceptions = j.strings = true;
        if (at(n, "Linker")) j.ffm = true;
        if (at(n, "+")) plus = true;
        if (c == '"' || (at(n - 1, "String") && c != '[')) strings = true;
    }
    if (open) JERR(open, "unclosed '%.*s' in Java source", NAME(open));
    j.strings |= plus && strings;
    for (int i = 1; i <= 3; i++) tokens[n + i] = (JToken){cf_str(p, 0), line, 0, unit, 0};
    j.ntokens = n;
}

#include "micro_java_packages.inc"

static int type_at(int token) {
    static const char *const types[] = {
        "void", "int", "long", "boolean", "char", "float", "double", "String", "byte", "short"
    };
    for (size_t i = 0; i < sizeof(types) / sizeof(*types); i++)
        if (at(token, types[i])) return -(int)i;
    int c = class_id(token);
    return c ? c : J_UNKNOWN;
}

/* Subtract a stride larger than the scalar/class type range per rank. */
enum { J_DIM = 256, J_MAX_RANK = 8 };
static bool is_array(int type) { return type <= -J_DIM + J_CLASSES; }

static int array_type(int type) {
    if (type == J_VOID || type <= -J_DIM * J_MAX_RANK + J_CLASSES)
        JERR(j.pos, "invalid or excessively nested Java array");
    return type - J_DIM;
}

static const char *ctype(int type) {
    if (is_array(type)) return "JArray *";
    switch (type) {
    case J_VOID: return "void";
    case J_BOOL: return "bool";
    case J_LONG: return "long long";
    case J_BYTE: return "signed char";
    case J_SHORT: return "short";
    case J_CHAR: return "unsigned short";
    case J_DOUBLE: return "double";
    case J_FLOAT: return "float";
    case J_ADDRESS: case J_STRING: case J_EXCEPTION: return "const char *";
    case J_INT: return "int";
    default: return "JObject *";
    }
}

static int read_type(void) {
    if (at(j.pos, "const")) JERR(j.pos, "Java uses 'final' for constants");
    int type = type_at(j.pos);
    if (type == J_UNKNOWN) JERR(j.pos, "unsupported Java type '%.*s'", NAME(j.pos));
    j.pos++;
    while (at(j.pos, "[") && at(j.pos + 1, "]")) {
        type = array_type(type);
        j.pos += 2;
    }
    return type;
}

static bool derives(int child, int parent) {
    return child > 0 && parent > 0 && (child == parent || classes[child].bases[parent]);
}

static int declared(int c, int token, bool method) {
    for (int i = 1; i <= j.nmember; i++) {
        JMember *m = &members[i];
        if (m->owner == c && !m->ctor && m->method == method && same(m->name, token)) return i;
    }
    return 0;
}

/* Class methods take precedence over interface defaults. Among inherited
 * declarations, prefer the one from the most specific interface. */
static int inherited(int c, int token, bool method) {
    for (int p = classes[c].parent; p; p = classes[p].parent) {
        int id = declared(p, token, method);
        if (id) return id;
    }
    int best = 0;
    for (int i = 1; i <= j.nmember; i++) {
        JMember *m = &members[i];
        if (m->method != method || (method && m->shared) || !classes[m->owner].iface ||
            !classes[c].bases[m->owner] || !same(m->name, token)) continue;
        if (!best || derives(m->owner, members[best].owner)) best = i;
        else if (!derives(members[best].owner, m->owner)) {
            if (m->body && members[best].body)
                JERR(token, "conflicting Java interface defaults for '%.*s'", NAME(token));
            if (m->body) best = i;
        }
    }
    return best;
}

static int lookup(int c, int token, bool method) {
    int id = declared(c, token, method);
    return id ? id : inherited(c, token, method);
}

/* A functional interface has exactly one distinct abstract method, after
 * removing overrides and duplicate declarations inherited through diamonds. */
static int functional_method(int c) {
    if (c <= 0 || !classes[c].iface) return 0;
    int result = 0;
    for (int i = 1; i <= j.nmember; i++) {
        JMember *m = &members[i];
        if (!m->method || m->shared || m->body || !derives(c, m->owner)) continue;
        if (lookup(c, m->name, true) != i) continue;
        if (result) return 0;
        result = i;
    }
    return result;
}

static void check_signature(int id, int base) {
    JMember *m = &members[id], *b = &members[base];
    if (b->fixed) JERR(m->name, "cannot override final method '%.*s'", NAME(m->name));
    if (b->shared != m->shared || b->type != m->type || b->count != m->count)
        JERR(m->name, "incompatible Java override");
    for (int k = 0; k < m->count; k++)
        if (b->params[k].type != m->params[k].type) JERR(m->name, "incompatible Java override");
}

static void modifiers(bool *shared, bool *fixed, bool *override) {
    while (true) {
        if (take("public") || take("private") || take("protected")) continue;
        if (take("static")) *shared = true;
        else if (take("final")) *fixed = true;
        else if (take("@")) { expect("Override"); *override = true; }
        else break;
    }
}

static void index_class(int c) {
    j.pos = classes[c].body + 1;
    while (!take("}")) {
        if (take(";")) continue;
        if (j.nmember == J_MEMBERS) JERR(j.pos, "too many Java members");
        JMember *m = &members[++j.nmember];
        *m = (JMember){.owner = c};
        bool default_method = classes[c].iface && take("default");
        modifiers(&m->shared, &m->fixed, &m->override);
        if (classes[c].iface) {
            if (take("default")) default_method = true;
            take("abstract");
        }
        m->ctor = same(j.pos, classes[c].name) && at(j.pos + 1, "(");
        if (!m->ctor) m->type = read_type();
        m->name = name();
        m->method = take("(");
        if (m->ctor) {
            if (classes[c].iface) JERR(m->name, "interface cannot have a constructor");
            if (classes[c].ctor) JERR(m->name, "overloaded Java constructors are not supported");
            classes[c].ctor = j.nmember;
        }
        for (int k = 1; k < j.nmember; k++) {
            JMember *prev = &members[k];
            if (prev->owner == c && prev->method == m->method && same(prev->name, m->name))
                JERR(m->name, "duplicate or overloaded Java member '%.*s'", NAME(m->name));
        }
        if (!m->method) {
            if (classes[c].iface) m->shared = m->fixed = true;
            if (take("=")) {
                m->body = j.pos;
                while (tokens[j.pos].text.len && !at(j.pos, ";") && !at(j.pos, "}")) {
                    if (at(j.pos, "{")) j.pos = tokens[j.pos].match;
                    j.pos++;
                }
            }
            if (m->shared) j.wrapper = true;
            if (m->shared && m->fixed && !m->body) JERR(m->name, "static final field needs an initializer");
            expect(";");
            continue;
        }
        bool entry = m->shared && at(m->name, "main") && !tokens[m->name].unit;
        if (entry) {
            if (j.entry) JERR(m->name, "multiple Java entry points");
            j.entry = j.nmember;
            m->type = J_INT; /* Preserve legacy int main and return 0 examples. */
            if (!at(j.pos, ")")) {
                take("final");
                expect("String"); expect("["); expect("]"); j.argv = name();
            }
        } else if (!at(j.pos, ")")) {
            do {
                if (m->count == J_PARAMS) JERR(j.pos, "too many Java parameters");
                JVar *v = &m->params[m->count++];
                v->fixed = take("final");
                v->type = read_type();
                v->name = name();
            } while (take(","));
        }
        expect(")");
        if (take("throws")) { do { name(); } while (take(",")); }
        if (classes[c].iface && !m->shared && !default_method) {
            expect(";");
            continue;
        }
        m->body = j.pos;
        expect("{");
        j.pos = tokens[m->body].match + 1;
    }
}

static void index_unit(JUnit *u) {
    j.pos = u->first;
    while (j.pos <= u->last) {
        if (take(";")) continue;
        if (j.nclass == J_CLASSES) JERR(j.pos, "too many Java classes");
        JClass c = {0};
        bool shared = false, override = false;
        if (at(j.pos, "@") && at(j.pos + 1, "FunctionalInterface")) {
            j.pos += 2;
            c.functional = true;
        }
        modifiers(&shared, &c.fixed, &override);
        c.iface = take("interface");
        if (!c.iface) expect("class");
        c.name = name();
        for (int k = 1; k <= j.nclass; k++)
            if (same(classes[k].name, c.name) && package_of(classes[k].name) == package_of(c.name))
                JERR(c.name, "duplicate Java class");
        if (!c.iface && take("extends")) c.parent = name();
        if (take(c.iface ? "extends" : "implements")) {
            c.interfaces = j.pos;
            do { name(); } while (take(","));
        }
        c.body = j.pos;
        expect("{");
        j.pos = tokens[c.body].match + 1;
        classes[++j.nclass] = c;
    }
}

static void index_program(void) {
    for (int i = 0; i < files.count; i++) index_unit(&units[i]);
    for (int c = 1; c <= j.nclass; c++) {
        JClass *cl = &classes[c];
        if (cl->parent) {
            int base = class_id(cl->parent);
            if (!base || classes[base].fixed || classes[base].iface)
                JERR(cl->parent, "unknown or invalid superclass '%.*s'", NAME(cl->parent));
            cl->parent = base;
            cl->bases[base] = true;
        }
        for (int p = cl->interfaces; p && p < cl->body; p += 2) {
            int base = class_id(p);
            if (!base || !classes[base].iface) JERR(p, "expected Java interface '%.*s'", NAME(p));
            if (cl->bases[base]) JERR(p, "duplicate Java interface");
            cl->bases[base] = true;
        }
    }
    for (int k = 1; k <= j.nclass; k++)
        for (int c = 1; c <= j.nclass; c++)
            if (classes[c].bases[k])
                for (int b = 1; b <= j.nclass; b++) classes[c].bases[b] |= classes[k].bases[b];
    for (int c = 1; c <= j.nclass; c++) {
        if (classes[c].bases[c]) JERR(classes[c].name, "cyclic Java inheritance");
        index_class(c);
    }
    for (int i = 1; i <= j.nmember; i++) {
        JMember *m = &members[i];
        if (!m->method || m->ctor) continue;
        int base = inherited(m->owner, m->name, true);
        if (base) check_signature(i, base);
        else if (m->override) JERR(m->name, "no inherited method to override");
        if (!classes[m->owner].iface || m->shared) continue;
        for (int c = 1; c <= j.nclass; c++) {
            if (classes[c].iface || !derives(c, m->owner)) continue;
            int impl = lookup(c, m->name, true);
            if (!impl || !members[impl].body)
                JERR(classes[c].name, "missing implementation of '%.*s'", NAME(m->name));
            check_signature(impl, i);
        }
    }
    for (int c = 1; c <= j.nclass; c++) {
        if (classes[c].functional && !functional_method(c))
            JERR(classes[c].name, "expected a functional Java interface");
    }
    /* An unused String[] parameter must not add heap code to HLS kernels. */
    bool used = false;
    for (int i = 1; tokens[i].text.len; i++) {
        if (at(i, "[") && i != j.argv - 2) j.arrays = true;
        if (j.argv && i != j.argv && same(j.argv, i)) used = true;
    }
    if (!used) j.argv = 0;
    else {
        members[j.entry].params[0] = (JVar){.name = j.argv, .type = array_type(J_STRING)};
        members[j.entry].count = 1;
        j.arrays = true;
    }
    j.exceptions |= j.arrays;
    j.wrapper |= j.objects || j.exceptions || j.strings;
}

static JVar *local(int token) {
    for (int i = j.nlocal - 1; i >= 0; i--)
        if (same(locals[i].name, token)) return &locals[i];
    return NULL;
}

static void bind(JVar v) {
    if (j.nlocal == MAX_LOCALS) JERR(v.name, "too many Java locals");
    if (local(v.name)) JERR(v.name, "duplicate Java local '%.*s'", NAME(v.name));
    locals[j.nlocal++] = v;
}

static JValue value(int type, const char *code) {
    return (JValue){.type = type, .code = code};
}

static JValue expression(int prec);
static void statement(void);
static void loop_body(void);
static void block(void);
static void initialize_field(int id);

#include "micro_java_ffm.inc"

static void check_type(int expected, int actual, int pos) {
    if (expected == actual || derives(actual, expected)) return;
    if (expected <= J_INT && expected >= J_SHORT && expected != J_STRING &&
        actual <= J_INT && actual >= J_SHORT && actual != J_STRING &&
        expected != J_BOOL && actual != J_BOOL) return;
    JERR(pos, "incompatible Java types");
}

static const char *propagate(void) {
    if (j.static_init) return "goto failed;";
    if (j.handler) return format("goto catch%d;", j.handler);
    return members[j.method].type == J_VOID ? "return;" : "return 0;";
}

enum {
    J_THROWABLE = 1, J_CHECKED, J_RUNTIME, J_ARGUMENT, J_STATE, J_ARITHMETIC,
    J_NULL, J_BOUNDS, J_UNSUPPORTED, J_ARRAY_BOUNDS, J_NEGATIVE_SIZE,
    J_ERROR, J_ASSERTION
};

#include "micro_java_lambda.inc"
#include "micro_java_arrays.inc"

/* A throw is an abrupt completion. Check it at the call itself, including
 * inside a return, a larger expression, or a short-circuited condition. */
static JValue call(int id, int construct, const char *receiver, bool direct) {
    JMember *m = &members[id];
    int type = construct ? construct : m->type;
    const char *args = receiver ? receiver : "";
    int n = 0;
    expect("(");
    if (!at(j.pos, ")")) {
        do {
            if (n >= m->count) JERR(j.pos, "too many Java arguments");
            JValue arg = target_expression(m->params[n].type);
            check_type(m->params[n++].type, arg.type, j.pos);
            args = format("%s%s%s", args, *args ? ", " : "", arg.code);
        } while (take(","));
    }
    expect(")");
    if (n != m->count) JERR(j.pos, "missing Java argument");
    const char *code;
    if (construct) code = format("jn%d(%s)", construct, args);
    else if (m->ctor) code = format("jc%d(%s)", m->owner, args);
    else code = format("j%c%d(%s)", direct || m->shared ? 'm' : 'v', id, args);
    if (j.exceptions) {
        if (type != J_VOID) return checked(type, code);
        code = format("({ %s; if (je) %s (void)0; })", code, propagate());
    }
    return value(type, code);
}

static JValue member(int c, int token, const char *receiver, bool direct) {
    bool method = at(j.pos, "(");
    int id = lookup(c, token, method);
    if (!id) JERR(token, "unknown Java member '%.*s'", NAME(token));
    JMember *m = &members[id];
    if (!m->shared && !receiver) JERR(token, "instance member '%.*s' requires an object", NAME(token));
    if (method) return call(id, 0, m->shared ? NULL : receiver, direct);
    if (j.static_init && m->shared && m->body) initialize_field(id);
    const char *code = m->shared ? format("jf%d", id) : format("(%s)->jf%d", receiver, id);
    JValue v = value(m->type, code);
    v.writable = !m->fixed;
    if (m->fixed && !m->body && !m->assigned && members[j.method].ctor &&
        m->owner == j.owner && receiver && !strcmp(receiver, "self")) v.blank = id;
    return v;
}

static void writable(JValue v, int pos) {
    if (v.blank && at(pos, "=")) { members[v.blank].assigned = true; return; }
    if (v.binding) locals[v.binding - 1].written = true;
    if (!v.writable) JERR(pos, "cannot modify a final variable or non-variable expression");
}

static JValue primary(void) {
    int t = j.pos;
    const char *self = members[j.method].shared ? NULL : "self";
    unsigned char first = (unsigned char)*tokens[t].text.ptr;
    if (take("(")) {
        int type = type_at(j.pos);
        if (type < J_VOID && type >= J_SHORT && at(j.pos + 1, ")")) {
            j.pos += 2;
            JValue v = expression(13);
            if (v.exact && type != v.type) JERR(t, "wrong invokeExact return type");
            check_type(type, v.type, t);
            return value(type, format("((%s)(%s))", ctype(type), v.code));
        }
        JValue v = expression(1);
        expect(")");
        return v;
    }
    if (take("!") || take("-") || take("+") || take("~") || take("++") || take("--")) {
        JValue v = expression(13);
        if (is_array(v.type)) JERR(t, "invalid Java array operation");
        if (tokens[t].text.len == 2) writable(v, t);
        return value(at(t, "!") ? J_BOOL : v.type, format("(%.*s%s)", NAME(t), v.code));
    }
    if (take("new")) {
        int token = name();
        int c = type_at(token);
        if (c != J_UNKNOWN && at(j.pos, "[")) return new_array(c);
        if (c <= 0) JERR(t, "unknown Java class '%.*s'", NAME(t + 1));
        if (classes[c].iface) JERR(t, "cannot instantiate Java interface");
        return call(classes[c].ctor, c, NULL, true);
    }
    if (take("true") || take("false")) return value(J_BOOL, at(t, "true") ? "1" : "0");
    if (first == '"' || first == '\'' || isdigit(first)) {
        CfStr s = tokens[j.pos++].text;
        int type = first == '"' ? J_STRING : first == '\'' ? J_CHAR : J_INT;
        if (type == J_INT) {
            char last = s.ptr[s.len - 1];
            if (last == 'L' || last == 'l') type = J_LONG;
            else if (memchr(s.ptr, '.', s.len)) type = last == 'f' || last == 'F' ? J_FLOAT : J_DOUBLE;
        }
        return value(type, format("%.*s", NAME(t)));
    }
    if (take("this") || take("super")) {
        if (!self) JERR(t, "no 'this' or 'super' in a static method");
        if (at(t, "this")) return value(j.owner, self);
        int base = classes[j.owner].parent;
        if (!base) JERR(t, "no Java superclass");
        expect(".");
        return member(base, name(), self, true);
    }
    name();
    JVar *v = local(t);
    if (v && !at(j.pos, "(")) {
        if (v->type == J_HANDLE) return invoke(v->extra);
        if (v->type == J_ARENA) return arena_string();
        if (v->type == J_EXCEPTION) {
            expect("."); expect("getMessage"); expect("("); expect(")");
            return value(J_STRING, format("v%d", v->name));
        }
        if (v->type == J_LOOKUP || v->type == J_LINKER) JERR(t, "unsupported Java foreign operation");
        JValue result = value(v->type, format("v%d", v->name));
        result.binding = (int)(v - locals) + 1;
        result.writable = !v->fixed;
        return result;
    }
    int c = class_id(t);
    if (c && take(".")) return member(c, name(), NULL, true);
    return member(j.owner, t, self, false);
}

static int precedence(int t) {
    if (at(t, "=") || at(t, "+=") || at(t, "-=") || at(t, "*=") || at(t, "/=") ||
        at(t, "%=") || at(t, "&=") || at(t, "|=") || at(t, "^=") || at(t, "<<=") || at(t, ">>=")) return 1;
    if (at(t, "?")) return 2;
    if (at(t, "||")) return 3;
    if (at(t, "&&")) return 4;
    if (at(t, "|")) return 5;
    if (at(t, "^")) return 6;
    if (at(t, "&")) return 7;
    if (at(t, "==") || at(t, "!=")) return 8;
    if (at(t, "<") || at(t, ">") || at(t, "<=") || at(t, ">=")) return 9;
    if (at(t, "<<") || at(t, ">>")) return 10;
    if (at(t, "+") || at(t, "-")) return 11;
    if (at(t, "*") || at(t, "/") || at(t, "%")) return 12;
    return 0;
}

static const char *as_string(JValue v) {
    switch (v.type) {
    case J_STRING: return v.code;
    case J_BOOL: return format("((%s) ? \"true\" : \"false\")", v.code);
    case J_INT: case J_LONG: case J_SHORT: case J_BYTE: return format("jnum((long long)(%s))", v.code);
    default: JERR(j.pos, "unsupported Java string conversion");
    }
}

static JValue expression(int prec) {
    if (++j.depth > 128) JERR(j.pos, "Java expression nested too deeply");
    JValue a = primary();
    while (at(j.pos, "[") || at(j.pos, ".")) {
        if (take("[")) {
            if (!is_array(a.type)) JERR(j.pos, "expected a Java array");
            JValue index = expression(1);
            expect("]");
            a = subscript(a, index);
            continue;
        }
        expect(".");
        if (is_array(a.type)) {
            expect("length");
            a = checked(J_INT, format("jlength(%s)", a.code));
            continue;
        }
        if (a.type <= 0) JERR(j.pos, "unsupported Java receiver");
        a = member(a.type, name(), a.code, false);
    }
    if (take("++") || take("--")) {
        if (is_array(a.type)) JERR(j.pos, "invalid Java array operation");
        writable(a, j.pos - 1);
        a = value(a.type, format("(%s%.*s)", a.code, NAME(j.pos - 1)));
    }
    while (precedence(j.pos) >= prec) {
        int op = j.pos++, p = precedence(op);
        if (p == 1) writable(a, op);
        if (is_array(a.type) && !at(op, "=") && !at(op, "==") && !at(op, "!="))
            JERR(op, "invalid Java array operation");
        if (p == 2) {
            JValue yes = expression(1);
            expect(":");
            JValue no = expression(2);
            check_type(yes.type, no.type, op);
            a = value(yes.type, format("(%s ? %s : %s)", a.code, yes.code, no.code));
            continue;
        }
        JValue b = p == 1 ? target_expression(a.type) : expression(p + 1);
        if (is_array(b.type) && !is_array(a.type)) JERR(op, "incompatible Java array types");
        if (at(op, "+") && (a.type == J_STRING || b.type == J_STRING)) {
            j.concat = true;
            a = value(J_STRING, format("jcat(%s, %s)", as_string(a), as_string(b)));
            continue;
        }
        int type = a.type;
        if (p == 1) {
            if (!at(op, "=") && (a.type > 0 || a.type == J_STRING))
                JERR(op, "unsupported Java compound assignment");
            check_type(a.type, b.type, op);
        } else if (p == 3 || p == 4 || p == 8 || p == 9) type = J_BOOL;
        else if (a.type > 0 || b.type > 0 || a.type == J_STRING || b.type == J_STRING)
            JERR(op, "unsupported Java object operation");
        else if (a.type == J_DOUBLE || b.type == J_DOUBLE) type = J_DOUBLE;
        else if (a.type == J_FLOAT || b.type == J_FLOAT) type = J_FLOAT;
        else if (a.type == J_LONG || b.type == J_LONG) type = J_LONG;
        else if (a.type != J_BOOL) type = J_INT;
        a = value(type, format("(%s %.*s %s)", a.code, NAME(op), b.code));
    }
    j.depth--;
    return a;
}

/* An exception carries a kind and a message. The order groups all supported
 * RuntimeException subclasses together for a catch on the base type. */
static int exception_kind(void) {
    static const char *const kinds[] = {
        "Throwable", "Exception", "RuntimeException", "IllegalArgumentException",
        "IllegalStateException", "ArithmeticException", "NullPointerException",
        "IndexOutOfBoundsException", "UnsupportedOperationException",
        "ArrayIndexOutOfBoundsException", "NegativeArraySizeException",
        "Error", "AssertionError"
    };
    int t = name();
    for (size_t i = 0; i < sizeof(kinds) / sizeof(*kinds); i++)
        if (at(t, kinds[i])) return (int)i + 1;
    JERR(t, "unsupported Java exception '%.*s'", NAME(t));
}

static void assertion_statement(void) {
    JValue cond = expression(1);
    check_type(J_BOOL, cond.type, j.pos);
    const char *msg = "\"null\"";
    if (take(":")) {
        JValue detail = expression(1);
        if (detail.type == J_CHAR || detail.type == J_FLOAT || detail.type == J_DOUBLE) {
            const char *fmt = detail.type == J_CHAR ? "%c" : "%g";
            const char *cast = detail.type == J_CHAR ? "int" : "double";
            msg = format("({ char *s = jalloc(48); snprintf(s, 48, \"%s\", (%s)(%s)); s; })",
                         fmt, cast, detail.code);
        } else msg = as_string(detail);
        if (g_cf.java_assertions && detail.type != J_BOOL && detail.type != J_STRING) j.concat = true;
    }
    expect(";");
    if (g_cf.java_assertions)
        OUT("{ if (!(%s)) { jmessage = %s; je = %d; %s } }\n", cond.code, msg, J_ASSERTION, propagate());
    else OUT(";\n");
}

static void throw_statement(void) {
    if (take("new")) {
        int kind = exception_kind();
        expect("(");
        JValue msg = at(j.pos, ")") ? value(J_STRING, "\"null\"") : expression(1);
        check_type(J_STRING, msg.type, j.pos);
        expect(")");
        OUT("{ jmessage = %s; je = %d; %s }\n", msg.code, kind, propagate());
    } else {
        JVar *v = local(name());
        if (!v || v->type != J_EXCEPTION) JERR(j.pos, "expected a caught Java exception");
        OUT("{ jmessage = v%d; je = jk%d; %s }\n", v->name, v->name, propagate());
    }
    expect(";");
}

enum { J_RETURN = 1, J_BREAK, J_CONTINUE };

static int jump_target(int reason, int label) {
    for (int i = j.targets; i; i--) {
        JTarget *t = &j.target[i];
        if (label) {
            if (!t->label || !same(t->label, label)) continue;
            if (reason == J_CONTINUE && !t->loop) JERR(label, "continue requires a loop label");
            return i;
        }
        if (t->loop) return i;
    }
    if (label) JERR(label, "unknown Java label '%.*s'", NAME(label));
    JERR(j.pos, "loop transfer outside Java loop");
}

/* Targets active at try entry outlive the finalizer. Remember both the
 * destination and the kind of jump, as several can leave the same try. */
static void transfer(int reason, int target, const char *result) {
    JCleanup *f = j.cleanup;
    JTarget *t = &j.target[target];
    if (f && target <= f->targets) {
        f->exits[target] |= 1u << reason;
        OUT("{ ");
        if (result) OUT("jresult%d = %s; ", f->id, result);
        OUT("jexit%d = %d; goto catch%d; }\n", f->id, target * 4 + reason, f->id);
    } else if (reason == J_RETURN) {
        OUT("return %s;\n", result ? result : "");
    } else if (t->label) {
        OUT("goto j%s%d;\n", reason == J_BREAK ? "break" : "continue", t->start);
    } else {
        OUT("%s;\n", reason == J_BREAK ? "break" : "continue");
    }
}

static void try_statement(void) {
    int outer = j.handler, id = j.pos;
    bool resource = at(id, "(");
    int body = resource ? tokens[id].match + 1 : id;
    if (!at(body, "{")) JERR(body, "expected Java try block");
    int next = tokens[body].match + 1;
    bool catches = at(next, "catch");
    while (at(next, "catch")) {
        if (!at(next + 1, "(")) JERR(next, "expected catch parameter");
        int block_start = tokens[next + 1].match + 1;
        if (!at(block_start, "{")) JERR(block_start, "expected Java catch block");
        next = tokens[block_start].match + 1;
    }
    int fin = at(next, "finally") ? next : 0;
    if (!catches && !fin) {
        if (!resource) JERR(next, "expected catch or finally after Java try block");
        arena_block();
        return;
    }
    JCleanup frame = {.outer = j.cleanup, .id = fin, .targets = j.targets};
    int type = members[j.method].type;
    OUT("{\n");
    if (fin) {
        j.cleanup = &frame;
        OUT("int jexit%d = 0;\n", fin);
        if (type != J_VOID) OUT("%s jresult%d = 0;\n", ctype(type), fin);
    }
    j.handler = catches ? id : fin;
    if (resource) arena_block();
    else block();
    if (catches) {
        j.handler = fin ? fin : outer;
        OUT("goto done%d; catch%d: ;\n", id, id);
        while (take("catch")) {
            expect("(");
            int kind = exception_kind();
            int var = name();
            expect(")");
            int saved = j.nlocal;
            bind((JVar){.name = var, .type = J_EXCEPTION, .fixed = true});
            if (kind == J_CHECKED || kind == J_RUNTIME)
                OUT("if (je >= %d && je < %d", kind, J_ERROR);
            else OUT("if (je %s %d", kind == J_THROWABLE || kind == J_ERROR ? ">=" : "==", kind);
            if (kind == J_BOUNDS) OUT(" || je == %d", J_ARRAY_BOUNDS);
            OUT(") { int jk%d = je; const char *v%d = jmessage; je = 0;\n", var, var);
            block();
            OUT("} else ");
            j.nlocal = saved;
        }
        OUT("{ %s } done%d: ;\n", propagate(), id);
    }
    j.handler = outer;
    if (fin) {
        expect("finally");
        j.cleanup = frame.outer;
        /* A new exception or return in finally supersedes the pending one. */
        OUT("catch%d: ; int jpending%d = je; const char *jmsg%d = jmessage; je = 0;\n",
            fin, fin, fin);
        block();
        OUT("if (jpending%d) { je = jpending%d; jmessage = jmsg%d; %s }\n",
            fin, fin, fin, propagate());
        for (int target = 0; target <= frame.targets; target++) {
            for (int reason = J_RETURN; reason <= J_CONTINUE; reason++) {
                if (!(frame.exits[target] & (1u << reason))) continue;
                OUT("if (jexit%d == %d) ", fin, target * 4 + reason);
                const char *result = reason == J_RETURN && type != J_VOID ? format("jresult%d", fin) : NULL;
                transfer(reason, target, result);
            }
        }
    }
    OUT("}\n");
}

static void print_statement(void) {
    expect("System"); expect("."); expect("out"); expect(".");
    bool newline = take("println");
    if (!newline) expect("print");
    expect("(");
    if (at(j.pos, ")") && newline) {
        OUT("printf(\"\\n\");\n");
    } else {
        JValue v = expression(1);
        const char *fmt, *arg = v.code;
        switch (v.type) {
        case J_BOOL: case J_STRING: fmt = "%s"; arg = as_string(v); break;
        case J_CHAR: fmt = "%c"; break;
        case J_FLOAT: case J_DOUBLE: fmt = "%g"; arg = format("(double)(%s)", arg); break;
        case J_INT: case J_SHORT: case J_BYTE: case J_LONG:
            fmt = "%lld"; arg = format("(long long)(%s)", arg); break;
        default: JERR(j.pos, "unsupported Java print argument");
        }
        OUT("printf(\"%s%s\", %s);\n", fmt, newline ? "\\n" : "", arg);
    }
    expect(")");
}

static void expression_list(void) {
    do {
        JValue v = expression(1);
        OUT("%s", v.code);
        if (!take(",")) break;
        OUT(", ");
    } while (true);
}

static void simple_statement(bool for_init) {
    bool fixed = take("final");
    if (j.ffm && foreign_declaration()) return;
    if (at(j.pos, "const")) JERR(j.pos, "Java uses 'final' for constants");
    if (type_at(j.pos) != J_UNKNOWN && !at(j.pos + 1, ".")) {
        int type = read_type();
        do {
            int token = name();
            OUT("%s v%d", ctype(type), token);
            if (take("=")) {
                JValue init = at(j.pos, "{") ? array_literal(type) : target_expression(type);
                check_type(type, init.type, token);
                OUT(" = %s", init.code);
            } else if (fixed) JERR(token, "final local needs an initializer");
            bind((JVar){.name = token, .type = type, .fixed = fixed});
            if (!take(",")) break;
            OUT("; ");
        } while (true);
    } else {
        if (fixed) JERR(j.pos, "expected a type after final");
        if (for_init) expression_list();
        else {
            JValue v = expression(1);
            OUT("%s", v.code);
        }
    }
}

static void block(void) {
    int saved = j.nlocal;
    expect("{");
    OUT("{\n");
    while (!take("}")) statement();
    OUT("}\n");
    j.nlocal = saved;
}

static void loop_body(void) {
    JTarget *t = &j.target[j.targets];
    if (t->label) OUT("{ ");
    statement();
    if (t->label) OUT("jcontinue%d: ; }\n", t->start);
}

static void statement_body(void) {
    int start = j.pos;
    if (at(j.pos, "{")) {
        block();
    } else if (take("do")) {
        OUT("do ");
        loop_body();
        expect("while");
        expect("(");
        JValue cond = expression(1);
        check_type(J_BOOL, cond.type, start);
        expect(")");
        expect(";");
        OUT("while (%s);\n", cond.code);
    } else if (take("if") || take("while")) {
        expect("(");
        JValue cond = expression(1);
        expect(")");
        OUT("%.*s (%s) ", NAME(start), cond.code);
        if (at(start, "while")) loop_body();
        else statement();
        if (at(start, "if") && take("else")) { OUT("else "); statement(); }
    } else if (take("for")) {
        int saved = j.nlocal;
        expect("(");
        if (enhanced_for()) {
            j.nlocal = saved;
            return;
        }
        /* Separate declarations keep the full type of each pointer local. */
        OUT("{ ");
        if (!at(j.pos, ";")) simple_statement(true);
        expect(";"); OUT("; for (; ");
        if (!at(j.pos, ";")) { JValue cond = expression(1); OUT("%s", cond.code); }
        expect(";"); OUT("; ");
        if (!at(j.pos, ")")) expression_list();
        expect(")"); OUT(") ");
        loop_body();
        OUT("}\n");
        j.nlocal = saved;
    } else if (take("assert")) {
        assertion_statement();
    } else if (take("try")) {
        try_statement();
    } else if (take("throw")) {
        throw_statement();
    } else if (take("return")) {
        if (at(j.pos, ";")) {
            if (j.method != j.entry && members[j.method].type != J_VOID)
                JERR(start, "missing Java return value");
            transfer(J_RETURN, 0, j.method == j.entry ? "0" : NULL);
        } else {
            JValue result = target_expression(members[j.method].type);
            check_type(members[j.method].type, result.type, start);
            transfer(J_RETURN, 0, result.code);
        }
        expect(";");
    } else if (take("break") || take("continue")) {
        int reason = at(start, "break") ? J_BREAK : J_CONTINUE;
        int label = at(j.pos, ";") ? 0 : name();
        transfer(reason, jump_target(reason, label), NULL);
        expect(";");
    } else if (at(j.pos, "System")) {
        print_statement();
        expect(";");
    } else {
        if (!at(j.pos, ";")) simple_statement(false);
        expect(";");
        OUT(";\n");
    }
}

static void statement(void) {
    if (++j.depth > J_DEPTH) JERR(j.pos, "Java statements nested too deeply");
    j.used = 0;
    int label = 0;
    if (identifier(j.pos) && at(j.pos + 1, ":")) {
        label = name();
        expect(":");
        for (int i = 1; i <= j.targets; i++)
            if (j.target[i].label && same(j.target[i].label, label))
                JERR(label, "duplicate Java label '%.*s'", NAME(label));
        OUT("{ ");
    }
    bool loop = at(j.pos, "for") || at(j.pos, "while") || at(j.pos, "do");
    bool target = label || loop;
    if (target) j.target[++j.targets] = (JTarget){j.pos, label, loop};
    if (label && identifier(j.pos) && at(j.pos + 1, ":")) statement();
    else statement_body();
    if (label) OUT("jbreak%d: ; }\n", j.target[j.targets].start);
    if (target) j.targets--;
    j.depth--;
}

/* Generated objects share a layout. Field IDs belong to their declaring
 * class, so inherited and hidden fields never alias one another. */
static void emit_runtime(void) {
    mb_emit_prelude(j.out);
    if (j.ffm) OUT("#include <ctype.h>\n#include <math.h>\n");
    if (j.objects || j.arrays || j.strings || j.ffm) OUT("#include <stdlib.h>\n#include <string.h>\n");
    if (j.exceptions) OUT("static int je; static const char *jmessage;\n");
    if (j.objects || j.arrays || j.strings) OUT("static void *jalloc(size_t); static void jfree(void);\n");
    if (j.arrays || j.strings) OUT("static const char *jcat(const char *, const char *); static const char *jnum(long long);\n");
    if (j.arrays) array_runtime();
    OUT("typedef struct JObject JObject;\nstruct JObject { int tag;\n");
    if (j.arrows) OUT("JObject *outer;\n");
    for (int i = 1; i <= j.nmember; i++) {
        JMember *m = &members[i];
        if (!m->method && !m->shared) OUT("%s jf%d;\n", ctype(m->type), i);
    }
    OUT("};\n");
    for (int i = 1; i <= j.nmember; i++) {
        JMember *m = &members[i];
        if (!m->method && m->shared) OUT("static %s jf%d;\n", ctype(m->type), i);
    }
}

/* Only emit allocation code when a new object or a real concatenation
 * was lowered. A numeric '+' must remain synthesizable for --verilog. */
static void emit_heap(void) {
    if (j.objects || j.arrays || j.concat) {
        mb_puts(j.out,
            "typedef struct JMem { struct JMem *next; } JMem;\n"
            "static JMem *jheap;\n"
            "static void *jalloc(size_t size) {\n"
            "    JMem *b = calloc(1, sizeof(JMem) + size);\n"
            "    if (!b) abort();\n"
            "    b->next = jheap; jheap = b; return b + 1;\n"
            "}\n"
            "static void jfree(void) {\n"
            "    while (jheap) { JMem *b = jheap; jheap = b->next; free(b); }\n"
            "}\n");
    }
    if (j.concat) {
        mb_puts(j.out,
            "static const char *jcat(const char *a, const char *b) {\n"
            "    char *s = jalloc(strlen(a) + strlen(b) + 1);\n"
            "    strcpy(s, a); strcat(s, b); return s;\n"
            "}\n"
            "static const char *jnum(long long n) {\n"
            "    char *s = jalloc(32); snprintf(s, 32, \"%lld\", n); return s;\n"
            "}\n");
    }
}

static void parameters(JMember *m, bool self) {
    if (self) OUT("JObject *self");
    else if (!m->count) OUT("void");
    for (int k = 0; k < m->count; k++) {
        JVar v = m->params[k];
        OUT("%s%s v%d", self || k ? ", " : "", ctype(v.type), v.name);
    }
    OUT(")");
}

static void arguments(JMember *m) {
    for (int k = 0; k < m->count; k++) OUT(", v%d", m->params[k].name);
}

static void signature(int id, bool dispatch) {
    JMember *m = &members[id];
    if (id == j.entry && !j.wrapper) OUT("int main(");
    else OUT("static %s j%c%d(", ctype(m->type), dispatch ? 'v' : 'm', id);
    parameters(m, !m->shared);
}

static void forward_declarations(void) {
    if (j.objects) {
        for (int c = 1; c <= j.nclass; c++) {
            if (classes[c].iface) continue;
            JMember *m = &members[classes[c].ctor];
            OUT("static void jc%d(", c); parameters(m, true); OUT(";\n");
            OUT("static JObject *jn%d(", c); parameters(m, false); OUT(";\n");
        }
    }
    for (int i = 1; i <= j.nmember; i++) {
        JMember *m = &members[i];
        if (!m->method || m->ctor) continue;
        if (m->body) { signature(i, false); OUT(";\n"); }
        if (!m->shared) { signature(i, true); OUT(";\n"); }
    }
}

static void begin_method(int c, int id) {
    j.owner = c;
    j.method = id;
    j.nlocal = 0;
    j.used = 0;
    for (int k = 0; k < members[id].count; k++) bind(members[id].params[k]);
}

/* Resolve references to constants in later classes before assigning the
 * referring field. Preserve the surrounding expression's source cursor. */
static void initialize_field(int id) {
    JMember *m = &members[id];
    if (m->initialized) return;
    if (m->initializing) JERR(m->name, "cyclic Java field initializer");
    m->initializing = true;
    int pos = j.pos, owner = j.owner;
    size_t used = j.used;
    j.pos = m->body;
    j.owner = m->owner;
    JValue init = at(j.pos, "{") ? array_literal(m->type) : target_expression(m->type);
    check_type(m->type, init.type, m->name);
    expect(";");
    OUT("%sjf%d = %s;\n", m->shared ? "" : "self->", id, init.code);
    j.pos = pos;
    j.owner = owner;
    j.used = used;
    m->initialized = true;
    m->initializing = false;
}

static void initialize_fields(int c, bool shared) {
    for (int i = 1; i <= j.nmember; i++) {
        JMember *m = &members[i];
        if (!m->method && m->owner == c && m->shared == shared && m->body) initialize_field(i);
    }
}

static void constructor(int c) {
    int id = classes[c].ctor, base = classes[c].parent;
    JMember *m = &members[id];
    begin_method(c, id);
    OUT("static void jc%d(", c); parameters(m, true); OUT(" {\n");
    int first = m->body + 1;
    j.pos = first;
    if (id && at(first, "super") && at(first + 1, "(")) {
        j.pos++;
        if (!base || !classes[base].ctor) {
            expect("("); expect(")");
            if (base) OUT("jc%d(self);\n", base);
        } else {
            JValue init = call(classes[base].ctor, 0, "self", true);
            OUT("%s;\n", init.code);
        }
        expect(";");
    } else if (base) {
        if (members[classes[base].ctor].count)
            JERR(classes[c].name, "superclass constructor needs arguments");
        OUT("jc%d(self);\n", base);
    }
    if (base && j.exceptions) OUT("if (je) return;\n");
    first = j.pos;
    j.nlocal = 0;
    initialize_fields(c, false);
    if (id) {
        begin_method(c, id);
        j.pos = first;
        while (!take("}")) statement();
    }
    for (int i = 1; i <= j.nmember; i++) {
        JMember *field = &members[i];
        if (field->owner == c && !field->method && field->fixed && !field->body && !field->assigned)
            JERR(field->name, "final field '%.*s' needs an initializer", NAME(field->name));
    }
    OUT("}\nstatic JObject *jn%d(", c); parameters(m, false);
    OUT(" { JObject *self = jalloc(sizeof(JObject)); self->tag = %d; jc%d(self", c, c);
    arguments(m);
    OUT("); return self; }\n");
}

static void dispatch_call(int id, int target) {
    JMember *m = &members[id];
    OUT("%sjm%d(self", m->type == J_VOID ? "" : "return ", target);
    arguments(m);
    OUT(");%s\n", m->type == J_VOID ? " return;" : "");
}

static void emit_method(int id) {
    JMember *m = &members[id];
    begin_method(m->owner, id);
    if (m->body) {
        signature(id, false);
        j.pos = m->body;
        expect("{");
        OUT(" {\n");
        while (!take("}")) statement();
        if (id == j.entry) OUT("return 0;\n");
        OUT("}\n");
    }
}

static void emit_dispatch(int id) {
    JMember *m = &members[id];
    signature(id, true);
    OUT(" {\n");
    for (int c = 1; c <= j.nclass; c++) {
        if (classes[c].iface || !derives(c, m->owner)) continue;
        int target = lookup(c, m->name, true);
        if (target == id) continue;
        OUT("if (self->tag == %d) { ", c);
        dispatch_call(id, target);
        OUT("}\n");
    }
    for (int k = 0; k < j.nlambda; k++) {
        JLambda *l = &lambdas[k];
        if (!derives(l->iface, m->owner)) continue;
        int target = lookup(l->iface, m->name, true);
        if (target == id && target != l->sam) continue;
        OUT("if (self->tag == %d) { ", j.nclass + k + 1);
        if (target == l->sam) {
            OUT("%sjlambda%d(self", m->type == J_VOID ? "" : "return ", k);
            arguments(m);
            OUT(");%s", m->type == J_VOID ? " return;" : "");
        } else dispatch_call(id, target);
        OUT("}\n");
    }
    if (m->body) dispatch_call(id, id);
    else if (m->type != J_VOID) OUT("return 0;\n");
    OUT("}\n");
}

void micro_java_to_c(const char *src, const char *path, MicroBuf *out) {
    memset(&j, 0, sizeof(j));
    j.out = out;
    load_sources(src, path);
    index_program();
    emit_runtime();
    forward_declarations();
    if (j.objects) {
        for (int c = 1; c <= j.nclass; c++) if (!classes[c].iface) constructor(c);
    }
    for (int i = 1; i <= j.nmember; i++) {
        if (members[i].method && !members[i].ctor) emit_method(i);
    }
    if (j.wrapper && j.entry) {
        OUT("int main(%s) { int status = 0;\n", j.argv ? "int argc, char **argv" : "void");
        j.static_init = true;
        for (int c = 1; c <= j.nclass; c++) {
            begin_method(c, j.entry);
            j.nlocal = 0;
            initialize_fields(c, true);
        }
        j.static_init = false;
        if (j.argv) {
            OUT("JArray *args = jarray(argc - 1, sizeof(char *));\n"
                "for (int i = 1; i < argc; i++) ((char **)args->data)[i-1] = argv[i];\n");
        }
        OUT("status = jm%d(%s);\n", j.entry, j.argv ? "args" : "");
        if (j.exceptions) OUT("failed: if (je) { fprintf(stderr, \"%%s: %%s\\n\", "
                              "je == %d ? \"AssertionError\" : \"Uncaught exception\", jmessage); status = 1; }\n", J_ASSERTION);
        if (j.objects || j.arrays || j.concat) OUT("jfree();\n");
        OUT("return status; }\n");
    }
    for (int i = 0; i < j.nlambda; i++) emit_lambda(i);
    for (int i = 1; i <= j.nmember; i++)
        if (members[i].method && !members[i].shared && !members[i].ctor) emit_dispatch(i);
    emit_heap();
}
