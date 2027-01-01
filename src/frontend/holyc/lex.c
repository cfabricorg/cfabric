/* aholyc lexer: tokenizer, include-path search, and compiler-instance
 * lifecycle. Comment hints and the token-level preprocessor live in
 * lexhints.c and lexpp.c, respectively. */
#include "aholyc.h"
#include "policy.h"
#include <sys/stat.h>

struct AholyIncDir { AholyIncDir *next; char *dir; };

typedef struct {
	Aholyc *cc;
	const char *file;
	int line;
} Tokenizer;

static char *from_cwd(Aholyc *cc, const char *path) {
	return path[0] == '/'? hc_xstrdup (cc, path):
		hc_xasprintf (cc, "%s/%s", cc->cwd, path);
}

bool hc_lex_set_cwd(Aholyc *cc, const char *path) {
	char *dir = from_cwd (cc, path);
	struct stat st;
	if (stat (dir, &st) || !S_ISDIR (st.st_mode)) {
		return false;
	}
	cf_safe_check_read(dir, "Cd directory", 0);
	cc->cwd = dir;
	return true;
}

void hc_lex_add_include_dir(Aholyc *cc, const char *dir) {
	AholyIncDir *d = hc_xmalloc (cc, sizeof(*d));
	d->dir = from_cwd (cc, dir);
	d->next = cc->inc_dirs;
	cc->inc_dirs = d;
}

static HcToken *new_token(Tokenizer *tz, HcTokenKind kind) {
	HcToken *t = hc_xcalloc (tz->cc, 1, sizeof(HcToken));
	t->kind = kind;
	t->cc = tz->cc;
	t->file = (char *)tz->file;
	t->line = tz->line;
	return t;
}

static bool ident_start(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
static bool ident_cont(int c) { return ident_start (c) || (c >= '0' && c <= '9'); }

/* Extension words are ordinary identifiers in core HolyC. */
HcTokenKind hc_extension_word(const char *s) {
	switch (*s) {
	case 'F': return !strcmp (s, "F32")? TK_TYPE: TK_ID;
	case 'a': return !strcmp (s, "alignof") || !strcmp (s, "auto")? TK_KEYWORD: TK_ID;
	case 'c': return !strcmp (s, "continue")? TK_KEYWORD: TK_ID;
	case 't': return !strcmp (s, "typeof")? TK_KEYWORD: TK_ID;
	}
	return TK_ID;
}

static HcTokenKind word_kind(Aholyc *cc, const char *s) {
	/* offset/start/end and reg/noreg are contextual and remain identifiers. */
	enum { MAX_KEYWORDS = 3 };
	static const char *const keywords[128][MAX_KEYWORDS] = {
		['_'] = {"_extern", "_import"}, ['a'] = {"argpop", "asm"},
		['b'] = {"break"}, ['c'] = {"case", "catch", "class"},
		['d'] = {"default", "do"}, ['e'] = {"else", "extern"},
		['f'] = {"for"}, ['g'] = {"goto"}, ['h'] = {"haserrcode"},
		['i'] = {"if", "import", "interrupt"}, ['l'] = {"lastclass", "lock"},
		['n'] = {"no_warn", "noargpop"}, ['p'] = {"public"}, ['r'] = {"return"},
		['s'] = {"sizeof", "switch"}, ['t'] = {"try"}, ['u'] = {"union"}, ['w'] = {"while"}
	};
	if (!s[1]) return TK_ID;
	if (*s == 'I' || *s == 'U' || *s == 'F') {
		if (s[1] < '0' || s[1] > '9') return TK_ID;
		if (!cc->extensions && hc_extension_word (s) == TK_TYPE) return TK_ID;
		return hc_builtin_type (s)? TK_TYPE: TK_ID;
	}
	const char *const *row = keywords[(unsigned char)*s];
	for (int i = 0; i < MAX_KEYWORDS && row[i]; i++)
		if (!strcmp (s, row[i])) return TK_KEYWORD;
	return cc->extensions? hc_extension_word (s): TK_ID;
}

static int hexval(int c) {
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

/* decode one escape sequence, p points after backslash; returns value, advances *pp */
static int read_escape(const char **pp) {
	const char *p = *pp;
	int c = *p++;
	unsigned v;
	switch (c) {
	case 'n': v = '\n'; break;
	case 't': v = '\t'; break;
	case 'r': v = '\r'; break;
	case 'a': v = '\a'; break;
	case 'b': v = '\b'; break;
	case 'f': v = '\f'; break;
	case 'v': v = '\v'; break;
	case '0': case '1': case '2': case '3':
	case '4': case '5': case '6': case '7':
		v = c - '0';
		for (int i = 1; i < 3 && *p >= '0' && *p <= '7'; i++) {
			v = 8 * v + (*p++ - '0');
		}
		break;
	case 'x': {
		v = 0;
		while (hexval (*p) >= 0) {
			v = v * 16 + hexval (*p++);
		}
		break;
	}
	default: v = c; break;
	}
	*pp = p;
	return v;
}

/* Longest match first within each row. Compound assignments carry the
 * underlying binary operation. Greater-than comparisons swap operands. */
static const HcOperator puncts[128][4] = {
	['<'] = {{"<<=", PREC_ASSIGN, ND_SHL}, {"<<", PREC_SHIFT, ND_SHL}, {"<=", PREC_REL, ND_LE}, {"<", PREC_REL, ND_LT}},
	['>'] = {{">>=", PREC_ASSIGN, ND_SHR}, {">>", PREC_SHIFT, ND_SHR}, {">=", PREC_REL, ND_LE}, {">", PREC_REL, ND_LT}},
	['='] = {{"==", PREC_EQ, ND_EQ}, {"=", PREC_ASSIGN, ND_ASSIGN}},
	['!'] = {{"!=", PREC_EQ, ND_NE}, {.text = "!"}},
	['+'] = {{"+=", PREC_ASSIGN, ND_ADD}, {.text = "++"}, {"+", PREC_ADD, ND_ADD}},
	['-'] = {{"-=", PREC_ASSIGN, ND_SUB}, {.text = "--"}, {.text = "->"}, {"-", PREC_ADD, ND_SUB}},
	['*'] = {{"*=", PREC_ASSIGN, ND_MUL}, {"*", PREC_MUL, ND_MUL}},
	['/'] = {{"/=", PREC_ASSIGN, ND_DIV}, {"/", PREC_MUL, ND_DIV}},
	['%'] = {{"%=", PREC_ASSIGN, ND_MOD}, {"%", PREC_MUL, ND_MOD}},
	['&'] = {{"&=", PREC_ASSIGN, ND_AND}, {"&&", PREC_LOGAND, ND_LOGAND}, {"&", PREC_AND, ND_AND}},
	['|'] = {{"|=", PREC_ASSIGN, ND_OR}, {"||", PREC_LOGOR, ND_LOGOR}, {"|", PREC_OR, ND_OR}},
	['^'] = {{"^=", PREC_ASSIGN, ND_XOR}, {"^^", PREC_LOGXOR, ND_LOGXOR}, {"^", PREC_XOR, ND_XOR}},
	['`'] = {{"`", PREC_SHIFT, ND_POW}},
	['.'] = {{.text = "..."}, {.text = "."}}, ['$'] = {{.text = "$$"}, {.text = "$"}},
	['('] = {{.text = "("}}, [')'] = {{.text = ")"}}, ['{'] = {{.text = "{"}}, ['}'] = {{.text = "}"}},
	['['] = {{.text = "["}}, [']'] = {{.text = "]"}}, [','] = {{.text = ","}}, [';'] = {{.text = ";"}},
	[':'] = {{.text = ":"}}, ['~'] = {{.text = "~"}}, ['#'] = {{.text = "#"}}, ['?'] = {{.text = "?"}},
	['@'] = {{.text = "@"}},
};

static const HcOperator *punct_at(const char *p) {
	unsigned c = (unsigned char)*p;
	if (c >= 128) return &puncts[0][0];
	const HcOperator *op = puncts[c];
	while (op->text[1] && (op->text[1] != p[1] || (op->text[2] && op->text[2] != p[2]))) op++;
	return op;
}

/* ExeStream can replace a token's spelling after lexing. */
const HcOperator *hc_operator(const HcToken *tok) {
	return tok->kind == TK_PUNCT? punct_at (tok->str): &puncts[0][0];
}

/* Tokenize a NUL-terminated buffer into a raw token list (directives kept). */
HcTokens hc_tokenize(Aholyc *cc, const char *src, const char *fname) {
	Tokenizer tz = { cc, fname, 1 };

	HcToken head = {0};
	HcToken *cur = &head;
	const char *p = src;
	bool bol = true, space = false;
	LexHints pending = {0};

	/* A kernel hashbang is metadata, not a HolyC preprocessor directive.
	 * Recognize it only at byte zero; a later #! remains an error. */
	if (p[0] == '#' && p[1] == '!') {
		while (*p && *p != '\n') {
			p++;
		}
	}

	while (*p) {
		/* Keep the logical line open across a directive continuation. */
		if (*p == '\\' && (p[1] == '\n' || (p[1] == '\r' && p[2] == '\n'))) {
			p += p[1] == '\r'? 3: 2;
			tz.line++;
			continue;
		}
		if (*p == '\n') { tz.line++; bol = true; space = false; p++; continue; }
		if (*p == ' ' || *p == '\t' || *p == '\r') { space = true; p++; continue; }
		if (p[0] == '/' && p[1] == '/') {
			int line = tz.line;
			const char *start = p + 2;
			p = start;
			while (*p && *p != '\n') p++;
			hc_lex_hints_scan_comment (cc, &pending, start, p, fname, line);
			continue;
		}
		if (p[0] == '/' && p[1] == '*') {
			int line = tz.line;
			const char *start = p + 2;
			p = start;
			while (*p && !(p[0] == '*' && p[1] == '/')) {
				if (*p == '\n') tz.line++;
				p++;
			}
			hc_lex_hints_scan_comment (cc, &pending, start, p, fname, line);
			if (!*p) hc_error (cc, "%s:%d: unterminated comment", fname, line);
			p += 2;
			space = true;
			continue;
		}
		HcToken *t = NULL;
		if (ident_start (*p)) {
			const char *s = p;
			while (ident_cont (*p)) p++;
			t = new_token (&tz, TK_ID);
			t->len = p - s;
			t->str = hc_xmalloc (cc, t->len + 1);
			memcpy (t->str, s, t->len);
			t->str[t->len] = 0;
			t->kind = word_kind (cc, t->str);
		} else if ((*p >= '0' && *p <= '9') ||
		           (*p == '.' && p[1] >= '0' && p[1] <= '9')) {
			/* number: hex, binary, decimal int or float */
			/* AUDIT[ORANGE] HOLYC-14 (source): 0x/0b with no digits lex as 0; >8B char lit truncates */
			if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
				uint64_t v = 0;
				p += 2;
				while (hexval (*p) >= 0 || *p == '_') {
					if (*p != '_') v = v * 16 + hexval (*p);
					p++;
				}
				t = new_token (&tz, TK_NUM);
				t->ival = (int64_t)v;
			} else if (p[0] == '0' && (p[1] == 'b' || p[1] == 'B')) {
				uint64_t v = 0;
				p += 2;
				while (*p == '0' || *p == '1' || *p == '_') {
					if (*p != '_') v = v * 2 + (*p - '0');
					p++;
				}
				t = new_token (&tz, TK_NUM);
				t->ival = (int64_t)v;
			} else {
				const char *s = p;
				while (*p >= '0' && *p <= '9') p++;
				bool isf = false;
				if (*p == '.' && p[1] >= '0' && p[1] <= '9') {
					isf = true;
					p++;
					while (*p >= '0' && *p <= '9') p++;
				}
				if (*p == 'e' || *p == 'E') {
					const char *q = p + 1;
					if (*q == '+' || *q == '-') q++;
					if (*q >= '0' && *q <= '9') {
						isf = true;
						p = q;
						while (*p >= '0' && *p <= '9') p++;
					}
				}
				if (isf) {
					t = new_token (&tz, TK_FNUM);
					t->fval = strtod (s, NULL);
				} else {
					t = new_token (&tz, TK_NUM);
					t->ival = (int64_t)strtoull (s, NULL, 10);
				}
			}
		} else if (*p == '"') {
			/* string literal; adjacent strings are concatenated later */
			p++;
			const char *end = p;
			while (*end && *end != '"') {
				if (*end == '\\' && end[1]) end++;
				end++;
			}
			char *buf = hc_xmalloc (cc, end - p + 1);
			int n = 0;
			while (*p && *p != '"') {
				if (*p == '\\' && p[1]) {
					p++;
					buf[n++] = (char)read_escape (&p);
				} else {
					if (*p == '\n') tz.line++;
					buf[n++] = *p++;
				}
			}
			if (*p != '"') {
				hc_error (cc, "%s:%d: unterminated string", fname, tz.line);
			}
			p++;
			buf[n] = 0; /* NUL-terminate: #include and #exe read str as C string */
			t = new_token (&tz, TK_STR);
			t->str = buf;
			t->len = n;
		} else if (*p == '\'') {
			/* char const, may pack up to 8 chars little-endian; '' is empty */
			p++;
			uint64_t v = 0;
			int n = 0;
			while (*p && *p != '\'') {
				int c;
				if (*p == '\\' && p[1]) {
					p++;
					c = read_escape (&p);
				} else {
					c = (unsigned char)*p++;
				}
				if (n < 8) v |= (uint64_t)(c & 0xff) << (8 * n);
				n++;
			}
			if (*p != '\'') {
				hc_error (cc, "%s:%d: unterminated char constant", fname, tz.line);
			}
			p++;
			t = new_token (&tz, TK_CHR);
			t->ival = (int64_t)v;
			t->len = n; /* 0 for the magic '' */
		} else {
			const HcOperator *op = punct_at (p);
			if (!op->text[0]) {
				hc_error (cc, "%s:%d: stray character '%c' (0x%02x)",
					fname, tz.line, *p, (unsigned char)*p);
			}
			t = new_token (&tz, TK_PUNCT);
			t->str = (char *)op->text;
			t->len = op->text[2]? 3: op->text[1]? 2: 1;
			p += t->len;
		}
		hc_lex_hints_apply (&pending, t);
		t->at_bol = bol;
		t->has_space = space;
		bol = false;
		space = false;
		cur->next = t;
		cur = t;
	}
	HcToken *eof = new_token (&tz, TK_EOF);
	eof->at_bol = true;
	cur->next = eof;
	return (HcTokens){head.next, cur == &head? NULL: cur};
}

char *hc_search_include(Aholyc *cc, const char *name,
		const char *from_file) {
	/* relative to including file first */
	const char *slash = from_file? strrchr (from_file, '/'): NULL;
	if (slash) {
		char *path = hc_xasprintf (cc, "%.*s/%s", (int)(slash - from_file), from_file, name);
		/* AUDIT[RED] HOLYC-07 (source): calls fopen/stat before --safe policy check (path oracle) */
		FILE *f = fopen (path, "r");
		if (f) {
			fclose (f);
			if (cf_safe_read_allowed(path)) return path;
		}
	}
	char *local = from_cwd (cc, name);
	FILE *f = fopen (local, "r");
	if (f) {
		fclose (f);
		if (cf_safe_read_allowed(local)) return local;
	}
	for (AholyIncDir *d = cc->inc_dirs; d; d = d->next) {
		char *path = hc_xasprintf (cc, "%s/%s", d->dir, name);
		f = fopen (path, "r");
		if (f) {
			fclose (f);
			if (cf_safe_read_allowed(path)) return path;
		}
	}
	return NULL;
}

/* Replace the EOF without walking the list again. */
HcToken *hc_token_join(HcTokens list, HcToken *rest) {
	if (!list.tail) return rest;
	list.tail->next = rest;
	return list.head;
}
