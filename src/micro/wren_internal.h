#ifndef CF_MICRO_WREN_INTERNAL_H
#define CF_MICRO_WREN_INTERNAL_H

/*
 * MicroWren: a closed-world, statically resolved Wren subset.
 *
 * The frontend is deliberately split into a lexer, a parser and a static
 * semantic pass.  The hosted Wren VM and the Verilog backend need different
 * execution models, but they can share this source front end and its type
 * information.  Nothing in this file is part of the public compiler ABI.
 */

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

/* ---------------------------------------------------------------- arena -- */

typedef struct WChunk {
    struct WChunk *next;
    unsigned char *data;
    size_t used;
    size_t cap;
} WChunk;

typedef struct WArena {
    WChunk *head;
} WArena;

static void *w_alloc(WArena *a, size_t n) {
    if (n == 0) n = 1;
    n = (n + 15u) & ~(size_t)15u;
    WChunk *c = a->head;
    if (!c || c->used + n > c->cap) {
        size_t cap = n > 65536u ? n : 65536u;
        c = (WChunk *)malloc(sizeof(*c));
        if (!c) cf_die(0, "wren: out of memory");
        c->data = (unsigned char *)malloc(cap);
        if (!c->data) cf_die(0, "wren: out of memory");
        c->next = a->head;
        c->used = 0;
        c->cap = cap;
        a->head = c;
    }
    void *p = c->data + c->used;
    c->used += n;
    memset(p, 0, n);
    return p;
}

static char *w_strndup(WArena *a, const char *s, size_t n) {
    char *p = (char *)w_alloc(a, n + 1);
    if (n) memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

static char *w_strdup(WArena *a, const char *s) {
    return w_strndup(a, s, strlen(s));
}

static void *w_array_grow(WArena *a, const void *old, size_t oldn, size_t newn,
                          size_t elem) {
    void *p = w_alloc(a, newn * elem);
    if (old && oldn) memcpy(p, old, oldn * elem);
    return p;
}

static void w_arena_free(WArena *a) {
    WChunk *c = a->head;
    while (c) {
        WChunk *next = c->next;
        free(c->data);
        free(c);
        c = next;
    }
    a->head = NULL;
}

/* ---------------------------------------------------------------- types -- */

typedef struct WClass WClass;
typedef struct WMethod WMethod;
typedef struct WField WField;
typedef struct WLocal WLocal;
typedef struct WExpr WExpr;
typedef struct WStmt WStmt;
typedef struct WClosure WClosure;
typedef struct WUpval WUpval;
typedef struct WModule WModule;
typedef struct WImport WImport;

typedef enum {
    WT_UNKNOWN = 0,
    WT_VOID,
    WT_INT,
    WT_DOUBLE,
    WT_BOOL,
    WT_STRING,
    WT_CLASS
} WTypeKind;

typedef struct WType {
    WTypeKind kind;
    WClass *cls;
} WType;

static WType w_type_unknown(void) { WType t = {WT_UNKNOWN, NULL}; return t; }
static inline WType w_type_basic(WTypeKind k) { WType t = {k, NULL}; return t; }
static inline WType w_type_class(WClass *c) { WType t = {WT_CLASS, c}; return t; }

/* ------------------------------------------------------------- AST types -- */

struct WLocal {
    char *name;
    int id;
    WType type;
    int line, col;
    bool is_global;      /* native dynamic profile: module variable */
    int native_ty;       /* native numeric fast path: 0 none, 1 Num, 2 Bool */
    bool native_captured; /* native dynamic profile: lives in a heap cell */
    bool native_nongc;    /* value is statically number/bool/null only */
    bool native_defined;  /* module variable has reached its declaration */
    int native_first_use_line; /* first reference before module declaration */
    void *native_fn;      /* method/closure owning this local (NULL = top level) */
};

struct WField {
    char *name;
    WType type;
    int line, col;
    int slot;            /* native dynamic profile: instance field index */
};

typedef struct WParam {
    char *name;
    WLocal *local;
    int line, col;
} WParam;

typedef enum {
    WM_METHOD,
    WM_GETTER,
    WM_SETTER,
    WM_CTOR
} WMethodKind;

struct WMethod {
    char *name;
    WMethodKind kind;
    bool is_static;
    bool is_foreign;      /* native profile: foreign method declaration */
    WParam *params;
    int nparams;
    WStmt *body;
    WExpr *getter_expr;
    WType ret;
    int id;
    int line, col;
    WClass *owner;
    int native_sym;      /* native dynamic profile: runtime method symbol */
    bool native_numeric_fast; /* numeric method/getter has an unboxed body */
    bool native_midframe_guard; /* emitted fast body has mid-frame deopt guards */
    int native_const_getter;  /* shared literal-getter function id + 1 */
    void *native_bytecode;    /* generator-owned bytecode prototype */
    WExpr *native_attrs_map;  /* method attribute group map expression */
    bool saw_value_return;
    bool saw_any_return;
};

typedef struct WImportName {
    char *source_name;
    char *local_name;
    int native_import_index; /* index into importer module's WImport table */
    WLocal *local;           /* nested import local binding */
    WLocal *source_local;    /* resolved source slot for nested import */
} WImportName;

struct WImport {
    WModule *module;
    char *module_spec;
    char *source_name;
    char *local_name;
    WLocal *local;         /* importer module variable copy */
    WLocal *source_local;  /* exported variable slot in the source module */
    int line, col;
};

struct WModule {
    char *name;
    char *path;
    WStmt **top;
    int ntop, captop;
    WClass **classes;
    int nclasses, capclasses;
    WLocal **globals;
    int nglobals, capglobals;
    WImport *imports;
    int nimports, capimports;
    int state;            /* loader: 0 loading, 1 loaded */
    int native_id;        /* native profile: module init/state index */
    bool native_load_failed;    /* module source file was missing */
    bool native_compile_failed; /* module source failed to compile */
};

struct WUpval {
    WLocal *local;       /* immediate parent local, or NULL for parent upvalue */
    int parent_index;    /* parent closure's upvalue index when local is NULL */
};

struct WClosure {
    int id;
    int line, col;
    WParam *params;
    int nparams;
    WStmt *body;
    WClass *owner_class;
    WMethod *owner_method;
    WClosure *parent;    /* lexically enclosing closure, if any */
    void *native_parent_fn; /* enclosing method/closure/top-level function */
    WModule *native_module; /* module owning this closure */
    WUpval *upvals;
    int nupvals, capupvals;
    bool native_numeric_fast; /* numeric body has an unboxed fast path */
    bool native_midframe_guard; /* fast body emitted mid-frame deopt guards */
    bool native_fast_uses_fields; /* fast body reads/writes self fields */
    void *native_bytecode;  /* generator-owned bytecode prototype */
};

#define WRN_CLASS_NATIVE_RANDOM 1
#define WRN_CLASS_NATIVE_META 2

struct WClass {
    char *name;
    char *parent_name;
    WClass *parent;
    WModule *module;
    bool is_foreign;      /* explicit foreign class declaration */
    bool native_parent_nonclass; /* superclass expression is a non-class literal */
    bool native_parent_builtin;  /* superclass name is a built-in class */
    bool native_parent_sequence; /* user class inherits built-in Sequence */
    bool native_parent_dynamic;  /* superclass name is a module variable */
    bool native_nested;          /* class declared inside a block/function */
    WLocal *native_local;        /* local binding for a nested class */
    int native_kind;      /* native profile: optional/built-in synthetic class */
    int native_total_fields;
    int id;
    WMethod *methods;
    int nmethods, capmethods;
    WField *fields;
    int nfields, capfields;
    char **sfields;
    int nsfields, capsfields;
    WExpr *native_attrs_self;    /* class attribute group map expression */
    WExpr *native_attrs_methods; /* method attribute map expression */
    WLocal *native_attrs_local;  /* hidden global holding ClassAttributes */
    WLocal *native_export; /* native profile: runtime module variable for class value */
    WLocal *native_parent_slot; /* runtime slot holding inherited class value */
    int line, col;
};

typedef enum {
    WB_ADD, WB_SUB, WB_MUL, WB_DIV, WB_MOD,
    WB_BITAND, WB_BITOR, WB_BITXOR, WB_SHL, WB_SHR,
    WB_EQ, WB_NE, WB_LT, WB_LE, WB_GT, WB_GE,
    WB_AND, WB_OR, WB_IS, WB_RANGE, WB_RANGE_EXCL
} WBinOp;

typedef enum {
    WBC_NONE = 0,
    WBC_OBJECT,
    WBC_CLASS,
    WBC_SEQUENCE,
    WBC_NUM,
    WBC_STRING,
    WBC_BOOL,
    WBC_NULL,
    WBC_LIST,
    WBC_MAP,
    WBC_RANGE,
    WBC_FN,
    WBC_FIBER,
    WBC_SYSTEM,
    WBC_MAP_SEQUENCE,
    WBC_SKIP_SEQUENCE,
    WBC_TAKE_SEQUENCE,
    WBC_WHERE_SEQUENCE,
    WBC_MAP_KEY_SEQUENCE,
    WBC_MAP_VALUE_SEQUENCE,
    WBC_MAP_ENTRY,
    WBC_STRING_BYTE_SEQUENCE,
    WBC_STRING_CODEPOINT_SEQUENCE
} WBuiltinClass;

typedef enum {
    WU_NEG, WU_NOT, WU_BITNOT
} WUnOp;

typedef enum {
    WE_INT,
    WE_FLOAT,
    WE_BOOL,
    WE_STRING,
    WE_NULL,
    WE_THIS,
    WE_VAR,
    WE_FIELD,
    WE_ASSIGN,
    WE_COMPOUND,
    WE_BINARY,
    WE_UNARY,
    WE_TERNARY,
    WE_MEMBER,
    WE_CALL,
    WE_SUPER,
    WE_LIST,
    WE_MAP,
    WE_INDEX,
    WE_FN
} WExprKind;

typedef enum {
    WCALL_NONE = 0,
    WCALL_INSTANCE,
    WCALL_STATIC,
    WCALL_CTOR,
    WCALL_PRINT,
    WCALL_WRITE,
    WCALL_PRINTALL,
    WCALL_WRITEALL,
    WCALL_GC,
    WCALL_SUPER,
    WCALL_FN_NEW,
    WCALL_FIBER_NEW,
    WCALL_FIBER_YIELD,
    WCALL_FIBER_ABORT
} WCallKind;

struct WExpr {
    WExprKind kind;
    int line, col;
    WType type;
    size_t slen;          /* decoded string literal byte length */

    union {
        long long ival;
        double fval;
        bool bval;
        char *sval;
        char *name;
        struct { WExpr *target; WExpr *value; WBinOp op; bool compound; } assign;
        struct { WBinOp op; WExpr *left, *right; } binary;
        struct { WUnOp op; WExpr *operand; } unary;
        struct { WExpr *cond, *then_e, *else_e; } ternary;
        struct { WExpr *obj; char *name; } member;
        struct { WExpr *callee; WExpr **args; int nargs; } call;
        struct { WExpr **items; int count; } list;
        struct { WExpr **keys; WExpr **vals; int count; } map;
        struct { WExpr *obj; WExpr **indices; int nindices; } index;
        WClosure *fn;
    } as;

    /* Filled by semantic analysis.  Keeping the bindings on the node avoids
     * a second name lookup in code generation when locals shadow each other. */
    WLocal *local;
    WField *field;
    WMethod *method;
    WClass *class_ref;
    int builtin_class;   /* WBuiltinClass for a resolved built-in class value */
    WClass *static_field_owner; /* class scope owning a __static field */
    int static_field_slot;
    WExpr *receiver;
    WCallKind call_kind;
    int native_sym;      /* native dynamic profile: call/getter symbol */
    int native_ty;       /* native numeric fast path: 0 none, 1 Num, 2 Bool */
    int native_resume_pc; /* numeric deopt bytecode resume instruction index */
    bool upval_ref;      /* native dynamic profile: variable is a closure upvalue */
    bool parenthesized;  /* native profile: directly wrapped in grouping parentheses */
    int upval_index;
};

typedef enum {
    WS_BLOCK,
    WS_VAR,
    WS_EXPR,
    WS_IF,
    WS_WHILE,
    WS_FOR,
    WS_BREAK,
    WS_CONTINUE,
    WS_RETURN,
    WS_CLASS,
    WS_IMPORT
} WStmtKind;

struct WStmt {
    WStmtKind kind;
    int line, col;
    union {
        struct { WStmt **items; int n; } block;
        struct { WLocal *local; WExpr *init; } var;
        struct { WExpr *expr; } expr;
        struct { WExpr *cond; WStmt *then_s, *else_s; } ifs;
        struct { WExpr *cond; WStmt *body; } whiles;
        struct { WLocal *local; WExpr *start, *end; bool exclusive;
                 bool collection; WExpr *iterable; WStmt *body; } fors;
        WExpr *ret;
        WClass *cls;
        struct { char *module; WImportName *names; int nnames;
                 WModule *native_dep; bool nested; } import;
    } as;
    int native_src_slot;  /* numeric deopt for-loop range temp local slot */
    int native_it_slot;   /* numeric deopt for-loop iterator temp local slot */
    int native_end_line;  /* line of the closing brace for a block statement */
};

typedef struct WProgram {
    WStmt **top;
    int ntop, captop;
    WClass **classes;
    int nclasses, capclasses;
    int next_local_id;
    int next_method_id;
    int next_closure_id;
    int next_class_id;
    WClosure **closures;
    int nclosures, capclosures;
    WModule **modules;
    int nmodules, capmodules;
    WModule *root;        /* native profile: root module for runtime init */
} WProgram;

/* ---------------------------------------------------------------- lexer -- */

typedef enum {
    T_EOF = 0,
    T_IDENT,
    T_INT,
    T_FLOAT,
    T_STRING,
    T_CLASS,
    T_CONSTRUCT,
    T_STATIC,
    T_FOREIGN,
    T_VAR,
    T_IF,
    T_ELSE,
    T_WHILE,
    T_FOR,
    T_IN,
    T_BREAK,
    T_CONTINUE,
    T_RETURN,
    T_TRUE,
    T_FALSE,
    T_NULL,
    T_THIS,
    T_IS,
    T_IMPORT,
    T_LINE,
    T_HASH,
    T_LPAREN,
    T_RPAREN,
    T_LBRACE,
    T_RBRACE,
    T_LBRACKET,
    T_RBRACKET,
    T_COMMA,
    T_DOT,
    T_DOTDOT,
    T_DOTDOTDOT,
    T_COLON,
    T_QUESTION,
    T_SEMI,
    T_ASSIGN,
    T_PLUS_EQ,
    T_MINUS_EQ,
    T_STAR_EQ,
    T_SLASH_EQ,
    T_PERCENT_EQ,
    T_EQ,
    T_NE,
    T_LT,
    T_LE,
    T_GT,
    T_GE,
    T_PLUS,
    T_MINUS,
    T_STAR,
    T_SLASH,
    T_PERCENT,
    T_ANDAND,
    T_OROR,
    T_BANG,
    T_AMP,
    T_PIPE,
    T_CARET,
    T_TILDE,
    T_SHL,
    T_SHR
} WTokenKind;

typedef struct WToken {
    WTokenKind kind;
    const char *text;
    size_t len;
    int line, col;
    long long ival;
    double fval;
    char *sval;
    size_t slen;
} WToken;

typedef struct WLexer {
    WArena *arena;
    const char *src;
    size_t pos;
    size_t srclen;
    bool allow_interp;
    int line, col;
    WToken *tokens;
    int count, cap;
} WLexer;

/* --------------------------------------------------------------- parser -- */

typedef struct WParser {
    WArena *arena;
    WProgram *program;
    const WToken *tokens;
    int count;
    int pos;
    WClass *current_class;
    int loop_depth;
    int interp_depth;
    bool native_mode;    /* profile-aware parsing for --lang=wren-native */
} WParser;

/* --------------------------------------------------------------- sema --- */

typedef struct WScope {
    struct WScope *parent;
    WLocal **locals;
    int n, cap;
} WScope;

typedef struct WSema {
    WArena *arena;
    WProgram *program;
    WClass *current_class;
    WMethod *current_method;
    WScope *scope;
    int loop_depth;
    bool strict;
    bool changed;
    int pass;
    WLocal *ret_local;
    WStmt *top_block;
} WSema;

/* ------------------------------------------------------------- codegen --- */

typedef struct WCodegen {
    WArena *arena;
    WProgram *program;
    MicroBuf *out;
    WClass *current_class;
    WMethod *current_method;
    int tmp_id;
} WCodegen;

/* Internal entry points. */
static void w_lex(const char *src, WArena *arena, WToken **out_tokens, int *out_count, bool allow_interp, bool emit_lines);
static WProgram *w_parse_mode(const char *src, WArena *arena, bool native_mode);
static WProgram *w_parse(const char *src, WArena *arena);
#ifndef CF_WREN_NATIVE_ONLY
static void w_analyze(WProgram *program, WArena *arena);
static void w_emit_c(WProgram *program, WArena *arena, MicroBuf *out);
#endif

#endif /* CF_MICRO_WREN_INTERNAL_H */
