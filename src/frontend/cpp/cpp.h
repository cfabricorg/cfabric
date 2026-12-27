/* C++ frontend (CF_FRONTEND_CPP): direct netlist-IR lowering.
 * Scope follows the manual subset first (types, iostream, control flow,
 * functions/overloads, arrays, pointers/references, struct/enum/union,
 * new/delete, C stdlib calls); class/templates/exceptions are diagnosed
 * as not-yet-supported rather than miscompiled. See docs/cpp.md. */
#ifndef CF_CPP_FRONTEND_H
#define CF_CPP_FRONTEND_H

#include "frontend/frontend.h"
#include "cfabric_ir.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

void cpp_compile_pipeline(const char *source, const char *path);

/* ---- shared types ---- */
#define CPP_MAX_DIMS 4
#define CPP_MAX_FIELDS 128
#define CPP_MAX_PARAMS 127

typedef struct CppType {
    uint16_t base;        /* IR BaseType of the element/scalar */
    uint8_t ptr;          /* pointer depth */
    uint8_t is_ref;       /* T& (lowered as a pointer) */
    uint8_t is_const;
    uint8_t is_auto;      /* deduced from the initializer at lowering */
    int32_t struct_id;    /* own-struct index or -1 */
    int32_t dims[CPP_MAX_DIMS];
    uint8_t ndims;
} CppType;

typedef struct CppField {
    char name[128];
    CppType type;
    uint32_t offset;
    uint32_t size;
} CppField;

typedef struct CppStruct {
    char name[128];
    CppField fields[CPP_MAX_FIELDS];
    int nfields;
    int method_ids[64];
    int nmethods;
    uint32_t size;
    uint32_t align;
    int ir_id;            /* TY_STRUCT_BASE + ir_id */
    bool is_union;
    bool is_vector;       /* builtin std::vector<vec_elem> */
    CppType vec_elem;
} CppStruct;

typedef struct CppConst {
    char name[192];
    int64_t value;
} CppConst;

/* expressions */
enum CppExprKind {
    CE_INT, CE_FLOAT, CE_CHAR, CE_STR, CE_IDENT, CE_BIN, CE_UN, CE_POST,
    CE_ASSIGN, CE_CALL, CE_INDEX, CE_MEMBER, CE_CAST, CE_TERN, CE_SIZEOF,
    CE_NEW, CE_DELETE, CE_SCOPE_IDENT, CE_INITLIST, CE_THIS
};

typedef struct CppExpr CppExpr;
struct CppExpr {
    int kind;
    int line;
    int op;               /* token op for CE_BIN/CE_UN/CE_POST/CE_ASSIGN */
    char name[192];       /* identifier / member / gathered string bytes */
    size_t slen;
    int64_t ival;
    double fval;
    bool is_float;
    CppType type;         /* cast target / sizeof target */
    CppExpr *a, *b, *c;
    CppExpr **args;
    int nargs;
    int64_t extra;        /* array length for new[] */
};

/* statements */
enum CppStmtKind {
    CS_BLOCK, CS_DECL, CS_EXPR, CS_IF, CS_WHILE, CS_DO, CS_FOR,
    CS_SWITCH, CS_CASE, CS_BREAK, CS_CONTINUE, CS_RETURN, CS_EMPTY,
    CS_LABEL
};

typedef struct CppStmt CppStmt;
typedef struct CppDeclarator CppDeclarator;
struct CppDeclarator {
    char name[128];
    CppType type;
    CppExpr *init;        /* NULL, CE_INITLIST, or a scalar/string init */
    CppExpr **ctor_args;  /* direct-initialisation argument list, if any */
    int nctor_args;
    CppExpr *size_exprs[CPP_MAX_DIMS];
    bool is_static;
    bool is_ref;          /* deduced from parsed declarator (&) */
};

struct CppStmt {
    int kind;
    int line;
    CppStmt **body;
    int nbody;
    CppExpr *expr;        /* condition / return value / switch value */
    CppExpr *expr2;       /* for-init expression */
    CppStmt *s1, *s2, *s3;
    CppDeclarator *decls;
    int ndecls;
    int64_t case_value;   /* CS_CASE */
    bool case_is_default;
    bool is_range_for;    /* CS_FOR: decls[0] is the loop variable */
    char label[128];
};

typedef struct CppParam {
    char name[128];
    CppType type;
    CppExpr *deflt;
} CppParam;

typedef struct CppCtorInit {
    char field[128];
    CppExpr *expr;        /* NULL for a braced member initializer list */
    CppExpr **args;
    int nargs;
} CppCtorInit;

typedef struct CppFunction {
    char name[128];
    char ns[128];
    bool is_method;
    bool is_ctor;
    int this_struct;      /* struct index for methods/ctors, else -1 */
    CppType ret;
    CppParam params[CPP_MAX_PARAMS];
    int nparams;
    bool variadic;
    CppStmt *body;
    int core;             /* IR core id, -1 until registered */
    int extern_id;        /* declared-but-undefined: extern symbol id or -1 */
    bool defined;
    bool defaulted;       /* = default (trivial body) */
    CppCtorInit ctor_inits[32];
    int nctor_inits;
    char mangled[256];
} CppFunction;

typedef struct CppGlobal {
    char name[128];
    char ns[128];
    CppType type;
    CppExpr *init;
    CppExpr **ctor_args;
    int nctor_args;
    CppExpr *size_exprs[CPP_MAX_DIMS];
    bool is_static;
    uint32_t off;
    uint32_t size;
    char mangled[256];
} CppGlobal;

typedef struct CppTypedef {
    char name[128];
    CppType type;
} CppTypedef;

typedef struct CppTU {
    CppFunction *fns;
    int nfn, fn_cap;
    CppGlobal *globals;
    int nglobal, global_cap;
    CppStruct *structs;
    int nstruct, struct_cap;
    CppTypedef *typedefs;
    int ntypedef, typedef_cap;
    CppConst *consts;
    int nconst, const_cap;
} CppTU;

/* arena */
void *cpp_alloc(size_t size);
void cpp_arena_reset(void);
char *cpp_strdup_range(const char *start, size_t len);
void cpp_die(int line, const char *fmt, ...) __attribute__((noreturn));

/* lexer (cpp_lex.c): token stream with #, macros, conditionals */
enum CppTokOp {
    TOP_EOF = 0, TOP_INT, TOP_FLOAT, TOP_CHAR, TOP_STR, TOP_IDENT,
    TOP_LPAREN, TOP_RPAREN, TOP_LBRACE, TOP_RBRACE, TOP_LBRACK, TOP_RBRACK,
    TOP_SEMI, TOP_COMMA, TOP_DOT, TOP_COLON, TOP_QUEST, TOP_PLUS, TOP_MINUS,
    TOP_STAR, TOP_SLASH, TOP_PERCENT, TOP_AMP, TOP_PIPE, TOP_CARET, TOP_TILDE,
    TOP_BANG, TOP_ASSIGN, TOP_LT, TOP_GT, TOP_ARROW, TOP_INC, TOP_DEC,
    TOP_LSHIFT, TOP_RSHIFT, TOP_LE, TOP_GE, TOP_EQ, TOP_NE, TOP_LAND, TOP_LOR,
    TOP_PLUSEQ, TOP_MINUSEQ, TOP_STAREQ, TOP_SLASHEQ, TOP_PERCENTEQ,
    TOP_AMPEQ, TOP_PIPEEQ, TOP_CARETEQ, TOP_LSHIFTEQ, TOP_RSHIFTEQ,
    TOP_COLONCOLON, TOP_ELLIPSIS
};

typedef struct CppTok {
    int kind;
    int line;
    int64_t ival;
    double fval;
    char text[256];       /* identifier or string bytes (slen bytes) */
    size_t slen;
    bool unsigned_lit;
} CppTok;

void cpp_lex_init(const char *source);
CppTok cpp_next_token(void);
bool cpp_lex_at_eof(void);

/* parser (cpp_parse.c) */
void cpp_parse_tu(const char *path, CppTU *tu);
CppType cpp_type_scalar(uint16_t base);
uint32_t cpp_type_size(const CppType *t);
uint32_t cpp_type_align(const CppType *t);
int cpp_struct_find(CppTU *tu, const char *name);
int64_t cpp_const_lookup(CppTU *tu, const char *name, bool *found);
void cpp_mangle_function(const CppFunction *fn, char *out, size_t cap);
void cpp_mangle_global(const CppGlobal *g, char *out, size_t cap);

/* lowering (cpp_lower.c) */
void cpp_lower_tu(CppTU *tu, const char *path);

#endif
