#ifndef CF_V_LEXER_H
#define CF_V_LEXER_H

#include "cf_str.h"
#include <ctype.h>

static inline bool v_name_char(unsigned char ch) { return isalnum(ch) || ch == '_'; }

enum {
    V_NAME = 256, V_INTEGER, V_FLOAT, V_STRING, V_INTERPOLATED_STRING, V_CSTRING, V_RAWSTRING, V_RUNE,
    V_MODULE, V_IMPORT, V_PUB, V_FN, V_STRUCT, V_UNION, V_INTERFACE, V_ENUM, V_CONST, V_MUT, V_IF, V_ELSE,
    V_CT_IF, V_CT_ELSE, V_CT_FOR, V_CT_MATCH, V_CT_PKGCONFIG, V_CT_VMOD_FILE, V_CT_VMODROOT, V_CT_VEXEROOT, V_CT_VEXE, V_CT_FN,
    V_CT_METHOD, V_CT_FILE, V_CT_DIR, V_CT_LINE, V_CT_MOD, V_CT_OS, V_CT_BACKEND, V_CT_DEFINE, V_CT_ZERO, V_CT_NEW, V_CT_EVAL, V_CT_STRUCT,
    V_MATCH, V_FOR, V_IN, V_NOT_IN, V_OR_BLOCK, V_CHAN, V_ARROW,
    V_RETURN, V_BREAK, V_CONTINUE, V_DEFER, V_SPAWN, V_UNSAFE, V_GOTO, V_ASSERT, V_TRUE, V_FALSE, V_IS, V_NOT_IS, V_AS,
    V_DECLARE, V_EQ, V_NE, V_LE, V_GE, V_AND, V_OR, V_RANGE, V_INCLUSIVE,
    V_INC, V_DEC, V_POWER, V_SHL, V_SHR, V_USHR, V_ADD_ASSIGN, V_SUB_ASSIGN, V_MUL_ASSIGN,
    V_DIV_ASSIGN, V_MOD_ASSIGN, V_AND_ASSIGN, V_OR_ASSIGN, V_XOR_ASSIGN,
    V_LOGICAL_AND_ASSIGN, V_LOGICAL_OR_ASSIGN, V_POWER_ASSIGN, V_SHL_ASSIGN, V_SHR_ASSIGN, V_USHR_ASSIGN,
    V_CT_TEMPLATE, V_CT_HTML, V_CT_EMBED, V_CT_CC, V_CT_FILE_LINE, V_CT_LOCATION, V_CT_COLUMN, V_CT_PLATFORM, V_CT_DATE, V_CT_TIME, V_CT_TIMESTAMP, V_CT_OWNER, V_CT_TYPEOF,
};

typedef struct {
    CfStr text;
    int kind, line;
} VToken;

typedef struct {
    const char *next;
    VToken token;
    CfStr logical_file;
    int line_delta, trailing_lines;
    unsigned indent;
    bool newline_before, close_script;
} VLexer;

void v_advance(VLexer *lex);
bool v_skip_group(VLexer *lex, int open);
uint32_t v_store_string(VToken token);
uint32_t v_store_string_text(CfStr text, int line);
uint32_t v_store_sized_string(CfStr text, int line, uint32_t *embedded_size);
uint32_t v_rune_value(VToken token);

#endif
