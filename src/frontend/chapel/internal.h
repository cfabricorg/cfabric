#ifndef CHAPEL_INTERNAL_H
#define CHAPEL_INTERNAL_H

#include "chapel.h"
#include <stdbool.h>
#include <stddef.h>

typedef enum { END, IDENT, INTEGER, REAL, STRING_LIT, PUNCT } Kind;
typedef struct {
    Kind kind;
    const char *text;
    int line, column;
} Lexeme;

typedef enum { UNKNOWN, VOID_TYPE, U16, BOOL, I32, I64, F32, F64, STRING } Type;
typedef struct Symbol Symbol;
typedef struct Expr Expr;
typedef struct Stmt Stmt;
typedef struct Module {
    const char *name, *path, *source;
    bool loading;
    Symbol *symbols;
    struct Module *next;
} Module;

enum { MAX_RANK = 2 };
typedef struct Domain {
    int id, rank;
    Expr *lo[MAX_RANK], *hi[MAX_RANK];
    bool inclusive[MAX_RANK];
    bool synthetic;
    struct Domain *next;
} Domain;

struct Symbol {
    Lexeme name;
    int id;
    Type type;
    bool immutable, procedure, exported, borrowed, query, pointer, alias;
    bool intrinsic, inline_proc, param_result;
    Expr *inline_body;
    struct Iterator *serial, *standalone;
    struct Generic *generic;
    Module *imported;
    Symbol *conversion;  /* Packed storage interpretation for host bindings. */
    Expr *param, *default_value;
    Domain *domain;      /* Named domain or array shape. */
    Domain *view;        /* Exported zero-based view with element strides. */
    bool shared, stack_storage, is_tuple;
    Symbol *tuple_elements, *tuple_next;
    bool strided;       /* The formal can receive noncontiguous storage. */
    Symbol *slice;       /* Parent of an allocation-free rectangular view. */
    Expr *fixed[MAX_RANK];
    Symbol *element_of;  /* Array or domain yielded by zip, indexed by ordinal. */
    int ordinal;
    Domain *iteration;   /* Coordinate of a rectangular domain loop. */
    int axis;
    Symbol *previous, *params, *next_param, *next_array;
};

typedef enum { LITERAL, VARIABLE, UNARY, BINARY, CAST, CALL, INDEX, PACKED_LOAD, MATH_CALL, ARRAY_ARG, ARRAY_SIZE, STRING_LENGTH, ARRAY_LITERAL, TERNARY, STRING_INDEX, STRING_METHOD, TUPLE_LITERAL, DOMAIN_BOUND, COMPREHENSION, MAXIMUM, MINIMUM, REDUCE } ExprKind;
struct Expr {
    ExprKind kind;
    Lexeme token;
    Type type;
    Symbol *symbol;
    Expr *left, *right, *next, *cond;
    int depth, ordinal;
    bool inclusive;
};

typedef struct Intent {
    Symbol *variable;
    const char *op;
    struct Intent *next;
} Intent;

typedef enum { DECL, ASSIGN, OUTPUT, IF_STMT, WHILE_STMT, FOR_STMT,
               BLOCK, ON_GPU, REINDEX, CHECK_SHAPE, LOCATE, SHARED_ARRAY, SYNC_THREADS, PROCEDURE, RETURN_STMT, CALL_STMT,
               BREAK_STMT, CONTINUE_STMT, SELECT_STMT, HALT_STMT, READ_STMT } StmtKind;
struct Stmt {
    StmtKind kind;
    Lexeme token;
    Symbol *symbol;
    Expr *value, *high, *count, *step;
    Stmt *parent_loop;
    bool inclusive, newline, post, chars;
    Domain *domain, *zip_domains;
    Symbol **zip_components;
    int zip_count;
    Symbol *indices[MAX_RANK];
    const char *accumulate;
    unsigned block_size, iterations;
    const char *scan;
    Expr *target;
    Stmt *body, *other, *next;
};

/* String helper bits, emitted only when the generated program uses them. */
enum { STR_LEN = 1, STR_CMP = 2, STR_CAT = 4, STR_INDEX = 8, STR_FIND = 16,
       STR_COUNT = 32, STR_STRIP = 64, STR_STARTS = 128, STR_ENDS = 256,
       STR_TOSTR = 512, STR_FROMSTR = 1024 };

typedef struct {
    const char *cursor, *line_start;
    int line;
    Lexeme token;
} Scanner;

typedef struct {
    const ChapelOptions *options;
    const char *path;
    Module *module, *modules;
    ChapelTuneSpace *tune_space;
    bool configured[CH_MAX_SETTINGS];
    const char *cursor, *line_start;
    int line, depth, scope, next_id;
    Lexeme token;
    Symbol *symbols, *function;
    unsigned inline_nodes, stack_bytes;
    Intent *intents;
    int forall_scope;
    Expr *view_extent;
    Symbol *reduction, *promotion;
    bool infer_array, gpu_module;
    bool metal, arrays, reducing, ctypes, math, math_used, pow_used, strings, halt_used, read_used;
    unsigned str_ops;
    int loop_depth;
    bool loop_parallel;
    bool min_used[F64 + 1], max_used[F64 + 1];
    int reduce_id;
    Expr *packed_weight; /* matched weight load in the CUDA scalar fallback */
    Stmt *current_loop;  /* innermost serial range loop while lowering */
    struct Page *pages;
    Stmt *prelude;
    Stmt *functions, *last_function, *main;
    unsigned specializations, unrolled_iterations;
    char *code;
    size_t used, capacity;
} Parser;

void *ch_alloc(Parser *p, size_t size);
void ch_destroy(Parser *p);
void ch_error(Parser *p, Lexeme t, const char *fmt, ...)
    __attribute__((noreturn, format(printf, 3, 4)));
const char *ch_module_source(Parser *p, Lexeme name, Module *module);
const char *ch_cache_path(Parser *p, const char *source);
bool ch_cache_load(const char *path);
void ch_cache_store(const char *path);
void ch_scan(Parser *p);
static inline Scanner ch_position(Parser *p) {
    return (Scanner){p->cursor, p->line_start, p->line, p->token};
}
Scanner ch_switch_source(Parser *p, const char *source);
void ch_restore_source(Parser *p, Scanner saved);
Expr *ch_eval(Parser *p, Expr *e, Type type);
Expr *ch_index_param(Parser *p, Lexeme name, long long value);
void ch_parse(Parser *p);
void ch_lower(Parser *p);

#endif
