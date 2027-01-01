/* aholyc parser: HolyC grammar -> core AST.
 * Sugar (default args, implicit Print, switch, range comparisons, ++/--,
 * compound assignment) is lowered here so backends stay small.
 */
#include "aholyc.h"
#include "cf_str.h"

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
static const HcType ty_f32_ = { .kind = HC_FLOAT, .size = 4, .align = 4 };
static const HcType ty_f64_ = { .kind = HC_FLOAT, .size = 8, .align = 8 };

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
static HcType *const ty_f32 = (HcType *)(const void *)&ty_f32_;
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

static void array_bound(Aholyc *cc, HcType *ty, int64_t len) {
	if (len < 0 || len > INT32_MAX || (len && ty->base->size > INT32_MAX / len))
		hc_error (cc, "invalid array size");
	ty->size = ty->base->size * len;
	ty->array_len = len;
}

static HcType *array_of(Aholyc *cc, HcType *base, int64_t len) {
	HcType *ty = new_type (cc, HC_ARRAY, 0, base->align);
	ty->base = base;
	array_bound (cc, ty, len);
	return ty;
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

enum { NAME_BUCKETS = 512 };

typedef struct ClassEnt ClassEnt;
struct ClassEnt { ClassEnt *next; HcType *ty; };

typedef struct LabelRef LabelRef;
struct LabelRef {
	LabelRef *next;
	char *name;
	HcToken *tok;
	HcLabel label;
	bool defined;
};

typedef struct {
	Aholyc *cc;
	HcToken *tk;
	HcObj *bindings;
	HcObj *vars[NAME_BUCKETS], *funcs[NAME_BUCKETS];
	HcProgram *prog;
	HcObj *cur_fn, *fn_locals, *funcs_tail, *globals_tail;
	HcLabel *break_label;
	HcNode *loop;
	ClassEnt *classes[NAME_BUCKETS];
	LabelRef *fn_labels;
	AholyAsm *asm_tail;
	int asm_counter, class_dol_offset;
	bool in_class_body, script;
} Parser;

/* '$$' inside a class/union body is the offset where the next member will
 * land (TempleOS class_dol_offset); outside it is the current code address. */

/* ------------------------------------------------------------- helpers */

static unsigned name_bucket(const char *name) {
	return cf_str_hash (cf_str_cstr (name)) % NAME_BUCKETS;
}

/* Insert at the head of both lists. Unwinding to a saved binding restores
 * shadowed names even when unrelated names share a bucket. */
static void scope_push(Parser *ps, HcObj *var) {
	unsigned i = name_bucket (var->name);
	var->hash_next = ps->vars[i];
	ps->vars[i] = var;
	var->scope_prev = ps->bindings;
	ps->bindings = var;
}

static void leave_scope(Parser *ps, HcObj *mark) {
	while (ps->bindings != mark) {
		HcObj *v = ps->bindings;
		ps->vars[name_bucket (v->name)] = v->hash_next;
		ps->bindings = v->scope_prev;
	}
}

static HcObj *lookup(HcObj **table, const char *name) {
	for (HcObj *v = table[name_bucket (name)]; v; v = v->hash_next)
		if (!strcmp (v->name, name)) return v;
	return NULL;
}

static HcObj *find_var(Parser *ps, const char *name) {
	HcObj *var = lookup (ps->vars, name);
	if (var) return var;
	/* A whole program's top-level code is its synthetic entry function.
	 * Its argc/argv pair is intentionally visible only there: putting these
	 * names in global scope would let ordinary functions capture parameters
	 * that do not belong to their frame. */
	if (ps->cur_fn == ps->prog->startup) {
		for (HcObj *p = ps->prog->startup->ty->params; p; p = p->next) {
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

static HcType *find_class(Parser *ps, const char *name) {
	for (ClassEnt *c = ps->classes[name_bucket (name)]; c; c = c->next)
		if (!strcmp (c->ty->name, name)) return c->ty;
	return NULL;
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
	if (ps->tk->kind != TK_ID) {
		hc_error_tok (ps->cc, ps->tk, "expected %s", what);
	}
	char *name = ps->tk->str;
	ps->tk = ps->tk->next;
	return name;
}

static HcObj *new_obj(Parser *ps, char *name, HcType *ty) {
	HcObj *o = hc_xcalloc (ps->cc, 1, sizeof(HcObj));
	o->name = name;
	o->ty = ty;
	return o;
}

static HcObj *new_local(Parser *ps, char *name, HcType *ty) {
	HcObj *o = new_obj (ps, name? name: "<temporary>", ty);
	o->next = ps->fn_locals;
	ps->fn_locals = o;
	if (name) scope_push (ps, o);
	return o;
}

static HcObj *new_temp(Parser *ps, HcType *ty) {
	return new_local (ps, NULL, ty);
}

static HcObj *new_global(Parser *ps, char *name, HcType *ty) {
	HcObj *o = new_obj (ps, name, ty);
	o->is_global = true;
	if (ps->globals_tail) {
		ps->globals_tail->next = o;
	} else {
		ps->prog->globals = o;
	}
	ps->globals_tail = o;
	scope_push (ps, o);
	return o;
}

static HcLabel *new_label(Parser *ps) {
	HcLabel *label = hc_xmalloc (ps->cc, sizeof(*label));
	label->id = UINT32_MAX;
	return label;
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

typedef struct {
	HcToken *bits, *func, *align, *nonnull;
} DeclHints;

typedef struct {
	DeclHints hints;
	bool global, is_extern, is_public;
	char *link_name;
} DeclSpec;

static void add_hint(HcToken **slot, HcToken *t, const char *name) {
	if (*slot) hc_error_tok (t->cc, t, "duplicate %s hint on declaration", name);
	*slot = t;
}

static void collect_hints(DeclHints *h, HcToken *t) {
	if (t->hint_bits) add_hint (&h->bits, t, "@bits");
	if (t->hints & (HINT_INLINE | HINT_NOINLINE)) add_hint (&h->func, t, "inline");
	if (t->hint_align) add_hint (&h->align, t, "@align");
	if (t->hints & HINT_NONNULL) add_hint (&h->nonnull, t, "@nonnull");
}

static void reject_func_hint(Parser *ps, HcToken *t) {
	if (t) {
		hc_error_tok (ps->cc, t, "inline hints apply only to function declarations");
	}
}

static DeclHints object_hints(Parser *ps) {
	DeclHints h = {0};
	collect_hints (&h, ps->tk);
	reject_func_hint (ps, h.func);
	return h;
}

static void reject_align_hint(Parser *ps, HcToken *t) {
	if (t) hc_error_tok (ps->cc, t, "@align applies only to classes, fields, and local variables");
}

static void reject_bits_hint(Parser *ps, HcToken *t) {
	if (t) hc_error_tok (ps->cc, t, "@bits applies only to integer object declarations");
}

static void reject_asm_hints(Parser *ps, HcToken *t) {
	if (t->hints & (HINT_INLINE | HINT_NOINLINE)) {
		hc_error_tok (ps->cc, t,
			"inline hints apply to the enclosing function declaration, not an asm block");
	}
	if (t->hint_bits) reject_bits_hint (ps, t);
	if (t->hint_align) reject_align_hint (ps, t);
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

static int hint_alignment(HcType *ty, HcToken *hint) {
	return !hint? 0:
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
	n->as.ival = v;
	n->ty = ty_i64;
	return n;
}

static HcNode *new_fnum(double v, HcToken *tok) {
	HcNode *n = new_node (ND_FNUM, tok);
	n->as.fval = v;
	n->ty = ty_f64;
	return n;
}

static HcNode *new_var_node(HcObj *var, HcToken *tok) {
	HcNode *n = new_node (ND_VAR, tok);
	n->as.var = var;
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
	return n && n->kind == ND_NUM && n->as.ival == 0;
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

/* Integer arithmetic widens to 64 bits. Arrays decay to pointers. */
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
	if (n->ty->kind == HC_FLOAT) {
		return new_binary (ps, ND_NE, n, new_fnum (0.0, n->tok), n->tok);
	}
	return n;
}

static HcNode *to_f64(HcNode *n) {
	return new_cast (n, ty_f64);
}

static HcNode *to_int(HcNode *n) {
	if (n->ty->kind == HC_FLOAT) {
		return new_cast (n, ty_i64);
	}
	return n;
}

/* Numeric conversions at storage and call boundaries. Postfix casts have
 * their own bit-preserving rule for the 64-bit variadic slots. */
static HcNode *convert_float(HcNode *n, HcType *dst) {
	if (dst->kind == HC_FLOAT) return new_cast (n, dst);
	if (dst->kind == HC_PTR) return to_int (n);
	if (n->ty->kind == HC_FLOAT && dst->kind == HC_INT) {
		return new_cast (n, dst->is_unsigned && dst->size == 8? ty_u64: ty_i64);
	}
	return n;
}

static HcType *float_operands(HcNode **lhs, HcNode **rhs) {
	HcType *ty = (*lhs)->ty == ty_f64 || (*rhs)->ty == ty_f64? ty_f64: ty_f32;
	*lhs = new_cast (*lhs, ty);
	*rhs = new_cast (*rhs, ty);
	return ty;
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
					/* AUDIT[RED] HOLYC-05 (verified): swaps 1-ptr to ptr-1; accepts ptr+ptr as I64 */
				if (is_ptrish (rhs->ty)) { /* int + ptr */
					HcNode *t = lhs; lhs = rhs; rhs = t;
				}
				rhs = to_int (rhs);
				n->ty = lhs->ty;
			}
			break;
		}
		/* FALLTHRU */
	case ND_MUL:
	case ND_DIV:
		if (lhs->ty->kind == HC_FLOAT || rhs->ty->kind == HC_FLOAT) {
			n->ty = float_operands (&lhs, &rhs);
		} else {
			n->ty = (lhs->ty->is_unsigned || rhs->ty->is_unsigned)? ty_u64: ty_i64;
		}
		break;
	case ND_MOD:
	case ND_AND:
	case ND_OR:
	case ND_XOR:
		lhs = to_int (lhs);
		rhs = to_int (rhs);
		n->ty = (lhs->ty->is_unsigned || rhs->ty->is_unsigned)? ty_u64: ty_i64;
		break;
	case ND_SHL:
	case ND_SHR:
		lhs = to_int (lhs);
		rhs = to_int (rhs);
		n->ty = lhs->ty->is_unsigned? ty_u64: ty_i64;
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
		if (lhs->ty->kind == HC_FLOAT || rhs->ty->kind == HC_FLOAT) {
			float_operands (&lhs, &rhs);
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
		lhs->as.var->address_taken = true;
	}
	switch (kind) {
	case ND_NEG:
		n->ty = lhs->ty->kind == HC_FLOAT? lhs->ty: ty_i64;
		break;
	case ND_NOT:
		n->lhs = to_bool (ps, rvalize (lhs));
		n->ty = ty_i64;
		break;
	case ND_BITNOT:
		n->lhs = to_int (rvalize (lhs));
		n->ty = n->lhs->ty->is_unsigned? ty_u64: ty_i64;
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
		return true;
	case HC_FLOAT:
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
		HcObj *pa = a->params, *pb = b->params;
		for (int i = 0; i < a->nparams; i++, pa = pa->next, pb = pb->next) {
			if (!same_type (pa->ty, pb->ty)) return false;
		}
		return true;
	}
	return false;
}

static bool is_fnptr(HcType *t) {
	return t && t->kind == HC_PTR && t->base && t->base->kind == HC_FUNC;
}

/* Function pointers only convert to function pointers of the same signature
 * and never implicitly to or from data pointers.
 * Integer constants such as NULL are still accepted. */
static void require_fnptr_compat(Parser *ps, HcType *dst, HcNode *v, HcToken *tok) {
	bool from_fn = is_fnptr (v->ty), to_fn = is_fnptr (dst);
	if (!from_fn && !to_fn) return;
	if (from_fn && to_fn) {
		if (!same_type (dst->base, v->ty->base)) {
			hc_error_tok (ps->cc, tok, "incompatible function-pointer signature");
		}
	} else if (dst->kind == HC_PTR && v->ty->kind == HC_PTR) {
		hc_error_tok (ps->cc, tok, "implicit conversion between function and data pointer");
	}
}

/* AUDIT[RED] HOLYC-06 (source): missing HC_CLASS/HC_VOID type checks in assign & binary ops */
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
	HcNode *n = new_node (ND_ASSIGN, tok);
	n->lhs = lhs;
	n->rhs = convert_float (rhs, lhs->ty);
	n->ty = value_type (ps->cc, lhs->ty);
	return n;
}

/* ------------------------------------------------------------ type names */

HcType *hc_builtin_type(const char *s) {
	if (*s == 'F') {
		if (!strcmp (s + 1, "32")) return ty_f32;
		if (!strcmp (s + 1, "64")) return ty_f64;
		return NULL;
	}
	bool u = *s == 'U';
	if (!u && *s != 'I') return NULL;
	if (!strcmp (s + 1, "64")) return u? ty_u64: ty_i64;
	if (!strcmp (s + 1, "32")) return u? ty_u32: ty_i32;
	if (!strcmp (s + 1, "16")) return u? ty_u16: ty_i16;
	if (!strcmp (s + 1, "8")) return u? ty_u8: ty_i8;
	if (u && !strcmp (s + 1, "0")) return ty_u0;
	return NULL;
}

/* A declared function's name followed by '*' names a pointer to that
 * function's type: `Bool Handler(I64 x); Handler *cb = &Fn;` is HolyC's
 * spelling of a function-pointer typedef. */
static HcType *find_func_type(Parser *ps, HcToken *t) {
	if (!t->next || t->next->kind != TK_PUNCT ||
			strcmp (t->next->str, "*") || find_var (ps, t->str)) {
		return NULL;
	}
	HcObj *fn = lookup (ps->funcs, t->str);
	if (fn && !fn->ty->base) {
		hc_error_tok (ps->cc, t, "auto return type of %s is not yet known", fn->name);
	}
	return fn? fn->ty: NULL;
}

/* builtin, class, or function-name type at token t; NULL if none */
static HcType *type_at(Parser *ps, HcToken *t) {
	if (t->kind == TK_TYPE) return hc_builtin_type (t->str);
	if (t->kind != TK_ID) return NULL;
	HcType *ty = find_class (ps, t->str);
	return ty? ty: find_func_type (ps, t);
}

static bool is_type_start(Parser *ps, HcToken *t) {
	return t->kind == TK_TYPE || type_at (ps, t) != NULL;
}

static HcType *expect_type(Parser *ps, const char *what) {
	HcToken *t = ps->tk;
	HcType *ty = type_at (ps, t);
	if (ty) return ty;
	if (t->kind == TK_ID && hc_extension_word (t->str) == TK_TYPE) {
		hc_require_extension (ps->cc, t, t->str);
	}
	hc_error_tok (ps->cc, t, "expected %s type", what);
}

static HcType *pointer_suffix(Parser *ps, HcType *ty) {
	while (ty && eat (ps, "*")) ty = ptr_to (ps->cc, ty);
	return ty;
}

static bool is_auto(Parser *ps) {
	return ps->tk->kind == TK_KEYWORD && is_kw (ps, "auto");
}

/* A non-null expression (e.g. &local) does not impose a non-null
 * contract on a mutable auto variable or an inferred return type. */
static HcType *inferred_type(Parser *ps, HcNode *value) {
	HcType *ty = value->ty;
	if (ty->kind == HC_VOID) {
		hc_error_tok (ps->cc, value->tok, "cannot infer auto from a U0 expression");
	}
	return ty->nonnull? ptr_to (ps->cc, ty->base): ty;
}

static int64_t eval_const(Parser *ps, HcNode *n);
static HcNode *expr(Parser *ps);
static HcNode *comma_expr(Parser *ps);

/* The leftmost dimension is the outermost array. Only this bound may be
 * omitted, and only for a parameter or an initialized object. */
static HcType *array_suffix(Parser *ps, HcType *base, bool *infer) {
	int64_t lengths[64];
	int count = 0;
	while (eat (ps, "[")) {
		if (count == 64) hc_error_tok (ps->cc, ps->tk, "too many array dimensions");
		if (is_punct (ps, "]")) {
			if (count || !infer) hc_error_tok (ps->cc, ps->tk, "expected array bound");
			*infer = true;
			lengths[count++] = 0;
		} else {
			lengths[count++] = eval_const (ps, comma_expr (ps));
		}
		expect (ps, "]");
	}
	while (count) base = array_of (ps->cc, base, lengths[--count]);
	return base;
}

static HcType *parameter_type(Parser *ps, HcType *ty) {
	if (!is_punct (ps, "[")) {
		if (ty->kind == HC_CLASS) hc_require_extension (ps->cc, ps->tk, "class parameter by value");
		return ty;
	}
	bool omitted = false;
	return ptr_to (ps->cc, array_suffix (ps, ty, &omitted)->base);
}

static void parse_params(Parser *ps, HcType *sig, HcObj *fn);

/* Class values are returned through a hidden first parameter: the caller
 * passes the address of a temporary and the callee copies into it. */
static bool returns_class(HcType *fnty) {
	return fnty && fnty->base && fnty->base->kind == HC_CLASS;
}

static HcType *parse_funcptr_declarator(Parser *ps, HcType *ret, char **name,
		bool require_name, const char *what) {
	expect (ps, "(");
	expect (ps, "*");
	*name = require_name || ps->tk->kind == TK_ID? take_name (ps, what, true): NULL;
	expect (ps, ")");
	HcType *fnty = new_type (ps->cc, HC_FUNC, 8, 8);
	fnty->base = ret;
	parse_params (ps, fnty, NULL);
	return ptr_to (ps->cc, fnty);
}

/* --------------------------------------------------------- const eval */

static int64_t eval_const(Parser *ps, HcNode *n) {
	switch (n->kind) {
	case ND_NUM: return n->as.ival;
	case ND_FNUM: return (int64_t)n->as.fval;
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
		if (n->lhs->ty->is_unsigned) {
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

static HcNode *unary(Parser *ps);
static HcNode *stmt(Parser *ps);
static HcNode *block_stmt(Parser *ps);

static HcNode *new_str_node(Parser *ps, const char *data, int len, HcToken *tok) {
	HcNode *n = new_node (ND_STR, tok);
	n->as.str.data = data;
	n->as.str.len = len;
	n->ty = nonnull_ptr_to (ps->cc, ty_u8);
	return n;
}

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
	case HC_FLOAT: return ty == ty_f32? "F32": "F64";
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

/* Unlike lastclass, typeof keeps the pointer depth and array extent.
 * holyc-lang spells array extents in bytes. */
static const char *type_string(Parser *ps, HcType *ty) {
	int stars = 0;
	while (ty->kind == HC_PTR) {
		stars++;
		ty = ty->base;
	}
	const char *name;
	if (ty->kind == HC_ARRAY) {
		name = hc_xasprintf (ps->cc, "%s[%d]", type_string (ps, ty->base), ty->size);
	} else if (ty->kind == HC_FUNC) {
		name = hc_xasprintf (ps->cc, "<fn> %s", type_string (ps, ty->base));
	} else {
		name = holyc_type_name (ty);
	}
	if (!stars) return name;
	size_t len = strlen (name);
	char *s = hc_xmalloc (ps->cc, len + stars + 2);
	memcpy (s, name, len);
	s[len] = ' ';
	memset (s + len + 1, '*', stars);
	s[len + stars + 1] = 0;
	return s;
}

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

/* Like class results, class arguments use caller-owned storage. Copy while
 * evaluating the argument so subsequent arguments cannot change its value. */
static HcNode *call_argument(Parser *ps, HcType *ty, HcNode *arg, HcToken *tok) {
	require_nonnull (ps, ty, arg, tok, "parameter");
	require_fnptr_compat (ps, ty, arg, tok);
	if (ty->kind == HC_CLASS) {
		if (!ty->size || arg->ty != ty) {
			hc_error_tok (ps->cc, tok, "expected a value of class %s", ty->name);
		}
		HcNode *tmp = new_var_node (new_temp (ps, ty), tok);
		return new_assign (ps, tmp, arg, tok);
	}
	return convert_float (arg, ty);
}

static HcNode *default_arg(Parser *ps, HcObj *fn, HcObj *param, int i,
		HcType *prev, HcNode *hole, HcToken *tok) {
	HcNode *value = param->default_arg;
	if (!value) {
		hc_error_tok (ps->cc, tok, "missing argument %d in call to %s() and no default", i + 1, fn->name);
	}
	if (value == nd_lastclass) {
		if (!prev) {
			hc_error_tok (ps->cc, tok, "lastclass argument %d in call to %s() has no previous argument", i + 1, fn->name);
		}
		const char *name = holyc_type_name (prev);
		return new_str_node (ps, name, strlen (name), tok);
	}
	/* A trailing default can stay shared. Otherwise give the call its
	 * own next link, reusing an explicit hole from f(,x) when possible. */
	if (!hole && i + 1 == fn->ty->nparams) return value;
	HcNode *next = hole? hole->next: NULL;
	if (!hole) hole = hc_xmalloc (ps->cc, sizeof(*hole));
	*hole = *value;
	hole->next = next;
	return hole;
}

/* Direct and typed indirect calls use the same signature. Raw addresses
 * are callable too, without parameter conversions or a known return type. */
static HcNode *make_call(Parser *ps, HcObj *fn, HcNode *callee, HcNode *args, HcToken *tok) {
	HcType *sig = fn? fn->ty: is_fnptr (callee->ty)? callee->ty->base: NULL;
	if (fn && !sig->base)
		hc_error_tok (ps->cc, tok, "cannot call %s before its auto return type is known", fn->name);
	if (fn && ps->cur_fn == ps->prog->startup && !strcmp (fn->name, "Main")) ps->script = true;

	HcNode *call = new_node (ND_CALL, tok);
	call->as.call.func = fn;
	call->lhs = callee;
	call->ty = sig && sig->base? sig->base: ty_i64;
	if (returns_class (sig)) args = sret_args (ps, sig->base, args, tok);

	call->as.call.args = args;
	HcNode **link = &call->as.call.args;
	HcObj *param = sig? sig->params: NULL;
	HcType *prev = NULL;
	int fixed = sig? sig->nparams: 0;
	int i = 0;
	for (; *link || i < fixed; i++) {
		if (i >= 256) hc_error_tok (ps->cc, tok, "too many arguments");
		HcNode *a = *link;
		if (i >= fixed && sig && !sig->is_variadic) {
			if (fn) hc_error_tok (ps->cc, tok, "too many arguments to %s() (takes %d)", fn->name, fixed);
			hc_error_tok (ps->cc, tok, "too many arguments to function pointer (takes %d)", fixed);
		}
		if (!a || a->kind == ND_NOP) {
			if (!a && !fn)
				hc_error_tok (ps->cc, tok, "too few arguments to function pointer (takes %d)", fixed);
			if (!fn) hc_error_tok (ps->cc, tok, "default arguments require a direct call");
			if (i >= fixed) hc_error_tok (ps->cc, tok, "empty variadic argument");
			a = default_arg (ps, fn, param, i, prev, a, tok);
		}
		a = rvalize (a);
		if (i < fixed) {
			prev = a->ty; /* lastclass sees the type before conversion. */
			a = call_argument (ps, param->ty, a, tok);
			param = param->next;
		} else if (sig && a->ty == ty_f32) {
			a = to_f64 (a);
		}
		/* Only splice when filling a default or wrapping a conversion.
		 * A wrapped operand must no longer point to its former siblings. */
		if (a != *link) {
			if (*link) {
				a->next = (*link)->next;
				(*link)->next = NULL;
			}
			*link = a;
		}
		link = &a->next;
	}
	call->as.call.nfixed = sig? fixed: i;
	call->as.call.argc = i;
	return returns_class (sig)? sret_result (ps, call, sig->base): call;
}

static HcNode *call_named(Parser *ps, const char *name, HcNode *args, HcToken *tok) {
	HcObj *fn = lookup (ps->funcs, name);
	if (!fn) hc_error_tok (ps->cc, tok, "runtime function '%s' is not declared (missing prelude?)", name);
	return make_call (ps, fn, NULL, args, tok);
}

static HcNode *parse_args(Parser *ps) {
	if (eat (ps, ")")) return NULL;
	HcNode *args = NULL, **tail = &args;
	do {
		*tail = is_punct (ps, ",") || is_punct (ps, ")")? new_node (ND_NOP, ps->tk): expr (ps);
		tail = &(*tail)->next;
	} while (eat (ps, ","));
	expect (ps, ")");
	return args;
}

static HcNode *primary(Parser *ps) {
	HcToken *t = ps->tk;
	if (eat (ps, "(")) {
		HcNode *n = comma_expr (ps);
		expect (ps, ")");
		return n;
	}
	if (t->kind == TK_NUM || t->kind == TK_CHR) {
		ps->tk = t->next;
		return new_num (t->ival, t);
	}
	if (t->kind == TK_FNUM) {
		ps->tk = ps->tk->next;
		return new_fnum (t->fval, t);
	}
	if (t->kind == TK_STR) {
		if (t->next->kind != TK_STR && t->str[t->len] == 0) {
			ps->tk = t->next;
			return new_str_node (ps, t->str, t->len, t);
		}
		/* Concatenate adjacent strings or terminate a slice edited by #exe. */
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
	if (t->kind == TK_KEYWORD &&
	    (is_kw (ps, "sizeof") || is_kw (ps, "alignof") || is_kw (ps, "typeof"))) {
		ps->tk = ps->tk->next;
		bool paren = eat (ps, "(");
		HcType *ty = paren? type_at (ps, ps->tk): NULL;
		if (ty) {
			ps->tk = ps->tk->next;
			ty = array_suffix (ps, pointer_suffix (ps, ty), NULL);
		} else {
			/* No runtime storage is needed for temporaries in an unevaluated operand. */
			HcObj *locals = ps->fn_locals;
			bool script = ps->script;
			HcNode *e = paren? comma_expr (ps): unary (ps);
			ps->fn_locals = locals;
			ps->script = script;
			ty = e->ty;
			if (e->kind == ND_STR) ty = array_of (ps->cc, ty_u8, e->as.str.len + 1);
			if (e->kind == ND_NUM && e->tok->kind == TK_CHR && e->tok->len == 1) ty = ty_u8;
		}
		if (paren) expect (ps, ")");
		if (!strcmp (t->str, "typeof")) {
			const char *name = type_string (ps, ty);
			return new_str_node (ps, name, strlen (name), t);
		}
		return new_num (!strcmp (t->str, "alignof")? ty->align: ty->size, t);
	}
	if (is_kw (ps, "offset")) {
		ps->tk = ps->tk->next;
		expect (ps, "(");
		HcType *cls = type_at (ps, ps->tk);
		if (cls) {
			ps->tk = ps->tk->next;
			cls = pointer_suffix (ps, cls);
		}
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
		HcObj *fn = lookup (ps->funcs, "__hc_rip");
		if (!fn) {
			hc_error_tok (ps->cc, t, "'$$' needs the runtime prelude");
		}
		return make_call (ps, fn, NULL, NULL, t);
	}
	if (t->kind == TK_ID) {
		HcObj *var = find_var (ps, t->str);
		if (var) {
			ps->tk = ps->tk->next;
			return new_var_node (var, t);
		}
		HcObj *fn = lookup (ps->funcs, t->str);
		if (fn) {
			ps->tk = ps->tk->next;
			HcNode *args = eat (ps, "(")? parse_args (ps): NULL;
			return make_call (ps, fn, NULL, args, t);
		}
		if (hc_extension_word (t->str) != TK_ID) hc_require_extension (ps->cc, t, t->str);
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
	addr->ty = tmp->ty;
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
static HcNode *subint_access(Parser *ps, HcNode *base, HcToken *t, HcToken *member) {
	HcType *view = subint_view_type (member->str);
	if (!view) {
		hc_error_tok (ps->cc, member, "no member '%s' in an integer", member->str);
	}
	if (view->size >= base->ty->size) {
		hc_error_tok (ps->cc, member, "sub-int view '%s' needs a wider int than %s",
			member->str, base->ty->size == 1? "a byte":
			base->ty->size == 2? "U16": "U32");
	}
	if (!is_lvalue (base)) {
		hc_error_tok (ps->cc, t, "sub-int access needs an addressable value");
	}
	/* narrow params live sign-extended in a full 64-bit slot; a store
	 * through a view would leave the slot badly extended */
	if (base->kind == ND_VAR && base->as.var->is_param && base->ty->size < 8) {
		hc_error_tok (ps->cc, t, "sub-int access on a narrow parameter; copy it to a local");
	}
	HcType *arr = array_of (ps->cc, view, base->ty->size / view->size);
	HcNode *a = new_unary (ps, ND_ADDR, base, t);
	a->ty = ptr_to (ps->cc, base->ty);
	HcNode *d = new_unary (ps, ND_DEREF,
		new_cast (a, ptr_to (ps->cc, arr)), t);
	d->ty = arr;
	return d;
}

static HcNode *index_node(Parser *ps, HcNode *base, HcNode *idx, HcToken *t) {
	HcNode *sum = new_binary (ps, ND_ADD, base, idx, t);
	if (sum->ty->kind != HC_PTR || !sum->ty->base) {
		hc_error_tok (ps->cc, t, "subscript on a non-pointer");
	}
	HcNode *d = new_unary (ps, ND_DEREF, sum, t);
	d->ty = sum->ty->base;
	return d;
}

static HcNode *member_node(HcNode *base, HcMember *m, HcToken *t) {
	HcNode *n = new_node (ND_MEMBER, t);
	n->lhs = base;
	n->as.member = m;
	n->ty = m->ty;
	return n;
}

static HcNode *postfix(Parser *ps) {
	HcNode *n = primary (ps);
	while (ps->tk->kind == TK_PUNCT) {
		HcToken *t = ps->tk;
		if (eat (ps, "(")) {
			/* postfix cast or indirect call */
			HcType *ty = type_at (ps, ps->tk);
			if (ty) {
				ps->tk = ps->tk->next;
				ty = pointer_suffix (ps, ty);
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
				if (n->kind == ND_CAST && ty != ty_f32 && n->lhs->ty != ty_f32 &&
				    (ty == ty_f64) != (n->lhs->ty == ty_f64)) {
					n->as.bit_cast = true;
				}
				continue;
			}
			HcNode *args = parse_args (ps);
			n = make_call (ps, NULL, rvalize (n), args, t);
			continue;
		}
		if (eat (ps, "[")) {
			HcNode *idx = comma_expr (ps);
			expect (ps, "]");
			n = index_node (ps, n, idx, t);
			continue;
		}
		if (is_punct (ps, ".") || is_punct (ps, "->")) {
			bool arrow = is_punct (ps, "->");
			ps->tk = ps->tk->next;
			HcToken *mt = ps->tk;
			char *member_name = take_name (ps, "member name", true);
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
				n = subint_access (ps, base, t, mt);
				continue;
			}
			if (base->ty->kind != HC_CLASS) {
				hc_error_tok (ps->cc, t, "member access on a non-class value");
			}
			HcMember *m = find_member (base->ty, member_name);
			if (!m) {
				hc_error_tok (ps->cc, mt, "no member '%s' in class %s", member_name,
					base->ty->name? base->ty->name: "?");
			}
			n = member_node (base, m, t);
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
	if (t->kind != TK_PUNCT) return postfix (ps);
	if (eat (ps, "+")) {
		return unary (ps);
	}
	if (eat (ps, "-")) {
		HcNode *n = rvalize (unary (ps));
		if (n->kind == ND_NUM) {
			n->as.ival = -n->as.ival;
			return n;
		}
		if (n->kind == ND_FNUM) {
			n->as.fval = -n->as.fval;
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
			HcObj *fn = lookup (ps->funcs, ps->tk->str);
			if (fn) {
				if (!fn->ty->base) {
					hc_error_tok (ps->cc, t, "auto return type of %s is not yet known", fn->name);
				}
				HcNode *n = new_node (ND_FUNCNAME, t);
				fn->address_taken = true;
				n->as.func = fn;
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

static HcNode *binary_expr(Parser *ps, int min_prec);

/* a < b < c becomes (a < (tmp = b)) && (tmp < c). Only intermediate
 * operands need storage, and the rest of the chain short-circuits. */
static HcNode *comparison(Parser *ps, HcNode *lhs, const HcOperator *op) {
	HcNode *chain = NULL;
	for (;;) {
		HcToken *t = ps->tk;
		ps->tk = t->next;
		HcNode *rhs = rvalize (binary_expr (ps, PREC_REL + 1));
		const HcOperator *next = hc_operator (ps->tk);
		HcObj *tmp = NULL;
		if (next->prec == PREC_REL) {
			tmp = new_temp (ps, value_type (ps->cc, rhs->ty));
			rhs = new_assign (ps, new_var_node (tmp, t), rhs, t);
		}
		HcNode *cmp = op->text[0] == '>'? new_binary (ps, op->kind, rhs, lhs, t)
		                                  : new_binary (ps, op->kind, lhs, rhs, t);
		chain = chain? new_binary (ps, ND_LOGAND, chain, cmp, t): cmp;
		if (!tmp) return chain;
		lhs = new_var_node (tmp, t);
		op = next;
	}
}

/* Assignment is right-associative. A compound assignment computes a
 * complex destination's address exactly once. */
static HcNode *assignment(Parser *ps, HcNode *lhs, const HcOperator *op) {
	HcToken *t = ps->tk;
	ps->tk = t->next;
	if (op->kind == ND_ASSIGN) return new_assign (ps, lhs, expr (ps), t);
	if (!is_lvalue (lhs)) hc_error_tok (ps->cc, t, "not an assignable expression");
	HcNode *rhs = expr (ps);
	HcNode *place, *setup = lval_addr_temp (ps, lhs, &place, t);
	HcNode *res = new_assign (ps, place, new_binary (ps, op->kind, place, rhs, t), t);
	return setup? new_binary (ps, ND_COMMA, setup, res, t): res;
}

static HcNode *binary_expr(Parser *ps, int min_prec) {
	HcNode *lhs = unary (ps);
	for (;;) {
		HcToken *t = ps->tk;
		const HcOperator *op = hc_operator (t);
		if (op->prec < min_prec) return lhs;
		if (op->prec == PREC_ASSIGN) return assignment (ps, lhs, op);
		if (op->prec == PREC_REL) {
			lhs = comparison (ps, lhs, op);
		} else {
			ps->tk = t->next;
			HcNode *rhs = binary_expr (ps, op->prec + 1);
			lhs = new_binary (ps, op->kind, lhs, rhs, t);
		}
	}
}

static HcNode *expr(Parser *ps) {
	return binary_expr (ps, PREC_ASSIGN);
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

static HcNode *new_block(HcNode *body, HcToken *t) {
	HcNode *n = new_node (ND_BLOCK, t);
	n->as.body = body;
	return n;
}

static HcNode *new_expr_stmt(HcNode *e, HcToken *t) {
	HcNode *n = new_node (ND_EXPR_STMT, t);
	n->lhs = e;
	return n;
}

static HcNode *new_goto(HcLabel *label, HcToken *t) {
	HcNode *n = new_node (ND_GOTO, t);
	n->as.label = label;
	return n;
}

static HcNode *new_labelstmt(HcLabel *label, HcToken *t) {
	HcNode *n = new_node (ND_LABEL, t);
	n->as.label = label;
	return n;
}

static HcLabel *label_use(Parser *ps, char *name, HcToken *t, bool define) {
	for (LabelRef *l = ps->fn_labels; l; l = l->next) {
		if (!strcmp (l->name, name)) {
			if (define) {
				if (l->defined) hc_error_tok (ps->cc, t, "duplicate label %s", name);
				l->defined = true;
			}
			return &l->label;
		}
	}
	LabelRef *l = hc_xcalloc (ps->cc, 1, sizeof(LabelRef));
	l->name = name;
	l->tok = t;
	l->defined = define;
	l->next = ps->fn_labels;
	l->label.id = UINT32_MAX;
	ps->fn_labels = l;
	return &l->label;
}

/* implicit Print/PutChars statements */
static HcNode *print_stmt(Parser *ps) {
	HcToken *t = ps->tk;
	if (t->kind == TK_CHR) {
		ps->tk = t->next;
		HcNode *arg = t->len? new_num (t->ival, t): expr (ps);
		expect (ps, ";");
		return new_expr_stmt (call_named (ps, "PutChars", arg, t), t);
	}
	HcNode *fmt = primary (ps);
	/* An empty literal can introduce a variable format string. */
	if (!fmt->as.str.len && !is_punct (ps, ";") && !is_punct (ps, ",")) fmt = expr (ps);
	HcNode *tail = fmt;
	while (eat (ps, ",")) tail = tail->next = expr (ps);
	expect (ps, ";");
	return new_expr_stmt (call_named (ps, "Print", fmt, t), t);
}

/* Emit the same sequence of typed stores for local and global initializers.
 * Storage starts zeroed, so omitted elements need no individual stores. */
static HcNode *initializer(Parser *ps, HcNode *dst, bool infer, HcNode *tail);

static HcNode *init_fields(Parser *ps, HcNode *dst, HcType *cls, HcNode *tail) {
	if (cls->parent) tail = init_fields (ps, dst, cls->parent, tail);
	for (HcMember *m = cls->members; m && !is_punct (ps, "}"); m = m->next) {
		tail = initializer (ps, member_node (dst, m, ps->tk), false, tail);
		if (!eat (ps, ",") || cls->is_union) break;
	}
	return tail;
}

static HcNode *initializer(Parser *ps, HcNode *dst, bool infer, HcNode *tail) {
	HcToken *t = ps->tk;
	HcType *ty = dst->ty;
	if (eat (ps, "{")) {
		if (ty->kind == HC_ARRAY) {
			int count = 0;
			while (!is_punct (ps, "}")) {
				if (!infer && count >= ty->array_len) {
					hc_error_tok (ps->cc, ps->tk, "too many array initializers");
				}
				HcNode *elem = index_node (ps, dst, new_num (count++, t), t);
				tail = initializer (ps, elem, false, tail);
				if (!eat (ps, ",")) break;
			}
			if (infer) array_bound (ps->cc, ty, count);
		} else if (ty->kind == HC_CLASS) {
			tail = init_fields (ps, dst, ty, tail);
			if (!is_punct (ps, "}")) hc_error_tok (ps->cc, ps->tk, "too many class initializers");
		} else {
			hc_error_tok (ps->cc, t, "brace initializer needs an array or class");
		}
		expect (ps, "}");
		return tail;
	}
	HcNode *rhs = expr (ps);
	if (ty->kind == HC_ARRAY) {
		if (rhs->kind != ND_STR || !is_integer (ty->base) || ty->base->size != 1) {
			hc_error_tok (ps->cc, t, "expected a brace initializer or byte array string");
		}
		if (infer) array_bound (ps->cc, ty, rhs->as.str.len + 1);
		if (rhs->as.str.len >= ty->size) hc_error_tok (ps->cc, t, "string does not fit in array");
		HcNode *args = rvalize (dst);
		args->next = rhs;
		rhs->next = new_num (rhs->as.str.len + 1, t);
		tail->next = new_expr_stmt (call_named (ps, "MemCpy", args, t), t);
	} else {
		tail->next = new_expr_stmt (new_assign (ps, dst, rhs, t), t);
	}
	return tail->next;
}

static HcNode *auto_initializer(Parser *ps) {
	if (!eat (ps, "=") || is_punct (ps, "{")) {
		hc_error_tok (ps->cc, ps->tk, "auto requires an expression initializer");
	}
	return rvalize (expr (ps));
}

/* The base is NULL for auto. Infer each declarator independently, before
 * binding its name, so earlier names in a declaration remain visible. */
static HcNode *variable_decl(Parser *ps, DeclSpec *decl, HcType *base, HcType *ty, HcNode *tail) {
	DeclHints *h = &decl->hints;
	for (;;) {
		while (!decl->global && (is_kw (ps, "reg") || is_kw (ps, "noreg"))) {
			bool was_reg = is_kw (ps, "reg");
			ps->tk = ps->tk->next;
			if (was_reg && ps->tk->kind == TK_ID && ps->tk->next->kind == TK_ID) {
				ps->tk = ps->tk->next;
			}
		}
		HcToken *t = ps->tk;
		char *name = NULL;
		bool infer = false;
		HcNode *rhs = NULL;
		if (!ty) {
			name = take_name (ps, "variable name after auto", true);
			rhs = auto_initializer (ps);
			ty = inferred_type (ps, rhs);
		} else if (is_punct (ps, "(")) {
			ty = parse_funcptr_declarator (ps, ty, &name, true, "function pointer name");
			if (decl->is_extern) ty->base->is_holyc_variadic = false;
		} else {
			name = take_name (ps, "variable name", true);
			if (!decl->global && is_punct (ps, "(")) {
				hc_error_tok (ps->cc, t, "local functions are not allowed in HolyC; move '%s' to file scope", name);
			}
			ty = array_suffix (ps, ty, &infer);
		}
		ty = hinted_type (ps, hinted_nonnull_type (ps, ty, h->nonnull), h->bits);
		HcObj *var = decl->global? new_global (ps, name, ty): new_local (ps, name, ty);
		var->align = hint_alignment (ty, h->align);
		var->is_extern = decl->is_extern;
		var->is_public = decl->is_public;
		var->from_prelude = decl->global && t->file && !strcmp (t->file, "<prelude>");
		if (rhs) {
			tail->next = new_expr_stmt (new_assign (ps, new_var_node (var, t), rhs, t), t);
			tail = tail->next;
		} else if (eat (ps, "=")) {
			tail = initializer (ps, new_var_node (var, t), infer, tail);
		} else if (infer) {
			hc_error_tok (ps->cc, t, "array with omitted bound requires an initializer");
		}
		if (!eat (ps, ",")) break;
		ty = pointer_suffix (ps, base);
	}
	expect (ps, ";");
	return tail;
}

static HcNode *local_decl(Parser *ps, HcType *base) {
	HcToken *t = ps->tk;
	DeclSpec decl = {.hints = object_hints (ps)};
	ps->tk = t->next;
	HcNode head = {0};
	variable_decl (ps, &decl, base, pointer_suffix (ps, base), &head);
	HcNode *init = head.next;
	if (!init) return new_node (ND_NOP, t);
	if (!init->next) return init;
	return new_block (init, t);
}

/* ------------------------------------------------------------- switch */

static HcNode *case_test(Parser *ps, HcNode *value, int64_t lo, int64_t hi, HcToken *t) {
	if (lo == hi) return new_binary (ps, ND_EQ, value, new_num (lo, t), t);
	HcNode *ge = new_binary (ps, ND_LE, new_num (lo, t), value, t);
	HcNode *le = new_binary (ps, ND_LE, value, new_num (hi, t), t);
	return new_binary (ps, ND_LOGAND, ge, le, t);
}

static HcNode *set_selector(Parser *ps, HcNode *var, int index, HcToken *t) {
	return new_expr_stmt (new_assign (ps, var, new_num (index, t), t), t);
}

/* Build dispatch and body in parallel. Each start:/end: group runs a
 * shared preamble before branching to its selected case. */
static HcNode *switch_stmt(Parser *ps, HcToken *t) {
	bool brackets = eat (ps, "[");
	if (!brackets) expect (ps, "(");
	HcNode *cond = comma_expr (ps);
	expect (ps, brackets? "]": ")");
	expect (ps, "{");

	HcNode *value = new_var_node (new_temp (ps, ty_i64), t);
	HcNode *dispatch = new_expr_stmt (new_assign (ps, value, cond, t), t);
	HcNode *blk = new_block (dispatch, t);
	HcNode body = {0}, *tail = &body;
	HcLabel *save_break = ps->break_label;
	HcLabel *exit = new_label (ps), *fallback = exit;
	ps->break_label = exit;
	HcObj *scope = ps->bindings;
	int64_t next_case = 0;

	HcLabel *porch = NULL;
	HcNode *selector = NULL, **group_tests = NULL;
	int groups = 0, index = 0;
	while (!eat (ps, "}")) {
		HcToken *ct = ps->tk;
		if (eat (ps, "case")) {
			int64_t lo = is_punct (ps, ":")? next_case: eval_const (ps, expr (ps));
			int64_t hi = eat (ps, "...")? eval_const (ps, expr (ps)): lo;
			expect (ps, ":");
			next_case = (uint64_t)hi + 1;
			HcLabel *label = new_label (ps);
			HcNode *br = new_node (ND_IF, t);
			br->as.flow.cond = case_test (ps, value, lo, hi, t);
			dispatch = dispatch->next = br;
			if (porch) {
				HcNode *select = set_selector (ps, selector, index, t);
				select->next = new_goto (porch, t);
				br->as.flow.then = new_block (select, t);

				/* Insert one dispatch block between preamble and cases.
				 * Fallthrough sets -1 and continues to the first label. */
				if (!group_tests) {
					tail = tail->next = new_node (ND_BLOCK, ct);
					group_tests = &tail->as.body;
				}
				HcNode *test = new_node (ND_IF, t);
				test->as.flow.cond = new_binary (ps, ND_EQ, selector, new_num (index++, t), t);
				test->as.flow.then = new_goto (label, t);
				*group_tests = test;
				group_tests = &test->next;
			} else {
				br->as.flow.then = new_goto (label, t);
			}
			tail = tail->next = new_labelstmt (label, ct);
		/* AUDIT[ORANGE] HOLYC-15 (source): switch silently accepts duplicate default:/case */
		} else if (eat (ps, "default")) {
			expect (ps, ":");
			fallback = new_label (ps);
			tail = tail->next = new_labelstmt (fallback, ct);
		} else if (is_kw (ps, "start") && ct->next->kind == TK_PUNCT && !strcmp (ct->next->str, ":")) {
			ps->tk = ct->next->next;
			if (porch) hc_error_tok (ps->cc, ct, "nested start:/end: groups are not supported");
			if (++groups > 64) hc_error_tok (ps->cc, ct, "too many sub_switch groups");
			if (!selector) selector = new_var_node (new_temp (ps, ty_i64), ct);
			porch = new_label (ps);
			ps->break_label = new_label (ps);
			group_tests = NULL;
			index = 0;
			tail = tail->next = set_selector (ps, selector, -1, ct);
			tail = tail->next = new_labelstmt (porch, ct);
		} else if (is_kw (ps, "end") && ct->next->kind == TK_PUNCT && !strcmp (ct->next->str, ":")) {
			ps->tk = ct->next->next;
			if (!porch) hc_error_tok (ps->cc, ct, "end: without start:");
			tail = tail->next = new_labelstmt (ps->break_label, ct);
			porch = NULL;
			ps->break_label = exit;
		} else {
			tail = tail->next = stmt (ps);
		}
	}
	if (porch) hc_error_tok (ps->cc, t, "start: without end: in switch");
	leave_scope (ps, scope);
	ps->break_label = save_break;
	tail->next = new_labelstmt (exit, t);
	dispatch->next = new_goto (fallback, t);
	dispatch->next->next = body.next;
	return blk;
}

/* ------------------------------------------------------------- stmt */

/* Sequence the header clauses before testing the final expression. Read a
 * declaration back after storing it so narrowing (e.g. U8 x = 256) counts. */
static HcNode *if_condition(Parser *ps) {
	HcNode *cond = NULL;
	do {
		HcToken *t = ps->tk;
		HcNode *clause;
		HcType *ty = type_at (ps, t);
		if (ty || is_auto (ps)) {
			hc_require_extension (ps->cc, t, "declaration in if");
			ps->tk = t->next;
			ty = pointer_suffix (ps, ty);
			char *name = take_name (ps, "variable name", true);
			HcNode *rhs = NULL;
			if (!ty) {
				rhs = auto_initializer (ps);
				ty = inferred_type (ps, rhs);
			} else if (eat (ps, "=")) {
				rhs = expr (ps);
			}
			HcObj *var = new_local (ps, name, ty);
			clause = new_var_node (var, t);
			if (rhs) {
				HcNode *set = new_assign (ps, clause, rhs, t);
				clause = new_binary (ps, ND_COMMA, set, clause, t);
			}
		} else {
			clause = comma_expr (ps);
		}
		cond = cond? new_binary (ps, ND_COMMA, cond, clause, t): clause;
		if (is_punct (ps, ";")) hc_require_extension (ps->cc, ps->tk, "initializer in if");
	} while (eat (ps, ";"));
	return to_bool (ps, rvalize (cond));
}

/* switch changes the break target but leaves the enclosing loop intact. */
static HcNode *loop_body(Parser *ps, HcNode *loop, HcNode *binding) {
	HcToken *t = loop->tok;
	HcLabel *end = new_label (ps);
	HcLabel *saved_break = ps->break_label;
	HcNode *saved_loop = ps->loop;
	ps->break_label = end;
	ps->loop = loop;
	loop->as.flow.then = stmt (ps);
	ps->loop = saved_loop;
	ps->break_label = saved_break;
	if (binding) {
		binding->next = loop->as.flow.then;
		loop->as.flow.then = new_block (binding, t);
	}
	loop->next = new_labelstmt (end, t);
	return new_block (loop, t);
}

static bool range_header(Parser *ps) {
	HcToken *t = ps->tk->next;
	while (t->kind == TK_PUNCT && !strcmp (t->str, "*")) t = t->next;
	return t->kind == TK_ID && t->next->kind == TK_PUNCT && !strcmp (t->next->str, ":");
}

/* Capture the range expression once. The container's size and entries
 * are read on each iteration, since the body may change either field. */
static HcNode *range_binding(Parser *ps, HcNode *loop, HcType *base_type) {
	HcToken *t = ps->tk;
	ps->tk = t->next;
	HcType *ty = pointer_suffix (ps, base_type);
	char *name = take_name (ps, "range variable name", true);
	expect (ps, ":");
	HcNode *range = expr (ps);
	HcType *source = range->ty;
	if (source->kind == HC_CLASS && is_lvalue (range)) {
		range = new_unary (ps, ND_ADDR, range, t);
		range->ty = ptr_to (ps->cc, source);
	} else if (source->kind == HC_ARRAY) {
		range = rvalize (range);
	} else if (source->kind != HC_PTR || source->base->kind != HC_CLASS) {
		hc_error_tok (ps->cc, t, "range requires an array or a class with size and entries");
	}
	HcNode *base = new_var_node (new_temp (ps, range->ty), t);
	HcNode *idx = new_var_node (new_temp (ps, ty_i64), t);
	HcNode *entries, *size;
	if (source->kind == HC_ARRAY) {
		entries = base;
		size = new_num (source->array_len, t);
	} else {
		HcType *cls = base->ty->base;
		HcMember *len = find_member (cls, "size");
		HcMember *data = find_member (cls, "entries");
		if (!len || !is_integer (len->ty) || !data || !is_ptrish (data->ty)) {
			hc_error_tok (ps->cc, t, "range requires integer size and array or pointer entries");
		}
		HcNode *obj = new_unary (ps, ND_DEREF, base, t);
		obj->ty = cls;
		size = member_node (obj, len, t);
		entries = member_node (obj, data, t);
	}
	HcNode *elem = index_node (ps, entries, idx, t);
	if (!elem->ty->size) hc_error_tok (ps->cc, t, "range element has incomplete type");
	if (!ty) ty = inferred_type (ps, rvalize (elem));
	HcObj *var = new_local (ps, name, ty);
	HcNode *capture = new_assign (ps, base, range, t);
	HcNode *reset = new_assign (ps, idx, new_num (0, t), t);
	loop->as.flow.init = new_expr_stmt (new_binary (ps, ND_COMMA, capture, reset, t), t);
	loop->as.flow.cond = new_binary (ps, ND_LT, idx, size, t);
	loop->as.flow.inc = new_expr_stmt (incdec (ps, idx, 1, false, t), t);
	return new_expr_stmt (new_assign (ps, new_var_node (var, t), elem, t), t);
}

static HcNode *return_stmt(Parser *ps, HcToken *t) {
	HcNode *ret = new_node (ND_RETURN, t);
	HcType *sig = ps->cur_fn->ty;
	if (eat (ps, ";")) {
		if (!sig->base) sig->base = ty_u0;
		return ret;
	}
	HcNode *e = rvalize (comma_expr (ps));
	expect (ps, ";");
	if (!sig->base) {
		/* A class result needs a hidden parameter before parsing the body. */
		if (e->ty->kind == HC_CLASS)
			hc_error_tok (ps->cc, t, "specify the class return type explicitly");
		sig->base = e->ty == ty_u0? ty_u0: inferred_type (ps, e);
	}
	HcType *rt = sig->base;
	e = convert_float (e, rt);
	require_nonnull (ps, rt, e, t, "return value");
	require_fnptr_compat (ps, rt, e, t);
	if (rt->kind == HC_CLASS) {
		/* Copy into the caller's temporary and return its address. */
		if (e->ty != rt) hc_error_tok (ps->cc, t, "return value must be a %s", rt->name);
		HcNode *dst = new_var_node (sig->params, t);
		HcNode *src = new_unary (ps, ND_ADDR, e, t);
		src->ty = dst->ty;
		dst->next = src;
		src->next = new_num (rt->size, t);
		e = call_named (ps, "MemCpy", dst, t);
		ret->lhs = new_var_node (sig->params, t);
	} else if (rt->kind != HC_VOID) {
		ret->lhs = e;
		return ret;
	}
	/* Void returns still evaluate the expression for side effects. */
	HcNode *effect = new_expr_stmt (e, t);
	effect->next = ret;
	return new_block (effect, t);
}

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
	if (eat (ps, "if")) {
		expect (ps, "(");
		HcObj *scope = ps->bindings;
		HcNode *n = new_node (ND_IF, t);
		n->as.flow.cond = if_condition (ps);
		expect (ps, ")");
		n->as.flow.then = stmt (ps);
		if (eat (ps, "else")) n->as.flow.els = stmt (ps);
		leave_scope (ps, scope);
		return n;
	}
	if (eat (ps, "while")) {
		expect (ps, "(");
		HcNode *n = new_node (ND_WHILE, t);
		n->as.flow.cond = to_bool (ps, rvalize (comma_expr (ps)));
		expect (ps, ")");
		return loop_body (ps, n, NULL);
	}
	if (eat (ps, "do")) {
		HcNode *n = new_node (ND_DOWHILE, t);
		HcNode *blk = loop_body (ps, n, NULL);
		expect (ps, "while");
		expect (ps, "(");
		n->as.flow.cond = to_bool (ps, rvalize (comma_expr (ps)));
		expect (ps, ")");
		expect (ps, ";");
		return blk;
	}
	if (eat (ps, "for")) {
		expect (ps, "(");
		HcNode *n = new_node (ND_FOR, t);
		HcObj *scope = ps->bindings;
		HcNode *binding = NULL;
		HcType *base = type_at (ps, ps->tk);
		bool decl = base || is_auto (ps);
		if (decl && range_header (ps)) {
			hc_require_extension (ps->cc, ps->tk, "range loop");
			binding = range_binding (ps, n, base);
		} else {
			if (decl) {
				n->as.flow.init = local_decl (ps, base);
			} else if (!eat (ps, ";")) {
				n->as.flow.init = new_expr_stmt (comma_expr (ps), t);
				expect (ps, ";");
			}
			if (!is_punct (ps, ";")) n->as.flow.cond = to_bool (ps, rvalize (comma_expr (ps)));
			expect (ps, ";");
			if (!is_punct (ps, ")")) n->as.flow.inc = new_expr_stmt (comma_expr (ps), t);
		}
		expect (ps, ")");
		HcNode *blk = loop_body (ps, n, binding);
		leave_scope (ps, scope);
		return blk;
	}
	if (eat (ps, "switch")) return switch_stmt (ps, t);
	if (eat (ps, "return")) return return_stmt (ps, t);
	if (eat (ps, "break")) {
		expect (ps, ";");
		if (!ps->break_label) {
			hc_error_tok (ps->cc, t, "break outside of a loop or switch");
		}
		return new_goto (ps->break_label, t);
	}
	if (t->kind == TK_KEYWORD && eat (ps, "continue")) {
		expect (ps, ";");
		if (!ps->loop) hc_error_tok (ps->cc, t, "continue outside of a loop");
		if (!ps->loop->as.flow.label) ps->loop->as.flow.label = new_label (ps);
		return new_goto (ps->loop->as.flow.label, t);
	}
	if (eat (ps, "goto")) {
		char *name = take_name (ps, "label name after goto", true);
		expect (ps, ";");
		return new_goto (label_use (ps, name, t, false), t);
	}
	if (eat (ps, "try")) {
		HcNode *n = new_node (ND_TRY, t);
		n->as.flow.then = block_stmt (ps);
		if (!is_kw (ps, "catch")) {
			hc_error_tok (ps->cc, ps->tk, "expected 'catch' after try block");
		}
		ps->tk = ps->tk->next;
		n->as.flow.els = block_stmt (ps);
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
		n->as.asm_block = a;
		return n;
	}
	/* AUDIT[RED] HOLYC-10 (verified): lock { ... } silently dropped without locking or diagnostic */
	if (eat (ps, "lock")) {
		/* compile the block without lock semantics */
		return block_stmt (ps);
	}
	/* label? ident ':' (not '::') */
	if (t->kind == TK_ID && t->next && t->next->kind == TK_PUNCT &&
	    !strcmp (t->next->str, ":") && !is_type_start (ps, t)) {
		char *name = t->str;
		ps->tk = t->next->next;
		return new_labelstmt (label_use (ps, name, t, true), t);
	}
	HcType *base = type_at (ps, t);
	if (base || is_auto (ps)) return local_decl (ps, base);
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
	HcObj *scope = ps->bindings;
	HcNode head = {0};
	HcNode *cur = &head;
	while (!is_punct (ps, "}")) {
		if (ps->tk->kind == TK_EOF) {
			hc_error_tok (ps->cc, t, "unterminated block");
		}
		cur = cur->next = stmt (ps);
	}
	expect (ps, "}");
	leave_scope (ps, scope);
	return new_block (head.next, t);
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

static HcObj *new_param(Parser *ps, char *name, HcType *ty) {
	HcObj *p = new_obj (ps, name, ty);
	p->is_param = true;
	return p;
}

static HcObj *variadic_params(Parser *ps) {
	HcObj *argc = new_param (ps, "argc", ty_i64);
	argc->next = new_param (ps, "argv", ptr_to (ps->cc, ty_i64));
	return argc;
}

/* Function-pointer types (fn == NULL) share the declarator grammar and
 * signature, but do not bind names or supply defaults. */
static void parse_params(Parser *ps, HcType *sig, HcObj *fn) {
	expect (ps, "(");
	HcObj **tail = &sig->params;
	if (returns_class (sig)) {
		*tail = new_param (ps, "__sret", ptr_to (ps->cc, sig->base));
		tail = &(*tail)->next;
		sig->nparams++;
	}
	int first = sig->nparams;
	while (!is_punct (ps, ")")) {
		if (sig->nparams != first) expect (ps, ",");
		if (eat (ps, "...")) {
			sig->is_variadic = true;
			sig->is_holyc_variadic = !fn || !fn->is_extern;
			if (fn && !fn->is_extern) *tail = variadic_params (ps);
			if (!is_punct (ps, ")")) hc_error_tok (ps->cc, ps->tk, "'...' must be the last parameter");
			break;
		}
		HcType *ty = expect_type (ps, fn? "parameter": "function-pointer parameter");
		DeclHints h = object_hints (ps);
		reject_align_hint (ps, h.align);
		ps->tk = ps->tk->next;
		ty = pointer_suffix (ps, ty);
		if (ty == ty_u0 && sig->nparams == first && is_punct (ps, ")")) {
			hinted_type (ps, ty, h.bits);
			break;
		}
		char *name = NULL;
		const char *what = fn? "parameter name": "function-pointer parameter name";
		if (is_punct (ps, "(")) {
			ty = parse_funcptr_declarator (ps, ty, &name, false, "function-pointer parameter name");
		} else if (ps->tk->kind == TK_ID) {
			name = take_name (ps, what, true);
		} else {
			reject_reserved_name (ps, ps->tk, what, true);
		}
		ty = hinted_nonnull_type (ps, parameter_type (ps, ty), h.nonnull);
		if (!fn && ty->kind == HC_VOID)
			hc_error_tok (ps->cc, ps->tk, "U0 must be the only function-pointer parameter");
		if (fn && fn->is_extern && ty->kind == HC_CLASS)
			hc_error_tok (ps->cc, ps->tk, "extern class parameters must be passed by pointer");
		if (sig->nparams >= (fn? 249: 250))
			hc_error_tok (ps->cc, ps->tk, "too many %sparameters", fn? "": "function-pointer ");
		if (fn && !name) name = hc_xasprintf (ps->cc, "arg%d", sig->nparams);
		HcObj *param = new_param (ps, name, hinted_type (ps, ty, h.bits));
		if (fn && eat (ps, "=")) {
			param->default_arg = eat (ps, "lastclass")? nd_lastclass: convert_float (rvalize (expr (ps)), ty);
		}
		*tail = param;
		tail = &param->next;
		sig->nparams++;
	}
	expect (ps, ")");
}

static void add_func(Parser *ps, HcObj *fn) {
	unsigned i = name_bucket (fn->name);
	fn->hash_next = ps->funcs[i];
	ps->funcs[i] = fn;
	if (ps->funcs_tail) {
		ps->funcs_tail->next = fn;
	} else {
		ps->prog->funcs = fn;
	}
	ps->funcs_tail = fn;
}

/* AUDIT[RED] HOLYC-08 (source): class redefinition silently overwrites HcType layout in place */
static void parse_class(Parser *ps, bool is_union, int align_all) {
	ps->tk = ps->tk->next; /* class/union */
	char *name = take_name (ps, "class name", false);
	HcType *ty = find_class (ps, name);
	if (!ty) {
		ty = new_type (ps->cc, HC_CLASS, 0, 1);
		ty->name = name;
		ty->is_union = is_union;
		unsigned i = name_bucket (name);
		ClassEnt *c = hc_xmalloc (ps->cc, sizeof(*c));
		*c = (ClassEnt){ps->classes[i], ty};
		ps->classes[i] = c;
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
		for (HcType *p = parent; p; p = p->parent) {
			if (p == ty) hc_error_tok (ps->cc, ps->tk, "cyclic inheritance of %s", name);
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
		/* AUDIT[BLACK] HOLYC-02 (source): negative $$ = -N causes OOB stack/global write (SIGBUS) */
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
		HcType *base = expect_type (ps, "member");
		DeclHints h = object_hints (ps);
		aligned_layout |= h.align != NULL;
		ps->tk = ps->tk->next;
		for (;;) {
			HcType *mty = hinted_nonnull_type (ps, pointer_suffix (ps, base), h.nonnull);
			char *mname;
			if (is_punct (ps, "(")) {
				mname = NULL;
				mty = parse_funcptr_declarator (ps, mty, &mname, true,
					"function pointer member name");
			} else {
				mname = take_name (ps, "member name", true);
			}
			mty = array_suffix (ps, mty, NULL);
			if (mty->kind == HC_CLASS && mty->size == 0) {
				hc_error_tok (ps->cc, ps->tk, "member of incomplete class type");
			}
			HcMember *m = hc_xcalloc (ps->cc, 1, sizeof(HcMember));
			m->name = mname;
			m->ty = hinted_type (ps, mty, h.bits);
			int natural = mty->align? mty->align: 1;
			int policy = h.align? h.align->hint_align: align_all;
			int a = policy < 0? natural: policy;
			int pos = is_union? union_base: off;
			if (policy) {
				pos = align_up (pos, a);
				if (a > layout_align) {
					layout_align = a;
				}
			}
			m->offset = pos;
			if (!is_union || pos + mty->size > off) off = pos + mty->size;
			if (natural > align) align = natural;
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

static void parse_func(Parser *ps, DeclSpec *decl, HcType *ret, char *name) {
	HcToken *inline_tok = decl->hints.func;
	char *link_name = decl->link_name;
	HcObj *fn = lookup (ps->funcs, name);
	bool fresh = !fn;
	HcType *prior_ty = fresh? NULL: fn->ty;
	if (fresh) {
		fn = new_obj (ps, name, NULL);
	}
	if (!ret && !fresh) {
		hc_error_tok (ps->cc, ps->tk, "cannot redeclare %s with auto return type", name);
	}
	if (ret && ret->kind == HC_CLASS && decl->is_extern) {
		hc_error_tok (ps->cc, ps->tk,
			"extern function %s cannot return a class value; return a pointer", name);
	}
	HcType *fnty = new_type (ps->cc, HC_FUNC, 8, 8);
	fnty->base = ret;
	/* AUDIT[RED] HOLYC-09 (source): redecl overwrites fn->ty/is_extern, dropping defaults/body */
	fn->ty = fnty;
	fn->is_extern = decl->is_extern;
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
	fn->is_public |= decl->is_public;
	HcObj *scope = ps->bindings;
	HcObj *save_locals = ps->fn_locals;
	HcObj *save_fn = ps->cur_fn;
	LabelRef *save_labels = ps->fn_labels;
	ps->fn_locals = NULL;
	ps->fn_labels = NULL;
	ps->cur_fn = fn;
	parse_params (ps, fnty, fn);
	if (prior_ty && !same_type (prior_ty, fnty)) {
		hc_error_tok (ps->cc, ps->tk, "conflicting declaration of function %s", name);
	}
	if (fresh) {
		add_func (ps, fn);
	}
	if (!ret && is_punct (ps, ";")) {
		hc_error_tok (ps->cc, ps->tk, "auto function %s requires a definition", name);
	}
	if (!eat (ps, ";")) {
		if (fn->body) hc_error_tok (ps->cc, ps->tk, "redefinition of function %s", name);
		for (HcObj *p = fnty->params; p; p = p->next) scope_push (ps, p);
		fn->body = block_stmt (ps);
		if (!fnty->base) fnty->base = ty_u0;
		check_labels (ps);
		fn->locals = ps->fn_locals;
		leave_scope (ps, scope);
	}
	ps->fn_locals = save_locals;
	ps->fn_labels = save_labels;
	ps->cur_fn = save_fn;
}

/* A unit with declarations alone can use holyc-lang's hosted Main. Explicit
 * scripts keep control of startup, including their own calls to Main. */
static HcNode *implicit_main(Parser *ps) {
	HcObj *fn = lookup (ps->funcs, "Main");
	if (!fn || !fn->body || fn->ty->is_variadic ||
	    (fn->ty->base != ty_u0 && !is_integer (fn->ty->base))) return NULL;
	HcToken *t = fn->body->tok;
	HcNode *args = NULL;
	HcObj *first = fn->ty->params;
	if (fn->ty->nparams == 2 && is_integer (first->ty) &&
	    first->next->ty->kind == HC_PTR && first->next->ty->base->kind == HC_PTR) {
		/* HolyC script arguments omit the program name. Restore it for Main. */
		HcObj *argc = ps->prog->startup->ty->params;
		args = new_binary (ps, ND_ADD, new_var_node (argc, t), new_num (1, t), t);
		args->next = new_binary (ps, ND_SUB, new_var_node (argc->next, t), new_num (1, t), t);
	} else if (fn->ty->nparams) {
		return NULL;
	}
	HcNode *call = make_call (ps, fn, NULL, args, t);
	if (fn->ty->base == ty_u0) return new_expr_stmt (call, t);
	HcNode *ret = new_node (ND_RETURN, t);
	ret->lhs = call;
	return ret;
}

/* ------------------------------------------------------------- top level */

static DeclSpec global_spec(Parser *ps) {
	DeclSpec d = {.global = true};
	collect_hints (&d.hints, ps->tk);
	while (is_kw (ps, "public") || is_kw (ps, "interrupt") || is_kw (ps, "haserrcode") ||
	       is_kw (ps, "argpop") || is_kw (ps, "noargpop")) {
		if (is_kw (ps, "public")) d.is_public = true;
		ps->tk = ps->tk->next;
		collect_hints (&d.hints, ps->tk);
	}
	bool alias = is_kw (ps, "_extern") || is_kw (ps, "_import");
	bool external = is_kw (ps, "extern");
	if (!alias && !external && !is_kw (ps, "import")) return d;
	d.is_extern = true;
	ps->tk = ps->tk->next;
	if (external && ps->tk->kind == TK_STR) {
		hc_require_extension (ps->cc, ps->tk, "extern \"c\"");
		if (ps->tk->len != 1 || (ps->tk->str[0] != 'c' && ps->tk->str[0] != 'C'))
			hc_error_tok (ps->cc, ps->tk, "expected \"c\" after extern");
		ps->tk = ps->tk->next;
	}
	collect_hints (&d.hints, ps->tk);
	/* _extern ASM_SYMBOL HcType HolyCName(...) */
	if (alias && ps->tk->kind == TK_ID && is_type_start (ps, ps->tk->next)) {
		d.link_name = ps->tk->str;
		ps->tk = ps->tk->next;
		collect_hints (&d.hints, ps->tk);
	}
	return d;
}

HcProgram *hc_parse(Aholyc *cc, HcToken *tok) {
	Parser state = {.cc = cc, .tk = tok};
	Parser *ps = &state;
	ps->prog = hc_xcalloc (ps->cc, 1, sizeof(HcProgram));

	HcObj *startup = new_obj (ps, "__hc_start", NULL);
	HcType *fnty = new_type (ps->cc, HC_FUNC, 8, 8);
	/* Falling off global startup succeeds; an explicit top-level return
	 * becomes the hosted process exit status. */
	fnty->base = ty_i64;
	startup->ty = fnty;
	/* Like a variadic function, global-space startup receives a hidden
	 * count/vector pair.  CLI vector elements are pointer-sized I64 slots. */
	fnty->params = variadic_params (ps);
	ps->cur_fn = ps->prog->startup = startup;

	HcNode top_head = {0};
	HcNode *top_cur = &top_head;

	while (ps->tk->kind != TK_EOF) {
		DeclSpec decl = global_spec (ps);
		DeclHints *h = &decl.hints;
		if (is_kw (ps, "class") || is_kw (ps, "union")) {
			reject_bits_hint (ps, h->bits);
			reject_func_hint (ps, h->func);
			if (h->nonnull) hc_error_tok (cc, h->nonnull, "@nonnull requires a pointer declaration");
			parse_class (ps, is_kw (ps, "union"), h->align? h->align->hint_align: 0);
			continue;
		}
		HcToken *start = ps->tk;
		HcType *base = type_at (ps, start);
		if (base || is_auto (ps)) {
			if (!base && (decl.is_extern || h->nonnull))
				hc_error_tok (cc, start, "extern and @nonnull declarations require an explicit type");
			ps->tk = start->next;
			/* The stars belong to the first declarator, whether it names
			 * a function or an object. Later declarators start at base. */
			HcType *ty = pointer_suffix (ps, base);
			HcToken *id = ps->tk;
			if ((id->kind == TK_ID || id->kind == TK_TYPE || id->kind == TK_KEYWORD) &&
			    id->next->kind == TK_PUNCT && !strcmp (id->next->str, "(")) {
				char *name = take_name (ps, "function name", true);
				reject_bits_hint (ps, h->bits);
				if (h->align) hc_error_tok (cc, h->align, "@align does not apply to functions");
				ty = hinted_nonnull_type (ps, ty, h->nonnull);
				parse_func (ps, &decl, ty, name);
				continue;
			}
			if (decl.link_name) hc_error_tok (cc, start, "assembler aliases apply only to functions");
			reject_func_hint (ps, h->func);
			reject_align_hint (ps, h->align);
			top_cur = variable_decl (ps, &decl, base, ty, top_cur);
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
				ps->script = true;
				bind_asm_operands (ps, a);
				top_cur = top_cur->next = new_node (ND_ASM, a->tok);
				top_cur->as.asm_block = a;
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
			continue;
		}
		if (decl.is_extern) {
			hc_error_tok (ps->cc, ps->tk, "expected declaration after extern");
		}
		reject_bits_hint (ps, h->bits);
		reject_func_hint (ps, h->func);
		reject_align_hint (ps, h->align);
		/* top-level statement -> startup code */
		HcNode *s = stmt (ps);
		if (s->kind != ND_NOP) ps->script = true;
		top_cur = top_cur->next = s;
	}
	check_labels (ps); /* top-level gotos */
	if (cc->extensions && !ps->script) top_cur->next = implicit_main (ps);

	startup->locals = ps->fn_locals;
	startup->body = new_block (top_head.next, tok);
	return ps->prog;
}
