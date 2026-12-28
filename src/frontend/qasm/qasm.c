/* OpenQASM 2.0 subset frontend.
 *
 * Translates a quantum circuit into a small C program that drives the
 * cfrt_q_* statevector runtime (src/runtime/q/q_core.c) and hands that
 * program to the ordinary C frontend, so every native output path the C
 * frontend has (JIT, --exe, -c, --verilog) works unchanged.
 *
 * Supported: OPENQASM 2.0 and include directives (skipped), qreg/creg,
 * measure, reset, barrier, if (creg == N) conditionals, and the standard
 * gates h x y z s sdg t tdg id rx ry rz p u1 u2 u3 cx cz cy swap crz cp cu1
 * ccx cswap. Custom gate definitions are rejected with a diagnostic.
 *
 * Output: after the circuit runs once, each classical register is printed
 * as name=<bits, highest index first>.
 */
#include "frontend/frontend.h"
#include "cfabric_ir.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if CF_FRONTEND_QASM

enum { Q_IDENT, Q_NUM, Q_STR, Q_SYM, Q_EOF };

typedef struct {
    int kind, off, len, line;
} QTok;

typedef struct {
    char name[64];
    long long size, base;
} QReg;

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
    long long total;
    int cond_used;
} QParse;

static void qdie(int line, const char *fmt, ...) __attribute__((noreturn));
static void qdie(int line, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    cf_die(line, "qasm: %s", buf);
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

/* --- tokenizer ---------------------------------------------------------- */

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
                (c == '.' && s[i + 1] >= '0' && s[i + 1] <= '9')) {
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
            if ((c == '-' && s[i + 1] == '>') ||
                (c == '=' && s[i + 1] == '=')) { t->len = 2; i += 2; }
            else { t->len = 1; i++; }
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

static QTok *qtok(QParse *p) { return &p->t[p->pos]; }

/* --- parser helpers ----------------------------------------------------- */

static int qtxt(QParse *p, QTok *t, const char *s) {
    return t->len == (int)strlen(s) && memcmp(p->src + t->off, s, (size_t)t->len) == 0;
}

static void qadvance(QParse *p) {
    if (p->t[p->pos].kind != Q_EOF) p->pos++;
}

static void qexpect(QParse *p, const char *sym) {
    QTok *t = qtok(p);
    if (!qtxt(p, t, sym))
        qdie(t->line, "expected '%s'", sym);
    qadvance(p);
}

static QTok qexpect_ident(QParse *p, const char *what) {
    QTok *t = qtok(p);
    if (t->kind != Q_IDENT)
        qdie(t->line, "expected %s", what);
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

/* --- numeric parameter expressions -------------------------------------- */

static void qexpr_put(char *b, int *n, int cap, const char *s) {
    int k = (int)strlen(s);
    if (*n + k >= cap) qdie(0, "parameter expression too long");
    memcpy(b + *n, s, (size_t)k + 1);
    *n += k;
}

static void qexpr_sum(QParse *p, char *b, int *n, int cap);

static void qexpr_prim(QParse *p, char *b, int *n, int cap) {
    QTok *t = qtok(p);
    if (t->kind == Q_NUM) {
        char tmp[64];
        if (t->len >= (int)sizeof tmp) qdie(t->line, "number too long");
        memcpy(tmp, p->src + t->off, (size_t)t->len);
        tmp[t->len] = '\0';
        qexpr_put(b, n, cap, tmp);
        qadvance(p);
    } else if (t->kind == Q_IDENT && qtxt(p, t, "pi")) {
        qexpr_put(b, n, cap, "3.14159265358979323846");
        qadvance(p);
    } else if (qtxt(p, t, "(")) {
        qadvance(p);
        qexpr_put(b, n, cap, "(");
        qexpr_sum(p, b, n, cap);
        qexpr_put(b, n, cap, ")");
        qexpect(p, ")");
    } else {
        qdie(t->line, "unsupported parameter expression");
    }
}

static void qexpr_unary(QParse *p, char *b, int *n, int cap) {
    QTok *t = qtok(p);
    if (qtxt(p, t, "-") || qtxt(p, t, "+")) {
        char op[2];
        op[0] = p->src[t->off];
        op[1] = '\0';
        qadvance(p);
        qexpr_put(b, n, cap, op);
        qexpr_unary(p, b, n, cap);
    } else {
        qexpr_prim(p, b, n, cap);
    }
}

static void qexpr_prod(QParse *p, char *b, int *n, int cap) {
    qexpr_unary(p, b, n, cap);
    for (;;) {
        QTok *t = qtok(p);
        if (qtxt(p, t, "*") || qtxt(p, t, "/")) {
            char op[2];
            op[0] = p->src[t->off];
            op[1] = '\0';
            qadvance(p);
            qexpr_put(b, n, cap, op);
            qexpr_unary(p, b, n, cap);
        } else break;
    }
}

static void qexpr_sum(QParse *p, char *b, int *n, int cap) {
    qexpr_prod(p, b, n, cap);
    for (;;) {
        QTok *t = qtok(p);
        if (qtxt(p, t, "+") || qtxt(p, t, "-")) {
            char op[2];
            op[0] = p->src[t->off];
            op[1] = '\0';
            qadvance(p);
            qexpr_put(b, n, cap, op);
            qexpr_prod(p, b, n, cap);
        } else break;
    }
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

static long long qqubit_ref(QParse *p) {
    QTok id = qexpect_ident(p, "qubit register");
    long long idx;
    QReg *r = qlookup(p, &id, p->qregs, p->nqreg, id.line);
    qexpect(p, "[");
    idx = qexpect_int(p, "qubit index");
    qexpect(p, "]");
    if (idx >= r->size) qdie(id.line, "qubit index %lld out of range", idx);
    return r->base + idx;
}

static void qcreg_ref(QParse *p, QReg **out_reg, long long *out_idx) {
    QTok id = qexpect_ident(p, "classical register");
    QReg *r = qlookup(p, &id, p->cregs, p->ncreg, id.line);
    qexpect(p, "[");
    *out_idx = qexpect_int(p, "classical bit index");
    qexpect(p, "]");
    if (*out_idx >= r->size) qdie(id.line, "classical bit index %lld out of range", *out_idx);
    *out_reg = r;
}

static void qemit_cond(QParse *p, const char *cond, const char *fmt, ...) {
    char body[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(body, sizeof body, fmt, ap);
    va_end(ap);
    qout(p, "    %s%s\n", cond ? cond : "", body);
}

/* --- statements --------------------------------------------------------- */

static int qgate_kind(const char *name) {
    static const struct { const char *name; int kind; } table[] = {
        {"h", 1}, {"x", 2}, {"y", 3}, {"z", 4}, {"s", 5}, {"t", 6},
        {"sdg", 7}, {"tdg", 8}, {"id", 9},
        {"rx", 10}, {"ry", 11}, {"rz", 12}, {"p", 13}, {"u1", 13},
        {"u2", 14}, {"u3", 15}, {"u", 15},
        {"cx", 20}, {"cnot", 20}, {"cz", 21}, {"cy", 22}, {"swap", 23},
        {"crz", 24}, {"cp", 25}, {"cu1", 25},
        {"ccx", 30}, {"toffoli", 30}, {"cswap", 31}, {"fredkin", 31},
    };
    size_t i;
    for (i = 0; i < sizeof table / sizeof table[0]; i++)
        if (!strcmp(table[i].name, name)) return table[i].kind;
    return 0;
}

static void qgate_stmt(QParse *p, QTok name_tok, const char *cond) {
    char name[64];
    char par[4][256];
    int np = 0, nq = 0, kind;
    long long qs[4];
    qtok_str(p, &name_tok, name, sizeof name);
    kind = qgate_kind(name);
    if (!kind) qdie(name_tok.line, "unknown gate '%s'", name);
    if (qtxt(p, qtok(p), "(")) {
        qadvance(p);
        do {
            int n = 0;
            if (np >= 4) qdie(qtok(p)->line, "too many parameters");
            qexpr_sum(p, par[np], &n, (int)sizeof par[np]);
            np++;
            if (qtxt(p, qtok(p), ",")) qadvance(p);
            else break;
        } while (1);
        qexpect(p, ")");
    }
    do {
        if (nq >= 4) qdie(qtok(p)->line, "too many qubits");
        qs[nq++] = qqubit_ref(p);
        if (qtxt(p, qtok(p), ",")) qadvance(p);
        else break;
    } while (1);
    qexpect(p, ";");

    if (kind >= 1 && kind <= 9) {
        static const struct { int code; const char *theta; } g[] = {
            {0,0}, {0,"0.0"}, {1,"0.0"}, {2,"0.0"}, {3,"0.0"},
            {4,"0.0"}, {5,"0.0"},
            {9,"(-1.57079632679489661923)"}, {9,"(-0.78539816339744830962)"},
            {0,0}
        };
        if (np != 0 || nq != 1) qdie(name_tok.line, "'%s' takes 1 qubit and no parameters", name);
        if (kind == 9) return;   /* id */
        qemit_cond(p, cond, "cfrt_q_gate1(__q, %lld, %d, %s);", qs[0], g[kind].code, g[kind].theta);
        return;
    }
    if (kind >= 10 && kind <= 13) {
        static const int code[] = {0, 6, 7, 8, 9};
        if (np != 1 || nq != 1) qdie(name_tok.line, "'%s' takes 1 qubit and 1 parameter", name);
        qemit_cond(p, cond, "cfrt_q_gate1(__q, %lld, %d, %s);", qs[0], code[kind - 9], par[0]);
        return;
    }
    if (kind == 14) {
        if (np != 2 || nq != 1) qdie(name_tok.line, "'%s' takes 1 qubit and 2 parameters", name);
        qemit_cond(p, cond, "cfrt_q_gate1(__q, %lld, 8, %s);", qs[0], par[1]);
        qemit_cond(p, cond, "cfrt_q_gate1(__q, %lld, 7, 1.57079632679489661923);", qs[0]);
        qemit_cond(p, cond, "cfrt_q_gate1(__q, %lld, 8, %s);", qs[0], par[0]);
        return;
    }
    if (kind == 15) {
        if (np != 3 || nq != 1) qdie(name_tok.line, "'%s' takes 1 qubit and 3 parameters", name);
        qemit_cond(p, cond, "cfrt_q_gate1(__q, %lld, 8, %s);", qs[0], par[2]);
        qemit_cond(p, cond, "cfrt_q_gate1(__q, %lld, 7, %s);", qs[0], par[0]);
        qemit_cond(p, cond, "cfrt_q_gate1(__q, %lld, 8, %s);", qs[0], par[1]);
        return;
    }
    if (kind >= 20 && kind <= 25) {
        static const int code[] = {0, 0, 1, 2, 3, 4, 5};
        static const char *zero = "0.0";
        const char *theta = np == 1 ? par[0] : zero;
        if (nq != 2 || (kind >= 24 ? np != 1 : np != 0))
            qdie(name_tok.line, "'%s' expects 2 qubits%s", name,
                 kind >= 24 ? " and 1 parameter" : "");
        qemit_cond(p, cond, "cfrt_q_gate2(__q, %lld, %lld, %d, %s);",
                   qs[0], qs[1], code[kind - 19], theta);
        return;
    }
    if (kind == 30 || kind == 31) {
        if (np != 0 || nq != 3) qdie(name_tok.line, "'%s' takes 3 qubits and no parameters", name);
        qemit_cond(p, cond, "cfrt_q_gate3(__q, %lld, %lld, %lld, %d);",
                   qs[0], qs[1], qs[2], kind == 30 ? 0 : 1);
        return;
    }
}

static void qcond_stmt(QParse *p) {
    char cond[256];
    QTok id, head;
    QReg *r;
    long long val;
    qexpect(p, "(");
    id = qexpect_ident(p, "classical register");
    r = qlookup(p, &id, p->cregs, p->ncreg, id.line);
    qexpect(p, "==");
    val = qexpect_int(p, "comparison value");
    qexpect(p, ")");
    p->cond_used = 1;
    snprintf(cond, sizeof cond, "if (__qasm_val(__c_%s, %lld) == %lld) ", r->name, r->size, val);
    if (qtok(p)->kind != Q_IDENT) qdie(qtok(p)->line, "expected a gate after 'if'");
    head = *qtok(p);
    qadvance(p);
    if (qtxt(p, &head, "measure")) {
        long long q, ci;
        QReg *cr;
        q = qqubit_ref(p);
        qexpect(p, "->");
        qcreg_ref(p, &cr, &ci);
        qexpect(p, ";");
        qemit_cond(p, cond, "__c_%s[%lld] = cfrt_q_measure(__q, %lld);", cr->name, ci, q);
    } else if (qtxt(p, &head, "reset")) {
        long long q = qqubit_ref(p);
        qexpect(p, ";");
        qemit_cond(p, cond, "cfrt_q_reset(__q, %lld);", q);
    } else {
        qgate_stmt(p, head, cond);
    }
}

static void qparse_stmt(QParse *p) {
    QTok *t = qtok(p);
    if (t->kind == Q_IDENT && qtxt(p, t, "OPENQASM")) {
        qadvance(p);
        qskip_to_semi(p);
        return;
    }
    if (t->kind == Q_IDENT && qtxt(p, t, "include")) {
        qadvance(p);
        qskip_to_semi(p);
        return;
    }
    if (t->kind == Q_IDENT && (qtxt(p, t, "qreg") || qtxt(p, t, "creg"))) {
        int is_q = qtxt(p, t, "qreg");
        QTok nm;
        long long size;
        qadvance(p);
        nm = qexpect_ident(p, "register name");
        qexpect(p, "[");
        size = qexpect_int(p, "register size");
        qexpect(p, "]");
        qexpect(p, ";");
        if (size < 1) qdie(nm.line, "register '%s' must have at least 1 element",
                           p->src + nm.off);
        if (is_q) {
            QReg *r;
            if (p->nqreg >= 32) qdie(nm.line, "too many quantum registers");
            r = &p->qregs[p->nqreg++];
            qtok_str(p, &nm, r->name, sizeof r->name);
            r->size = size;
            r->base = p->total;
            p->total += size;
            if (p->total > 24) qdie(nm.line, "circuit needs more than 24 qubits");
        } else {
            QReg *r;
            if (p->ncreg >= 32) qdie(nm.line, "too many classical registers");
            if (size > 64) qdie(nm.line, "classical register '%s' is limited to 64 bits",
                                p->src + nm.off);
            r = &p->cregs[p->ncreg++];
            qtok_str(p, &nm, r->name, sizeof r->name);
            r->size = size;
            r->base = 0;
        }
        return;
    }
    if (t->kind == Q_IDENT && (qtxt(p, t, "gate") || qtxt(p, t, "opaque"))) {
        qdie(t->line, "custom gate definitions are not supported by the qasm frontend");
    }
    if (t->kind == Q_IDENT && qtxt(p, t, "barrier")) {
        qadvance(p);
        qskip_to_semi(p);
        return;
    }
    if (t->kind == Q_IDENT && qtxt(p, t, "if")) {
        qadvance(p);
        qcond_stmt(p);
        return;
    }
    if (t->kind == Q_IDENT && qtxt(p, t, "measure")) {
        long long q, ci;
        QReg *cr;
        qadvance(p);
        q = qqubit_ref(p);
        qexpect(p, "->");
        qcreg_ref(p, &cr, &ci);
        qexpect(p, ";");
        qemit_cond(p, NULL, "__c_%s[%lld] = cfrt_q_measure(__q, %lld);", cr->name, ci, q);
        return;
    }
    if (t->kind == Q_IDENT && qtxt(p, t, "reset")) {
        long long q;
        qadvance(p);
        q = qqubit_ref(p);
        qexpect(p, ";");
        qemit_cond(p, NULL, "cfrt_q_reset(__q, %lld);", q);
        return;
    }
    if (t->kind == Q_IDENT) {
        QTok g = *t;
        qadvance(p);
        qgate_stmt(p, g, NULL);
        return;
    }
    qdie(t->line, "unexpected token");
}

void qasm_compile_pipeline(const char *source, const char *path) {
    QParse p;
    char *gen = NULL;
    int i;
    (void)path;
    memset(&p, 0, sizeof p);
    p.src = source;
    qlex(&p);
    while (qtok(&p)->kind != Q_EOF) qparse_stmt(&p);
    if (p.total < 1) qdie(1, "program declares no qubits");

    /* Build the C program around the emitted statements. */
    {
        char *body = p.out;
        size_t blen = p.olen;
        p.out = NULL; p.olen = 0; p.ocap = 0;
        qout(&p, "/* generated by the cfabric qasm frontend */\n");
        qout(&p, "#include <stdio.h>\n");
        if (p.cond_used) {
            qout(&p, "static long long __qasm_val(const long long *r, long long n) {\n");
            qout(&p, "    long long v = 0, i;\n");
            qout(&p, "    for (i = 0; i < n; i++) if (r[i] & 1) v |= 1LL << i;\n");
            qout(&p, "    return v;\n");
            qout(&p, "}\n");
        }
        qout(&p, "int main(void) {\n");
        qout(&p, "    void *__q = cfrt_q_alloc(%lld);\n", p.total);
        for (i = 0; i < p.ncreg; i++)
            qout(&p, "    long long __c_%s[%lld];\n", p.cregs[i].name, p.cregs[i].size);
        for (i = 0; i < p.ncreg; i++)
            qout(&p, "    { long long __i; for (__i = 0; __i < %lld; __i++) __c_%s[__i] = 0; }\n",
                 p.cregs[i].size, p.cregs[i].name);
        if (blen) qout(&p, "%s", body);
        for (i = 0; i < p.ncreg; i++) {
            qout(&p, "    printf(\"%s=\");\n", p.cregs[i].name);
            qout(&p, "    { long long __i; for (__i = %lld - 1; __i >= 0; __i--) "
                     "printf(\"%%d\", (int)(__c_%s[__i] & 1)); }\n",
                 p.cregs[i].size, p.cregs[i].name);
            qout(&p, "    printf(\"\\n\");\n");
        }
        /* Debug hook for the oracle tests: dump the final state as
         * "state <index> <re> <im>" lines before measurement collapses it. */
        if (getenv("CF_QASM_STATE")) {
            qout(&p, "    { long long __i; for (__i = 0; __i < (1LL << %lld); __i++) "
                     "printf(\"state %%lld %%.9f %%.9f\\n\", __i, "
                     "cfrt_q_re(__q, __i), cfrt_q_im(__q, __i)); }\n", p.total);
        }
        qout(&p, "    cfrt_q_free(__q);\n");
        qout(&p, "    return 0;\n");
        qout(&p, "}\n");
        gen = p.out;
        free(body);
    }
    free(p.t);
    cf_frontend_compile(CF_LANG_C, gen, path);
    free(gen);
}

#endif
