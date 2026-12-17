/* aholyc token-level preprocessor: directives (#include, #define, #undef,
 * conditionals, #assert, #exe), object-macro expansion,
 * and #if/#assert constant-expression evaluation. Split out of lex.c; it
 * shares the tokenizer (tokenize) and include-path search (search_include). */
#include "aholyc.h"

struct AholyMacro { AholyMacro *next; char *name; HcToken *body; };

static AholyMacro *find_macro(Aholyc *cc, const char *name) {
	for (AholyMacro *m = cc->macros; m; m = m->next) {
		if (!strcmp(m->name, name)) {
			return m;
		}
	}
	return NULL;
}

static bool tok_is_word(HcToken *t) {
	return t && (t->kind == TK_ID || t->kind == TK_KEYWORD ||
		t->kind == TK_TYPE);
}

static bool tok_is(HcToken *t, const char *s) {
	return t && (tok_is_word (t) || t->kind == TK_PUNCT) &&
		t->str && !strcmp (t->str, s);
}

static HcToken *copy_token(Aholyc *cc, HcToken *t) {
	HcToken *n = hc_xmalloc (cc, sizeof(HcToken));
	*n = *t;
	n->next = NULL;
	return n;
}

static void remember_exe_prefix(Aholyc *cc, HcToken *t) {
	HcToken *n = copy_token (cc, t);
	if (cc->exe_prefix_tail) {
		cc->exe_prefix_tail->next = n;
	} else {
		cc->exe_prefix = n;
	}
	cc->exe_prefix_tail = n;
	if (n->kind != TK_PUNCT || !n->str) {
		return;
	}
	if (!strcmp (n->str, "{")) {
		cc->pp_brace_depth++;
	} else if (!strcmp (n->str, "}")) {
		if (cc->pp_brace_depth > 0) {
			cc->pp_brace_depth--;
		}
	} else if (!strcmp (n->str, "(")) {
		cc->pp_paren_depth++;
	} else if (!strcmp (n->str, ")")) {
		if (cc->pp_paren_depth > 0) {
			cc->pp_paren_depth--;
		}
	} else if (!strcmp (n->str, "[")) {
		cc->pp_bracket_depth++;
	} else if (!strcmp (n->str, "]")) {
		if (cc->pp_bracket_depth > 0) {
			cc->pp_bracket_depth--;
		}
	}
	if ((!strcmp (n->str, "}") || !strcmp (n->str, ";")) &&
	    cc->pp_brace_depth == 0 && cc->pp_paren_depth == 0 &&
	    cc->pp_bracket_depth == 0) {
		cc->exe_prefix_visible_tail = n;
	}
}

/* __FILE__, __DIR__ and __LINE__ are TempleOS predefined names that follow
 * the token using them, so they are expanded here instead of via #define.
 * A user #define of the same name takes precedence. */
static HcToken *location_token(Aholyc *cc, HcToken *t) {
	if (strncmp (t->str, "__", 2) || find_macro (cc, t->str)) {
		return NULL;
	}
	HcToken *n = NULL;
	if (!strcmp (t->str, "__LINE__")) {
		n = copy_token (cc, t);
		n->kind = TK_NUM;
		n->ival = t->line;
		n->str = NULL;
		n->len = 0;
	} else if (!strcmp (t->str, "__FILE__") || !strcmp (t->str, "__DIR__")) {
		char *s = hc_xstrdup (cc, t->file? t->file: "");
		if (t->str[2] == 'D') {
			char *sl = strrchr (s, '/');
			if (sl) {
				*sl = 0;
			} else {
				strcpy (s, ".");
			}
		}
		n = copy_token (cc, t);
		n->kind = TK_STR;
		n->str = s;
		n->len = strlen (s);
	}
	return n;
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
static HcToken *pp_expand(Aholyc *cc, HcToken *w) {
	HcToken head = {0};
	HcToken *cur = &head;
	while (w && w->kind != TK_EOF) {
		if (w->kind == TK_ID && !w->no_expand &&
		    !strcmp (w->str, "defined")) {
			HcToken *a = w->next;
			bool paren = tok_is (a, "(");
			if (paren) a = a->next;
			if (a->kind != TK_ID) {
				hc_error_tok (cc, w, "defined expects a name");
			}
			bool def = find_macro (cc, a->str) != NULL;
			HcToken *after = a->next;
			if (paren) {
				if (!tok_is (after, ")")) {
					hc_error_tok (cc, w, "defined missing ')'");
				}
				after = after->next;
			}
			HcToken *nt = copy_token (cc, w);
			nt->kind = TK_NUM;
			nt->ival = def;
			nt->str = NULL;
			cur->next = nt;
			cur = nt;
			w = after;
			continue;
		}
		if (w->kind == TK_ID && !w->no_expand) {
			AholyMacro *m = find_macro (cc, w->str);
			if (m) {
				HcToken bh = {0};
				HcToken *bc = &bh;
				for (HcToken *b = m->body; b; b = b->next) {
					bc->next = copy_token (cc, b);
					if (b->kind == TK_ID && !strcmp (b->str, m->name)) {
						bc->next->no_expand = true;
					}
					bc = bc->next;
				}
				bc->next = w->next;
				w = bh.next? bh.next: w->next;
				continue;
			}
		}
		HcToken *nx = w->next;
		cur->next = w;
		cur = w;
		cur->next = NULL;
		w = nx;
	}
	cur->next = w? w: new_eof (cc, NULL);
	return head.next;
}

/* Recursive-descent integer evaluator in HolyC precedence (shifts bind
 * tighter than *, which binds tighter than the bitwise ops; doc/language.md).
 * A residual identifier is 0 (C-style). Comparisons are left-associative,
 * i.e. not chained. */
static int64_t pp_or(Aholyc *cc, HcToken **pp);

static int64_t pp_prim(Aholyc *cc, HcToken **pp) {
	HcToken *t = *pp;
	if (tok_is (t, "(")) {
		*pp = t->next;
		int64_t v = pp_or (cc, pp);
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

static int64_t pp_shift(Aholyc *cc, HcToken **pp) {
	int64_t v = pp_unary (cc, pp);
	for (;;) {
		if (tok_is (*pp, "<<")) { *pp = (*pp)->next; v <<= pp_unary (cc, pp); }
		else if (tok_is (*pp, ">>")) { *pp = (*pp)->next; v >>= pp_unary (cc, pp); }
		else return v;
	}
}

static int64_t pp_mul(Aholyc *cc, HcToken **pp) {
	int64_t v = pp_shift (cc, pp);
	for (;;) {
		if (tok_is (*pp, "*")) { *pp = (*pp)->next; v *= pp_shift (cc, pp); }
		else if (tok_is (*pp, "/")) {
			*pp = (*pp)->next;
			int64_t d = pp_shift (cc, pp);
			if (!d) hc_error_tok (cc, *pp, "division by zero in constant expression");
			v /= d;
		} else if (tok_is (*pp, "%")) {
			*pp = (*pp)->next;
			int64_t d = pp_shift (cc, pp);
			if (!d) hc_error_tok (cc, *pp, "division by zero in constant expression");
			v %= d;
		} else return v;
	}
}

static int64_t pp_band(Aholyc *cc, HcToken **pp) {
	int64_t v = pp_mul (cc, pp);
	while (tok_is (*pp, "&")) { *pp = (*pp)->next; v &= pp_mul (cc, pp); }
	return v;
}

static int64_t pp_bxor(Aholyc *cc, HcToken **pp) {
	int64_t v = pp_band (cc, pp);
	while (tok_is (*pp, "^")) { *pp = (*pp)->next; v ^= pp_band (cc, pp); }
	return v;
}

static int64_t pp_bor(Aholyc *cc, HcToken **pp) {
	int64_t v = pp_bxor (cc, pp);
	while (tok_is (*pp, "|")) { *pp = (*pp)->next; v |= pp_bxor (cc, pp); }
	return v;
}

static int64_t pp_addsub(Aholyc *cc, HcToken **pp) {
	int64_t v = pp_bor (cc, pp);
	for (;;) {
		if (tok_is (*pp, "+")) { *pp = (*pp)->next; v += pp_bor (cc, pp); }
		else if (tok_is (*pp, "-")) { *pp = (*pp)->next; v -= pp_bor (cc, pp); }
		else return v;
	}
}

static int64_t pp_rel(Aholyc *cc, HcToken **pp) {
	int64_t v = pp_addsub (cc, pp);
	for (;;) {
		if (tok_is (*pp, "<")) { *pp = (*pp)->next; v = v < pp_addsub (cc, pp); }
		else if (tok_is (*pp, ">")) { *pp = (*pp)->next; v = v > pp_addsub (cc, pp); }
		else if (tok_is (*pp, "<=")) { *pp = (*pp)->next; v = v <= pp_addsub (cc, pp); }
		else if (tok_is (*pp, ">=")) { *pp = (*pp)->next; v = v >= pp_addsub (cc, pp); }
		else return v;
	}
}

static int64_t pp_eq(Aholyc *cc, HcToken **pp) {
	int64_t v = pp_rel (cc, pp);
	for (;;) {
		if (tok_is (*pp, "==")) { *pp = (*pp)->next; v = v == pp_rel (cc, pp); }
		else if (tok_is (*pp, "!=")) { *pp = (*pp)->next; v = v != pp_rel (cc, pp); }
		else return v;
	}
}

static int64_t pp_logand(Aholyc *cc, HcToken **pp) {
	int64_t v = pp_eq (cc, pp);
	while (tok_is (*pp, "&&")) { *pp = (*pp)->next; int64_t r = pp_eq (cc, pp); v = v && r; }
	return v;
}

static int64_t pp_logxor(Aholyc *cc, HcToken **pp) {
	int64_t v = pp_logand (cc, pp);
	while (tok_is (*pp, "^^")) { *pp = (*pp)->next; int64_t r = pp_logand (cc, pp); v = !v != !r; }
	return v;
}

static int64_t pp_or(Aholyc *cc, HcToken **pp) {
	int64_t v = pp_logxor (cc, pp);
	while (tok_is (*pp, "||")) { *pp = (*pp)->next; int64_t r = pp_logxor (cc, pp); v = v || r; }
	return v;
}

/* Stop at a sibling branch, ignoring any conditionals nested in it. */
static HcToken *skip_cond(HcToken *t) {
	int depth = 0;
	while (t->kind != TK_EOF) {
		if (t->at_bol && tok_is (t, "#")) {
			HcToken *d = t->next;
			if (tok_is_word (d) && !strncmp (d->str, "if", 2)) {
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
	HcToken lh = {0};
	HcToken *lc = &lh;
	HcToken *b = d->next;
	while (b->kind != TK_EOF && !b->at_bol) {
		lc->next = copy_token (cc, b);
		lc = lc->next;
		b = b->next;
	}
	if (!lh.next) {
		hc_error_tok (cc, d, "#%s expects an expression", d->str);
	}
	lc->next = new_eof (cc, d);
	HcToken *ex = pp_expand (cc, lh.next);
	int64_t val = pp_or (cc, &ex);
	if (ex->kind != TK_EOF) {
		hc_error_tok (cc, ex, "#%s: unexpected token in expression", d->str);
	}
	*after = b;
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
 * __DIR__/__FILE__ (location_token), or an object macro with a single
 * string body. */
static char *pp_str_arg(Aholyc *cc, HcToken *s) {
	if (!s) {
		return NULL;
	}
	if (s->kind == TK_STR) {
		return s->str;
	}
	if (s->kind == TK_ID && !s->no_expand) {
		HcToken *loc = location_token (cc, s);
		if (loc && loc->kind == TK_STR) {
			return loc->str;
		}
		AholyMacro *m = find_macro (cc, s->str);
		if (m && m->body && m->body->kind == TK_STR && !m->body->next) {
			return m->body->str;
		}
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
HcToken *hc_lex_preprocess(Aholyc *cc, HcToken *tok) {
	HcToken head = {0};
	HcToken *cur = &head;
	int cond_depth = 0;
	int braces = 0;
	bool remember = cc->pp_depth++ == 0;
	if (cc->pp_depth > 32) hc_error (cc, "#exe nesting limit exceeded");

	while (tok && tok->kind != TK_EOF) {
		if (tok->at_bol && tok_is (tok, "#")) {
			HcToken *d = tok->next;
			int dline = tok->line;
			if (!tok_is_word (d)) {
				hc_error_tok (cc, tok, "invalid preprocessor directive");
			}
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
				HcToken *inc = hc_tokenize (cc, src, path);
				/* splice: inc-list (minus EOF) then rest */
				HcToken *rest = f->next;
				HcToken *q = inc;
				if (q->kind == TK_EOF) {
					tok = rest;
					continue;
				}
				while (q->next && q->next->kind != TK_EOF) q = q->next;
				q->next = rest;
				tok = inc;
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
				AholyMacro *m = find_macro (cc, n->str);
				if (!m) {
					m = hc_xcalloc (cc, 1, sizeof(*m));
					m->name = hc_xstrdup (cc, n->str);
					m->next = cc->macros;
					cc->macros = m;
				}
				m->body = NULL;
				HcToken *b = n->next;
				HcToken bh = {0};
				HcToken *bc = &bh;
				while (b->kind != TK_EOF && !b->at_bol) {
					bc->next = copy_token (cc, b);
					bc = bc->next;
					b = b->next;
				}
				m->body = bh.next;
				tok = b;
				continue;
			}
			if (!strcmp (d->str, "undef")) {
				HcToken *n = d->next;
				if (n->kind != TK_ID) {
					hc_error_tok (cc, n, "#undef expects a name");
				}
				AholyMacro *m = find_macro (cc, n->str);
				if (m) {
					*m->name = 0; /* dead */
				}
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
				char *out = hc_exe_run (cc, body, &rest);
				HcToken *inj = hc_tokenize (cc, out, "<exe>");
				if (inj->kind == TK_EOF) {
					tok = rest;
				} else {
					HcToken *e = inj;
					while (e->next && e->next->kind != TK_EOF) {
						e = e->next;
					}
					e->next = rest;
					tok = inj;
				}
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
			HcToken *loc = location_token (cc, tok);
			if (loc) {
				loc->next = tok->next;
				tok = loc;
			}
			AholyMacro *m = loc? NULL: find_macro (cc, tok->str);
			if (m) {
				if (!m->body) {
					hc_lex_hints_inherit (cc, tok, tok->next);
					tok = tok->next;
					continue;
				}
				/* splice a copy of the body; guard self-reference */
				HcToken bh = {0};
				HcToken *bc = &bh;
				for (HcToken *b = m->body; b; b = b->next) {
					bc->next = copy_token (cc, b);
					bc->next->file = tok->file;
					bc->next->line = tok->line;
					if (b->kind == TK_ID && !strcmp (b->str, m->name)) {
						bc->next->no_expand = true;
					}
					bc = bc->next;
				}
				bc->next = tok->next;
				hc_lex_hints_inherit (cc, tok, bh.next);
				tok = bh.next;
				continue;
			}
		}
		if (braces == 0 && (cur == &head || tok_is (cur, ";"))) {
			HcToken *cd = pp_toplevel_cd (cc, tok);
			if (cd) {
				tok = cd;
				continue;
			}
		}
		cur->next = tok;
		cur = tok;
		if (tok_is (tok, "{")) {
			braces++;
		} else if (tok_is (tok, "}") && braces > 0) {
			braces--;
		}
		if (remember) {
			remember_exe_prefix (cc, tok);
		}
		HcToken *nx = tok->next;
		cur->next = NULL;
		tok = nx;
	}
	if (cond_depth) hc_error_tok (cc, tok, "unterminated conditional directive");
	cur->next = tok? tok: new_eof (cc, cur == &head? NULL: cur);
	cc->pp_depth--;
	return head.next;
}

void hc_lex_define(Aholyc *cc, const char *name, const char *value) {
	/* reuse a live entry so redefinition replaces instead of stacking
	 * (#undef kills one entry; stacking would resurrect the old one) */
	AholyMacro *m = find_macro (cc, name);
	if (!m) {
		m = hc_xcalloc (cc, 1, sizeof(*m));
		m->name = hc_xstrdup (cc, name);
		m->next = cc->macros;
		cc->macros = m;
	}
	m->body = NULL;
	if (value && *value) {
		HcToken *t = hc_tokenize (cc, value, "<cmdline>");
		/* drop EOF */
		if (t->kind == TK_EOF) {
			t = NULL;
		} else {
			HcToken *q = t;
			while (q->next && q->next->kind != TK_EOF) q = q->next;
			q->next = NULL;
		}
		m->body = t;
	}
}
