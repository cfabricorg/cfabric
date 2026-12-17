/* aholyc parser: HolyC grammar -> core AST.
 * Sugar (default args, implicit Print, switch, range comparisons, ++/--,
 * compound assignment) is lowered here so backends stay small.
 */
#include "aholyc.h"

/* ------------------------------------------------------------- type pool */

static const HcType ty_u0_ = { .kind = HC_VOID, .size = 0, .align = 1 };
static const HcType ty_i8_ = { .kind = HC_INT, .size = 1, .align = 1 };
static const HcType ty_u8_ = { .kind = HC_INT, .size = 1, .align = 1, .is_unsigned = true };
static const HcType ty_i16_ = { .kind = HC_INT, .size = 2, .align = 2 };
static const HcType ty_u16_ = { .kind = HC_INT, .size = 2, .align = 2, .is_unsigned = true };
static const HcType ty_i32_ = { .kind = HC_INT, .size = 4, .align = 4 };
static const HcType ty_u32_ = { .kind = HC_INT, .size = 4, .align = 4, .is_unsigned = true };
static const HcType ty_i64_ = { .kind = HC_INT, .size = 8, .align = 8 };
static const HcType ty_u64_ = { .kind = HC_INT, .size = 8, .align = 8, .is_unsigned = true };
static const HcType ty_f64_ = { .kind = HC_F64, .size = 8, .align = 8 };

/* HcType links predate const-qualified AST types. These private aliases are
 * read-only; declaration hints always copy before modifying a primitive. */
static HcType *const ty_u0 = (HcType *)(const void *)&ty_u0_;
static HcType *const ty_i8 = (HcType *)(const void *)&ty_i8_;
static HcType *const ty_u8 = (HcType *)(const void *)&ty_u8_;
static HcType *const ty_i16 = (HcType *)(const void *)&ty_i16_;
static HcType *const ty_u16 = (HcType *)(const void *)&ty_u16_;
static HcType *const ty_i32 = (HcType *)(const void *)&ty_i32_;
static HcType *const ty_u32 = (HcType *)(const void *)&ty_u32_;
static HcType *const ty_i64 = (HcType *)(const void *)&ty_i64_;
static HcType *const ty_u64 = (HcType *)(const void *)&ty_u64_;
static HcType *const ty_f64 = (HcType *)(const void *)&ty_f64_;

static HcType *new_type(Aholyc *cc, HcTypeKind k, int size, int align) {
	HcType *t = hc_xcalloc (cc, 1, sizeof(HcType));
	t->kind = k;
	t->size = size;
	t->align = align;
	return t;
}

static HcType *ptr_to(Aholyc *cc, HcType *base) {
	HcType *t = new_type (cc, HC_PTR, 8, 8);
	t->base = base;
	return t;
}

static HcType *nonnull_ptr_to(Aholyc *cc, HcType *base) {
	HcType *t = ptr_to (cc, base);
	t->nonnull = true;
	return t;
}

static HcType *array_of(Aholyc *cc, HcType *base, int64_t len) {
	if (len < 0 || len > INT32_MAX || (len && base->size > INT32_MAX / len)) {
		hc_error (cc, "invalid array size");
	}
	HcType *t = new_type (cc, HC_ARRAY, base->size * len, base->align);
	t->base = base;
	t->array_len = len;
	return t;
}

static bool is_integer(HcType *ty) { return ty->kind == HC_INT; }
static bool is_ptrish(HcType *ty) { return ty->kind == HC_PTR || ty->kind == HC_ARRAY; }

static HcMember *find_member(HcType *ty, char *name) {
	for (; ty; ty = ty->parent) {
		for (HcMember *m = ty->members; m; m = m->next) {
			if (!strcmp (m->name, name)) {
				return m;
			}
		}
	}
	return NULL;
}

/* --------------------------------------------------------- parser state */

typedef struct VarScope VarScope;
struct VarScope { VarScope *next; char *name; HcObj *var; };

typedef struct Scope Scope;
struct Scope { Scope *next; VarScope *vars; };

typedef struct SwGroup SwGroup;

typedef struct ClassEnt ClassEnt;
struct ClassEnt { ClassEnt *next; char *name; HcType *ty; };

typedef struct LabelRef LabelRef;
struct LabelRef { LabelRef *next; char *name; HcToken *tok; bool defined; };

typedef struct {
	Aholyc *cc;
	HcToken *tk;
	Scope *scope;
	HcProgram *prog;
	HcObj *cur_fn, *fn_locals, *funcs_tail, *globals_tail;
	char *break_label;
	ClassEnt *classes;
	LabelRef *fn_labels;
	AholyAsm *asm_tail;
	int uid_counter, label_counter, asm_counter, class_dol_offset;
	bool in_class_body, align_hints;
} Parser;

/* '$$' inside a class/union body is the offset where the next member will
 * land (TempleOS class_dol_offset); outside it is the current code address. */

/* ------------------------------------------------------------- helpers */

static void enter_scope(Parser *ps) {
	Scope *s = hc_xcalloc (ps->cc, 1, sizeof(Scope));
	s->next = ps->scope;
	ps->scope = s;
}

static void leave_scope(Parser *ps) {
	ps->scope = ps->scope->next;
}

static HcObj *find_var(Parser *ps, const char *name) {
	for (Scope *s = ps->scope; s; s = s->next) {
		for (VarScope *v = s->vars; v; v = v->next) {
			if (!strcmp (v->name, name)) {
				return v->var;
			}
		}
	}
	/* A whole program's top-level code is its synthetic entry function.
	 * Its argc/argv pair is intentionally visible only there: putting these
	 * names in global scope would let ordinary functions capture parameters
	 * that do not belong to their frame. */
	if (ps->prog && ps->cur_fn == ps->prog->startup) {
		for (HcObj *p = ps->prog->startup->params; p; p = p->next) {
			if (!strcmp (p->name, name)) {
				return p;
			}
		}
	}
	return NULL;
}

static void bind_asm_operands(Parser *ps, AholyAsm *a) {
	for (AholyAsmOperand *op = a->operands; op; op = op->next) {
		HcObj *v = find_var (ps, op->name);
		if (!v) hc_error_tok (ps->cc, op->tok, "unknown asm variable '&%s'", op->name);
		op->var = v;
		v->address_taken = true;
	}
}

static HcObj *find_func(Parser *ps, const char *name) {
	for (HcObj *f = ps->prog->funcs; f; f = f->next) {
		if (!strcmp (f->name, name)) {
			return f;
		}
	}
	return NULL;
}

static HcType *find_class(Parser *ps, const char *name) {
	for (ClassEnt *c = ps->classes; c; c = c->next) {
		if (!strcmp (c->name, name)) {
			return c->ty;
		}
	}
	return NULL;
}

static bool is_lexical_name(HcToken *t) {
	return t->kind == TK_ID;
}

static void reject_reserved_name(Parser *ps, HcToken *t, const char *what,
		bool reject_class) {
	if (t->kind == TK_KEYWORD || t->kind == TK_TYPE) {
		hc_error_tok (ps->cc, t, "'%s' is reserved and cannot be used as %s",
			t->str, what);
	}
	if (reject_class && t->kind == TK_ID && find_class (ps, t->str)) {
		hc_error_tok (ps->cc, t, "'%s' is a type name and cannot be used as %s",
			t->str, what);
	}
}

static char *take_name(Parser *ps, const char *what, bool reject_class) {
	reject_reserved_name (ps, ps->tk, what, reject_class);
	if (!is_lexical_name (ps->tk)) {
		hc_error_tok (ps->cc, ps->tk, "expected %s", what);
	}
	char *name = ps->tk->str;
	ps->tk = ps->tk->next;
	return name;
}

static void scope_push(Parser *ps, char *name, HcObj *var) {
	VarScope *v = hc_xcalloc (ps->cc, 1, sizeof(VarScope));
	v->name = name;
	v->var = var;
	v->next = ps->scope->vars;
	ps->scope->vars = v;
}

static HcObj *new_obj(Parser *ps, char *name, HcType *ty) {
	HcObj *o = hc_xcalloc (ps->cc, 1, sizeof(HcObj));
	o->name = name;
	o->ty = ty;
	o->uid = ps->uid_counter++;
	return o;
}

static HcObj *new_local(Parser *ps, char *name, HcType *ty) {
	HcObj *o = new_obj (ps, name, ty);
	o->next = ps->fn_locals;
	ps->fn_locals = o;
	scope_push (ps, name, o);
	return o;
}

static HcObj *new_temp(Parser *ps, HcType *ty) {
	char *name = hc_xasprintf (ps->cc, "tmp%d", ps->uid_counter);
	HcObj *o = new_obj (ps, name, ty);
	o->next = ps->fn_locals;
	ps->fn_locals = o;
	/* not in scope: invisible to source code */
	return o;
}

static HcObj *new_global(Parser *ps, char *name, HcType *ty) {
	HcObj *o = new_obj (ps, name, ty);
	o->is_global = true;
	o->is_static_dur = true;
	if (ps->globals_tail) {
		ps->globals_tail->next = o;
	} else {
		ps->prog->globals = o;
	}
	ps->globals_tail = o;
	scope_push (ps, name, o);
	return o;
}

static char *new_label(Parser *ps, const char *hint) {
	return hc_xasprintf (ps->cc, ".%s%d", hint, ps->label_counter++);
}

/* token cursor */
static bool is_punct(Parser *ps, const char *s) {
	return ps->tk->kind == TK_PUNCT && !strcmp (ps->tk->str, s);
}

static bool is_kw(Parser *ps, const char *s) {
	return (ps->tk->kind == TK_ID || ps->tk->kind == TK_KEYWORD) &&
		!strcmp (ps->tk->str, s);
}

static bool eat(Parser *ps, const char *s) {
	if ((ps->tk->kind == TK_PUNCT || ps->tk->kind == TK_ID ||
	     ps->tk->kind == TK_KEYWORD) &&
	    ps->tk->str && !strcmp (ps->tk->str, s)) {
		ps->tk = ps->tk->next;
		return true;
	}
	return false;
}

static void expect(Parser *ps, const char *s) {
	if (!eat (ps, s)) {
		hc_error_tok (ps->cc, ps->tk, "expected '%s'", s);
	}
}

static void collect_hints(Parser *ps, HcToken *t, HcToken **bits, HcToken **func,
		HcToken **align, HcToken **nonnull) {
	if (t && t->hint_bits) {
		if (*bits) {
			hc_error_tok (ps->cc, t, "duplicate @bits hint on declaration");
		}
		*bits = t;
	}
	if (t && (t->hints & (HINT_INLINE | HINT_NOINLINE))) {
		if (*func) {
			hc_error_tok (ps->cc, t, "duplicate inline hint on declaration");
		}
		*func = t;
	}
	if (t && t->hint_align) {
		if (*align) {
			hc_error_tok (ps->cc, t, "duplicate @align hint on declaration");
		}
		*align = t;
	}
	if (t && (t->hints & HINT_NONNULL)) {
		if (*nonnull) {
			hc_error_tok (ps->cc, t, "duplicate @nonnull hint on declaration");
		}
		*nonnull = t;
	}
}

static void reject_func_hint(Parser *ps, HcToken *t) {
	if (t) {
		hc_error_tok (ps->cc, t, "inline hints apply only to function declarations");
	}
}

static void reject_asm_hints(Parser *ps, HcToken *t) {
	if (t->hints & (HINT_INLINE | HINT_NOINLINE)) {
		hc_error_tok (ps->cc, t,
			"inline hints apply to the enclosing function declaration, not an asm block");
	}
	if (t->hint_bits) {
		hc_error_tok (ps->cc, t, "@bits applies only to integer object declarations");
	}
	if (t->hint_align) {
		hc_error_tok (ps->cc, t,
			"@align applies only to classes, fields, and local variables");
	}
}

static void require_asm_enabled(Parser *ps, HcToken *t) {
	if (!ps->cc->use_asm) {
		hc_error_tok (ps->cc, t, "asm blocks require an ARM64, x86-64 or RV64 target");
	}
}

static HcType *hinted_nonnull_type(Parser *ps, HcType *ty, HcToken *hint) {
	if (!hint) {
		return ty;
	}
	if (ty->kind != HC_PTR) {
		hc_error_tok (ps->cc, hint, "@nonnull requires a pointer declaration");
	}
	HcType *t = hc_xmalloc (ps->cc, sizeof(*t));
	*t = *ty;
	t->nonnull = true;
	return t;
}

static int align_up(int n, int a) {
	return (n + a - 1) & -a;
}

static int hint_alignment(Parser *ps, HcType *ty, HcToken *hint) {
	return !hint || !ps->align_hints? 0:
		hint->hint_align < 0? ty->align: hint->hint_align;
}

/* Builtin types are shared, so attach declaration metadata to a shallow copy. */
static HcType *hinted_type(Parser *ps, HcType *ty, HcToken *hint) {
	if (!hint) {
		return ty;
	}
	if (!is_integer (ty)) {
		hc_error_tok (ps->cc, hint, "@bits requires an integer declaration");
	}
	int bits = hint->hint_bits;
	if (bits > ty->size * 8) {
		hc_error_tok (ps->cc, hint, "@bits=%d exceeds the declared %d-bit integer width",
			bits, ty->size * 8);
	}
	HcType *t = hc_xmalloc (ps->cc, sizeof(*t));
	*t = *ty;
	t->bits = bits;
	return t;
}

/* ------------------------------------------------------------ AST nodes */

static HcNode *new_node(HcNodeKind kind, HcToken *tok) {
	HcNode *n = hc_xcalloc (tok->cc, 1, sizeof(HcNode));
	n->kind = kind;
	n->tok = tok;
	return n;
}

static HcNode *new_num(int64_t v, HcToken *tok) {
	HcNode *n = new_node (ND_NUM, tok);
	n->ival = v;
	n->ty = ty_i64;
	return n;
}

static HcNode *new_fnum(double v, HcToken *tok) {
	HcNode *n = new_node (ND_FNUM, tok);
	n->fval = v;
	n->ty = ty_f64;
	return n;
}

static HcNode *new_var_node(HcObj *var, HcToken *tok) {
	HcNode *n = new_node (ND_VAR, tok);
	n->var = var;
	n->ty = var->ty;
	return n;
}

static HcNode *new_cast(HcNode *expr, HcType *ty) {
	if (expr->ty == ty) {
		return expr;
	}
	HcNode *n = new_node (ND_CAST, expr->tok);
	n->lhs = expr;
	n->ty = ty;
	return n;
}

static bool is_null_constant(HcNode *n) {
	while (n && n->kind == ND_CAST) {
		n = n->lhs;
	}
	return n && n->kind == ND_NUM && n->ival == 0;
}

static bool is_nullable_pointer(HcNode *n) {
	return n && n->ty && n->ty->kind == HC_PTR && !n->ty->nonnull;
}

static void require_nonnull(Parser *ps, HcType *dst, HcNode *src, HcToken *tok,
		const char *what) {
	if (!dst || dst->kind != HC_PTR || !dst->nonnull) {
		return;
	}
	if (is_null_constant (src)) {
		hc_error_tok (ps->cc, tok, "null passed to @nonnull %s", what);
	}
	if (is_nullable_pointer (src)) {
		hc_error_tok (ps->cc, tok, "nullable pointer passed to @nonnull %s", what);
	}
}

/* value type after loading: everything widens to 64-bit */
static HcType *value_type(Aholyc *cc, HcType *ty) {
	if (ty->kind == HC_INT) {
		return ty->is_unsigned? ty_u64: ty_i64;
	}
	if (ty->kind == HC_ARRAY) {
		return ptr_to (cc, ty->base);
	}
	return ty;
}

/* decay arrays, keep class values as-is */
static HcNode *rvalize(HcNode *n) {
	if (n->ty && n->ty->kind == HC_ARRAY) {
		HcNode *a = new_node (ND_ADDR, n->tok);
		a->lhs = n;
		a->ty = nonnull_ptr_to (n->tok->cc, n->ty->base);
		return a;
	}
	return n;
}

static HcNode *new_binary(Parser *ps, HcNodeKind kind, HcNode *lhs, HcNode *rhs, HcToken *tok);

/* convert to boolean context i64 */
static HcNode *to_bool(Parser *ps, HcNode *n) {
	if (n->ty->kind == HC_PTR && n->ty->nonnull) {
		hc_warn_tok (ps->cc, n->tok, "null check on @nonnull pointer is always true");
	}
	if (n->ty->kind == HC_F64) {
		return new_binary (ps, ND_NE, n, new_fnum (0.0, n->tok), n->tok);
	}
	return n;
}

static HcNode *to_f64(HcNode *n) {
	return n->ty->kind == HC_F64? n: new_cast (n, ty_f64);
}

static HcNode *to_int(HcNode *n) {
	if (n->ty->kind == HC_F64) {
		return new_cast (n, ty_i64);
	}
	return n;
}

static HcNode *new_binary(Parser *ps, HcNodeKind kind, HcNode *lhs, HcNode *rhs, HcToken *tok) {
	lhs = rvalize (lhs);
	rhs = rvalize (rhs);
	HcNode *n = new_node (kind, tok);
	switch (kind) {
	case ND_ADD:
	case ND_SUB:
		if (is_ptrish (lhs->ty) || is_ptrish (rhs->ty)) {
			if (is_ptrish (lhs->ty) && is_ptrish (rhs->ty)) {
				/* ptr - ptr: element difference (C semantics) */
				n->ty = ty_i64;
			} else {
				if (is_ptrish (rhs->ty)) { /* int + ptr */
					HcNode *t = lhs; lhs = rhs; rhs = t;
				}
				rhs = to_int (rhs);
				n->ty = lhs->ty;
			}
			n->lhs = lhs;
			n->rhs = rhs;
			return n;
		}
		/* fall through: plain numeric add/sub */
		/* FALLTHRU */
	case ND_MUL:
	case ND_DIV:
		if (lhs->ty->kind == HC_F64 || rhs->ty->kind == HC_F64) {
			lhs = to_f64 (lhs);
			rhs = to_f64 (rhs);
			n->ty = ty_f64;
		} else {
			n->ty = (value_type (ps->cc, lhs->ty)->is_unsigned ||
			         value_type (ps->cc, rhs->ty)->is_unsigned)? ty_u64: ty_i64;
		}
		break;
	case ND_MOD:
	case ND_AND:
	case ND_OR:
	case ND_XOR:
	case ND_SHL:
	case ND_SHR:
		lhs = to_int (lhs);
		rhs = to_int (rhs);
		n->ty = (value_type (ps->cc, lhs->ty)->is_unsigned ||
		         value_type (ps->cc, rhs->ty)->is_unsigned)? ty_u64: ty_i64;
		break;
	case ND_POW:
		lhs = to_f64 (lhs);
		rhs = to_f64 (rhs);
		n->ty = ty_f64;
		break;
	case ND_EQ:
	case ND_NE:
		if ((lhs->ty->kind == HC_PTR && lhs->ty->nonnull && is_null_constant (rhs)) ||
			(rhs->ty->kind == HC_PTR && rhs->ty->nonnull && is_null_constant (lhs))) {
			hc_warn_tok (ps->cc, tok, "comparison with null on @nonnull pointer is always %s",
				kind == ND_EQ? "false": "true");
		}
		/* FALLTHRU */
	case ND_LT:
	case ND_LE:
		if (lhs->ty->kind == HC_F64 || rhs->ty->kind == HC_F64) {
			lhs = to_f64 (lhs);
			rhs = to_f64 (rhs);
		}
		n->ty = ty_i64;
		break;
	case ND_LOGAND:
	case ND_LOGOR:
	case ND_LOGXOR:
		lhs = to_bool (ps, lhs);
		rhs = to_bool (ps, rhs);
		n->ty = ty_i64;
		break;
	case ND_COMMA:
		n->ty = rhs->ty;
		break;
	default:
		n->ty = ty_i64;
		break;
	}
	n->lhs = lhs;
	n->rhs = rhs;
	return n;
}

static HcNode *new_unary(Parser *ps, HcNodeKind kind, HcNode *lhs, HcToken *tok) {
	HcNode *n = new_node (kind, tok);
	n->lhs = lhs;
	if (kind == ND_ADDR && lhs->kind == ND_VAR) {
		lhs->var->address_taken = true;
	}
	switch (kind) {
	case ND_NEG:
		n->ty = lhs->ty->kind == HC_F64? ty_f64: ty_i64;
		break;
	case ND_NOT:
		n->lhs = to_bool (ps, rvalize (lhs));
		n->ty = ty_i64;
		break;
	case ND_BITNOT:
		n->lhs = to_int (rvalize (lhs));
		n->ty = ty_i64;
		break;
	default:
		n->ty = ty_i64;
		break;
	}
	return n;
}

static bool is_lvalue(HcNode *n) {
	return n->kind == ND_VAR || n->kind == ND_DEREF || n->kind == ND_MEMBER;
}

static bool same_type(HcType *a, HcType *b) {
	if (a == b) {
		return true;
	}
	if (!a || !b || a->kind != b->kind || a->nonnull != b->nonnull) {
		return false;
	}
	switch (a->kind) {
	case HC_VOID:
	case HC_F64:
		return true;
	case HC_INT:
		return a->size == b->size && a->is_unsigned == b->is_unsigned;
	case HC_PTR:
		return same_type (a->base, b->base);
	case HC_ARRAY:
		return a->array_len == b->array_len && same_type (a->base, b->base);
	case HC_CLASS:
		return a == b;
	case HC_FUNC:
		if (!same_type (a->base, b->base) || a->nparams != b->nparams ||
				a->is_variadic != b->is_variadic ||
				a->is_holyc_variadic != b->is_holyc_variadic) {
			return false;
		}
		for (int i = 0; i < a->nparams; i++) {
			if (!same_type (a->params[i], b->params[i])) {
				return false;
			}
		}
		return true;
	}
	return false;
}

static bool is_fnptr(HcType *t) {
	return t && t->kind == HC_PTR && t->base && t->base->kind == HC_FUNC;
}

/* Function pointers only convert to function pointers of the same signature
 * (and never implicitly to or from data pointers), unless -fno-strict-fnptr.
 * Integer constants such as NULL are still accepted. */
static void require_fnptr_compat(Parser *ps, HcType *dst, HcNode *v, HcToken *tok) {
	if ((!is_fnptr (dst) && !is_fnptr (v->ty))) {
		return;
	}
	if (is_fnptr (dst) && is_fnptr (v->ty)) {
		if (!same_type (dst->base, v->ty->base)) {
			hc_error_tok (ps->cc, tok, "incompatible function-pointer signature");
		}
	} else if (dst->kind == HC_PTR && v->ty->kind == HC_PTR) {
		hc_error_tok (ps->cc, tok, "implicit conversion between function and data pointer");
	}
}

static HcNode *new_assign(Parser *ps, HcNode *lhs, HcNode *rhs, HcToken *tok) {
	if (!is_lvalue (lhs)) {
		hc_error_tok (ps->cc, tok, "not an assignable expression");
	}
	if (lhs->ty->kind == HC_ARRAY) {
		hc_error_tok (ps->cc, tok, "cannot assign to an array");
	}
	rhs = rvalize (rhs);
	require_nonnull (ps, lhs->ty, rhs, tok, "assignment");
	require_fnptr_compat (ps, lhs->ty, rhs, tok);
	/* implicit conversion to stored type */
	if (lhs->ty->kind == HC_F64 && rhs->ty->kind != HC_F64) {
		rhs = new_cast (rhs, ty_f64);
	} else if (lhs->ty->kind == HC_INT && rhs->ty->kind == HC_F64) {
		rhs = new_cast (rhs, ty_i64);
	}
	HcNode *n = new_node (ND_ASSIGN, tok);
	n->lhs = lhs;
	n->rhs = rhs;
	n->ty = value_type (ps->cc, lhs->ty);
	return n;
}

/* ------------------------------------------------------------ type names */

static HcType *builtin_type(const char *s) {
	if (!strcmp (s, "U0")) return ty_u0;
	if (!strcmp (s, "I8")) return ty_i8;
	if (!strcmp (s, "U8")) return ty_u8;
	if (!strcmp (s, "I16")) return ty_i16;
	if (!strcmp (s, "U16")) return ty_u16;
	if (!strcmp (s, "I32")) return ty_i32;
	if (!strcmp (s, "U32")) return ty_u32;
	if (!strcmp (s, "I64")) return ty_i64;
	if (!strcmp (s, "U64")) return ty_u64;
	if (!strcmp (s, "F64")) return ty_f64;
	return NULL;
}

/* A declared function's name followed by '*' names a pointer to that
 * function's type: `Bool Handler(I64 x); Handler *cb = &Fn;` is HolyC's
 * spelling of a function-pointer typedef. */
static HcType *find_func_type(Parser *ps, HcToken *t) {
	if (t->kind != TK_ID || !t->next || t->next->kind != TK_PUNCT ||
			strcmp (t->next->str, "*") || find_var (ps, t->str)) {
		return NULL;
	}
	HcObj *fn = find_func (ps, t->str);
	return fn? fn->ty: NULL;
}

/* builtin, class, or function-name type at token t; NULL if none */
static HcType *type_at(Parser *ps, HcToken *t) {
	if (!t->str) return NULL;
	HcType *ty = builtin_type (t->str);
	if (!ty) {
		ty = find_class (ps, t->str);
	}
	if (!ty) {
		ty = find_func_type (ps, t);
	}
	return ty;
}

static bool is_type_start(Parser *ps, HcToken *t) {
	if (t->kind == TK_TYPE) {
		return builtin_type (t->str) != NULL;
	}
	return t->kind == TK_ID && type_at (ps, t) != NULL;
}

/* parse base type + leading stars */
static HcType *parse_typespec(Parser *ps) {
	HcType *ty = type_at (ps, ps->tk);
	if (!ty) {
		hc_error_tok (ps->cc, ps->tk, "unknown type '%s'", ps->tk->str);
	}
	ps->tk = ps->tk->next;
	while (is_punct (ps, "*")) {
		ps->tk = ps->tk->next;
		ty = ptr_to (ps->cc, ty);
	}
	return ty;
}

static int64_t eval_const(Parser *ps, HcNode *n);
static HcNode *expr(Parser *ps);

/* Parse the parameter portion of a function-pointer type.  Unlike HcObj's
 * parameter list for a function definition, this only retains ABI-relevant
 * type information: names are optional and defaults are not meaningful. */
static HcType *parse_funcptr_declarator(Parser *ps, HcType *ret, char **name,
		bool require_name, const char *what);

/* Class values are returned through a hidden first parameter: the caller
 * passes the address of a temporary and the callee copies into it. */
static bool returns_class(HcType *fnty) {
	return fnty && fnty->base && fnty->base->kind == HC_CLASS;
}

static void parse_funcptr_params(Parser *ps, HcType *fnty) {
	HcType *params[256];
	int n = 0;
	bool first = true;
	if (returns_class (fnty)) {
		params[n++] = ptr_to (ps->cc, fnty->base);
	}
	while (!is_punct (ps, ")")) {
		if (!first) {
			expect (ps, ",");
		}
		first = false;
		if (eat (ps, "...")) {
			fnty->is_variadic = true;
			fnty->is_holyc_variadic = true;
			if (!is_punct (ps, ")")) {
				hc_error_tok (ps->cc, ps->tk, "'...' must be the last parameter");
			}
			break;
		}
		if (!is_type_start (ps, ps->tk)) {
			hc_error_tok (ps->cc, ps->tk, "expected function-pointer parameter type");
		}
		HcToken *hint = NULL, *func_hint = NULL, *align_hint = NULL, *nonnull_hint = NULL;
		collect_hints (ps, ps->tk, &hint, &func_hint, &align_hint, &nonnull_hint);
		reject_func_hint (ps, func_hint);
		if (align_hint) {
			hc_error_tok (ps->cc, align_hint,
				"@align applies only to classes, fields, and local variables");
		}
		HcType *ty = parse_typespec (ps);
		/* As with ordinary declarations, (U0) is the explicit no-args form. */
		if (ty == ty_u0 && is_punct (ps, ")") && n == 0) {
			hinted_type (ps, ty, hint);
			break;
		}
		char *pname = NULL;
		if (is_punct (ps, "(")) {
			ty = parse_funcptr_declarator (ps, ty, &pname, false,
				"function-pointer parameter name");
		} else if (ps->tk->kind == TK_ID) {
			pname = take_name (ps, "function-pointer parameter name", true);
		} else if (ps->tk->kind == TK_KEYWORD || ps->tk->kind == TK_TYPE) {
			reject_reserved_name (ps, ps->tk,
				"function-pointer parameter name", true);
		}
		(void)pname;
		while (eat (ps, "[")) {
			/* Array parameters decay to pointers; the bound is documentary. */
			if (!is_punct (ps, "]")) {
				eval_const (ps, expr (ps));
			}
			expect (ps, "]");
			ty = ptr_to (ps->cc, ty);
		}
		ty = hinted_nonnull_type (ps, ty, nonnull_hint);
		if (ty->kind == HC_VOID) {
			hc_error_tok (ps->cc, ps->tk,
				"U0 must be the only function-pointer parameter");
		}
		if (ty->kind == HC_CLASS) {
			hc_error_tok (ps->cc, ps->tk,
				"class values cannot be parameters; pass a pointer");
		}
		if (n >= 250) {
			hc_error_tok (ps->cc, ps->tk, "too many function-pointer parameters");
		}
		params[n++] = hinted_type (ps, ty, hint);
	}
	expect (ps, ")");
	fnty->nparams = n;
	if (n) {
		fnty->params = hc_xmalloc (ps->cc, sizeof(HcType *) * n);
		memcpy (fnty->params, params, sizeof(HcType *) * n);
	}
}

static HcType *parse_funcptr_declarator(Parser *ps, HcType *ret, char **name,
		bool require_name, const char *what) {
	expect (ps, "(");
	expect (ps, "*");
	if (ps->tk->kind == TK_ID) {
		*name = take_name (ps, what, true);
	} else if (require_name) {
		*name = take_name (ps, what, true);
	} else {
		*name = NULL;
	}
	expect (ps, ")");
	expect (ps, "(");
	HcType *fnty = new_type (ps->cc, HC_FUNC, 8, 8);
	fnty->base = ret;
	parse_funcptr_params (ps, fnty);
	return ptr_to (ps->cc, fnty);
}

/* --------------------------------------------------------- const eval */

static int64_t eval_const(Parser *ps, HcNode *n) {
	switch (n->kind) {
	case ND_NUM: return n->ival;
	case ND_FNUM: return (int64_t)n->fval;
	case ND_NEG: return -eval_const (ps, n->lhs);
	case ND_BITNOT: return ~eval_const (ps, n->lhs);
	case ND_NOT: return !eval_const (ps, n->lhs);
	case ND_CAST: return eval_const (ps, n->lhs);
	case ND_ADD: return eval_const (ps, n->lhs) + eval_const (ps, n->rhs);
	case ND_SUB: return eval_const (ps, n->lhs) - eval_const (ps, n->rhs);
	case ND_MUL: return eval_const (ps, n->lhs) * eval_const (ps, n->rhs);
	case ND_DIV: {
		int64_t d = eval_const (ps, n->rhs);
		if (!d) hc_error_tok (ps->cc, n->tok, "division by zero in constant");
		return eval_const (ps, n->lhs) / d;
	}
	case ND_MOD: {
		int64_t d = eval_const (ps, n->rhs);
		if (!d) hc_error_tok (ps->cc, n->tok, "division by zero in constant");
		return eval_const (ps, n->lhs) % d;
	}
	case ND_AND: return eval_const (ps, n->lhs) & eval_const (ps, n->rhs);
	case ND_OR: return eval_const (ps, n->lhs) | eval_const (ps, n->rhs);
	case ND_XOR: return eval_const (ps, n->lhs) ^ eval_const (ps, n->rhs);
	case ND_SHL: return eval_const (ps, n->lhs) << (eval_const (ps, n->rhs) & 63);
	case ND_SHR: {
		HcType *t = value_type (ps->cc, n->lhs->ty);
		if (t->is_unsigned) {
			return (int64_t)((uint64_t)eval_const (ps, n->lhs) >> (eval_const (ps, n->rhs) & 63));
		}
		return eval_const (ps, n->lhs) >> (eval_const (ps, n->rhs) & 63);
	}
	case ND_EQ: return eval_const (ps, n->lhs) == eval_const (ps, n->rhs);
	case ND_NE: return eval_const (ps, n->lhs) != eval_const (ps, n->rhs);
	case ND_LT: return eval_const (ps, n->lhs) < eval_const (ps, n->rhs);
	case ND_LE: return eval_const (ps, n->lhs) <= eval_const (ps, n->rhs);
	default:
		hc_error_tok (ps->cc, n->tok, "not a constant expression");
		return 0;
	}
}

/* ---------------------------------------------------------- expressions */

static HcNode *expr(Parser *ps);        /* assignment level */
static HcNode *comma_expr(Parser *ps);
static HcNode *unary(Parser *ps);
static HcNode *stmt(Parser *ps);
static HcNode *block_stmt(Parser *ps);

static HcNode *new_str_node(Parser *ps, char *data, int len, HcToken *tok) {
	HcNode *n = new_node (ND_STR, tok);
	n->str = data;
	n->str_len = len;
	n->ty = nonnull_ptr_to (ps->cc, ty_u8);
	return n;
}

static HcNode *make_call(Parser *ps, HcObj *fn, HcNode *args, int nargs, HcToken *tok);

/* sentinel default for `=lastclass` params, resolved per call site */
static const HcNode nd_lastclass_;
static HcNode *const nd_lastclass = (HcNode *)(const void *)&nd_lastclass_;

/* HolyC name of a type with pointer/array levels stripped (for lastclass) */
static const char *holyc_type_name(HcType *ty) {
	while (ty->kind == HC_PTR || ty->kind == HC_ARRAY) {
		ty = ty->base;
	}
	switch (ty->kind) {
	case HC_CLASS: return ty->name;
	case HC_F64: return "F64";
	case HC_VOID: return "U0";
	case HC_INT: {
		static const char *const names[2][4] = {
			{ "I8", "I16", "I32", "I64" },
			{ "U8", "U16", "U32", "U64" },
		};
		int i = ty->size == 1? 0: ty->size == 2? 1: ty->size == 4? 2: 3;
		return names[ty->is_unsigned? 1: 0][i];
	}
	default: return "U0";
	}
}

/* Build a direct call to a runtime/prelude function by name. */
static HcNode *call_named(Parser *ps, const char *name, HcNode *args, int nargs, HcToken *tok) {
	HcObj *fn = find_func (ps, name);
	if (!fn) {
		hc_error_tok (ps->cc, tok, "runtime function '%s' is not declared (missing prelude?)", name);
	}
	return make_call (ps, fn, args, nargs, tok);
}

/* Fill default arguments, verify count, insert conversions. args is the
 * chain of provided args, NULL nodes mark holes from `f(,x)`. */
/* For a class-returning call: prepend the address of a fresh temporary to
 * the argument list. The call then evaluates to that address, and
 * sret_result() turns it back into a class lvalue. */
static HcNode *sret_args(Parser *ps, HcType *cls, HcNode *args, HcToken *tok) {
	HcObj *tmp = new_temp (ps, cls);
	HcNode *a = new_unary (ps, ND_ADDR, new_var_node (tmp, tok), tok);
	a->ty = nonnull_ptr_to (ps->cc, cls);
	a->next = args;
	return a;
}

static HcNode *sret_result(Parser *ps, HcNode *call, HcType *cls) {
	call->ty = ptr_to (ps->cc, cls);
	HcNode *d = new_unary (ps, ND_DEREF, call, call->tok);
	d->ty = cls;
	return d;
}

static HcNode *make_call(Parser *ps, HcObj *fn, HcNode *args, int nargs, HcToken *tok) {
	HcNode *n = new_node (ND_CALL, tok);
	n->func = fn;
	n->ty = value_type (ps->cc, fn->ty->base? fn->ty->base: ty_i64);
	if (returns_class (fn->ty)) {
		args = sret_args (ps, fn->ty->base, args, tok);
	}
	/* collect into array for easy manipulation */
	HcNode *argv[256];
	int i, argc = 0;
	for (HcNode *a = args; a; a = a->next) {
		if (argc >= 256) {
			hc_error_tok (ps->cc, tok, "too many arguments");
		}
		argv[argc++] = a;
	}
	(void)nargs;
	if (!fn->is_variadic && argc > fn->nparams) {
		hc_error_tok (ps->cc, tok, "too many arguments to %s() (takes %d)", fn->name, fn->nparams);
	}
	int nfixed = fn->nparams < argc? fn->nparams: argc;
	HcObj *p = fn->params;
	HcType *prev_ty = NULL;
	for (i = 0; i < fn->nparams; i++, p = p->next) {
		HcNode *a = i < argc? argv[i]: NULL;
		if (a && a->kind == ND_NOP) { /* hole */
			a = NULL;
		}
		if (!a) {
			if (!fn->defaults || !fn->defaults[i]) {
				hc_error_tok (ps->cc, tok, "missing argument %d in call to %s() and no default", i + 1, fn->name);
			}
			a = fn->defaults[i];
			if (a == nd_lastclass) {
				if (!prev_ty) {
					hc_error_tok (ps->cc, tok, "lastclass argument %d in call to %s() has no previous argument", i + 1, fn->name);
				}
				const char *nm = holyc_type_name (prev_ty);
				a = new_str_node (ps, hc_xstrdup (ps->cc, nm), strlen (nm), tok);
			}
		}
		a = rvalize (a);
		require_nonnull (ps, p->ty, a, tok, "parameter");
		require_fnptr_compat (ps, p->ty, a, tok);
		prev_ty = a->ty; /* lastclass sees the arg's own type, pre-conversion */
		/* convert to param type */
		if (p->ty->kind == HC_F64 && a->ty->kind != HC_F64) {
			a = new_cast (a, ty_f64);
		} else if (p->ty->kind != HC_F64 && p->ty->kind != HC_CLASS && a->ty->kind == HC_F64) {
			a = new_cast (a, ty_i64);
		}
		argv[i] = a;
	}
	nfixed = fn->nparams;
	/* variadic extras keep their own types (F64 slots bit-copied) */
	for (i = fn->nparams; i < argc; i++) {
		if (argv[i]->kind == ND_NOP) {
			hc_error_tok (ps->cc, tok, "empty variadic argument");
		}
		argv[i] = rvalize (argv[i]);
	}
	int total = fn->is_variadic? argc: fn->nparams;
	if (total < fn->nparams) {
		total = fn->nparams;
	}
	HcNode head = {0};
	HcNode *cur = &head;
	for (i = 0; i < total; i++) {
		/* shallow-clone: default exprs are shared between call sites, so
		 * never relink the original nodes' next pointers */
		HcNode *c = hc_xmalloc (ps->cc, sizeof(HcNode));
		*c = *argv[i];
		c->next = NULL;
		cur->next = c;
		cur = c;
	}
	n->args = head.next;
	n->nfixed = nfixed;
	if (returns_class (fn->ty)) {
		return sret_result (ps, n, fn->ty->base);
	}
	return n;
}

/* indirect call through pointer value */
static HcNode *make_indirect_call(Parser *ps, HcNode *callee, HcNode *args, HcToken *tok) {
	HcNode *n = new_node (ND_CALL, tok);
	n->lhs = callee;
	HcType *fnty = NULL;
	if (callee->ty->kind == HC_PTR && callee->ty->base && callee->ty->base->kind == HC_FUNC) {
		fnty = callee->ty->base;
	}
	n->ty = fnty && fnty->base? value_type (ps->cc, fnty->base): ty_i64;
	if (returns_class (fnty)) {
		args = sret_args (ps, fnty->base, args, tok);
	}
	HcNode *argv[256];
	int argc = 0;
	for (HcNode *a = args; a; a = a->next) {
		if (argc >= 256) {
			hc_error_tok (ps->cc, tok, "too many arguments");
		}
		if (a->kind == ND_NOP) {
			hc_error_tok (ps->cc, tok, "default arguments require a direct call");
		}
		argv[argc++] = a;
	}
	if (!fnty) {
		/* Raw addresses remain callable for low-level HolyC code. There is no
		 * signature to check or use for conversions in that case. */
		n->args = args;
		n->nfixed = argc;
		return n;
	}
	if (!fnty->is_variadic && argc > fnty->nparams) {
		hc_error_tok (ps->cc, tok,
			"too many arguments to function pointer (takes %d)", fnty->nparams);
	}
	if (argc < fnty->nparams) {
		hc_error_tok (ps->cc, tok,
			"too few arguments to function pointer (takes %d)", fnty->nparams);
	}
	for (int i = 0; i < fnty->nparams; i++) {
		HcNode *a = rvalize (argv[i]);
		HcType *pty = fnty->params[i];
		require_nonnull (ps, pty, a, tok, "parameter");
		require_fnptr_compat (ps, pty, a, tok);
		if (pty->kind == HC_F64 && a->ty->kind != HC_F64) {
			a = new_cast (a, ty_f64);
		} else if (pty->kind != HC_F64 && pty->kind != HC_CLASS &&
				a->ty->kind == HC_F64) {
			a = new_cast (a, ty_i64);
		}
		argv[i] = a;
	}
	for (int i = fnty->nparams; i < argc; i++) {
		argv[i] = rvalize (argv[i]);
	}
	HcNode head = {0};
	HcNode *cur = &head;
	for (int i = 0; i < argc; i++) {
		HcNode *copy = hc_xmalloc (ps->cc, sizeof(HcNode));
		*copy = *argv[i];
		copy->next = NULL;
		cur->next = copy;
		cur = copy;
	}
	n->args = head.next;
	n->nfixed = fnty->nparams;
	if (returns_class (fnty)) {
		return sret_result (ps, n, fnty->base);
	}
	return n;
}

static HcNode *parse_args(Parser *ps) {
	/* returns chain; holes become ND_NOP nodes */
	HcNode head = {0};
	HcNode *cur = &head;
	bool first = true;
	while (!is_punct (ps, ")")) {
		if (!first) {
			expect (ps, ",");
		}
		first = false;
		if (is_punct (ps, ",") || is_punct (ps, ")")) {
			HcNode *hole = new_node (ND_NOP, ps->tk);
			hole->ty = ty_i64;
			cur->next = hole;
			cur = hole;
			continue;
		}
		HcNode *a = rvalize (expr (ps));
		cur->next = a;
		cur = a;
	}
	expect (ps, ")");
	return head.next;
}

static HcNode *primary(Parser *ps) {
	HcToken *t = ps->tk;
	if (eat (ps, "(")) {
		HcNode *n = comma_expr (ps);
		expect (ps, ")");
		return n;
	}
	if (t->kind == TK_NUM) {
		ps->tk = ps->tk->next;
		return new_num (t->ival, t);
	}
	if (t->kind == TK_CHR) {
		ps->tk = ps->tk->next;
		return new_num (t->ival, t);
	}
	if (t->kind == TK_FNUM) {
		ps->tk = ps->tk->next;
		return new_fnum (t->fval, t);
	}
	if (t->kind == TK_STR) {
		/* concat adjacent strings */
		int len = t->len;
		HcToken *q = t->next;
		while (q->kind == TK_STR) {
			len += q->len;
			q = q->next;
		}
		char *buf = hc_xmalloc (ps->cc, len + 1);
		int off = 0;
		for (HcToken *s = t; s != q; s = s->next) {
			memcpy (buf + off, s->str, s->len);
			off += s->len;
		}
		buf[len] = 0;
		ps->tk = q;
		return new_str_node (ps, buf, len, t);
	}
	if (is_kw (ps, "sizeof")) {
		ps->tk = ps->tk->next;
		bool paren = eat (ps, "(");
		HcNode *n;
		if (paren && is_type_start (ps, ps->tk)) {
			HcType *ty = parse_typespec (ps);
			n = new_num (ty->size, t);
		} else {
			HcNode *e = paren? comma_expr (ps): unary (ps);
			n = new_num (e->ty->size, t);
		}
		if (paren) {
			expect (ps, ")");
		}
		return n;
	}
	if (is_kw (ps, "offset")) {
		ps->tk = ps->tk->next;
		expect (ps, "(");
		HcType *cls = is_type_start (ps, ps->tk)? parse_typespec (ps): NULL;
		if (!cls || cls->kind != HC_CLASS) {
			hc_error_tok (ps->cc, t, "offset(Class.member) expects a class name");
		}
		expect (ps, ".");
		HcToken *mt = ps->tk;
		char *member_name = take_name (ps, "member name", true);
		HcMember *m = find_member (cls, member_name);
		if (!m) {
			hc_error_tok (ps->cc, mt, "no member '%s' in class %s",
				member_name, cls->name);
		}
		expect (ps, ")");
		return new_num (m->offset, t);
	}
	if (is_punct (ps, "$$")) {
		ps->tk = ps->tk->next;
		if (ps->in_class_body) {
			return new_num (ps->class_dol_offset, t);
		}
		/* current address in the generated code (TempleOS RIP) */
		HcObj *fn = find_func (ps, "__hc_rip");
		if (!fn) {
			hc_error_tok (ps->cc, t, "'$$' needs the runtime prelude");
		}
		return make_call (ps, fn, NULL, 0, t);
	}
	if (t->kind == TK_ID) {
		HcObj *var = find_var (ps, t->str);
		if (var) {
			ps->tk = ps->tk->next;
			return new_var_node (var, t);
		}
		HcObj *fn = find_func (ps, t->str);
		if (fn) {
			ps->tk = ps->tk->next;
			if (eat (ps, "(")) {
				HcNode *args = parse_args (ps);
				return make_call (ps, fn, args, 0, t);
			}
			/* paren-less call: Dir; Ret = F; etc. */
			return make_call (ps, fn, NULL, 0, t);
		}
		hc_error_tok (ps->cc, t, "undefined symbol '%s'", t->str);
	}
	hc_error_tok (ps->cc, t, "expected an expression");
	return NULL;
}

/* lower `lval OP= x` and ++/-- via pointer temp when lval is complex */
static HcNode *lval_addr_temp(Parser *ps, HcNode *lval, HcNode **out_deref, HcToken *t) {
	if (lval->kind == ND_VAR) {
		*out_deref = lval;
		return NULL; /* no setup needed */
	}
	HcObj *tmp = new_temp (ps, ptr_to (ps->cc, lval->ty));
	HcNode *addr = new_unary (ps, ND_ADDR, lval, t);
	addr->ty = ptr_to (ps->cc, lval->ty);
	HcNode *setup = new_assign (ps, new_var_node (tmp, t), addr, t);
	HcNode *deref = new_unary (ps, ND_DEREF, new_var_node (tmp, t), t);
	deref->ty = lval->ty;
	*out_deref = deref;
	return setup;
}

static HcNode *incdec(Parser *ps, HcNode *lval, int delta, bool post, HcToken *t) {
	if (!is_lvalue (lval)) {
		hc_error_tok (ps->cc, t, "++/-- needs an lvalue");
	}
	HcNode *place, *setup = lval_addr_temp (ps, lval, &place, t);
	HcNode *one = new_num (delta, t);
	HcNode *val;
	if (post) {
		/* (old = place, place = old + 1, old) */
		HcObj *old = new_temp (ps, value_type (ps->cc, place->ty));
		HcNode *save = new_assign (ps, new_var_node (old, t), place, t);
		HcNode *upd = new_assign (ps, place, new_binary (ps, ND_ADD, new_var_node (old, t), one, t), t);
		val = new_binary (ps, ND_COMMA, save, new_binary (ps, ND_COMMA, upd, new_var_node (old, t), t), t);
	} else {
		val = new_assign (ps, place, new_binary (ps, ND_ADD, place, one, t), t);
	}
	if (setup) {
		val = new_binary (ps, ND_COMMA, setup, val, t);
	}
	return val;
}

static HcType *subint_view_type(const char *name) {
	if (!strcmp (name, "i8")) return ty_i8;
	if (!strcmp (name, "u8")) return ty_u8;
	if (!strcmp (name, "i16")) return ty_i16;
	if (!strcmp (name, "u16")) return ty_u16;
	if (!strcmp (name, "i32")) return ty_i32;
	if (!strcmp (name, "u32")) return ty_u32;
	return NULL;
}

/* TempleOS sub-int access (doc/subint.md): an integer lvalue doubles as a
 * little-endian array of any strictly smaller int, so q.u8[5] reads byte 5
 * of q, q.u8[0] = x stores one byte, and views chain: q.i32[1].u8[2].
 * Lowered to *(view(*)[n])&base so the regular subscript, assignment and
 * decay machinery does the rest. */
static HcNode *subint_access(Parser *ps, HcNode *base, HcToken *t) {
	HcType *view = subint_view_type (ps->tk->str);
	if (!view) {
		hc_error_tok (ps->cc, ps->tk, "no member '%s' in an integer", ps->tk->str);
	}
	if (view->size >= base->ty->size) {
		hc_error_tok (ps->cc, ps->tk, "sub-int view '%s' needs a wider int than %s",
			ps->tk->str, base->ty->size == 1? "a byte":
			base->ty->size == 2? "U16": "U32");
	}
	if (!is_lvalue (base)) {
		hc_error_tok (ps->cc, t, "sub-int access needs an addressable value");
	}
	/* narrow params live sign-extended in a full 64-bit slot; a store
	 * through a view would leave the slot badly extended */
	if (base->kind == ND_VAR && base->var->is_param && base->ty->size < 8) {
		hc_error_tok (ps->cc, t, "sub-int access on a narrow parameter; copy it to a local");
	}
	HcType *arr = array_of (ps->cc, view, base->ty->size / view->size);
	HcNode *a = new_unary (ps, ND_ADDR, base, t);
	a->ty = ptr_to (ps->cc, base->ty);
	HcNode *d = new_unary (ps, ND_DEREF,
		new_cast (a, ptr_to (ps->cc, arr)), t);
	d->ty = arr;
	ps->tk = ps->tk->next;
	return d;
}

static HcNode *postfix(Parser *ps) {
	HcNode *n = primary (ps);
	for (;;) {
		HcToken *t = ps->tk;
		if (is_punct (ps, "(")) {
			/* postfix cast or indirect call */
			if (is_type_start (ps, ps->tk->next)) {
				ps->tk = ps->tk->next;
				HcType *ty = parse_typespec (ps);
				if (is_punct (ps, "(")) { /* x(U0 (*)(I64)) */
					char *pname = NULL;
					ty = parse_funcptr_declarator (ps, ty, &pname, false, "cast");
					if (pname) {
						hc_error_tok (ps->cc, t, "function-pointer cast takes no name");
					}
				}
				expect (ps, ")");
				n = new_cast (rvalize (n), ty);
				/* explicit I64<->F64 casts reinterpret the 8-byte slot,
				 * as in argv[i](F64); implicit conversions still convert */
				if (n->kind == ND_CAST &&
				    (ty->kind == HC_F64) != (n->lhs->ty->kind == HC_F64)) {
					n->bit_cast = true;
				}
				continue;
			}
			ps->tk = ps->tk->next;
			HcNode *args = parse_args (ps);
			n = make_indirect_call (ps, rvalize (n), args, t);
			continue;
		}
		if (eat (ps, "[")) {
			HcNode *idx = comma_expr (ps);
			expect (ps, "]");
			HcNode *sum = new_binary (ps, ND_ADD, n, idx, t);
			if (!is_ptrish (sum->ty) && sum->ty->kind != HC_PTR) {
				hc_error_tok (ps->cc, t, "subscript on a non-pointer");
			}
			HcNode *d = new_unary (ps, ND_DEREF, sum, t);
			if (sum->ty->kind != HC_PTR || !sum->ty->base) {
				hc_error_tok (ps->cc, t, "cannot index this expression");
			}
			d->ty = sum->ty->base;
			n = d;
			continue;
		}
		if (is_punct (ps, ".") || is_punct (ps, "->")) {
			bool arrow = is_punct (ps, "->");
			ps->tk = ps->tk->next;
			HcToken *mt = ps->tk;
			reject_reserved_name (ps, mt, "member name", true);
			if (!is_lexical_name (mt)) {
				hc_error_tok (ps->cc, mt, "expected member name");
			}
			HcNode *base = n;
			if (arrow) {
				base = rvalize (n);
				if (base->ty->kind != HC_PTR || !base->ty->base) {
					hc_error_tok (ps->cc, t, "'->' on a non-pointer");
				}
				HcNode *d = new_unary (ps, ND_DEREF, base, t);
				d->ty = base->ty->base;
				base = d;
			}
			if (base->ty->kind == HC_INT) {
				n = subint_access (ps, base, t);
				continue;
			}
			char *member_name = take_name (ps, "member name", true);
			if (base->ty->kind != HC_CLASS) {
				hc_error_tok (ps->cc, t, "member access on a non-class value");
			}
			HcMember *m = find_member (base->ty, member_name);
			if (!m) {
				hc_error_tok (ps->cc, mt, "no member '%s' in class %s", member_name,
					base->ty->name? base->ty->name: "?");
			}
			HcNode *mn = new_node (ND_MEMBER, t);
			mn->lhs = base;
			mn->member_ref = m;
			mn->ty = m->ty;
			n = mn;
			continue;
		}
		if (is_punct (ps, "++") || is_punct (ps, "--")) {
			int d = is_punct (ps, "++")? 1: -1;
			ps->tk = ps->tk->next;
			n = incdec (ps, n, d, true, t);
			continue;
		}
		break;
	}
	return n;
}

static HcNode *unary(Parser *ps) {
	HcToken *t = ps->tk;
	if (eat (ps, "+")) {
		return unary (ps);
	}
	if (eat (ps, "-")) {
		HcNode *n = rvalize (unary (ps));
		if (n->kind == ND_NUM) {
			n->ival = -n->ival;
			return n;
		}
		if (n->kind == ND_FNUM) {
			n->fval = -n->fval;
			return n;
		}
		return new_unary (ps, ND_NEG, n, t);
	}
	if (eat (ps, "!")) {
		return new_unary (ps, ND_NOT, unary (ps), t);
	}
	if (eat (ps, "~")) {
		return new_unary (ps, ND_BITNOT, unary (ps), t);
	}
	if (eat (ps, "*")) {
		HcNode *n = rvalize (unary (ps));
		if (n->ty->kind != HC_PTR || !n->ty->base) {
			hc_error_tok (ps->cc, t, "dereference of a non-pointer");
		}
		HcNode *d = new_unary (ps, ND_DEREF, n, t);
		d->ty = n->ty->base;
		return d;
	}
	if (eat (ps, "&")) {
		/* &FuncName -> function pointer */
		if (ps->tk->kind == TK_ID && !find_var (ps, ps->tk->str)) {
			HcObj *fn = find_func (ps, ps->tk->str);
			if (fn) {
				HcNode *n = new_node (ND_FUNCNAME, t);
				fn->address_taken = true;
				n->func = fn;
				n->ty = nonnull_ptr_to (ps->cc, fn->ty);
				ps->tk = ps->tk->next;
				return n;
			}
		}
		HcNode *n = unary (ps);
		if (!is_lvalue (n)) {
			hc_error_tok (ps->cc, t, "'&' needs an lvalue");
		}
		HcNode *a = new_unary (ps, ND_ADDR, n, t);
		a->ty = nonnull_ptr_to (ps->cc, n->ty);
		return a;
	}
	if (is_punct (ps, "++") || is_punct (ps, "--")) {
		int d = is_punct (ps, "++")? 1: -1;
		ps->tk = ps->tk->next;
		return incdec (ps, unary (ps), d, false, t);
	}
	return postfix (ps);
}

/* HolyC precedence, tightest first:
 *   ` << >>  |  * / %  |  &  |  ^  |  |  |  + -  |  < > <= >= (chained)
 *   |  == !=  |  &&  |  ^^  |  ||  |  assignment
 */
static HcNode *powshift(Parser *ps) {
	HcNode *n = unary (ps);
	for (;;) {
		HcToken *t = ps->tk;
		if (eat (ps, "`")) {
			n = new_binary (ps, ND_POW, n, unary (ps), t);
		} else if (eat (ps, "<<")) {
			n = new_binary (ps, ND_SHL, n, unary (ps), t);
		} else if (eat (ps, ">>")) {
			n = new_binary (ps, ND_SHR, n, unary (ps), t);
		} else {
			return n;
		}
	}
}

static HcNode *mul(Parser *ps) {
	HcNode *n = powshift (ps);
	for (;;) {
		HcToken *t = ps->tk;
		if (eat (ps, "*")) {
			n = new_binary (ps, ND_MUL, n, powshift (ps), t);
		} else if (eat (ps, "/")) {
			n = new_binary (ps, ND_DIV, n, powshift (ps), t);
		} else if (eat (ps, "%")) {
			n = new_binary (ps, ND_MOD, n, powshift (ps), t);
		} else {
			return n;
		}
	}
}

static HcNode *bitand_(Parser *ps) {
	HcNode *n = mul (ps);
	while (is_punct (ps, "&")) {
		HcToken *t = ps->tk;
		ps->tk = ps->tk->next;
		n = new_binary (ps, ND_AND, n, mul (ps), t);
	}
	return n;
}

static HcNode *bitxor_(Parser *ps) {
	HcNode *n = bitand_ (ps);
	while (is_punct (ps, "^")) {
		HcToken *t = ps->tk;
		ps->tk = ps->tk->next;
		n = new_binary (ps, ND_XOR, n, bitand_ (ps), t);
	}
	return n;
}

static HcNode *bitor_(Parser *ps) {
	HcNode *n = bitxor_ (ps);
	while (is_punct (ps, "|")) {
		HcToken *t = ps->tk;
		ps->tk = ps->tk->next;
		n = new_binary (ps, ND_OR, n, bitxor_ (ps), t);
	}
	return n;
}

static HcNode *addsub(Parser *ps) {
	HcNode *n = bitor_ (ps);
	for (;;) {
		HcToken *t = ps->tk;
		if (eat (ps, "+")) {
			n = new_binary (ps, ND_ADD, n, bitor_ (ps), t);
		} else if (eat (ps, "-")) {
			n = new_binary (ps, ND_SUB, n, bitor_ (ps), t);
		} else {
			return n;
		}
	}
}

/* relational with HolyC chaining: a<b<c => (a < (t=b)) && (t < c) */
static HcNode *relational(Parser *ps) {
	HcNode *n = addsub (ps);
	HcNode *chain = NULL;
	for (;;) {
		HcToken *t = ps->tk;
		HcNodeKind k;
		bool swap = false;
		if (is_punct (ps, "<")) k = ND_LT;
		else if (is_punct (ps, "<=")) k = ND_LE;
		else if (is_punct (ps, ">")) { k = ND_LT; swap = true; }
		else if (is_punct (ps, ">=")) { k = ND_LE; swap = true; }
		else break;
		ps->tk = ps->tk->next;
		HcNode *rhs = rvalize (addsub (ps));
		/* peek: is another relational op coming? */
		bool more = is_punct (ps, "<") || is_punct (ps, "<=") || is_punct (ps, ">") || is_punct (ps, ">=");
		HcNode *rhs_val = rhs;
		if (more) {
			HcObj *tmp = new_temp (ps, value_type (ps->cc, rhs->ty));
			rhs = new_assign (ps, new_var_node (tmp, t), rhs, t);
			rhs_val = new_var_node (tmp, t);
		}
		HcNode *cmp = swap? new_binary (ps, k, rhs, rvalize (n), t)
		                : new_binary (ps, k, rvalize (n), rhs, t);
		chain = chain? new_binary (ps, ND_LOGAND, chain, cmp, t): cmp;
		if (!more) {
			return chain;
		}
		n = rhs_val;
	}
	return chain? chain: n;
}

static HcNode *equality(Parser *ps) {
	HcNode *n = relational (ps);
	for (;;) {
		HcToken *t = ps->tk;
		if (eat (ps, "==")) {
			n = new_binary (ps, ND_EQ, n, relational (ps), t);
		} else if (eat (ps, "!=")) {
			n = new_binary (ps, ND_NE, n, relational (ps), t);
		} else {
			return n;
		}
	}
}

static HcNode *logand(Parser *ps) {
	HcNode *n = equality (ps);
	while (is_punct (ps, "&&")) {
		HcToken *t = ps->tk;
		ps->tk = ps->tk->next;
		n = new_binary (ps, ND_LOGAND, n, equality (ps), t);
	}
	return n;
}

static HcNode *logxor(Parser *ps) {
	HcNode *n = logand (ps);
	while (is_punct (ps, "^^")) {
		HcToken *t = ps->tk;
		ps->tk = ps->tk->next;
		n = new_binary (ps, ND_LOGXOR, n, logand (ps), t);
	}
	return n;
}

static HcNode *logor(Parser *ps) {
	HcNode *n = logxor (ps);
	while (is_punct (ps, "||")) {
		HcToken *t = ps->tk;
		ps->tk = ps->tk->next;
		n = new_binary (ps, ND_LOGOR, n, logxor (ps), t);
	}
	return n;
}

static HcNode *assign(Parser *ps) {
	HcNode *n = logor (ps);
	HcToken *t = ps->tk;
	static const struct { const char *op; HcNodeKind k; } comp[] = {
		{ "+=", ND_ADD }, { "-=", ND_SUB }, { "*=", ND_MUL },
		{ "/=", ND_DIV }, { "%=", ND_MOD }, { "&=", ND_AND },
		{ "|=", ND_OR }, { "^=", ND_XOR }, { "<<=", ND_SHL },
		{ ">>=", ND_SHR }, { NULL, 0 }
	};
	if (eat (ps, "=")) {
		return new_assign (ps, n, assign (ps), t);
	}
	for (int i = 0; comp[i].op; i++) {
		if (is_punct (ps, comp[i].op)) {
			ps->tk = ps->tk->next;
			if (!is_lvalue (n)) {
				hc_error_tok (ps->cc, t, "not an assignable expression");
			}
			HcNode *rhs = assign (ps);
			HcNode *place, *setup = lval_addr_temp (ps, n, &place, t);
			HcNode *res = new_assign (ps, place, new_binary (ps, comp[i].k, place, rhs, t), t);
			return setup? new_binary (ps, ND_COMMA, setup, res, t): res;
		}
	}
	return n;
}

static HcNode *expr(Parser *ps) {
	return assign (ps);
}

static HcNode *comma_expr(Parser *ps) {
	HcNode *n = expr (ps);
	while (is_punct (ps, ",")) {
		HcToken *t = ps->tk;
		ps->tk = ps->tk->next;
		n = new_binary (ps, ND_COMMA, n, expr (ps), t);
	}
	return n;
}

/* ------------------------------------------------------------ statements */

static HcNode *new_expr_stmt(HcNode *e, HcToken *t) {
	HcNode *n = new_node (ND_EXPR_STMT, t);
	n->lhs = e;
	return n;
}

static HcNode *new_goto(char *label, HcToken *t) {
	HcNode *n = new_node (ND_GOTO, t);
	n->label = label;
	return n;
}

static HcNode *new_labelstmt(char *label, HcToken *t) {
	HcNode *n = new_node (ND_LABEL, t);
	n->label = label;
	return n;
}

static void label_use(Parser *ps, char *name, HcToken *t, bool define) {
	for (LabelRef *l = ps->fn_labels; l; l = l->next) {
		if (!strcmp (l->name, name)) {
			if (define) {
				if (l->defined) hc_error_tok (ps->cc, t, "duplicate label %s", name);
				l->defined = true;
			}
			return;
		}
	}
	LabelRef *l = hc_xcalloc (ps->cc, 1, sizeof(LabelRef));
	l->name = name;
	l->tok = t;
	l->defined = define;
	l->next = ps->fn_labels;
	ps->fn_labels = l;
}

/* implicit Print/PutChars statements */
static HcNode *print_stmt(Parser *ps) {
	HcToken *t = ps->tk;
	bool ischar = t->kind == TK_CHR;
	HcNode *fmt = NULL;
	HcNode head = {0};
	HcNode *cur = &head;
	int nargs = 0;
	if (ischar) {
		if (t->len == 0) {
			/* '' expr : PutChars(expr) */
			ps->tk = ps->tk->next;
			HcNode *e = rvalize (expr (ps));
			expect (ps, ";");
			cur->next = e;
			return new_expr_stmt (call_named (ps, "PutChars", head.next, 1, t), t);
		}
		ps->tk = ps->tk->next;
		expect (ps, ";");
		cur->next = new_num (t->ival, t);
		return new_expr_stmt (call_named (ps, "PutChars", head.next, 1, t), t);
	}
	/* string statement */
	HcNode *s = primary (ps); /* handles adjacent concat */
	if (s->str_len == 0 && !is_punct (ps, ";") && !is_punct (ps, ",")) {
		/* "" fmt,args : variable format string */
		fmt = rvalize (expr (ps));
	} else {
		fmt = s;
	}
	cur->next = fmt;
	cur = fmt;
	nargs = 1;
	while (eat (ps, ",")) {
		HcNode *a = rvalize (expr (ps));
		cur->next = a;
		cur = a;
		nargs++;
	}
	expect (ps, ";");
	return new_expr_stmt (call_named (ps, "Print", head.next, nargs, t), t);
}

/* variable declaration (local) starting at a type token */
static HcNode *local_decl(Parser *ps) {
	HcToken *t = ps->tk;
	HcToken *hint = NULL, *func_hint = NULL, *align_hint = NULL, *nonnull_hint = NULL;
	collect_hints (ps, t, &hint, &func_hint, &align_hint, &nonnull_hint);
	reject_func_hint (ps, func_hint);
	HcType *base = type_at (ps, ps->tk);
	ps->tk = ps->tk->next;
	HcNode head = {0};
	HcNode *cur = &head;
	bool first = true;
	while (!is_punct (ps, ";")) {
		if (!first) {
			expect (ps, ",");
		}
		first = false;
		HcType *ty = base;
		while (eat (ps, "*")) {
			ty = ptr_to (ps->cc, ty);
		}
		ty = hinted_nonnull_type (ps, ty, nonnull_hint);
		/* reg/noreg/no_warn qualifiers: skip */
		while (is_kw (ps, "reg") || is_kw (ps, "noreg")) {
			bool was_reg = is_kw (ps, "reg");
			ps->tk = ps->tk->next;
			/* optional register name after 'reg' */
			if (was_reg && ps->tk->kind == TK_ID && ps->tk->next->kind == TK_ID) {
				ps->tk = ps->tk->next;
			}
		}
		/* function pointer declarator: (*name)(params) */
		if (is_punct (ps, "(")) {
			char *name = NULL;
			HcType *fpty = parse_funcptr_declarator (ps, ty, &name, true,
				"function pointer name");
			HcObj *var = new_local (ps, name,
				hinted_type (ps, fpty, hint));
			var->align = hint_alignment (ps, var->ty, align_hint);
			if (eat (ps, "=")) {
				HcNode *rhs = expr (ps);
				HcNode *a = new_assign (ps, new_var_node (var, t), rhs, t);
				cur->next = new_expr_stmt (a, t);
				cur = cur->next;
			}
			continue;
		}
		HcToken *nt = ps->tk;
		char *name = take_name (ps, "variable name", true);
		if (is_punct (ps, "(")) {
			hc_error_tok (ps->cc, nt,
				"local functions are not allowed in HolyC; move '%s' to file scope",
				name);
		}
		while (eat (ps, "[")) {
			HcNode *len = comma_expr (ps);
			expect (ps, "]");
			ty = array_of (ps->cc, ty, eval_const (ps, len));
		}
		HcObj *var = new_local (ps, name, hinted_type (ps, ty, hint));
		var->align = hint_alignment (ps, var->ty, align_hint);
		if (eat (ps, "=")) {
			if (is_punct (ps, "{")) {
				/* brace initializer for 1-D arrays */
				if (ty->kind != HC_ARRAY) {
					hc_error_tok (ps->cc, ps->tk, "brace initializer needs an array");
				}
				ps->tk = ps->tk->next;
				int idx = 0;
				while (!is_punct (ps, "}")) {
					if (idx) {
						expect (ps, ",");
					}
					if (is_punct (ps, "}")) {
						break;
					}
					if (idx >= ty->array_len) hc_error_tok (ps->cc, nt, "too many array initializers");
					HcNode *v = expr (ps);
					HcNode *dst = new_node (ND_DEREF, nt);
					HcNode *addr = new_binary (ps, ND_ADD, new_var_node (var, nt), new_num (idx, nt), nt);
					dst->lhs = addr;
					dst->ty = ty->base;
					cur->next = new_expr_stmt (new_assign (ps, dst, v, nt), nt);
					cur = cur->next;
					idx++;
				}
				expect (ps, "}");
			} else {
				HcNode *rhs = expr (ps);
				if (ty->kind == HC_ARRAY && rhs->kind == ND_STR) {
					if (rhs->str_len >= ty->size) hc_error_tok (ps->cc, nt, "string does not fit in array");
					/* U8 buf[N] = "str": copy bytes incl. NUL */
					HcNode *a1 = new_var_node (var, nt);
					HcNode *args = rvalize (a1);
					args->next = rhs;
					rhs->next = new_num (rhs->str_len + 1, nt);
					cur->next = new_expr_stmt (call_named (ps, "MemCpy", args, 3, nt), nt);
					cur = cur->next;
				} else {
					HcNode *a = new_assign (ps, new_var_node (var, nt), rhs, nt);
					cur->next = new_expr_stmt (a, nt);
					cur = cur->next;
				}
			}
		}
	}
	expect (ps, ";");
	if (!head.next) {
		return new_node (ND_NOP, t);
	}
	if (!head.next->next) {
		return head.next;
	}
	HcNode *blk = new_node (ND_BLOCK, t);
	blk->body = head.next;
	return blk;
}

/* ------------------------------------------------------------- switch */

typedef struct SwCase SwCase;
struct SwCase {
	SwCase *next;
	int64_t lo, hi;
	bool is_default;
	char *label;       /* jump target (case body or group stub) */
	int group;         /* -1 = ungrouped, else group index */
};

typedef struct {
	SwCase *cases, *cases_tail;
	int64_t next_case_val;
	char *exit_label;
	int ngroups;
	int cur_group;         /* -1 outside start:/end: */
	char *group_porch[64]; /* label of porch start per group */
	char *group_end[64];
	HcObj *grp_var;
	HcNode *grp_head, *grp_tail;   /* statement chain being built */
	SwCase *grp_first_case;      /* first case of current group */
	bool in_porch;               /* between start: and first case of group */
	HcNode *porch_dispatch_anchor; /* where to insert porch dispatch */
} SwCtx;

static void sw_append(SwCtx *sw, HcNode *n) {
	if (sw->grp_tail) {
		sw->grp_tail->next = n;
	} else {
		sw->grp_head = n;
	}
	sw->grp_tail = n;
	while (sw->grp_tail->next) {
		sw->grp_tail = sw->grp_tail->next;
	}
}

static HcNode *switch_stmt(Parser *ps, HcToken *t) {
	bool nobound = is_punct (ps, "[");
	HcNode *cond;
	if (nobound) {
		expect (ps, "[");
		cond = comma_expr (ps);
		expect (ps, "]");
	} else {
		expect (ps, "(");
		cond = comma_expr (ps);
		expect (ps, ")");
	}
	expect (ps, "{");

	SwCtx sw = {0};
	sw.exit_label = new_label (ps, "swend");
	sw.cur_group = -1;
	sw.next_case_val = 0;

	HcObj *swval = new_temp (ps, ty_i64);
	HcNode *setup = new_expr_stmt (new_assign (ps, new_var_node (swval, t), rvalize (cond), t), t);

	char *save_break = ps->break_label;
	ps->break_label = sw.exit_label;

	/* First pass: parse body statements, recording case labels inline. */
	enter_scope (ps);
	while (!is_punct (ps, "}")) {
		HcToken *ct = ps->tk;
		if (is_kw (ps, "case")) {
			ps->tk = ps->tk->next;
			SwCase *c = hc_xcalloc (ps->cc, 1, sizeof(SwCase));
			if (is_punct (ps, ":")) {
				c->lo = c->hi = sw.next_case_val;
			} else {
				c->lo = eval_const (ps, expr (ps));
				c->hi = c->lo;
				if (eat (ps, "...")) {
					c->hi = eval_const (ps, expr (ps));
				}
			}
			expect (ps, ":");
			sw.next_case_val = c->hi + 1;
			c->label = new_label (ps, "case");
			c->group = sw.cur_group;
			if (sw.cases_tail) {
				sw.cases_tail->next = c;
			} else {
				sw.cases = c;
			}
			sw.cases_tail = c;
			if (sw.cur_group >= 0 && sw.in_porch) {
				/* end of porch: dispatch to selected case */
				sw.in_porch = false;
				sw.grp_first_case = c;
				/* porch dispatch emitted in pass 2 (needs all group cases) */
				HcNode *anchor = new_node (ND_NOP, ct);
				anchor->label = hc_xasprintf (ps->cc, "porch%d", sw.cur_group);
				sw_append (&sw, anchor);
				sw.porch_dispatch_anchor = anchor;
			}
			sw_append (&sw, new_labelstmt (c->label, ct));
			continue;
		}
		if (is_kw (ps, "default")) {
			ps->tk = ps->tk->next;
			expect (ps, ":");
			SwCase *c = hc_xcalloc (ps->cc, 1, sizeof(SwCase));
			c->is_default = true;
			c->label = new_label (ps, "default");
			c->group = sw.cur_group;
			if (sw.cases_tail) {
				sw.cases_tail->next = c;
			} else {
				sw.cases = c;
			}
			sw.cases_tail = c;
			sw_append (&sw, new_labelstmt (c->label, ct));
			continue;
		}
		if (is_kw (ps, "start") && ps->tk->next->kind == TK_PUNCT && !strcmp (ps->tk->next->str, ":")) {
			ps->tk = ps->tk->next->next;
			if (sw.cur_group >= 0) {
				hc_error_tok (ps->cc, ct, "nested start:/end: groups are not supported");
			}
			if (sw.ngroups >= 64) {
				hc_error_tok (ps->cc, ct, "too many sub_switch groups");
			}
			sw.cur_group = sw.ngroups++;
			if (!sw.grp_var) {
				sw.grp_var = new_temp (ps, ty_i64);
			}
			sw.group_porch[sw.cur_group] = new_label (ps, "porch");
			sw.group_end[sw.cur_group] = new_label (ps, "gend");
			sw.in_porch = true;
			/* falling into the porch selects the first case of the group */
			sw_append (&sw, new_expr_stmt (new_assign (ps,
				new_var_node (sw.grp_var, ct), new_num (-1, ct), ct), ct));
			sw_append (&sw, new_labelstmt (sw.group_porch[sw.cur_group], ct));
			ps->break_label = sw.group_end[sw.cur_group];
			continue;
		}
		if (is_kw (ps, "end") && ps->tk->next->kind == TK_PUNCT && !strcmp (ps->tk->next->str, ":")) {
			HcToken *et = ps->tk;
			ps->tk = ps->tk->next->next;
			if (sw.cur_group < 0) {
				hc_error_tok (ps->cc, et, "end: without start:");
			}
			sw_append (&sw, new_labelstmt (sw.group_end[sw.cur_group], et));
			sw.cur_group = -1;
			ps->break_label = sw.exit_label;
			continue;
		}
		HcNode *s = stmt (ps);
		sw_append (&sw, s);
	}
	expect (ps, "}");
	leave_scope (ps);
	ps->break_label = save_break;

	if (sw.cur_group >= 0) {
		hc_error_tok (ps->cc, t, "start: without end: in switch");
	}

	/* Pass 2: build dispatch. */
	HcNode *blk = new_node (ND_BLOCK, t);
	HcNode head = {0};
	HcNode *cur = &head;
	cur->next = setup;
	cur = setup;

	char *default_label = NULL;
	for (SwCase *c = sw.cases; c; c = c->next) {
		if (c->is_default) {
			default_label = c->label;
		}
	}
	/* dispatch: if (v>=lo && v<=hi) goto target */
	int case_idx_in_group[64] = {0};
	for (SwCase *c = sw.cases; c; c = c->next) {
		if (c->is_default) {
			continue;
		}
		HcNode *test;
		HcNode *v = new_var_node (swval, t);
		if (c->lo == c->hi) {
			test = new_binary (ps, ND_EQ, v, new_num (c->lo, t), t);
		} else {
			HcNode *ge = new_binary (ps, ND_LE, new_num (c->lo, t), new_var_node (swval, t), t);
			HcNode *le = new_binary (ps, ND_LE, new_var_node (swval, t), new_num (c->hi, t), t);
			test = new_binary (ps, ND_LOGAND, ge, le, t);
		}
		HcNode *br = new_node (ND_IF, t);
		br->cond = test;
		if (c->group >= 0) {
			/* stub: select case in group, enter porch */
			int idx = case_idx_in_group[c->group]++;
			c->hi = idx; /* reuse: idx within group for porch dispatch */
			HcNode *stub = new_node (ND_BLOCK, t);
			HcNode *sel = new_expr_stmt (new_assign (ps,
				new_var_node (sw.grp_var, t), new_num (idx, t), t), t);
			sel->next = new_goto (sw.group_porch[c->group], t);
			stub->body = sel;
			br->then = stub;
		} else {
			br->then = new_goto (c->label, t);
		}
		cur->next = br;
		cur = br;
	}
	cur->next = new_goto (default_label? default_label: sw.exit_label, t);
	cur = cur->next;

	/* splice body; replace porch anchors with in-group dispatch */
	HcNode *body = sw.grp_head;
	for (HcNode *s = body, *prev = cur; s; prev = s, s = s->next) {
		if (s->kind == ND_NOP && s->label && !strncmp (s->label, "porch", 5)) {
			int g = atoi (s->label + 5);
			/* dispatch: grp_var == idx -> goto case label; -1 falls to first */
			HcNode dh = {0};
			HcNode *dc = &dh;
			for (SwCase *c = sw.cases; c; c = c->next) {
				if (c->group != g || c->is_default) {
					continue;
				}
				HcNode *br = new_node (ND_IF, t);
				br->cond = new_binary (ps, ND_EQ, new_var_node (sw.grp_var, t),
					new_num (c->hi, t), t); /* hi = idx in group */
				br->then = new_goto (c->label, t);
				dc->next = br;
				dc = br;
			}
			/* fall to first case in group (label follows anchor) */
			if (dh.next) {
				dc->next = s->next;
				prev->next = dh.next;
				s = dc;
			}
		}
	}
	cur->next = body;
	while (cur->next) {
		cur = cur->next;
	}
	cur->next = new_labelstmt (sw.exit_label, t);
	blk->body = head.next;
	return blk;
}

/* ------------------------------------------------------------- stmt */

static HcNode *stmt(Parser *ps) {
	HcToken *t = ps->tk;
	if ((t->kind == TK_KEYWORD || t->kind == TK_TYPE) && t->next &&
	    t->next->kind == TK_PUNCT && !strcmp (t->next->str, ":")) {
		reject_reserved_name (ps, t, "label name", true);
	}
	if (is_punct (ps, "{")) {
		return block_stmt (ps);
	}
	if (eat (ps, ";")) {
		return new_node (ND_NOP, t);
	}
	if (is_kw (ps, "if")) {
		ps->tk = ps->tk->next;
		expect (ps, "(");
		HcNode *n = new_node (ND_IF, t);
		n->cond = to_bool (ps, rvalize (comma_expr (ps)));
		expect (ps, ")");
		n->then = stmt (ps);
		if (is_kw (ps, "else")) {
			ps->tk = ps->tk->next;
			n->els = stmt (ps);
		}
		return n;
	}
	if (is_kw (ps, "while")) {
		ps->tk = ps->tk->next;
		expect (ps, "(");
		HcNode *n = new_node (ND_WHILE, t);
		n->cond = to_bool (ps, rvalize (comma_expr (ps)));
		expect (ps, ")");
		char *end = new_label (ps, "wend");
		char *save = ps->break_label;
		ps->break_label = end;
		n->then = stmt (ps);
		ps->break_label = save;
		HcNode *blk = new_node (ND_BLOCK, t);
		blk->body = n;
		n->next = new_labelstmt (end, t);
		return blk;
	}
	if (is_kw (ps, "do")) {
		ps->tk = ps->tk->next;
		HcNode *n = new_node (ND_DOWHILE, t);
		char *end = new_label (ps, "dend");
		char *save = ps->break_label;
		ps->break_label = end;
		n->then = stmt (ps);
		ps->break_label = save;
		if (!is_kw (ps, "while")) {
			hc_error_tok (ps->cc, ps->tk, "expected 'while' after do body");
		}
		ps->tk = ps->tk->next;
		expect (ps, "(");
		n->cond = to_bool (ps, rvalize (comma_expr (ps)));
		expect (ps, ")");
		expect (ps, ";");
		HcNode *blk = new_node (ND_BLOCK, t);
		blk->body = n;
		n->next = new_labelstmt (end, t);
		return blk;
	}
	if (is_kw (ps, "for")) {
		ps->tk = ps->tk->next;
		expect (ps, "(");
		HcNode *n = new_node (ND_FOR, t);
		enter_scope (ps);
		if (!is_punct (ps, ";")) {
			if (is_type_start (ps, ps->tk) &&
			    (ps->tk->next->kind == TK_ID ||
			     ps->tk->next->kind == TK_KEYWORD ||
			     ps->tk->next->kind == TK_TYPE)) {
				n->init = local_decl (ps);
			} else {
				n->init = new_expr_stmt (comma_expr (ps), t);
				expect (ps, ";");
			}
		} else {
			expect (ps, ";");
		}
		if (!is_punct (ps, ";")) {
			n->cond = to_bool (ps, rvalize (comma_expr (ps)));
		}
		expect (ps, ";");
		if (!is_punct (ps, ")")) {
			n->inc = new_expr_stmt (comma_expr (ps), t);
		}
		expect (ps, ")");
		char *end = new_label (ps, "fend");
		char *save = ps->break_label;
		ps->break_label = end;
		n->then = stmt (ps);
		ps->break_label = save;
		leave_scope (ps);
		HcNode *blk = new_node (ND_BLOCK, t);
		blk->body = n;
		n->next = new_labelstmt (end, t);
		return blk;
	}
	if (is_kw (ps, "switch")) {
		ps->tk = ps->tk->next;
		return switch_stmt (ps, t);
	}
	if (is_kw (ps, "return")) {
		ps->tk = ps->tk->next;
		HcNode *n = new_node (ND_RETURN, t);
		if (!is_punct (ps, ";")) {
			HcNode *e = rvalize (comma_expr (ps));
			HcType *rt = ps->cur_fn->ty->base;
			if (rt && rt->kind == HC_F64) {
				e = to_f64 (e);
			} else if (rt && rt->kind != HC_VOID && e->ty->kind == HC_F64) {
				e = to_int (e);
			}
			require_nonnull (ps, rt, e, t, "return value");
			if (rt) {
				require_fnptr_compat (ps, rt, e, t);
			}
			if (rt && rt->kind == HC_VOID) {
				/* U0 fn: evaluate for side effects, discard */
				n->lhs = NULL;
				HcNode *blk = new_node (ND_BLOCK, t);
				HcNode *es = new_expr_stmt (e, t);
				es->next = n;
				blk->body = es;
				expect (ps, ";");
				return blk;
			}
			if (rt && rt->kind == HC_CLASS) {
				/* copy the class value into the caller's temporary and
				 * hand its address back */
				if (e->ty != rt) {
					hc_error_tok (ps->cc, t, "return value must be a %s", rt->name);
				}
				HcObj *sret = find_var (ps, "__sret");
				HcNode *dst = rvalize (new_var_node (sret, t));
				HcNode *src = new_unary (ps, ND_ADDR, e, t);
				src->ty = ptr_to (ps->cc, rt);
				dst->next = src;
				src->next = new_num (rt->size, t);
				HcNode *blk = new_node (ND_BLOCK, t);
				HcNode *cp = new_expr_stmt (call_named (ps, "MemCpy", dst, 3, t), t);
				n->lhs = rvalize (new_var_node (sret, t));
				cp->next = n;
				blk->body = cp;
				expect (ps, ";");
				return blk;
			}
			n->lhs = e;
		}
		expect (ps, ";");
		return n;
	}
	if (is_kw (ps, "break")) {
		ps->tk = ps->tk->next;
		expect (ps, ";");
		if (!ps->break_label) {
			hc_error_tok (ps->cc, t, "break outside of a loop or switch");
		}
		return new_goto (ps->break_label, t);
	}
	if (is_kw (ps, "continue")) {
		hc_error_tok (ps->cc, t, "HolyC has no 'continue' statement; use goto (see doc/language.md)");
	}
	if (is_kw (ps, "goto")) {
		ps->tk = ps->tk->next;
		char *name = take_name (ps, "label name after goto", true);
		expect (ps, ";");
		label_use (ps, name, t, false);
		return new_goto (hc_xasprintf (ps->cc, "u_%s", name), t);
	}
	if (is_kw (ps, "try")) {
		ps->tk = ps->tk->next;
		HcNode *n = new_node (ND_TRY, t);
		n->then = block_stmt (ps);
		if (!is_kw (ps, "catch")) {
			hc_error_tok (ps->cc, ps->tk, "expected 'catch' after try block");
		}
		ps->tk = ps->tk->next;
		n->els = block_stmt (ps);
		return n;
	}
	if (is_kw (ps, "no_warn")) {
		while (!eat (ps, ";")) {
			if (ps->tk->kind == TK_EOF) {
				hc_error_tok (ps->cc, t, "unterminated no_warn");
			}
			ps->tk = ps->tk->next;
		}
		return new_node (ND_NOP, t);
	}
	if (is_kw (ps, "asm")) {
		require_asm_enabled (ps, t);
		reject_asm_hints (ps, t);
		AholyAsm *a = hc_asm_parse (ps->cc, &ps->tk, ++ps->asm_counter);
		bind_asm_operands (ps, a);
		HcNode *n = new_node (ND_ASM, t);
		n->asm_block = a;
		if (!ps->prog->asm_tok) {
			ps->prog->asm_tok = t;
		}
		return n;
	}
	if (is_kw (ps, "lock")) {
		/* compile the block without lock semantics */
		ps->tk = ps->tk->next;
		return block_stmt (ps);
	}
	/* label? ident ':' (not '::') */
	if (t->kind == TK_ID && t->next && t->next->kind == TK_PUNCT &&
	    !strcmp (t->next->str, ":") && !is_type_start (ps, t)) {
		char *name = t->str;
		ps->tk = t->next->next;
		label_use (ps, name, t, true);
		return new_labelstmt (hc_xasprintf (ps->cc, "u_%s", name), t);
	}
	/* declaration? */
	if (is_type_start (ps, t)) {
		HcToken *n1 = t->next;
		/* distinguish `I64 x;` from expression starting with cast-able name */
		if (n1->kind == TK_ID || n1->kind == TK_KEYWORD ||
		    n1->kind == TK_TYPE || (n1->kind == TK_PUNCT &&
		    (!strcmp (n1->str, "*") || !strcmp (n1->str, "("))) ) {
			/* class name followed by '(' would be odd; require ident/star */
			if (n1->kind == TK_ID || n1->kind == TK_KEYWORD ||
			    n1->kind == TK_TYPE || !strcmp (n1->str, "*") ||
			    (n1->kind == TK_PUNCT && !strcmp (n1->str, "(") &&
			     n1->next && n1->next->kind == TK_PUNCT && !strcmp (n1->next->str, "*"))) {
				return local_decl (ps);
			}
		}
	}
	/* implicit print statements */
	if (t->kind == TK_STR || t->kind == TK_CHR) {
		return print_stmt (ps);
	}
	HcNode *e = comma_expr (ps);
	expect (ps, ";");
	return new_expr_stmt (e, t);
}

static HcNode *block_stmt(Parser *ps) {
	HcToken *t = ps->tk;
	expect (ps, "{");
	enter_scope (ps);
	HcNode head = {0};
	HcNode *cur = &head;
	while (!is_punct (ps, "}")) {
		if (ps->tk->kind == TK_EOF) {
			hc_error_tok (ps->cc, t, "unterminated block");
		}
		HcNode *s = stmt (ps);
		cur->next = s;
		while (cur->next) {
			cur = cur->next;
		}
	}
	expect (ps, "}");
	leave_scope (ps);
	HcNode *n = new_node (ND_BLOCK, t);
	n->body = head.next;
	return n;
}

/* --------------------------------------------------------- declarations */

static void check_labels(Parser *ps) {
	for (LabelRef *l = ps->fn_labels; l; l = l->next) {
		if (!l->defined) {
			hc_error_tok (ps->cc, l->tok, "goto to undefined label '%s'", l->name);
		}
	}
	ps->fn_labels = NULL;
}

/* parse params: (type name=dft, ..., ...) — returns param chain */
static void parse_params(Parser *ps, HcObj *fn) {
	expect (ps, "(");
	HcObj head = {0};
	HcObj *cur = &head;
	HcNode *defaults[256];
	int n = 0;
	bool first = true;
	if (returns_class (fn->ty)) {
		cur->next = new_obj (ps, "__sret", ptr_to (ps->cc, fn->ty->base));
		cur = cur->next;
		defaults[n++] = NULL;
	}
	while (!is_punct (ps, ")")) {
		if (!first) {
			expect (ps, ",");
		}
		first = false;
		if (eat (ps, "...")) {
			fn->is_variadic = true;
			break;
		}
		if (!is_type_start (ps, ps->tk)) {
			hc_error_tok (ps->cc, ps->tk, "expected parameter type");
		}
		HcToken *hint = NULL, *func_hint = NULL, *align_hint = NULL, *nonnull_hint = NULL;
		collect_hints (ps, ps->tk, &hint, &func_hint, &align_hint, &nonnull_hint);
		reject_func_hint (ps, func_hint);
		if (align_hint) {
			hc_error_tok (ps->cc, align_hint, "@align applies only to classes, fields, and local variables");
		}
		HcType *ty = parse_typespec (ps);
		/* (U0) means no params */
		if (ty == ty_u0 && is_punct (ps, ")") && n == 0) {
			hinted_type (ps, ty, hint);
			break;
		}
		char *name = NULL;
		if (is_punct (ps, "(")) {
			ty = parse_funcptr_declarator (ps, ty, &name, false,
				"function-pointer parameter name");
		} else if (ps->tk->kind == TK_ID) {
			name = take_name (ps, "parameter name", true);
		} else if (ps->tk->kind == TK_KEYWORD || ps->tk->kind == TK_TYPE) {
			reject_reserved_name (ps, ps->tk, "parameter name", true);
		}
		while (eat (ps, "[")) {
			/* array param decays to pointer; size ignored */
			if (!is_punct (ps, "]")) {
				eval_const (ps, expr (ps));
			}
			expect (ps, "]");
			ty = ptr_to (ps->cc, ty);
		}
		ty = hinted_nonnull_type (ps, ty, nonnull_hint);
		if (ty->kind == HC_CLASS) {
			hc_error_tok (ps->cc, ps->tk, "class values cannot be parameters; pass a pointer");
		}
		HcObj *p = new_obj (ps, name? name: hc_xasprintf (ps->cc, "arg%d", n),
			hinted_type (ps, ty, hint));
		defaults[n] = NULL;
		if (eat (ps, "=")) {
			if (eat (ps, "lastclass")) {
				defaults[n] = nd_lastclass;
			} else {
				defaults[n] = rvalize (expr (ps));
				if (ty->kind == HC_F64) {
					defaults[n] = to_f64 (defaults[n]);
				} else if (defaults[n]->ty->kind == HC_F64) {
					defaults[n] = to_int (defaults[n]);
				}
			}
		}
		n++;
		if (n >= 250) {
			hc_error_tok (ps->cc, ps->tk, "too many parameters");
		}
		cur->next = p;
		cur = p;
	}
	expect (ps, ")");
	/* implicit argc/argv params; a bodiless extern with ...
	 * is a C import instead and keeps the real C varargs ABI */
	if (fn->is_variadic && !fn->is_extern) {
		HcObj *pargc = new_obj (ps, hc_xstrdup (ps->cc, "argc"), ty_i64);
		HcObj *pargv = new_obj (ps, hc_xstrdup (ps->cc, "argv"),
			ptr_to (ps->cc, ty_i64));
		cur->next = pargc;
		pargc->next = pargv;
		cur = pargv;
	}
	for (HcObj *p = head.next; p; p = p->next) {
		p->is_param = true;
	}
	fn->params = head.next;
	fn->nparams = n;
	fn->defaults = hc_xmalloc (ps->cc, sizeof(HcNode *) * (n? n: 1));
	memcpy (fn->defaults, defaults, sizeof(HcNode *) * n);
}

static void add_func(Parser *ps, HcObj *fn) {
	if (ps->funcs_tail) {
		ps->funcs_tail->next = fn;
	} else {
		ps->prog->funcs = fn;
	}
	ps->funcs_tail = fn;
}

static void parse_class(Parser *ps, bool is_union, int align_all) {
	ps->tk = ps->tk->next; /* class/union */
	char *name = take_name (ps, "class name", false);
	HcType *ty = find_class (ps, name);
	if (!ty) {
		ty = new_type (ps->cc, HC_CLASS, 0, 1);
		ty->name = name;
		ty->is_union = is_union;
		ClassEnt *c = hc_xcalloc (ps->cc, 1, sizeof(ClassEnt));
		c->name = name;
		c->ty = ty;
		c->next = ps->classes;
		ps->classes = c;
	}
	if (eat (ps, ";")) {
		return; /* forward declaration */
	}
	if (eat (ps, ":")) {
		reject_reserved_name (ps, ps->tk, "parent class name", false);
		if (ps->tk->kind != TK_ID) {
			hc_error_tok (ps->cc, ps->tk, "expected parent class name");
		}
		HcType *parent = find_class (ps, ps->tk->str);
		if (!parent) {
			hc_error_tok (ps->cc, ps->tk, "unknown parent class '%s'", ps->tk->str);
		}
		ty->parent = parent;
		ps->tk = ps->tk->next;
	}
	expect (ps, "{");
	/* TempleOS layout: members are packed back to back, no alignment or
	 * padding.  "$$ = expr;" moves the offset for the next member; the
	 * most negative offset grows the class like TempleOS neg_offset. */
	int off = ty->parent? ty->parent->size: 0;
	int align = ty->parent? ty->parent->align: 1;
	int layout_align = align;
	int neg = 0;
	int union_base = 0;
	bool aligned_layout = align_all;
	bool save_in_class = ps->in_class_body;
	ps->in_class_body = true;
	HcMember head = {0};
	HcMember *cur = &head;
	while (!is_punct (ps, "}")) {
		ps->class_dol_offset = is_union? union_base: off;
		if (eat (ps, ";")) {
			continue;
		}
		if (is_punct (ps, "$$")) {
			ps->tk = ps->tk->next;
			expect (ps, "=");
			int v = (int)eval_const (ps, expr (ps));
			expect (ps, ";");
			if (-v > neg) {
				neg = -v;
			}
			if (is_union) {
				union_base = v;
			} else {
				off = v;
			}
			continue;
		}
		if (!is_type_start (ps, ps->tk)) {
			hc_error_tok (ps->cc, ps->tk, "expected member type");
		}
		HcToken *hint = NULL, *func_hint = NULL, *align_hint = NULL, *nonnull_hint = NULL;
		collect_hints (ps, ps->tk, &hint, &func_hint, &align_hint, &nonnull_hint);
		reject_func_hint (ps, func_hint);
		aligned_layout |= ps->align_hints && align_hint != NULL;
		HcType *base = parse_typespec (ps);
		/* strip stars parsed by typespec: they apply to first declarator only
		 * in C; HolyC code in practice writes one declarator per star usage.
		 * parse_typespec consumed them, keep as-is for first; extra
		 * declarators share the starred type. */
		bool first = true;
		for (;;) {
			HcType *mty = base;
			if (!first) {
				while (eat (ps, "*")) {
					mty = ptr_to (ps->cc, mty);
				}
			}
			mty = hinted_nonnull_type (ps, mty, nonnull_hint);
			first = false;
			char *mname;
			if (is_punct (ps, "(")) {
				mname = NULL;
				mty = parse_funcptr_declarator (ps, mty, &mname, true,
					"function pointer member name");
			} else {
				mname = take_name (ps, "member name", true);
			}
			while (eat (ps, "[")) {
				HcNode *len = comma_expr (ps);
				expect (ps, "]");
				mty = array_of (ps->cc, mty, eval_const (ps, len));
			}
			if (mty->kind == HC_CLASS && mty->size == 0) {
				hc_error_tok (ps->cc, ps->tk, "member of incomplete class type");
			}
			HcMember *m = hc_xcalloc (ps->cc, 1, sizeof(HcMember));
			m->name = mname;
			m->ty = hinted_type (ps, mty, hint);
			int natural = mty->align? mty->align: 1;
			int policy = ps->align_hints && align_hint?
				align_hint->hint_align: align_all;
			int a = policy < 0? natural: policy;
			int pos = is_union? union_base: off;
			if (policy) {
				pos = align_up (pos, a);
				if (a > layout_align) {
					layout_align = a;
				}
			}
			if (is_union) {
				m->offset = pos;
				if (pos + mty->size > off) {
					off = pos + mty->size;
				}
			} else {
				m->offset = pos;
				off = pos + mty->size;
			}
			if (natural > align) {
				align = natural;
			}
			cur->next = m;
			cur = m;
			ps->class_dol_offset = is_union? union_base: off;
			if (!eat (ps, ",")) {
				break;
			}
		}
		expect (ps, ";");
	}
	expect (ps, "}");
	eat (ps, ";");
	ps->in_class_body = save_in_class;
	ty->members = head.next;
	ty->align = aligned_layout? layout_align: align;
	ty->size = aligned_layout? align_up (off + neg, layout_align): off + neg;
}

/* function definition or declaration after type+name(  */
static void parse_func(Parser *ps, HcType *ret, char *name, bool is_extern,
		bool is_public, HcToken *inline_tok, char *link_name) {
	HcObj *fn = find_func (ps, name);
	bool fresh = !fn;
	HcType *prior_ty = fresh? NULL: fn->ty;
	if (fresh) {
		fn = new_obj (ps, name, NULL);
		fn->is_func = true;
	}
	if (ret->kind == HC_CLASS && is_extern) {
		hc_error_tok (ps->cc, ps->tk,
			"extern function %s cannot return a class value; return a pointer", name);
	}
	HcType *fnty = new_type (ps->cc, HC_FUNC, 8, 8);
	fnty->base = ret;
	fn->ty = fnty;
	fn->is_extern = is_extern;
	if (link_name) {
		if (inline_tok && (inline_tok->hints & HINT_INLINE)) {
			hc_error_tok (ps->cc, inline_tok,
				"cannot @inline an _extern assembler symbol; put the asm block in an @inline HolyC function");
		}
		if (fn->link_name && strcmp (fn->link_name, link_name)) {
			hc_error_tok (ps->cc, ps->tk, "conflicting assembler name for function %s", name);
		}
		fn->link_name = link_name;
	}
	if (inline_tok) {
		if (fn->hints && fn->hints != inline_tok->hints) {
			hc_error_tok (ps->cc, inline_tok, "conflicting inline hint for function %s", name);
		}
		fn->hints = inline_tok->hints;
	}
	if (ps->tk->file && (!strcmp (ps->tk->file, "<prelude>") || !strcmp (ps->tk->file, "<exe-api>"))) {
		fn->from_prelude = true;
	}
	if (is_public) {
		fn->is_public = true;
	}
	enter_scope (ps);
	HcObj *save_locals = ps->fn_locals;
	HcObj *save_fn = ps->cur_fn;
	LabelRef *save_labels = ps->fn_labels;
	ps->fn_locals = NULL;
	ps->fn_labels = NULL;
	ps->cur_fn = fn;
	fn->is_variadic = false;
	parse_params (ps, fn);
	/* Function designators use fn->ty, so retain the same signature there
	 * as in HcObj. This makes (&Function)(...) type checked as well. */
	fnty->nparams = fn->nparams;
	fnty->is_variadic = fn->is_variadic;
	fnty->is_holyc_variadic = fn->is_variadic &&
		!fn->is_extern;
	if (fn->nparams) {
		fnty->params = hc_xmalloc (ps->cc, sizeof(HcType *) * fn->nparams);
		HcObj *p = fn->params;
		for (int i = 0; i < fn->nparams; i++, p = p->next) {
			fnty->params[i] = p->ty;
		}
	}
	if (prior_ty && !same_type (prior_ty, fnty)) {
		hc_error_tok (ps->cc, ps->tk, "conflicting declaration of function %s", name);
	}
	if (fresh) {
		add_func (ps, fn);
	}
	if (eat (ps, ";")) {
		leave_scope (ps);
		ps->fn_locals = save_locals;
		ps->fn_labels = save_labels;
		ps->cur_fn = save_fn;
		return;
	}
	if (fn->body) {
		hc_error_tok (ps->cc, ps->tk, "redefinition of function %s", name);
	}
	/* params visible in body scope */
	for (HcObj *p = fn->params; p; p = p->next) {
		scope_push (ps, p->name, p);
	}
	fn->body = block_stmt (ps);
	check_labels (ps);
	fn->locals = ps->fn_locals;
	leave_scope (ps);
	ps->fn_locals = save_locals;
	ps->fn_labels = save_labels;
	ps->cur_fn = save_fn;
}

/* global variable declaration(s); initializers become startup stmts */
static HcNode *global_decl(Parser *ps, HcType *base, bool is_extern, bool is_public,
                         HcToken *hint, HcToken *nonnull_hint) {
	HcNode head = {0};
	HcNode *cur = &head;
	bool first = true;
	HcToken *t = ps->tk;
	while (!is_punct (ps, ";")) {
		if (!first) {
			expect (ps, ",");
		}
		first = false;
		HcType *ty = base;
		if (!first) {
			/* stars per declarator after the first */
		}
		while (eat (ps, "*")) {
			ty = ptr_to (ps->cc, ty);
		}
		ty = hinted_nonnull_type (ps, ty, nonnull_hint);
		if (is_punct (ps, "(")) {
			/* global function pointer */
			char *name = NULL;
			HcType *fpty = parse_funcptr_declarator (ps, ty, &name, true,
				"function pointer name");
			if (is_extern && fpty->base->is_variadic) {
				fpty->base->is_holyc_variadic = false;
			}
			HcObj *var = new_global (ps, name,
				hinted_type (ps, fpty, hint));
			var->is_extern = is_extern;
			var->is_public = is_public;
			if (eat (ps, "=")) {
				HcNode *rhs = expr (ps);
				cur->next = new_expr_stmt (new_assign (ps, new_var_node (var, t), rhs, t), t);
				cur = cur->next;
			}
			continue;
		}
		HcToken *nt = ps->tk;
		char *name = take_name (ps, "variable name", true);
		while (eat (ps, "[")) {
			HcNode *len = comma_expr (ps);
			expect (ps, "]");
			ty = array_of (ps->cc, ty, eval_const (ps, len));
		}
		HcObj *var = new_global (ps, name, hinted_type (ps, ty, hint));
		var->is_extern = is_extern;
		var->is_public = is_public;
		if (nt->file && !strcmp (nt->file, "<prelude>")) {
			var->from_prelude = true;
		}
		if (eat (ps, "=")) {
			if (is_punct (ps, "{")) {
				if (ty->kind != HC_ARRAY) {
					hc_error_tok (ps->cc, ps->tk, "brace initializer needs an array");
				}
				ps->tk = ps->tk->next;
				int idx = 0;
				while (!is_punct (ps, "}")) {
					if (idx) {
						expect (ps, ",");
					}
					if (is_punct (ps, "}")) {
						break;
					}
					if (idx >= ty->array_len) hc_error_tok (ps->cc, nt, "too many array initializers");
					HcNode *v = expr (ps);
					HcNode *dst = new_node (ND_DEREF, nt);
					dst->lhs = new_binary (ps, ND_ADD, new_var_node (var, nt), new_num (idx, nt), nt);
					dst->ty = ty->base;
					cur->next = new_expr_stmt (new_assign (ps, dst, v, nt), nt);
					cur = cur->next;
					idx++;
				}
				expect (ps, "}");
			} else {
				HcNode *rhs = expr (ps);
				if (ty->kind == HC_ARRAY && rhs->kind == ND_STR) {
					if (rhs->str_len >= ty->size) hc_error_tok (ps->cc, nt, "string does not fit in array");
					HcNode *args = rvalize (new_var_node (var, nt));
					args->next = rhs;
					rhs->next = new_num (rhs->str_len + 1, nt);
					cur->next = new_expr_stmt (call_named (ps, "MemCpy", args, 3, nt), nt);
					cur = cur->next;
				} else {
					cur->next = new_expr_stmt (new_assign (ps, new_var_node (var, nt), rhs, nt), nt);
					cur = cur->next;
				}
			}
		}
	}
	expect (ps, ";");
	return head.next;
}

/* ------------------------------------------------------------- top level */

HcProgram *hc_parse(Aholyc *cc, HcToken *tok, bool align_hints) {
	Parser state = {
		.cc = cc, .tk = tok, .uid_counter = 1, .label_counter = 1,
		.align_hints = align_hints,
	};
	Parser *ps = &state;
	ps->prog = hc_xcalloc (ps->cc, 1, sizeof(HcProgram));
	enter_scope (ps); /* global scope */

	HcObj *startup = new_obj (ps, hc_xstrdup (ps->cc, "__hc_start"), NULL);
	startup->is_func = true;
	HcType *fnty = new_type (ps->cc, HC_FUNC, 8, 8);
	/* Falling off global startup succeeds; an explicit top-level return
	 * becomes the hosted process exit status. */
	fnty->base = ty_i64;
	startup->ty = fnty;
	/* Like a variadic function, global-space startup receives a hidden
	 * count/vector pair.  CLI vector elements are pointer-sized I64 slots. */
	HcObj *pargc = new_obj (ps, hc_xstrdup (ps->cc, "argc"), ty_i64);
	HcObj *pargv = new_obj (ps, hc_xstrdup (ps->cc, "argv"),
		ptr_to (ps->cc, ty_i64));
	pargc->is_param = pargv->is_param = true;
	pargc->next = pargv;
	startup->params = pargc;
	startup->is_variadic = true;
	startup->defaults = hc_xmalloc (ps->cc, sizeof(HcNode *));
	ps->prog->startup = startup;

	HcNode top_head = {0};
	HcNode *top_cur = &top_head;

	while (ps->tk->kind != TK_EOF) {
		HcToken *hint = NULL;
		HcToken *inline_tok = NULL;
		HcToken *align_tok = NULL;
		HcToken *nonnull_tok = NULL;
		collect_hints (ps, ps->tk, &hint, &inline_tok, &align_tok, &nonnull_tok);
		/* function attribute keywords; 'public' exports the symbol */
		bool is_public = false;
		while (is_kw (ps, "public") || is_kw (ps, "interrupt") || is_kw (ps, "haserrcode") ||
		       is_kw (ps, "argpop") || is_kw (ps, "noargpop")) {
			if (is_kw (ps, "public")) {
				is_public = true;
			}
			ps->tk = ps->tk->next;
			collect_hints (ps, ps->tk, &hint, &inline_tok, &align_tok, &nonnull_tok);
		}
		bool is_extern = false;
		char *link_name = NULL;
		if (is_kw (ps, "extern") || is_kw (ps, "import") || is_kw (ps, "_extern") || is_kw (ps, "_import")) {
			bool asm_alias = is_kw (ps, "_extern") || is_kw (ps, "_import");
			is_extern = true;
			ps->tk = ps->tk->next;
			collect_hints (ps, ps->tk, &hint, &inline_tok, &align_tok, &nonnull_tok);
			/* `_extern ASM_SYMBOL HcType HolyCName(...)` binds a source name
			 * to a label supplied by a file-scope asm block. */
			if (asm_alias && ps->tk->kind == TK_ID && ps->tk->next &&
			    is_type_start (ps, ps->tk->next)) {
				link_name = ps->tk->str;
				ps->tk = ps->tk->next;
				collect_hints (ps, ps->tk, &hint, &inline_tok, &align_tok, &nonnull_tok);
			}
		}
		if (is_kw (ps, "class")) {
			if (hint) {
				hc_error_tok (ps->cc, hint, "@bits applies only to integer object declarations");
			}
			reject_func_hint (ps, inline_tok);
			if (nonnull_tok) {
				hc_error_tok (ps->cc, nonnull_tok, "@nonnull requires a pointer declaration");
			}
			parse_class (ps, false, align_tok && ps->align_hints? align_tok->hint_align: 0);
			continue;
		}
		if (is_kw (ps, "union")) {
			if (hint) {
				hc_error_tok (ps->cc, hint, "@bits applies only to integer object declarations");
			}
			reject_func_hint (ps, inline_tok);
			if (nonnull_tok) {
				hc_error_tok (ps->cc, nonnull_tok, "@nonnull requires a pointer declaration");
			}
			parse_class (ps, true, align_tok && ps->align_hints? align_tok->hint_align: 0);
			continue;
		}
		if (is_type_start (ps, ps->tk)) {
			/* type [stars] ident '(' => function; else global var(s) */
			HcToken *save = ps->tk;
			HcType *base = type_at (ps, ps->tk);
			ps->tk = ps->tk->next;
			HcType *ret = base;
			while (eat (ps, "*")) {
				ret = ptr_to (ps->cc, ret);
			}
			ret = hinted_nonnull_type (ps, ret, nonnull_tok);
			if ((ps->tk->kind == TK_KEYWORD || ps->tk->kind == TK_TYPE) &&
			    ps->tk->next && ps->tk->next->kind == TK_PUNCT &&
			    !strcmp (ps->tk->next->str, "(")) {
				reject_reserved_name (ps, ps->tk, "function name", true);
			}
			if (ps->tk->kind == TK_ID && ps->tk->next && ps->tk->next->kind == TK_PUNCT &&
			    !strcmp (ps->tk->next->str, "(")) {
				reject_reserved_name (ps, ps->tk, "function name", true);
				if (hint) {
					hc_error_tok (ps->cc, hint, "@bits applies only to integer object declarations");
				}
				if (align_tok) {
					hc_error_tok (ps->cc, align_tok, "@align does not apply to functions");
				}
				char *name = ps->tk->str;
				ps->tk = ps->tk->next;
				parse_func (ps, ret, name, is_extern, is_public, inline_tok,
					link_name);
				continue;
			}
			if (link_name) {
				hc_error_tok (ps->cc, save, "assembler aliases apply only to functions");
			}
			reject_func_hint (ps, inline_tok);
			if (align_tok) {
				hc_error_tok (ps->cc, align_tok, "@align applies only to classes, fields, and local variables");
			}
			/* global variable(s): rewind to after base name, stars are
			 * per-declarator in global_decl */
			ps->tk = save->next;
			HcObj *save_fn = ps->cur_fn;
			HcObj *save_locals = ps->fn_locals;
			ps->cur_fn = startup;
			ps->fn_locals = startup->locals;
			HcNode *init = global_decl (ps, base, is_extern, is_public, hint, nonnull_tok);
			startup->locals = ps->fn_locals;
			ps->fn_locals = save_locals;
			ps->cur_fn = save_fn;
			if (init) {
				top_cur->next = init;
				while (top_cur->next) {
					top_cur = top_cur->next;
				}
			}
			continue;
		}
		if (is_kw (ps, "asm")) {
			require_asm_enabled (ps, ps->tk);
			reject_asm_hints (ps, ps->tk);
			AholyAsm *a = hc_asm_parse (ps->cc, &ps->tk, ++ps->asm_counter);
			/* A labelled routine supplies an _extern symbol. Bare blocks
			 * are statements in startup, including the body of #exe. */
			if (a->begin->kind != TK_ID || !a->begin->next->str ||
			    strcmp (a->begin->next->str, ":")) {
				bind_asm_operands (ps, a);
				top_cur = top_cur->next = new_node (ND_ASM, a->tok);
				top_cur->asm_block = a;
				continue;
			}
			if (a->operands) {
				hc_error_tok (ps->cc, a->operands->tok,
					"named operands are only valid in inline asm");
			}
			if (ps->asm_tail) {
				ps->asm_tail->next = a;
			} else {
				ps->prog->asms = a;
			}
			ps->asm_tail = a;
			if (!ps->prog->asm_tok) {
				ps->prog->asm_tok = a->tok;
			}
			continue;
		}
		if (is_extern) {
			hc_error_tok (ps->cc, ps->tk, "expected declaration after extern");
		}
		if (hint) {
			hc_error_tok (ps->cc, hint, "@bits applies only to integer object declarations");
		}
		reject_func_hint (ps, inline_tok);
		if (align_tok) {
			hc_error_tok (ps->cc, align_tok, "@align applies only to classes, fields, and local variables");
		}
		/* top-level statement -> startup code */
		HcObj *save_fn = ps->cur_fn;
		HcObj *save_locals = ps->fn_locals;
		ps->cur_fn = startup;
		ps->fn_locals = startup->locals;
		HcNode *s = stmt (ps);
		startup->locals = ps->fn_locals;
		ps->fn_locals = save_locals;
		ps->cur_fn = save_fn;
		top_cur->next = s;
		while (top_cur->next) {
			top_cur = top_cur->next;
		}
	}
	check_labels (ps); /* top-level gotos */

	HcNode *body = new_node (ND_BLOCK, tok);
	body->body = top_head.next;
	startup->body = body;
	return ps->prog;
}
