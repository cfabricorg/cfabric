#ifndef CF_MINIPERL_INTERNAL_H
#define CF_MINIPERL_INTERNAL_H

#include "cfabric_ir.h"
#include "cf_str.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define MPL_MAX_FUNCS   256
#define MPL_MAX_VARS    128
#define MPL_MAX_ARGS     32
#define MPL_MAX_STR    4096

/* --- tokens --------------------------------------------------------------- */

typedef enum {
    MPL_T_EOF = 0,
    MPL_T_NUM,
    MPL_T_STR,
    MPL_T_ID,
    MPL_T_SYM,
    MPL_T_KW
} MplTokKind;

typedef struct {
    MplTokKind kind;
    int line;
    int64_t num;
    char text[256];
    char str[MPL_MAX_STR];
} MplTok;

typedef struct {
    const char *src;
    size_t pos;
    int line;
    MplTok t;
} MplLex;

/* --- AST ------------------------------------------------------------------ */

typedef enum {
    MPL_E_NUM, MPL_E_STR, MPL_E_VAR, MPL_E_OP, MPL_E_CALL,
    MPL_E_UNARY, MPL_E_TERNARY, MPL_E_ASSIGN, MPL_E_LIST, MPL_E_INCDEC
} MplExprKind;

typedef struct MplExpr MplExpr;
struct MplExpr {
    MplExprKind kind;
    int line;
    int64_t num;
    char text[256];       /* var name, op, callee */
    char str[MPL_MAX_STR];
    MplExpr *a, *b, *c;
    MplExpr **args;
    unsigned nargs;
};

typedef enum {
    MPL_S_BLOCK, MPL_S_EXPR, MPL_S_IF, MPL_S_WHILE, MPL_S_FOR,
    MPL_S_SUB, MPL_S_RETURN, MPL_S_PRINT, MPL_S_DECL, MPL_S_LOOPCTRL
} MplStmtKind;

typedef struct MplStmt MplStmt;
struct MplStmt {
    MplStmtKind kind;
    int line;
    int decl_my;          /* for MPL_S_DECL */
    MplExpr *e, *e2, *e3;
    MplStmt **body;
    unsigned nbody;
    MplStmt **els;
    unsigned nels;
    char text[256];
    char **names;         /* MPL_S_DECL: every declared variable */
    unsigned nnames;
};

/* --- program -------------------------------------------------------------- */

typedef struct {
    char name[256];
    MplExpr **params;
    unsigned nparams;
    MplStmt **body;
    unsigned nbody;
    int line;
} MplSub;

typedef struct {
    MplSub subs[MPL_MAX_FUNCS];
    unsigned nsubs;
    MplStmt **top;
    unsigned ntop;
    const char *path;
    const char *src;
} MplProgram;

/* --- diagnostics ---------------------------------------------------------- */

void mpl_die(int line, const char *fmt, ...) __attribute__((noreturn));

/* --- lexer / parser ------------------------------------------------------- */

void mpl_lex(MplLex *lex, const char *src);
void mpl_parse(const char *source, const char *path, MplProgram *out);

#endif /* CF_MINIPERL_INTERNAL_H */
