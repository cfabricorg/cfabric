/* OpenQASM 2 + OpenQASM 3 declaration subset frontend.
 *
 * Translates a quantum circuit into a small C program that drives the
 * cfrt_q_* statevector runtime (src/runtime/q/q_core.c) and hands that
 * program to the ordinary C frontend, so every native output path the C
 * frontend has (JIT, --exe, -c, --verilog) works unchanged.
 *
 * Supported: OPENQASM 2.0/3.0 and include directives (skipped), qreg/creg,
 * qubit/bit declarations, measure/reset (indexed, register-wide, discard,
 * assignment and declaration forms), barrier, if with classical expressions
 * and blocks, user-defined gate and def subroutines (inlined with parameter
 * and qubit substitution), gate modifiers ctrl/negctrl with counts,
 * gphase, the U primitive, and the standard gates.
 */
#include "frontend/frontend.h"
#include "cfabric_ir.h"
#include "ir/rt_caps.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if CF_FRONTEND_QASM

#define QASM_EXPR 512
#define QASM_MAX_SHOTS 10000000

static long long qasm_opt_shots = 1;
static unsigned long long qasm_opt_seed = 0;
enum { QB_STATE = 0, QB_STAB, QB_DM, QB_AUTO };
static int qasm_opt_backend = QB_STATE;
static double qasm_opt_noise = 0.0;
static int qasm_opt_noise_model = 0;   /* 0 depolarize, 1 bitflip, 2 phaseflip */
#define QASM_STAB_MAX_QUBITS 1024

static const char *qopt_value(int argc, char **argv, int *index, const char *flag) {
    const char *arg = argv[*index];
    size_t n = strlen(flag);
    if (strncmp(arg, flag, n) != 0) return NULL;
    if (arg[n] == '=') return arg + n + 1;
    if (arg[n] != '\0') return NULL;
    if (*index + 1 >= argc) cf_die(0, "%s requires a value", flag);
    return argv[++*index];
}

int qasm_runtime_groups(void) {
    if (qasm_opt_backend == QB_AUTO) {
        if (qasm_opt_noise > 0.0 || getenv("CF_QASM_STATE"))
            return 1u << CF_RT_GROUP_Q;
        return (1u << CF_RT_GROUP_Q) | (1u << CF_RT_GROUP_STAB);
    }
    return 1u << (qasm_opt_backend == QB_STAB ? CF_RT_GROUP_STAB
                 : qasm_opt_backend == QB_DM ? CF_RT_GROUP_QDM
                 : CF_RT_GROUP_Q);
}

CfFrontendOption qasm_cli_option(int argc, char **argv, int *index) {
    const char *v;
    char *end;
    unsigned long long val;
    v = qopt_value(argc, argv, index, "--qasm-shots");
    if (v) {
        long long shots = strtoll(v, &end, 10);
        if (end == v || *end != '\0' || shots < 1 || shots > QASM_MAX_SHOTS)
            cf_die(0, "--qasm-shots expects an integer in 1..%d", QASM_MAX_SHOTS);
        qasm_opt_shots = shots;
        return CF_FRONTEND_HANDLED;
    }
    v = qopt_value(argc, argv, index, "--qasm-seed");
    if (v) {
        val = strtoull(v, &end, 0);
        if (end == v || *end != '\0')
            cf_die(0, "--qasm-seed expects an unsigned integer");
        qasm_opt_seed = val;
        return CF_FRONTEND_HANDLED;
    }
    v = qopt_value(argc, argv, index, "--qasm-backend");
    if (v) {
        if (!strcmp(v, "state")) qasm_opt_backend = QB_STATE;
        else if (!strcmp(v, "stab")) qasm_opt_backend = QB_STAB;
        else if (!strcmp(v, "dm")) qasm_opt_backend = QB_DM;
        else if (!strcmp(v, "auto")) qasm_opt_backend = QB_AUTO;
        else cf_die(0, "--qasm-backend expects state, stab, dm or auto");
        return CF_FRONTEND_HANDLED;
    }
    v = qopt_value(argc, argv, index, "--qasm-noise");
    if (v) {
        double d = strtod(v, &end);
        if (end == v || *end != '\0' || d < 0.0 || d > 1.0)
            cf_die(0, "--qasm-noise expects a probability in 0..1");
        qasm_opt_noise = d;
        return CF_FRONTEND_HANDLED;
    }
    v = qopt_value(argc, argv, index, "--qasm-noise-model");
    if (v) {
        if (!strcmp(v, "depolarizing")) qasm_opt_noise_model = 0;
        else if (!strcmp(v, "bitflip")) qasm_opt_noise_model = 1;
        else if (!strcmp(v, "phaseflip")) qasm_opt_noise_model = 2;
        else cf_die(0, "--qasm-noise-model expects depolarizing, bitflip or phaseflip");
        return CF_FRONTEND_HANDLED;
    }
    return CF_FRONTEND_UNHANDLED;
}

enum { Q_IDENT, Q_NUM, Q_STR, Q_SYM, Q_EOF };

typedef struct {
    int kind, off, len, line;
} QTok;

typedef struct {
    char name[64];
    long long size, base;
} QReg;

typedef struct {
    char name[64];
    char params[4][32];
    int nparams;
    char qubits[8][32];
    int nqubits;
    int body_start, body_end;
} QGateDef;

typedef struct {
    char name[32];
    long long size;     /* 0 = scalar qubit, >0 = qubit array */
    int ckind;          /* 0 qubit, 1 qubit array, 2 integer, 3 float */
} QDefParam;

typedef struct {
    char name[64];
    int nparams;
    QDefParam params[8];
    int body_start, body_end;
} QDef;

typedef struct {
    char name[64];
    char expr[QASM_EXPR];
    double val;
    int is_int;
    long long ival;
} QConst;

typedef struct {
    long long base, size;
} QArg;

typedef struct {
    int n;
    long long q[16];
    int neg[16];
} QControls;

typedef struct {
    int n;
    const char *names[8];
    QArg vals[8];
} QFrame;

typedef struct {
    int n;
    const char *names[8];
    const char *vals[8];
} QSub;

typedef struct {
    char name[64];
    int is_float;
    int is_bool;
} QVar;

typedef struct {
    const char *src;
    QTok *t;
    int nt, pos;
    char *out;
    size_t olen, ocap;
    QReg qregs[32];
    int nqreg;
    QReg cregs[32];
    int ncreg;
    QGateDef gates[64];
    int ngates;
    QDef defs[32];
    int ndefs;
    QConst consts[64];
    int nconsts;
    long long total;
    int cond_used;
    int funcs_used;
    int backend;
    double noise;
    int noise_model;
    int probe;
    int nonclifford;
    QVar vars[64];
    int nvars;
} QParse;

static const char *g_qasm_cur_file;
static int g_qasm_include_depth;
static char g_qasm_inc_paths[16][1024];
static char *g_qasm_expand_buf;

static void qdie(int line, const char *fmt, ...) __attribute__((noreturn));
static void qdie(int line, const char *fmt, ...) {
    char buf[512], msg[1200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (g_qasm_cur_file && g_qasm_cur_file[0])
        snprintf(msg, sizeof msg, "%s:%s", g_qasm_cur_file, buf);
    else
        snprintf(msg, sizeof msg, "%s", buf);
    cf_die(line, "qasm: %s", msg);
}

static void qout(QParse *p, const char *fmt, ...) {
    char tmp[2048];
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof tmp) qdie(0, "generated line too long");
    if (p->olen + (size_t)n + 1 > p->ocap) {
        size_t cap = p->ocap ? p->ocap * 2 : 4096;
        while (cap < p->olen + (size_t)n + 1) cap *= 2;
        p->out = realloc(p->out, cap);
        if (!p->out) qdie(0, "out of memory");
        p->ocap = cap;
    }
    memcpy(p->out + p->olen, tmp, (size_t)n + 1);
    p->olen += (size_t)n;
}

static void qappend(QParse *p, const char *text) {
    size_t len = strlen(text);
    if (!len) return;
    if (p->olen + len + 1 > p->ocap) {
        size_t cap = p->ocap ? p->ocap * 2 : 4096;
        while (cap < p->olen + len + 1) cap *= 2;
        p->out = realloc(p->out, cap);
        if (!p->out) qdie(0, "out of memory");
        p->ocap = cap;
    }
    memcpy(p->out + p->olen, text, len + 1);
    p->olen += len;
}

static QTok *qtok(QParse *p) { return &p->t[p->pos]; }

static int qtxt(QParse *p, QTok *t, const char *s) {
    return t->len == (int)strlen(s) && memcmp(p->src + t->off, s, (size_t)t->len) == 0;
}

/* --- tokenizer ---------------------------------------------------------- */

/* AUDIT[ORANGE] QASM-13 (source): accepts malformed numbers (1.2.3, 1e); lacks QASM3 bases/escapes */
static void qlex(QParse *p) {
    const char *s = p->src;
    size_t i = 0, n = strlen(s);
    int line = 1, cap = 256;
    p->t = malloc((size_t)cap * sizeof(QTok));
    if (!p->t) qdie(0, "out of memory");
    while (i < n) {
        char c = s[i];
        if (c == '\n') { line++; i++; continue; }
        if (c == ' ' || c == '\t' || c == '\r') { i++; continue; }
        if (c == '/' && s[i + 1] == '/') {
            while (i < n && s[i] != '\n') i++;
            continue;
        }
        if (c == '/' && s[i + 1] == '*') {
            i += 2;
            while (i < n && !(s[i] == '*' && s[i + 1] == '/')) {
                if (s[i] == '\n') line++;
                i++;
            }
            if (i >= n) qdie(line, "unterminated block comment");
            i += 2;
            continue;
        }
        if (p->nt == cap) {
            cap *= 2;
            p->t = realloc(p->t, (size_t)cap * sizeof(QTok));
            if (!p->t) qdie(0, "out of memory");
        }
        {
            QTok *t = &p->t[p->nt++];
            char c2 = s[i + 1];
            t->off = (int)i;
            t->line = line;
            if (c == '"') {
                i++;
                t->kind = Q_STR;
                t->off = (int)i;
                while (i < n && s[i] != '"') {
                    if (s[i] == '\n') qdie(line, "unterminated string");
                    i++;
                }
                if (i >= n) qdie(line, "unterminated string");
                t->len = (int)i - t->off;
                i++;
                continue;
            }
            if ((c >= '0' && c <= '9') ||
                (c == '.' && c2 >= '0' && c2 <= '9')) {
                int st = (int)i;
                t->kind = Q_NUM;
                while (i < n && ((s[i] >= '0' && s[i] <= '9') || s[i] == '.')) i++;
                if (i < n && (s[i] == 'e' || s[i] == 'E')) {
                    i++;
                    if (i < n && (s[i] == '+' || s[i] == '-')) i++;
                    while (i < n && s[i] >= '0' && s[i] <= '9') i++;
                }
                t->len = (int)i - st;
                continue;
            }
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_') {
                int st = (int)i;
                t->kind = Q_IDENT;
                while (i < n && ((s[i] >= 'A' && s[i] <= 'Z') ||
                                 (s[i] >= 'a' && s[i] <= 'z') ||
                                 (s[i] >= '0' && s[i] <= '9') || s[i] == '_'))
                    i++;
                t->len = (int)i - st;
                continue;
            }
            t->kind = Q_SYM;
            if ((c == '-' && c2 == '>') || (c == '=' && c2 == '=') ||
                (c == '&' && c2 == '&') || (c == '|' && c2 == '|') ||
                (c == '!' && c2 == '=') || (c == '<' && c2 == '=') ||
                (c == '>' && c2 == '=') || (c == '*' && c2 == '*') ||
                (c == '<' && c2 == '<') || (c == '>' && c2 == '>') ||
                ((c == '+' || c == '-' || c == '*' || c == '/' || c == '%') &&
                 c2 == '=')) {
                t->len = 2; i += 2;
            } else { t->len = 1; i++; }
        }
    }
    if (p->nt == cap) {
        cap *= 2;
        p->t = realloc(p->t, (size_t)cap * sizeof(QTok));
        if (!p->t) qdie(0, "out of memory");
    }
    p->t[p->nt].kind = Q_EOF;
    p->t[p->nt].off = (int)n;
    p->t[p->nt].len = 0;
    p->t[p->nt].line = line;
    p->nt++;
}

/* --- parser helpers ----------------------------------------------------- */

static void qadvance(QParse *p) {
    if (p->t[p->pos].kind != Q_EOF) p->pos++;
}

static void qexpect(QParse *p, const char *sym) {
    QTok *t = qtok(p);
    if (!qtxt(p, t, sym)) qdie(t->line, "expected '%s'", sym);
    qadvance(p);
}

static QTok qexpect_ident(QParse *p, const char *what) {
    QTok *t = qtok(p);
    if (t->kind != Q_IDENT) qdie(t->line, "expected %s", what);
    qadvance(p);
    return *t;
}

static long long qexpect_int(QParse *p, const char *what) {
    QTok *t = qtok(p);
    long long v = 0;
    int i;
    if (t->kind != Q_NUM) qdie(t->line, "expected %s", what);
    for (i = 0; i < t->len; i++) {
        char c = p->src[t->off + i];
        if (c < '0' || c > '9') qdie(t->line, "expected integer %s", what);
        v = v * 10 + (c - '0');
        if (v > 1000000) qdie(t->line, "%s is too large", what);
    }
    qadvance(p);
    return v;
}

static void qtok_str(QParse *p, QTok *t, char *out, size_t cap) {
    if ((size_t)t->len >= cap) qdie(t->line, "identifier too long");
    memcpy(out, p->src + t->off, (size_t)t->len);
    out[t->len] = '\0';
}

static void qskip_to_semi(QParse *p) {
    while (qtok(p)->kind != Q_EOF && !qtxt(p, qtok(p), ";")) qadvance(p);
    if (qtok(p)->kind == Q_EOF) qdie(qtok(p)->line, "expected ';'");
    qadvance(p);
}

/* Find the matching '}' for an already-consumed '{'. Records the body token
 * range [first, closing-brace) and leaves the cursor after the '}'. */
static void qskip_block(QParse *p, int *start, int *end) {
    int depth = 1;
    *start = p->pos;
    while (p->pos < p->nt) {
        QTok *t = qtok(p);
        if (t->kind == Q_EOF) qdie(t->line, "unterminated '{' block");
        if (qtxt(p, t, "{")) depth++;
        else if (qtxt(p, t, "}")) {
            depth--;
            if (depth == 0) { *end = p->pos; qadvance(p); return; }
        }
        qadvance(p);
    }
    qdie(qtok(p)->line, "unterminated '{' block");
}

/* --- numeric parameter expressions -------------------------------------- */

static void qexpr_put(QParse *p, char *b, int *n, int cap, const char *s) {
    int k = (int)strlen(s);
    if (*n + k >= cap) qdie(qtok(p)->line, "parameter expression too long");
    memcpy(b + *n, s, (size_t)k + 1);
    *n += k;
}

static QVar *qvar_lookup(QParse *p, const char *name) {
    int i;
    for (i = p->nvars - 1; i >= 0; i--)
        if (!strcmp(p->vars[i].name, name)) return &p->vars[i];
    return NULL;
}

static const char *qexpr_func(const char *name) {
    if (!strcmp(name, "sin") || !strcmp(name, "cos") || !strcmp(name, "tan") ||
        !strcmp(name, "exp") || !strcmp(name, "sqrt")) return name;
    if (!strcmp(name, "ln")) return "log";
    return NULL;
}

static void qexpr_sum(QParse *p, char *b, int *n, int cap, QSub *sub);

/* AUDIT[RED] QASM-07 (source): omits true/false/shifts/%; outer var shadows for-loop var in angle */
static void qexpr_atom(QParse *p, char *b, int *n, int cap, QSub *sub) {
    QTok *t = qtok(p);
    if (t->kind == Q_NUM) {
        char tmp[64];
        if (t->len >= (int)sizeof tmp) qdie(t->line, "number too long");
        memcpy(tmp, p->src + t->off, (size_t)t->len);
        tmp[t->len] = '\0';
        qexpr_put(p, b, n, cap, tmp);
        qadvance(p);
    } else if (qtxt(p, t, "(")) {
        qadvance(p);
        qexpr_put(p, b, n, cap, "(");
        qexpr_sum(p, b, n, cap, sub);
        qexpr_put(p, b, n, cap, ")");
        qexpect(p, ")");
    } else if (t->kind == Q_IDENT) {
        char nm[64];
        const char *fn;
        int i;
        qtok_str(p, t, nm, sizeof nm);
        if (!strcmp(nm, "pi")) {
            qexpr_put(p, b, n, cap, "3.14159265358979323846");
            qadvance(p);
            return;
        }
        if (sub) {
            for (i = 0; i < sub->n; i++) {
                if (!strcmp(sub->names[i], nm)) {
                    qexpr_put(p, b, n, cap, "(");
                    qexpr_put(p, b, n, cap, sub->vals[i]);
                    qexpr_put(p, b, n, cap, ")");
                    qadvance(p);
                    return;
                }
            }
        }
        {
            QVar *qv = qvar_lookup(p, nm);
            if (qv) {
                qexpr_put(p, b, n, cap, "(__v_");
                qexpr_put(p, b, n, cap, nm);
                qexpr_put(p, b, n, cap, ")");
                qadvance(p);
                return;
            }
        }
        for (i = p->nconsts - 1; i >= 0; i--) {
            if (!strcmp(p->consts[i].name, nm)) {
                qexpr_put(p, b, n, cap, "(");
                qexpr_put(p, b, n, cap, p->consts[i].expr);
                qexpr_put(p, b, n, cap, ")");
                qadvance(p);
                return;
            }
        }
        if (!strcmp(nm, "int") || !strcmp(nm, "float") || !strcmp(nm, "double")) {
            qadvance(p);
            qexpect(p, "(");
            qexpr_put(p, b, n, cap, !strcmp(nm, "int") ? "((long long)(" : "((double)(");
            qexpr_sum(p, b, n, cap, sub);
            qexpr_put(p, b, n, cap, "))");
            qexpect(p, ")");
            return;
        }
        fn = qexpr_func(nm);
        if (fn) {
            qadvance(p);
            qexpect(p, "(");
            qexpr_put(p, b, n, cap, fn);
            qexpr_put(p, b, n, cap, "(");
            qexpr_sum(p, b, n, cap, sub);
            qexpr_put(p, b, n, cap, ")");
            qexpect(p, ")");
            p->funcs_used = 1;
            return;
        }
        qdie(t->line, "unknown parameter '%s'", nm);
    } else {
        qdie(t->line, "unsupported parameter expression");
    }
}

static void qexpr_power(QParse *p, char *b, int *n, int cap, QSub *sub) {
    QTok *t = qtok(p);
    if (qtxt(p, t, "-") || qtxt(p, t, "+")) {
        char op[2];
        op[0] = p->src[t->off];
        op[1] = '\0';
        qadvance(p);
        qexpr_put(p, b, n, cap, op);
        qexpr_power(p, b, n, cap, sub);
        return;
    }
    {
        char base[QASM_EXPR];
        int bn = 0;
        base[0] = '\0';
        qexpr_atom(p, base, &bn, (int)sizeof base, sub);
        if (qtxt(p, qtok(p), "^") || qtxt(p, qtok(p), "**")) {
            char exp[QASM_EXPR];
            int en = 0;
            exp[0] = '\0';
            qadvance(p);
            qexpr_power(p, exp, &en, (int)sizeof exp, sub);
            qexpr_put(p, b, n, cap, "pow(");
            qexpr_put(p, b, n, cap, base);
            qexpr_put(p, b, n, cap, ",");
            qexpr_put(p, b, n, cap, exp);
            qexpr_put(p, b, n, cap, ")");
            p->funcs_used = 1;
        } else {
            qexpr_put(p, b, n, cap, base);
        }
    }
}

static void qexpr_prod(QParse *p, char *b, int *n, int cap, QSub *sub) {
    qexpr_power(p, b, n, cap, sub);
    for (;;) {
        QTok *t = qtok(p);
        if (qtxt(p, t, "*") || qtxt(p, t, "/")) {
            char op[2];
            op[0] = p->src[t->off];
            op[1] = '\0';
            qadvance(p);
            qexpr_put(p, b, n, cap, op);
            qexpr_power(p, b, n, cap, sub);
        } else break;
    }
}

static void qexpr_sum(QParse *p, char *b, int *n, int cap, QSub *sub) {
    qexpr_prod(p, b, n, cap, sub);
    for (;;) {
        QTok *t = qtok(p);
        if (qtxt(p, t, "+") || qtxt(p, t, "-")) {
            char op[2];
            op[0] = p->src[t->off];
            op[1] = '\0';
            qadvance(p);
            qexpr_put(p, b, n, cap, op);
            qexpr_prod(p, b, n, cap, sub);
        } else break;
    }
}

/* --- compile-time numeric evaluator -------------------------------------
 * Used for register sizes, qubit indices, loop bounds and variable
 * declarations. Loop variables and int/float declarations live in p->consts
 * with their numeric value alongside the rendered C expression. */

static QConst *qconst_lookup(QParse *p, const char *name) {
    int i;
    for (i = p->nconsts - 1; i >= 0; i--)
        if (!strcmp(p->consts[i].name, name)) return &p->consts[i];
    return NULL;
}

static double qeval_shift(QParse *p);

static double qeval_primary(QParse *p) {
    QTok *t = qtok(p);
    if (t->kind == Q_NUM) {
        char tmp[64], *end;
        double v;
        if (t->len >= (int)sizeof tmp) qdie(t->line, "number too long");
        memcpy(tmp, p->src + t->off, (size_t)t->len);
        tmp[t->len] = '\0';
        v = strtod(tmp, &end);
        qadvance(p);
        return v;
    }
    if (qtxt(p, t, "(")) {
        double v;
        qadvance(p);
        v = qeval_shift(p);
        qexpect(p, ")");
        return v;
    }
    if (t->kind == Q_IDENT) {
        QTok id = *t;
        char nm[64];
        QConst *c;
        qtok_str(p, &id, nm, sizeof nm);
        qadvance(p);
        if (!strcmp(nm, "pi")) return 3.14159265358979323846;
        if (!strcmp(nm, "true")) return 1.0;
        if (!strcmp(nm, "false")) return 0.0;
        if (qtxt(p, qtok(p), "(")) {
            double a, b;
            qadvance(p);
            a = qeval_shift(p);
            b = 0.0;
            if (qtxt(p, qtok(p), ",")) {
                qadvance(p);
                b = qeval_shift(p);
            }
            qexpect(p, ")");
            if (!strcmp(nm, "int")) return (double)(long long)a;
            if (!strcmp(nm, "float") || !strcmp(nm, "double")) return a;
            if (!strcmp(nm, "sqrt")) return sqrt(a);
            if (!strcmp(nm, "sin")) return sin(a);
            if (!strcmp(nm, "cos")) return cos(a);
            if (!strcmp(nm, "tan")) return tan(a);
            if (!strcmp(nm, "exp")) return exp(a);
            if (!strcmp(nm, "ln") || !strcmp(nm, "log")) return log(a);
            if (!strcmp(nm, "pow")) return pow(a, b);
            qdie(id.line, "unsupported function '%s' in constant expression", nm);
        }
        c = qconst_lookup(p, nm);
        if (!c) qdie(id.line, "unknown constant '%s'", nm);
        return c->val;
    }
    qdie(t->line, "unsupported constant expression");
}

static double qeval_power(QParse *p) {
    QTok *t = qtok(p);
    if (qtxt(p, t, "-") || qtxt(p, t, "+")) {
        char op = p->src[t->off];
        double v;
        qadvance(p);
        v = qeval_power(p);
        return op == '-' ? -v : v;
    }
    {
        double base = qeval_primary(p);
        if (qtxt(p, qtok(p), "**") || qtxt(p, qtok(p), "^")) {
            double e;
            qadvance(p);
            e = qeval_power(p);
            return pow(base, e);
        }
        return base;
    }
}

static double qeval_mul(QParse *p) {
    double v = qeval_power(p);
    for (;;) {
        QTok *t = qtok(p);
        if (qtxt(p, t, "*")) { qadvance(p); v = v * qeval_power(p); }
        else if (qtxt(p, t, "/")) { qadvance(p); v = v / qeval_power(p); }
        else break;
    }
    return v;
}

static double qeval_add(QParse *p) {
    double v = qeval_mul(p);
    for (;;) {
        QTok *t = qtok(p);
        if (qtxt(p, t, "+")) { qadvance(p); v = v + qeval_mul(p); }
        else if (qtxt(p, t, "-")) { qadvance(p); v = v - qeval_mul(p); }
        else break;
    }
    return v;
}

/* AUDIT[RED] QASM-11 (source): unchecked shift count UB in compiler (e.g. 1 << 70) */
static double qeval_shift(QParse *p) {
    double v = qeval_add(p);
    for (;;) {
        QTok *t = qtok(p);
        if (qtxt(p, t, "<<")) {
            qadvance(p);
            v = (double)((long long)v << (long long)qeval_add(p));
        } else if (qtxt(p, t, ">>")) {
            qadvance(p);
            v = (double)((long long)v >> (long long)qeval_add(p));
        } else break;
    }
    return v;
}

static long long qexpect_index(QParse *p, const char *what) {
    double v = qeval_shift(p);
    long long iv = (long long)v;
    if (v < -1e15 || v > 1e15 || (double)iv != v)
        qdie(qtok(p)->line, "expected integer %s", what);
    return iv;
}

/* --- registers ---------------------------------------------------------- */

static QReg *qlookup(QParse *p, QTok *name, QReg *regs, int count, int line) {
    char nm[64];
    int i;
    qtok_str(p, name, nm, sizeof nm);
    for (i = 0; i < count; i++)
        if (!strcmp(regs[i].name, nm)) return &regs[i];
    qdie(line, "unknown register '%s'", nm);
}

static QArg qqubit_arg(QParse *p) {
    QTok id = qexpect_ident(p, "qubit register");
    QReg *r = qlookup(p, &id, p->qregs, p->nqreg, id.line);
    if (qtxt(p, qtok(p), "[")) {
        long long idx;
        qadvance(p);
        idx = qexpect_index(p, "qubit index");
        qexpect(p, "]");
        if (idx < 0 || idx >= r->size) qdie(id.line, "qubit index %lld out of range", idx);
        return (QArg){ r->base + idx, 1 };
    }
    return (QArg){ r->base, r->size };
}

/* AUDIT[RED] QASM-08 (source): no duplicate reg check; non-NUL-terminated src passed to %s in qdie */
static QReg *qdeclare_reg(QParse *p, int is_q, QTok *nm, long long size) {
    if (size < 1) qdie(nm->line, "register '%s' must have at least 1 element",
                       p->src + nm->off);
    if (is_q) {
        QReg *r;
        if (p->nqreg >= 32) qdie(nm->line, "too many quantum registers");
        r = &p->qregs[p->nqreg++];
        qtok_str(p, nm, r->name, sizeof r->name);
        r->size = size;
        r->base = p->total;
        p->total += size;
        {
            long long maxq = p->backend == QB_STAB ? QASM_STAB_MAX_QUBITS
                           : p->backend == QB_DM ? 10 : 24;
            if (p->total > maxq)
                qdie(nm->line, "circuit needs more than %lld qubits for this backend", maxq);
        }
        return r;
    } else {
        QReg *r;
        if (p->ncreg >= 32) qdie(nm->line, "too many classical registers");
        if (size > 64) qdie(nm->line, "classical register '%s' is limited to 64 bits",
                            p->src + nm->off);
        r = &p->cregs[p->ncreg++];
        qtok_str(p, nm, r->name, sizeof r->name);
        r->size = size;
        r->base = 0;
        return r;
    }
}

/* --- emission helpers --------------------------------------------------- */

static void qemit_cond(QParse *p, const char *cond, const char *fmt, ...) {
    char body[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(body, sizeof body, fmt, ap);
    va_end(ap);
    qout(p, "    %s%s\n", cond ? cond : "", body);
}

static long long qctrl_mask(const QControls *ctrl) {
    long long mask = 0;
    int i;
    for (i = 0; i < ctrl->n; i++) mask |= 1LL << ctrl->q[i];
    return mask;
}

static void qemit_raw_gate1(QParse *p, const char *cond, long long q, int code,
                            const char *theta) {
    if (p->backend == QB_DM)
        qemit_cond(p, cond, "cfrt_dm_gate1(__q, %lld, %d, %s);", q, code, theta);
    else
        qemit_cond(p, cond, "cfrt_q_gate1(__q, %lld, %d, %s);", q, code, theta);
}

static void qemit_raw_u3(QParse *p, const char *cond, long long q,
                         const char *theta, const char *phi, const char *lam) {
    if (p->backend == QB_DM)
        qemit_cond(p, cond, "cfrt_dm_u3(__q, %lld, %s, %s, %s);", q, theta, phi, lam);
    else
        qemit_cond(p, cond, "cfrt_q_u3(__q, %lld, %s, %s, %s);", q, theta, phi, lam);
}

static void qemit_raw_gate2(QParse *p, const char *cond, long long q0, long long q1,
                            int code, const char *theta) {
    if (p->backend == QB_DM)
        qemit_cond(p, cond, "cfrt_dm_gate2(__q, %lld, %lld, %d, %s);", q0, q1, code, theta);
    else
        qemit_cond(p, cond, "cfrt_q_gate2(__q, %lld, %lld, %d, %s);", q0, q1, code, theta);
}

static void qemit_raw_gate3(QParse *p, const char *cond, long long q0, long long q1,
                            long long q2, int code) {
    if (p->backend == QB_DM)
        qemit_cond(p, cond, "cfrt_dm_gate3(__q, %lld, %lld, %lld, %d);", q0, q1, q2, code);
    else
        qemit_cond(p, cond, "cfrt_q_gate3(__q, %lld, %lld, %lld, %d);", q0, q1, q2, code);
}

static void qmeasure_expr(QParse *p, long long q, char *buf, size_t cap) {
    if (p->backend == QB_STAB)
        snprintf(buf, cap, "cfrt_st_measure(__q, %lld, 0)", q);
    else if (p->backend == QB_DM)
        snprintf(buf, cap, "cfrt_dm_measure(__q, %lld)", q);
    else
        snprintf(buf, cap, "cfrt_q_measure(__q, %lld)", q);
}

static void qemit_reset_q(QParse *p, const char *cond, long long q) {
    if (p->backend == QB_STAB)
        qemit_cond(p, cond, "cfrt_st_reset(__q, %lld);", q);
    else if (p->backend == QB_DM)
        qemit_cond(p, cond, "cfrt_dm_reset(__q, %lld);", q);
    else
        qemit_cond(p, cond, "cfrt_q_reset(__q, %lld);", q);
}

static void qemit_measure_into(QParse *p, const char *cond, const char *cname,
                                long long idx, long long q) {
    char call[128];
    qmeasure_expr(p, q, call, sizeof call);
    qemit_cond(p, cond, "__c_%s[%lld] = %s;", cname, idx, call);
}

static void qemit_measure_discard(QParse *p, const char *cond, long long q) {
    char call[128];
    qmeasure_expr(p, q, call, sizeof call);
    qemit_cond(p, cond, "%s;", call);
}

static void qemit_negx(QParse *p, const char *cond, const QControls *ctrl, int forward) {
    int i;
    if (forward) {
        for (i = 0; i < ctrl->n; i++)
            if (ctrl->neg[i]) qemit_raw_gate1(p, cond, ctrl->q[i], 1, "0.0");
    } else {
        for (i = ctrl->n - 1; i >= 0; i--)
            if (ctrl->neg[i]) qemit_raw_gate1(p, cond, ctrl->q[i], 1, "0.0");
    }
}

static void qemit_phase_ctrl(QParse *p, const char *cond, const QControls *ctrl,
                             const char *angle) {
    if (ctrl->n == 0) return;    /* global phase: unobservable */
    if (p->backend == QB_STAB) qdie(0, "internal: phase on stabilizer backend");
    qemit_negx(p, cond, ctrl, 1);
    if (p->backend == QB_DM)
        qemit_cond(p, cond, "cfrt_dm_phase_mask(__q, %lldLL, %s);", qctrl_mask(ctrl), angle);
    else
        qemit_cond(p, cond, "cfrt_q_phase_mask(__q, %lldLL, %s);", qctrl_mask(ctrl), angle);
    qemit_negx(p, cond, ctrl, 0);
}

/* Apply single-qubit gate `code` to target under the (possibly empty) controls. */
static void qemit_c1(QParse *p, const char *cond, const QControls *ctrl,
                     long long target, int code, const char *theta) {
    if (p->backend == QB_STAB) qdie(0, "internal: controlled gate on stabilizer backend");
    if (ctrl->n == 0) {
        qemit_raw_gate1(p, cond, target, code, theta);
        return;
    }
    qemit_negx(p, cond, ctrl, 1);
    if (p->backend == QB_DM)
        qemit_cond(p, cond, "cfrt_dm_cgate(__q, %lldLL, %lld, %d, %s);",
                   qctrl_mask(ctrl), target, code, theta);
    else
        qemit_cond(p, cond, "cfrt_q_cgate(__q, %lldLL, %lld, %d, %s);",
                   qctrl_mask(ctrl), target, code, theta);
    qemit_negx(p, cond, ctrl, 0);
}

/* Controlled U3-family gate as phase(alpha) * C(Rz(lam)) C(Ry(theta)) C(Rz(phi)). */
static void qemit_cu3(QParse *p, const char *cond, const QControls *ctrl, long long target,
                      const char *theta, const char *phi, const char *lam, const char *alpha) {
    qemit_c1(p, cond, ctrl, target, 8, lam);
    qemit_c1(p, cond, ctrl, target, 7, theta);
    qemit_c1(p, cond, ctrl, target, 8, phi);
    qemit_phase_ctrl(p, cond, ctrl, alpha);
}

static void qemit_noise(QParse *p, const char *cond, const QControls *ctrl,
                        const long long *qs, int nq) {
    const char *fn;
    int i;
    if (p->noise <= 0.0 || nq <= 0) return;
    if (p->backend == QB_DM) {
        if (p->noise_model == 1) fn = "cfrt_dm_bitflip";
        else if (p->noise_model == 2) fn = "cfrt_dm_phaseflip";
        else fn = "cfrt_dm_depolarize";
    } else {
        if (p->noise_model == 1) fn = "cfrt_q_bitflip";
        else if (p->noise_model == 2) fn = "cfrt_q_phaseflip";
        else fn = "cfrt_q_depolarize";
    }
    for (i = 0; i < ctrl->n; i++)
        qemit_cond(p, cond, "%s(__q, %lld, %.17g);", fn, ctrl->q[i], p->noise);
    for (i = 0; i < nq; i++)
        qemit_cond(p, cond, "%s(__q, %lld, %.17g);", fn, qs[i], p->noise);
}

/* --- gates and definitions --------------------------------------------- */

static int qgate_kind(const char *name) {
    static const struct { const char *name; int kind; } table[] = {
        {"h", 1}, {"x", 2}, {"y", 3}, {"z", 4}, {"s", 5}, {"t", 6},
        {"sdg", 7}, {"tdg", 8}, {"id", 9}, {"i", 9},
        {"rx", 10}, {"ry", 11}, {"rz", 12}, {"p", 13}, {"phase", 13}, {"u1", 13},
        {"u2", 14}, {"u3", 15}, {"u", 15}, {"U", 16},
        {"cx", 20}, {"cnot", 20}, {"CX", 20}, {"cz", 21}, {"cy", 22},
        {"swap", 23}, {"crz", 24}, {"cp", 25}, {"cu1", 25}, {"cphase", 25},
        {"ch", 26}, {"cu3", 27},
        {"ccx", 30}, {"toffoli", 30}, {"cswap", 31}, {"fredkin", 31},
        {"ccz", 32},
        {"gphase", 40},
    };
    size_t i;
    for (i = 0; i < sizeof table / sizeof table[0]; i++)
        if (!strcmp(table[i].name, name)) return table[i].kind;
    return 0;
}

static const QGateDef *qfind_gate(QParse *p, const char *name) {
    int i;
    for (i = 0; i < p->ngates; i++)
        if (!strcmp(p->gates[i].name, name)) return &p->gates[i];
    return NULL;
}

static const QDef *qfind_def(QParse *p, const char *name) {
    int i;
    for (i = 0; i < p->ndefs; i++)
        if (!strcmp(p->defs[i].name, name)) return &p->defs[i];
    return NULL;
}

static void qparse_mods(QParse *p, QControls *mods) {
    mods->n = 0;
    for (;;) {
        QTok *t = qtok(p);
        int neg, cnt = 1, k;
        if (!(t->kind == Q_IDENT && (qtxt(p, t, "ctrl") || qtxt(p, t, "negctrl")))) break;
        neg = qtxt(p, t, "negctrl");
        qadvance(p);
        if (qtxt(p, qtok(p), "(")) {
            qadvance(p);
            cnt = (int)qexpect_int(p, "control count");
            if (cnt < 1 || cnt > 8) qdie(t->line, "control count out of range");
            qexpect(p, ")");
        }
        if (!qtxt(p, qtok(p), "@")) qdie(t->line, "expected '@' after gate modifier");
        qadvance(p);
        for (k = 0; k < cnt; k++) {
            if (mods->n >= 8) qdie(t->line, "too many controls");
            mods->neg[mods->n] = neg;
            mods->q[mods->n] = 0;
            mods->n++;
        }
    }
}

static void qemit_body(QParse *p, int start, int end, QFrame *frame, QSub *sub,
                       const QControls *outer, const char *cond, int depth);
static void qemit_call(QParse *p, const char *name, int line,
                       char par[4][QASM_EXPR], int np, QArg *args, int nargs,
                       char cargs[8][QASM_EXPR], int ncargs,
                       const QControls *mods, const QControls *outer,
                       const char *cond, int depth);

/* One qubit argument inside a gate/def body: a formal parameter, optionally
 * indexed when the parameter is a qubit array. */
static QArg qemit_frame_arg(QParse *p, QFrame *frame) {
    QTok id = qexpect_ident(p, "qubit argument");
    char qn[64];
    int i, found = -1;
    QArg a = { 0, 0 };
    qtok_str(p, &id, qn, sizeof qn);
    for (i = 0; i < frame->n; i++)
        if (!strcmp(frame->names[i], qn)) { found = i; break; }
    if (found < 0) qdie(id.line, "unknown qubit '%s' in gate/def body", qn);
    a = frame->vals[found];
    if (qtxt(p, qtok(p), "[")) {
        long long idx;
        qadvance(p);
        idx = qexpect_index(p, "qubit index");
        qexpect(p, "]");
        if (idx < 0 || idx >= a.size) qdie(id.line, "qubit index %lld out of range", idx);
        a.base += idx;
        a.size = 1;
    }
    return a;
}

static void qstab_reject(QParse *p, const char *name, int line) {
    if (p->probe) { p->nonclifford = 1; return; }
    qdie(line, "'%s' is not Clifford (use --qasm-backend=state or dm)", name);
}

/* AUDIT[ORANGE] QASM-14 (source): stabilizer rejects uncontrolled gphase and negctrl @ x */
static void qemit_builtin_stab(QParse *p, const char *name, int line,
                               char par[4][QASM_EXPR], int np, long long *qs, int nq,
                               const QControls *ctrl, const char *cond) {
    int kind = qgate_kind(name);
    (void)par;
    if (kind == 0) qdie(line, "unknown gate '%s'", name);
    if (kind == 40) { qstab_reject(p, "gphase", line); return; }
    if (kind == 9) {
        if (np != 0 || nq != 1) qdie(line, "'%s' takes 1 qubit", name);
        return;
    }
    if (kind >= 1 && kind <= 8) {
        static const int scode[9] = {-1, 0, 1, 2, 3, 4, -1, 5, -1};
        int sc = scode[kind];
        if (sc < 0 || np != 0) { qstab_reject(p, name, line); return; }
        if (nq != 1) qdie(line, "'%s' takes 1 qubit", name);
        if (ctrl->n == 0) {
            qemit_cond(p, cond, "cfrt_st_gate1(__q, %lld, %d);", qs[0], sc);
            return;
        }
        if (ctrl->n != 1 || ctrl->neg[0]) {
            if (p->probe) { p->nonclifford = 1; return; }
            qdie(line, "controlled '%s' is not supported by --qasm-backend=stab", name);
        }
        if (kind == 2) {
            qemit_cond(p, cond, "cfrt_st_gate2(__q, %lld, %lld, 0);", ctrl->q[0], qs[0]);
            return;
        }
        if (kind == 4) {
            qemit_cond(p, cond, "cfrt_st_gate2(__q, %lld, %lld, 1);", ctrl->q[0], qs[0]);
            return;
        }
        if (kind == 3) {
            qemit_cond(p, cond, "cfrt_st_gate2(__q, %lld, %lld, 3);", ctrl->q[0], qs[0]);
            return;
        }
        if (p->probe) { p->nonclifford = 1; return; }
        qdie(line, "controlled '%s' is not supported by --qasm-backend=stab", name);
    }
    if (kind >= 20 && kind <= 25) {
        int sc;
        if (ctrl->n > 0) {
            if (p->probe) { p->nonclifford = 1; return; }
            qdie(line, "controlled multi-qubit gate '%s' is not supported by --qasm-backend=stab",
                 name);
        }
        if (np != 0 || nq != 2) qdie(line, "'%s' takes 2 qubits", name);
        if (kind == 20) sc = 0;
        else if (kind == 21) sc = 1;
        else if (kind == 22) sc = 3;
        else if (kind == 23) sc = 2;
        else { qstab_reject(p, name, line); return; }
        qemit_cond(p, cond, "cfrt_st_gate2(__q, %lld, %lld, %d);", qs[0], qs[1], sc);
        return;
    }
    qstab_reject(p, name, line);
}

static void qemit_builtin(QParse *p, const char *name, int line,
                          char par[4][QASM_EXPR], int np, long long *qs, int nq,
                          const QControls *ctrl, const char *cond) {
    int kind = qgate_kind(name);
    if (p->backend == QB_STAB) {
        qemit_builtin_stab(p, name, line, par, np, qs, nq, ctrl, cond);
        return;
    }
    if (kind == 40) {             /* gphase(angle) */
        if (np != 1 || nq != 0) qdie(line, "'gphase' takes 1 parameter and no qubits");
        qemit_phase_ctrl(p, cond, ctrl, par[0]);
        return;
    }
    if (kind >= 1 && kind <= 16) {
        if (nq != 1) qdie(line, "'%s' takes 1 qubit", name);
        if (ctrl->n == 0) {
            if (kind >= 1 && kind <= 9) {
                static const struct { int code; const char *theta; } g[] = {
                    {0,0}, {0,"0.0"}, {1,"0.0"}, {2,"0.0"}, {3,"0.0"},
                    {4,"0.0"}, {5,"0.0"},
                    {9,"(-1.57079632679489661923)"}, {9,"(-0.78539816339744830962)"},
                    {0,0}
                };
                if (np != 0) qdie(line, "'%s' takes no parameters", name);
                if (kind == 9) return;
                qemit_raw_gate1(p, cond, qs[0], g[kind].code, g[kind].theta);
                return;
            }
            if (kind >= 10 && kind <= 13) {
                static const int code[] = {0, 6, 7, 8, 9};
                if (np != 1) qdie(line, "'%s' takes 1 parameter", name);
                qemit_raw_gate1(p, cond, qs[0], code[kind - 9], par[0]);
                return;
            }
            if (kind == 14) {
                if (np != 2) qdie(line, "'%s' takes 2 parameters", name);
                qemit_raw_u3(p, cond, qs[0], "1.57079632679489661923", par[0], par[1]);
                return;
            }
            if (kind == 15 || kind == 16) {
                if (np != 3) qdie(line, "'%s' takes 3 parameters", name);
                qemit_raw_u3(p, cond, qs[0], par[0], par[1], par[2]);
                return;
            }
        } else {
            if (kind >= 1 && kind <= 9) {
                static const int code[] = {0, 0, 1, 2, 3, 4, 5, 9, 9, 0};
                static const char *theta[] = {"0.0", "0.0", "0.0", "0.0", "0.0",
                                              "0.0", "0.0",
                                              "(-1.57079632679489661923)",
                                              "(-0.78539816339744830962)", "0.0"};
                if (np != 0) qdie(line, "'%s' takes no parameters", name);
                if (kind == 9) return;
                qemit_c1(p, cond, ctrl, qs[0], code[kind], theta[kind]);
                return;
            }
            if (kind >= 10 && kind <= 13) {
                static const int code[] = {0, 6, 7, 8, 9};
                if (np != 1) qdie(line, "'%s' takes 1 parameter", name);
                qemit_c1(p, cond, ctrl, qs[0], code[kind - 9], par[0]);
                return;
            }
            {
                char alpha[QASM_EXPR * 3 + 64];
                const char *theta, *phi, *lam;
                if (kind == 14) {
                    if (np != 2) qdie(line, "'%s' takes 2 parameters", name);
                    theta = "1.57079632679489661923"; phi = par[0]; lam = par[1];
                    snprintf(alpha, sizeof alpha, "(((%s)+(%s))/2.0)", phi, lam);
                } else if (kind == 15) {
                    if (np != 3) qdie(line, "'%s' takes 3 parameters", name);
                    theta = par[0]; phi = par[1]; lam = par[2];
                    snprintf(alpha, sizeof alpha, "(((%s)+(%s))/2.0)", phi, lam);
                } else {          /* kind == 16: OpenQASM 3 U primitive */
                    if (np != 3) qdie(line, "'%s' takes 3 parameters", name);
                    theta = par[0]; phi = par[1]; lam = par[2];
                    snprintf(alpha, sizeof alpha, "(((%s)+(%s)+(%s))/2.0)",
                             theta, phi, lam);
                }
                qemit_cu3(p, cond, ctrl, qs[0], theta, phi, lam, alpha);
                return;
            }
        }
    }
    if (ctrl->n > 0)
        qdie(line, "controlled multi-qubit gate '%s' is not supported", name);
    if (kind >= 20 && kind <= 25) {
        static const int code[] = {0, 0, 1, 2, 3, 4, 5};
        static const char *zero = "0.0";
        const char *theta = np == 1 ? par[0] : zero;
        if (nq != 2 || (kind >= 24 ? np != 1 : np != 0))
            qdie(line, "'%s' expects 2 qubits%s", name,
                 kind >= 24 ? " and 1 parameter" : "");
        qemit_raw_gate2(p, cond, qs[0], qs[1], code[kind - 19], theta);
        return;
    }
    if (kind == 26) {
        if (np != 0 || nq != 2) qdie(line, "'%s' takes 2 qubits and no parameters", name);
        qemit_raw_gate2(p, cond, qs[0], qs[1], 6, "0.0");
        return;
    }
    if (kind == 27) {
        char alpha[QASM_EXPR * 2 + 16];
        if (np != 3 || nq != 2) qdie(line, "'%s' takes 2 qubits and 3 parameters", name);
        snprintf(alpha, sizeof alpha, "(((%s)+(%s))/2.0)", par[1], par[2]);
        qemit_raw_gate2(p, cond, qs[0], qs[1], 4, par[2]);
        qemit_raw_gate2(p, cond, qs[0], qs[1], 7, par[0]);
        qemit_raw_gate2(p, cond, qs[0], qs[1], 4, par[1]);
        qemit_raw_gate1(p, cond, qs[0], 9, alpha);
        return;
    }
    if (kind == 30 || kind == 31) {
        if (np != 0 || nq != 3) qdie(line, "'%s' takes 3 qubits and no parameters", name);
        qemit_raw_gate3(p, cond, qs[0], qs[1], qs[2], kind == 30 ? 0 : 1);
        return;
    }
    if (kind == 32) {
        if (np != 0 || nq != 3) qdie(line, "'%s' takes 3 qubits and no parameters", name);
        qemit_raw_gate1(p, cond, qs[2], 0, "0.0");
        qemit_raw_gate3(p, cond, qs[0], qs[1], qs[2], 0);
        qemit_raw_gate1(p, cond, qs[2], 0, "0.0");
        return;
    }
    qdie(line, "unknown gate '%s'", name);
}

static void qemit_call(QParse *p, const char *name, int line,
                       char par[4][QASM_EXPR], int np, QArg *args, int nargs,
                       char cargs[8][QASM_EXPR], int ncargs,
                       const QControls *mods, const QControls *outer,
                       const char *cond, int depth) {
    const QDef *def = qfind_def(p, name);
    const QGateDef *g = qfind_gate(p, name);
    QControls ctrl;
    long long qs[8];
    int i, j, w, width = 1;

    /* AUDIT[GREEN] QASM-15 (source): clean broadcasting, aliasing checks, arity & recursion guard */
    if (depth > 40) qdie(line, "'%s' expands too deeply (recursive?)", name);

    if (def) {
        QFrame fr;
        QSub sub;
        QControls all = *outer;
        int qidx = 0, cidx = 0, pi;
        if (mods->n > 0)
            qdie(line, "gate modifiers on def calls are not supported");
        fr.n = 0;
        sub.n = 0;
        for (pi = 0; pi < def->nparams; pi++) {
            if (def->params[pi].ckind <= 1) {
                QArg a;
                if (qidx >= nargs)
                    qdie(line, "'%s' expects %d argument(s)", name, def->nparams);
                a = args[qidx++];
                if (def->params[pi].ckind == 0) {
                    if (a.size != 1)
                        qdie(line, "parameter '%s' of '%s' must be a single qubit",
                             def->params[pi].name, name);
                } else if (a.size != def->params[pi].size) {
                    qdie(line, "parameter '%s' of '%s' expects %lld qubits, got %lld",
                         def->params[pi].name, name, def->params[pi].size, a.size);
                }
                fr.names[fr.n] = def->params[pi].name;
                fr.vals[fr.n] = a;
                fr.n++;
            } else {
                if (cidx >= ncargs)
                    qdie(line, "'%s' expects %d argument(s)", name, def->nparams);
                if (sub.n >= 8) qdie(line, "too many classical parameters");
                sub.names[sub.n] = def->params[pi].name;
                sub.vals[sub.n] = cargs[cidx++];
                sub.n++;
            }
        }
        if (qidx != nargs || cidx != ncargs)
            qdie(line, "'%s' expects %d argument(s), got %d", name,
                 def->nparams, nargs + ncargs);
        for (i = 0; i < all.n; i++)
            for (j = 0; j < fr.n; j++)
                if (all.q[i] >= fr.vals[j].base &&
                    all.q[i] < fr.vals[j].base + fr.vals[j].size)
                    qdie(line, "control qubit aliases a qubit of '%s'", name);
        qemit_body(p, def->body_start, def->body_end, &fr,
                   sub.n ? &sub : NULL, &all, cond, depth + 1);
        return;
    }

    if (mods->n > nargs) qdie(line, "too few qubits for modifiers of '%s'", name);
    for (i = 0; i < nargs; i++)
        if (args[i].size > width) width = (int)args[i].size;
    for (i = 0; i < nargs; i++)
        if (args[i].size != 1 && args[i].size != width)
            qdie(line, "cannot broadcast '%s' over register sizes %lld and %d",
                 name, args[i].size, width);

    for (w = 0; w < width; w++) {
        int nq = nargs - mods->n;
        ctrl = *outer;
        for (i = 0; i < mods->n; i++) {
            if (ctrl.n >= 16) qdie(line, "too many controls");
            ctrl.q[ctrl.n] = args[i].base + (args[i].size > 1 ? w : 0);
            ctrl.neg[ctrl.n] = mods->neg[i];
            ctrl.n++;
        }
        if (nq > 8) qdie(line, "too many qubits for '%s'", name);
        for (i = 0; i < nq; i++)
            qs[i] = args[mods->n + i].base + (args[mods->n + i].size > 1 ? w : 0);
        for (i = 0; i < ctrl.n; i++) {
            if (ctrl.q[i] < 0 || ctrl.q[i] >= p->total)
                qdie(line, "invalid control qubit");
            for (j = i + 1; j < ctrl.n; j++)
                if (ctrl.q[i] == ctrl.q[j])
                    qdie(line, "'%s' requires distinct qubits", name);
            for (j = 0; j < nq; j++)
                if (ctrl.q[i] == qs[j])
                    qdie(line, "'%s' requires distinct qubits", name);
        }
        for (i = 0; i < nq; i++)
            for (j = i + 1; j < nq; j++)
                if (qs[i] == qs[j])
                    qdie(line, "'%s' requires distinct qubits", name);

        if (g) {
            QFrame fr;
            QSub sub;
            if (np != g->nparams)
                qdie(line, "gate '%s' expects %d parameter(s), got %d",
                     name, g->nparams, np);
            if (nq != g->nqubits)
                qdie(line, "gate '%s' expects %d qubit(s), got %d",
                     name, g->nqubits, nq);
            sub.n = g->nparams;
            for (i = 0; i < g->nparams; i++) {
                sub.names[i] = g->params[i];
                sub.vals[i] = par[i];
            }
            fr.n = g->nqubits;
            for (i = 0; i < g->nqubits; i++) {
                fr.names[i] = g->qubits[i];
                fr.vals[i] = (QArg){ qs[i], 1 };
            }
            qemit_body(p, g->body_start, g->body_end, &fr, &sub, &ctrl, cond, depth + 1);
        } else {
            (void)cargs; (void)ncargs;
            qemit_builtin(p, name, line, par, np, qs, nq, &ctrl, cond);
            qemit_noise(p, cond, &ctrl, qs, nq);
        }
    }
}

static void qemit_body(QParse *p, int start, int end, QFrame *frame, QSub *sub,
                       const QControls *outer, const char *cond, int depth) {
    int saved = p->pos;
    p->pos = start;
    while (p->pos < end) {
        QTok *t = qtok(p);
        char name[64];
        char par[4][QASM_EXPR];
        QArg args[16];
        QControls mods;
        int np = 0, nargs = 0, i;
        if (t->kind != Q_IDENT) qdie(t->line, "unsupported statement in gate/def body");
        if (qtxt(p, t, "barrier")) {
            qadvance(p);
            qskip_to_semi(p);
            continue;
        }
        qparse_mods(p, &mods);
        if (qtok(p)->kind != Q_IDENT)
            qdie(qtok(p)->line, "expected gate name");
        qtok_str(p, qtok(p), name, sizeof name);
        qadvance(p);
        /* AUDIT[RED] QASM-05 (verified): return; in def does continue instead of break (falls through) */
        if (t->kind == Q_IDENT && qtxt(p, t, "return")) {
            if (qtxt(p, qtok(p), ";")) { qadvance(p); continue; }
            qdie(t->line, "return with a value is not supported by the qasm frontend");
        }
        if (qtxt(p, qtok(p), "(") && qfind_def(p, name)) {
            /* OpenQASM 3 subroutine call with typed arguments */
            const QDef *def = qfind_def(p, name);
            char cargs[8][QASM_EXPR];
            int ncargs = 0, ai;
            if (mods.n > 0)
                qdie(t->line, "gate modifiers on def calls are not supported");
            qadvance(p);
            if (!qtxt(p, qtok(p), ")")) {
                for (ai = 0; ai < def->nparams; ai++) {
                    if (ai > 0) qexpect(p, ",");
                    if (def->params[ai].ckind <= 1) {
                        QArg a = qemit_frame_arg(p, frame);
                        if (nargs >= 16) qdie(qtok(p)->line, "too many arguments");
                        args[nargs++] = a;
                    } else {
                        int en = 0;
                        if (ncargs >= 8) qdie(qtok(p)->line, "too many arguments");
                        cargs[ncargs][0] = '\0';
                        qexpr_sum(p, cargs[ncargs], &en, QASM_EXPR, sub);
                        ncargs++;
                    }
                }
            } else if (def->nparams != 0) {
                qdie(qtok(p)->line, "'%s' expects %d argument(s)", name, def->nparams);
            }
            qexpect(p, ")");
            qexpect(p, ";");
            qemit_call(p, name, t->line, par, 0, args, nargs, cargs, ncargs,
                       &mods, outer, cond, depth);
            continue;
        }
        if (qtxt(p, qtok(p), "(")) {
            qadvance(p);
            do {
                int n = 0;
                if (np >= 4) qdie(qtok(p)->line, "too many parameters");
                par[np][0] = '\0';
                qexpr_sum(p, par[np], &n, QASM_EXPR, sub);
                np++;
                if (qtxt(p, qtok(p), ",")) qadvance(p);
                else break;
            } while (1);
            qexpect(p, ")");
        }
        if (!qtxt(p, qtok(p), ";")) {
            do {
                if (nargs >= 16) qdie(qtok(p)->line, "too many qubits");
                args[nargs++] = qemit_frame_arg(p, frame);
                if (qtxt(p, qtok(p), ",")) qadvance(p);
                else break;
            } while (1);
        }
        qexpect(p, ";");
        qemit_call(p, name, t->line, par, np, args, nargs, NULL, 0,
                   &mods, outer, cond, depth);
    }
    p->pos = saved;
}

/* --- top-level statements ----------------------------------------------- */

static void qparse_measure_stmt(QParse *p, const char *cond) {
    QArg a;
    qadvance(p);    /* past 'measure' */
    a = qqubit_arg(p);
    if (qtxt(p, qtok(p), "->")) {
        QTok cid;
        QReg *cr;
        long long k;
        qadvance(p);
        cid = qexpect_ident(p, "classical register");
        cr = qlookup(p, &cid, p->cregs, p->ncreg, cid.line);
        if (qtxt(p, qtok(p), "[")) {
            long long ci;
            qadvance(p);
            ci = qexpect_index(p, "classical bit index");
            qexpect(p, "]");
            qexpect(p, ";");
            /* AUDIT[BLACK] QASM-03 (source): omits ci < 0 check; measure q[0] -> c[-1] writes OOB */
            if (ci >= cr->size)
                qdie(cid.line, "classical bit index %lld out of range", ci);
            if (a.size != 1)
                qdie(cid.line, "cannot measure %lld qubits into one classical bit", a.size);
            qemit_measure_into(p, cond, cr->name, ci, a.base);
        } else {
            qexpect(p, ";");
            if (a.size != cr->size)
                qdie(cid.line, "classical register '%s' has %lld bits, qubits have %lld",
                     cr->name, cr->size, a.size);
            for (k = 0; k < cr->size; k++)
                qemit_measure_into(p, cond, cr->name, k, a.base + k);
        }
    } else {
        long long k;
        qexpect(p, ";");
        for (k = 0; k < a.size; k++)
            qemit_measure_discard(p, cond, a.base + k);
    }
}

static void qparse_reset_stmt(QParse *p, const char *cond) {
    QArg a;
    long long k;
    qadvance(p);    /* past 'reset' */
    a = qqubit_arg(p);
    qexpect(p, ";");
    for (k = 0; k < a.size; k++)
        qemit_reset_q(p, cond, a.base + k);
}

static void qparse_call_stmt(QParse *p, const char *cond) {
    QControls mods;
    QArg args[16];
    char name[64];
    char par[4][QASM_EXPR];
    QTok name_tok;
    QControls none;
    int np = 0, nargs = 0;
    none.n = 0;
    qparse_mods(p, &mods);
    name_tok = qexpect_ident(p, "gate name");
    qtok_str(p, &name_tok, name, sizeof name);
    if (qtxt(p, qtok(p), "(") && qfind_def(p, name)) {
        const QDef *def = qfind_def(p, name);
        char cargs[8][QASM_EXPR];
        int ncargs = 0, ai;
        if (mods.n > 0)
            qdie(name_tok.line, "gate modifiers on def calls are not supported");
        qadvance(p);
        if (!qtxt(p, qtok(p), ")")) {
            for (ai = 0; ai < def->nparams; ai++) {
                if (ai > 0) qexpect(p, ",");
                if (def->params[ai].ckind <= 1) {
                    if (nargs >= 16) qdie(qtok(p)->line, "too many arguments");
                    args[nargs++] = qqubit_arg(p);
                } else {
                    int en = 0;
                    if (ncargs >= 8) qdie(qtok(p)->line, "too many arguments");
                    cargs[ncargs][0] = '\0';
                    qexpr_sum(p, cargs[ncargs], &en, QASM_EXPR, NULL);
                    ncargs++;
                }
            }
        } else if (def->nparams != 0) {
            qdie(qtok(p)->line, "'%s' expects %d argument(s)", name, def->nparams);
        }
        qexpect(p, ")");
        qexpect(p, ";");
        qemit_call(p, name, name_tok.line, par, 0, args, nargs, cargs, ncargs,
                   &mods, &none, cond, 0);
        return;
    }
    if (qtxt(p, qtok(p), "(")) {
        qadvance(p);
        do {
            int n = 0;
            if (np >= 4) qdie(qtok(p)->line, "too many parameters");
            par[np][0] = '\0';
            qexpr_sum(p, par[np], &n, QASM_EXPR, NULL);
            np++;
            if (qtxt(p, qtok(p), ",")) qadvance(p);
            else break;
        } while (1);
        qexpect(p, ")");
    }
    if (!qtxt(p, qtok(p), ";")) {
        do {
            if (nargs >= 16) qdie(qtok(p)->line, "too many qubits");
            args[nargs++] = qqubit_arg(p);
            if (qtxt(p, qtok(p), ",")) qadvance(p);
            else break;
        } while (1);
    }
    qexpect(p, ";");
    qemit_call(p, name, name_tok.line, par, np, args, nargs, NULL, 0,
               &mods, &none, cond, 0);
}

static void qparse_gate_def(QParse *p) {
    QTok nm;
    QGateDef *g;
    if (p->ngates >= 64) qdie(qtok(p)->line, "too many gate definitions");
    nm = qexpect_ident(p, "gate name");
    g = &p->gates[p->ngates];
    memset(g, 0, sizeof *g);
    qtok_str(p, &nm, g->name, sizeof g->name);
    if (qfind_gate(p, g->name)) qdie(nm.line, "gate '%s' is already defined", g->name);
    if (qtxt(p, qtok(p), "(")) {
        qadvance(p);
        do {
            QTok id;
            if (g->nparams >= 4) qdie(qtok(p)->line, "too many gate parameters");
            id = qexpect_ident(p, "parameter name");
            qtok_str(p, &id, g->params[g->nparams++], sizeof g->params[0]);
            if (qtxt(p, qtok(p), ",")) qadvance(p);
            else break;
        } while (1);
        qexpect(p, ")");
    }
    do {
        QTok id;
        if (g->nqubits >= 8) qdie(qtok(p)->line, "too many gate qubits");
        id = qexpect_ident(p, "qubit name");
        qtok_str(p, &id, g->qubits[g->nqubits++], sizeof g->qubits[0]);
        if (qtxt(p, qtok(p), ",")) qadvance(p);
        else break;
    } while (1);
    if (g->nqubits < 1) qdie(nm.line, "gate '%s' needs at least one qubit", g->name);
    qexpect(p, "{");
    qskip_block(p, &g->body_start, &g->body_end);
    p->ngates++;
}

static int qis_var_type(const char *s);
static int qis_float_type(const char *s);

static void qparse_def(QParse *p) {
    QTok nm;
    QDef *d;
    if (p->ndefs >= 32) qdie(qtok(p)->line, "too many def definitions");
    nm = qexpect_ident(p, "def name");
    d = &p->defs[p->ndefs];
    memset(d, 0, sizeof *d);
    qtok_str(p, &nm, d->name, sizeof d->name);
    if (qfind_def(p, d->name)) qdie(nm.line, "def '%s' is already defined", d->name);
    qexpect(p, "(");
    if (!qtxt(p, qtok(p), ")")) {
        do {
            QTok id;
            QDefParam *dp;
            if (d->nparams >= 8) qdie(qtok(p)->line, "too many def parameters");
            dp = &d->params[d->nparams++];
            memset(dp, 0, sizeof *dp);
            if (qtok(p)->kind != Q_IDENT)
                qdie(qtok(p)->line, "def parameters must be qubit, qubit[n], int or float");
            {
                char pt[64];
                qtok_str(p, qtok(p), pt, sizeof pt);
                if (!strcmp(pt, "qubit")) {
                    qadvance(p);
                    if (qtxt(p, qtok(p), "[")) {
                        qadvance(p);
                        dp->size = qexpect_index(p, "qubit array size");
                        qexpect(p, "]");
                    }
                    dp->ckind = dp->size > 0 ? 1 : 0;
                } else if (qis_var_type(pt)) {
                    dp->ckind = qis_float_type(pt) ? 3 : 2;
                    dp->size = 0;
                    qadvance(p);
                } else {
                    qdie(qtok(p)->line,
                         "def parameters must be qubit, qubit[n], int or float");
                }
            }
            id = qexpect_ident(p, "parameter name");
            qtok_str(p, &id, dp->name, sizeof dp->name);
            if (qtxt(p, qtok(p), ",")) qadvance(p);
            else break;
        } while (1);
    }
    qexpect(p, ")");
    if (qtxt(p, qtok(p), "->"))
        qdie(qtok(p)->line, "def return values are not supported by the qasm frontend");
    qexpect(p, "{");
    qskip_block(p, &d->body_start, &d->body_end);
    p->ndefs++;
}

/* Parse `= <expr> ;`, render the C expression and evaluate its numeric value
 * for compile-time use (register sizes, loop bounds, indices). */
static void qstore_numeric_var(QParse *p, QTok nm, const char *type) {
    char expr[QASM_EXPR];
    QConst *c;
    int n = 0, expr_start, after;
    double val;
    if (p->nconsts >= 64) qdie(nm.line, "too many constants");
    qexpect(p, "=");
    expr_start = p->pos;
    expr[0] = '\0';
    qexpr_sum(p, expr, &n, QASM_EXPR, NULL);
    after = p->pos;
    p->pos = expr_start;
    val = qeval_shift(p);
    p->pos = after;
    qexpect(p, ";");
    c = &p->consts[p->nconsts++];
    qtok_str(p, &nm, c->name, sizeof c->name);
    memcpy(c->expr, expr, (size_t)n + 1);
    c->val = val;
    c->is_int = !strcmp(type, "int") || !strcmp(type, "uint") || !strcmp(type, "bool");
    c->ival = c->is_int ? (long long)val : 0;
}

static void qparse_const_stmt(QParse *p) {
    QTok nm, ty;
    char type[64];
    qadvance(p);    /* past 'const' */
    if (qtok(p)->kind != Q_IDENT) qdie(qtok(p)->line, "expected type after 'const'");
    ty = *qtok(p);
    qtok_str(p, &ty, type, sizeof type);
    qadvance(p);
    nm = qexpect_ident(p, "constant name");
    qstore_numeric_var(p, nm, type);
}

static int qis_var_type(const char *s) {
    return !strcmp(s, "int") || !strcmp(s, "uint") || !strcmp(s, "float") ||
           !strcmp(s, "double") || !strcmp(s, "angle") || !strcmp(s, "bool");
}

static int qis_float_type(const char *s) {
    return !strcmp(s, "float") || !strcmp(s, "double") || !strcmp(s, "angle");
}

static void qparse_stmt(QParse *p);

static void qparse_for_stmt(QParse *p) {
    char vname[64], type[64];
    long long start, end, v;
    int bstart, bend, saved_pos, base_nc;
    int has_type = 0;
    qadvance(p);    /* past 'for' */
    if (qtok(p)->kind != Q_IDENT) qdie(qtok(p)->line, "expected loop variable");
    qtok_str(p, qtok(p), type, sizeof type);
    if (qis_var_type(type)) {
        has_type = 1;
        qadvance(p);
    }
    {
        QTok id = qexpect_ident(p, "loop variable");
        qtok_str(p, &id, vname, sizeof vname);
    }
    if (!has_type && qis_var_type(vname))
        qdie(qtok(p)->line, "expected loop variable name");
    if (!(qtok(p)->kind == Q_IDENT && qtxt(p, qtok(p), "in")))
        qdie(qtok(p)->line, "expected 'in'");
    qadvance(p);
    qexpect(p, "[");
    start = qexpect_index(p, "loop start");
    qexpect(p, ":");
    end = qexpect_index(p, "loop end");
    qexpect(p, "]");
    qexpect(p, "{");
    qskip_block(p, &bstart, &bend);
    if (end < start) return;
    if (end - start > 1000000) qdie(qtok(p)->line, "loop has too many iterations");
    saved_pos = p->pos;
    base_nc = p->nconsts;
    for (v = start; v <= end; v++) {
        QConst *c;
        if (base_nc >= 64) qdie(qtok(p)->line, "too many constants");
        c = &p->consts[base_nc];
        snprintf(c->name, sizeof c->name, "%s", vname);
        snprintf(c->expr, sizeof c->expr, "%lld", v);
        c->val = (double)v;
        c->is_int = 1;
        c->ival = v;
        p->nconsts = base_nc + 1;
        p->pos = bstart;
        while (p->pos < bend) qparse_stmt(p);
        p->nconsts = base_nc;
    }
    p->pos = saved_pos;
}

/* --- classical condition expressions ------------------------------------ */

static void qc_put(QParse *p, char *b, int *n, int cap, const char *s) {
    int k = (int)strlen(s);
    if (*n + k >= cap) qdie(qtok(p)->line, "condition expression too long");
    memcpy(b + *n, s, (size_t)k + 1);
    *n += k;
}

static void qc_or(QParse *p, char *b, int *n, int cap);

/* AUDIT[RED] QASM-06 (source): condition parser omits c[i], const lookup, arithmetic, unary - */
static void qc_prim(QParse *p, char *b, int *n, int cap) {
    QTok *t = qtok(p);
    if (qtxt(p, t, "(")) {
        qadvance(p);
        qc_put(p, b, n, cap, "(");
        qc_or(p, b, n, cap);
        qc_put(p, b, n, cap, ")");
        qexpect(p, ")");
    } else if (t->kind == Q_NUM) {
        char tmp[64];
        if (t->len >= (int)sizeof tmp) qdie(t->line, "number too long");
        memcpy(tmp, p->src + t->off, (size_t)t->len);
        tmp[t->len] = '\0';
        qc_put(p, b, n, cap, tmp);
        qadvance(p);
    } else if (t->kind == Q_IDENT) {
        QTok id = *t;
        char nm[64];
        QReg *r;
        qtok_str(p, &id, nm, sizeof nm);
        if (!strcmp(nm, "true")) { qc_put(p, b, n, cap, "1"); qadvance(p); return; }
        if (!strcmp(nm, "false")) { qc_put(p, b, n, cap, "0"); qadvance(p); return; }
        {
            QVar *qv = qvar_lookup(p, nm);
            if (qv) {
                char tmp[96];
                snprintf(tmp, sizeof tmp, "(__v_%s)", nm);
                qc_put(p, b, n, cap, tmp);
                qadvance(p);
                return;
            }
        }
        r = qlookup(p, &id, p->cregs, p->ncreg, id.line);
        qadvance(p);
        if (r->size == 1) {
            char tmp[96];
            snprintf(tmp, sizeof tmp, "(__c_%s[0] & 1)", r->name);
            qc_put(p, b, n, cap, tmp);
        } else {
            char tmp[96];
            snprintf(tmp, sizeof tmp, "__qasm_val(__c_%s, %lld)", r->name, r->size);
            qc_put(p, b, n, cap, tmp);
        }
    } else {
        qdie(t->line, "unsupported classical condition");
    }
}

static void qc_cmp(QParse *p, char *b, int *n, int cap) {
    qc_prim(p, b, n, cap);
    for (;;) {
        QTok *t = qtok(p);
        if (qtxt(p, t, "==") || qtxt(p, t, "!=") || qtxt(p, t, "<") ||
            qtxt(p, t, ">") || qtxt(p, t, "<=") || qtxt(p, t, ">=")) {
            char op[4];
            int k = t->len < 3 ? t->len : 2;
            memcpy(op, p->src + t->off, (size_t)k);
            op[k] = '\0';
            qadvance(p);
            qc_put(p, b, n, cap, op);
            qc_prim(p, b, n, cap);
        } else break;
    }
}

static void qc_not(QParse *p, char *b, int *n, int cap) {
    if (qtxt(p, qtok(p), "!")) {
        qadvance(p);
        qc_put(p, b, n, cap, "!");
        qc_not(p, b, n, cap);
    } else {
        qc_cmp(p, b, n, cap);
    }
}

static void qc_and(QParse *p, char *b, int *n, int cap) {
    qc_not(p, b, n, cap);
    while (qtxt(p, qtok(p), "&&")) {
        qadvance(p);
        qc_put(p, b, n, cap, "&&");
        qc_not(p, b, n, cap);
    }
}

static void qc_or(QParse *p, char *b, int *n, int cap) {
    qc_and(p, b, n, cap);
    while (qtxt(p, qtok(p), "||")) {
        qadvance(p);
        qc_put(p, b, n, cap, "||");
        qc_and(p, b, n, cap);
    }
}

static int qis_assign_sym(QParse *p, QTok *t) {
    return t->kind == Q_SYM && (qtxt(p, t, "=") || qtxt(p, t, "+=") ||
        qtxt(p, t, "-=") || qtxt(p, t, "*=") || qtxt(p, t, "/=") ||
        qtxt(p, t, "%="));
}

static int qexpr_range_const(QParse *p, int start, int end, double *out) {
    int i, saved;
    for (i = start; i < end; i++) {
        QTok *t = &p->t[i];
        if (t->kind == Q_IDENT) {
            char nm[64];
            qtok_str(p, t, nm, sizeof nm);
            if (!strcmp(nm, "pi") || !strcmp(nm, "true") || !strcmp(nm, "false")) continue;
            if (qexpr_func(nm) || !strcmp(nm, "int") || !strcmp(nm, "float") ||
                !strcmp(nm, "double")) continue;
            if (!qconst_lookup(p, nm)) return 0;
        }
    }
    saved = p->pos;
    p->pos = start;
    *out = qeval_shift(p);
    if (p->pos != end) { p->pos = saved; return 0; }
    p->pos = saved;
    return 1;
}

static void qparse_var_decl_stmt(QParse *p, const char *cond) {
    char type[64], name[64], expr[QASM_EXPR];
    QTok ty = *qtok(p), nm;
    int is_float, is_bool, have_init = 0, start = 0, end = 0, n = 0;
    double val = 0.0;
    qtok_str(p, &ty, type, sizeof type);
    qadvance(p);
    nm = qexpect_ident(p, "variable name");
    qtok_str(p, &nm, name, sizeof name);
    is_float = !strcmp(type, "float") || !strcmp(type, "double") || !strcmp(type, "angle");
    is_bool = !strcmp(type, "bool");
    expr[0] = '\0';
    if (qtxt(p, qtok(p), "=")) {
        qadvance(p);
        start = p->pos;
        qexpr_sum(p, expr, &n, QASM_EXPR, NULL);
        end = p->pos;
        have_init = 1;
    }
    qexpect(p, ";");
    if (qvar_lookup(p, name) || qconst_lookup(p, name))
        qdie(nm.line, "'%s' is already declared", name);
    if (p->nvars >= 64) qdie(nm.line, "too many variables");
    p->vars[p->nvars].is_float = is_float;
    p->vars[p->nvars].is_bool = is_bool;
    snprintf(p->vars[p->nvars].name, sizeof p->vars[0].name, "%s", name);
    p->nvars++;
    /* AUDIT[BLACK] QASM-04 (verified): caches mutable var in p->consts and never invalidates on assign */
    if (have_init && qexpr_range_const(p, start, end, &val) && p->nconsts < 64) {
        QConst *c = &p->consts[p->nconsts++];
        snprintf(c->name, sizeof c->name, "%s", name);
        snprintf(c->expr, sizeof c->expr, "%s", expr);
        c->val = val;
        c->is_int = !is_float;
        c->ival = is_float ? 0 : (long long)val;
    }
    if (have_init) {
        if (is_float)
            qemit_cond(p, cond, "__v_%s = (double)(%s);", name, expr);
        else
            qemit_cond(p, cond, "__v_%s = (long long)(%s);", name, expr);
    }
}

static void qparse_assign_stmt(QParse *p, const char *cond) {
    QTok nmt = *qtok(p);
    char name[64], expr[QASM_EXPR], op[8];
    QVar *v;
    int n = 0;
    qtok_str(p, &nmt, name, sizeof name);
    qadvance(p);
    v = qvar_lookup(p, name);
    if (!v) qdie(nmt.line, "unknown variable '%s'", name);
    qtok_str(p, qtok(p), op, sizeof op);
    qadvance(p);
    qexpr_sum(p, expr, &n, QASM_EXPR, NULL);
    qexpect(p, ";");
    if (!strcmp(op, "=")) {
        if (v->is_float)
            qemit_cond(p, cond, "__v_%s = (double)(%s);", name, expr);
        else
            qemit_cond(p, cond, "__v_%s = (long long)(%s);", name, expr);
    } else {
        char rhs[QASM_EXPR * 2 + 32];
        snprintf(rhs, sizeof rhs, "((__v_%s) %c (%s))", name, op[0], expr);
        if (v->is_float)
            qemit_cond(p, cond, "__v_%s = (double)%s;", name, rhs);
        else
            qemit_cond(p, cond, "__v_%s = (long long)%s;", name, rhs);
    }
}

static void qparse_measure_assign_stmt(QParse *p, const char *cond) {
    QTok id = *qtok(p);
    QReg *r;
    QArg a;
    long long k;
    qadvance(p);    /* past register name */
    qadvance(p);    /* past '=' */
    r = qlookup(p, &id, p->cregs, p->ncreg, id.line);
    if (!(qtok(p)->kind == Q_IDENT && qtxt(p, qtok(p), "measure")))
        qdie(qtok(p)->line, "expected 'measure' after '='");
    qadvance(p);
    a = qqubit_arg(p);
    qexpect(p, ";");
    if (a.size != r->size)
        qdie(id.line, "classical register '%s' has %lld bits, qubits have %lld",
             r->name, r->size, a.size);
    for (k = 0; k < r->size; k++)
        qemit_measure_into(p, cond, r->name, k, a.base + k);
}

static void qparse_return_stmt(QParse *p) {
    qadvance(p);
    if (qtxt(p, qtok(p), ";")) { qadvance(p); return; }
    qdie(qtok(p)->line, "return with a value is not supported by the qasm frontend");
}

static void qparse_while_stmt(QParse *p, const char *cond) {
    char ce[QASM_EXPR];
    int n = 0, bstart, bend, after;
    qadvance(p);    /* past 'while' */
    qexpect(p, "(");
    qc_or(p, ce, &n, QASM_EXPR);
    qexpect(p, ")");
    qout(p, "    %swhile (%s) {\n", cond ? cond : "", ce);
    if (qtxt(p, qtok(p), "{")) {
        qadvance(p);
        qskip_block(p, &bstart, &bend);
        after = p->pos;
        p->pos = bstart;
        while (p->pos < bend) qparse_stmt(p);
        p->pos = after;
    } else {
        qparse_stmt(p);
    }
    qout(p, "    }\n");
}

static void qparse_stmt_cond(QParse *p, const char *cond);

/* AUDIT[BLACK] QASM-02 (verified): prepends if(cond) per stmt, re-evaluating cond mid-block */
static void qcond_stmt(QParse *p, const char *outer) {
    char expr[QASM_EXPR], cond[QASM_EXPR + 32];
    int n = 0;
    expr[0] = '\0';
    qexpect(p, "(");
    qc_or(p, expr, &n, QASM_EXPR);
    if (qtxt(p, qtok(p), "=")) qdie(qtok(p)->line, "expected '=='");
    qexpect(p, ")");
    p->cond_used = 1;
    if (outer) snprintf(cond, sizeof cond, "%sif (%s) ", outer, expr);
    else snprintf(cond, sizeof cond, "if (%s) ", expr);
    if (qtxt(p, qtok(p), "{")) {
        qadvance(p);
        while (!qtxt(p, qtok(p), "}")) {
            if (qtok(p)->kind == Q_EOF) qdie(qtok(p)->line, "unterminated 'if' block");
            qparse_stmt_cond(p, cond);
        }
        qexpect(p, "}");
    } else {
        qparse_stmt_cond(p, cond);
    }
}

/* AUDIT[RED] QASM-10 (source): no else, no for in if, flat global p->vars leaks across blocks */
static void qparse_stmt_cond(QParse *p, const char *cond) {
    QTok *t = qtok(p);
    if (t->kind == Q_IDENT) {
        char tn[64];
        qtok_str(p, t, tn, sizeof tn);
        if (qis_var_type(tn) && p->pos + 2 < p->nt &&
            p->t[p->pos + 1].kind == Q_IDENT && p->t[p->pos + 2].kind == Q_SYM &&
            (qtxt(p, &p->t[p->pos + 2], "=") || qtxt(p, &p->t[p->pos + 2], ";"))) {
            qparse_var_decl_stmt(p, cond);
            return;
        }
        if (qtxt(p, t, "while")) { qparse_while_stmt(p, cond); return; }
        if (qtxt(p, t, "return")) { qparse_return_stmt(p); return; }
        if (p->pos + 1 < p->nt && qis_assign_sym(p, &p->t[p->pos + 1])) {
            char nm[64];
            qtok_str(p, t, nm, sizeof nm);
            if (qvar_lookup(p, nm)) qparse_assign_stmt(p, cond);
            else qparse_measure_assign_stmt(p, cond);
            return;
        }
    }
    if (t->kind == Q_IDENT && qtxt(p, t, "measure")) {
        qparse_measure_stmt(p, cond);
        return;
    }
    if (t->kind == Q_IDENT && qtxt(p, t, "reset")) {
        qparse_reset_stmt(p, cond);
        return;
    }
    if (t->kind == Q_IDENT && qtxt(p, t, "barrier")) {
        qadvance(p);
        qskip_to_semi(p);
        return;
    }
    if (t->kind == Q_IDENT && qtxt(p, t, "if")) {
        qadvance(p);
        qcond_stmt(p, cond);
        return;
    }
    qparse_call_stmt(p, cond);
}

static void qparse_stmt(QParse *p) {
    QTok *t = qtok(p);
    if (t->kind == Q_IDENT && qtxt(p, t, "OPENQASM")) {
        qadvance(p);
        qskip_to_semi(p);
        return;
    }
    /* AUDIT[RED] QASM-09 (source): silently skips multiline/commented include; qx_expand loses line map */
    if (t->kind == Q_IDENT && qtxt(p, t, "include")) {
        qadvance(p);
        qskip_to_semi(p);
        return;
    }
    if (t->kind == Q_IDENT && qtxt(p, t, "const")) {
        qparse_const_stmt(p);
        return;
    }
    if (t->kind == Q_IDENT) {
        char tn[64];
        qtok_str(p, t, tn, sizeof tn);
        if (qis_var_type(tn) && p->pos + 2 < p->nt &&
            p->t[p->pos + 1].kind == Q_IDENT &&
            p->t[p->pos + 2].kind == Q_SYM &&
            (qtxt(p, &p->t[p->pos + 2], "=") || qtxt(p, &p->t[p->pos + 2], ";"))) {
            qparse_var_decl_stmt(p, NULL);
            return;
        }
    }
    if (t->kind == Q_IDENT && (qtxt(p, t, "qreg") || qtxt(p, t, "creg"))) {
        int is_q = qtxt(p, t, "qreg");
        QTok nm;
        long long size;
        qadvance(p);
        nm = qexpect_ident(p, "register name");
        qexpect(p, "[");
        size = qexpect_index(p, "register size");
        qexpect(p, "]");
        qexpect(p, ";");
        qdeclare_reg(p, is_q, &nm, size);
        return;
    }
    if (t->kind == Q_IDENT && (qtxt(p, t, "qubit") || qtxt(p, t, "bit"))) {
        int is_q = qtxt(p, t, "qubit");
        QTok nm;
        long long size = 1;
        QReg *r;
        qadvance(p);
        if (qtxt(p, qtok(p), "[")) {
            qadvance(p);
            size = qexpect_index(p, "register size");
            qexpect(p, "]");
        }
        nm = qexpect_ident(p, "register name");
        if (!is_q && qtxt(p, qtok(p), "=")) {
            QArg a;
            long long k;
            qadvance(p);
            if (!(qtok(p)->kind == Q_IDENT && qtxt(p, qtok(p), "measure")))
                qdie(qtok(p)->line, "expected 'measure' after '='");
            qadvance(p);
            a = qqubit_arg(p);
            qexpect(p, ";");
            if (a.size != size)
                qdie(nm.line, "bit register '%s' has %lld bits, qubits have %lld",
                     p->src + nm.off, size, a.size);
            r = qdeclare_reg(p, 0, &nm, size);
            for (k = 0; k < size; k++)
                qemit_measure_into(p, NULL, r->name, k, a.base + k);
            return;
        }
        qexpect(p, ";");
        qdeclare_reg(p, is_q, &nm, size);
        return;
    }
    if (t->kind == Q_IDENT && p->pos + 1 < p->nt &&
        qis_assign_sym(p, &p->t[p->pos + 1])) {
        char nm[64];
        qtok_str(p, t, nm, sizeof nm);
        if (qvar_lookup(p, nm)) qparse_assign_stmt(p, NULL);
        else qparse_measure_assign_stmt(p, NULL);
        return;
    }
    if (t->kind == Q_IDENT && qtxt(p, t, "gate")) {
        qadvance(p);
        qparse_gate_def(p);
        return;
    }
    if (t->kind == Q_IDENT && qtxt(p, t, "def")) {
        qadvance(p);
        qparse_def(p);
        return;
    }
    if (t->kind == Q_IDENT && qtxt(p, t, "opaque")) {
        qdie(t->line, "opaque declarations are not supported by the qasm frontend");
    }
    if (t->kind == Q_IDENT && qtxt(p, t, "for")) {
        qparse_for_stmt(p);
        return;
    }
    if (t->kind == Q_IDENT && qtxt(p, t, "while")) {
        qparse_while_stmt(p, NULL);
        return;
    }
    if (t->kind == Q_IDENT && qtxt(p, t, "return")) {
        qparse_return_stmt(p);
        return;
    }
    if (t->kind == Q_IDENT && qtxt(p, t, "barrier")) {
        qadvance(p);
        qskip_to_semi(p);
        return;
    }
    if (t->kind == Q_IDENT && qtxt(p, t, "if")) {
        qadvance(p);
        qcond_stmt(p, NULL);
        return;
    }
    if (t->kind == Q_IDENT && qtxt(p, t, "measure")) {
        qparse_measure_stmt(p, NULL);
        return;
    }
    if (t->kind == Q_IDENT && qtxt(p, t, "reset")) {
        qparse_reset_stmt(p, NULL);
        return;
    }
    if (t->kind == Q_IDENT) {
        qparse_call_stmt(p, NULL);
        return;
    }
    qdie(t->line, "unexpected token");
}

/* --- program assembly --------------------------------------------------- */

static void qemit_creg_init(QParse *p, const char *indent) {
    int i;
    for (i = 0; i < p->ncreg; i++)
        qout(p, "%s    long long __c_%s[%lld];\n", indent, p->cregs[i].name, p->cregs[i].size);
    for (i = 0; i < p->ncreg; i++)
        qout(p, "%s    { long long __i; for (__i = 0; __i < %lld; __i++) "
                "__c_%s[__i] = 0; }\n",
             indent, p->cregs[i].size, p->cregs[i].name);
}

static void qemit_var_decls(QParse *p, const char *indent) {
    int i;
    for (i = 0; i < p->nvars; i++)
        qout(p, "%s    %s __v_%s = 0%s;\n", indent,
             p->vars[i].is_float ? "double" : "long long", p->vars[i].name,
             p->vars[i].is_float ? ".0" : "");
}

static void qemit_state_dump(QParse *p, const char *indent) {
    qout(p, "%s    { long long __i; for (__i = 0; __i < (1LL << %lld); __i++) "
            "printf(\"state %%lld %%.9f %%.9f\\n\", __i, "
            "cfrt_q_re(__q, __i), cfrt_q_im(__q, __i)); }\n",
         indent, p->total);
}

static void qx_append(char **out, size_t *len, size_t *cap, const char *data, size_t n) {
    if (*len + n + 1 > *cap) {
        size_t nc = *cap ? *cap * 2 : 4096;
        while (nc < *len + n + 1) nc *= 2;
        *out = realloc(*out, nc);
        if (!*out) cf_die(0, "qasm: out of memory");
        *cap = nc;
    }
    memcpy(*out + *len, data, n);
    *len += n;
    (*out)[*len] = '\0';
}

static char *qx_read(const char *path, long *out_size) {
    FILE *f = fopen(path, "rb");
    long sz;
    char *buf;
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    sz = ftell(f);
    if (sz < 0 || sz > 4 * 1024 * 1024) { fclose(f); return NULL; }
    rewind(f);
    buf = (char *)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    if (sz > 0 && fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        fclose(f); free(buf); return NULL;
    }
    buf[sz] = '\0';
    fclose(f);
    if (out_size) *out_size = sz;
    return buf;
}

/* Splice user include files textually before lexing, so gate/def bodies keep
 * stable token indices. stdgates.inc and qelib1.inc stay as no-op statements
 * (the built-in gate table already covers them). */
static void qx_expand(const char *src, const char *base_path, int depth,
                      char **out, size_t *olen, size_t *ocap) {
    size_t i = 0, n = strlen(src);
    int line = 1;
    while (i < n) {
        char c = src[i];
        if (c == '\n') { line++; qx_append(out, olen, ocap, &src[i], 1); i++; continue; }
        if (c == '/' && i + 1 < n && src[i + 1] == '/') {
            size_t st = i;
            while (i < n && src[i] != '\n') i++;
            qx_append(out, olen, ocap, src + st, i - st);
            continue;
        }
        if (c == '/' && i + 1 < n && src[i + 1] == '*') {
            size_t st = i;
            i += 2;
            while (i + 1 < n && !(src[i] == '*' && src[i + 1] == '/')) {
                if (src[i] == '\n') line++;
                i++;
            }
            if (i + 1 < n) i += 2; else i = n;
            qx_append(out, olen, ocap, src + st, i - st);
            continue;
        }
        if (c == '"') {
            size_t st = i++;
            while (i < n && src[i] != '"') {
                if (src[i] == '\\' && i + 1 < n) i++;
                if (src[i] == '\n') line++;
                i++;
            }
            if (i < n) i++;
            qx_append(out, olen, ocap, src + st, i - st);
            continue;
        }
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_') {
            size_t st = i;
            while (i < n && ((src[i] >= 'A' && src[i] <= 'Z') ||
                             (src[i] >= 'a' && src[i] <= 'z') ||
                             (src[i] >= '0' && src[i] <= '9') || src[i] == '_'))
                i++;
            if (i - st == 7 && memcmp(src + st, "include", 7) == 0) {
                size_t j = i;
                while (j < n && (src[j] == ' ' || src[j] == '\t')) j++;
                if (j < n && src[j] == '"') {
                    size_t fn_start = ++j;
                    while (j < n && src[j] != '"' && src[j] != '\n') j++;
                    if (j < n && src[j] == '"') {
                        size_t fn_len = j - fn_start;
                        size_t k = ++j;
                        while (k < n && (src[k] == ' ' || src[k] == '\t')) k++;
                        if (k < n && src[k] == ';') {
                            char name[512], path[sizeof g_qasm_inc_paths[0]];
                            char *content = NULL;
                            int q;
                            if (fn_len >= sizeof name) cf_die(line, "qasm: include name too long");
                            memcpy(name, src + fn_start, fn_len);
                            name[fn_len] = '\0';
                            if (!strcmp(name, "stdgates.inc") || !strcmp(name, "qelib1.inc")) {
                                qx_append(out, olen, ocap, src + st, k + 1 - st);
                                i = k + 1;
                                continue;
                            }
                            const char *slash = base_path && name[0] != '/' ? strrchr(base_path, '/') : NULL;
                            size_t prefix = slash ? (size_t)(slash - base_path) + 1 : 0;
                            if (prefix + fn_len >= sizeof path) cf_die(line, "qasm: include path too long");
                            if (prefix) memcpy(path, base_path, prefix);
                            memcpy(path + prefix, name, fn_len + 1);
                            content = qx_read(path, NULL);
                            if (!content && prefix) {
                                content = qx_read(name, NULL);
                                if (content) snprintf(path, sizeof path, "%s", name);
                            }
                            if (!content)
                                cf_die(line, "qasm: %s: cannot open include '%s'",
                                       base_path ? base_path : "<input>", name);
                            if (depth >= 16) {
                                free(content);
                                cf_die(line, "qasm: include nesting too deep");
                            }
                            for (q = 0; q < depth; q++)
                                if (!strcmp(g_qasm_inc_paths[q], path)) {
                                    free(content);
                                    cf_die(line, "qasm: include cycle: %s", path);
                                }
                            snprintf(g_qasm_inc_paths[depth], sizeof g_qasm_inc_paths[0], "%s", path);
                            qx_expand(content, path, depth + 1, out, olen, ocap);
                            free(content);
                            qx_append(out, olen, ocap, "\n", 1);
                            i = k + 1;
                            continue;
                        }
                    }
                }
            }
            qx_append(out, olen, ocap, src + st, i - st);
            continue;
        }
        qx_append(out, olen, ocap, &c, 1);
        i++;
    }
}

/* --- emission peephole: merge/cancel adjacent single-qubit gates ---------- */

#define FB_MAX_PENDING 64
#define FB_THETA_CAP 2048

typedef struct {
    int active;
    long long q;
    int code;
    char theta[FB_THETA_CAP];
} FbPending;

typedef struct {
    char *buf;
    size_t len, cap;
} FbOut;

static void fb_put(FbOut *o, const char *s, size_t n) {
    if (o->len + n + 1 > o->cap) {
        size_t nc = o->cap ? o->cap * 2 : 4096;
        while (nc < o->len + n + 1) nc *= 2;
        o->buf = realloc(o->buf, nc);
        if (!o->buf) cf_die(0, "qasm: out of memory");
        o->cap = nc;
    }
    memcpy(o->buf + o->len, s, n);
    o->len += n;
    o->buf[o->len] = '\0';
}

static void fb_puts(FbOut *o, const char *s) { fb_put(o, s, strlen(s)); }

static void fb_flush_one(FbOut *o, FbPending *g, int backend) {
    char line[FB_THETA_CAP + 128];
    if (!g->active) return;
    snprintf(line, sizeof line, "    %s(__q, %lld, %d, %s);\n",
             backend == QB_DM ? "cfrt_dm_gate1" : "cfrt_q_gate1",
             g->q, g->code, g->theta);
    fb_puts(o, line);
    g->active = 0;
}

static void fb_flush_all(FbOut *o, FbPending *pend, int np, int backend) {
    int i;
    for (i = 0; i < np; i++) fb_flush_one(o, &pend[i], backend);
}

/* AUDIT[BLACK] QASM-01 (source): >64 gates calls fb_puts on non-NUL slice (O(N^2) tail duplication) */
static char *qasm_fuse_body(const char *body, int backend) {
    const char *prefix = backend == QB_DM ? "    cfrt_dm_gate1(__q, "
                                          : "    cfrt_q_gate1(__q, ";
    size_t plen = strlen(prefix);
    FbOut out = {0, 0, 0};
    FbPending pend[FB_MAX_PENDING];
    int np = 0, i;
    const char *line = body;
    memset(pend, 0, sizeof pend);
    while (line && *line) {
        const char *nl = strchr(line, '\n');
        size_t llen = nl ? (size_t)(nl - line + 1) : strlen(line);
        int matched = 0;
        if (llen > plen && strncmp(line, prefix, plen) == 0) {
            char *end;
            long long q = strtoll(line + plen, &end, 10);
            if (end && *end == ',' && end[1] == ' ') {
                end += 2;
                long code = strtol(end, &end, 10);
                if (*end == ',' && end[1] == ' ') {
                    const char *ts = end + 2;
                    size_t tail = 3;      /* ");\n" or ");" */
                    size_t bodylen = llen;
                    if (bodylen >= 2 && line[bodylen - 2] == ')' &&
                        line[bodylen - 1] == ';') tail = 2;
                    else if (bodylen >= 3 && line[bodylen - 3] == ')' &&
                             line[bodylen - 2] == ';' && line[bodylen - 1] == '\n') tail = 3;
                    else tail = 0;
                    if (tail && (size_t)((line + bodylen - tail) - ts) < FB_THETA_CAP) {
                        size_t tlen = (size_t)((line + bodylen - tail) - ts);
                        char th[FB_THETA_CAP];
                        memcpy(th, ts, tlen);
                        th[tlen] = '\0';
                        matched = 1;
                        {
                            int idx = -1;
                            for (i = 0; i < np; i++)
                                if (pend[i].active && pend[i].q == q) { idx = i; break; }
                            if (idx < 0) {
                                if (np >= FB_MAX_PENDING) {
                                    fb_puts(&out, line);
                                } else {
                                    pend[np].active = 1;
                                    pend[np].q = q;
                                    pend[np].code = (int)code;
                                    snprintf(pend[np].theta, FB_THETA_CAP, "%s", th);
                                    np++;
                                }
                            } else {
                                FbPending *g = &pend[idx];
                                int merged = 0;
                                if (g->code == (int)code) {
                                    if (code == 6 || code == 7 || code == 8 || code == 9) {
                                        char nt[FB_THETA_CAP];
                                        int m = snprintf(nt, sizeof nt, "((%s)+(%s))",
                                                         g->theta, th);
                                        if (m > 0 && (size_t)m < sizeof nt) {
                                            memcpy(g->theta, nt, (size_t)m + 1);
                                            merged = 1;
                                        }
                                    } else if (code >= 0 && code <= 3) {
                                        g->active = 0;   /* self-inverse */
                                        merged = 1;
                                    } else if (code == 4 &&
                                               !strcmp(g->theta, "0.0") && !strcmp(th, "0.0")) {
                                        g->code = 3;     /* S*S = Z */
                                        snprintf(g->theta, FB_THETA_CAP, "0.0");
                                        merged = 1;
                                    } else if (code == 5 &&
                                               !strcmp(g->theta, "0.0") && !strcmp(th, "0.0")) {
                                        g->code = 4;     /* T*T = S */
                                        snprintf(g->theta, FB_THETA_CAP, "0.0");
                                        merged = 1;
                                    }
                                }
                                if (!merged) {
                                    fb_flush_one(&out, g, backend);
                                    if (np >= FB_MAX_PENDING) {
                                        fb_puts(&out, line);
                                    } else {
                                        pend[np].active = 1;
                                        pend[np].q = q;
                                        pend[np].code = (int)code;
                                        snprintf(pend[np].theta, FB_THETA_CAP, "%s", th);
                                        np++;
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        if (!matched) {
            fb_flush_all(&out, pend, np, backend);
            fb_put(&out, line, llen);
        }
        line = nl ? nl + 1 : NULL;
    }
    fb_flush_all(&out, pend, np, backend);
    return out.buf;
}

static char *qasm_translate(const char *source, const char *path, int backend,
                            double noise, int noise_model, int probe,
                            int *out_nonclifford, int *out_total) {
    QParse p;
    char *gen = NULL;
    char *body;
    size_t blen;
    int i;
    long long shots = qasm_opt_shots;
    unsigned long long seed = qasm_opt_seed;
    int need_val;
    memset(&p, 0, sizeof p);
    p.src = source;
    p.backend = backend;
    p.noise = noise;
    p.noise_model = noise_model;
    p.probe = probe;
    if (p.backend == QB_STAB && p.noise > 0.0)
        cf_die(0, "--qasm-noise is not supported by --qasm-backend=stab");
    if (p.backend != QB_STATE && getenv("CF_QASM_STATE"))
        cf_die(0, "CF_QASM_STATE requires --qasm-backend=state");
    g_qasm_include_depth = 0;
    g_qasm_cur_file = path;
    {
        size_t elen = 0, ecap = 0;
        char *expanded = NULL;
        qx_expand(source, path, 0, &expanded, &elen, &ecap);
        p.src = expanded ? expanded : "";
        g_qasm_expand_buf = expanded;
    }
    qlex(&p);
    while (qtok(&p)->kind != Q_EOF) qparse_stmt(&p);
    g_qasm_cur_file = NULL;
    if (out_total) *out_total = (int)p.total;
    if (probe && p.nonclifford) {
        free(p.out);
        free(p.t);
        free(g_qasm_expand_buf);
        g_qasm_expand_buf = NULL;
        if (out_nonclifford) *out_nonclifford = 1;
        return NULL;
    }
    if (p.total < 1) qdie(1, "program declares no qubits");
    need_val = p.cond_used || (shots > 1 && p.ncreg > 0);

    body = p.out;
    blen = p.olen;
    p.out = NULL; p.olen = 0; p.ocap = 0;
    if (body && p.backend != QB_STAB) {
        char *fused = qasm_fuse_body(body, p.backend);
        if (fused) { free(body); body = fused; blen = strlen(fused); }
    }
    qout(&p, "/* generated by the cfabric qasm frontend */\n");
    qout(&p, "#include <stdio.h>\n");
    qout(&p, "#include <stdlib.h>\n");
    if (p.funcs_used) qout(&p, "#include <math.h>\n");
    if (need_val) {
        qout(&p, "static unsigned long long __qasm_val(const long long *r, long long n) {\n");
        qout(&p, "    unsigned long long v = 0;\n    long long i;\n");
        qout(&p, "    for (i = 0; i < n; i++) if (r[i] & 1) v |= 1ULL << i;\n");
        qout(&p, "    return v;\n}\n");
    }
    qout(&p, "int main(void) {\n");
    {
        const char *alloc_fn = p.backend == QB_STAB ? "cfrt_st_alloc"
                              : p.backend == QB_DM ? "cfrt_dm_alloc" : "cfrt_q_alloc";
        const char *free_fn = p.backend == QB_STAB ? "cfrt_st_free"
                             : p.backend == QB_DM ? "cfrt_dm_free" : "cfrt_q_free";
        const char *seed_fn = p.backend == QB_STAB ? "cfrt_st_seed"
                             : p.backend == QB_DM ? "cfrt_dm_seed" : "cfrt_q_seed";
        if (seed) qout(&p, "    %s(%lluULL);\n", seed_fn, seed);
        if (shots == 1) {
            qout(&p, "    void *__q = %s(%lld);\n", alloc_fn, p.total);
            qemit_creg_init(&p, "");
            qemit_var_decls(&p, "");
            if (blen) qappend(&p, body);
            for (i = 0; i < p.ncreg; i++) {
                qout(&p, "    printf(\"%s=\");\n", p.cregs[i].name);
                qout(&p, "    { long long __i; for (__i = %lld - 1; __i >= 0; __i--) "
                         "printf(\"%%d\", (int)(__c_%s[__i] & 1)); }\n",
                     p.cregs[i].size, p.cregs[i].name);
                qout(&p, "    printf(\"\\n\");\n");
            }
            if (getenv("CF_QASM_STATE")) qemit_state_dump(&p, "");
            qout(&p, "    %s(__q);\n", free_fn);
        } else {
            for (i = 0; i < p.ncreg; i++) {
                /* AUDIT[ORANGE] QASM-12 (source): unchecked malloc and tmp[2048] qout line cap in multi-shot */
                qout(&p, "    unsigned long long *__seen_%s = (unsigned long long *)"
                         "malloc(sizeof(unsigned long long) * %lld);\n",
                     p.cregs[i].name, shots);
                qout(&p, "    long long *__cnt_%s = (long long *)malloc(sizeof(long long) * %lld);\n",
                     p.cregs[i].name, shots);
                qout(&p, "    long long __ns_%s = 0;\n", p.cregs[i].name);
            }
            qout(&p, "    long long __shot;\n");
            qout(&p, "    for (__shot = 0; __shot < %lld; __shot++) {\n", shots);
            qout(&p, "        void *__q = %s(%lld);\n", alloc_fn, p.total);
            qemit_creg_init(&p, "    ");
            qemit_var_decls(&p, "    ");
            if (blen) {
                const char *bs = body;
                while (*bs) {
                    const char *be = strchr(bs, '\n');
                    size_t len = be ? (size_t)(be - bs + 1) : strlen(bs);
                    qout(&p, "    %.*s", (int)len, bs);
                    bs += len;
                }
            }
            if (getenv("CF_QASM_STATE")) qemit_state_dump(&p, "    ");
            for (i = 0; i < p.ncreg; i++) {
                qout(&p, "        { unsigned long long __k = __qasm_val(__c_%s, %lld); "
                         "long long __j;\n",
                     p.cregs[i].name, p.cregs[i].size);
                qout(&p, "          for (__j = 0; __j < __ns_%s; __j++) "
                         "if (__seen_%s[__j] == __k) break;\n",
                     p.cregs[i].name, p.cregs[i].name);
                qout(&p, "          if (__j == __ns_%s) { __seen_%s[__ns_%s] = __k; "
                         "__cnt_%s[__ns_%s] = 0; __ns_%s++; }\n",
                     p.cregs[i].name, p.cregs[i].name, p.cregs[i].name,
                     p.cregs[i].name, p.cregs[i].name, p.cregs[i].name);
                qout(&p, "          __cnt_%s[__j]++; }\n", p.cregs[i].name);
            }
            qout(&p, "        %s(__q);\n", free_fn);
            qout(&p, "    }\n");
            for (i = 0; i < p.ncreg; i++) {
                qout(&p, "    { long long __k, __i;\n");
                qout(&p, "      for (__k = 0; __k < __ns_%s; __k++) {\n", p.cregs[i].name);
                qout(&p, "          printf(\"%s=\");\n", p.cregs[i].name);
                qout(&p, "          for (__i = %lld - 1; __i >= 0; __i--) "
                         "printf(\"%%d\", (int)((__seen_%s[__k] >> __i) & 1ULL));\n",
                     p.cregs[i].size, p.cregs[i].name);
                qout(&p, "          printf(\" %%lld/%%lld\\n\", __cnt_%s[__k], %lldLL);\n",
                     p.cregs[i].name, shots);
                qout(&p, "      }\n");
                qout(&p, "      free(__seen_%s); free(__cnt_%s); }\n",
                     p.cregs[i].name, p.cregs[i].name);
            }
        }
    }
    qout(&p, "    return 0;\n}\n");
    gen = p.out;
    free(body);
    free(p.t);
    free(g_qasm_expand_buf);
    g_qasm_expand_buf = NULL;
    if (getenv("CF_QASM_DUMP_C")) fputs(gen, stderr);
    return gen;
}


void qasm_compile_pipeline(const char *source, const char *path) {
    char *gen;
    int backend = qasm_opt_backend;
    if (backend == QB_AUTO) {
        if (qasm_opt_noise > 0.0 || getenv("CF_QASM_STATE")) {
            backend = QB_STATE;
        } else {
            int noncliff = 0, total = 0;
            gen = qasm_translate(source, path, QB_STAB, 0.0, 0, 1, &noncliff, &total);
            if (gen) {
                cf_frontend_compile(CF_LANG_C, gen, path);
                free(gen);
                return;
            }
            if (noncliff && total > 24)
                cf_die(0, "qasm: circuit needs %d qubits and is not Clifford; "
                          "--qasm-backend=auto requires a Clifford circuit above 24 qubits",
                       total);
            backend = QB_STATE;
        }
    }
    gen = qasm_translate(source, path, backend, qasm_opt_noise,
                         qasm_opt_noise_model, 0, NULL, NULL);
    if (!gen) cf_die(0, "qasm: internal translation failure");
    cf_frontend_compile(CF_LANG_C, gen, path);
    free(gen);
}

#endif
