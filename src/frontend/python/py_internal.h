#ifndef CF_PYTHON_INTERNAL_H
#define CF_PYTHON_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    PY_TOK_EOF = 0,
    PY_TOK_NEWLINE,
    PY_TOK_INDENT,
    PY_TOK_DEDENT,
    PY_TOK_IDENT,
    PY_TOK_INT,
    PY_TOK_FLOAT,
    PY_TOK_STR,
    PY_TOK_LPAREN,
    PY_TOK_RPAREN,
    PY_TOK_LBRACKET,
    PY_TOK_RBRACKET,
    PY_TOK_LBRACE,
    PY_TOK_RBRACE,
    PY_TOK_COLON,
    PY_TOK_COMMA,
    PY_TOK_DOT,
    PY_TOK_ARROW,
    PY_TOK_PLUS,
    PY_TOK_MINUS,
    PY_TOK_STAR,
    PY_TOK_SLASH,
    PY_TOK_DBLSLASH,
    PY_TOK_PERCENT,
    PY_TOK_DBLSTAR,
    PY_TOK_AMP,
    PY_TOK_PIPE,
    PY_TOK_CARET,
    PY_TOK_TILDE,
    PY_TOK_LSHIFT,
    PY_TOK_RSHIFT,
    PY_TOK_EQ,
    PY_TOK_PLUSEQ,
    PY_TOK_MINUSEQ,
    PY_TOK_STAREQ,
    PY_TOK_DBLSTAREQ,
    PY_TOK_SLASHEQ,
    PY_TOK_DBLSLASHEQ,
    PY_TOK_PERCENTEQ,
    PY_TOK_AMPEQ,
    PY_TOK_PIPEEQ,
    PY_TOK_CARETEQ,
    PY_TOK_LSHIFTEQ,
    PY_TOK_RSHIFTEQ,
    PY_TOK_EQEQ,
    PY_TOK_NEQ,
    PY_TOK_LT,
    PY_TOK_LE,
    PY_TOK_GT,
    PY_TOK_GE,
    PY_TOK_KW_DEF,
    PY_TOK_KW_RETURN,
    PY_TOK_KW_IF,
    PY_TOK_KW_ELIF,
    PY_TOK_KW_ELSE,
    PY_TOK_KW_WHILE,
    PY_TOK_KW_FOR,
    PY_TOK_KW_IN,
    PY_TOK_KW_BREAK,
    PY_TOK_KW_CONTINUE,
    PY_TOK_KW_PASS,
    PY_TOK_KW_AND,
    PY_TOK_KW_OR,
    PY_TOK_KW_NOT,
    PY_TOK_KW_TRUE,
    PY_TOK_KW_FALSE,
    PY_TOK_KW_NONE,
    PY_TOK_KW_ASSERT,
    PY_TOK_KW_IMPORT,
    PY_TOK_KW_FROM,
    PY_TOK_KW_AS,
    PY_TOK_KW_NONLOCAL,
    PY_TOK_KW_GLOBAL,
    PY_TOK_KW_LAMBDA,
    PY_TOK_KW_CLASS,
    PY_TOK_KW_YIELD,
    PY_TOK_KW_TRY,
    PY_TOK_KW_EXCEPT,
    PY_TOK_KW_FINALLY,
    PY_TOK_KW_RAISE,
    PY_TOK_KW_WITH,
    PY_TOK_AT
} PyTokKind;

typedef struct {
    PyTokKind kind;
    const char *text;
    size_t len;
    char *str_val; /* unescaped string literal if PY_TOK_STR */
    size_t str_len;
    int64_t int_val;
    double float_val;
    int line;
    int col;
} PyToken;

typedef struct {
    PyToken *items;
    size_t count;
    size_t cap;
} PyTokenVec;

typedef enum {
    PY_EXPR_INT = 0,
    PY_EXPR_FLOAT,
    PY_EXPR_BOOL,
    PY_EXPR_NONE,
    PY_EXPR_STR,
    PY_EXPR_IDENT,
    PY_EXPR_UNARY,
    PY_EXPR_BIN,
    PY_EXPR_CMP,
    PY_EXPR_BOOLOP,
    PY_EXPR_TERNARY,
    PY_EXPR_CALL,
    PY_EXPR_ATTR,
    PY_EXPR_LIST,
    PY_EXPR_DICT,
    PY_EXPR_SET,
    PY_EXPR_LISTCOMP,
    PY_EXPR_INDEX,
    PY_EXPR_SLICE,
    PY_EXPR_LAMBDA,
    PY_EXPR_YIELD
} PyExprKind;

typedef struct PyExpr PyExpr;
typedef struct PyStmt PyStmt;

struct PyExpr {
    PyExprKind kind;
    int line;
    int col;
    int op; /* PyTokKind */
    int64_t int_val;
    double float_val;
    char *str_val;
    size_t str_len;
    char *name;
    PyExpr *a;
    PyExpr *b;
    PyExpr *c;
    PyExpr **args;
    char **arg_names;   /* optional keyword arg names for PY_EXPR_CALL */
    size_t arg_count;
    char **params;      /* for PY_EXPR_LAMBDA */
    size_t param_count;
};

typedef enum {
    PY_STMT_EXPR = 0,
    PY_STMT_ASSIGN,
    PY_STMT_TUPLE_ASSIGN,
    PY_STMT_AUG_ASSIGN,
    PY_STMT_INDEX_ASSIGN,
    PY_STMT_ATTR_ASSIGN,
    PY_STMT_RETURN,
    PY_STMT_YIELD,
    PY_STMT_IF,
    PY_STMT_WHILE,
    PY_STMT_FOR_RANGE,
    PY_STMT_FOR_ITER,
    PY_STMT_BREAK,
    PY_STMT_CONTINUE,
    PY_STMT_PASS,
    PY_STMT_ASSERT,
    PY_STMT_DEF,
    PY_STMT_CLASS,
    PY_STMT_TRY,
    PY_STMT_RAISE,
    PY_STMT_WITH,
    PY_STMT_NONLOCAL,
    PY_STMT_GLOBAL,
    PY_STMT_IMPORT,
    PY_STMT_FROM_IMPORT
} PyStmtKind;

enum {
    PY_DEC_STATICMETHOD = 1u,
    PY_DEC_CLASSMETHOD  = 2u,
    PY_DEC_PROPERTY     = 4u,
    PY_DEC_SETTER       = 8u,
    PY_DEC_HW           = 16u,
    PY_DEC_CF_EXTERN    = 32u,
    PY_DEC_CF_EXPORT    = 64u
};

typedef struct {
    PyExpr *cond;
    PyStmt **body;
    size_t body_count;
} PyBranch;

typedef struct {
    char *name;
    char *alias;
} PyImportItem;

struct PyStmt {
    PyStmtKind kind;
    int line;
    int col;
    int op;
    char *name;
    char *alias;
    PyExpr *expr;
    PyExpr *expr2;
    PyExpr *expr3;
    PyBranch *branches;
    size_t branch_count;
    PyStmt **else_body;
    size_t else_count;
    char **params;
    size_t param_count;
    PyExpr **defaults;      /* length == param_count; NULL entries have no default */
    uint32_t param_float_mask; /* bit i set if param i is annotated ': float' */
    uint8_t param_widths[32];  /* 0 = default, or 8/16/32/64 for ': i8'/'i16'/'i32'/'i64' */
    uint8_t ret_is_float;      /* 1 if return is annotated '-> float' */
    uint8_t ret_width;         /* 0 = default, or 8/16/32/64 for '-> i8'/'i16'/'i32'/'i64' */
    uint8_t dec_flags;      /* PY_DEC_* bitmask */
    bool is_generator;      /* true if body contains yield */
    PyImportItem *imports;
    size_t import_count;
};

typedef struct PyModule {
    char *mod_name;      /* normalized identifier, e.g. "py_math" or "__main__" */
    char *path;          /* source file path */
    char *pkg_root;      /* package root directory if known */
    bool is_root;
    PyStmt **stmts;
    size_t stmt_count;
    size_t stmt_cap;
    PyImportItem *mod_aliases; /* alias -> real module name */
    size_t mod_alias_count;
    struct {
        char *local_name;
        char *target_mod;
        char *target_sym;
    } *sym_imports;
    size_t sym_import_count;
} PyModule;

typedef struct {
    char *name;
    char *source_path;
    char *pkg_root;
} PyGraphEntry;

typedef struct {
    PyModule *mods[64];
    size_t mod_count;
    PyGraphEntry *graph;
    size_t graph_count;
    char *root_name;
    bool test_mode;
} PyProgram;

/* Lexer */
void py_lex(const char *source, const char *path, PyTokenVec *out);
void py_tokens_free(PyTokenVec *tv);

/* Parser & Module graph */
void py_load_pkg_graph(PyProgram *prog, const char *graph_path);
PyModule *py_parse_module(PyProgram *prog, const char *mod_name,
                          const char *source, const char *path,
                          const char *pkg_root, bool is_root);
void py_program_free(PyProgram *prog);

/* Direct IR lowering */
extern uint32_t g_cf_py_core_groups;
uint32_t py_scan_core_groups(PyProgram *prog);
void py_lower_program(PyProgram *prog, const char *path, int64_t start_ns);

/* CLI setters */
void python_set_pkg_graph_path(const char *path);
void python_set_test_mode(int enabled);

#endif
