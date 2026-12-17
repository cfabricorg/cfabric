/* aholyc lexer: tokenizer, include-path search, and compiler-instance
 * lifecycle. Comment hints and the token-level preprocessor live in
 * lexhints.c and lexpp.c, respectively. */
#include "aholyc.h"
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

static bool word_in(const char *s, const char *const *words) {
	for (int i = 0; words[i]; i++) {
		if (!strcmp (s, words[i])) {
			return true;
		}
	}
	return false;
}

/* Extension words are ordinary identifiers in core HolyC. */
HcTokenKind hc_extension_word(const char *s) {
	static const char *const keywords[] = {"alignof", "auto", "continue", "typeof", NULL};
	if (!strcmp (s, "F32")) return TK_TYPE;
	return word_in (s, keywords)? TK_KEYWORD: TK_ID;
}

static HcTokenKind word_kind(Aholyc *cc, const char *s) {
	static const char *const types[] = {
		"U0", "I8", "U8", "I16", "U16", "I32", "U32", "I64", "U64",
		"F64", NULL
	};
	/* offset/start/end and reg/noreg are contextual in HolyC and remain
	 * identifiers: existing code commonly uses them as fields or locals. */
	static const char *const keywords[] = {
		"_extern", "_import", "argpop", "asm", "break", "case", "catch",
		"class", "default", "do", "else", "extern", "for",
		"goto", "haserrcode", "if", "import", "interrupt", "lastclass",
		"lock", "no_warn", "noargpop", "public", "return", "sizeof",
		"switch", "try", "union", "while", NULL
	};
	if (word_in (s, types)) {
		return TK_TYPE;
	}
	if (word_in (s, keywords)) {
		return TK_KEYWORD;
	}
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

static const char *const puncts[] = {
	"<<=", ">>=", "...",
	"==", "!=", "<=", ">=", "&&", "||", "^^", "<<", ">>",
	"+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "++", "--", "->", "$$",
	"+", "-", "*", "/", "%", "&", "|", "^", "~", "!", "<", ">", "=",
	"(", ")", "{", "}", "[", "]", ",", ";", ":", ".", "`", "#", "?",
	"@", "$",
	NULL
};

/* Tokenize a NUL-terminated buffer into a raw token list (directives kept). */
HcToken *hc_tokenize(Aholyc *cc, const char *src, const char *fname) {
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
			for (int i = 0; puncts[i]; i++) {
				size_t l = strlen (puncts[i]);
				if (!strncmp (p, puncts[i], l)) {
					t = new_token (&tz, TK_PUNCT);
					t->str = (char *)puncts[i];
					t->len = l;
					p += l;
					break;
				}
			}
			if (!t) {
				hc_error (cc, "%s:%d: stray character '%c' (0x%02x)",
					fname, tz.line, *p, (unsigned char)*p);
			}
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
	return head.next;
}

char *hc_search_include(Aholyc *cc, const char *name,
		const char *from_file) {
	/* relative to including file first */
	const char *slash = from_file? strrchr (from_file, '/'): NULL;
	if (slash) {
		char *dir = hc_xstrdup (cc, from_file);
		dir[slash - from_file] = 0;
		char *path = hc_xasprintf (cc, "%s/%s", dir, name);
		FILE *f = fopen (path, "r");
		if (f) {
			fclose (f);
			return path;
		}
	}
	char *local = name[0] == '/'? hc_xstrdup (cc, name):
		hc_xasprintf (cc, "%s/%s", cc->cwd, name);
	FILE *f = fopen (local, "r");
	if (f) {
		fclose (f);
		return local;
	}
	for (AholyIncDir *d = cc->inc_dirs; d; d = d->next) {
		char *path = hc_xasprintf (cc, "%s/%s", d->dir, name);
		f = fopen (path, "r");
		if (f) {
			fclose (f);
			return path;
		}
	}
	return NULL;
}

/* append list b after a, dropping a's EOF */
HcToken *hc_token_join(HcToken *a, HcToken *b) {
	if (!a || a->kind == TK_EOF) {
		return b;
	}
	HcToken *q = a;
	while (q->next && q->next->kind != TK_EOF) {
		q = q->next;
	}
	q->next = b;
	return a;
}
