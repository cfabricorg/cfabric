/* aholyc - another Holy-C compiler
 * Public domain, in the spirit of TempleOS.
 * Single shared header: lexer, types, AST, symbols, backend interface.
 */
#ifndef AHOLYC_H
#define AHOLYC_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdbool.h>
typedef struct Aholyc Aholyc;
typedef struct AholyIncDir AholyIncDir;
typedef struct AholyMacro AholyMacro;

/* ---------------------------------------------------------------- tokens */

typedef enum {
	TK_EOF,
	TK_ID,     /* user identifier */
	TK_NUM,    /* integer literal (i64) */
	TK_FNUM,   /* float literal (f64) */
	TK_STR,    /* string literal */
	TK_CHR,    /* char literal (multi-char, packed little-endian) */
	TK_PUNCT,  /* operator / punctuation */
	TK_KEYWORD,
	TK_TYPE,   /* built-in type name */
} HcTokenKind;

typedef struct HcToken HcToken;
/* Before splicing, head reaches EOF and tail is the last non-EOF token, or NULL. */
typedef struct { HcToken *head, *tail; } HcTokens;
#define HINT_INLINE 1
#define HINT_NOINLINE 2
#define HINT_NONNULL 4
typedef struct {
	int bits;
	int align;
	unsigned attrs;
} LexHints;
struct HcToken {
	HcTokenKind kind;
	HcToken *next;
	int64_t ival;      /* TK_NUM, TK_CHR */
	double fval;       /* TK_FNUM */
	char *str;         /* TK_STR: decoded bytes; word/punctuation token text */
	int len;           /* length of str (TK_STR may contain NULs) */
	char *file;        /* source file name */
	int line;
	bool at_bol;       /* first token on its line (for directives) */
	bool has_space;    /* preceded by whitespace */
	bool no_expand;    /* macro self-reference guard */
	int hint_bits;      /* @bits=N attached by a preceding comment; 0 if none */
	int hint_align;     /* @align=N, -1 for natural, 0 if absent */
	unsigned hints;     /* HINT_* flags attached by a preceding comment */
	Aholyc *cc;         /* owning compiler */
};

/* ----------------------------------------------------------------- types */

typedef struct HcType HcType;
typedef struct HcMember HcMember;
typedef struct HcObj HcObj;
typedef struct HcNode HcNode;
typedef struct AholyAsm AholyAsm;
typedef struct AholyAsmOperand AholyAsmOperand;

typedef enum {
	HC_VOID,   /* U0: zero size */
	HC_INT,    /* I8..U64 by size + is_unsigned */
	HC_FLOAT,  /* F32 or F64 by size */
	HC_PTR,
	HC_ARRAY,
	HC_CLASS,  /* class or union */
	HC_FUNC,
} HcTypeKind;

struct HcMember {
	HcMember *next;
	HcType *ty;
	char *name;
	int offset;
};

struct HcType {
	HcTypeKind kind;
	int size;
	int align;
	bool is_unsigned;
	int bits;          /* requested integer value width; 0 if unhinted */
	bool nonnull;      /* HC_PTR contract: value is never the null address */
	HcType *base;        /* HC_PTR/HC_ARRAY element, HC_FUNC return type */
	int array_len;
	/* HC_FUNC */
	HcObj *params;      /* fixed parameters followed by any hidden argc/argv */
	int nparams;        /* fixed count, including the class result pointer */
	bool is_variadic;
	bool is_holyc_variadic; /* extras use the hidden argc/argv pair */
	/* HC_CLASS */
	char *name;
	HcMember *members;
	HcType *parent;      /* single inheritance */
	bool is_union;
};

/* ------------------------------------------------------------------- AST */

typedef enum {
	/* expressions */
	ND_NUM, ND_FNUM, ND_STR,
	ND_VAR,            /* variable reference (obj) */
	ND_FUNCNAME,       /* function designator: &f or implicit call target */
	ND_ADD, ND_SUB, ND_MUL, ND_DIV, ND_MOD,
	ND_AND, ND_OR, ND_XOR, ND_SHL, ND_SHR,
	ND_POW,            /* ` operator */
	ND_EQ, ND_NE, ND_LT, ND_LE,
	ND_LOGAND, ND_LOGOR, ND_LOGXOR,
	ND_NOT, ND_BITNOT, ND_NEG,
	ND_ASSIGN,
	ND_COMMA,
	ND_MEMBER,         /* lhs.member */
	ND_DEREF, ND_ADDR,
	ND_CALL,           /* lhs = indirect callee, if any */
	ND_CAST,           /* lhs cast to ->ty (postfix in source) */
	/* statements */
	ND_EXPR_STMT,
	ND_BLOCK,
	ND_IF, ND_WHILE, ND_DOWHILE, ND_FOR,
	ND_RETURN,
	ND_GOTO, ND_LABEL,
	ND_TRY,            /* then = try body, els = catch body */
	ND_ASM,            /* target assembly statement (asm_block) */
	ND_NOP,
} HcNodeKind;

/* Shared by expressions and #if. Higher precedence binds more tightly. */
enum {
	PREC_ASSIGN = 1, PREC_LOGOR, PREC_LOGXOR, PREC_LOGAND, PREC_EQ, PREC_REL,
	PREC_ADD, PREC_OR, PREC_XOR, PREC_AND, PREC_MUL, PREC_SHIFT
};
typedef struct {
	char text[4];
	int prec;
	HcNodeKind kind;
} HcOperator;

/* Every reference to a target shares its label. Lowering assigns the
 * IR id on first use, so unused functions consume no IR labels. */
typedef struct { uint32_t id; } HcLabel;

typedef struct {
	HcNode *cond, *then, *els;
	HcNode *init, *inc;
	HcLabel *label;       /* continue target */
} HcFlow;

struct HcNode {
	HcNodeKind kind;
	HcNode *next;        /* statement list / arg list chain */
	HcType *ty;          /* value type of expression */
	HcToken *tok;        /* for diagnostics */

	HcNode *lhs, *rhs;   /* operands, also the expression in a return or statement */
	union {
		int64_t ival;
		double fval;
		struct { const char *data; int len; } str;
		HcObj *var;
		HcObj *func;     /* ND_FUNCNAME */
		HcMember *member;
		bool bit_cast;   /* ND_CAST: reinterpret a 64-bit slot */
		struct {
			HcObj *func; /* NULL for indirect calls */
			HcNode *args;
			int nfixed, argc;
		} call;
		HcNode *body;    /* ND_BLOCK */
		HcFlow flow;     /* branches, loops, try/catch */
		HcLabel *label;  /* ND_GOTO, ND_LABEL */
		AholyAsm *asm_block;
	} as;
};

/* --------------------------------------------------------------- objects */

struct HcObj {
	HcObj *next;
	char *name;
	HcType *ty;
	bool is_global;
	bool is_extern;    /* runtime/libc symbol: emit unmangled, no body */
	bool is_param;     /* function parameter: stored full-width (64-bit) */
	bool is_public;    /* HolyC 'public': exported, unmangled symbol */
	bool from_prelude; /* extern declared by the prelude (runtime API) */
	bool can_throw;
	bool address_taken; /* storage is observable through a pointer */
	char *link_name;    /* explicit `_extern ASM_NAME HcType HolyCName` alias */
	int id;             /* CFabric core, slot or storage offset */
	bool allocated;
	HcObj *pending;       /* emission queue */
	unsigned hints;     /* HINT_* function attributes */
	int align;          /* requested local alignment; 0 if absent */
	HcNode *default_arg; /* parameter default expression, if any */
	/* functions */
	HcNode *body;        /* NULL for extern decls */
	HcObj *locals;       /* locals, excluding parameters */
	/* Parser indexes are independent of declaration and allocation order. */
	HcObj *hash_next, *scope_prev;
};

/* --------------------------------------------------------------- program */

struct AholyAsmOperand {
	AholyAsmOperand *next;
	HcToken *tok;
	char *name;
	HcObj *var;
	int index;
};

struct AholyAsm {
	AholyAsm *next;     /* HcProgram.asms: file-scope blocks only */
	HcToken *tok;         /* `asm` token, for backend diagnostics */
	HcToken *end;         /* closing brace */
	AholyAsmOperand *operands; /* &name address operands */
	AholyAsmOperand *operand_tail;
	HcToken *begin;
	struct HcAsmCode *code;
	int id;             /* makes TempleOS @@ labels block-local */
};

typedef struct {
	HcObj *funcs;        /* defined + extern functions */
	HcObj *globals;      /* global variables */
	HcObj *startup;      /* synthetic function: top-level code, in order */
	AholyAsm *asms;    /* file-scope asm blocks, never startup statements */
} HcProgram;

/* ------------------------------------------------------------- compiler */

enum { HC_MACRO_BUCKETS = 256 };

struct Aholyc {
	size_t used;
	HcTokens prelude;
	AholyIncDir *inc_dirs;
	AholyMacro *macros[HC_MACRO_BUCKETS];
	HcToken *exe_prefix, *exe_prefix_visible_tail;
	char *cwd;
	int pp_depth;
	int exe_serial;
	bool extensions;     /* shared by the source, includes and #exe generators */
	bool use_asm;
};

/* ---------------------------------------------------------------- lexer */

HcToken *hc_token_join(HcTokens list, HcToken *rest);
const HcOperator *hc_operator(const HcToken *tok);
HcType *hc_builtin_type(const char *s);
HcTokenKind hc_extension_word(const char *s);
void hc_require_extension(Aholyc *cc, HcToken *tok, const char *feature);
void hc_lex_add_include_dir(Aholyc *cc, const char *dir);
bool hc_lex_set_cwd(Aholyc *cc, const char *path);
/* comment hints (lexhints.c) */
void hc_lex_hints_scan_comment(Aholyc *cc, LexHints *pending,
	const char *start, const char *end, const char *fname, int line);
void hc_lex_hints_apply(LexHints *pending, HcToken *tok);
void hc_lex_hints_inherit(Aholyc *cc, HcToken *src, HcToken *dst);
/* preprocessor (lexpp.c); tokenize + hc_search_include (lex.c) are shared */
HcTokens hc_lex_preprocess(Aholyc *cc, HcToken *raw);
void hc_lex_define(Aholyc *cc, const char *name, const char *value);
HcTokens hc_tokenize(Aholyc *cc, const char *src, const char *fname);
char *hc_search_include(Aholyc *cc, const char *name, const char *from_file);

/* ---------------------------------------------------------------- parser */

HcProgram *hc_parse(Aholyc *cc, HcToken *tok);

/* ---------------------------------------------------------- inline asm */

AholyAsm *hc_asm_parse(Aholyc *cc, HcToken **rest, int id);
char *hc_exe_run(Aholyc *cc, HcToken *block, HcToken **rest);

/* ------------------------------------------------------------ diagnostics */

void hc_error(Aholyc *cc, const char *fmt, ...) __attribute__((noreturn));
void hc_error_tok(Aholyc *cc, HcToken *tok, const char *fmt, ...) __attribute__((noreturn));
void hc_warn_tok(Aholyc *cc, HcToken *tok, const char *fmt, ...);
char *hc_read_source(Aholyc *cc, const char *path);
char *hc_xstrdup(Aholyc *cc, const char *s);
char *hc_xasprintf(Aholyc *cc, const char *fmt, ...);
void *hc_xmalloc(Aholyc *cc, size_t n);
void *hc_xcalloc(Aholyc *cc, size_t n, size_t m);

#endif
