/* aholyc token-level preprocessor: directives (#include, #define, #undef,
 * conditionals, #assert, #exe), object-macro expansion,
 * and #if/#assert constant-expression evaluation. Split out of lex.c; it
 * shares the tokenizer (tokenize) and include-path search (search_include). */
#include "aholyc.h"
#include "policy.h"
#include "cf_str.h"

struct AholyMacro { AholyMacro *next; const char *name; HcToken *body; };

/* Return the link as well as the entry so #undef can unlink in place. */
static AholyMacro **macro_slot(Aholyc *cc, const char *name) {
	unsigned bucket = cf_str_hash (cf_str_cstr (name)) % HC_MACRO_BUCKETS;
	AholyMacro **slot = &cc->macros[bucket];
	while (*slot && strcmp ((*slot)->name, name)) slot = &(*slot)->next;
	return slot;
}

static AholyMacro *find_macro(Aholyc *cc, const char *name) {
	return *macro_slot (cc, name);
}

static void define_macro(Aholyc *cc, const char *name, HcToken *body) {
	AholyMacro **slot = macro_slot (cc, name);
	if (!*slot) {
		*slot = hc_xcalloc (cc, 1, sizeof(**slot));
		(*slot)->name = name;
	}
	(*slot)->body = body;
}

static bool tok_is_word(HcToken *t) {
	return t && (t->kind == TK_ID || t->kind == TK_KEYWORD ||
		t->kind == TK_TYPE);
}

static bool tok_is(HcToken *t, const char *s) {
	return t && (tok_is_word (t) || t->kind == TK_PUNCT) &&
		t->str && !strcmp (t->str, s);
}

/* Keep the definition intact. Reuse the invocation for the first token
 * unless we still need its hints to merge with the expanded declaration. */
static HcToken *expand_macro(Aholyc *cc, AholyMacro *m, HcToken *use) {
	HcToken *rest = use->next, *head = NULL, **tail = &head;
	char *file = use->file;
	int line = use->line;
	bool reuse = !use->hint_bits && !use->hint_align && !use->hints;
	for (HcToken *b = m->body; b; b = b->next) {
		/* AUDIT[BLACK] HOLYC-01 (source): mutual macro recursion (#define A B / B A) hangs forever */
		HcToken *t = reuse && !head? use: hc_xmalloc (cc, sizeof(*t));
		*t = *b;
		t->file = file;
		t->line = line;
		if (b->kind == TK_ID && !strcmp (b->str, m->name)) t->no_expand = true;
		*tail = t;
		tail = &t->next;
	}
	*tail = rest;
	return head;
}

/* __FILE__, __DIR__ and __LINE__ are TempleOS predefined names that follow
 * the token using them, so they are expanded here instead of via #define.
 * A user #define of the same name takes precedence. */
static void expand_location(Aholyc *cc, HcToken *t) {
	if (strncmp (t->str, "__", 2)) return;
	if (!strcmp (t->str, "__LINE__")) {
		t->kind = TK_NUM;
		t->ival = t->line;
		t->str = NULL;
		t->len = 0;
	} else if (!strcmp (t->str, "__FILE__") || !strcmp (t->str, "__DIR__")) {
		char *s = t->file? t->file: "";
		if (t->str[2] == 'D') {
			char *slash = strrchr (s, '/');
			if (slash) {
				size_t len = slash - s;
				s = memcpy (hc_xmalloc (cc, len + 1), s, len);
				s[len] = 0;
			} else {
				s = ".";
			}
		}
		t->kind = TK_STR;
		t->str = s;
		t->len = strlen (s);
	}
}

static HcToken *new_eof(Aholyc *cc, HcToken *near) {
	HcToken *t = hc_xcalloc (cc, 1, sizeof(*t));
	t->kind = TK_EOF;
	t->cc = cc;
	if (near) {
		t->file = near->file;
		t->line = near->line;
	}
	return t;
}

/* ---- #if/#assert constant-expression evaluation (token-level) -------- */

/* Object-macro-expand a directive line's tokens, resolving defined(X) /
 * defined X (whose operand is never expanded) to 1/0. EOF-terminated. */
static HcToken *pp_expand(Aholyc *cc, HcToken *head) {
	HcToken **link = &head;
	while ((*link)->kind != TK_EOF) {
		HcToken *t = *link;
		if (t->kind == TK_ID && !t->no_expand) {
			if (!strcmp (t->str, "defined")) {
				HcToken *a = t->next;
				bool paren = tok_is (a, "(");
				if (paren) a = a->next;
				if (a->kind != TK_ID) hc_error_tok (cc, t, "defined expects a name");
				if (paren && !tok_is (a->next, ")")) hc_error_tok (cc, t, "defined missing ')'");
				t->kind = TK_NUM;
				t->ival = find_macro (cc, a->str) != NULL;
				t->str = NULL;
				t->len = 0;
				t->next = paren? a->next->next: a->next;
			} else {
				AholyMacro *m = find_macro (cc, t->str);
				if (m) {
					*link = expand_macro (cc, m, t);
					continue;
				}
			}
		}
		link = &t->next;
	}
	return head;
}

/* #if uses the language precedence, but comparisons associate left and
 * both operands of logical operators are evaluated. */
static int64_t pp_expr(Aholyc *cc, HcToken **pp, int min_prec);

static int64_t pp_prim(Aholyc *cc, HcToken **pp) {
	HcToken *t = *pp;
	if (tok_is (t, "(")) {
		*pp = t->next;
		int64_t v = pp_expr (cc, pp, PREC_LOGOR);
		if (!tok_is (*pp, ")")) {
			hc_error_tok (cc, *pp, "expected ')' in constant expression");
		}
		*pp = (*pp)->next;
		return v;
	}
	if (t->kind == TK_NUM || t->kind == TK_CHR) {
		*pp = t->next;
		return t->ival;
	}
	if (t->kind == TK_ID) {   /* undefined name */
		*pp = t->next;
		return 0;
	}
	hc_error_tok (cc, t, "malformed constant expression");
	return 0;
}

static int64_t pp_unary(Aholyc *cc, HcToken **pp) {
	if (tok_is (*pp, "!")) { *pp = (*pp)->next; return !pp_unary (cc, pp); }
	if (tok_is (*pp, "~")) { *pp = (*pp)->next; return ~pp_unary (cc, pp); }
	if (tok_is (*pp, "-")) { *pp = (*pp)->next; return -pp_unary (cc, pp); }
	if (tok_is (*pp, "+")) { *pp = (*pp)->next; return pp_unary (cc, pp); }
	return pp_prim (cc, pp);
}

static int64_t pp_expr(Aholyc *cc, HcToken **pp, int min_prec) {
	int64_t v = pp_unary (cc, pp);
	for (;;) {
		HcToken *t = *pp;
		const HcOperator *op = hc_operator (t);
		if (op->prec < min_prec || op->kind == ND_POW) return v;
		*pp = t->next;
		/* AUDIT[ORANGE] HOLYC-12 (source): #if evaluates &&/|| eagerly; unchecked INT64_MIN/-1 UB */
		int64_t r = pp_expr (cc, pp, op->prec + 1);
		switch (op->kind) {
		case ND_SHL: v = (uint64_t)v << (r & 63); break;
		case ND_SHR: v >>= r & 63; break;
		case ND_MUL: v *= r; break;
		case ND_DIV: case ND_MOD:
			if (!r) hc_error_tok (cc, t, "division by zero in constant expression");
			v = op->kind == ND_DIV? v / r: v % r;
			break;
		case ND_AND: v &= r; break;
		case ND_XOR: v ^= r; break;
		case ND_OR: v |= r; break;
		case ND_ADD: v += r; break;
		case ND_SUB: v -= r; break;
		case ND_LT: v = op->text[0] == '>'? v > r: v < r; break;
		case ND_LE: v = op->text[0] == '>'? v >= r: v <= r; break;
		case ND_EQ: v = v == r; break;
		case ND_NE: v = v != r; break;
		case ND_LOGAND: v = v && r; break;
		case ND_LOGXOR: v = !v != !r; break;
		case ND_LOGOR: v = v || r; break;
		default: hc_error_tok (cc, t, "invalid preprocessor operator");
		}
	}
}

/* Stop at a sibling branch, ignoring any conditionals nested in it. */
static HcToken *skip_cond(HcToken *t) {
	int depth = 0;
	while (t->kind != TK_EOF) {
		if (t->at_bol && tok_is (t, "#")) {
			HcToken *d = t->next;
			if (tok_is_word (d) && CF_CSTR_PREFIX(d->str, "if")) {
				depth++;
			} else if (tok_is (d, "endif")) {
				if (!depth) return d;
				depth--;
			} else if (!depth && (tok_is (d, "elif") || tok_is (d, "else"))) {
				return d;
			}
		}
		t = t->next;
	}
	hc_error_tok (t->cc, t, "unterminated conditional directive");
}

/* Evaluate the constant expression on directive d's line (used by #if and
 * #assert): collect the rest of the line, macro-expand it, and evaluate it.
 * *after receives the first token past the line. */
static int64_t pp_eval_line(Aholyc *cc, HcToken *d, HcToken **after) {
	HcToken *last = d;
	while (last->next->kind != TK_EOF && !last->next->at_bol) last = last->next;
	if (last == d) hc_error_tok (cc, d, "#%s expects an expression", d->str);
	*after = last->next;
	last->next = new_eof (cc, d);
	HcToken *ex = pp_expand (cc, d->next);
	int64_t val = pp_expr (cc, &ex, PREC_LOGOR);
	if (ex->kind != TK_EOF) {
		hc_error_tok (cc, ex, "#%s: unexpected token in expression", d->str);
	}
	return val;
}

/* Once a branch matches, preprocessing resumes in its body. The next
 * sibling directive skips the rest without evaluating dead expressions. */
static HcToken *select_branch(Aholyc *cc, HcToken *d, int *depth) {
	HcToken *body = d->next;
	bool live;
	if (tok_is (d, "if")) {
		live = pp_eval_line (cc, d, &body) != 0;
	} else {
		const char *name;
		if (tok_is (d, "ifjit")) {
			hc_require_extension (cc, d, "#ifjit");
			name = "__HCC_JIT__";
		} else if (tok_is (d, "ifaot")) {
			hc_require_extension (cc, d, "#ifaot");
			name = "__HCC_AOT__";
		} else {
			if (body->kind != TK_ID || body->at_bol) {
				hc_error_tok (cc, d, "#%s expects a name", d->str);
			}
			name = body->str;
			body = body->next;
		}
		live = find_macro (cc, name) != NULL;
		if (tok_is (d, "ifndef")) live = !live;
	}
	while (!live) {
		d = skip_cond (body);
		body = d->next;
		if (tok_is (d, "endif")) return body;
		if (tok_is (d, "else")) break;
		hc_require_extension (cc, d, "#elif");
		live = pp_eval_line (cc, d, &body) != 0;
	}
	(*depth)++;
	return body;
}

/* One argument token resolved to a constant string, or NULL: a literal,
 * __DIR__/__FILE__ (expand_location), or an object macro with a single
 * string body. */
static char *pp_str_arg(Aholyc *cc, HcToken *s) {
	if (!s) {
		return NULL;
	}
	if (s->kind == TK_STR) {
		return s->str;
	}
	if (s->kind == TK_ID && !s->no_expand) {
		AholyMacro *m = find_macro (cc, s->str);
		if (m) return m->body && m->body->kind == TK_STR && !m->body->next? m->body->str: NULL;
		expand_location (cc, s);
		if (s->kind == TK_STR) return s->str;
	}
	return NULL;
}

/* The TempleOS global-space idiom `Cd(__DIR__);;` before a run of
 * #includes is a compile-time directory change: it sets this compiler
 * instance's cwd for later include resolution and drops out of the
 * program, exactly like the #exe {Cd(...);} form. Only a top-level
 * statement whose argument is a constant string can be evaluated;
 * anything else falls through to the parser. */
static HcToken *pp_toplevel_cd(Aholyc *cc, HcToken *t) {
	HcToken *a = t->next;
	HcToken *c = a && a->next? a->next->next: NULL;
	HcToken *e = c? c->next: NULL;
	if (!tok_is (t, "Cd") || find_macro (cc, t->str) ||
	    !tok_is (a, "(") || !tok_is (c, ")") || !tok_is (e, ";")) {
		return NULL;
	}
	char *path = pp_str_arg (cc, a->next);
	if (!path) {
		return NULL;
	}
	if (!hc_lex_set_cwd (cc, path)) {
		hc_error_tok (cc, t, "Cd: directory not found \"%s\"", path);
	}
	return e->next;
}

/* Resolve directives and expand macros. Consumes raw list, returns clean list. */
HcTokens hc_lex_preprocess(Aholyc *cc, HcToken *tok) {
	HcToken head = {0};
	HcToken *cur = &head;
	int cond_depth = 0;
	int braces = 0, parens = 0, brackets = 0;
	bool remember = cc->pp_depth++ == 0;
	if (cc->pp_depth > 32) hc_error (cc, "#exe nesting limit exceeded");

	while (tok && tok->kind != TK_EOF) {
		if (tok->at_bol && tok_is (tok, "#")) {
			HcToken *d = tok->next;
			int dline = tok->line;
			if (!tok_is_word (d)) {
				hc_error_tok (cc, tok, "invalid preprocessor directive");
			}
			/* AUDIT[ORANGE] HOLYC-13 (source): no #include depth limit; #define accepts newline before name */
			if (!strcmp (d->str, "include")) {
				HcToken *f = d->next;
				if (f->kind != TK_STR) {
					hc_error_tok (cc, f, "#include expects \"file\" (HolyC has no <>)");
				}
				char *path = hc_search_include (cc, f->str, f->file);
				if (!path) {
					hc_error_tok (cc, f, "cannot find include file \"%s\"", f->str);
				}
				char *src = hc_read_source (cc, path);
				if (!src) {
					hc_error_tok (cc, f, "cannot read \"%s\"", path);
				}
				tok = hc_token_join (hc_tokenize (cc, src, path), f->next);
				continue;
			}
			if (!strcmp (d->str, "define")) {
				HcToken *n = d->next;
				if (n->kind != TK_ID) {
					hc_error_tok (cc, n, "#define expects a name");
				}
				if (tok_is (n->next, "(") && !n->next->has_space && !n->next->at_bol) {
					hc_error_tok (cc, n, "function-like macros are not supported");
				}
				HcToken *last = n;
				/* AUDIT[RED] HOLYC-04 (source): ExeStreamSet(NULL)+directive causes NULL deref SIGSEGV */
				while (last->next->kind != TK_EOF && !last->next->at_bol) last = last->next;
				tok = last->next;
				last->next = NULL;
				define_macro (cc, n->str, n->next);
				continue;
			}
			if (!strcmp (d->str, "undef")) {
				HcToken *n = d->next;
				if (n->kind != TK_ID) {
					hc_error_tok (cc, n, "#undef expects a name");
				}
				AholyMacro **slot = macro_slot (cc, n->str);
				if (*slot) *slot = (*slot)->next;
				tok = n->next;
				continue;
			}
			if (tok_is (d, "if") || tok_is (d, "ifdef") || tok_is (d, "ifndef") ||
			    tok_is (d, "ifjit") || tok_is (d, "ifaot")) {
				tok = select_branch (cc, d, &cond_depth);
				continue;
			}
			if (!strcmp (d->str, "assert")) {
				/* warn (but keep compiling) when the expression is false */
				HcToken *b;
				if (!pp_eval_line (cc, d, &b)) {
					hc_warn_tok (cc, d, "assertion failed");
				}
				tok = b;
				continue;
			}
			if (tok_is (d, "elif") || tok_is (d, "else") || tok_is (d, "endif")) {
				if (cond_depth <= 0) {
					hc_error_tok (cc, d, "#%s without #if", d->str);
				}
				while (!tok_is (d, "endif")) {
					if (tok_is (d, "elif")) hc_require_extension (cc, d, "#elif");
					d = skip_cond (d->next);
				}
				cond_depth--;
				tok = d->next;
				continue;
			}
			if (!strcmp (d->str, "exe")) {
				if (cf_safe_enabled()) {
					hc_error_tok (cc, d, "#exe is disabled in safe mode");
				}
				/* compile-time execution: cut the {...} body out,
				 * JIT it (exe.c), splice its StreamPrint output in */
				HcToken *b = d->next;
				if (!tok_is (b, "{")) {
					hc_error_tok (cc, b, "#exe expects '{'");
				}
				HcToken *prev = b, *q = b->next;
				int depth = 1;
				while (q->kind != TK_EOF) {
					if (tok_is (q, "{")) {
						depth++;
					} else if (tok_is (q, "}") && --depth == 0) {
						break;
					}
					prev = q;
					q = q->next;
				}
				if (q->kind == TK_EOF) {
					hc_error_tok (cc, b, "unterminated #exe{}");
				}
				HcToken *rest = q->next;
				prev->next = new_eof (cc, prev);
				HcToken *body = prev == b? prev->next: b->next;
				if (++cc->exe_serial > 256) hc_error_tok (cc, d, "too many #exe blocks");
				if (remember) cc->exe_prefix = head.next;
				char *out = hc_exe_run (cc, body, &rest);
				tok = hc_token_join (hc_tokenize (cc, out, "<exe>"), rest);
				continue;
			}
			/* TempleOS doc directives: ignore rest of line */
			if (!strcmp (d->str, "help_index") || !strcmp (d->str, "help_file")) {
				HcToken *b = d->next;
				while (b->kind != TK_EOF && b->line == dline && !b->at_bol) b = b->next;
				tok = b;
				continue;
			}
			hc_error_tok (cc, d, "unknown directive #%s", d->str);
		}
		if (tok->kind == TK_ID && !tok->no_expand) {
			AholyMacro *m = find_macro (cc, tok->str);
			if (m) {
				HcToken *expanded = expand_macro (cc, m, tok);
				if (expanded != tok) hc_lex_hints_inherit (cc, tok, expanded);
				tok = expanded;
				continue;
			}
			expand_location (cc, tok);
		}
		/* AUDIT[RED] HOLYC-11 (source): top-level Cd() check omits parens==0, eating Cd in for() */
		if (braces == 0 && (cur == &head || tok_is (cur, ";"))) {
			HcToken *cd = pp_toplevel_cd (cc, tok);
			if (cd) {
				tok = cd;
				continue;
			}
		}
		cur->next = tok;
		cur = tok;
		/* #exe borrows the completed part of this output list. hc_exe_run
		 * restores its tail before preprocessing resumes. */
		if (tok->kind == TK_PUNCT) {
			char c = tok->str[0];
			switch (c) {
			case '{': braces++; break;
			case '}': if (braces) braces--; break;
			case '(': parens++; break;
			case ')': if (parens) parens--; break;
			case '[': brackets++; break;
			case ']': if (brackets) brackets--; break;
			}
			if (remember && (c == '}' || c == ';') && !braces && !parens && !brackets)
				cc->exe_prefix_visible_tail = tok;
		}
		tok = tok->next;
	}
	if (cond_depth) hc_error_tok (cc, tok, "unterminated conditional directive");
	cur->next = tok? tok: new_eof (cc, cur == &head? NULL: cur);
	cc->pp_depth--;
	return (HcTokens){head.next, cur == &head? NULL: cur};
}

void hc_lex_define(Aholyc *cc, const char *name, const char *value) {
	HcToken *body = NULL;
	if (value && *value) body = hc_token_join (hc_tokenize (cc, value, "<cmdline>"), NULL);
	define_macro (cc, name, body);
}
