#include "micro_common.h"
#include "policy.h"
#include "cfabric_ir.h"

#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* DYNAMO II/III (.dyn, .dynamo) -> C99 translator.
 *
 * The DYNAMO deck is a declarative list of equations over a state of named
 * quantities.  Each RUN materializes one simulation from the equations that
 * are current at that point; EDIT re-opens an earlier RUN's model so later
 * cards replace or extend it (World3 is a deck of ~30 such runs).
 *
 * We lower every RUN to its own C function with one double per quantity plus
 * a shadow array for the previous time step (J).  Equations are ordered by a
 * dependency walk so auxiliaries and rates are evaluated before their users;
 * levels are integrated Euler-style after the rates of the epoch, exactly like
 * the classic interpreter. */

enum { DX_MAX_VARS = 2048, DX_MAX_JOBS = 64, DX_MAX_JOB_VARS = 256,
       DX_MAX_LISTS = 64, DX_MAX_EQNS = 16384, DX_MAX_TABLES = 512,
       DX_MAX_VALUES = 4096, DX_MAX_NAME = 64, DX_MAX_RUNS = 256,
       DX_MAX_STACK = 128, DX_MAX_ARGS = 16, DX_MAX_STATE = 8 };

/* ------------------------------------------------------------------ */
/* small helpers                                                       */
/* ------------------------------------------------------------------ */

static void *dx_mem(size_t n) {
    void *p = calloc(1, n);
    if (!p) cf_die(0, "dynamo: out of memory");
    return p;
}

static char *dx_dup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = (char *)dx_mem(n);
    memcpy(p, s, n);
    return p;
}

static char *dx_ndup(const char *s, size_t n) {
    char *p = (char *)dx_mem(n + 1);
    memcpy(p, s, n);
    p[n] = 0;
    return p;
}

static char *dx_trim(char *s) {
    char *e;
    while (*s == ' ' || *s == '\t' || *s == '\r') s++;
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) *--e = 0;
    return s;
}

static int dx_ieq(const char *a, const char *b) { return strcmp(a, b) == 0; }

/* strip every whitespace character (DYNAMO cards carry no blanks inside an
 * equation; the classic interpreter removes them in non-strict mode). */
static char *dx_squeeze(const char *s) {
    char *p = (char *)dx_mem(strlen(s) + 1);
    size_t n = 0;
    for (; *s; s++)
        if (!isspace((unsigned char)*s)) p[n++] = *s;
    p[n] = 0;
    return p;
}

/* ------------------------------------------------------------------ */
/* expression AST                                                      */
/* ------------------------------------------------------------------ */

typedef enum { DX_NUM, DX_VAR, DX_BIN, DX_NEG, DX_CALL } DxKind;

typedef struct Dx Dx;
struct Dx {
    DxKind kind;
    double num;
    char name[DX_MAX_NAME];
    char stage;              /* 0 none, 'J' old level, 'K' new level,
                                'R' old rate (.JK), 'N' new rate (.KL) */
    char op;
    Dx *a, *b;
    Dx *args[DX_MAX_ARGS];
    int nargs;
    int state_id;            /* per-run id for stateful functions */
    int state_declared;
};

static Dx *dx_node(DxKind k) {
    Dx *e = (Dx *)dx_mem(sizeof *e);
    e->kind = k;
    return e;
}

static Dx *dx_num(double v) { Dx *e = dx_node(DX_NUM); e->num = v; return e; }

static Dx *dx_var(const char *n, char stage) {
    Dx *e = dx_node(DX_VAR);
    snprintf(e->name, sizeof e->name, "%s", n);
    e->stage = stage;
    return e;
}

static Dx *dx_bin(char op, Dx *a, Dx *b) {
    Dx *e = dx_node(DX_BIN);
    e->op = op; e->a = a; e->b = b;
    return e;
}

static Dx *dx_neg(Dx *a) { Dx *e = dx_node(DX_NEG); e->a = a; return e; }

static Dx *dx_call(const char *n, Dx **args, int nargs) {
    Dx *e = dx_node(DX_CALL);
    int i;
    snprintf(e->name, sizeof e->name, "%s", n);
    e->nargs = nargs < DX_MAX_ARGS ? nargs : DX_MAX_ARGS;
    for (i = 0; i < e->nargs; i++) e->args[i] = args[i];
    return e;
}

static Dx *dx_clone(const Dx *e) {
    Dx *c;
    int i;
    if (!e) return NULL;
    c = dx_node(e->kind);
    c->num = e->num;
    memcpy(c->name, e->name, sizeof c->name);
    c->stage = e->stage;
    c->op = e->op;
    c->nargs = e->nargs;
    c->a = dx_clone(e->a);
    c->b = dx_clone(e->b);
    for (i = 0; i < e->nargs; i++) c->args[i] = dx_clone(e->args[i]);
    return c;
}

static void dx_expr_free(Dx *e) {
    int i;
    if (!e) return;
    dx_expr_free(e->a);
    dx_expr_free(e->b);
    for (i = 0; i < e->nargs; i++) dx_expr_free(e->args[i]);
    free(e);
}

static int dx_is_table_fn(const char *n) {
    return dx_ieq(n, "TABLE") || dx_ieq(n, "TABHL") ||
           dx_ieq(n, "TABXT") || dx_ieq(n, "TABPL");
}

/* ------------------------------------------------------------------ */
/* expression parser                                                   */
/* ------------------------------------------------------------------ */

typedef struct { const char *p; int line; } DxParser;

static void dx_pskip(DxParser *p) { while (*p->p == ' ' || *p->p == '\t') p->p++; }
static int dx_ppeek(DxParser *p) { dx_pskip(p); return (unsigned char)*p->p; }
static void dx_pexpect(DxParser *p, char c) {
    dx_pskip(p);
    if (*p->p != c) cf_die(p->line, "dynamo: expected '%c' in expression", c);
    p->p++;
}

static Dx *dx_parse_expr(DxParser *p);

static Dx *dx_parse_primary(DxParser *p) {
    int c = dx_ppeek(p);
    if (isdigit(c) || c == '.') {
        char *end = NULL;
        double d = strtod(p->p, &end);
        if (end == p->p) cf_die(p->line, "dynamo: invalid number");
        p->p = end;
        return dx_num(d);
    }
    if (isalpha(c) || c == '_') {
        char name[DX_MAX_NAME];
        size_t n = 0;
        char stage = 0;
        while (isalnum((unsigned char)*p->p) || *p->p == '_' || *p->p == '$') {
            if (n + 1 < sizeof name) name[n++] = *p->p;
            p->p++;
        }
        name[n] = 0;
        if (*p->p == '.') {
            char idx[8];
            size_t k = 0;
            p->p++;
            while (isalpha((unsigned char)*p->p)) {
                if (k + 1 < sizeof idx) idx[k++] = *p->p;
                p->p++;
            }
            idx[k] = 0;
            if (dx_ieq(idx, "J")) stage = 'J';
            else if (dx_ieq(idx, "K")) stage = 'K';
            else if (dx_ieq(idx, "JK")) stage = 'R';
            else if (dx_ieq(idx, "KL")) stage = 'N';
            else cf_die(p->line, "dynamo: invalid time subscript '.%s'", idx);
        }
        if (*p->p == '(') {
            Dx *args[DX_MAX_ARGS];
            int nargs = 0;
            p->p++;
            if (dx_ppeek(p) != ')') {
                for (;;) {
                    if (nargs >= DX_MAX_ARGS) cf_die(p->line, "dynamo: too many arguments");
                    args[nargs++] = dx_parse_expr(p);
                    if (dx_ppeek(p) == ',') { p->p++; continue; }
                    break;
                }
            }
            dx_pexpect(p, ')');
            return dx_call(name, args, nargs);
        }
        return dx_var(name, stage);
    }
    if (c == '(') {
        Dx *e;
        p->p++;
        e = dx_parse_expr(p);
        dx_pexpect(p, ')');
        return e;
    }
    cf_die(p->line, "dynamo: unexpected '%c' in expression", c);
    return NULL;
}

static int dx_starts_primary(int c) {
    return isalnum(c) || c == '_' || c == '(' || c == '.' || c == '$';
}

static Dx *dx_parse_power(DxParser *p) {
    Dx *left = dx_parse_primary(p);
    if (dx_ppeek(p) == '^') {
        Dx *right;
        p->p++;
        right = dx_parse_primary(p);
        return dx_bin('^', left, right);
    }
    return left;
}

static Dx *dx_parse_unary(DxParser *p) {
    if (dx_ppeek(p) == '-') { p->p++; return dx_neg(dx_parse_unary(p)); }
    if (dx_ppeek(p) == '+') { p->p++; return dx_parse_unary(p); }
    return dx_parse_power(p);
}

static Dx *dx_parse_term(DxParser *p) {
    Dx *left = dx_parse_unary(p);
    for (;;) {
        int c = dx_ppeek(p);
        if (c == '*') { p->p++; left = dx_bin('*', left, dx_parse_unary(p)); }
        else if (c == '/') { p->p++; left = dx_bin('/', left, dx_parse_unary(p)); }
        else if (dx_starts_primary(c)) { left = dx_bin('*', left, dx_parse_unary(p)); }
        else break;
    }
    return left;
}

static Dx *dx_parse_expr(DxParser *p) {
    Dx *left = dx_parse_term(p);
    for (;;) {
        int c = dx_ppeek(p);
        if (c == '+') { p->p++; left = dx_bin('+', left, dx_parse_term(p)); }
        else if (c == '-') { p->p++; left = dx_bin('-', left, dx_parse_term(p)); }
        else break;
    }
    return left;
}

static Dx *dx_parse_full(const char *text, int line) {
    DxParser p;
    Dx *e;
    p.p = text;
    p.line = line;
    e = dx_parse_expr(&p);
    dx_pskip(&p);
    if (*p.p) cf_die(line, "dynamo: trailing text in expression: '%s'", p.p);
    return e;
}

/* ------------------------------------------------------------------ */
/* tables, equations and models                                        */
/* ------------------------------------------------------------------ */

typedef struct {
    char name[DX_MAX_NAME];
    double *vals;
    int n;
} DxTable;

typedef struct {
    char target[DX_MAX_NAME];
    char mode;              /* C N A R L S */
    char stage;             /* target subscript */
    int sector;
    Dx *rhs;
    char *src;
    int line;
} DxEqn;

typedef struct {
    DxEqn *eqns;
    int neqns, eqcap;
    DxTable *tables;
    int ntables, tcap;
    char *plots[DX_MAX_LISTS];
    int nplots;
    char *prints[DX_MAX_LISTS];
    int nprints;
} DxModel;

static DxModel g_cur;
static DxModel g_stack[DX_MAX_STACK];
static char g_stack_name[DX_MAX_STACK][128];
static int g_nstack;
static DxModel g_runs[DX_MAX_RUNS];
static char g_run_name[DX_MAX_RUNS][128];
static int g_nruns;
static int g_edit;
static char g_title[256];
static char g_source_dir[1024];
static char g_select_buf[128];
const char *cf_dynamo_select = NULL;
const char *cf_dynamo_graph = NULL;
const char *cf_dynamo_sector = NULL;

/* Current NOTE "sector" heading, used to colour the dependency graph. */
static char g_sector_name[16][64];
static int g_nsectors;
static int g_sector;

static void dx_model_init(DxModel *m) { memset(m, 0, sizeof *m); }

static void dx_model_free(DxModel *m) {
    int i;
    for (i = 0; i < m->neqns; i++) {
        dx_expr_free(m->eqns[i].rhs);
        free(m->eqns[i].src);
    }
    free(m->eqns);
    for (i = 0; i < m->ntables; i++) free(m->tables[i].vals);
    free(m->tables);
    for (i = 0; i < m->nplots; i++) free(m->plots[i]);
    for (i = 0; i < m->nprints; i++) free(m->prints[i]);
    memset(m, 0, sizeof *m);
}

static DxModel dx_model_clone(const DxModel *m) {
    DxModel c;
    int i;
    dx_model_init(&c);
    for (i = 0; i < m->neqns; i++) {
        DxEqn e = m->eqns[i];
        e.rhs = dx_clone(m->eqns[i].rhs);
        e.src = dx_dup(m->eqns[i].src ? m->eqns[i].src : "");
        if (c.neqns == c.eqcap) {
            c.eqcap = c.eqcap ? c.eqcap * 2 : 64;
            c.eqns = (DxEqn *)realloc(c.eqns, (size_t)c.eqcap * sizeof *c.eqns);
            if (!c.eqns) cf_die(0, "dynamo: out of memory");
        }
        c.eqns[c.neqns++] = e;
    }
    for (i = 0; i < m->ntables; i++) {
        DxTable t = m->tables[i];
        t.vals = (double *)dx_mem((size_t)t.n * sizeof(double));
        memcpy(t.vals, m->tables[i].vals, (size_t)t.n * sizeof(double));
        if (c.ntables == c.tcap) {
            c.tcap = c.tcap ? c.tcap * 2 : 32;
            c.tables = (DxTable *)realloc(c.tables, (size_t)c.tcap * sizeof *c.tables);
            if (!c.tables) cf_die(0, "dynamo: out of memory");
        }
        c.tables[c.ntables++] = t;
    }
    for (i = 0; i < m->nplots; i++) c.plots[c.nplots++] = dx_dup(m->plots[i]);
    for (i = 0; i < m->nprints; i++) c.prints[c.nprints++] = dx_dup(m->prints[i]);
    return c;
}

static int dx_eqn_index(const DxModel *m, const char *name, char mode) {
    int i;
    for (i = 0; i < m->neqns; i++)
        if (dx_ieq(m->eqns[i].target, name) && m->eqns[i].mode == mode) return i;
    return -1;
}

static int dx_has_target(const DxModel *m, const char *name) {
    int i;
    for (i = 0; i < m->neqns; i++)
        if (dx_ieq(m->eqns[i].target, name)) return 1;
    return 0;
}

static void dx_add_eqn(DxModel *m, DxEqn e) {
    int i = dx_eqn_index(m, e.target, e.mode);
    if (i >= 0) {
        if (!g_edit)
            cf_die(e.line, "dynamo: equation for '%s' defined twice (EDIT replaces)", e.target);
        dx_expr_free(m->eqns[i].rhs);
        free(m->eqns[i].src);
        m->eqns[i] = e;
        return;
    }
    if (m->neqns == m->eqcap) {
        m->eqcap = m->eqcap ? m->eqcap * 2 : 64;
        m->eqns = (DxEqn *)realloc(m->eqns, (size_t)m->eqcap * sizeof *m->eqns);
        if (!m->eqns) cf_die(0, "dynamo: out of memory");
    }
    m->eqns[m->neqns++] = e;
}

static void dx_set_table(DxModel *m, const char *name, double *vals, int n) {
    int i;
    for (i = 0; i < m->ntables; i++) {
        if (dx_ieq(m->tables[i].name, name)) {
            free(m->tables[i].vals);
            m->tables[i].vals = vals;
            m->tables[i].n = n;
            return;
        }
    }
    if (m->ntables == m->tcap) {
        m->tcap = m->tcap ? m->tcap * 2 : 16;
        m->tables = (DxTable *)realloc(m->tables, (size_t)m->tcap * sizeof *m->tables);
        if (!m->tables) cf_die(0, "dynamo: out of memory");
    }
    snprintf(m->tables[m->ntables].name, DX_MAX_NAME, "%s", name);
    m->tables[m->ntables].vals = vals;
    m->tables[m->ntables].n = n;
    m->ntables++;
}

static void dx_add_list(char **list, int *n, const char *s) {
    if (*n >= DX_MAX_LISTS) cf_die(0, "dynamo: too many output statements");
    list[(*n)++] = dx_dup(s);
}

/* ------------------------------------------------------------------ */
/* statement handling                                                  */
/* ------------------------------------------------------------------ */

static void dx_target(const char *text, char *name, size_t cap, char *stage) {
    const char *dot = strchr(text, '.');
    size_t n = dot ? (size_t)(dot - text) : strlen(text);
    if (n >= cap) n = cap - 1;
    memcpy(name, text, n);
    name[n] = 0;
    *stage = 0;
    if (dot) {
        const char *s = dot + 1;
        if (dx_ieq(s, "J")) *stage = 'J';
        else if (dx_ieq(s, "K")) *stage = 'K';
        else if (dx_ieq(s, "JK")) *stage = 'R';
        else if (dx_ieq(s, "KL")) *stage = 'N';
        else cf_die(0, "dynamo: invalid subscript '.%s'", s);
    }
}

static void dx_add_single_eqn(char mode, const char *stmt, int line) {
    const char *eq = strchr(stmt, '=');
    char *lhs, *rhs, *lhs_sq, *rhs_sq;
    DxEqn e;
    if (!eq) cf_die(line, "dynamo: equation without '=': %s", stmt);
    lhs = dx_ndup(stmt, (size_t)(eq - stmt));
    rhs = dx_dup(eq + 1);
    lhs_sq = dx_squeeze(lhs);
    rhs_sq = dx_squeeze(rhs);
    if (!*lhs_sq || !*rhs_sq) cf_die(line, "dynamo: malformed equation: %s", stmt);
    memset(&e, 0, sizeof e);
    dx_target(lhs_sq, e.target, sizeof e.target, &e.stage);
    e.mode = mode;
    e.sector = g_sector;
    e.rhs = dx_parse_full(rhs_sq, line);
    e.src = dx_dup(stmt);
    e.line = line;
    dx_add_eqn(&g_cur, e);
    free(lhs);
    free(rhs);
    free(lhs_sq);
    free(rhs_sq);
}

static void dx_add_eqn_stmt(char mode, const char *stmt, int line) {
    const char *eq;
    /* Constants may pack several assignments: C A=1/B=2 or C A=1,B=2. */
    if (mode == 'C') {
        int neq = 0;
        for (eq = stmt; *eq; eq++)
            if (*eq == '=') neq++;
        if (neq > 1) {
            const char *start = stmt;
            int depth = 0;
            const char *p;
            for (p = stmt; ; p++) {
                int split = 0;
                if (*p == '(') depth++;
                else if (*p == ')') depth--;
                else if (depth == 0 && (*p == '/' || *p == ',')) split = 1;
                else if (*p == 0) split = 1;
                if (split) {
                    char *piece = dx_ndup(start, (size_t)(p - start));
                    dx_add_single_eqn(mode, piece, line);
                    free(piece);
                    if (!*p) break;
                    start = p + 1;
                }
            }
            return;
        }
    }
    dx_add_single_eqn(mode, stmt, line);
}

static void dx_add_table(const char *stmt, int line) {
    char *s = dx_squeeze(stmt);
    char *eq = strchr(s, '=');
    char *p;
    double vals[DX_MAX_VALUES];
    int n = 0;
    if (!eq) cf_die(line, "dynamo: malformed table card");
    *eq = 0;
    p = eq + 1;
    while (*p) {
        char *end = NULL;
        double d = strtod(p, &end);
        if (end == p) cf_die(line, "dynamo: invalid table value: %s", p);
        if (n >= DX_MAX_VALUES) cf_die(line, "dynamo: table too large");
        vals[n++] = d;
        p = end;
        if (*p == '/') p++;
    }
    if (n < 2) cf_die(line, "dynamo: table '%s' needs at least two values", s);
    {
        double *copy = (double *)dx_mem((size_t)n * sizeof(double));
        memcpy(copy, vals, (size_t)n * sizeof(double));
        dx_set_table(&g_cur, s, copy, n);
    }
    free(s);
}

static void dx_spec(const char *stmt, int line) {
    char *s = dx_dup(stmt);
    char *start = s;
    char *p;
    int depth = 0;
    for (p = s; ; p++) {
        int split = 0;
        if (*p == '(') depth++;
        else if (*p == ')') depth--;
        else if (depth == 0 && *p == '/') split = 1;
        else if (*p == 0) split = 1;
        if (split) {
            char *piece = dx_ndup(start, (size_t)(p - start));
            char *t = dx_trim(piece);
            if (*t) dx_add_single_eqn('C', t, line);
            free(piece);
            if (!*p) break;
            start = p + 1;
        }
    }
    free(s);
}

static void dx_do_run(const char *name, int line) {
    (void)line;
    if (g_nruns >= DX_MAX_RUNS) cf_die(line, "dynamo: too many runs");
    g_runs[g_nruns] = dx_model_clone(&g_cur);
    snprintf(g_run_name[g_nruns], sizeof g_run_name[g_nruns], "%s", name);
    g_nruns++;
    if (g_nstack >= DX_MAX_STACK) cf_die(line, "dynamo: model stack overflow");
    g_stack[g_nstack] = dx_model_clone(&g_cur);
    snprintf(g_stack_name[g_nstack], sizeof g_stack_name[g_nstack], "%s", name);
    g_nstack++;
    /* a RUN consumes the current equation list, like the classic EDIT model */
    dx_model_free(&g_cur);
    dx_model_init(&g_cur);
    g_edit = 0;
}

static void dx_do_edit(const char *name, int line) {
    int i;
    for (i = 0; i < g_nstack; i++)
        if (dx_ieq(g_stack_name[i], name)) break;
    if (i == g_nstack) cf_die(line, "dynamo: EDIT of unknown model '%s'", name);
    dx_model_free(&g_cur);
    g_cur = dx_model_clone(&g_stack[i]);
    /* The classic interpreter resets printer and plotter on EDIT: the next
     * PRINT/PLOT cards define fresh jobs instead of appending to the old. */
    for (i = 0; i < g_cur.nprints; i++) free(g_cur.prints[i]);
    g_cur.nprints = 0;
    for (i = 0; i < g_cur.nplots; i++) free(g_cur.plots[i]);
    g_cur.nplots = 0;
    g_edit = 1;
}

static void dx_process_stmt(const char *line, int lineno) {
    char mode[16];
    const char *p = line;
    const char *m;
    size_t n;
    char *rest0;
    char *rest;

    while (*p == ' ' || *p == '\t') p++;
    m = p;
    while (*p && *p != ' ' && *p != '\t') p++;
    n = (size_t)(p - m);
    if (n >= sizeof mode) n = sizeof mode - 1;
    memcpy(mode, m, n);
    mode[n] = 0;
    while (*p == ' ' || *p == '\t') p++;
    rest0 = dx_dup(p);
    rest = dx_trim(rest0);

    if (!mode[0]) { free(rest0); return; }
    if (dx_ieq(mode, "*")) {
        snprintf(g_title, sizeof g_title, "%s", rest);
    } else if (dx_ieq(mode, "NOTE")) {
        if (strstr(rest, "SECTOR")) {
            int k;
            for (k = 0; k < g_nsectors; k++)
                if (dx_ieq(g_sector_name[k], rest)) break;
            if (k == g_nsectors && g_nsectors < 16) {
                snprintf(g_sector_name[g_nsectors], 64, "%s", rest);
                g_nsectors++;
            }
            g_sector = k;
        }
    } else if (dx_ieq(mode, "SPEC")) {
        dx_spec(rest, lineno);
    } else if (dx_ieq(mode, "PLOT") || dx_ieq(mode, "P")) {
        dx_add_list(g_cur.plots, &g_cur.nplots, rest);
    } else if (dx_ieq(mode, "PRINT")) {
        dx_add_list(g_cur.prints, &g_cur.nprints, rest);
    } else if (dx_ieq(mode, "RUN")) {
        dx_do_run(rest, lineno);
    } else if (dx_ieq(mode, "EDIT")) {
        dx_do_edit(rest, lineno);
    } else if (dx_ieq(mode, "SELECT")) {
        if (!cf_dynamo_select) {
            snprintf(g_select_buf, sizeof g_select_buf, "%s", rest);
            cf_dynamo_select = g_select_buf;
        }
    } else if (dx_ieq(mode, "INCLUDE")) {
        extern void dx_include_file(const char *name, int line);
        dx_include_file(rest, lineno);
    } else if (mode[1] == 0 && strchr("CNARLST", mode[0]) && mode[0]) {
        char *stmt = dx_dup(rest);
        char *sp = strchr(stmt, ' ');
        if (sp) *sp = 0;
        if (mode[0] == 'T') dx_add_table(stmt, lineno);
        else dx_add_eqn_stmt(mode[0], stmt, lineno);
        free(stmt);
    } else if (dx_ieq(mode, "SAVE") || dx_ieq(mode, "E") || dx_ieq(mode, "B")) {
        /* accepted and ignored */
    } else {
        cf_die(lineno, "dynamo: unknown card type '%s'", mode);
    }
    free(rest0);
}

/* ------------------------------------------------------------------ */
/* code generation: variable map                                       */
/* ------------------------------------------------------------------ */

typedef struct { char name[DX_MAX_NAME]; int idx; } DxVar;

typedef struct {
    const DxModel *m;
    DxVar vars[DX_MAX_VARS];
    int nvars;
    int next_state;
    int runno;
    int init_phase;
    int lazy_id[DX_MAX_EQNS];   /* equation -> lazy id + 1 (0 = not lazy) */
    int nlazy;
} DxGen;

static int dx_var_lookup(DxGen *g, const char *name) {
    int i;
    for (i = 0; i < g->nvars; i++)
        if (dx_ieq(g->vars[i].name, name)) return g->vars[i].idx;
    return -1;
}

static int dx_var_add(DxGen *g, const char *name) {
    int i = dx_var_lookup(g, name);
    if (i >= 0) return i;
    if (g->nvars >= DX_MAX_VARS) cf_die(0, "dynamo: too many variables");
    snprintf(g->vars[g->nvars].name, DX_MAX_NAME, "%s", name);
    g->vars[g->nvars].idx = g->nvars;
    return g->nvars++;
}

/* Is there a constant or initial-value card for this quantity? Those run
 * eagerly before the lazy initialization of auxiliaries and rates. */
static int dx_cn_target(DxGen *g, const char *name) {
    int i;
    for (i = 0; i < g->m->neqns; i++) {
        const DxEqn *e = &g->m->eqns[i];
        if ((e->mode == 'C' || e->mode == 'N') && dx_ieq(e->target, name)) return 1;
    }
    return 0;
}

/* Lazy id of the auxiliary/rate/supplementary equation for a quantity. */
static int dx_lazy_by_name(DxGen *g, const char *name) {
    int i;
    for (i = 0; i < g->m->neqns; i++) {
        const DxEqn *e = &g->m->eqns[i];
        if (g->lazy_id[i] && dx_ieq(e->target, name)) return g->lazy_id[i] - 1;
    }
    return -1;
}

typedef void (*DxRefFn)(void *ctx, const char *name, char stage);

static void dx_walk(const Dx *e, DxRefFn fn, void *ctx) {
    int i;
    if (!e) return;
    switch (e->kind) {
    case DX_VAR: fn(ctx, e->name, e->stage); break;
    case DX_BIN: dx_walk(e->a, fn, ctx); dx_walk(e->b, fn, ctx); break;
    case DX_NEG: dx_walk(e->a, fn, ctx); break;
    case DX_CALL: {
        int start = dx_is_table_fn(e->name) ? 1 : 0;
        for (i = start; i < e->nargs; i++) dx_walk(e->args[i], fn, ctx);
        break;
    }
    default: break;
    }
}

static void dx_collect_var(void *ctx, const char *name, char stage) {
    (void)stage;
    dx_var_add((DxGen *)ctx, name);
}

/* ------------------------------------------------------------------ */
/* code generation: dependency ordering                                */
/* ------------------------------------------------------------------ */

/* Which references impose an evaluation order? New-time references do;
 * old-time ones do not, because they read the previous state - except the
 * input of DELAY1/DELAY3, which the classic interpreter enforces. SMOOTH
 * inputs and table-name arguments never do. */
static void dx_dep_names(const Dx *e, void (*fn)(void *, const char *), void *ctx, int old_deps) {
    int i;
    if (!e) return;
    switch (e->kind) {
    case DX_VAR:
        if (old_deps || (e->stage != 'J' && e->stage != 'R')) fn(ctx, e->name);
        break;
    case DX_BIN:
        dx_dep_names(e->a, fn, ctx, old_deps);
        dx_dep_names(e->b, fn, ctx, old_deps);
        break;
    case DX_NEG:
        dx_dep_names(e->a, fn, ctx, old_deps);
        break;
    case DX_CALL: {
        int start = dx_is_table_fn(e->name) ? 1 : 0;
        if (dx_ieq(e->name, "SMOOTH")) start = 1;
        for (i = start; i < e->nargs; i++) {
            int force = (dx_ieq(e->name, "DELAY1") || dx_ieq(e->name, "DELAY3")) && i == 0;
            dx_dep_names(e->args[i], fn, ctx, old_deps || force);
        }
        break;
    }
    default: break;
    }
}

typedef struct {
    DxGen *g;
    const char *modes;
    int old_deps;
    int *entry;              /* entry position -> equation index */
    int nentry;
    unsigned char *adj;      /* nentry x nentry: adj[user * n + dependency] */
    int *indeg;
    int cur;
} DxSort;

static void dx_sort_name(void *ctx, const char *name) {
    DxSort *s = (DxSort *)ctx;
    int i;
    for (i = 0; i < s->nentry; i++) {
        size_t at;
        if (i == s->cur) continue;
        if (!dx_ieq(s->g->m->eqns[s->entry[i]].target, name)) continue;
        at = (size_t)s->cur * s->nentry + i;
        if (s->adj[at]) break;
        s->adj[at] = 1;
        s->indeg[s->cur]++;
        break;
    }
}

/* Kahn topological sort over the selected equations. Levels can be included
 * as placeholders so the queue order matches the classic interpreter, and
 * supplementary equations are emitted last (they are not depended on). */
static void dx_order_eqns(DxGen *g, const char *modes, int *order, int *norder,
                          int old_deps, int with_levels) {
    DxSort s;
    int i, k, n, qh = 0, qt = 0, ndone = 0;
    int *queue, *done;
    memset(&s, 0, sizeof s);
    s.g = g;
    s.modes = modes;
    s.old_deps = old_deps;
    s.entry = (int *)dx_mem((size_t)(g->m->neqns + 1) * sizeof(int));
    for (i = 0; i < g->m->neqns; i++) {
        char md = g->m->eqns[i].mode;
        if (md == 'S') continue;
        if (strchr(modes, md) || (with_levels && md == 'L')) s.entry[s.nentry++] = i;
    }
    n = s.nentry;
    s.adj = (unsigned char *)dx_mem((size_t)n * (size_t)n + 1);
    s.indeg = (int *)dx_mem((size_t)(n + 1) * sizeof(int));
    for (k = 0; k < n; k++) {
        s.cur = k;
        dx_dep_names(g->m->eqns[s.entry[k]].rhs, dx_sort_name, &s, old_deps);
    }
    queue = (int *)dx_mem((size_t)(n + 1) * sizeof(int));
    done = (int *)dx_mem((size_t)(n + 1) * sizeof(int));
    for (k = 0; k < n; k++) if (!s.indeg[k]) queue[qt++] = k;
    while (qh < qt) {
        int u = queue[qh++];
        done[ndone++] = u;
        for (k = 0; k < n; k++) {
            size_t at = (size_t)k * n + u;
            if (!s.adj[at]) continue;
            s.adj[at] = 0;
            if (--s.indeg[k] == 0) queue[qt++] = k;
        }
    }
    /* feedback that could not be ordered: keep the remaining entries in deck order */
    for (k = 0; k < n; k++) {
        int seen = 0, j;
        for (j = 0; j < ndone; j++) if (done[j] == k) { seen = 1; break; }
        if (!seen) done[ndone++] = k;
    }
    *norder = 0;
    for (k = 0; k < ndone; k++) {
        char md = g->m->eqns[s.entry[done[k]]].mode;
        if (md != 'S' && strchr(modes, md)) order[(*norder)++] = s.entry[done[k]];
    }
    if (strchr(modes, 'S'))
        for (i = 0; i < g->m->neqns; i++)
            if (g->m->eqns[i].mode == 'S') order[(*norder)++] = i;
    free(queue);
    free(done);
    free(s.indeg);
    free(s.adj);
    free(s.entry);
}

/* ------------------------------------------------------------------ */
/* code generation: expressions                                       */
/* ------------------------------------------------------------------ */

static void dx_tpl(MicroBuf *b, int id, int dt, int runno, const char *tpl) {
    const char *p;
    for (p = tpl; *p; p++) {
        if (*p == '#') mb_printf(b, "%d", id);
        else if (*p == '@') mb_printf(b, "%d", dt);
        else if (*p == '~') mb_printf(b, "%d", runno);
        else mb_putc(b, *p);
    }
}

static int dx_stateful_fn(const char *n) {
    return dx_ieq(n, "SMOOTH") || dx_ieq(n, "DLINF3") ||
           dx_ieq(n, "DELAY1") || dx_ieq(n, "DELAY3");
}

/* Assign a stable state id to every stateful call site before emitting, so
 * all state variables can be declared once at file scope. */
static void dx_assign_state_ids(DxGen *g, Dx *e) {
    int i;
    if (!e) return;
    if (e->kind == DX_CALL && dx_stateful_fn(e->name) && !e->state_id)
        e->state_id = ++g->next_state;
    dx_assign_state_ids(g, e->a);
    dx_assign_state_ids(g, e->b);
    for (i = 0; i < e->nargs; i++) dx_assign_state_ids(g, e->args[i]);
}

static void dx_gen_expr(DxGen *g, Dx *e, MicroBuf *pre, MicroBuf *out);

static void dx_gen_call(DxGen *g, Dx *e, MicroBuf *pre, MicroBuf *out) {
    const char *fn = e->name;
    MicroBuf a, b, c, d;
    int i;

    if (dx_ieq(fn, "SQRT") || dx_ieq(fn, "SIN") || dx_ieq(fn, "COS") ||
        dx_ieq(fn, "EXP") || dx_ieq(fn, "LOG") || dx_ieq(fn, "LOGN") ||
        dx_ieq(fn, "LOG10") || dx_ieq(fn, "ABS")) {
        const char *cfn = dx_ieq(fn, "SQRT") ? "sqrt" : dx_ieq(fn, "SIN") ? "sin" :
                          dx_ieq(fn, "COS") ? "cos" : dx_ieq(fn, "EXP") ? "exp" :
                          dx_ieq(fn, "LOG10") ? "log10" : dx_ieq(fn, "ABS") ? "fabs" : "log";
        mb_init(&a);
        if (e->nargs != 1) cf_die(0, "dynamo: %s expects one argument", fn);
        dx_gen_expr(g, e->args[0], pre, &a);
        mb_printf(out, "%s(%s)", cfn, a.data);
        mb_free(&a);
        return;
    }
    if (dx_ieq(fn, "MAX") || dx_ieq(fn, "MIN")) {
        mb_init(&a); mb_init(&b);
        dx_gen_expr(g, e->args[0], pre, &a);
        dx_gen_expr(g, e->args[1], pre, &b);
        mb_printf(out, "dyn_%s(%s, %s)", dx_ieq(fn, "MAX") ? "max" : "min", a.data, b.data);
        mb_free(&a); mb_free(&b);
        return;
    }
    if (dx_ieq(fn, "CLIP")) {
        mb_init(&a); mb_init(&b); mb_init(&c); mb_init(&d);
        dx_gen_expr(g, e->args[0], pre, &a);
        dx_gen_expr(g, e->args[1], pre, &b);
        dx_gen_expr(g, e->args[2], pre, &c);
        dx_gen_expr(g, e->args[3], pre, &d);
        mb_printf(out, "((%s) < (%s) ? (%s) : (%s))", c.data, d.data, b.data, a.data);
        mb_free(&a); mb_free(&b); mb_free(&c); mb_free(&d);
        return;
    }
    if (dx_ieq(fn, "SWITCH")) {
        mb_init(&a); mb_init(&b); mb_init(&c);
        dx_gen_expr(g, e->args[0], pre, &a);
        dx_gen_expr(g, e->args[1], pre, &b);
        dx_gen_expr(g, e->args[2], pre, &c);
        mb_printf(out, "((%s) == 0.0 ? (%s) : (%s))", c.data, a.data, b.data);
        mb_free(&a); mb_free(&b); mb_free(&c);
        return;
    }
    if (dx_ieq(fn, "STEP") || dx_ieq(fn, "RAMP")) {
        int dt = dx_var_lookup(g, "TIME");
        mb_init(&a); mb_init(&b);
        dx_gen_expr(g, e->args[0], pre, &a);
        dx_gen_expr(g, e->args[1], pre, &b);
        if (dx_ieq(fn, "STEP"))
            mb_printf(out, "(v[%d] >= (%s) ? (%s) : 0.0)", dt, b.data, a.data);
        else
            mb_printf(out, "(v[%d] >= (%s) ? (%s) * (v[%d] - (%s)) : 0.0)",
                      dt, b.data, a.data, dt, b.data);
        mb_free(&a); mb_free(&b);
        return;
    }
    if (dx_ieq(fn, "PULSE") || dx_ieq(fn, "NOISE") || dx_ieq(fn, "NORM")) {
        if (dx_ieq(fn, "NOISE")) { mb_puts(out, "dyn_noise()"); return; }
        if (dx_ieq(fn, "NORM")) { mb_puts(out, "dyn_norm()"); return; }
        mb_init(&a); mb_init(&b); mb_init(&c);
        dx_gen_expr(g, e->args[0], pre, &a);
        dx_gen_expr(g, e->args[1], pre, &b);
        dx_gen_expr(g, e->args[2], pre, &c);
        mb_printf(out, "dyn_pulse(%s, %s, %s, v[%d])",
                  a.data, b.data, c.data, dx_var_lookup(g, "TIME"));
        mb_free(&a); mb_free(&b); mb_free(&c);
        return;
    }
    if (dx_is_table_fn(fn)) {
        int k;
        int mode = dx_ieq(fn, "TABXT") ? 1 : dx_ieq(fn, "TABPL") ? 2 : 0;
        const char *tname;
        DxTable *tbl = NULL;
        if (e->nargs < 5 || e->args[0]->kind != DX_VAR)
            cf_die(0, "dynamo: %s needs a table name and four arguments", fn);
        tname = e->args[0]->name;
        for (k = 0; k < g->m->ntables; k++)
            if (dx_ieq(g->m->tables[k].name, tname)) { tbl = &g->m->tables[k]; break; }
        if (!tbl) cf_die(0, "dynamo: undefined table '%s'", tname);
        mb_init(&a); mb_init(&b); mb_init(&c); mb_init(&d);
        dx_gen_expr(g, e->args[1], pre, &a);
        dx_gen_expr(g, e->args[2], pre, &b);
        dx_gen_expr(g, e->args[3], pre, &c);
        dx_gen_expr(g, e->args[4], pre, &d);
        mb_printf(out, "dyn_table(_dtbl_%d_%d, %d, %s, %s, %s, %d)",
                  g->runno, k, tbl->n, a.data, b.data, c.data, mode);
        mb_free(&a); mb_free(&b); mb_free(&c); mb_free(&d);
        return;
    }
    if (dx_ieq(fn, "SMOOTH") || dx_ieq(fn, "DLINF3") ||
        dx_ieq(fn, "DELAY1") || dx_ieq(fn, "DELAY3")) {
        int dt = dx_var_lookup(g, "DT");
        int id = e->state_id;
        if (!id) id = e->state_id = ++g->next_state;
        mb_init(&a); mb_init(&b);
        dx_gen_expr(g, e->args[0], pre, &a);
        dx_gen_expr(g, e->args[1], pre, &b);
        mb_printf(pre, "double _da%d = %s;\n", id, a.data);
        mb_printf(pre, "double _db%d = %s;\n", id, b.data);
        if (g->init_phase) {
            /* Do not touch delay state while warming up: the first epoch
             * initializes it from consistent values instead. */
            mb_printf(pre, "double _df%d = _da%d;\n", id, id);
            mb_printf(out, "_df%d", id);
            mb_free(&a); mb_free(&b);
            (void)id;
            return;
        }
        mb_printf(pre, "double _df%d;\n", id);
        if (dx_ieq(fn, "SMOOTH")) {
            dx_tpl(pre, id, dt, g->runno,
                "if (!_ds~_#_i) { _ds~_#[0] = _da#; _ds~_#_i = 1; _df# = _da#; }\n"
                "else { _ds~_#[0] += (v[@] / _db#) * (_da# - _ds~_#[0]); _df# = _ds~_#[0]; }\n");
        } else if (dx_ieq(fn, "DLINF3")) {
            dx_tpl(pre, id, dt, g->runno,
                "if (!_ds~_#_i) { _ds~_#[0] = _da#; _ds~_#[1] = _da#; _ds~_#[2] = _da#; "
                "_ds~_#[3] = _db# / 3.0; _ds~_#_i = 1; _df# = _da#; }\n"
                "else { _ds~_#[2] += v[@] * (_ds~_#[1] - _ds~_#[2]) / _ds~_#[3]; "
                "_ds~_#[1] += v[@] * (_ds~_#[0] - _ds~_#[1]) / _ds~_#[3]; "
                "_ds~_#[0] += v[@] * (_da# - _ds~_#[0]) / _ds~_#[3]; "
                "_ds~_#[3] = _db# / 3.0; _df# = _ds~_#[2]; }\n");
        } else if (dx_ieq(fn, "DELAY1")) {
            dx_tpl(pre, id, dt, g->runno,
                "if (!_ds~_#_i) { _ds~_#[0] = _da# * _db#; _ds~_#[1] = _da#; _ds~_#_i = 1; _df# = _da#; }\n"
                "else { _ds~_#[0] += v[@] * (_da# - _ds~_#[1]); _ds~_#[1] = _ds~_#[0] / _db#; _df# = _ds~_#[1]; }\n");
        } else {
            dx_tpl(pre, id, dt, g->runno,
                "if (!_ds~_#_i) { _ds~_#[0] = _ds~_#[2] = _ds~_#[4] = _da# * (_db# / 3.0); "
                "_ds~_#[1] = _ds~_#[3] = _ds~_#[5] = _da#; _ds~_#_i = 1; _df# = _da#; }\n"
                "else { double _dl# = _db# / 3.0; "
                "_ds~_#[4] += v[@] * (_ds~_#[3] - _ds~_#[5]); "
                "_ds~_#[2] += v[@] * (_ds~_#[1] - _ds~_#[3]); "
                "_ds~_#[3] = _ds~_#[2] / _dl#; "
                "_ds~_#[0] += v[@] * (_da# - _ds~_#[1]); "
                "_ds~_#[1] = _ds~_#[0] / _dl#; "
                "_df# = _ds~_#[4] / _dl#; _ds~_#[5] = _df#; }\n");
        }
        mb_printf(out, "_df%d", id);
        mb_free(&a); mb_free(&b);
        return;
    }
    cf_die(0, "dynamo: unknown function '%s'", fn);
}

static void dx_gen_expr(DxGen *g, Dx *e, MicroBuf *pre, MicroBuf *out) {
    int i;
    if (!e) { mb_puts(out, "0.0"); return; }
    switch (e->kind) {
    case DX_NUM:
        mb_printf(out, "%.17g", e->num);
        break;
    case DX_VAR: {
        int idx = dx_var_lookup(g, e->name);
        if (idx < 0) cf_die(0, "dynamo: undefined variable '%s'", e->name);
        if (g->init_phase) {
            /* Initialization resolves references on demand, like the classic
             * interpreter: constants/initial values are already in place,
             * everything else is computed lazily (and memoized). */
            int q;
            if (dx_cn_target(g, e->name)) {
                mb_printf(out, "v[%d]", idx);
            } else if ((q = dx_lazy_by_name(g, e->name)) >= 0) {
                mb_printf(out, "_iget_%d(%d, v)", g->runno, q);
            } else {
                mb_printf(out, "v[%d]", idx);
            }
        } else if (e->stage == 'J' || e->stage == 'R') {
            /* The first epoch has no previous state yet: the classic
             * interpreter falls back to the current value. */
            mb_printf(out, "(_first ? v[%d] : pv[%d])", idx, idx);
        } else {
            mb_printf(out, "v[%d]", idx);
        }
        break;
    }
    case DX_NEG:
        mb_puts(out, "(-");
        dx_gen_expr(g, e->a, pre, out);
        mb_puts(out, ")");
        break;
    case DX_BIN:
        if (e->op == '^') {
            MicroBuf a, b;
            mb_init(&a);
            mb_init(&b);
            dx_gen_expr(g, e->a, pre, &a);
            dx_gen_expr(g, e->b, pre, &b);
            mb_printf(out, "pow(%s, %s)", a.data, b.data);
            mb_free(&a);
            mb_free(&b);
        } else {
            mb_puts(out, "(");
            dx_gen_expr(g, e->a, pre, out);
            mb_printf(out, " %c ", e->op);
            dx_gen_expr(g, e->b, pre, out);
            mb_puts(out, ")");
        }
        break;
    case DX_CALL:
        dx_gen_call(g, e, pre, out);
        break;
    default:
        for (i = 0; i < e->nargs; i++) dx_gen_expr(g, e->args[i], pre, out);
        break;
    }
}

/* ------------------------------------------------------------------ */
/* code generation: runtime helpers                                   */
/* ------------------------------------------------------------------ */

static void dx_emit_runtime(MicroBuf *out) {
    mb_puts(out,
        "#include <stdio.h>\n"
        "#include <stdlib.h>\n"
        "#include <string.h>\n"
        "#include <math.h>\n\n"
        "static int _dx_csv = 0;\n\n"
        "static double dyn_table(const double *t, int n, double x, double lo, double hi, int mode) {\n"
        "    int last, i;\n"
        "    double pos, frac;\n"
        "    if (n <= 0) return 0.0;\n"
        "    if (n == 1 || hi == lo) return t[0];\n"
        "    last = n - 1;\n"
        "    pos = (double)last * (x - lo) / (hi - lo);\n"
        "    if (pos < 0.0) {\n"
        "        if (mode == 1) return t[0] + (t[1] - t[0]) * pos;\n"
        "        return t[0];\n"
        "    }\n"
        "    if (pos >= (double)last) {\n"
        "        if (mode == 1) return t[last] + (t[last] - t[last - 1]) * (pos - (double)last);\n"
        "        return t[last];\n"
        "    }\n"
        "    i = (int)floor(pos);\n"
        "    frac = pos - (double)i;\n"
        "    return t[i] + (t[i + 1] - t[i]) * frac;\n"
        "}\n\n"
        "static unsigned long _dx_seed = 12345UL;\n\n"
        "static double dyn_rand(void) {\n"
        "    _dx_seed = (_dx_seed * 1103515245UL + 12345UL) & 2147483647UL;\n"
        "    return (double)_dx_seed / 2147483647.0;\n"
        "}\n\n"
        "static double dyn_noise(void) {\n"
        "    return dyn_rand() - 0.5;\n"
        "}\n\n"
        "static double dyn_norm(void) {\n"
        "    double u1 = (dyn_rand() + 1.0) / 2.0;\n"
        "    double u2 = dyn_rand();\n"
        "    return sqrt(-2.0 * log(u1)) * cos(6.283185307179586 * u2);\n"
        "}\n\n"
        "static double dyn_max(double a, double b) { return a > b ? a : b; }\n"
        "static double dyn_min(double a, double b) { return a < b ? a : b; }\n\n"
        "static double dyn_pulse(double a, double b, double c, double t) {\n"
        "    double x;\n"
        "    if (c <= 0.0) return 0.0;\n"
        "    x = (t - b) / c;\n"
        "    return (x == floor(x)) ? a : 0.0;\n"
        "}\n\n");

    /* The pulse helper needs the model time; emit a version that takes it. */
    mb_puts(out,
        "static double dyn_scale(const double *v, int n) {\n"
        "    double m = 0.0;\n"
        "    int i;\n"
        "    for (i = 0; i < n; i++) { double a = fabs(v[i]); if (a > m) m = a; }\n"
        "    if (m > 0.0) { int x = (int)floor(log10(m) + 0.5) - 2; if (x > 0) return pow(10.0, (double)x); }\n"
        "    return 1.0;\n"
        "}\n\n"
        "static void dyn_print_job(const char *stmt, const char *title, const char *runid,\n"
        "                          const char *const *names, const double *const *vals,\n"
        "                          const int *cols, int ns, int npts) {\n"
        "    double scales[64];\n"
        "    int subs[64];\n"
        "    int maxcol = 0, maxsub = 0, i, c, sub, x;\n"
        "    for (c = 0; c < 64; c++) { scales[c] = -1.0; subs[c] = 0; }\n"
        "    for (i = 0; i < ns; i++) {\n"
        "        double sc = dyn_scale(vals[i], npts);\n"
        "        int col = cols[i];\n"
        "        if (col < 0 || col >= 64) continue;\n"
        "        if (col + 1 > maxcol) maxcol = col + 1;\n"
        "        if (sc > scales[col]) scales[col] = sc;\n"
        "        subs[col]++;\n"
        "    }\n"
        "    for (c = 0; c < maxcol; c++) if (subs[c] > maxsub) maxsub = subs[c];\n"
        "    printf(\"\\n\\n      PRINT %s\\n\\n\", stmt);\n"
        "    if (title && title[0]) printf(\"***** %s *****\\n\\n\", title);\n"
        "    if (runid && runid[0]) printf(\"Print results for run '%s'\\n\\n\", runid);\n"
        "    for (sub = 0; sub < maxsub; sub++) {\n"
        "        for (c = 0; c < maxcol; c++) {\n"
        "            const char *nm = NULL;\n"
        "            int k = 0;\n"
        "            for (i = 0; i < ns; i++) {\n"
        "                if (cols[i] != c) continue;\n"
        "                if (k == sub) { nm = names[i]; break; }\n"
        "                k++;\n"
        "            }\n"
        "            if (nm) printf(\"  %7s\", nm); else printf(\"         \");\n"
        "        }\n"
        "        printf(\"\\n\");\n"
        "    }\n"
        "    for (c = 0; c < maxcol; c++) {\n"
        "        if (scales[c] < 0.0) printf(\"         \");\n"
        "        else {\n"
        /* Scales are positive powers of ten. Format the exponent directly
         * so printing a table does not require snprintf or strrchr. */
        "            int exp = (int)floor(log10(scales[c]) + 0.5);\n"
        "            char buf[6]; int pos = 5; buf[pos] = 0;\n"
        "            do { buf[--pos] = '0' + exp % 10; exp /= 10; } while (exp || pos > 3);\n"
        "            buf[--pos] = '+'; buf[--pos] = 'E';\n"
        "            printf(\"  %7s\", buf + pos);\n"
        "        }\n"
        "    }\n"
        "    printf(\"\\n\");\n"
        "    for (x = 0; x < npts; x++) {\n"
        "        for (sub = 0; sub < maxsub; sub++) {\n"
        "            for (c = 0; c < maxcol; c++) {\n"
        "                const double *ser = NULL;\n"
        "                int k = 0;\n"
        "                for (i = 0; i < ns; i++) {\n"
        "                    if (cols[i] != c) continue;\n"
        "                    if (k == sub) { ser = vals[i]; break; }\n"
        "                    k++;\n"
        "                }\n"
        "                if (ser) printf(\"  %7.3f\", ser[x] / scales[c]);\n"
        "                else printf(\"         \");\n"
        "            }\n"
        "            printf(\"\\n\");\n"
        "        }\n"
        "    }\n"
        "}\n\n"
        "static void dyn_print_csv(const char *const *names, const double *const *vals, int ns, int npts) {\n"
        "    int i, x;\n"
        "    for (i = 0; i < ns; i++) { if (i) printf(\";\"); printf(\"%s\", names[i]); }\n"
        "    printf(\"\\n\");\n"
        "    for (x = 0; x < npts; x++) {\n"
        "        for (i = 0; i < ns; i++) { if (i) printf(\";\"); printf(\"%f\", vals[i][x]); }\n"
        "        printf(\"\\n\");\n"
        "    }\n"
        "}\n\n");
    /* A console-only deck needs no filesystem imports. */
    int i;
    for (i = 0; i < g_nruns; i++) if (g_runs[i].nplots) break;
    if (i == g_nruns) return;
    mb_puts(out,
        "static void dyn_plot_svg(const char *path, const char *title, const char *runid,\n"
        "                         const char *const *names, const double *const *vals,\n"
        "                         const int *groups, const double *glos, const double *ghis,\n"
        "                         int nvars, int ngroups, int npts) {\n"
        "    static const char *palette[] = {\"#1f77b4\", \"#d62728\", \"#2ca02c\", \"#ff7f0e\",\n"
        "                                   \"#9467bd\", \"#8c564b\", \"#17becf\", \"#e377c2\"};\n"
        "    FILE *f = fopen(path, \"w\");\n"
        "    int W = 840, PH = 220, TOP = 50, LEFT = 70, RIGHT = 30;\n"
        "    int H = TOP + ngroups * PH + 20;\n"
        "    int g, k, i;\n"
        "    if (!f) return;\n"
        "    fprintf(f, \"<svg xmlns=\\\"http://www.w3.org/2000/svg\\\" width=\\\"%d\\\" height=\\\"%d\\\" font-family=\\\"monospace\\\">\\n\", W, H);\n"
        "    fprintf(f, \"<rect width=\\\"100%%\\\" height=\\\"100%%\\\" fill=\\\"#ffffff\\\"/>\\n\");\n"
        "    fprintf(f, \"<text x=\\\"%d\\\" y=\\\"24\\\" font-size=\\\"15\\\" font-weight=\\\"bold\\\">%s</text>\\n\", LEFT, title);\n"
        "    if (runid && runid[0])\n"
        "        fprintf(f, \"<text x=\\\"%d\\\" y=\\\"40\\\" font-size=\\\"12\\\" fill=\\\"#444\\\">run: %s</text>\\n\", LEFT, runid);\n"
        "    for (g = 0; g < ngroups; g++) {\n"
        "        int y0 = TOP + g * PH;\n"
        "        int ph = PH - 40;\n"
        "        double lo = glos[g], hi = ghis[g];\n"
        "        if (!(hi > lo)) {\n"
        "            lo = 1e300; hi = -1e300;\n"
        "            for (i = 0; i < nvars; i++) {\n"
        "                if (groups[i] != g) continue;\n"
        "                for (k = 0; k < npts; k++) { double x = vals[i][k]; if (x < lo) lo = x; if (x > hi) hi = x; }\n"
        "            }\n"
        "            if (!(hi > lo)) hi = lo + 1.0;\n"
        "        }\n"
        "        fprintf(f, \"<rect x=\\\"%d\\\" y=\\\"%d\\\" width=\\\"%d\\\" height=\\\"%d\\\" fill=\\\"none\\\" stroke=\\\"#888\\\"/>\\n\", LEFT, y0, W - LEFT - RIGHT, ph);\n"
        "        for (k = 0; k <= 4; k++) {\n"
        "            double val = lo + (hi - lo) * k / 4.0;\n"
        "            int y = y0 + ph - (int)(ph * k / 4.0);\n"
        "            fprintf(f, \"<line x1=\\\"%d\\\" y1=\\\"%d\\\" x2=\\\"%d\\\" y2=\\\"%d\\\" stroke=\\\"#eeeeee\\\"/>\\n\", LEFT, y, W - RIGHT, y);\n"
        "            fprintf(f, \"<text x=\\\"%d\\\" y=\\\"%d\\\" font-size=\\\"10\\\" text-anchor=\\\"end\\\">%.4g</text>\\n\", LEFT - 6, y + 4, val);\n"
        "        }\n"
        "        if (npts > 1) {\n"
        "            for (k = 0; k <= 4; k++) {\n"
        "                int idx = (int)((double)k * (npts - 1) / 4.0 + 0.5);\n"
        "                int x = LEFT + (int)((W - LEFT - RIGHT) * (double)idx / (npts - 1));\n"
        "                fprintf(f, \"<text x=\\\"%d\\\" y=\\\"%d\\\" font-size=\\\"10\\\" text-anchor=\\\"middle\\\">%.0f</text>\\n\", x, y0 + ph + 16, vals[0][idx]);\n"
        "            }\n"
        "        }\n"
        "        {\n"
        "            int cidx = 0;\n"
        "            for (i = 0; i < nvars; i++) {\n"
        "                if (groups[i] != g) continue;\n"
        "                fprintf(f, \"<polyline fill=\\\"none\\\" stroke=\\\"%s\\\" stroke-width=\\\"1.6\\\" points=\\\"\", palette[cidx % 8]);\n"
        "                for (k = 0; k < npts; k++) {\n"
        "                    int x = npts > 1 ? LEFT + (int)((W - LEFT - RIGHT) * (double)k / (npts - 1)) : LEFT;\n"
        "                    double t = (vals[i][k] - lo) / (hi - lo);\n"
        "                    int y;\n"
        "                    if (t < -0.2) t = -0.2;\n"
        "                    if (t > 1.2) t = 1.2;\n"
        "                    y = y0 + ph - (int)(ph * t);\n"
        "                    fprintf(f, \"%s%d,%d\", k ? \" \" : \"\", x, y);\n"
        "                }\n"
        "                fprintf(f, \"\\\"/>\\n\");\n"
        "                fprintf(f, \"<text x=\\\"%d\\\" y=\\\"%d\\\" font-size=\\\"11\\\" fill=\\\"%s\\\">%s</text>\\n\", W - RIGHT - 160, y0 + 14 + 14 * cidx, palette[cidx % 8], names[i]);\n"
        "                cidx++;\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "    fprintf(f, \"</svg>\\n\");\n"
        "    fclose(f);\n"
        "}\n\n");
}

/* ------------------------------------------------------------------ */
/* code generation: print/plot jobs                                   */
/* ------------------------------------------------------------------ */

typedef struct { char name[DX_MAX_NAME]; int col; int var; int group; } DxJobVar;
typedef struct {
    char stmt[1024];
    DxJobVar vars[DX_MAX_JOB_VARS];
    int nvars;
    int from_plot;
    int ngroups;
    double glo[32], ghi[32];
    int gscale[32];
} DxJob;

static void dx_job_add(DxJob *j, const char *name, int col) {
    int i;
    if (!name || !name[0]) return;
    if (j->nvars >= DX_MAX_JOB_VARS) return;
    for (i = 0; i < j->nvars; i++)
        if (dx_ieq(j->vars[i].name, name)) return;     /* de-duplicate */
    snprintf(j->vars[j->nvars].name, DX_MAX_NAME, "%s", name);
    j->vars[j->nvars].col = col;
    j->vars[j->nvars].var = -1;
    j->vars[j->nvars].group = 0;
    j->nvars++;
}

static int dx_split(const char *s, char sep, char **items, int max) {
    int n = 0;
    const char *start = s;
    int depth = 0;
    const char *p;
    for (p = s; ; p++) {
        int split = 0;
        if (*p == '(') depth++;
        else if (*p == ')') depth--;
        else if (depth == 0 && *p == sep) split = 1;
        else if (*p == 0) split = 1;
        if (split) {
            if (n < max) items[n++] = dx_ndup(start, (size_t)(p - start));
            if (!*p) break;
            start = p + 1;
        }
    }
    return n;
}

static void dx_parse_print(const char *stmt, DxJob *job) {
    char *copy = dx_dup(stmt);
    char *groups[128];
    int ng = dx_split(copy, '/', groups, 128);
    int i, k;
    snprintf(job->stmt, sizeof job->stmt, "%s", stmt);
    job->from_plot = 0;
    dx_job_add(job, "TIME", 0);
    if (ng <= 1) {
        char *items[128];
        int ni = dx_split(groups[0], ',', items, 128);
        for (i = 0; i < ni; i++) {
            char *t = dx_trim(items[i]);
            dx_job_add(job, t, i + 1);
            free(items[i]);
        }
    } else {
        for (i = 0; i < ng; i++) {
            char *grp = groups[i];
            char *t = dx_trim(grp);
            int col = i + 1;
            char *rp = strchr(t, ')');
            if (rp && rp != t) {
                int digits = 1;
                char *q;
                for (q = t; q < rp; q++) if (!isdigit((unsigned char)*q)) { digits = 0; break; }
                if (digits) { col = atoi(t); t = rp + 1; }
            }
            {
                char *items[128];
                int ni = dx_split(t, ',', items, 128);
                for (k = 0; k < ni; k++) {
                    char *v = dx_trim(items[k]);
                    dx_job_add(job, v, col);
                    free(items[k]);
                }
            }
        }
    }
    for (i = 0; i < ng; i++) free(groups[i]);
    free(copy);
}

static void dx_parse_plot(const char *stmt, DxJob *job) {
    char *copy = dx_dup(stmt);
    char *groups[128];
    int ng = dx_split(copy, '/', groups, 128);
    int i, k;
    MicroBuf names;
    char *flat[DX_MAX_JOB_VARS];
    int nflat = 0;
    mb_init(&names);
    job->from_plot = 1;
    job->ngroups = 0;
    dx_job_add(job, "TIME", 0);
    job->vars[0].group = -1;
    for (i = 0; i < ng; i++) {
        char *items[128];
        int ni = dx_split(groups[i], ',', items, 128);
        int gi = job->ngroups;
        double lo = 0.0, hi = 0.0;
        int has = 0;
        char *lp = strchr(groups[i], '(');
        if (lp && sscanf(lp, "(%lf,%lf)", &lo, &hi) == 2) has = 1;
        if (gi < 32) {
            job->glo[gi] = lo;
            job->ghi[gi] = hi;
            job->gscale[gi] = has;
            job->ngroups++;
        }
        for (k = 0; k < ni; k++) {
            char *t = dx_trim(items[k]);
            char *cut = t;
            while (*cut && *cut != '=' && *cut != '(') cut++;
            *cut = 0;
            t = dx_trim(t);
            if (*t) {
                int before = job->nvars;
                dx_job_add(job, t, nflat + 1);
                if (job->nvars > before) job->vars[job->nvars - 1].group = gi;
                if (nflat < DX_MAX_JOB_VARS) flat[nflat++] = dx_dup(t);
            }
            free(items[k]);
        }
    }
    mb_puts(&names, "");
    for (i = 0; i < nflat; i++) {
        if (i) mb_puts(&names, ",");
        mb_puts(&names, flat[i]);
        free(flat[i]);
    }
    snprintf(job->stmt, sizeof job->stmt, "%s", names.data);
    mb_free(&names);
    for (i = 0; i < ng; i++) free(groups[i]);
    free(copy);
}

static int dx_build_jobs(DxGen *g, DxJob *jobs) {
    const DxModel *m = g->m;
    int n = 0, i, k;
    for (i = 0; i < m->nprints && n < DX_MAX_JOBS; i++) {
        dx_parse_print(m->prints[i], &jobs[n]);
        jobs[n].from_plot = 0;
        n++;
    }
    if (n == 0) {
        for (i = 0; i < m->nplots && n < DX_MAX_JOBS; i++) {
            dx_parse_plot(m->plots[i], &jobs[n]);
            n++;
        }
    }
    for (i = 0; i < n; i++) {
        DxJob *j = &jobs[i];
        for (k = 0; k < j->nvars; k++) {
            int idx = dx_var_lookup(g, j->vars[k].name);
            if (idx < 0 && !j->from_plot)
                cf_die(0, "dynamo: PRINT variable '%s' is not defined", j->vars[k].name);
            j->vars[k].var = idx;
        }
    }
    return n;
}

/* Plot jobs are independent of PRINT jobs: a run can have both. */
static int dx_build_plots(DxGen *g, DxJob *jobs) {
    const DxModel *m = g->m;
    int n = 0, i, k;
    for (i = 0; i < m->nplots && n < DX_MAX_JOBS; i++) {
        dx_parse_plot(m->plots[i], &jobs[n]);
        n++;
    }
    for (i = 0; i < n; i++) {
        DxJob *j = &jobs[i];
        for (k = 0; k < j->nvars; k++) j->vars[k].var = dx_var_lookup(g, j->vars[k].name);
    }
    return n;
}

/* ------------------------------------------------------------------ */
/* code generation: a run                                             */
/* ------------------------------------------------------------------ */

static void dx_cstr(MicroBuf *b, const char *s) {
    mb_putc(b, '"');
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { mb_putc(b, '\\'); mb_putc(b, (char)c); }
        else if (c < 32) mb_printf(b, "\\x%02x", c);
        else mb_putc(b, (char)c);
    }
    mb_putc(b, '"');
}

static void dx_gen_assign(DxGen *g, MicroBuf *out, const DxEqn *e, const char *indent) {
    MicroBuf pre, ex;
    mb_init(&pre);
    mb_init(&ex);
    dx_gen_expr(g, e->rhs, &pre, &ex);
    if (e->src && e->src[0])
        mb_printf(out, "%s/* %c: %s */\n", indent, e->mode, e->src);
    mb_puts(out, pre.data);
    {
        int idx = dx_var_lookup(g, e->target);
        mb_printf(out, "%sv[%d] = %s;\n", indent, idx, ex.data);
    }
    mb_free(&pre);
    mb_free(&ex);
}

static void dx_gen_run(MicroBuf *out, int runno) {
    const DxModel *m = &g_runs[runno];
    const char *runid = g_run_name[runno];
    DxGen g;
    int order[DX_MAX_EQNS];
    int nord, i, k;
    int jobs_n, plots_n;
    DxJob jobs[DX_MAX_JOBS];
    DxJob plots[DX_MAX_JOBS];
    int time_i, dt_i, len_i, prt_i, plt_i;
    int idx_prtper, idx_dt, idx_length, idx_time, idx_pltper;

    memset(&g, 0, sizeof g);
    g.m = m;
    g.runno = runno;
    dx_var_add(&g, "TIME");
    dx_var_add(&g, "DT");
    dx_var_add(&g, "LENGTH");
    dx_var_add(&g, "PRTPER");
    dx_var_add(&g, "PLTPER");
    for (i = 0; i < m->neqns; i++) {
        dx_var_add(&g, m->eqns[i].target);
        dx_walk(m->eqns[i].rhs, dx_collect_var, &g);
    }
    for (i = 0; i < m->neqns; i++) dx_assign_state_ids(&g, m->eqns[i].rhs);
    /* table names are not quantities: drop the ones that never appear as a
     * target */
    time_i = dx_var_lookup(&g, "TIME");
    dt_i = dx_var_lookup(&g, "DT");
    len_i = dx_var_lookup(&g, "LENGTH");
    prt_i = dx_var_lookup(&g, "PRTPER");
    plt_i = dx_var_lookup(&g, "PLTPER");
    idx_prtper = prt_i;
    idx_dt = dt_i;
    idx_length = len_i;
    idx_time = time_i;
    idx_pltper = plt_i;

    jobs_n = dx_build_jobs(&g, jobs);
    plots_n = dx_build_plots(&g, plots);

    /* assign lazy initialization ids to auxiliaries, rates and supplements */
    for (i = 0; i < m->neqns; i++) {
        char md = m->eqns[i].mode;
        if (md == 'A' || md == 'R' || md == 'S') g.lazy_id[i] = ++g.nlazy;
    }
    g.init_phase = 1;

    /* tables */
    for (i = 0; i < m->ntables; i++) {
        mb_printf(out, "static const double _dtbl_%d_%d[] = {", runno, i);
        for (k = 0; k < m->tables[i].n; k++)
            mb_printf(out, "%s%.17g", k ? ", " : "", m->tables[i].vals[k]);
        mb_puts(out, "};\n");
    }
    mb_puts(out, "\n");
    for (i = 1; i <= g.next_state; i++)
        mb_printf(out, "static double _ds%d_%d[%d]; static int _ds%d_%d_i;\n",
                  runno, i, DX_MAX_STATE, runno, i);
    if (g.next_state) mb_puts(out, "\n");

    /* Lazy, memoized initialization of auxiliaries/rates/supplements. A
     * reference to a quantity that is not computed yet evaluates its equation
     * on demand, so feedback loops resolve against the values already known
     * (constants and initial conditions), like the classic interpreter. */
    if (g.nlazy) {
        mb_printf(out, "static char _idone_%d[%d];\n", runno, g.nlazy);
        mb_printf(out, "static double _iget_%d(int q, double *v) {\n", runno);
        mb_puts(out, "    switch (q) {\n");
        for (i = 0; i < m->neqns; i++) {
            int q, idx;
            if (!g.lazy_id[i]) continue;
            q = g.lazy_id[i] - 1;
            idx = dx_var_lookup(&g, m->eqns[i].target);
            mb_printf(out, "    case %d: {\n", q);
            mb_printf(out, "        if (_idone_%d[%d]) return v[%d];\n", runno, q, idx);
            mb_printf(out, "        _idone_%d[%d] = 1;\n", runno, q);
            dx_gen_assign(&g, out, &m->eqns[i], "        ");
            mb_printf(out, "        return v[%d];\n", idx);
            mb_puts(out, "    }\n");
        }
        mb_puts(out, "    default: break;\n    }\n    return 0.0;\n}\n\n");
    }

    mb_printf(out, "static void run_%d(void) {\n", runno);
    mb_printf(out, "    double v[%d];\n", g.nvars);
    mb_printf(out, "    double pv[%d];\n", g.nvars);
    mb_puts(out, "    int epoch;\n");
    mb_puts(out, "    int _first = 1;\n");
    mb_puts(out, "    memset(v, 0, sizeof v);\n");
    mb_puts(out, "    memset(pv, 0, sizeof pv);\n");
    for (i = 0; i < g.nvars; i++)
        mb_printf(out, "    /* v[%d] = %s */\n", i, g.vars[i].name);

    /* initialization: constants and initial values first (eager, in
     * dependency order), then the auxiliaries and rates through the lazy
     * resolver, which handles feedback and on-demand values. */
    dx_order_eqns(&g, "CN", order, &nord, 1, 0);
    for (i = 0; i < nord; i++) dx_gen_assign(&g, out, &m->eqns[order[i]], "    ");

    /* system defaults (classic interpreter only sets what the deck omits) */
    if (!dx_has_target(m, "TIME")) mb_printf(out, "    v[%d] = 0.0;\n", idx_time);
    if (!dx_has_target(m, "DT")) mb_printf(out, "    v[%d] = 0.1;\n", idx_dt);
    if (!dx_has_target(m, "LENGTH")) mb_printf(out, "    v[%d] = 10.0;\n", idx_length);
    if (!dx_has_target(m, "PRTPER")) mb_printf(out, "    v[%d] = 0.0;\n", idx_prtper);
    if (!dx_has_target(m, "PLTPER")) mb_printf(out, "    v[%d] = 0.0;\n", idx_pltper);

    if (g.nlazy) {
        dx_order_eqns(&g, "ARS", order, &nord, 0, 1);
        for (i = 0; i < nord; i++) {
            int q = g.lazy_id[order[i]];
            if (q) mb_printf(out, "    _iget_%d(%d, v);\n", runno, q - 1);
        }
    }
    g.init_phase = 0;

    mb_puts(out, "    memcpy(pv, v, sizeof v);\n");
    mb_printf(out, "    int _steps = (int)(v[%d] / v[%d]);\n", idx_prtper, idx_dt);
    mb_puts(out, "    int _pcap = 3;\n");
    mb_printf(out, "    if (_steps > 0 && v[%d] > 0.0) { double _span = (v[%d] - v[%d]) / v[%d]; if (_span > 0.0) _pcap = (int)_span + 3; }\n",
              idx_prtper, idx_length, idx_time, idx_prtper);

    /* print series buffers */
    for (i = 0; i < jobs_n; i++) {
        DxJob *j = &jobs[i];
        int ns = 0;
        for (k = 0; k < j->nvars; k++) if (j->vars[k].var >= 0) ns++;
        if (ns == 0) continue;
        mb_printf(out, "    double *_pb%d = (double *)malloc(sizeof(double) * (size_t)_pcap * %d);\n", i, ns);
        mb_printf(out, "    int _pn%d = 0;\n", i);
        {
            int s = 0;
            for (k = 0; k < j->nvars; k++) {
                if (j->vars[k].var < 0) continue;
                mb_printf(out, "    double *_p%d_%d = _pb%d + %d * _pcap;\n", i, s, i, s);
                s++;
            }
        }
    }

    /* plot series buffers (recorded independently of PRINT) */
    {
        int any = 0;
        for (i = 0; i < plots_n; i++) {
            int ns = 0;
            for (k = 0; k < plots[i].nvars; k++) if (plots[i].vars[k].var >= 0) ns++;
            if (ns) any = 1;
        }
        if (any) {
            mb_printf(out, "    int _qsteps = (int)(v[%d] / v[%d]);\n", idx_pltper, idx_dt);
            mb_puts(out, "    int _qcap = 3;\n");
            mb_printf(out, "    if (_qsteps > 0 && v[%d] > 0.0) { double _qspan = (v[%d] - v[%d]) / v[%d]; if (_qspan > 0.0) _qcap = (int)_qspan + 3; }\n",
                      idx_pltper, idx_length, idx_time, idx_pltper);
            for (i = 0; i < plots_n; i++) {
                DxJob *j = &plots[i];
                int ns = 0;
                for (k = 0; k < j->nvars; k++) if (j->vars[k].var >= 0) ns++;
                if (ns == 0) continue;
                mb_printf(out, "    double *_qb%d = (double *)malloc(sizeof(double) * (size_t)_qcap * %d);\n", i, ns);
                mb_printf(out, "    int _qn%d = 0;\n", i);
                {
                    int s = 0;
                    for (k = 0; k < j->nvars; k++) {
                        if (j->vars[k].var < 0) continue;
                        mb_printf(out, "    double *_q%d_%d = _qb%d + %d * _qcap;\n", i, s, i, s);
                        s++;
                    }
                }
            }
        }
    }

    /* main loop */
    mb_puts(out, "    for (epoch = 1; ; epoch++) {\n");
    mb_printf(out, "        if (!(v[%d] <= v[%d])) break;\n", idx_time, idx_length);
    mb_printf(out, "        if (!(v[%d] > 0.0)) break;\n", idx_dt);
    dx_order_eqns(&g, "ARS", order, &nord, 0, 1);
    for (i = 0; i < nord; i++) {
        mb_puts(out, "        {\n");
        dx_gen_assign(&g, out, &m->eqns[order[i]], "            ");
        mb_puts(out, "        }\n");
    }
    mb_puts(out, "        _first = 0;\n");
    for (i = 0; i < jobs_n; i++) {
        DxJob *j = &jobs[i];
        int ns = 0, s = 0;
        for (k = 0; k < j->nvars; k++) if (j->vars[k].var >= 0) ns++;
        if (ns == 0) continue;
        mb_printf(out, "        if (_steps > 0 && (_steps == 1 || epoch %% _steps == 1) && _pn%d < _pcap) {\n", i);
        for (k = 0; k < j->nvars; k++) {
            if (j->vars[k].var < 0) continue;
            mb_printf(out, "            _p%d_%d[_pn%d] = v[%d];\n", i, s++, i, j->vars[k].var);
        }
        mb_printf(out, "            _pn%d++;\n", i);
        mb_puts(out, "        }\n");
    }
    for (i = 0; i < plots_n; i++) {
        DxJob *j = &plots[i];
        int ns = 0, s = 0;
        for (k = 0; k < j->nvars; k++) if (j->vars[k].var >= 0) ns++;
        if (ns == 0) continue;
        mb_printf(out, "        if (_qsteps > 0 && (_qsteps == 1 || epoch %% _qsteps == 1) && _qn%d < _qcap) {\n", i);
        for (k = 0; k < j->nvars; k++) {
            if (j->vars[k].var < 0) continue;
            mb_printf(out, "            _q%d_%d[_qn%d] = v[%d];\n", i, s++, i, j->vars[k].var);
        }
        mb_printf(out, "            _qn%d++;\n", i);
        mb_puts(out, "        }\n");
    }
    mb_puts(out, "        memcpy(pv, v, sizeof v);\n");
    mb_printf(out, "        v[%d] = v[%d] + v[%d];\n", idx_time, idx_time, idx_dt);
    {
        int nlev = 0;
        for (i = 0; i < m->neqns; i++) if (m->eqns[i].mode == 'L') nlev++;
        if (nlev) {
            mb_puts(out, "        {\n");
            for (i = 0; i < m->neqns; i++) {
                if (m->eqns[i].mode != 'L') continue;
                {
                    MicroBuf pre, ex;
                    mb_init(&pre); mb_init(&ex);
                    dx_gen_expr(&g, m->eqns[i].rhs, &pre, &ex);
                    mb_puts(out, pre.data);
                    mb_printf(out, "            double _lev%d = %s;\n", i, ex.data);
                    mb_free(&pre); mb_free(&ex);
                }
            }
            for (i = 0; i < m->neqns; i++) {
                if (m->eqns[i].mode != 'L') continue;
                mb_printf(out, "            v[%d] = _lev%d;\n", dx_var_lookup(&g, m->eqns[i].target), i);
            }
            mb_puts(out, "        }\n");
        }
    }
    mb_puts(out, "    }\n");

    /* emit collected tables */
    for (i = 0; i < jobs_n; i++) {
        DxJob *j = &jobs[i];
        int ns = 0, s = 0;
        for (k = 0; k < j->nvars; k++) if (j->vars[k].var >= 0) ns++;
        if (ns == 0) continue;
        mb_printf(out, "    {\n        const char *_n%d[] = {", i);
        for (k = 0; k < j->nvars; k++) {
            if (j->vars[k].var < 0) continue;
            if (s) mb_puts(out, ", ");
            dx_cstr(out, j->vars[k].name);
            s++;
        }
        mb_puts(out, "};\n");
        mb_printf(out, "        const double *_v%d[] = {", i);
        for (k = 0; k < ns; k++) mb_printf(out, "%s_p%d_%d", k ? ", " : "", i, k);
        mb_puts(out, "};\n");
        mb_printf(out, "        const int _c%d[] = {", i);
        s = 0;
        for (k = 0; k < j->nvars; k++) {
            if (j->vars[k].var < 0) continue;
            mb_printf(out, "%s%d", s ? ", " : "", j->vars[k].col);
            s++;
        }
        mb_puts(out, "};\n");
        mb_printf(out, "        if (_steps > 0) {\n");
        mb_printf(out, "            if (_dx_csv) dyn_print_csv(_n%d, _v%d, %d, _pn%d);\n",
                  i, i, ns, i);
        mb_printf(out, "            else dyn_print_job(", i);
        dx_cstr(out, j->stmt);
        mb_puts(out, ", ");
        dx_cstr(out, g_title);
        mb_puts(out, ", ");
        dx_cstr(out, runid);
        mb_printf(out, ", _n%d, _v%d, _c%d, %d, _pn%d);\n", i, i, i, ns, i);
        mb_puts(out, "        }\n");
        mb_puts(out, "    }\n");
        mb_printf(out, "    free(_pb%d);\n", i);
    }

    /* plot SVGs: one file per PLOT statement, one panel per scale group */
    for (i = 0; i < plots_n; i++) {
        DxJob *j = &plots[i];
        int ns = 0, s = 0, grp;
        char slug[160];
        int si = 0;
        const char *rp;
        for (k = 0; k < j->nvars; k++) if (j->vars[k].var >= 0) ns++;
        if (ns == 0) continue;
        for (rp = runid; *rp && si < 140; rp++)
            slug[si++] = isalnum((unsigned char)*rp) ? *rp : '_';
        if (!si) slug[si++] = 'R';
        slug[si] = 0;

        mb_printf(out, "    {\n        const char *_qn%d_n[] = {", i);
        s = 0;
        for (k = 0; k < j->nvars; k++) {
            if (j->vars[k].var < 0) continue;
            if (s) mb_puts(out, ", ");
            dx_cstr(out, j->vars[k].name);
            s++;
        }
        mb_puts(out, "};\n");
        mb_printf(out, "        const double *_qn%d_v[] = {", i);
        for (k = 0; k < ns; k++) mb_printf(out, "%s_q%d_%d", k ? ", " : "", i, k);
        mb_puts(out, "};\n");
        mb_printf(out, "        const int _qn%d_g[] = {", i);
        s = 0;
        for (k = 0; k < j->nvars; k++) {
            if (j->vars[k].var < 0) continue;
            mb_printf(out, "%s%d", s ? ", " : "", j->vars[k].group);
            s++;
        }
        mb_puts(out, "};\n");
        mb_printf(out, "        const double _qn%d_lo[] = {", i);
        for (grp = 0; grp < j->ngroups; grp++)
            mb_printf(out, "%s%.17g", grp ? ", " : "", j->gscale[grp] ? j->glo[grp] : 0.0);
        mb_puts(out, "};\n");
        mb_printf(out, "        const double _qn%d_hi[] = {", i);
        for (grp = 0; grp < j->ngroups; grp++)
            mb_printf(out, "%s%.17g", grp ? ", " : "", j->gscale[grp] ? j->ghi[grp] : 0.0);
        mb_puts(out, "};\n");
        mb_printf(out, "        if (_qsteps > 0 && _qn%d > 1)\n", i);
        mb_puts(out, "            dyn_plot_svg(");
        {
            char path[256];
            snprintf(path, sizeof path, "dynamo_%s_%d.svg", slug, i);
            dx_cstr(out, path);
        }
        mb_puts(out, ", ");
        dx_cstr(out, g_title);
        mb_puts(out, ", ");
        dx_cstr(out, runid);
        mb_printf(out, ", _qn%d_n, _qn%d_v, _qn%d_g, _qn%d_lo, _qn%d_hi, %d, %d, _qn%d);\n",
                  i, i, i, i, i, ns, j->ngroups, i);
        mb_puts(out, "    }\n");
        mb_printf(out, "    free(_qb%d);\n", i);
    }

    mb_puts(out, "}\n\n");
}

/* ------------------------------------------------------------------ */
/* dependency graph as direct SVG (no external layout tools)          */
/* ------------------------------------------------------------------ */

typedef struct { int from, to, sign; } DxgEdge;

typedef struct {
    DxGen g;
    DxgEdge *edges;
    int nedges, ecap;
    char type[DX_MAX_VARS];
    char hidden[DX_MAX_VARS];
    int sector[DX_MAX_VARS];
} Dxg;

static void dxg_slug(char *dst, size_t cap, const char *src) {
    size_t n = 0;
    for (; *src && n + 1 < cap; src++)
        dst[n++] = isalnum((unsigned char)*src) ? *src : '_';
    if (!n) dst[n++] = 'R';
    dst[n] = 0;
}

static void dxg_xml(MicroBuf *b, const char *s) {
    for (; *s; s++) {
        if (*s == '&') mb_puts(b, "&amp;");
        else if (*s == '<') mb_puts(b, "&lt;");
        else if (*s == '>') mb_puts(b, "&gt;");
        else if (*s == '"') mb_puts(b, "&quot;");
        else mb_putc(b, *s);
    }
}

static void dxg_refs(const Dx *e, void (*fn)(void *, const char *), void *ctx) {
    int i;
    if (!e) return;
    switch (e->kind) {
    case DX_VAR: fn(ctx, e->name); break;
    case DX_BIN: dxg_refs(e->a, fn, ctx); dxg_refs(e->b, fn, ctx); break;
    case DX_NEG: dxg_refs(e->a, fn, ctx); break;
    case DX_CALL:
        for (i = 0; i < e->nargs; i++) dxg_refs(e->args[i], fn, ctx);
        break;
    default: break;
    }
}

static void dxg_add_var(void *ctx, const char *name) { dx_var_add((DxGen *)ctx, name); }

typedef struct { char names[DX_MAX_JOB_VARS][DX_MAX_NAME]; int n; } DxgNames;

static void dxg_add_name(void *ctx, const char *name) {
    DxgNames *nn = (DxgNames *)ctx;
    int i;
    for (i = 0; i < nn->n; i++)
        if (dx_ieq(nn->names[i], name)) return;
    if (nn->n < DX_MAX_JOB_VARS)
        snprintf(nn->names[nn->n++], DX_MAX_NAME, "%s", name);
}

static int dxg_table_monotonic(const DxModel *m, const char *name) {
    int i, k, up = 0, down = 0;
    for (i = 0; i < m->ntables; i++) {
        if (!dx_ieq(m->tables[i].name, name)) continue;
        for (k = 1; k < m->tables[i].n; k++) {
            if (m->tables[i].vals[k] > m->tables[i].vals[k - 1]) up = 1;
            else if (m->tables[i].vals[k] < m->tables[i].vals[k - 1]) down = 1;
        }
        return up && down ? 0 : up ? 1 : down ? -1 : 1;
    }
    return 0;
}

static int dxg_val_sign(const Dx *e) {
    if (!e) return 0;
    switch (e->kind) {
    case DX_NUM: return e->num > 0 ? 1 : e->num < 0 ? -1 : 0;
    case DX_NEG: return -dxg_val_sign(e->a);
    case DX_BIN: {
        int a = dxg_val_sign(e->a), b = dxg_val_sign(e->b);
        if (e->op == '*' || e->op == '/') return a && b ? a * b : 0;
        if (e->op == '+' || e->op == '-') return a == b ? a : 0;
        return 0;
    }
    case DX_CALL:
        if (dx_ieq(e->name, "EXP") || dx_ieq(e->name, "SQRT") || dx_ieq(e->name, "ABS")) return 1;
        return 0;
    default: return 0;
    }
}

/* best-effort sign of the partial derivative of e with respect to var */
static int dxg_sign(const Dx *e, const char *var, int *dep, const DxModel *m) {
    int i, d = 0, sign = 0, any = 0;
    if (!e) { *dep = 0; return 0; }
    switch (e->kind) {
    case DX_NUM: *dep = 0; return 0;
    case DX_VAR: *dep = dx_ieq(e->name, var); return *dep ? 1 : 0;
    case DX_NEG: { int s = dxg_sign(e->a, var, &d, m); *dep = d; return -s; }
    case DX_BIN: {
        int da, db;
        int sa = dxg_sign(e->a, var, &da, m);
        int sb = dxg_sign(e->b, var, &db, m);
        *dep = da || db;
        if (e->op == '+') {
            if (da && db) return sa == sb ? sa : 0;
            return da ? sa : sb;
        }
        if (e->op == '-') {
            if (da && db) return sa == -sb ? sa : 0;
            return da ? sa : -sb;
        }
        if (e->op == '*') {
            if (da && db) return 0;
            if (da) { int vb = dxg_val_sign(e->b); return vb ? sa * vb : 0; }
            { int va = dxg_val_sign(e->a); return va ? sb * va : 0; }
        }
        if (e->op == '/') {
            int va = dxg_val_sign(e->a);
            if (da && db) return 0;
            if (da) { int vb = dxg_val_sign(e->b); return vb ? sa * vb : 0; }
            return va ? -sb * va : 0;
        }
        return 0;
    }
    case DX_CALL: {
        if (dx_is_table_fn(e->name)) {
            if (e->nargs > 0 && e->args[0]->kind == DX_VAR && dx_ieq(e->args[0]->name, var)) {
                *dep = 1;
                return 1;
            }
            if (e->nargs > 1) {
                int d1;
                int s1 = dxg_sign(e->args[1], var, &d1, m);
                *dep = d1;
                (void)s1;
                return d1 ? dxg_table_monotonic(m, e->args[0]->name) : 0;
            }
            *dep = 0;
            return 0;
        }
        if (dx_ieq(e->name, "CLIP") || dx_ieq(e->name, "SWITCH") ||
            dx_ieq(e->name, "MAX") || dx_ieq(e->name, "MIN") || dx_ieq(e->name, "ABS")) {
            for (i = 0; i < e->nargs; i++) {
                int di;
                dxg_sign(e->args[i], var, &di, m);
                if (di) { *dep = 1; return 0; }
            }
            *dep = 0;
            return 0;
        }
        for (i = 0; i < e->nargs; i++) {
            int di, si = dxg_sign(e->args[i], var, &di, m);
            if (!di) continue;
            if (!any) { sign = si; any = 1; }
            else if (si != sign) sign = 0;
        }
        *dep = any;
        return sign;
    }
    default: *dep = 0; return 0;
    }
}

static char dxg_type(const DxModel *m, const char *name) {
    char t = 0;
    int i;
    for (i = 0; i < m->neqns; i++) {
        const DxEqn *e = &m->eqns[i];
        char nt;
        if (!dx_ieq(e->target, name)) continue;
        nt = e->mode == 'L' ? 'L' : e->mode == 'R' ? 'R' : e->mode == 'A' ? 'A' :
             e->mode == 'S' ? 'S' : e->mode == 'N' ? 'I' : e->mode == 'C' ? 'C' : 'V';
        if (nt == 'L') return 'L';
        if (nt == 'R' && t != 'L') t = 'R';
        else if (nt == 'A' && t != 'R' && t != 'L') t = 'A';
        else if (nt == 'S' && !t) t = 'S';
        else if (nt == 'I' && !t) t = 'I';
        else if (nt == 'C' && !t) t = 'C';
    }
    if (!t) {
        for (i = 0; i < m->ntables; i++)
            if (dx_ieq(m->tables[i].name, name)) return 'T';
        t = 'V';
    }
    return t;
}

static void dxg_edge(Dxg *x, int from, int to, int sign) {
    int i;
    for (i = 0; i < x->nedges; i++) {
        if (x->edges[i].from == from && x->edges[i].to == to) {
            if (x->edges[i].sign != sign) x->edges[i].sign = 0;
            return;
        }
    }
    if (x->nedges == x->ecap) {
        x->ecap = x->ecap ? x->ecap * 2 : 64;
        x->edges = (DxgEdge *)realloc(x->edges, (size_t)x->ecap * sizeof *x->edges);
        if (!x->edges) cf_die(0, "dynamo: out of memory");
    }
    x->edges[x->nedges].from = from;
    x->edges[x->nedges].to = to;
    x->edges[x->nedges].sign = sign;
    x->nedges++;
}

static void dxg_build(Dxg *x, const DxModel *m) {
    int i, k;
    memset(x, 0, sizeof *x);
    x->g.m = m;
    for (i = 0; i < m->neqns; i++) {
        dx_var_add(&x->g, m->eqns[i].target);
        dxg_refs(m->eqns[i].rhs, dxg_add_var, &x->g);
    }
    for (i = 0; i < x->g.nvars; i++) {
        x->type[i] = dxg_type(m, x->g.vars[i].name);
        x->hidden[i] = x->type[i] == 'C' || x->type[i] == 'T';
        x->sector[i] = -1;
    }
    for (i = 0; i < m->neqns; i++) {
        int to = dx_var_lookup(&x->g, m->eqns[i].target);
        if (to >= 0 && x->sector[to] < 0) x->sector[to] = m->eqns[i].sector;
    }
    for (i = 0; i < x->g.nvars; i++) if (x->sector[i] < 0) x->sector[i] = 0;
    if (cf_dynamo_sector) {
        char sel[128];
        size_t q;
        for (q = 0; cf_dynamo_sector[q] && q + 1 < sizeof sel; q++)
            sel[q] = (char)toupper((unsigned char)cf_dynamo_sector[q]);
        sel[q] = 0;
        for (i = 0; i < x->g.nvars; i++) {
            const char *sn = g_nsectors ? g_sector_name[x->sector[i]] : "MODEL";
            if (!strstr(sn, sel)) x->hidden[i] = 1;
        }
    }
    for (i = 0; i < m->neqns; i++) {
        int to = dx_var_lookup(&x->g, m->eqns[i].target);
        DxgNames nn;
        nn.n = 0;
        dxg_refs(m->eqns[i].rhs, dxg_add_name, &nn);
        for (k = 0; k < nn.n; k++) {
            int from = dx_var_lookup(&x->g, nn.names[k]);
            int dep = 0;
            int sign;
            if (from >= 0 && x->hidden[from]) continue;   /* constants are edge values, not nodes */
            if (to >= 0 && x->hidden[to]) continue;
            sign = dxg_sign(m->eqns[i].rhs, nn.names[k], &dep, m);
            dxg_edge(x, from, to, dep ? sign : 0);
        }
    }
}

static void dxg_text(MicroBuf *b, int cx, int cy, const char *name) {
    size_t n = strlen(name);
    if (n <= 12) {
        mb_printf(b, "<text x=\"%d\" y=\"%d\" font-size=\"9\" text-anchor=\"middle\">", cx, cy + 3);
        dxg_xml(b, name);
        mb_puts(b, "</text>\n");
    } else {
        char a[16], c[16];
        snprintf(a, sizeof a, "%.12s", name);
        snprintf(c, sizeof c, "%.12s", name + 12);
        mb_printf(b, "<text x=\"%d\" y=\"%d\" font-size=\"9\" text-anchor=\"middle\">", cx, cy - 2);
        dxg_xml(b, a);
        mb_puts(b, "</text>\n");
        mb_printf(b, "<text x=\"%d\" y=\"%d\" font-size=\"9\" text-anchor=\"middle\">", cx, cy + 9);
        dxg_xml(b, c);
        mb_puts(b, "</text>\n");
    }
}

static int dxg_bary_cmp(const void *pa, const void *pb);

static double *dxg_bary;
static int dxg_bary_cmp(const void *pa, const void *pb) {
    int a = *(const int *)pa, b = *(const int *)pb;
    if (dxg_bary[a] < dxg_bary[b]) return -1;
    if (dxg_bary[a] > dxg_bary[b]) return 1;
    return a - b;
}

static void dxg_dfs(Dxg *x, int u, int *state, char *is_back) {
    int i;
    state[u] = 1;
    for (i = 0; i < x->nedges; i++) {
        int v;
        if (x->edges[i].from != u) continue;
        v = x->edges[i].to;
        if (v < 0) continue;
        if (state[v] == 1) is_back[i] = 1;
        else if (state[v] == 0) dxg_dfs(x, v, state, is_back);
    }
    state[u] = 2;
}

static void dxg_emit_graph(DxModel *m, const char *title, const char *runid, const char *path) {
    Dxg x;
    int n, i, k, iter, maxr = 0;
    int *rank, *pos, *order;
    int **layers, *lcount;
    int *nx, *ny;
    int colw = 150, rowh = 44, margin = 40;
    int maxcnt = 1, W, H;
    MicroBuf svg;
    FILE *f;
    static const char *sector_fill[] = {
        "#e8f0fe", "#e6f4ea", "#fff4e5", "#fce8e6", "#f3e8fd",
        "#e0f7fa", "#f9fbe7", "#fbe9e7", "#e8eaf6", "#f1f8e9",
        "#fce4ec", "#e3f2fd", "#efebe9", "#e0f2f1", "#fffde7", "#f3e5f5"
    };

    dxg_build(&x, m);
    n = x.g.nvars;
    if (n == 0) return;
    rank = (int *)dx_mem((size_t)n * sizeof(int));
    {
        int *state = (int *)dx_mem((size_t)n * sizeof(int));
        char *is_back = (char *)dx_mem((size_t)(x.nedges + 1));
        for (i = 0; i < n; i++)
            if (!state[i]) dxg_dfs(&x, i, state, is_back);
        for (iter = 0; iter < n; iter++) {
            int changed = 0;
            for (i = 0; i < x.nedges; i++) {
                int u, v;
                if (is_back[i]) continue;
                u = x.edges[i].from;
                v = x.edges[i].to;
                if (u < 0 || v < 0 || u == v) continue;
                if (rank[u] + 1 < n && rank[v] < rank[u] + 1) { rank[v] = rank[u] + 1; changed = 1; }
            }
            if (!changed) break;
        }
        free(state);
        free(is_back);
    }
    for (i = 0; i < n; i++) if (!x.hidden[i] && rank[i] > maxr) maxr = rank[i];
    layers = (int **)dx_mem((size_t)(maxr + 1) * sizeof(int *));
    lcount = (int *)dx_mem((size_t)(maxr + 1) * sizeof(int));
    for (i = 0; i < n; i++) if (!x.hidden[i]) lcount[rank[i]]++;
    for (k = 0; k <= maxr; k++) {
        layers[k] = (int *)dx_mem((size_t)(lcount[k] + 1) * sizeof(int));
        lcount[k] = 0;
    }
    for (i = 0; i < n; i++) if (!x.hidden[i]) layers[rank[i]][lcount[rank[i]]++] = i;
    for (k = 0; k <= maxr; k++) if (lcount[k] > maxcnt) maxcnt = lcount[k];

    /* crossing reduction: barycenter sweeps */
    pos = (int *)dx_mem((size_t)n * sizeof(int));
    dxg_bary = (double *)dx_mem((size_t)n * sizeof(double));
    for (k = 0; k <= maxr; k++)
        for (i = 0; i < lcount[k]; i++) pos[layers[k][i]] = i;
    for (iter = 0; iter < 4; iter++) {
        int r;
        for (r = 1; r <= maxr; r++) {
            for (i = 0; i < lcount[r]; i++) {
                int v = layers[r][i], cnt = 0;
                double sum = 0;
                for (k = 0; k < x.nedges; k++) {
                    if (x.edges[k].to != v) continue;
                    if (rank[x.edges[k].from] == r - 1) { sum += pos[x.edges[k].from]; cnt++; }
                }
                dxg_bary[v] = cnt ? sum / cnt : (double)i;
            }
            qsort(layers[r], (size_t)lcount[r], sizeof(int), dxg_bary_cmp);
            for (i = 0; i < lcount[r]; i++) pos[layers[r][i]] = i;
        }
        for (r = maxr - 1; r >= 0; r--) {
            for (i = 0; i < lcount[r]; i++) {
                int v = layers[r][i], cnt = 0;
                double sum = 0;
                for (k = 0; k < x.nedges; k++) {
                    if (x.edges[k].from != v) continue;
                    if (rank[x.edges[k].to] == r + 1) { sum += pos[x.edges[k].to]; cnt++; }
                }
                dxg_bary[v] = cnt ? sum / cnt : (double)i;
            }
            qsort(layers[r], (size_t)lcount[r], sizeof(int), dxg_bary_cmp);
            for (i = 0; i < lcount[r]; i++) pos[layers[r][i]] = i;
        }
    }

    nx = (int *)dx_mem((size_t)n * sizeof(int));
    ny = (int *)dx_mem((size_t)n * sizeof(int));
    for (k = 0; k <= maxr; k++) {
        int off = (maxcnt - lcount[k]) / 2;
        for (i = 0; i < lcount[k]; i++) {
            nx[layers[k][i]] = margin + k * colw;
            ny[layers[k][i]] = margin + 70 + (off + i) * rowh;
        }
    }
    W = margin * 2 + (maxr + 1) * colw;
    H = margin * 2 + 70 + maxcnt * rowh + 30;

    mb_init(&svg);
    mb_printf(&svg, "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"%d\" height=\"%d\" font-family=\"monospace\">\n", W, H);
    mb_puts(&svg, "<rect width=\"100%\" height=\"100%\" fill=\"#ffffff\"/>\n");
    mb_printf(&svg, "<text x=\"%d\" y=\"24\" font-size=\"15\" font-weight=\"bold\">", margin);
    dxg_xml(&svg, title && title[0] ? title : "DYNAMO model");
    mb_puts(&svg, "</text>\n");
    if (runid && runid[0]) {
        mb_printf(&svg, "<text x=\"%d\" y=\"40\" font-size=\"11\" fill=\"#444\">run: ", margin);
        dxg_xml(&svg, runid);
        mb_puts(&svg, "</text>\n");
    }

    /* edges first so nodes cover them */
    for (i = 0; i < x.nedges; i++) {
        int u = x.edges[i].from, v = x.edges[i].to;
        int x1, y1, x2, y2;
        int solid;
        if (u < 0 || v < 0 || u == v) continue;
        x1 = nx[u] + 110;
        y1 = ny[u] + 13;
        x2 = nx[v];
        y2 = ny[v] + 13;
        solid = x.type[u] == 'R' && x.type[v] == 'L';
        mb_puts(&svg, "<polyline fill=\"none\" stroke=\"#666\" stroke-width=\"1\"");
        if (!solid) mb_puts(&svg, " stroke-dasharray=\"3,2\"");
        mb_puts(&svg, " points=\"");
        if (x2 > x1) {
            int xm = (x1 + x2) / 2;
            mb_printf(&svg, "%d,%d %d,%d %d,%d %d,%d", x1, y1, xm, y1, xm, y2, x2 - 5, y2);
        } else {
            int yd = (y1 > y2 ? y1 : y2) + 22;
            mb_printf(&svg, "%d,%d %d,%d %d,%d %d,%d %d,%d", x1, y1, x1 + 14, y1, x1 + 14, yd, x2 - 14, yd, x2 - 14, y2);
            mb_printf(&svg, " %d,%d", x2 - 5, y2);
        }
        mb_puts(&svg, "\"/>\n");
        mb_printf(&svg, "<polygon fill=\"#666\" points=\"%d,%d %d,%d %d,%d\"/>\n",
                  x2, y2, x2 - 7, y2 - 3, x2 - 7, y2 + 3);
        if (x.edges[i].sign != 0) {
            mb_printf(&svg, "<text x=\"%d\" y=\"%d\" font-size=\"9\" fill=\"#c00\">%c</text>\n",
                      x2 - 9, y2 - 4, x.edges[i].sign > 0 ? '+' : '-');
        }
    }

    /* nodes */
    for (i = 0; i < n; i++) {
        int xn, yn;
        const char *fill;
        if (x.hidden[i]) continue;
        xn = nx[i];
        yn = ny[i];
        fill = sector_fill[(unsigned)x.sector[i] % 16];
        switch (x.type[i]) {
        case 'L':
            mb_printf(&svg, "<rect x=\"%d\" y=\"%d\" width=\"110\" height=\"26\" fill=\"%s\" stroke=\"#222\" stroke-width=\"2\"/>\n", xn, yn, fill);
            break;
        case 'R':
            mb_printf(&svg, "<ellipse cx=\"%d\" cy=\"%d\" rx=\"55\" ry=\"13\" fill=\"%s\" stroke=\"#222\"/>\n", xn + 55, yn + 13, fill);
            break;
        case 'A':
            mb_printf(&svg, "<polygon points=\"%d,%d %d,%d %d,%d %d,%d\" fill=\"%s\" stroke=\"#222\"/>\n",
                      xn + 7, yn, xn + 110, yn, xn + 103, yn + 26, xn, yn + 26, fill);
            break;
        case 'T':
            mb_printf(&svg, "<polygon points=\"%d,%d %d,%d %d,%d %d,%d %d,%d %d,%d\" fill=\"%s\" stroke=\"#222\"/>\n",
                      xn + 14, yn, xn + 96, yn, xn + 110, yn + 13, xn + 96, yn + 26, xn + 14, yn + 26, xn, yn + 13, fill);
            break;
        case 'C':
        case 'V':
            mb_printf(&svg, "<rect x=\"%d\" y=\"%d\" width=\"110\" height=\"26\" fill=\"none\" stroke=\"#bbb\" stroke-dasharray=\"2,2\"/>\n", xn, yn);
            break;
        case 'S':
            mb_printf(&svg, "<rect x=\"%d\" y=\"%d\" width=\"110\" height=\"26\" fill=\"%s\" stroke=\"#222\" stroke-dasharray=\"4,2\"/>\n", xn, yn, fill);
            break;
        default:
            mb_printf(&svg, "<rect x=\"%d\" y=\"%d\" width=\"110\" height=\"26\" rx=\"8\" fill=\"%s\" stroke=\"#222\"/>\n", xn, yn, fill);
            break;
        }
        dxg_text(&svg, xn + 55, yn + 13, x.g.vars[i].name);
    }

    /* sector legend */
    {
        int y = H - 18;
        int xx = margin;
        int ns = g_nsectors ? g_nsectors : 1;
        for (k = 0; k < ns && k < 16; k++) {
            const char *nm = g_nsectors ? g_sector_name[k] : "MODEL";
            mb_printf(&svg, "<rect x=\"%d\" y=\"%d\" width=\"10\" height=\"10\" fill=\"%s\" stroke=\"#888\"/>\n",
                      xx, y - 9, sector_fill[k % 16]);
            mb_printf(&svg, "<text x=\"%d\" y=\"%d\" font-size=\"10\">", xx + 14, y);
            dxg_xml(&svg, nm);
            mb_puts(&svg, "</text>\n");
            xx += 30 + (int)strlen(nm) * 6;
        }
    }
    mb_puts(&svg, "</svg>\n");

    f = fopen(path, "w");
    if (f) {
        fputs(svg.data, f);
        fclose(f);
    }
    mb_free(&svg);
    free(rank); free(pos); free(dxg_bary); free(nx); free(ny);
    for (k = 0; k <= maxr; k++) free(layers[k]);
    free(layers); free(lcount);
    free(x.edges);
}

/* ------------------------------------------------------------------ */
/* entry point                                                        */
/* ------------------------------------------------------------------ */

static void dx_reset(void) {
    dx_model_init(&g_cur);
    g_nstack = 0;
    g_nruns = 0;
    g_edit = 0;
    g_title[0] = 0;
    g_nsectors = 0;
    g_sector = 0;
}

static void dx_cleanup(void) {
    int i;
    dx_model_free(&g_cur);
    for (i = 0; i < g_nstack; i++) dx_model_free(&g_stack[i]);
    for (i = 0; i < g_nruns; i++) dx_model_free(&g_runs[i]);
}

static void dx_process_text(const char *src, int depth);

void dx_include_file(const char *name, int line) {
    char path[2048];
    char dir[1024];
    char *nm = dx_dup(name);
    char *t = dx_trim(nm);
    size_t n = strlen(t);
    char *buf;
    long len;
    FILE *f;

    if (n >= 2 && ((t[0] == '"' && t[n - 1] == '"') || (t[0] == '\'' && t[n - 1] == '\''))) {
        t[n - 1] = 0;
        t++;
    }
    if (t[0] == '/') snprintf(path, sizeof path, "%s", t);
    else snprintf(path, sizeof path, "%s/%s", g_source_dir[0] ? g_source_dir : ".", t);
    f = cf_safe_fopen(path);
    if (!f) {
        /* the deck is uppercased while parsing; retry the name in lower case */
        char alt[2048];
        char *q;
        snprintf(alt, sizeof alt, "%s", path);
        for (q = alt; *q; q++) *q = (char)tolower((unsigned char)*q);
        f = cf_safe_fopen(alt);
        if (f) snprintf(path, sizeof path, "%s", alt);
    }
    free(nm);
    if (!f) cf_die(line, "dynamo: cannot include '%s'", path);
    fseek(f, 0, SEEK_END);
    len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len < 0) { fclose(f); cf_die(line, "dynamo: cannot read '%s'", path); }
    buf = (char *)dx_mem((size_t)len + 1);
    if (fread(buf, 1, (size_t)len, f) != (size_t)len) { fclose(f); free(buf); cf_die(line, "dynamo: short read on '%s'", path); }
    fclose(f);
    buf[len] = 0;

    /* process the included file relative to its own directory */
    snprintf(dir, sizeof dir, "%s", g_source_dir);
    {
        char *slash = strrchr(path, '/');
        if (slash) {
            size_t k = (size_t)(slash - path);
            if (k >= sizeof g_source_dir) k = sizeof g_source_dir - 1;
            memcpy(g_source_dir, path, k);
            g_source_dir[k] = 0;
        } else {
            snprintf(g_source_dir, sizeof g_source_dir, ".");
        }
    }
    dx_process_text(buf, 1);
    snprintf(g_source_dir, sizeof g_source_dir, "%s", dir);
    free(buf);
}

static void dx_process_text(const char *src, int depth) {
    const char *p = src;
    int lineno = 0;
    MicroBuf pending;
    mb_init(&pending);

    if (depth > 8) cf_die(0, "dynamo: INCLUDE nested too deeply");
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        char *raw = dx_ndup(p, len);
        char *q;
        char *t;
        lineno++;
        for (q = raw; *q; q++) *q = (char)toupper((unsigned char)*q);
        t = dx_trim(raw);
        if (*t) {
            if (t[0] == 'X') {
                mb_puts(&pending, dx_trim(t + 1));
            } else {
                if (pending.len) {
                    dx_process_stmt(pending.data, lineno);
                    mb_free(&pending);
                    mb_init(&pending);
                }
                mb_puts(&pending, t);
            }
        }
        free(raw);
        p = eol ? eol + 1 : p + len;
    }
    if (pending.len) dx_process_stmt(pending.data, lineno);
    mb_free(&pending);
}

void micro_dynamo_to_c(const char *src, const char *path, MicroBuf *out) {
    dx_reset();
    g_source_dir[0] = 0;
    if (path) {
        const char *slash = strrchr(path, '/');
        if (slash) {
            size_t n = (size_t)(slash - path);
            if (n >= sizeof g_source_dir) n = sizeof g_source_dir - 1;
            memcpy(g_source_dir, path, n);
            g_source_dir[n] = 0;
        } else {
            snprintf(g_source_dir, sizeof g_source_dir, ".");
        }
    }
    dx_process_text(src, 0);

    /* a deck without RUN cards is a single anonymous run */
    if (g_nruns == 0) {
        g_runs[0] = dx_model_clone(&g_cur);
        g_run_name[0][0] = 0;
        g_nruns = 1;
    }

    dx_emit_runtime(out);
    {
        int i;
        int emitted = 0;
        int selected[DX_MAX_RUNS];
        int any_exact = 0;
        char sel[128];
        sel[0] = 0;
        if (cf_dynamo_select) {
            size_t k;
            for (k = 0; cf_dynamo_select[k] && k + 1 < sizeof sel; k++)
                sel[k] = (char)toupper((unsigned char)cf_dynamo_select[k]);
            sel[k] = 0;
        }
        for (i = 0; i < g_nruns; i++)
            if (sel[0] && !strcmp(g_run_name[i], sel)) any_exact = 1;
        for (i = 0; i < g_nruns; i++)
            selected[i] = !sel[0] ||
                (any_exact ? !strcmp(g_run_name[i], sel) : strstr(g_run_name[i], sel) != NULL);
        for (i = 0; i < g_nruns; i++) {
            if (!selected[i]) continue;
            dx_gen_run(out, i);
            if (cf_dynamo_graph) {
                char slug[160], path[512];
                dxg_slug(slug, sizeof slug, g_run_name[i]);
                snprintf(path, sizeof path, "%s_%s.svg", cf_dynamo_graph, slug);
                dxg_emit_graph(&g_runs[i], g_title, g_run_name[i], path);
            }
            emitted++;
        }
        if (!emitted) {
            MicroBuf names;
            mb_init(&names);
            for (i = 0; i < g_nruns; i++)
                mb_printf(&names, "%s'%s'", i ? ", " : "", g_run_name[i]);
            cf_die(0, "dynamo: no run matches '%s' (runs: %s)", cf_dynamo_select, names.data);
        }
        mb_puts(out, "int main(void) {\n");
        if (g_cf.target_arch != ARCH_WASM)
            mb_puts(out, "    _dx_csv = getenv(\"CF_DYNAMO_CSV\") != NULL;\n");
        for (i = 0; i < g_nruns; i++) {
            if (!selected[i]) continue;
            mb_printf(out, "    run_%d();\n", i);
        }
        mb_puts(out, "    return 0;\n}\n");
    }
    dx_cleanup();
    if (cf_safe_getenv("CF_DYNAMO_DUMP")) fputs(out->data, stderr);
}
