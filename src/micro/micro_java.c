#include "micro_common.h"
#include "cfabric_ir.h"

#include <stdarg.h>

/* MicroJava -> C. Index the classes and signatures before emitting any bodies:
 * a receiver's declared type determines which members are visible, while its
 * runtime class selects the implementation of an overridden method. */
enum { J_CLASSES = 128, J_MEMBERS = 1024, J_PARAMS = 16, J_ARGS = 128, J_TOKENS = 65536, J_DEPTH = 128 };
enum {
    J_VOID = 0, J_INT = -1, J_LONG = -2, J_BOOL = -3, J_CHAR = -4,
    J_FLOAT = -5, J_DOUBLE = -6, J_STRING = -7, J_BYTE = -8, J_SHORT = -9,
    J_LINKER = -11, J_LOOKUP = -12, J_HANDLE = -13,
    J_ARENA = -14, J_ADDRESS = -15, J_UNKNOWN = -16, J_NULLREF = -17
}; /* Positive types index classes. */

typedef struct { CfStr text; int kind, line, match, unit, package; } JToken;
typedef struct { int name, type, extra; bool fixed, written; } JVar;
typedef struct {
    int name, parent, body, interfaces, enclosing, first_constant, constants;
    bool fixed, iface, abstract, functional, matched, enumeration;
    bool bases[J_CLASSES + 1];
} JClass;
typedef struct {
    int owner, name, type, body, count, delegates;
    bool shared, fixed, method, ctor, override, varargs, assigned, initialized, initializing, intrinsic;
    JVar params[J_PARAMS];
} JMember;
typedef struct {
    int type;
    const char *code;
    bool writable, statement_expr;
    int pattern;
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
    MicroBuf *out, *preamble, body;
    int pos, nclass, nmember, nlocal, entry, owner, method, handler;
    int depth, temp, argv, targets, ntokens, nlambda, ncapture;
    int ncase, object, tostring, npattern, throwable, message, thread;
    bool arrows, case_label, abrupt, static_init, enums, net;
    JCleanup *cleanup;
    JTarget target[J_DEPTH + 1];
    bool arrays, objects, exceptions, strings, ffm, wrapper, concat, reftext;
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

/* Single punctuation tokens use their character code. Literal tokens carry
 * their (negative) Java type, so later passes never rescan their spelling. */
enum {
    ID = 256, K_VOID, K_INT, K_LONG, K_BOOLEAN, K_CHAR, K_FLOAT, K_DOUBLE, K_BYTE, K_SHORT,
    K_ABSTRACT, K_ASSERT, K_BREAK, K_CASE, K_CATCH, K_CLASS, K_CONST, K_CONTINUE, K_DEFAULT,
    K_DO, K_ELSE, K_ENUM, K_EXTENDS, K_FALSE, K_FINAL, K_FINALLY, K_FOR, K_GOTO, K_IF,
    K_IMPLEMENTS, K_IMPORT, K_INSTANCEOF, K_INTERFACE, K_NATIVE, K_NEW, K_NULL, K_PACKAGE,
    K_PRIVATE, K_PROTECTED, K_PUBLIC, K_RETURN, K_STATIC, K_STRICTFP, K_SUPER, K_SWITCH,
    K_SYNCHRONIZED, K_THIS, K_THROW, K_THROWS, K_TRANSIENT, K_TRUE, K_TRY, K_VOLATILE, K_WHILE,
    ARROW, ELLIPSIS, INC, DEC, EQ, NE, LE, GE, AND, OR, SHL_ASSIGN, SHR_ASSIGN, SHL, SHR,
    ADD_ASSIGN, SUB_ASSIGN, MUL_ASSIGN, DIV_ASSIGN, REM_ASSIGN, AND_ASSIGN, OR_ASSIGN, XOR_ASSIGN
};
static const char *const spelling[] = {
    [K_VOID] = "void", "int", "long", "boolean", "char", "float", "double", "byte", "short",
    "abstract", "assert", "break", "case", "catch", "class", "const", "continue", "default",
    "do", "else", "enum", "extends", "false", "final", "finally", "for", "goto", "if",
    "implements", "import", "instanceof", "interface", "native", "new", "null", "package",
    "private", "protected", "public", "return", "static", "strictfp", "super", "switch",
    "synchronized", "this", "throw", "throws", "transient", "true", "try", "volatile", "while",
    [ARROW] = "->", "...", "++", "--", "==", "!=", "<=", ">=", "&&", "||", "<<=", ">>=", "<<", ">>",
    "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^="
};

static bool at(int pos, int k) { return tokens[pos].kind == k; }
static bool same(int a, int b) { return cf_str_eq(tokens[a].text, tokens[b].text); }
static bool named(int pos, const char *s) { return at(pos, ID) && cf_str_eq(tokens[pos].text, cf_str_cstr(s)); }
static bool take(int k) { if (!at(j.pos, k)) return false; j.pos++; return true; }
static bool take_name(const char *s) { return named(j.pos, s) && take(ID); }

static void expect(int k) {
    if (!take(k)) JERR(j.pos, "Java: expected '%s', got '%.*s'",
                       k < ID ? (char[]){(char)k, 0} : spelling[k], NAME(j.pos));
}

static int name(void) {
    if (!take(ID)) JERR(j.pos, "Java: expected a name, got '%.*s'", NAME(j.pos));
    return j.pos - 1;
}

static void expect_name(const char *s) {
    if (!take_name(s)) JERR(j.pos, "Java: expected '%s', got '%.*s'", s, NAME(j.pos));
}

static bool letter(unsigned char c) { return isalpha(c) || c == '_' || c == '$'; }

static int number(const char **cursor, int line) {
    const char *p = *cursor;
    bool hex = *p == '0' && (p[1] == 'x' || p[1] == 'X'), real = false;
    bool binary = *p == '0' && (p[1] == 'b' || p[1] == 'B');
    if (hex || binary) p += 2;
    const char *digits = p;
    if (binary) { while (*p == '0' || *p == '1') p++; }
    else while (hex ? isxdigit((unsigned char)*p) : isdigit((unsigned char)*p)) p++;
    if (!binary && *p == '.') {
        real = true;
        p++;
        while (hex ? isxdigit((unsigned char)*p) : isdigit((unsigned char)*p)) p++;
    }
    if (p == digits || (real && p == digits + 1) || (binary && isdigit((unsigned char)*p))) cf_die(line, "invalid Java number");
    if (!binary && tolower((unsigned char)*p) == (hex ? 'p' : 'e')) {
        real = true;
        p++;
        if (*p == '+' || *p == '-') p++;
        if (!isdigit((unsigned char)*p)) cf_die(line, "missing Java exponent");
        while (isdigit((unsigned char)*p)) p++;
    } else if (real && hex) cf_die(line, "missing Java exponent");
    int type = real ? J_DOUBLE : J_INT;
    if (!binary && (*p == 'f' || *p == 'F')) { type = J_FLOAT; p++; }
    else if (!binary && (*p == 'd' || *p == 'D')) { type = J_DOUBLE; p++; }
    else if (!real && (*p == 'l' || *p == 'L')) { type = J_LONG; p++; }
    if (letter(*p)) cf_die(line, "invalid Java number");
    *cursor = p;
    return type;
}

static void tokenize(const char *p, int unit) {
    int n = j.ntokens, line = 1, open = 0;
    while (*p) {
        const char *start = p;
        int k = (unsigned char)*p++;
        if (isspace(k)) { line += k == '\n'; continue; }
        if (k == '/' && *p == '/') {
            while (*p && *p != '\n') p++;
            continue;
        }
        if (k == '/' && *p == '*') {
            p++;
            while (*p && !(*p == '*' && p[1] == '/')) line += *p++ == '\n';
            if (!*p) cf_die(line, "unclosed Java comment");
            p += 2;
            continue;
        }
        if (letter(k)) {
            while (letter(*p) || isdigit((unsigned char)*p)) p++;
            k = ID;
            for (int i = K_VOID; i < ARROW; i++)
                if (*start == *spelling[i] && cf_str_eq(cf_str_between(start, p), cf_str_cstr(spelling[i]))) { k = i; break; }
        } else if (isdigit(k) || (k == '.' && isdigit((unsigned char)*p))) {
            p = start;
            k = number(&p, line);
        } else if (k == '"' || k == '\'') {
            while (*p && *p != k && *p != '\n' && *p != '\r') {
                if (*p == '\\' && p[1] && p[1] != '\n' && p[1] != '\r') p++;
                p++;
            }
            if (*p != k) cf_die(line, "unclosed Java literal");
            p++;
            k = k == '"' ? J_STRING : J_CHAR;
        } else {
            for (int i = ARROW; i <= XOR_ASSIGN; i++) {
                const char *op = spelling[i];
                if (k != op[0] || *p != op[1] || (op[2] && p[1] != op[2])) continue;
                k = i;
                p += strlen(op) - 1;
                break;
            }
        }
        if (++n > J_TOKENS) cf_die(line, "too many Java tokens");
        tokens[n] = (JToken){cf_str_between(start, p), k, line, 0, unit, 0};
        if (k == J_FLOAT || (k == J_DOUBLE && tolower((unsigned char)p[-1]) == 'd'))
            tokens[n].text.len--; /* Java suffixes are represented by the token type. */
        if (k == '(' || k == '[' || k == '{') {
            tokens[n].match = open;
            open = n;
        } else if (k == ')' || k == ']' || k == '}') {
            if (!open || !at(open, k == ')' ? '(' : k == ']' ? '[' : '{'))
                cf_die(line, "unmatched '%c' in Java source", k);
            tokens[n].match = open;
            open = tokens[open].match;
            tokens[tokens[n].match].match = n;
        }
    }
    if (open) JERR(open, "unclosed '%.*s' in Java source", NAME(open));
    for (int i = 1; i <= 3; i++) tokens[n + i] = (JToken){cf_str(p, 0), 0, line, 0, unit, 0};
    j.ntokens = n;
}

#include "micro_java_packages.inc"

static int type_at(int token) {
    static const int primitives[] = {J_VOID, J_INT, J_LONG, J_BOOL, J_CHAR, J_FLOAT, J_DOUBLE, J_BYTE, J_SHORT};
    int k = tokens[token].kind;
    if (k >= K_VOID && k <= K_SHORT) return primitives[k - K_VOID];
    if (k != ID) return J_UNKNOWN;
    if (named(token, "String")) return J_STRING;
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
    static const char *const scalar[] = {
        "void", "int", "long long", "bool", "unsigned short", "float", "double",
        "const char *", "signed char", "short"
    };
    if (is_array(type)) return "JArray *";
    if (type == J_ADDRESS) return "const char *";
    return type <= 0 && type >= J_SHORT ? scalar[-type] : "JObject *";
}

static int read_type(void) {
    if (at(j.pos, K_CONST)) JERR(j.pos, "Java uses 'final' for constants");
    int type = type_at(j.pos);
    if (type == J_UNKNOWN) JERR(j.pos, "unsupported Java type '%.*s'", NAME(j.pos));
    j.pos++;
    while (at(j.pos, '[') && at(j.pos + 1, ']')) {
        type = array_type(type);
        j.pos += 2;
    }
    return type;
}

static bool derives(int child, int parent) {
    return child > 0 && parent > 0 && (child == parent || classes[child].bases[parent]);
}

static bool same_parameters(const JMember *a, const JMember *b) {
    if (a->count != b->count) return false;
    for (int k = 0; k < a->count; k++)
        if (a->params[k].type != b->params[k].type) return false;
    return true;
}

/* Signature zero selects a field. For methods, only an exact parameter
 * match can override an inherited declaration. Class methods win over
 * interface defaults, then the most specific interface wins. */
static int lookup(int c, int token, int sig, bool inherited) {
    /* Redeclaring Object.toString in an interface adds no abstract method. */
    if (sig && classes[c].iface && !members[sig].count && named(token, "toString")) return j.tostring;
    int best = 0;
    for (int i = 1; i <= j.nmember; i++) {
        JMember *m = &members[i];
        if (m->ctor || m->method != !!sig || !same(m->name, token) ||
            !derives(c, m->owner) || (sig && !same_parameters(m, &members[sig]))) continue;
        if (m->owner == c) {
            if (!inherited) return i;
            continue;
        }
        bool iface = classes[m->owner].iface;
        if (iface && sig && m->shared) continue;
        if (!best) { best = i; continue; }
        JMember *b = &members[best];
        if (iface != classes[b->owner].iface) {
            if (!iface) best = i;
        } else if (derives(m->owner, b->owner)) best = i;
        else if (!derives(b->owner, m->owner)) {
            if (m->body && b->body) JERR(token, "conflicting Java interface defaults for '%.*s'", NAME(token));
            if (m->body) best = i;
        }
    }
    return best;
}

/* A functional interface has exactly one distinct abstract method, after
 * removing overrides and duplicate declarations inherited through diamonds. */
static int functional_method(int c) {
    if (c <= 0 || !classes[c].iface) return 0;
    int result = 0;
    for (int i = 1; i <= j.nmember; i++) {
        JMember *m = &members[i];
        if (!m->method || m->shared || m->body || !derives(c, m->owner)) continue;
        if (lookup(c, m->name, i, false) != i) continue;
        if (result) return 0;
        result = i;
    }
    return result;
}

static void check_signature(int id, int base) {
    JMember *m = &members[id], *b = &members[base];
    if (b->fixed) JERR(m->name, "cannot override final method '%.*s'", NAME(m->name));
    if (b->shared != m->shared || b->type != m->type) JERR(m->name, "incompatible Java override");
}

static void modifiers(bool *shared, bool *fixed, bool *override, bool *abstract) {
    while (true) {
        if (take(K_PUBLIC) || take(K_PRIVATE) || take(K_PROTECTED)) continue;
        if (take(K_STATIC)) *shared = true;
        else if (take(K_FINAL)) *fixed = true;
        else if (take(K_ABSTRACT)) *abstract = true;
        else if (take('@')) { expect_name("Override"); *override = true; }
        else break;
    }
}

/* Defer initializer and lambda bodies until their enclosing scope is known. */
static void skip_expression(void) {
    while (tokens[j.pos].kind && !at(j.pos, ';') && !at(j.pos, ',')) {
        int end = tokens[j.pos].match;
        if (end && end < j.pos) break;
        j.pos = (end ? end : j.pos) + 1;
    }
}

static int after_group(int pos, int kind) {
    if (!at(pos, kind)) JERR(pos, "expected '%c' in Java source", kind);
    return tokens[pos].match + 1;
}

static bool is_enum(int type) { return type > 0 && classes[type].enumeration; }

static void enum_constants(int c) {
    JClass *cl = &classes[c];
    cl->first_constant = j.nmember + 1;
    while (at(j.pos, ID)) {
        int token = name();
        if (j.nmember == J_MEMBERS) JERR(token, "too many Java members");
        if (lookup(c, token, 0, false)) JERR(token, "duplicate enum constant");
        members[++j.nmember] = (JMember){.owner = c, .name = token, .type = c, .body = j.pos,
                                         .fixed = true, .shared = true};
        cl->constants++;
        if (at(j.pos, '(')) j.pos = after_group(j.pos, '(');
        if (!take(',')) break;
    }
    if (!at(j.pos, '}')) expect(';');
}

static void index_class(int c) {
    bool constructor = false;
    j.pos = classes[c].body + 1;
    if (is_enum(c)) enum_constants(c);
    while (!take('}')) {
        if (take(';')) continue;
        if (j.nmember == J_MEMBERS) JERR(j.pos, "too many Java members");
        JMember *m = &members[++j.nmember];
        *m = (JMember){.owner = c};
        bool abstract = false, default_method = classes[c].iface && take(K_DEFAULT);
        modifiers(&m->shared, &m->fixed, &m->override, &abstract);
        if (take(K_ENUM) || (m->shared && take(K_CLASS))) {
            /* Member types were indexed with their enclosing class. */
            int nested = 1;
            while (nested <= j.nclass && classes[nested].name != j.pos) nested++;
            if (nested > j.nclass) JERR(j.pos, "invalid member type");
            j.pos = after_group(classes[nested].body, '{');
            j.nmember--;
            continue;
        }
        if (classes[c].iface && take(K_DEFAULT)) default_method = true;
        const char *src = units[tokens[classes[c].name].unit].source;
        m->intrinsic = (src == thread_source || src == socket_source || src == stream_source) && take(K_NATIVE);
        m->ctor = same(j.pos, classes[c].name) && at(j.pos + 1, '(');
        if (!m->ctor) m->type = read_type();
        m->name = name();
        m->method = take('(');
        if (abstract && (!classes[c].abstract || m->ctor || !m->method || m->shared || m->fixed || default_method))
            JERR(m->name, "invalid abstract Java method");
        if (m->ctor) {
            if (classes[c].iface) JERR(m->name, "interface cannot have a constructor");
            constructor = j.objects = true;
        }
        if (!m->method) {
            if (c == j.throwable && named(m->name, "detailMessage")) j.message = j.nmember;
            if (lookup(c, m->name, 0, false) != j.nmember)
                JERR(m->name, "duplicate Java field '%.*s'", NAME(m->name));
            if (classes[c].iface) m->shared = m->fixed = true;
            if (take('=')) { m->body = j.pos; skip_expression(); }
            if (m->shared) j.wrapper = true;
            if (m->type > 0) j.exceptions = true; /* Object fields default to null. */
            if (m->shared && m->fixed && !m->body) JERR(m->name, "static final field needs an initializer");
            expect(';');
            continue;
        }
        if (!at(j.pos, ')')) {
            do {
                if (m->count == J_PARAMS) JERR(j.pos, "too many Java parameters");
                JVar *v = &m->params[m->count++];
                v->fixed = take(K_FINAL);
                v->type = read_type();
                if (take(ELLIPSIS)) {
                    v->type = array_type(v->type);
                    m->varargs = j.arrays = true;
                }
                v->name = name();
                if (m->varargs && !at(j.pos, ')')) JERR(v->name, "varargs parameter must be last");
            } while (take(','));
        }
        expect(')');
        for (int k = 1; k < j.nmember; k++) {
            JMember *prev = &members[k];
            if (prev->owner == c && prev->method && prev->ctor == m->ctor &&
                same(prev->name, m->name) && same_parameters(prev, m))
                JERR(m->name, "duplicate Java signature '%.*s'", NAME(m->name));
        }
        if (c == j.object && named(m->name, "toString") && !m->count) j.tostring = j.nmember;
        if (m->shared && named(m->name, "main") && !tokens[m->name].unit &&
            (!m->count || (m->count == 1 && m->params[0].type == array_type(J_STRING)))) {
            if (j.entry) JERR(m->name, "multiple Java entry points");
            j.entry = j.nmember;
            j.argv = m->params[0].name;
            m->type = J_INT; /* Preserve legacy int main and return 0 examples. */
        }
        if (take(K_THROWS)) { do { name(); } while (take(',')); }
        if (m->intrinsic) { m->body = j.pos; expect(';'); }
        else if (abstract || (classes[c].iface && !m->shared && !default_method)) expect(';');
        else { m->body = j.pos; j.pos = after_group(j.pos, '{'); }
    }
    if (!classes[c].iface && !constructor) {
        if (j.nmember == J_MEMBERS) JERR(j.pos, "too many Java members");
        members[++j.nmember] = (JMember){.owner = c, .name = classes[c].name, .method = true, .ctor = true};
    }
}

static void index_unit(int last, int enclosing) {
    while (j.pos <= last) {
        if (take(';')) continue;
        if (j.nclass == J_CLASSES) JERR(j.pos, "too many Java classes");
        JClass c = {.enclosing = enclosing};
        bool shared = false, override = false;
        if (at(j.pos, '@') && named(j.pos + 1, "FunctionalInterface")) {
            j.pos += 2;
            c.functional = true;
        }
        modifiers(&shared, &c.fixed, &override, &c.abstract);
        c.iface = take(K_INTERFACE);
        if (take(K_ENUM)) {
            c.fixed = c.enumeration = j.enums = j.arrays = j.objects = true;
        } else if (!c.iface) expect(K_CLASS);
        c.abstract |= c.iface;
        if (c.abstract && c.fixed) JERR(j.pos, "abstract Java type cannot be final");
        c.name = name();
        for (int k = 1; k <= j.nclass; k++)
            if (classes[k].enclosing == enclosing && same(classes[k].name, c.name) && package_of(classes[k].name) == package_of(c.name))
                JERR(c.name, "duplicate Java class");
        if (!c.iface && !c.enumeration && take(K_EXTENDS)) c.parent = name();
        if (take(c.iface ? K_EXTENDS : K_IMPLEMENTS)) {
            c.interfaces = j.pos;
            do { name(); } while (take(','));
        }
        c.body = j.pos;
        j.pos = after_group(j.pos, '{');
        classes[++j.nclass] = c;
        int owner = j.nclass, end = j.pos;
        if (named(c.name, "Object") && !strcmp(packages[package_of(c.name)], "java/lang")) j.object = owner;
        for (int p = c.body + 1; p < end - 1; p++) {
            if (tokens[p].match > p) p = tokens[p].match;
            else if (at(p, K_ENUM) || (at(p, K_CLASS) && !at(p - 1, '.'))) {
                j.pos = p;
                index_unit(p, owner);
                p = j.pos - 1;
            }
        }
        j.pos = end;
    }
}

static void index_program(void) {
    for (int i = 0; i < files.count; i++) {
        j.pos = units[i].first;
        if (units[i].source == socket_source) j.net = true;
        if (units[i].source == thread_source) j.thread = j.nclass + 1;
        if (units[i].source == exception_source) j.throwable = j.nclass + 1;
        index_unit(units[i].last, 0);
    }
    for (int c = 1; c <= j.nclass; c++) {
        JClass *cl = &classes[c];
        if (j.object && c != j.object) cl->bases[j.object] = true;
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
        int base = lookup(m->owner, m->name, i, true);
        if (base && base == j.tostring && classes[m->owner].iface && m->body)
            JERR(m->name, "interface cannot provide a default toString method");
        if (base) check_signature(i, base);
        else if (m->override) JERR(m->name, "no inherited method to override");
        if (m->body || m->shared) continue;
        for (int c = 1; c <= j.nclass; c++) {
            if (classes[c].abstract || !derives(c, m->owner)) continue;
            int impl = lookup(c, m->name, i, false);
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
    bool used = false, plus = false, strings = false;
    for (int i = 1; tokens[i].kind; i++) {
        int k = tokens[i].kind;
        if (k == '[' && i != j.argv - 2) j.arrays = true;
        if (k == ARROW) j.arrows = j.objects = true;
        if (k == K_NEW && !at(i - 1, K_THROW)) j.objects = true;
        if (k == K_NULL || k == K_SWITCH || k == K_THROW || k == K_CATCH || k == K_FINALLY) j.exceptions = true;
        if (k == K_ASSERT && g_cf.java_assertions) j.exceptions = j.strings = true;
        if (named(i, "Linker")) j.ffm = true;
        plus |= k == '+';
        strings |= k == J_STRING || (named(i, "String") && !at(i + 1, '['));
        if (j.argv && i != j.argv && same(j.argv, i)) used = true;
    }
    if (!used && j.entry) {
        j.argv = members[j.entry].count = 0;
        members[j.entry].varargs = false;
    }
    j.arrays |= used;
    j.objects |= j.object != 0;
    j.strings |= plus && strings;
    j.exceptions |= j.arrays || j.objects;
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
static JValue parse_switch(bool as_value);
static void statement(void);
static void loop_body(void);
static void block(void);
static void initialize_field(int id);

/* Emit declarations and static dependencies before executable statements,
 * even when discovered inside a nested expression. Reuse one body buffer. */
static void begin_body(void) {
    j.npattern = 0;
    j.body.len = 0;
    j.out = &j.body;
}

static void end_body(void) {
    j.out = j.preamble;
    mb_putn(j.out, j.body.data, j.body.len);
}

#include "micro_java_ffm.inc"

static bool reference_type(int type) {
    return type > 0 || type == J_STRING || is_array(type);
}

static void check_type(int expected, int actual, int pos) {
    if (actual == J_NULLREF && reference_type(expected)) return;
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

static int exception_tag(int kind) {
    /* Without a catch or named throwable only the uncaught diagnostic uses the tag. */
    return j.throwable ? j.throwable + kind : -kind;
}

#include "micro_java_lambda.inc"
#include "micro_java_arrays.inc"

#include "micro_java_calls.inc"
#include "micro_java_enums.inc"

static JValue member(int c, int token, const char *receiver, bool direct) {
    if (at(j.pos, '(')) {
        if (j.case_label) JERR(token, "expected constant case label");
        if (is_enum(c) && enum_builtin(token)) return enum_method(c, token, receiver);
        return call(c, token, receiver, direct);
    }
    int id = lookup(c, token, 0, false);
    if (!id) JERR(token, "unknown Java member '%.*s'", NAME(token));
    JMember *m = &members[id];
    if (j.case_label && (!m->fixed || !m->shared)) JERR(token, "expected constant case label");
    if (!m->shared) receiver = require_receiver(c, token, receiver);
    if (j.static_init && m->shared && m->body) initialize_field(id);
    const char *code = m->shared ? format("jf%d", id) : format("(%s)->jf%d", receiver, id);
    JValue v = value(m->type, code);
    v.writable = !m->fixed;
    if (m->fixed && !m->body && !m->assigned && members[j.method].ctor &&
        m->owner == j.owner && receiver && !strcmp(receiver, "self")) v.blank = id;
    return v;
}

static void writable(JValue v, int pos) {
    if (v.blank && at(pos, '=')) { members[v.blank].assigned = true; return; }
    if (v.binding) locals[v.binding - 1].written = true;
    if (!v.writable) JERR(pos, "cannot modify a final variable or non-variable expression");
}

#include "micro_java_patterns.inc"

static JValue primary(void) {
    int t = j.pos;
    const char *self = members[j.method].shared ? NULL : "self";
    if (take('(')) {
        int type = type_at(j.pos);
        if (type < J_VOID && type >= J_SHORT && at(j.pos + 1, ')')) {
            j.pos += 2;
            JValue v = expression(13);
            if (v.exact && type != v.type) JERR(t, "wrong invokeExact return type");
            check_type(type, v.type, t);
            return value(type, format("((%s)(%s))", ctype(type), v.code));
        }
        JValue v = expression(1);
        expect(')');
        v.statement_expr = false;
        return v;
    }
    if (take('!') || take('-') || take('+') || take('~') || take(INC) || take(DEC)) {
        JValue v = expression(13);
        if (is_array(v.type)) JERR(t, "invalid Java array operation");
        JValue result = value(at(t, '!') ? J_BOOL : v.type, format("(%.*s%s)", NAME(t), v.code));
        if (at(t, '!')) result.pattern = -v.pattern;
        result.statement_expr = at(t, INC) || at(t, DEC);
        if (result.statement_expr) writable(v, t);
        return result;
    }
    if (at(t, K_SWITCH) && !j.case_label) return parse_switch(true);
    if (take(K_NEW)) {
        if (j.case_label) JERR(t, "expected constant case label");
        int c = type_at(j.pos++);
        if (c != J_UNKNOWN && at(j.pos, '[')) return new_array(c);
        if (c <= 0) JERR(t, "unknown Java class '%.*s'", NAME(t + 1));
        if (is_enum(c)) JERR(t, "cannot instantiate Java enum");
        if (classes[c].abstract) JERR(t, "cannot instantiate abstract Java type");
        return call(c, 0, NULL, true);
    }
    if (take(K_NULL)) return value(J_NULLREF, "0");
    if (take(K_TRUE) || take(K_FALSE)) return value(J_BOOL, at(t, K_TRUE) ? "1" : "0");
    if (tokens[t].kind < 0) {
        int type = tokens[j.pos++].kind;
        if (type == J_FLOAT || type == J_DOUBLE) return value(type, format("((%s)%.*s)", ctype(type), NAME(t)));
        return value(type, format("%.*s", NAME(t)));
    }
    if (take(K_THIS) || take(K_SUPER)) {
        if (!self) JERR(t, "no 'this' or 'super' in a static method");
        if (at(t, K_THIS)) return value(j.owner, self);
        int base = classes[j.owner].parent;
        if (!base && !classes[j.owner].iface) base = j.object;
        if (!base) JERR(t, "no Java superclass");
        expect('.');
        return member(base, name(), self, true);
    }
    name();
    JVar *v = local(t);
    if (v && !at(j.pos, '(')) {
        if (j.case_label && !v->fixed) JERR(t, "expected constant case label");
        if (v->type == J_HANDLE) return invoke(v->extra);
        if (v->type == J_ARENA) return arena_string();
        if (v->type == J_LOOKUP || v->type == J_LINKER) JERR(t, "unsupported Java foreign operation");
        JValue result = value(v->type, format("v%d", v->name));
        result.binding = (int)(v - locals) + 1;
        result.writable = !v->fixed;
        return result;
    }
    int c = class_id(t);
    if (c && take('.')) return member(c, name(), NULL, true);
    return member(j.owner, t, self, false);
}

static const unsigned char precedence[] = {
    ['='] = 1, [ADD_ASSIGN] = 1, [SUB_ASSIGN] = 1, [MUL_ASSIGN] = 1, [DIV_ASSIGN] = 1,
    [REM_ASSIGN] = 1, [AND_ASSIGN] = 1, [OR_ASSIGN] = 1, [XOR_ASSIGN] = 1, [SHL_ASSIGN] = 1, [SHR_ASSIGN] = 1,
    ['?'] = 2, [OR] = 3, [AND] = 4, ['|'] = 5, ['^'] = 6, ['&'] = 7, [EQ] = 8, [NE] = 8,
    [K_INSTANCEOF] = 9, ['<'] = 9, ['>'] = 9, [LE] = 9, [GE] = 9, [SHL] = 10, [SHR] = 10,
    ['+'] = 11, ['-'] = 11, ['*'] = 12, ['/'] = 12, ['%'] = 12
};

static const char *as_string(JValue v) {
    if (v.type > 0 && j.tostring) {
        JValue text = checked(J_STRING, format("jv%d(%s)", j.tostring, v.code));
        return format("jtext(%s)", text.code);
    }
    if (v.type > 0 || is_array(v.type)) {
        j.reftext = true;
        return format("jreftext(%s, %d)", v.code, v.type);
    }
    switch (v.type) {
    case J_NULLREF: return "\"null\"";
    case J_STRING: return format("jtext(%s)", v.code);
    case J_BOOL: return format("((%s) ? \"true\" : \"false\")", v.code);
    case J_INT: case J_LONG: case J_SHORT: case J_BYTE: return format("jnum((long long)(%s))", v.code);
    default: JERR(j.pos, "unsupported Java string conversion");
    }
}

static JValue expression(int prec) {
    if (++j.depth > J_DEPTH) JERR(j.pos, "Java expression nested too deeply");
    JValue a = primary();
    while (at(j.pos, '[') || at(j.pos, '.')) {
        if (take('[')) {
            if (!is_array(a.type)) JERR(j.pos, "expected a Java array");
            JValue index = expression(1);
            expect(']');
            a = subscript(a, index);
            continue;
        }
        expect('.');
        if (named(j.pos, "toString") && at(j.pos + 1, '(')) a = as_target(j.object, a);
        if (is_array(a.type)) {
            expect_name("length");
            a = checked(J_INT, format("jlength(%s)", a.code));
            continue;
        }
        if (a.type <= 0) JERR(j.pos, "unsupported Java receiver");
        a = member(a.type, name(), a.code, false);
    }
    if (take(INC) || take(DEC)) {
        if (is_array(a.type)) JERR(j.pos, "invalid Java array operation");
        writable(a, j.pos - 1);
        a = value(a.type, format("(%s%.*s)", a.code, NAME(j.pos - 1)));
        a.statement_expr = true;
    }
    while (tokens[j.pos].kind > 0 && precedence[tokens[j.pos].kind] >= prec) {
        int op = j.pos++, p = precedence[tokens[op].kind];
        if (at(op, K_INSTANCEOF)) {
            a = type_pattern(a, op, false);
            continue;
        }
        if (p == 1) writable(a, op);
        int saved = j.nlocal;
        if (p == 2) {
            check_type(J_BOOL, a.type, op);
            bind_patterns(a.pattern);
            JValue yes = expression(1);
            expect(':');
            j.nlocal = saved;
            bind_patterns(-a.pattern);
            JValue no = expression(2);
            j.nlocal = saved;
            if (yes.type == J_NULLREF && reference_type(no.type)) yes.type = no.type;
            check_type(yes.type, no.type, op);
            a = value(yes.type, format("(%s ? %s : %s)", a.code, yes.code, no.code));
            continue;
        }
        int sign = at(op, AND) ? 1 : at(op, OR) ? -1 : 0;
        bind_patterns(sign * a.pattern);
        JValue b = p == 1 ? target_expression(a.type) : expression(p + 1);
        j.nlocal = saved;
        int pattern = sign * join_patterns(sign * a.pattern, sign * b.pattern);
        if (at(op, '+') && (a.type == J_STRING || b.type == J_STRING)) {
            j.concat = true;
            a = value(J_STRING, format("jcat(%s, %s)", as_string(a), as_string(b)));
            continue;
        }
        if (is_array(a.type) && !at(op, '=') && !at(op, EQ) && !at(op, NE))
            JERR(op, "invalid Java array operation");
        if (is_array(b.type) && !is_array(a.type) && a.type != J_NULLREF) JERR(op, "incompatible Java array types");
        if (p != 1 && (a.type == J_NULLREF || b.type == J_NULLREF)) {
            int other = a.type == J_NULLREF ? b.type : a.type;
            if (p != 8 || (!reference_type(other) && other != J_NULLREF)) JERR(op, "invalid Java null operation");
        }
        int type = a.type;
        if (p == 1) {
            if (!at(op, '=') && (a.type > 0 || a.type == J_STRING))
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
        a.pattern = pattern;
        a.statement_expr = p == 1;
    }
    j.depth--;
    return a;
}

static int catch_type(void) {
    int pos = j.pos, type = read_type();
    if (!derives(type, j.throwable)) JERR(pos, "expected a Java throwable type");
    classes[type].matched = true;
    return type;
}

static void assertion_statement(void) {
    JValue cond = expression(1);
    check_type(J_BOOL, cond.type, j.pos);
    const char *msg = "\"null\"";
    if (take(':')) {
        JValue detail = expression(1);
        if (detail.type == J_CHAR || detail.type == J_FLOAT || detail.type == J_DOUBLE) {
            const char *fmt = detail.type == J_CHAR ? "%c" : "%g";
            const char *cast = detail.type == J_CHAR ? "int" : "double";
            msg = format("({ char *s = jalloc(48); snprintf(s, 48, \"%s\", (%s)(%s)); s; })",
                         fmt, cast, detail.code);
        } else msg = as_string(detail);
        if (g_cf.java_assertions && detail.type != J_BOOL && detail.type != J_STRING) j.concat = true;
    }
    expect(';');
    if (g_cf.java_assertions)
        OUT("{ if (!(%s)) { jfail(%d, %s); %s } }\n", cond.code, exception_tag(EX_AssertionError), msg, propagate());
    else OUT(";\n");
}

static void throw_statement(void) {
    JValue v = expression(1);
    if (v.type != J_NULLREF && !derives(v.type, j.throwable)) JERR(j.pos, "expected a Java throwable");
    expect(';');
    OUT("{ je = %s; if (!je) jfail(%d, \"throw null\"); %s }\n",
        v.code, exception_tag(EX_NullPointerException), propagate());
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
        if (t->loop || (reason == J_BREAK && at(t->start, K_SWITCH))) return i;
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
    } else if (t->label || at(t->start, K_SWITCH)) {
        OUT("goto j%s%d;\n", reason == J_BREAK ? "break" : "continue", t->start);
    } else {
        OUT("%s;\n", reason == J_BREAK ? "break" : "continue");
    }
}

static void try_statement(void) {
    int outer = j.handler, id = j.pos;
    bool resource = at(id, '(');
    int next = after_group(resource ? after_group(id, '(') : id, '{');
    bool catches = at(next, K_CATCH);
    while (at(next, K_CATCH)) next = after_group(after_group(next + 1, '('), '{');
    int fin = at(next, K_FINALLY) ? next : 0;
    if (!catches && !fin && !resource) JERR(next, "expected catch or finally after Java try block");
    JCleanup frame = {.outer = j.cleanup, .id = fin, .targets = j.targets};
    int type = members[j.method].type;
    OUT("{\n");
    if (fin) {
        j.cleanup = &frame;
        OUT("int jexit%d = 0;\n", fin);
        if (type != J_VOID) OUT("%s jresult%d = 0;\n", ctype(type), fin);
    }
    j.handler = catches ? id : fin ? fin : outer;
    if (resource) arena_block();
    else block();
    if (catches) {
        j.handler = fin ? fin : outer;
        OUT("goto done%d; catch%d: ;\n", id, id);
        int caught[J_CLASSES + 1] = {0};
        while (take(K_CATCH)) {
            expect('(');
            bool fixed = take(K_FINAL);
            int start = j.pos, common = 0;
            OUT("if (");
            do {
                int type = catch_type();
                for (int c = 1; c <= j.nclass; c++) {
                    if (!caught[c]) continue;
                    if (caught[c] == start && (derives(type, c) || derives(c, type)))
                        JERR(start, "related Java multi-catch alternatives");
                    if (derives(type, c)) JERR(start, "Java exception already caught");
                }
                caught[type] = start;
                OUT("%sjis%d(je)", common ? " || " : "", type);
                if (!common) common = type;
                else {
                    fixed = true;
                    while (!derives(type, common)) common = classes[common].parent;
                }
            } while (take('|'));
            int var = name(), saved = j.nlocal;
            expect(')');
            bind((JVar){.name = var, .type = common, .fixed = fixed});
            OUT(") { JObject *v%d = je; je = 0;\n", var);
            block();
            OUT("} else ");
            j.nlocal = saved;
        }
        OUT("{ %s } done%d: ;\n", propagate(), id);
    }
    j.handler = outer;
    if (fin) {
        expect(K_FINALLY);
        j.cleanup = frame.outer;
        /* A new exception or return in finally supersedes the pending one. */
        OUT("catch%d: ; JObject *jpending%d = je; je = 0;\n", fin, fin);
        block();
        OUT("if (jpending%d) { je = jpending%d; %s }\n", fin, fin, propagate());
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
    expect_name("System"); expect('.'); expect_name("out"); expect('.');
    bool newline = take_name("println");
    if (!newline) expect_name("print");
    expect('(');
    if (at(j.pos, ')') && newline) {
        OUT("printf(\"\\n\");\n");
    } else {
        JValue v = expression(1);
        const char *fmt, *arg = v.code;
        switch (v.type) {
        case J_CHAR: fmt = "%c"; break;
        case J_FLOAT: case J_DOUBLE: fmt = "%g"; arg = format("(double)(%s)", arg); break;
        case J_INT: case J_SHORT: case J_BYTE: case J_LONG:
            fmt = "%lld"; arg = format("(long long)(%s)", arg); break;
        default: fmt = "%s"; arg = as_string(v);
        }
        OUT("printf(\"%s%s\", %s);\n", fmt, newline ? "\\n" : "", arg);
    }
    expect(')');
}

static void expression_list(bool list) {
    for (;;) {
        int start = j.pos;
        JValue v = expression(1);
        if (!v.statement_expr) JERR(start, "expected Java statement expression");
        OUT("%s", v.code);
        if (!list || !take(',')) return;
        OUT(", ");
    }
}

/* Both forms of for share the local declaration prefix. Only an enhanced
 * loop consumes its body here. */
static bool simple_statement(bool for_init) {
    bool fixed = take(K_FINAL);
    if (j.ffm && foreign_declaration()) return false;
    bool infer = at(j.pos + 1, ID) && take_name("var");
    if (!infer && !fixed && !at(j.pos, K_CONST) && (type_at(j.pos) == J_UNKNOWN || at(j.pos + 1, '.'))) {
        expression_list(for_init);
        return false;
    }
    int type = infer ? J_UNKNOWN : read_type();
    int token = name();
    if (for_init && take(':')) {
        enhanced_for(type, token, fixed);
        return true;
    }
    if (infer) {
        if (!take('=') || at(j.pos, '{')) JERR(token, "var requires a typed initializer");
        JValue init = expression(1);
        if (init.type == J_VOID || init.type == J_NULLREF || at(j.pos, ','))
            JERR(token, "var requires one non-null typed initializer");
        bind((JVar){.name = token, .type = init.type, .fixed = fixed});
        OUT("%s v%d = %s", ctype(init.type), token, init.code);
        return false;
    }
    for (;;) {
        OUT("%s v%d", ctype(type), token);
        if (take('=')) {
            JValue init = at(j.pos, '{') ? array_literal(type) : target_expression(type);
            check_type(type, init.type, token);
            OUT(" = %s", init.code);
        } else if (fixed) JERR(token, "final local needs an initializer");
        bind((JVar){.name = token, .type = type, .fixed = fixed});
        if (!take(',')) return false;
        OUT("; ");
        token = name();
    }
}

static void block(void) {
    int saved = j.nlocal;
    expect('{');
    OUT("{\n");
    while (!take('}')) statement();
    OUT("}\n");
    j.nlocal = saved;
}

static void loop_body(void) {
    JTarget *t = &j.target[j.targets];
    if (t->label) OUT("{ ");
    statement();
    if (t->label) OUT("jcontinue%d: ; }\n", t->start);
}

static JValue condition(void) {
    JValue cond = expression(1);
    check_type(J_BOOL, cond.type, j.pos);
    return cond;
}

#include "micro_java_switch.inc"

static void statement_body(void) {
    int start = j.pos;
    switch (tokens[start].kind) {
    case '{': block(); return;
    case K_DO:
        j.pos++;
        OUT("do ");
        loop_body();
        expect(K_WHILE); expect('(');
        OUT("while (%s);\n", condition().code);
        expect(')');
        break;
    case K_IF: case K_WHILE: {
        int saved = j.nlocal;
        j.pos++;
        expect('(');
        JValue cond = condition();
        expect(')');
        OUT("%.*s (%s) ", NAME(start), cond.code);
        bind_patterns(cond.pattern);
        if (at(start, K_WHILE)) loop_body();
        else statement();
        j.nlocal = saved;
        bool exits = j.abrupt;
        if (at(start, K_IF) && take(K_ELSE)) {
            OUT("else ");
            bind_patterns(-cond.pattern);
            statement();
            j.nlocal = saved;
            if (j.abrupt) bind_patterns(cond.pattern);
        }
        if (at(start, K_IF) && exits) bind_patterns(-cond.pattern);
        return;
    }
    case K_FOR: {
        int saved = j.nlocal;
        j.pos++;
        expect('(');
        OUT("{ ");
        if (at(j.pos, ';') || !simple_statement(true)) {
            expect(';'); OUT("; for (; ");
            if (!at(j.pos, ';')) {
                JValue cond = condition();
                bind_patterns(cond.pattern);
                OUT("%s", cond.code);
            }
            expect(';'); OUT("; ");
            if (!at(j.pos, ')')) expression_list(true);
            expect(')'); OUT(") ");
            loop_body();
        }
        OUT("}\n");
        j.nlocal = saved;
        return;
    }
    case K_SWITCH: parse_switch(false); return;
    case K_ASSERT: j.pos++; assertion_statement(); return;
    case K_TRY: j.pos++; try_statement(); return;
    case K_THROW: j.pos++; throw_statement(); return;
    case K_RETURN:
        j.pos++;
        if (at(j.pos, ';')) {
            if (j.method != j.entry && members[j.method].type != J_VOID)
                JERR(start, "missing Java return value");
            transfer(J_RETURN, 0, j.method == j.entry ? "0" : NULL);
        } else {
            JValue result = target_expression(members[j.method].type);
            check_type(members[j.method].type, result.type, start);
            transfer(J_RETURN, 0, result.code);
        }
        break;
    case K_BREAK: case K_CONTINUE: {
        int reason = at(j.pos++, K_BREAK) ? J_BREAK : J_CONTINUE;
        transfer(reason, jump_target(reason, at(j.pos, ID) ? name() : 0), NULL);
        break;
    }
    default:
        if (named(j.pos, "System")) print_statement();
        else {
            if (!at(j.pos, ';')) simple_statement(false);
            OUT(";\n");
        }
    }
    expect(';');
}

static void java_debug_line(int pos) {
    unsigned file = units[tokens[pos].unit].debug_file;
    OUT(CF_DEBUG_MARK, file ? file : 1u, file ? (unsigned)tokens[pos].line : 0u);
}

static void statement(void) {
    if (CF_DEBUG) java_debug_line(j.pos);
    if (++j.depth > J_DEPTH) JERR(j.pos, "Java statements nested too deeply");
    size_t used = j.used;
    j.abrupt = false;
    int label = 0;
    if (at(j.pos, ID) && at(j.pos + 1, ':')) {
        label = name();
        expect(':');
        for (int i = 1; i <= j.targets; i++)
            if (j.target[i].label && same(j.target[i].label, label))
                JERR(label, "duplicate Java label '%.*s'", NAME(label));
    }
    bool loop = at(j.pos, K_FOR) || at(j.pos, K_WHILE) || at(j.pos, K_DO);
    bool wrap = label || at(j.pos, K_SWITCH), target = wrap || loop;
    if (wrap) OUT("{ ");
    int kind = tokens[j.pos].kind;
    if (target) j.target[++j.targets] = (JTarget){j.pos, label, loop};
    if (label && at(j.pos, ID) && at(j.pos + 1, ':')) statement();
    else statement_body();
    if (wrap) OUT("jbreak%d: ; }\n", j.target[j.targets].start);
    if (target) j.targets--;
    if (kind != '{' || label)
        j.abrupt = kind == K_RETURN || kind == K_THROW || kind == K_BREAK || kind == K_CONTINUE;
    j.used = used;
    j.depth--;
}

#include "micro_java_threads.inc"
#include "micro_java_net.inc"

/* Generated objects share a layout. Field IDs belong to their declaring
 * class, so inherited and hidden fields never alias one another. */
static void emit_runtime(void) {
    mb_emit_prelude(j.out);
    if (j.ffm) OUT("#include <ctype.h>\n#include <math.h>\n");
    if (j.objects || j.arrays || j.strings || j.ffm || j.exceptions) OUT("#include <stdlib.h>\n#include <string.h>\n");
    OUT("static const char *jtext(const char *s) { return s ? s : \"null\"; }\n");
    OUT("static const char *jreftext(void *, int);\n");
    OUT("typedef struct JObject JObject;\n");
    if (j.thread) thread_prelude();
    else if (j.exceptions) OUT("static JObject *je;\n");
    if (j.exceptions) OUT("static void jfail(int, const char *);\n");
    if (j.exceptions || j.strings) OUT("static void *jalloc(size_t); static void jfree(void);\n");
    if (j.arrays || j.strings) OUT("static const char *jcat(const char *, const char *); static const char *jnum(long long);\n");
    if (j.arrays) array_runtime();
    OUT("struct JObject { int tag;\n");
    if (j.exceptions && !j.message) OUT("const char *jf0;\n");
    if (j.net) OUT("struct JEndpoint *net;\n");
    if (j.thread) OUT("pthread_t tid; int state; bool interrupted; JObject *pending, *nextThread;\n");
    if (j.arrows) OUT("JObject *outer;\n");
    if (j.enums) OUT("const char *ename; int ordinal;\n");
    if (j.object) OUT("void *payload;\n");
    for (int i = 1; i <= j.nmember; i++) {
        JMember *m = &members[i];
        if (!m->method && !m->shared) OUT("%s jf%d;\n", ctype(m->type), i);
    }
    OUT("};\n");
    if (j.exceptions) {
        OUT("static void jfail(int tag, const char *msg) { je = jalloc(sizeof(JObject)); "
            "je->tag = tag; je->jf%d = msg; }\n", j.message);
        OUT("static JObject *jnonnull(JObject *o) { if (!o) jfail(%d, \"null receiver\"); return o; }\n",
            exception_tag(EX_NullPointerException));
    }
    if (j.object) OUT("static JObject *jbox(void *p, int type) { if (!p) return 0;\n"
                      "JObject *o = jalloc(sizeof(JObject)); o->tag = type; o->payload = p; return o; }\n");
    for (int c = 1; c <= j.nclass; c++) OUT("static bool jis%d(JObject *o);\n", c);
    for (int i = 1; i <= j.nmember; i++) {
        JMember *m = &members[i];
        if (!m->method && m->shared) OUT("static %s jf%d;\n", ctype(m->type), i);
    }
    if (j.enums) enum_runtime();
}

/* Object and array references can be null even when their static type is
 * known. Unwrap strings and arrays passed as Object before formatting. */
static void emit_reference_text(void) {
    OUT("static const char *jreftext(void *p, int t) {\n"
        "if (!p) return \"null\";\n"
        "if (t > 0) { JObject *o = p; t = o->tag;\n");
    if (j.object) OUT("if (t == %d) return o->payload; if (t < 0) p = o->payload;\n", J_STRING);
    if (j.enums) OUT("if (o->ename) return o->ename;\n");
    OUT("}\nint rank = 0; while (t <= %d) { rank++; t += %d; }\n"
        "const char *name = \"java.lang.Object\";\n", -J_DIM + J_CLASSES, J_DIM);
    for (int c = 1; c <= j.nclass; c++)
        if (c != j.object) OUT("if (t == %d) name = \"%.*s\";\n", c, NAME(classes[c].name));
    OUT("if (t == %d) name = \"java.lang.String\";\n"
        "size_t len = strlen(name) + rank + 16; char *s = jalloc(len);\n"
        "for (int i = 0; i < rank; i++) s[i] = '[';\n"
        "unsigned hash = (unsigned)((unsigned long long)p >> 3) * 2654435761u;\n"
        "if (t < 0 && t != %d) snprintf(s+rank, len-rank, \"%%c@%%x\", \" IJZCFD BS\"[-t], hash);\n"
        "else snprintf(s+rank, len-rank, rank ? \"L%%s;@%%x\" : \"%%s@%%x\", name, hash);\n"
        "return s; }\n", J_STRING, J_STRING);
}

/* A numeric '+' must remain synthesizable for --verilog. */
static void emit_heap(void) {
    if (j.reftext && !j.exceptions && !j.strings) OUT("#include <stdlib.h>\n#include <string.h>\n");
    if (j.exceptions || j.concat || j.reftext) {
        mb_puts(j.out,
            "typedef struct JMem { struct JMem *next; } JMem;\n"
            "static JMem *jheap;\n"
            "static void *jalloc(size_t size) {\n"
            "    JMem *b = calloc(1, sizeof(JMem) + size);\n"
            "    if (!b) abort();\n");
        if (j.thread) OUT("    pthread_mutex_lock(&jlock);\n");
        OUT("    b->next = jheap; jheap = b;\n");
        if (j.thread) OUT("    pthread_mutex_unlock(&jlock);\n");
        mb_puts(j.out,
            "    return b + 1;\n"
            "}\n"
            "static void jfree(void) {\n"
            "    while (jheap) { JMem *b = jheap; jheap = b->next; free(b); }\n"
            "}\n");
    }
    if (j.reftext) emit_reference_text();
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
    for (int i = 1; i <= j.nmember; i++) {
        JMember *m = &members[i];
        if (!m->method) continue;
        if (m->ctor) {
            if (!j.objects) continue;
            OUT("static void jc%d(", i); parameters(m, true); OUT(";\n");
            OUT("static JObject *jn%d(", i); parameters(m, false); OUT(";\n");
            continue;
        }
        if (m->intrinsic) OUT("#define jm%d j%.*s_%.*s\n", i, NAME(classes[m->owner].name), NAME(m->name));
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
    if (m->shared && m->initialized) return;
    if (m->initializing) JERR(m->name, "cyclic Java field initializer");
    m->initializing = true;
    int pos = j.pos, owner = j.owner;
    size_t used = j.used;
    j.pos = m->body;
    j.owner = m->owner;
    if (constant_id(m->owner, id)) {
        initialize_constant(id);
    } else {
        JValue init = at(j.pos, '{') ? array_literal(m->type) : target_expression(m->type);
        check_type(m->type, init.type, m->name);
        expect(';');
        mb_printf(j.static_init ? j.preamble : j.out, "%sjf%d = %s;\n", m->shared ? "" : "self->", id, init.code);
    }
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

static void constructor(int id) {
    JMember *m = &members[id];
    int c = m->owner, base = classes[c].parent;
    begin_method(c, id);
    if (CF_DEBUG && m->body) java_debug_line(m->name);
    OUT("static void jc%d(", id); parameters(m, true); OUT(" {\n");
    begin_body();
    j.pos = m->body + 1;
    bool explicit = m->body && at(j.pos + 1, '(') && (at(j.pos, K_THIS) || at(j.pos, K_SUPER));
    bool delegate = explicit && at(j.pos, K_THIS);
    if (explicit) {
        j.pos++;
        if (delegate || base) OUT("%s;\n", call(delegate ? c : base, 0, "self", true).code);
        else { expect('('); expect(')'); }
        expect(';');
    } else if (base) {
        OUT("%s;\n", invoke_java(base, 0, "self", true, NULL, 0).code);
    }
    for (int i = 1; i <= j.nmember; i++)
        if (members[i].owner == c && !members[i].shared) members[i].assigned = delegate;
    if (!delegate) {
        j.nlocal = 0;
        initialize_fields(c, false);
        begin_method(c, id);
    }
    if (m->body) while (!take('}')) statement();
    for (int i = 1; i <= j.nmember; i++) {
        JMember *field = &members[i];
        if (field->owner == c && !field->method && field->fixed && !field->body && !field->assigned)
            JERR(field->name, "final field '%.*s' needs an initializer", NAME(field->name));
    }
    end_body();
    OUT("}\nstatic JObject *jn%d(", id); parameters(m, false);
    OUT(" { JObject *self = jalloc(sizeof(JObject)); self->tag = %d; jc%d(self", c, id);
    arguments(m);
    OUT("); return self; }\n");
}

static void emit_method(int id) {
    JMember *m = &members[id];
    if (!m->body || m->intrinsic) return;
    begin_method(m->owner, id);
    if (CF_DEBUG) java_debug_line(m->name);
    signature(id, false);
    if (id == j.tostring) {
        j.reftext = true;
        OUT(" { return jreftext(self, %d); }\n", j.object);
        return;
    }
    j.pos = m->body + 1;
    OUT(" {\n");
    begin_body();
    while (!take('}')) statement();
    end_body();
    if (id == j.entry) OUT("return 0;\n");
    OUT("}\n");
}

static void emit_dispatch(int id) {
    JMember *m = &members[id];
    signature(id, true);
    OUT(" {\n");
    /* Implicit conversions accept null. Explicit calls check the receiver first. */
    if (id == j.tostring) OUT("if (!self) return 0;\n");
    for (int tag = 1; tag <= j.nclass + j.nlambda; tag++) {
        JLambda *l = tag > j.nclass ? &lambdas[tag - j.nclass - 1] : NULL;
        int c = l ? l->iface : tag;
        if ((!l && classes[c].abstract) || !derives(c, m->owner)) continue;
        int target = lookup(c, m->name, id, false);
        bool lambda = l && target == l->sam;
        if (!lambda && target == id) continue;
        OUT("if (self->tag == %d) { %s%s%d(self", tag, m->type == J_VOID ? "" : "return ",
            lambda ? "jlambda" : "jm", lambda ? tag - j.nclass - 1 : target);
        arguments(m);
        OUT(");%s }\n", m->type == J_VOID ? " return;" : "");
    }
    if (m->body) {
        OUT("%sjm%d(self", m->type == J_VOID ? "" : "return ", id);
        arguments(m);
        OUT(");\n");
    } else if (m->type != J_VOID) OUT("return 0;\n");
    OUT("}\n");
}

void micro_java_to_c(const char *src, const char *path, MicroBuf *out) {
    memset(&j, 0, sizeof(j));
    j.out = j.preamble = out;
    load_sources(src, path);
    index_program();
    emit_runtime();
    forward_declarations();
    if (j.thread) thread_runtime();
    if (j.net) network_runtime();
    mb_init(&j.body);
    if (j.objects) {
        for (int i = 1; i <= j.nmember; i++) if (members[i].ctor) constructor(i);
    }
    for (int i = 1; i <= j.nmember; i++) {
        if (members[i].method && !members[i].ctor) emit_method(i);
    }
    if (j.wrapper && j.entry) {
        if (CF_DEBUG) java_debug_line(members[j.entry].name);
        OUT("int main(%s) { int status = 0;\n", j.argv ? "int argc, char **argv" : "void");
        if (j.thread) OUT("jthreads_init();\n");
        begin_body();
        j.static_init = true;
        for (int c = 1; c <= j.nclass; c++) {
            begin_method(c, j.entry);
            j.nlocal = 0;
            initialize_fields(c, true);
        }
        j.static_init = false;
        end_body();
        if (j.argv) {
            OUT("JArray *args = jarray(argc - 1, sizeof(char *));\n"
                "for (int i = 1; i < argc; i++) ((char **)args->data)[i-1] = argv[i];\n");
        }
        OUT("status = jm%d(%s);\n", j.entry, j.argv ? "args" : "");
        if (j.exceptions) OUT("failed: if (je) { fprintf(stderr, \"%%s: %%s\\n\", "
                              "je->tag == %d ? \"AssertionError\" : \"Uncaught exception\", jtext(je->jf%d)); status = 1; }\n",
                              exception_tag(EX_AssertionError), j.message);
        if (j.thread) OUT("jthreads_finish();\n");
        if (j.net) OUT("jnet_finish();\n");
        if (j.exceptions || j.concat) OUT("jfree();\n");
        OUT("return status; }\n");
    }
    for (int i = 0; i < j.nlambda; i++) emit_lambda(i);
    mb_free(&j.body);
    if (CF_DEBUG) OUT(CF_DEBUG_MARK, 1u, 0u);
    for (int i = 1; i <= j.nmember; i++)
        if (members[i].method && !members[i].shared && !members[i].ctor) emit_dispatch(i);
    emit_type_tests();
    emit_heap();
}
