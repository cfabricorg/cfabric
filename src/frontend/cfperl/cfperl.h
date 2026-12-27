#ifndef CF_CFPERL_INTERNAL_H
#define CF_CFPERL_INTERNAL_H

#include "cfabric_ir.h"
#include "cf_str.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define MPL_MAX_FUNCS   256
#define MPL_MAX_VARS    128
#define MPL_MAX_ARGS     32
#define MPL_IS(s, lit) cf_str_eq((s), CF_STR_LIT(lit))

/* --- tokens --------------------------------------------------------------- */

typedef enum {
    MPL_T_EOF = 0,
    MPL_T_NUM,
    MPL_T_REAL,
    MPL_T_SHELL,
    MPL_T_STR,
    MPL_T_ID,
    MPL_T_SYM,
    MPL_T_KW
} MplTokKind;

typedef struct {
    MplTokKind kind;
    bool interpolate;
    int line;
    int64_t num;
    CfStr text;
} MplTok;

typedef struct MplExtern {
    struct MplExtern *next;
    CfStr name;
    CType result;
    CType *params;
    unsigned arity;
    int line;
} MplExtern;

typedef struct {
    MplExtern *externs;
    StructDef *records;
    unsigned nrecords;
    const char *start, *next, *end;
    int line;
    bool dynamic, stored_text, needs_numeric, objects;
    CfStr parallel;
    CfStr package;
    MplTok t;
} MplLex;

/* --- AST ------------------------------------------------------------------ */

typedef enum {
    MPL_E_NUM, MPL_E_STR, MPL_E_VAR, MPL_E_OP, MPL_E_CALL,
    MPL_E_UNARY, MPL_E_TERNARY, MPL_E_ASSIGN, MPL_E_LIST, MPL_E_INCDEC,
    MPL_E_READ, MPL_E_MATCH, MPL_E_READDIR, MPL_E_INDEX, MPL_E_REAL, MPL_E_FIELD,
    MPL_E_METHOD, MPL_E_HASHREF, MPL_E_EXTERN
} MplExprKind;

enum { MPL_RE_FOLD = 1, MPL_RE_NEGATE = 2, MPL_RE_DFA = 4 };

typedef struct MplExpr MplExpr;
struct MplExpr {
    MplExprKind kind;
    int line;
    int64_t num;
    CfStr text;       /* borrowed name, operator or literal, decoded if escaped */
    MplExpr *a, *b, *c;
    MplExpr **args;
    unsigned nargs;
};

typedef enum {
    MPL_S_BLOCK, MPL_S_EXPR, MPL_S_IF, MPL_S_WHILE, MPL_S_FOR,
    MPL_S_SUB, MPL_S_RETURN, MPL_S_PRINT, MPL_S_DECL, MPL_S_LOOPCTRL, MPL_S_OPEN, MPL_S_CLOSE,
    MPL_S_OPENDIR, MPL_S_CLOSEDIR
} MplStmtKind;

typedef struct MplStmt MplStmt;
struct MplStmt {
    MplStmtKind kind;
    unsigned unit;
    CfStr package;
    int line;
    int decl_my;          /* for MPL_S_DECL */
    MplExpr *e;
    MplStmt **body;
    unsigned nbody;
    MplStmt **els;
    unsigned nels;
    CfStr text;
    CfStr handle;         /* optional stream for print or open/close */
    CfStr parallel;       /* optional worker limit on a private open */
    MplExpr *error;       /* open ... or die */
    CfStr *names;         /* MPL_S_DECL: every declared variable */
    unsigned nnames;
};

/* --- program -------------------------------------------------------------- */

typedef struct {
    CfStr name, package;
    unsigned unit;
    CfStr *params;
    unsigned nparams;
    bool inferred;
    MplStmt **body;
    unsigned nbody;
    int line;
} MplSub;

typedef struct {
    CfStr package;
    unsigned sub;
} MplImport;

typedef struct {
    MplExtern *externs;
    StructDef *records;
    unsigned nrecords;
    struct { CfStr name, parent; } bases[MPL_MAX_FUNCS];
    unsigned nbases;
    MplSub subs[MPL_MAX_FUNCS];
    unsigned nsubs;
    MplImport *imports;
    unsigned nimports;
    MplStmt **top;
    unsigned ntop;
    bool dynamic, threads, queues;
} MplProgram;

/* --- diagnostics ---------------------------------------------------------- */

void mpl_die(int line, const char *fmt, ...) __attribute__((noreturn));

/* --- lexer / parser ------------------------------------------------------- */

static inline MplExtern *mpl_external(MplExtern *head, CfStr name) {
    for (; head; head = head->next)
        if (cf_str_eq(head->name, name)) return head;
    return NULL;
}

void mpl_parse(CfStr source, const char *path, MplProgram *out);
unsigned mpl_sub_id(const MplProgram *p, CfStr package, CfStr name);
void *mpl_alloc(size_t bytes);
void mpl_release(void);

#endif /* CF_CFPERL_INTERNAL_H */
