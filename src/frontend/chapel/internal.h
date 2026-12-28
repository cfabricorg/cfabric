#ifndef CHAPEL_INTERNAL_H
#define CHAPEL_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>

typedef enum { END, IDENT, INTEGER, REAL, PUNCT } Kind;
typedef struct {
    Kind kind;
    const char *text;
    int line, column;
} Lexeme;

typedef enum { UNKNOWN, VOID_TYPE, BOOL, I32, I64, F32, F64 } Type;
typedef struct Symbol Symbol;
typedef struct Expr Expr;
typedef struct Stmt Stmt;

struct Symbol {
    Lexeme name;
    int id;
    Type type;
    bool immutable, procedure, exported;
    Symbol *previous, *params, *next_param;
};

typedef enum { LITERAL, VARIABLE, UNARY, BINARY, CAST, CALL } ExprKind;
struct Expr {
    ExprKind kind;
    Lexeme token;
    Type type;
    Symbol *symbol;
    Expr *left, *right, *next;
    int depth;
};

typedef enum { DECL, ASSIGN, OUTPUT, IF_STMT, WHILE_STMT, FOR_STMT,
               BLOCK, PROCEDURE, RETURN_STMT, CALL_STMT } StmtKind;
struct Stmt {
    StmtKind kind;
    Lexeme token;
    Symbol *symbol;
    Expr *value, *high;
    bool inclusive;
    Stmt *body, *other, *next;
};

typedef struct {
    const char *cursor, *line_start;
    int line, depth, scope, next_id;
    Lexeme token;
    Symbol *symbols, *function;
    struct Page *pages;
    Stmt *functions, *main;
    char *code;
    size_t used, capacity;
} Parser;

void *ch_alloc(Parser *p, size_t size);
void ch_destroy(Parser *p);
void ch_error(Parser *p, Lexeme t, const char *fmt, ...)
    __attribute__((noreturn, format(printf, 3, 4)));
void ch_scan(Parser *p);
void ch_parse(Parser *p);
void ch_lower(Parser *p);

#endif
