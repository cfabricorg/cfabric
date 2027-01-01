
static void synth_branch_false_or(uint32_t false_lbl);
static void synth_branch_true_or(uint32_t true_lbl);
/* synth_const_wire_value is declared in c_synth_internal.h */

static void synth_branch_atom(bool jump_if_true, uint32_t target_lbl) {
    CF_CHECK_STACK();
    if (peek_kind() == TOK_LPAREN && expr_has_short_circuit(cf_token_pos + 1, TOK_RPAREN)) {
        uint32_t p = cf_token_pos + 1;
        int depth = 0;
        while (g_cf.tokens[p].kind != TOK_EOF) {
            uint16_t tk = g_cf.tokens[p].kind;
            if (tk == TOK_LPAREN || tk == TOK_LBRACK) depth++;
            else if (tk == TOK_RPAREN || tk == TOK_RBRACK) {
                if (depth == 0) break;
                depth--;
            }
            p++;
        }
        uint16_t after = (g_cf.tokens[p].kind == TOK_RPAREN) ? g_cf.tokens[p + 1].kind : TOK_EOF;
        if (after == TOK_RPAREN || after == TOK_SEMI || after == TOK_LAND || after == TOK_LOR) {
            cf_token_pos++;
            if (jump_if_true) synth_branch_true_or(target_lbl);
            else              synth_branch_false_or(target_lbl);
            expect_tok(TOK_RPAREN, "')'");
            return;
        }
    }
    ExprVal v = synth_prec_tail(synth_unary(NULL), 3);
    uint16_t bw = to_bool_wire(v);
    /* Constant term (e.g. a predicate stub returning 0): fold the branch
     * away at synth time so the guarded arm stays unreachable. */
    {
        int64_t cval = 0;
        if (synth_const_wire_value(bw, &cval, 0)) {
            bool taken = jump_if_true ? (cval != 0) : (cval == 0);
            if (taken) emit_cond_branch(OP_JMP, bw, target_lbl);
            else flush_and_invalidate_flops();
            return;
        }
    }
    emit_cond_branch(jump_if_true ? OP_BRNZ : OP_BRZ, bw, target_lbl);
}

static void synth_branch_false_and(uint32_t false_lbl) {
    synth_branch_atom(false, false_lbl);
    while (peek_kind() == TOK_LAND) {
        cf_token_pos++;
        synth_branch_atom(false, false_lbl);
    }
}

static void synth_branch_true_and(uint32_t true_lbl) {
    if (!scan_next_top_op(cf_token_pos, TOK_LOR, TOK_LAND)) {
        synth_branch_atom(true, true_lbl);
        return;
    }
    uint32_t lbl_skip = alloc_label();
    while (scan_next_top_op(cf_token_pos, TOK_LOR, TOK_LAND)) {
        synth_branch_atom(false, lbl_skip);
        expect_tok(TOK_LAND, "'&&'");
    }
    synth_branch_atom(true, true_lbl);
    emit_label(lbl_skip);
}

static void synth_branch_false_or(uint32_t false_lbl) {
    if (!scan_next_top_op(cf_token_pos, TOK_RPAREN, TOK_LOR)) {
        synth_branch_false_and(false_lbl);
        return;
    }
    uint32_t lbl_true = alloc_label();
    while (scan_next_top_op(cf_token_pos, TOK_RPAREN, TOK_LOR)) {
        synth_branch_true_and(lbl_true);
        expect_tok(TOK_LOR, "'||'");
    }
    synth_branch_false_and(false_lbl);
    emit_label(lbl_true);
}

static void synth_branch_true_or(uint32_t true_lbl) {
    synth_branch_true_and(true_lbl);
    while (peek_kind() == TOK_LOR) {
        cf_token_pos++;
        synth_branch_true_and(true_lbl);
    }
}

static UserLabel *get_or_alloc_user_label(CfStr name) {
    for (uint32_t i = s_user_lbl_base; i < s_user_lbl_count; i++) {
        /* Function-scope labels (scope 0) are always visible; a __label__
         * entry is visible only inside its declaring block (and nested
         * blocks), so sibling statement expressions can each declare
         * their own `__out` (the wait.h ___wait_event pattern). */
        if (cf_str_eq(s_user_lbls[i].name, name) &&
            (!s_user_lbls[i].scope || symbol_scope_visible(s_user_lbls[i].scope)))
            return &s_user_lbls[i];
    }
    uint32_t label = alloc_label();
    if (s_user_lbl_count == s_user_lbl_capacity) {
        uint32_t capacity = s_user_lbl_capacity ? s_user_lbl_capacity * 2 : 32;
        UserLabel *labels = realloc(s_user_lbls, (size_t)capacity * sizeof(*labels));
        if (!labels) cf_die((int)cur_line(), "cannot grow goto label table");
        s_user_lbls = labels;
        s_user_lbl_capacity = capacity;
    }
    UserLabel *ul = &s_user_lbls[s_user_lbl_count++];
    *ul = (UserLabel){.name = name, .lbl_id = label};
    s_user_lbl_highwater = g_cf.label_count;
    return ul;
}

/* `__label__ name;` declaration: a label scoped to the enclosing block. */
static UserLabel *get_or_alloc_local_label(CfStr name) {
    uint32_t scope = cf_synth_scope_current();
    for (uint32_t i = s_user_lbl_base; i < s_user_lbl_count; i++) {
        if (s_user_lbls[i].scope == scope && cf_str_eq(s_user_lbls[i].name, name)) {
            cf_die((int)cur_line(), "duplicate __label__ declaration '%.*s'", CF_STR_FMT(name));
        }
    }
    uint32_t label = alloc_label();
    if (s_user_lbl_count == s_user_lbl_capacity) {
        uint32_t capacity = s_user_lbl_capacity ? s_user_lbl_capacity * 2 : 32;
        UserLabel *labels = realloc(s_user_lbls, (size_t)capacity * sizeof(*labels));
        if (!labels) cf_die((int)cur_line(), "cannot grow goto label table");
        s_user_lbls = labels;
        s_user_lbl_capacity = capacity;
    }
    UserLabel *ul = &s_user_lbls[s_user_lbl_count++];
    *ul = (UserLabel){.name = name, .lbl_id = label, .scope = scope};
    s_user_lbl_highwater = g_cf.label_count;
    return ul;
}

static void check_computed_goto_target(void) {
    if (!cf_computed_goto_ok())
        cf_die((int)cur_line(), "computed goto is not supported by this target");
}

static uint32_t parse_label_address(void) {
    check_computed_goto_target();
    if (!s_cur_core) cf_die((int)cur_line(), "label address used outside a function");
    cf_token_pos++;
    if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected label name after &&");
    UserLabel *ul = get_or_alloc_user_label(tok_name(cur_tok()));
    cf_token_pos++;
    ul->address_taken = true;
    s_cur_core->label_addresses = 1;
    return ul->lbl_id;
}

static CfStr asm_string(void) {
    if (peek_kind() != TOK_STR && peek_kind() != TOK_META_STR)
        cf_die((int)cur_line(), "expected assembly string");
    const Token *t = cur_tok();
    cf_token_pos++;
    return cf_c_metadata_text(t);
}

#include "c_inline_asm.inc"

/* The key of a case constant is exactly the wire value the dispatch compares:
 * narrow types truncate (the coerced constant goes through the SXT/UXT
 * extension ops), 64-bit types keep all bits. The key is stored *biased*:
 * signed values have their sign bit flipped so the whole uint64 space sorts
 * in value order and every comparison (sort, dedupe, overlap) can be plain
 * unsigned. switch_case_plain() undoes the bias for emission. */
#define CF_SWITCH_KEY_BIAS UINT64_C(0x8000000000000000)

static uint64_t switch_case_key(int64_t value, CType type, bool is_unsigned) {
    uint64_t key;
    switch (type.base) {
    case TY_BOOL: key = value != 0; break;
    case TY_U8:   key = (uint8_t)value; break;
    case TY_I8:   key = (uint64_t)(int64_t)(int8_t)value; break;
    case TY_U16:  key = (uint16_t)value; break;
    case TY_I16:  key = (uint64_t)(int64_t)(int16_t)value; break;
    case TY_U32:  key = (uint32_t)value; break;
    case TY_I32:  key = (uint64_t)(int64_t)(int32_t)value; break;
    default:      key = (uint64_t)value; break;
    }
    return is_unsigned ? key : key ^ CF_SWITCH_KEY_BIAS;
}

static int64_t switch_case_plain(uint64_t key, bool is_unsigned) {
    return is_unsigned ? (int64_t)key : (int64_t)(key ^ CF_SWITCH_KEY_BIAS);
}

static int switch_case_cmp(const void *a, const void *b) {
    const SwitchCase *x = (const SwitchCase *)a, *y = (const SwitchCase *)b;
    if (x->lo != y->lo) return x->lo < y->lo ? -1 : 1;
    return x->seq < y->seq ? -1 : 1;
}

/* The switch value can be a wide 64-bit integer, which on a 32-bit target is
 * a handle to an 8-byte object: comparing the wire itself would compare
 * addresses.  These helpers compare the two halves instead, with the same
 * signedness rules as the 32-bit forms. */
static uint16_t switch_eq(uint16_t value, int64_t key, CType type) {
    if (!ty_is_wide_int(type)) {
        uint16_t c = coerce_wire(emit_const_int(key), word_int_type(false), type);
        return emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, value, c, WIRE_NONE, 0);
    }
    int32_t hi_off = (int32_t)cf_wide_limb_bytes();
    uint16_t h = wide_from_const((uint64_t)key);
    uint16_t lo = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                            wide_ld(value, 0), wide_ld(h, 0), WIRE_NONE, 0);
    uint16_t hi = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                            wide_ld(value, hi_off), wide_ld(h, hi_off), WIRE_NONE, 0);
    return emit_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, lo, hi, WIRE_NONE, 0);
}
static uint16_t switch_ge(uint16_t value, int64_t key, CType type, bool is_unsigned) {
    if (!ty_is_wide_int(type)) {
        uint16_t c = coerce_wire(emit_const_int(key), word_int_type(false), type);
        return emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, is_unsigned ? CC_HS : CC_GE,
                         value, c, WIRE_NONE, 0);
    }
    int32_t hi_off = (int32_t)cf_wide_limb_bytes();
    uint16_t h = wide_from_const((uint64_t)key);
    uint16_t ah = wide_ld(value, hi_off), bh = wide_ld(h, hi_off);
    uint16_t al = wide_ld(value, 0), bl = wide_ld(h, 0);
    uint16_t hi_gt = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL,
                              is_unsigned ? CC_HI : CC_GT, ah, bh, WIRE_NONE, 0);
    uint16_t hi_eq = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, ah, bh, WIRE_NONE, 0);
    uint16_t lo_ge = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HS, al, bl, WIRE_NONE, 0);
    return emit_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, hi_gt,
                     emit_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, hi_eq, lo_ge,
                               WIRE_NONE, 0), WIRE_NONE, 0);
}
static uint16_t switch_le(uint16_t value, int64_t key, CType type, bool is_unsigned) {
    if (!ty_is_wide_int(type)) {
        uint16_t c = coerce_wire(emit_const_int(key), word_int_type(false), type);
        return emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, is_unsigned ? CC_LS : CC_LE,
                         value, c, WIRE_NONE, 0);
    }
    int32_t hi_off = (int32_t)cf_wide_limb_bytes();
    uint16_t h = wide_from_const((uint64_t)key);
    uint16_t ah = wide_ld(value, hi_off), bh = wide_ld(h, hi_off);
    uint16_t al = wide_ld(value, 0), bl = wide_ld(h, 0);
    uint16_t hi_lt = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL,
                              is_unsigned ? CC_LO : CC_LT, ah, bh, WIRE_NONE, 0);
    uint16_t hi_eq = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, ah, bh, WIRE_NONE, 0);
    uint16_t lo_le = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LS, al, bl, WIRE_NONE, 0);
    return emit_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, hi_lt,
                     emit_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, hi_eq, lo_le,
                               WIRE_NONE, 0), WIRE_NONE, 0);
}

/* One sorted interval as a leaf: EQ for singletons, the two-compare range
 * check otherwise. Both fall through to the default label on a miss. */
static void emit_switch_tree_leaf(const SwitchCase *c, uint16_t value, CType type,
                                  bool is_unsigned, uint32_t default_label) {
    uint16_t cmp;
    if (c->lo == c->hi) {
        cmp = switch_eq(value, switch_case_plain(c->lo, is_unsigned), type);
    } else {
        cmp = switch_ge(value, switch_case_plain(c->lo, is_unsigned), type, is_unsigned);
        uint16_t upper = switch_le(value, switch_case_plain(c->hi, is_unsigned), type, is_unsigned);
        cmp = emit_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, cmp, upper, WIRE_NONE, 0);
    }
    emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)c->label);
    emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)default_label);
}

/* Emit [lo..hi] of the sorted, pairwise-disjoint interval array. The right
 * half falls through; the left half is behind a label. Splits compare against
 * the first key of the right half, so `value < split` proves the left half is
 * the only place the value can match. */
static void emit_switch_tree(uint32_t lo, uint32_t hi, uint16_t value, CType type,
                             bool is_unsigned, uint32_t default_label) {
    if (lo == hi) {
        emit_switch_tree_leaf(&s_switch_sorted[lo], value, type, is_unsigned, default_label);
        return;
    }
    uint32_t m = lo + (hi - lo + 1) / 2;
    uint16_t ge = switch_ge(value, switch_case_plain(s_switch_sorted[m].lo, is_unsigned),
                            type, is_unsigned);
    uint32_t left_lbl = alloc_label();
    emit_node(OP_BRZ, 0, 0, ge, WIRE_NONE, WIRE_NONE, (int32_t)left_lbl);
    emit_switch_tree(m, hi, value, type, is_unsigned, default_label);
    emit_label(left_lbl);
    emit_switch_tree(lo, m - 1, value, type, is_unsigned, default_label);
}

static void synth_stmt(void) {
    synth_stmt_value(NULL);
}

/* return f(args); in f itself, as a jump back to the body when the arguments
 * fit in registers.  Emits nothing and returns false otherwise. */
static CF_NOINLINE bool synth_self_tail_call(void) {
    uint32_t tail_pos = cf_token_pos;  /* the function name: bail-out point */
    /* The whole tail-call attempt is speculative: the arguments are
     * parsed (and may emit calls with real side effects) before we
     * discover whether the call can actually be a tail call.  If it
     * cannot, everything it emitted has to come back out, or the
     * ordinary `return expr;` path would emit the argument
     * evaluation a second time.  Same snapshot shape as sizeof(). */
    uint32_t saved_nodes   = g_cf.node_count;
    uint32_t saved_consts  = g_cf.const_count;
    uint32_t saved_labels  = g_cf.label_count;
    uint16_t saved_locals  = s_cur_core ? s_cur_core->num_locals : 0;
    uint16_t save_vw[MAX_LOCALS];
    uint8_t  save_vd[MAX_LOCALS];
    memcpy(save_vw, s_var_wire, (size_t)saved_locals * sizeof(save_vw[0]));
    memcpy(save_vd, s_var_dirty, (size_t)saved_locals * sizeof(save_vd[0]));
    cf_token_pos += 2; /* skip name and '(' */
    ExprVal args[MAX_CALL_ARGS];
    uint16_t nargs = 0;
    if (peek_kind() != TOK_RPAREN) {
        for (;;) {
            if (nargs >= MAX_CALL_ARGS) cf_die((int)cur_line(), "too many call arguments (max %d)", MAX_CALL_ARGS);
            args[nargs++] = synth_assign();
            if (peek_kind() == TOK_COMMA) { cf_token_pos++; continue; }
            break;
        }
    }
    expect_tok(TOK_RPAREN, "')'");
    expect_tok(TOK_SEMI, "';'");
    check_call_arity((int)cur_line(), symbol_name(SYM_CORE, s_cur_core_id), (unsigned)nargs,
                     s_cur_core->num_params, s_cur_core->is_variadic != 0,
                     s_cur_core->no_prototype != 0);
    uint16_t coerced[MAX_CALL_ARGS];
    CType ptypes[MAX_CALL_ARGS];
    for (uint16_t i = 0; i < nargs; i++) {
        CType pty = (i < s_cur_core->num_params)
                    ? g_cf.param_types[s_cur_core->param_offset + i] : variadic_arg_type(args[i].type);
        ptypes[i] = pty;
        coerced[i] = call_arg_value(args[i], pty);
    }
    record_param_consts(s_cur_core_id, coerced, nargs, s_cur_core->num_params);
    /* Does any argument miss the register file?  A self-tail-call
     * lowers to a bare `b` to the callee's body, but OP_ARG has
     * already subtracted an outgoing stack area from sp for the
     * arguments past x0-x7/d0-d7 -- and OP_CORE_TAIL, unlike
     * OP_CORE_CALL and OP_EXTERN_CALL, neither releases it nor
     * places the arguments where the callee will look for them.
     * `return f(12 int args)` therefore crashed with SIGBUS on
     * every backend, while the identical call written as
     * `int r = f(...); return r;` was correct.  Rather than try to
     * build a real stack-argument tail call, fall back to the
     * normal call+return path.  x86-64 has only 6 integer regs. */
    int int_regs = (g_cf.target_arch == ARCH_X64) ? 6 : 8;
    int n_int = 0, n_fp = 0;
    bool stack_args = s_cur_core->local_mem_bytes || s_cur_core->dynamic_stack ||
                      s_cur_core->is_interrupt;
    for (uint16_t i = 0; i < nargs; i++) {
        if (ty_is_float(ptypes[i])) {
            if (n_fp++ >= 8) stack_args = true;
        } else {
            if (n_int++ >= int_regs) stack_args = true;
        }
    }
    if (!stack_args) {
        uint8_t int_idx = 0, fp_idx = 0;
        for (uint16_t i = 0; i < nargs; i++) {
            uint8_t fl = type_wire_flags(ptypes[i]);
            uint8_t ridx = (fl & FLAG_FLOAT) ? fp_idx++ : int_idx++;
            uint16_t an = emit_node(OP_ARG, fl, ridx, coerced[i], WIRE_NONE, WIRE_NONE, 0);
            g_cf.nodes[an].next = 0xFFFFu;
        }
        emit_node(OP_CORE_TAIL, 0, (uint8_t)nargs,
                  WIRE_NONE, WIRE_NONE, WIRE_NONE, s_cur_core_id);
        s_cur_core->has_tail_call = 1;
        g_cf.stat_tail_calls++;
        flush_and_invalidate_flops();
        return true;
    }
    /* Rewind so the ordinary `return expr;` path re-parses the
     * statement, and discard everything the speculative attempt
     * emitted. */
    g_cf.node_count  = saved_nodes;
    g_cf.const_count = saved_consts;
    g_cf.label_count = saved_labels > s_user_lbl_highwater ? saved_labels : s_user_lbl_highwater;
    s_cur_core->local_mem_bytes = 0;
    s_cur_core->local_mem_cursor = 0;
    if (s_cur_core) s_cur_core->num_locals = saved_locals;
    memcpy(s_var_wire, save_vw, (size_t)saved_locals * sizeof(save_vw[0]));
    memcpy(s_var_dirty, save_vd, (size_t)saved_locals * sizeof(save_vd[0]));
    cf_token_pos = tail_pos;
    return false;
}

/* Save the surrounding loop depth so a branch only drains pools whose
 * lexical scope it leaves. Emitting a branch does not end the parse scope. */
static struct { ExprVal token; int loop_depth; } objc_pools[32];
static unsigned objc_pool_depth;

static void objc_drain_pools(int target_depth) {
    for (unsigned i = objc_pool_depth; i && objc_pools[i - 1].loop_depth >= target_depth; i--)
        objc_call(cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &objc_pools[i - 1].token);
}

static bool parens_are_cast(uint32_t close);

/* Synthesize an always_inline callee body directly into the caller so
 * that asm-goto %c operands tied to its parameters resolve against the
 * caller's argument wires (the kernel's alternative_call/jump-table
 * pattern). Returns false to fall back to an ordinary call. */
/* A pure, zero-argument callee may reuse its first expansion's result
 * slot (see cf_pure_call_cache_lookup).  Volatile reads and block-scope
 * statics make the result non-reproducible from memory state alone in
 * the ways the cache model assumes, so both disqualify. */
static bool pure_expansion_cacheable(IPCore *cal, FuncBodyInfo *fb, unsigned nargs) {
    if (!cal->is_pure || cal->num_params != 0 || nargs != 0) return false;
    if (ty_is_float(cal->ret_type)) return false;
    for (uint32_t p = fb->body_tok; p < fb->body_end; p++) {
        uint16_t k = g_cf.tokens[p].kind;
        if (k == TOK_KW_VOLATILE || k == TOK_KW_STATIC) return false;
    }
    return true;
}

static bool synth_inline_always(int cid, uint16_t *args, unsigned nargs, ExprVal *out) {
    IPCore *cal = &g_cf.cores[cid];
    if (!cal->is_defined || cal->is_variadic || nargs < cal->num_params) return false;
    if (cal->no_inline) return false; /* __attribute__((noinline)) is a hard request */
    for (int d = 0; d < s_inline_depth; d++)
        if (s_inline_chain[d] == (uint16_t)cid) return false; /* recursive expansion */
    if (cal->weak) return false; /* a strong definition elsewhere may override */
    if (ty_is_struct(cal->ret_type) || ty_is_quad(cal->ret_type) ||
        ty_is_wide_int(cal->ret_type)) return false;
    FuncBodyInfo *fb = NULL;
    for (uint32_t i = 0; i < s_func_body_count; i++)
        if (s_func_bodies[i].core_id == (uint32_t)cid) { fb = &s_func_bodies[i]; break; }
    if (!fb) return false;
    if (cal->duff_label) return false;
    /* Pure callees whose body performs an asm-goto test stay as calls:
     * the optimizer's condition tracking equates identical pure calls,
     * which is what makes `if (!pure()) pure() ? call : ...` collapse
     * (synth expansion would mint two unrelated result slots). */
    if (cal->is_pure && fb->ir_count > 0) {
        bool has_asm = false;
        for (uint32_t ni = (uint32_t)fb->ir_offset;
             ni < fb->ir_offset + fb->ir_count && ni < g_cf.node_count; ni++) {
            uint8_t aop = g_cf.nodes[ni].op;
            if (aop == OP_ASM_SECTION_DATA || aop == OP_X86_ASM_STAGE ||
                aop == OP_ASM_BYTES || aop == OP_X86_ASM_STORE) { has_asm = true; break; }
        }
        if (has_asm) {
            cal->no_inline = true;
            return false;
        }
    }
    bool pure_cacheable = pure_expansion_cacheable(cal, fb, nargs);
    if (pure_cacheable) {
        uint16_t cached_slot = 0;
        if (cf_pure_call_cache_lookup(cid, &cached_slot)) {
            cal->synth_inlined = true;
            *out = (ExprVal){read_flop(cached_slot), cal->ret_type};
            return true;
        }
    }
    /* Node budget: decline expansions that would overflow the 64K-node
     * batch window (estimated from the callee's standalone IR size).
     * The 52000 cap (not 64000) leaves headroom for the caller body's
     * own remaining nodes, which the estimate cannot foresee: at 64000
     * a single huge function (emit_one_core_x64, check_expr) still
     * overflowed MAX_NODES mid-body on Linux/glibc headers. */
    {
        uint32_t est0 = fb->ir_count ? fb->ir_count : (fb->body_end - fb->body_tok) * 12;
        if (g_cf.node_count + est0 > 52000) return false;
    }
    /* Only asm templates referencing parameters via %c need caller-wire
     * resolution; every other always_inline callee goes through the
     * ordinary call path (and IR-level inlining under batch limits).
     * Inlining everything here bloats huge kernel functions past the
     * 64K-node batch window (intel_pmu_init).
     *
     * Exception: tiny static inline wrappers (memblock_alloc_raw, the
     * smp_init stub) that GCC inlines at every call site.  IR inlining
     * cannot cross object batches, so an out-of-line copy is emitted in
     * .text — breaking section contracts when the wrapper calls an
     * __init function (modpost section mismatch).  Synth-expansion is
     * batch-independent; the synth_inlined prune at Pass-B end drops
     * the standalone body when no ordinary call remains.  Bounded by
     * body token span and the caller's node budget, and excluded when
     * the body declares block-scope statics (each expansion would mint
     * a distinct object) or uses alloca. */
    {
        bool needs_inline = false;
        for (uint32_t p = fb->body_tok; p < fb->body_end && !needs_inline; p++) {
            const Token *t = &g_cf.tokens[p];
            if (!is_string_token(t)) continue;
            CfStr tx = cf_c_metadata_text(t);
            for (size_t i = 0; i + 1 < tx.len; i++)
                if (tx.ptr[i] == '%' && tx.ptr[i + 1] == 'c') { needs_inline = true; break; }
        }
        if (g_cf.opt_size && !cal->always_inline && !needs_inline &&
            cf_synth_callsite_count(cid) > 1 &&
            (uint32_t)(fb->body_end - fb->body_tok) > 12)
            return false; /* -Os: emit larger repeated static inlines out of line */
        if (!needs_inline) {
            /* Reserve room for the rest of large callers. Their own IR
             * can fill the node window even without inline expansion. */
            const FuncBodyInfo *caller = func_body_for_core(s_cur_core_id);
            if (caller && caller->body_end - caller->body_tok > MAX_NODES / 8 &&
                !cal->always_inline) return false;
            uint32_t span = fb->body_end - fb->body_tok;
            /* Size by the callee's synthesized IR node count when known
             * (token span is inflated by macro expansion); fall back to a
             * generous token bound for bodies not yet synthesized.
             * always_inline callees are exempt from the size bound (GCC
             * inlines them unconditionally), subject to the node budget. */
            bool tiny = fb->ir_count ? fb->ir_count <= 800 : span <= 384;
            bool sole_call = cal->is_static && cf_synth_callsite_count(cid) == 1;
            /* Sole-callsite statics are size-neutral to inline (emitted once
             * either way) and enable cross-boundary constant propagation;
             * bound only by the caller's remaining node budget. */
            uint32_t est = fb->ir_count ? fb->ir_count : span * 12;
            bool sole_ok = sole_call && (g_cf.node_count + est < 60000);
            if (!cal->is_static || (!cal->inline_hint && !sole_call) ||
                (!tiny && !cal->always_inline && !sole_ok) || g_cf.node_count > 60000)
                return false;
            for (uint32_t p = fb->body_tok; p < fb->body_end; p++) {
                if (g_cf.tokens[p].kind == TOK_KW_STATIC) return false;
                if (tok_is_ident_eq(&g_cf.tokens[p], CF_STR_LIT("__builtin_alloca")))
                    return false;
            }
        }
    }
    for (uint8_t p = 0; p < cal->num_params; p++) {
        CType pty = g_cf.param_types[cal->param_offset + p];
        /* Single-word structs (pmd_t/pud_t wrappers around a u64) pass as
         * scalar wires and inline fine; larger aggregates stay excluded. */
        if ((ty_is_struct(pty) && cf_type_size(pty) > 8) ||
            ty_is_quad(pty) || ty_is_wide_int(pty)) return false;
    }
    if (s_inline_depth >= 24) return false;

    uint32_t saved_tok = cf_token_pos;
    uint32_t saved_locals = s_local_count;
    uint32_t saved_esc = s_escaped_count;
    bool param_escaped[MAX_CALL_ARGS] = {0};
    /* Record callee escapes (append-only; caller registry restored after)
     * so callee locals/params whose address is taken land on the stack. */
    for (uint32_t p = fb->body_tok + 1; p < fb->body_end; p++) {
        uint16_t k = g_cf.tokens[p].kind;
        if (tok_is_ident_eq(&g_cf.tokens[p], CF_STR_LIT("__builtin_alloca")) &&
            g_cf.tokens[p + 1].kind == TOK_LPAREN)
            s_cur_core->dynamic_stack = true;
        else if (k == TOK_AMP) {
            uint16_t prev = g_cf.tokens[p - 1].kind;
            bool is_unary = (prev != TOK_IDENT && prev != TOK_INT && prev != TOK_CHAR &&
                             prev != TOK_FLOAT && prev != TOK_RBRACK);
            if (prev == TOK_RPAREN) is_unary = parens_are_cast(p - 1);
            if (is_unary) {
                uint32_t q = p + 1, open = 0;
                while (g_cf.tokens[q].kind == TOK_LPAREN) { open++; q++; }
                if (g_cf.tokens[q].kind == TOK_IDENT) {
                    bool wrapped = true;
                    for (uint32_t w = 0; w < open; w++)
                        if (g_cf.tokens[q + 1 + w].kind != TOK_RPAREN) { wrapped = false; break; }
                    if (wrapped) {
                        CfStr en = tok_name(&g_cf.tokens[q]);
                        record_escaped_name(en);
                        for (uint8_t pi = 0; pi < cal->num_params; pi++)
                            if (cf_str_eq(g_cf.body_params[cal->body_param_offset + pi].name, en))
                                param_escaped[pi] = true;
                    }
                }
            }
        }
    }
    uint32_t saved_scope = s_scope_current;
    uint32_t saved_vars = save_var_cache();
    uint32_t saved_lbl_count = s_user_lbl_count;
    uint32_t saved_lbl_base = s_user_lbl_base;
    int saved_depth = s_inline_depth;
    uint32_t saved_end = s_inline_end_lbl;
    uint16_t saved_result = s_inline_result_slot;
    CType saved_ret = s_inline_ret_type;
    uint32_t saved_mem = s_cur_core ? s_cur_core->local_mem_cursor : 0;
    uint32_t saved_objs = cf_local_object_snapshot();

    /* Hide caller bindings while the callee body synthesizes: its
     * namespace is its own (a caller local named `cpuid` must not shadow
     * the callee's cpuid() call).  Caller binding rows are saved aside
     * and restored afterwards; the name index is rebuilt by sync. */
    LocalVar *saved_bindings = NULL;
    CfStr *saved_names = NULL;
    uint32_t *saved_scopes = NULL;
    if (saved_locals) {
        saved_bindings = malloc(saved_locals * sizeof(*saved_bindings));
        saved_names = malloc(saved_locals * sizeof(*saved_names));
        saved_scopes = malloc(saved_locals * sizeof(*saved_scopes));
        if (!saved_bindings || !saved_names || !saved_scopes)
            cf_die(0, "out of memory in synth inline");
        memcpy(saved_bindings, s_locals, saved_locals * sizeof(*saved_bindings));
        memcpy(saved_names, s_local_names, saved_locals * sizeof(*saved_names));
        memcpy(saved_scopes, s_local_scope, saved_locals * sizeof(*saved_scopes));
    }
    s_local_count = 0;
    sync_local_index(0);

    /* The callee's inline asm may use "m" operands on its locals/params:
     * mark them escaped in the caller's prescan table too. */
    prescan_asm_memory_operands(fb);

    uint32_t exp_start = g_cf.node_count;
    uint32_t end_lbl = alloc_label();
    bool rfp = ty_is_float(cal->ret_type);
    uint16_t result_slot = cf_add_core_slot(s_cur_core, (FlopSlot){
        .is_fp = rfp, .is_f32 = cal->ret_type.base == TY_F32});
    cf_flop_count(s_cur_core, rfp);
    write_flop(result_slot, rfp
        ? (cal->ret_type.base == TY_F32 ? emit_const_f32(0) : emit_const_f64(0))
        : emit_const_int(0));

    s_inline_depth = saved_depth + 1;
    if (saved_depth < 24) s_inline_chain[saved_depth] = (uint16_t)cid;
    s_inline_end_lbl = end_lbl;
    s_inline_result_slot = result_slot;
    s_inline_ret_type = cal->ret_type;
    s_scope_current = ++s_scope_next;
    {
        /* The result flop needs a local entry or flush_dirty_flops (which
         * scans locals) would never emit its OP_FFLOP_WR. */
        LocalVar *rlv = push_local(CF_STR_LIT("\001cf_inline_result"));
        rlv->type = cal->ret_type;
        rlv->global_idx = -1;
        rlv->on_stack = 0;
        rlv->slot = result_slot;
    }
    for (uint8_t p = 0; p < cal->num_params; p++) {
        CType pty = g_cf.param_types[cal->param_offset + p];
        CfStr pname = g_cf.body_params[cal->body_param_offset + p].name;
        LocalVar *lv = push_local(pname);
        lv->type = pty;
        lv->global_idx = -1;
        if (param_escaped[p] || atomic_object(pty) || cf_volatile_qualified(pty) ||
            ty_is_struct(pty)) {
            /* Struct params are stack-backed (as in standalone synth) so
             * member access sees an LV_MEM object, not a flop scalar. */
            uint32_t off = reserve_local_storage(pty, 0);
            lv->on_stack = 1;
            lv->stack_off = off;
            uint16_t sa = emit_node(OP_STACK_ADDR, FLAG_PURE, 0,
                                    WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)off);
            LVal slv = { LV_MEM, 0, sa, WIRE_NONE, 0, 0, pty };
            /* A struct argument wire is the ADDRESS of the caller's object
             * (see lval_to_rval); storing the wire itself would leave that
             * address where the object belongs, so member reads would see
             * the caller's stack address instead of the field value.  Copy
             * the object contents, as the standalone prologue does.  Complex
             * arguments already take the object-copy path in emit_mem_store. */
            if (ty_is_struct(pty) && !cf_type_is_complex(pty) && !type_is_transparent_union(pty))
                emit_object_copy(sa, args[p], cf_type_size(pty),
                                 volatile_mem_aux(pty), 0);
            else
                emit_mem_store(slv, args[p]);
        } else {
            bool is_fp = ty_is_float(pty);
            uint16_t slot = cf_add_core_slot(s_cur_core, (FlopSlot){
                .is_fp = is_fp, .is_f32 = pty.base == TY_F32});
            cf_flop_count(s_cur_core, is_fp);
            lv->on_stack = 0;
            lv->slot = slot;
            write_flop(slot, args[p]);
        }
    }
    /* Callee goto labels are scoped to the callee, not the caller. */
    s_user_lbl_base = s_user_lbl_count;
    cf_token_pos = fb->body_tok;
    synth_block_in_scope(NULL, true);
    for (uint32_t ul = saved_lbl_count; ul < s_user_lbl_count; ul++) {
        UserLabel *label = &s_user_lbls[ul];
        if (!label->def_node)
            cf_die(0, "undefined goto label '%.*s' in function '%s'",
                   CF_STR_FMT(label->name), cal->name);
        g_cf.nodes[label->def_node - 1].aux = label->address_taken;
    }
    emit_label(end_lbl);
    uint16_t rw = read_flop(result_slot);
    if (pure_cacheable)
        cf_pure_call_cache_store(cid, result_slot);
    /* Record result-flop constancy over the expansion segment (every
     * write to the result slot must agree) for param-const tracking. */
    {
        bool all_const = true, have = false;
        int64_t cv = 0;
        for (uint32_t ni = exp_start; ni < g_cf.node_count; ni++) {
            Node *n = &g_cf.nodes[ni];
            if (n->op != OP_FFLOP_WR || n->imm != (int32_t)result_slot) continue;
            int64_t v = 0;
            bool ok = synth_const_wire_value(n->in0, &v, 0);
            if (!ok && n->in0 != WIRE_NONE && g_cf.nodes[n->in0].op == OP_FFLOP_RD) {
                int32_t rslot = g_cf.nodes[n->in0].imm;
                for (uint32_t ei2 = 0; ei2 < g_cf.inl_result_const_count; ei2++)
                    if (g_cf.inl_result_consts[ei2].core_id == s_cur_core_id &&
                        g_cf.inl_result_consts[ei2].slot == (uint16_t)rslot) {
                        ok = true;
                        v = g_cf.inl_result_consts[ei2].val;
                        break;
                    }
            }
            if (!ok) { all_const = false; break; }
            if (!have) { have = true; cv = v; }
            else if (v != cv) { all_const = false; break; }
        }
        if (all_const && have && !ty_is_float(cal->ret_type)) {
            if (g_cf.inl_result_const_count == g_cf.inl_result_const_cap) {
                uint32_t nc = g_cf.inl_result_const_cap ? g_cf.inl_result_const_cap * 2 : 64;
                CfInlResultConst *na = realloc(g_cf.inl_result_consts, nc * sizeof(*na));
                if (!na) cf_die(0, "out of memory in inline result tracking");
                g_cf.inl_result_consts = na;
                g_cf.inl_result_const_cap = nc;
            }
            CfInlResultConst *e = &g_cf.inl_result_consts[g_cf.inl_result_const_count++];
            e->core_id = s_cur_core_id;
            e->slot = result_slot;
            e->val = cv;
        }
    }

    s_inline_depth = saved_depth;
    s_inline_end_lbl = saved_end;
    s_inline_result_slot = saved_result;
    s_inline_ret_type = saved_ret;
    if (s_cur_core) {
        s_cur_core->local_mem_cursor = saved_mem;
        cf_local_object_restore(s_cur_core, saved_objs);
    }
    s_user_lbl_count = saved_lbl_count;
    s_user_lbl_base = saved_lbl_base;
    for (uint32_t ei = saved_esc; ei < s_escaped_count; ei++)
        s_escaped_index[s_escaped_buckets[ei]] = 0;
    s_escaped_count = saved_esc;
    /* The index still describes callee bindings: drop it entirely before
     * restoring caller rows, then rebuild it for the restored count
     * (a plain sync(saved) would leave low caller bindings unindexed). */
    sync_local_index(0);
    if (saved_locals) {
        memcpy(s_locals, saved_bindings, saved_locals * sizeof(*saved_bindings));
        memcpy(s_local_names, saved_names, saved_locals * sizeof(*saved_names));
        memcpy(s_local_scope, saved_scopes, saved_locals * sizeof(*saved_scopes));
    }
    free(saved_bindings);
    free(saved_names);
    free(saved_scopes);
    s_local_count = saved_locals;
    sync_local_index(saved_locals);
    s_scope_current = saved_scope;
    restore_var_cache(saved_vars);
    cf_token_pos = saved_tok;
    cal->synth_inlined = true;
    *out = (ExprVal){rw, cal->ret_type};
    return true;
}

/* Constant value of a synthesized wire, evaluating simple unary/binary
 * folds through COPY chains (used to skip dead arms of constant `if`s,
 * where the condition is typically `!IS_ENABLED(...)` — an LNOT of a
 * constant rather than a bare OP_CONST). */
bool synth_const_wire_value(uint16_t w, int64_t *out, int depth) {
    /* Depth guard only (wires form a forward DAG): long constant chains
     * such as REQUIRED_MASK0's OR-of-shifts need ~15 levels here. */
    if (w == WIRE_NONE || depth > 256) return false;
    const Node *n = &g_cf.nodes[w];
    if (n->flags & FLAG_FLOAT) return false;
    int64_t a = 0, b = 0;
    switch (n->op) {
    case OP_CONST:
        *out = g_cf.consts[n->imm];
        return true;
    case OP_COPY:
        return synth_const_wire_value(n->in0, out, depth + 1);
    case OP_LNOT:
        if (!synth_const_wire_value(n->in0, &a, depth + 1)) return false;
        *out = (a == 0);
        return true;
    case OP_BITNOT:
        if (!synth_const_wire_value(n->in0, &a, depth + 1)) return false;
        *out = ~a;
        return true;
    case OP_NEG:
        if (!synth_const_wire_value(n->in0, &a, depth + 1)) return false;
        *out = (int64_t)(0 - (uint64_t)a);
        return true;
    case OP_UXTB: case OP_UXTH: case OP_UXTW: case OP_SXTB: case OP_SXTH: case OP_SXTW:
        if (!synth_const_wire_value(n->in0, &a, depth + 1)) return false;
        *out = n->op == OP_UXTB ? (a & 0xFF) : n->op == OP_UXTH ? (a & 0xFFFF) :
               n->op == OP_UXTW ? (a & 0xFFFFFFFFLL) : n->op == OP_SXTB ? (int64_t)(int8_t)a :
               n->op == OP_SXTH ? (int64_t)(int16_t)a : (int64_t)(int32_t)a;
        return true;
    case OP_AND: case OP_OR: case OP_XOR: case OP_ADD: case OP_SUB: case OP_MUL:
        if (!synth_const_wire_value(n->in0, &a, depth + 1)) return false;
        if (!synth_const_wire_value(n->in1, &b, depth + 1)) return false;
        *out = n->op == OP_AND ? (a & b) : n->op == OP_OR ? (a | b) :
               n->op == OP_XOR ? (a ^ b) : n->op == OP_ADD ? a + b :
               n->op == OP_SUB ? a - b : a * b;
        return true;
    case OP_SHL: case OP_LSR: case OP_ASR:
        if (!synth_const_wire_value(n->in0, &a, depth + 1)) return false;
        if (!synth_const_wire_value(n->in1, &b, depth + 1)) return false;
        if (b < 0 || b >= 64) return false;
        *out = n->op == OP_SHL ? (int64_t)((uint64_t)a << b) :
               n->op == OP_LSR ? (int64_t)((uint64_t)a >> b) :
               (int64_t)(a >> b);
        return true;
    case OP_SHL_IMM: case OP_LSR_IMM: case OP_ASR_IMM:
        if (!synth_const_wire_value(n->in0, &a, depth + 1)) return false;
        if (n->aux >= 64) return false;
        *out = n->op == OP_SHL_IMM ? (int64_t)((uint64_t)a << n->aux) :
               n->op == OP_LSR_IMM ? (int64_t)((uint64_t)a >> n->aux) :
               (int64_t)(a >> n->aux);
        return true;
    case OP_AND_IMM: case OP_ADD_IMM: case OP_SUB_IMM:
        if (!synth_const_wire_value(n->in0, &a, depth + 1)) return false;
        if (n->imm < 0 || (uint32_t)n->imm >= g_cf.const_count) return false;
        b = g_cf.consts[n->imm];
        *out = n->op == OP_AND_IMM ? (a & b) : n->op == OP_ADD_IMM ? a + b : a - b;
        return true;
    case OP_CMP:
        if (!synth_const_wire_value(n->in0, &a, depth + 1)) return false;
        if (!synth_const_wire_value(n->in1, &b, depth + 1)) return false;
        switch (n->aux) {
        case CC_EQ: *out = (a == b); return true;
        case CC_NE: *out = (a != b); return true;
        case CC_LT: *out = (a <  b); return true;
        case CC_LE: *out = (a <= b); return true;
        case CC_GT: *out = (a >  b); return true;
        case CC_GE: *out = (a >= b); return true;
        case CC_LO: *out = ((uint64_t)a <  (uint64_t)b); return true;
        case CC_LS: *out = ((uint64_t)a <= (uint64_t)b); return true;
        case CC_HI: *out = ((uint64_t)a >  (uint64_t)b); return true;
        case CC_HS: *out = ((uint64_t)a >= (uint64_t)b); return true;
        default: return false;
        }
    case OP_CMP_IMM:
        if (!synth_const_wire_value(n->in0, &a, depth + 1)) return false;
        b = n->imm;
        switch (n->aux) {
        case CC_EQ: *out = (a == b); return true;
        case CC_NE: *out = (a != b); return true;
        case CC_LT: *out = (a <  b); return true;
        case CC_LE: *out = (a <= b); return true;
        case CC_GT: *out = (a >  b); return true;
        case CC_GE: *out = (a >= b); return true;
        case CC_LO: *out = ((uint64_t)a <  (uint64_t)b); return true;
        case CC_LS: *out = ((uint64_t)a <= (uint64_t)b); return true;
        case CC_HI: *out = ((uint64_t)a >  (uint64_t)b); return true;
        case CC_HS: *out = ((uint64_t)a >= (uint64_t)b); return true;
        default: return false;
        }
    default:
        return false;
    }
}

/* PTX induction wires have 64 bits. Narrow unsigned counters need an
 * explicit wrap after each increment and must stay on the generic path. */
static bool cuda_u64_local(const LocalVar *v) {
    return g_cf.target_arch == ARCH_CUDA && v && v->global_idx < 0 && !v->on_stack &&
           v->type.base == TY_U64 && !v->type.ptr_depth && !v->type.is_array &&
           !v->type.volatile_quals && !v->type.atomic_level;
}

/* Both four-way unrollers form 3*step and may advance by 4*step.
 * A large positive stride can be valid for a single scalar iteration. */
static void guard_unroll4_stride(const LocalVar *step, uint32_t remainder) {
    uint16_t stride = read_flop(step->slot);
    uint16_t ok = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT,
                            stride, emit_const_int(0), WIRE_NONE, 0);
    if (step->type.base == TY_I64 || step->type.base == TY_U64) {
        uint16_t fits = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LE,
                                  stride, emit_const_int(INT64_MAX / 4), WIRE_NONE, 0);
        ok = emit_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, ok, fits, WIRE_NONE, 0);
    }
    emit_cond_branch(OP_BRZ, ok, remainder);
}

static void synth_stmt_value(ExprVal *value) {
    if (s_inline_depth == 0) {
        s_pure_stmt_seq++;
        s_pure_stmt_start = g_cf.node_count;
    }
    if (CF_DEBUG) cf_debug_at(cf_token_pos, cur_line());
    CF_CHECK_STACK();
    uint16_t k = peek_kind();
    if (k == TOK_KW_CASE || k == TOK_KW_DEFAULT) {
        /* A true Duff entry jumps into a loop/if body nested inside the
         * switch.  A plain switch inside a loop or if arm (case depth ==
         * switch-entry depth, plus the switch's own frame) is ordinary
         * structured code and must not be tagged. */
        if (s_switch_body && s_cur_core && s_inline_depth == 0 &&
            (s_loop_sp > s_switch_body->loop_sp_at + 1 ||
             s_if_arm_depth > s_switch_body->if_depth_at))
            s_cur_core->duff_label = true;
        do {
            if (!s_switch_body || s_switch_body->next == s_switch_body->end ||
                s_switch_labels[s_switch_body->next].token != cf_token_pos)
                cf_die((int)cur_line(), "case or default label outside switch body");
            const SwitchLabel *label = &s_switch_labels[s_switch_body->next++];
            flush_and_invalidate_flops();
            emit_label(label->label);
            cf_token_pos = label->statement;
            k = peek_kind();
        } while (k == TOK_KW_CASE || k == TOK_KW_DEFAULT);
        if (k == TOK_RBRACE) return;
        if (cf_is_type_start(cf_token_pos) ||
            tok_is_ident_eq(cur_tok(), CF_STR_LIT("__label__"))) { synth_local_decl(); return; }
    }

    /* The break/continue stacks are fixed at 32 entries and none of the eight
     * push sites checked the depth, so a 33rd nested loop or switch wrote past
     * s_break_lbl[]/s_cont_lbl[]/s_loop_is_switch[] into adjacent .bss.  Every
     * push is reached from one of these four statement keywords, and
     * synth_parallel_sites() re-seeds s_loop_sp to 0 before its own push, so
     * checking here covers all eight. */
    if (s_loop_sp >= 32 &&
        (k == TOK_KW_FOR || k == TOK_KW_WHILE || k == TOK_KW_DO || k == TOK_KW_SWITCH))
        cf_die((int)cur_line(), "nested loops/switches exceed %d", 32);

    /* AUDIT[GREEN] OBJC-16 (source): @autoreleasepool drains on return/break/continue; fails on goto */
    if (k == TOK_OBJC_AT && tok_is_ident_eq(cur_tok() + 1, CF_STR_LIT("autoreleasepool"))) {
        cf_token_pos += 2;
        if (peek_kind() != TOK_LBRACE) cf_die(cur_line(), "expected block after @autoreleasepool");
        if (objc_pool_depth == 32) cf_die(cur_line(), "too many nested autorelease pools");
        objc_pools[objc_pool_depth].loop_depth = s_loop_sp;
        objc_pools[objc_pool_depth++].token = objc_call(cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL);
        synth_block(NULL);
        objc_call(cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &objc_pools[--objc_pool_depth].token);
        return;
    }
    if (k == TOK_SEMI) { cf_token_pos++; return; }
    if (k == TOK_LBRACE) { synth_block(NULL); return; }
    const Token *next = cur_tok() + 1;
    if (tok_is_ident_eq(cur_tok(), CF_STR_LIT("__asm__")) ||
        tok_is_ident_eq(cur_tok(), CF_STR_LIT("__asm")) ||
        (tok_is_ident_eq(cur_tok(), CF_STR_LIT("asm")) &&
         (next->kind == TOK_LPAREN || next->kind == TOK_KW_VOLATILE ||
          next->kind == TOK_KW_GOTO || next->kind == TOK_KW_INLINE ||
          tok_is_ident_eq(next, CF_STR_LIT("__volatile__")) ||
          tok_is_ident_eq(next, CF_STR_LIT("__volatile")) ||
          tok_is_ident_eq(next, CF_STR_LIT("__inline__")) ||
          tok_is_ident_eq(next, CF_STR_LIT("__inline")) ||
          tok_is_ident_eq(next, CF_STR_LIT("inline"))))) {
        synth_inline_asm();
        return;
    }

    /* User label: `ident: stmt` */
    if (k == TOK_IDENT && g_cf.tokens[cf_token_pos + 1].kind == TOK_COLON) {
        if (objc_pool_depth) cf_die(cur_line(), "labels inside @autoreleasepool are unsupported");
        CfStr lname = tok_name(cur_tok());
        cf_token_pos += 2;
        flush_and_invalidate_flops();
        UserLabel *ul = get_or_alloc_user_label(lname);
        if (ul->def_node) cf_die((int)cur_line(), "duplicate label '%.*s'", CF_STR_FMT(lname));
        ul->def_node = g_cf.node_count + 1;
        emit_label(ul->lbl_id);
        if (peek_kind() != TOK_RBRACE && peek_kind() != TOK_EOF) {
            /* Propagate the block value: `__out: __ret;` at the end of a
             * statement expression must deliver __ret as its result. */
            synth_stmt_value(value);
        }
        return;
    }

    if (k == TOK_KW_GOTO) {
        if (objc_pool_depth) cf_die(cur_line(), "goto inside @autoreleasepool is unsupported");
        cf_token_pos++;
        if (peek_kind() == TOK_STAR) {
            check_computed_goto_target();
            cf_token_pos++;
            ExprVal address = synth_expr();
            if (!ty_is_ptr_or_arr(address.type)) cf_die((int)cur_line(), "computed goto requires a pointer");
            expect_tok(TOK_SEMI, "';' after computed goto");
            flush_and_invalidate_flops();
            emit_node(OP_JMP_IND, 0, 0, address.wire, WIRE_NONE, WIRE_NONE, 0);
            s_cur_core->label_addresses = 1;
            return;
        }
        if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected label name after goto");
        CfStr lname = tok_name(cur_tok());
        cf_token_pos++;
        expect_tok(TOK_SEMI, "';' after goto");
        uint32_t lid = get_or_alloc_user_label(lname)->lbl_id;
        flush_and_invalidate_flops();
        emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lid);
        return;
    }

    /* return [expr]; (with automatic O(1) self-tail-call optimization!) */
    if (k == TOK_KW_RETURN) {
        cf_token_pos++;
        if (s_inline_depth) {
            if (peek_kind() != TOK_SEMI) {
                ExprVal rv = synth_expr();
                expect_tok(TOK_SEMI, "';' after return");
                uint16_t rw = convert_value(rv.wire, rv.type, s_inline_ret_type);
                write_flop(s_inline_result_slot, rw);
            } else {
                cf_token_pos++;
            }
            emit_cleanup_calls(0);
            flush_and_invalidate_flops();
            emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)s_inline_end_lbl);
            return;
        }
        if (peek_kind() == TOK_SEMI) {
            cf_token_pos++;
            emit_cleanup_calls(0);
            flush_and_invalidate_flops();
            objc_drain_pools(0);
            emit_node(OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
            return;
        }
        /* Check for direct self-tail-call: return <cur_core_name>(args); */
        if (!objc_pool_depth && peek_kind() == TOK_IDENT &&
            tok_is_ident_eq(cur_tok(), symbol_name(SYM_CORE, s_cur_core_id)) &&
            g_cf.tokens[cf_token_pos + 1].kind == TOK_LPAREN &&
            s_cur_core->local_mem_bytes == 0 &&
            !((cf_target_darwin() || cf_target_windows()) && g_cf.target_arch == ARCH_ARM64 &&
              s_cur_core->is_variadic) &&
            !cf_preemptible_function(s_cur_core) && !cf_core_has_quad_abi(s_cur_core) &&
            g_cf.target_arch != ARCH_I8086 && !ty_is_struct(s_cur_core->ret_type)) {
            uint32_t p = cf_token_pos + 2;
            int depth = 1;
            while (g_cf.tokens[p].kind != TOK_EOF && depth > 0) {
                if (g_cf.tokens[p].kind == TOK_LPAREN) depth++;
                else if (g_cf.tokens[p].kind == TOK_RPAREN) depth--;
                p++;
            }
            if (g_cf.tokens[p].kind == TOK_SEMI && synth_self_tail_call()) return;
        }
        ExprVal rv = synth_expr();
        expect_tok(TOK_SEMI, "';' after return");
        uint16_t rw = convert_value(rv.wire, rv.type, s_cur_core->ret_type);
        emit_cleanup_calls(0);
        flush_and_invalidate_flops();
        objc_drain_pools(0);
        emit_node(OP_RET, type_wire_flags(s_cur_core->ret_type), ty_is_quad(s_cur_core->ret_type) ? ARG_QUAD : 0,
                  rw, WIRE_NONE, WIRE_NONE, ty_is_wide_int(s_cur_core->ret_type) ? (int32_t)cf_wide_bytes() : 0);
        return;
    }

    /* if (cond) stmt [else stmt] */
    if (k == TOK_KW_IF) {
        s_if_arm_depth++;
        cf_token_pos++;
        expect_tok(TOK_LPAREN, "'(' after if");
        uint32_t lbl_else, lbl_end;
        if (expr_has_short_circuit(cf_token_pos, TOK_RPAREN)) {
            lbl_else = alloc_label();
            lbl_end = alloc_label();
            synth_branch_false_or(lbl_else);
            expect_tok(TOK_RPAREN, "')' after if condition");
        } else {
            ExprVal cond = synth_expr();
            expect_tok(TOK_RPAREN, "')' after if condition");
            uint16_t cw = to_bool_wire(cond);
            /* Constant condition (sizeof, __builtin_types_compatible_p,
             * IS_ENABLED): synthesize only the taken arm and token-skip
             * the dead one, matching frontend constant folding.  Without
             * this, dead arms emit writes to result flops (and calls to
             * trap symbols) that later passes cannot prove unreachable
             * across the resulting merge (e.g. check_la57_support). */
            {
                int64_t cval = 0;
                if (synth_const_wire_value(cw, &cval, 0)) {
                    bool taken = cval != 0;
                    /* Never skip a dead arm that defines a label: live
                     * code may goto into it (`if (0) { undo: ... }`). */
                    uint32_t dead_lo = 0, dead_hi = 0;
                    if (taken) {
                        uint32_t e = skip_for_body_stmt(cf_token_pos);
                        if (e && g_cf.tokens[e].kind == TOK_KW_ELSE) {
                            dead_lo = e + 1;
                            dead_hi = skip_for_body_stmt(dead_lo);
                        }
                    } else {
                        dead_lo = cf_token_pos;
                        dead_hi = skip_for_body_stmt(dead_lo);
                    }
                    bool dead_has_label = false;
                    for (uint32_t p = dead_lo; dead_hi && p + 1 < dead_hi; p++)
                        if (g_cf.tokens[p].kind == TOK_IDENT &&
                            g_cf.tokens[p + 1].kind == TOK_COLON) {
                            dead_has_label = true;
                            break;
                        }
                    if (!dead_has_label) {
                        if (taken) {
                            s_if_body_depth++; synth_stmt(); s_if_body_depth--;
                            flush_and_invalidate_flops();
                            if (peek_kind() == TOK_KW_ELSE) {
                                cf_token_pos++;
                                uint32_t e = skip_for_body_stmt(cf_token_pos);
                                if (!e) cf_die((int)cur_line(), "expected statement after else");
                                cf_token_pos = e;
                            }
                        } else {
                            uint32_t e = skip_for_body_stmt(cf_token_pos);
                            if (!e) cf_die((int)cur_line(), "expected statement after if");
                            cf_token_pos = e;
                            if (peek_kind() == TOK_KW_ELSE) {
                                cf_token_pos++;
                                s_if_body_depth++; synth_stmt(); s_if_body_depth--;
                                flush_and_invalidate_flops();
                            }
                        }
                        s_if_arm_depth--;
                        return;
                    }
                }
            }
            lbl_else = alloc_label();
            lbl_end = alloc_label();
            emit_cond_branch(OP_BRZ, cw, lbl_else);
        }

        s_if_body_depth++; synth_stmt(); s_if_body_depth--;
        flush_and_invalidate_flops();

        if (peek_kind() == TOK_KW_ELSE) {
            cf_token_pos++;
            emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
            emit_label(lbl_else);
            s_if_body_depth++; synth_stmt(); s_if_body_depth--;
            emit_block_label(lbl_end);
        } else {
            emit_label(lbl_else);
        }
        s_if_arm_depth--;
        return;
    }

    /* while (cond) body — loop-rotated (1 conditional branch per iteration!) */
    if (k == TOK_KW_WHILE) {
        cf_token_pos++;
        uint32_t lbl_top  = alloc_label();
        uint32_t lbl_cont = alloc_label();
        uint32_t lbl_end  = alloc_label();

        expect_tok(TOK_LPAREN, "'(' after while");
        uint32_t cond_pos = cf_token_pos;
        bool sc_cond = expr_has_short_circuit(cond_pos, TOK_RPAREN);
        /* Entry guard: skip loop completely if cond is initially false */
        if (sc_cond) {
            synth_branch_false_or(lbl_end);
            expect_tok(TOK_RPAREN, "')'");
        } else {
            ExprVal cond = synth_expr();
            expect_tok(TOK_RPAREN, "')'");
            uint16_t cw = to_bool_wire(cond);
            emit_cond_branch(OP_BRZ, cw, lbl_end);
        }

        emit_label(lbl_top);
        s_break_lbl[s_loop_sp]       = lbl_end;
        s_cont_lbl[s_loop_sp]        = lbl_cont;
        s_loop_is_switch[s_loop_sp]  = 0;
        s_loop_local_base[s_loop_sp] = (uint16_t)s_local_count;
        s_loop_sp++;
        synth_stmt();
        s_loop_sp--;

        /* Bottom loop test: single conditional back-edge branch! */
        emit_block_label(lbl_cont);
        uint32_t after_body = cf_token_pos;
        cf_token_pos = cond_pos;
        if (sc_cond) {
            synth_branch_true_or(lbl_top);
            cf_token_pos = after_body;
        } else {
            ExprVal cond2 = synth_expr();
            cf_token_pos = after_body;
            uint16_t cw2 = to_bool_wire(cond2);
            emit_cond_branch(OP_BRNZ, cw2, lbl_top);
        }
        emit_label(lbl_end);
        return;
    }

    /* do stmt while (cond); */
    if (k == TOK_KW_DO) {
        cf_token_pos++;
        uint32_t lbl_top  = alloc_label();
        uint32_t lbl_cond = alloc_label();
        uint32_t lbl_end  = alloc_label();
        emit_block_label(lbl_top);

        s_break_lbl[s_loop_sp]       = lbl_end;
        s_cont_lbl[s_loop_sp]        = lbl_cond;
        s_loop_is_switch[s_loop_sp]  = 0;
        s_loop_local_base[s_loop_sp] = (uint16_t)s_local_count;
        s_loop_sp++;
        synth_stmt();
        s_loop_sp--;

        emit_block_label(lbl_cond);
        expect_tok(TOK_KW_WHILE, "'while' after do body");
        expect_tok(TOK_LPAREN, "'('");
        if (expr_has_short_circuit(cf_token_pos, TOK_RPAREN)) {
            synth_branch_true_or(lbl_top);
            expect_tok(TOK_RPAREN, "')'");
            expect_tok(TOK_SEMI, "';'");
        } else {
            ExprVal cond = synth_expr();
            expect_tok(TOK_RPAREN, "')'");
            expect_tok(TOK_SEMI, "';'");
            uint16_t cw = to_bool_wire(cond);
            emit_cond_branch(OP_BRNZ, cw, lbl_top);
        }
        emit_label(lbl_end);
        return;
    }

    /* for (init; cond; step) body — loop-rotated + general counted-loop unrolling! */
    if (k == TOK_KW_FOR) {
        ParReport *report = par_begin_report();
        int par_unroll_lanes = g_cf.par_threads;
        LocalVar *iv_loc = NULL, *bound_loc = NULL;
        CfStr iv_name = {0};
        int64_t init_c0 = 0, step_c = 0, bound_c = 0;
        bool bound_is_const = false, par_eligible = false, dynamic_start = false;

        cf_token_pos++;
        uint32_t prev_locals = s_local_count;
        expect_tok(TOK_LPAREN, "'(' after for");
        /* Record init token range and synthesize init */
        uint32_t init_start = cf_token_pos;
        if (peek_kind() == TOK_SEMI) {
            cf_token_pos++;
        } else if (cf_is_type_start(cf_token_pos)) {
            /* The iteration statement is its own scope: `int i;` followed by
             * `for (int i = ...)` is legal shadowing.  The body block gets a
             * nested scope of its own from synth_block(). */
            uint32_t outer_scope = s_scope_current;
            s_scope_current = ++s_scope_next;
            synth_local_decl();
            s_scope_current = outer_scope;
        } else {
            synth_expr();
            expect_tok(TOK_SEMI, "';' in for init");
        }

        uint32_t cond_pos = cf_token_pos;
        uint32_t cond_end = for_clause_end(cond_pos, TOK_SEMI);
        uint32_t step_pos = cond_end + (g_cf.tokens[cond_end].kind == TOK_SEMI);
        uint32_t step_end = for_clause_end(step_pos, TOK_RPAREN);
        uint32_t body_pos = (g_cf.tokens[step_end].kind == TOK_RPAREN) ? step_end + 1 : step_end;
        uint32_t body_end = (body_pos > step_end) ? skip_for_body_stmt(body_pos) : 0;

        /* Find the counter from the increment, including reversed comparisons. */
        const Token *step = &g_cf.tokens[step_pos];
        const Token *left = &g_cf.tokens[cond_pos], *right = left;
        uint16_t cond_kind = 0;
        /* Fab wraps range bounds in parentheses. Match the same single
         * operand without changing the tokens used by the general loop. */
        TokRange rhs = {cond_pos + 2, cond_end};
        if (cond_end - cond_pos >= 5) rhs = tok_strip_parens(rhs);
        if (rhs.e == rhs.s + 1) {
            right = &g_cf.tokens[rhs.s];
            cond_kind = left[1].kind;
            const Token *counter = step + (step->kind == TOK_INC || step->kind == TOK_DEC);
            if (counter->kind == TOK_IDENT && tok_is_ident_eq(right, tok_name(counter))) {
                left = right;
                right = &g_cf.tokens[cond_pos];
                if (cond_kind == TOK_GT) cond_kind = TOK_LT;
                else if (cond_kind == TOK_GE) cond_kind = TOK_LE;
                else if (cond_kind == TOK_LT) cond_kind = TOK_GT;
                else if (cond_kind == TOK_LE) cond_kind = TOK_GE;
            }
        }
        bool cond_ne = cond_kind == TOK_NE, inclusive = cond_kind == TOK_LE || cond_kind == TOK_GE;
        bool descending = cond_kind == TOK_GT || cond_kind == TOK_GE;
        if (body_end > body_pos && left->kind == TOK_IDENT &&
            (cond_kind == TOK_LT || cond_ne || ((inclusive || descending) && g_cf.par_threads)) &&
            s_cur_core->num_locals + 4 < MAX_LOCALS && g_cf.node_count + 1024 < MAX_NODES) {
            iv_name = tok_name(left);
            int iv_idx = cf_synth_find_local(iv_name);
            iv_loc = (iv_idx >= 0) ? &s_locals[iv_idx] : NULL;

            bool bound_is_var = false;
            CfStr bound_name = {0};
            if (right->kind == TOK_INT) {
                bound_is_const = true;
                bound_c = right->val;
            } else if (right->kind == TOK_IDENT) {
                bound_name = tok_name(right);
                int b_idx = cf_synth_find_local(bound_name);
                bound_loc = (b_idx >= 0) ? &s_locals[b_idx] : NULL;
                /* Counted loops must preserve the usual arithmetic conversions. */
                if (iv_loc && bound_loc && ty_is_unsigned(iv_loc->type) != ty_is_unsigned(bound_loc->type))
                    goto generic_for;
                if (is_unroll_int_var(bound_loc) && bound_loc != iv_loc) bound_is_var = true;
            }

            bool cuda_u64 = cuda_u64_local(iv_loc) && cuda_u64_local(bound_loc) &&
                            iv_loc != bound_loc && cond_kind == TOK_LT;
            if (cuda_u64) bound_is_var = true;
            bool step_is_const = false, step_is_var = false;
            CfStr step_name = {0};
            LocalVar *step_loc = NULL;
            uint32_t step_len = step_end - step_pos;
            bool starts_iv = tok_is_ident_eq(step, iv_name);
            uint16_t op = step_len == 2 ? step[starts_iv ? 1 : 0].kind : 0;
            if (step_len == 2 && (starts_iv || tok_is_ident_eq(step+1, iv_name)) &&
                (op == TOK_INC || op == TOK_DEC)) {
                step_c = op == TOK_INC ? 1 : -1;
            } else if (starts_iv && step_len == 3 &&
                       (step[1].kind == TOK_PLUSEQ || step[1].kind == TOK_MINUSEQ)) {
                if (step[2].kind == TOK_INT && step[2].val > 0) {
                    step_c = step[1].kind == TOK_PLUSEQ ? step[2].val : -step[2].val;
                } else if (step[1].kind == TOK_PLUSEQ && step[2].kind == TOK_IDENT) {
                    step_name = tok_name(step+2);
                    int id = cf_synth_find_local(step_name);
                    step_loc = id >= 0 ? &s_locals[id] : NULL;
                    step_is_var = (is_unroll_int_var(step_loc) || (cuda_u64 && cuda_u64_local(step_loc))) &&
                                  step_loc != iv_loc;
                }
            } else if (starts_iv && step_len == 5 && step[1].kind == TOK_ASSIGN &&
                       tok_is_ident_eq(step+2, iv_name) && step[4].kind == TOK_INT && step[4].val > 0) {
                if (step[3].kind == TOK_PLUS) step_c = step[4].val;
                if (step[3].kind == TOK_MINUS) step_c = -step[4].val;
            }
            step_is_const = step_c != 0 && step_c >= -INT32_MAX && step_c <= INT32_MAX;
            if ((step_c < 0) != descending && !cond_ne) goto generic_for;

            bool has_nested, has_ctrl, has_cont, has_branch, has_call, has_decl, has_jump;
            scan_for_body_features(body_pos, body_end,
                                   &has_nested, &has_ctrl, &has_cont,
                                   &has_branch, &has_call, &has_decl, &has_jump);

            bool stable = (is_unroll_int_var(iv_loc) || cuda_u64) &&
                          !ident_modified_in_tokens(body_pos, body_end, iv_name) &&
                          (!bound_is_var || !ident_modified_in_tokens(body_pos, body_end, bound_name)) &&
                          (!step_is_var || !ident_modified_in_tokens(body_pos, body_end, step_name));
            bool iv_ok_nested = stable && !has_jump;
            bool iv_ok = iv_ok_nested && !has_nested && !(s_par_body && s_par_body->narrays);
            bool const_init_match = for_constant_init(init_start, cond_pos, iv_name, &init_c0);
            uint32_t body_len = body_end - body_pos;
            dynamic_start = !const_init_match && stable &&
                            iv_loc >= &s_locals[prev_locals] && s_var_wire[iv_loc->slot] != WIRE_NONE;
            /* `!=` counts like an ordered test only when the step lands on the bound. */
            bool ne_exact = !cond_ne ||
                (const_init_match && bound_is_const && step_is_const &&
                 init_c0 >= 0 && init_c0 <= INT32_MAX && bound_c >= 0 && bound_c <= INT32_MAX &&
                 (bound_c - init_c0) % step_c == 0 && (bound_c - init_c0) / step_c >= 0);
            if (cond_ne) descending = step_c < 0;
            par_eligible = ne_exact && iv_ok_nested && (const_init_match || dynamic_start) && step_is_const &&
                           (bound_is_const || bound_is_var);
            if (inclusive || descending) goto generic_for;
            uint32_t in_s = body_pos, in_e = body_end;
            if (body_len >= 2 && g_cf.tokens[in_s].kind == TOK_LBRACE &&
                g_cf.tokens[in_e-1].kind == TOK_RBRACE) {
                in_s++;
                in_e--;
            }

            /* Masked blit (V8): a ternary byte select inside a pointer-walk
             * loop.  Its body is too branchy for the templates below, so it
             * gets its own matcher first.  The ternary's ':' trips the
             * has_jump label heuristic, and the exact body match below is a
             * stronger check than that heuristic anyway. */
            if (has_branch && !has_ctrl && !has_call && !has_decl &&
                stable && !has_nested && step_is_const && step_c == 1 && const_init_match &&
                (!cond_ne || init_c0 == 0) &&
                (bound_is_const || bound_is_var)) {
                if (try_synth_simd_blit(in_s, in_e, body_pos, iv_loc,
                                        bound_is_const, bound_c, bound_loc)) {
                    cf_token_pos = body_end;
                    emit_cleanup_calls(prev_locals);
                    s_local_count = prev_locals;
                    return;
                }
            }

            /* Only the blit above accepts a runtime `!=` bound: counting up from
             * zero, a negative one could be reached only by signed overflow. */
            if (cond_ne) goto generic_for;

            bool guarded_sum = false;
            if (!s_par_body && step_is_const && step_c == 1 &&
                try_synth_range_sum(in_s, in_e, iv_loc, right, bound_loc, &guarded_sum)) {
                if (guarded_sum) goto generic_for;
                cf_token_pos = body_end;
                emit_cleanup_calls(prev_locals);
                s_local_count = prev_locals;
                return;
            }

            /* SIMD before unroll.  Both paths are profitable, but unrolling
             * destroys the loop the vectorizer needs, and one 2-lane iteration
             * is cheaper than the equivalent unrolled scalar bodies.  Without
             * this ordering a 3-trip integrator loop - the shape that dominates
             * N-body kernels - is always unrolled and never vectorised. */
            /* Allow up to four parenthesized scaled rows with offsets. */
            bool simd_iv = iv_ok && (bound_is_const || bound_is_var);
            if (!simd_iv && is_unsigned_simd_count(iv_loc, bound_is_const, bound_c, bound_loc))
                simd_iv = !has_jump && !has_nested && !(s_par_body && s_par_body->narrays) &&
                          !ident_modified_in_tokens(body_pos, body_end, iv_name) &&
                          (bound_is_const || !ident_modified_in_tokens(body_pos, body_end, bound_name));
            /* A scoped floating temporary is legal only for the complete
             * two-statement row pattern recognized by the SIMD pass. */
            bool row_temp = body_pos < in_s && in_s < in_e &&
                (g_cf.tokens[in_s].kind == TOK_KW_FLOAT || g_cf.tokens[in_s].kind == TOK_KW_DOUBLE);
            if (simd_iv && !has_branch && !has_ctrl && !has_call && (!has_decl || row_temp) &&
                body_len <= (row_temp ? 35u : 80u) &&
                step_is_const && step_c == 1) {
                if (try_synth_simd_for(in_s, in_e, body_pos, iv_name, iv_loc,
                                       bound_is_const, bound_c, bound_loc)) {
                    cf_token_pos = body_end;
                    emit_cleanup_calls(prev_locals);
                    s_local_count = prev_locals;
                    return;
                }
            }

            /* Case A: Full unroll small constant-trip inner loops (1..4 trips, 5..12 call-free trips
             * within size budget, or tiny 1..4-trip call-free nested loops like 3x3/3-body). */
            if ((iv_ok || (iv_ok_nested && has_nested)) &&
                const_init_match && bound_is_const && step_is_const && step_c > 0 &&
                bound_c > init_c0 && body_len <= 160) {
                int64_t trips = (bound_c - init_c0 + step_c - 1) / step_c;
                bool full_unroll_ok =
                    (iv_ok && trips >= 1 && trips <= 4) ||
                    (iv_ok && trips >= 5 && trips <= 12 && !has_call &&
                     (uint64_t)trips * (uint64_t)body_len <= 420) ||
                    (iv_ok_nested && has_nested && trips >= 1 && trips <= 4 &&
                     body_len <= 160);
                if (full_unroll_ok) {
                    uint32_t lbl_end = alloc_label();
                    uint16_t saved_nloc = s_cur_core->num_locals;
                    uint16_t saved_nif  = s_cur_core->num_int_flops;
                    uint16_t saved_nff  = s_cur_core->num_fp_flops;
                    uint32_t saved_lmem = s_cur_core->local_mem_cursor;

                    for (int64_t t = 0; t < trips; t++) {
                        /* Constant folding may select different branches or SIMD
                         * templates per copy. Keep their slot types independent. */
                        if (t > 0 && !has_branch && !has_nested && s_cur_core->local_mem_cursor == saved_lmem) {
                            for (uint16_t s = saved_nloc; s < s_cur_core->num_locals; s++) {
                                s_var_wire[s]  = WIRE_NONE;
                                s_var_dirty[s] = 0;
                            }
                            s_cur_core->num_locals    = saved_nloc;
                            s_cur_core->num_int_flops = saved_nif;
                            s_cur_core->num_fp_flops  = saved_nff;
                        }
                        write_flop(iv_loc->slot, emit_const_int(init_c0 + t * step_c));
                        uint32_t lbl_iter = alloc_label();
                        s_break_lbl[s_loop_sp]       = lbl_end;
                        s_cont_lbl[s_loop_sp]        = lbl_iter;
                        s_loop_is_switch[s_loop_sp]  = 0;
                        s_loop_local_base[s_loop_sp] = (uint16_t)s_local_count;
                        s_loop_sp++;
                        cf_token_pos = body_pos;
                        synth_stmt();
                        s_loop_sp--;
                        if (has_cont) {
                            emit_block_label(lbl_iter);
                        }
                    }
                    write_flop(iv_loc->slot, emit_const_int(init_c0 + trips * step_c));
                    emit_block_label(lbl_end);

                    cf_token_pos = body_end;
                    emit_cleanup_calls(prev_locals);
                    s_local_count = prev_locals;
                    return;
                }
            }

            /* Zero-trip counted loop: the init and the bound are both folded
             * constants and the init already reaches/passes the bound, so the
             * body never runs.  Emit nothing.  This matters beyond the usual
             * dead-code argument: the residual loop's body still *synthesizes*
             * its indexed array accesses (here `px[j]` with a runtime `j`),
             * and those accesses taint the array's stack base, which stops
             * pass_sroa from promoting the array into Flip-Flops even though
             * the loop can never execute. */
            /* Zero-trip elimination.  The comparison must follow the loop's
             * signedness: an unsigned counter near 2^63 has a bound that is
             * negative as int64, and `init >= bound` must not delete the loop. */
            bool u_range = iv_loc &&
                (iv_loc->type.base == TY_U32 || iv_loc->type.base == TY_U64);
            bool no_trips = u_range ? ((uint64_t)init_c0 >= (uint64_t)bound_c)
                                    : (init_c0 >= bound_c);
            if ((iv_ok || (iv_ok_nested && has_nested)) &&
                const_init_match && bound_is_const && step_is_const && step_c > 0 &&
                no_trips) {
                flush_dirty_flops();
                cf_token_pos = body_end;
                emit_cleanup_calls(prev_locals);
                s_local_count = prev_locals;
                return;
            }

            /* Case B: 4x/2x unroll constant-trip inner loops (e.g. Mandelbrot i < 64, peer scans) */
            if (cf_safe_getenv("CF_UNROLL_DEBUG") && bound_is_const && bound_c >= 1000)
                fprintf(stderr, "[unroll] L%u iv_ok=%d init_match=%d step_const=%d body_len=%u has_call=%d has_cont=%d\n",
                        cur_line(), (int)iv_ok, (int)const_init_match, (int)step_is_const,
                        body_len, (int)has_call, (int)has_cont);
            /* CF_UNROLL2=1 experiments with 2x unrolling of loops Case B refuses:
             * bodies containing nested loops or calls (the 3-Body step loop has
             * both, and the call is inlined later, so the front end cannot know
             * it will disappear).  Capped at 2 so code growth stays bounded. */
            bool unroll_b2 = false;
            if (!(iv_ok && body_len <= 90) && !cf_safe_getenv("CF_NO_UNROLL2") &&
                iv_ok_nested && const_init_match && bound_is_const && step_is_const &&
                step_c > 0 && bound_c > init_c0 && body_len <= 260 &&
                /* Two gates learned by measurement, both needed:
                 *  - a call in the body (it is inlined later and brings the
                 *    div/sqrt with it);
                 *  - a LONG trip count, because unrolling is paid for by many
                 *    iterations.  Without the trip gate this fired on
                 *    Navier-Stokes' 8-trip `it` loop and duplicated the whole
                 *    triple-nested sweep: -43%.  Without the call gate it fired
                 *    on tight arithmetic stencils and bloated them: -41%. */
                has_call) {
                int64_t rtrips = (bound_c - init_c0 + step_c - 1) / step_c;
                if (rtrips >= 1000) unroll_b2 = true;
            }
            if (unroll_b2) {
                unroll_b2 = true;
            }
            if (unroll_b2 ||
                (iv_ok && const_init_match && bound_is_const && step_is_const && step_c > 0 &&
                 bound_c > init_c0 && !has_call && body_len <= 90)) {
                int64_t trips = (bound_c - init_c0 + step_c - 1) / step_c;
                int uf = 0;
                if (!unroll_b2 && trips >= 8 && (trips % 4) == 0 &&
                    init_c0 + trips * step_c == bound_c && body_len <= 80 && !has_cont) {
                    uf = 4;
                } else if (trips >= 8 && (trips % 2) == 0 && init_c0 + trips * step_c == bound_c) {
                    uf = 2;
                }
                if (uf > 0) {
                    uint32_t lbl_top = alloc_label();
                    uint32_t lbl_end = alloc_label();

                    emit_block_label(lbl_top);

                    uint16_t saved_nloc = s_cur_core->num_locals;
                    uint16_t saved_nif  = s_cur_core->num_int_flops;
                    uint16_t saved_nff  = s_cur_core->num_fp_flops;
                    uint32_t saved_lmem = s_cur_core->local_mem_cursor;

                    for (int u = 0; u < uf; u++) {
                        if (u > 0 && !has_branch && !has_nested && s_cur_core->local_mem_cursor == saved_lmem) {
                            /* Reuse block-local Flip-Flop slots across unrolled copies (0 extra regs!) */
                            for (uint16_t s = saved_nloc; s < s_cur_core->num_locals; s++) {
                                s_var_wire[s]  = WIRE_NONE;
                                s_var_dirty[s] = 0;
                            }
                            s_cur_core->num_locals    = saved_nloc;
                            s_cur_core->num_int_flops = saved_nif;
                            s_cur_core->num_fp_flops  = saved_nff;
                        }
                        uint32_t lbl_cont = alloc_label();
                        s_break_lbl[s_loop_sp]       = lbl_end;
                        s_cont_lbl[s_loop_sp]        = lbl_cont;
                        s_loop_is_switch[s_loop_sp]  = 0;
                        s_loop_local_base[s_loop_sp] = (uint16_t)s_local_count;
                        s_loop_sp++;
                        cf_token_pos = body_pos;
                        synth_stmt();
                        s_loop_sp--;
                        if (has_cont) {
                            emit_block_label(lbl_cont);
                        }
                        uint16_t cur = read_flop(iv_loc->slot);
                        uint16_t sw  = emit_const_int(step_c);
                        uint16_t nxt = emit_node(OP_ADD, FLAG_PURE, 0, cur, sw, WIRE_NONE, 0);
                        write_flop(iv_loc->slot, nxt);
                        if (u == uf - 1) {
                            uint16_t bw  = emit_const_int(bound_c);
                            uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, nxt, bw, WIRE_NONE, 0);
                            emit_cond_branch(OP_BRNZ, cmp, lbl_top);
                        }
                    }
                    emit_label(lbl_end);

                    cf_token_pos = body_end;
                    emit_cleanup_calls(prev_locals);
                    s_local_count = prev_locals;
                    return;
                }
            }

            /* Case C0b: V6b shifted-index max/min relaxation (DP updates with a
             * max_int()/min_int() helper, which the other gates exclude). */
            if (!has_nested && !has_ctrl && !has_jump &&
                step_is_const && step_c == 1 && body_len <= 26 &&
                (bound_is_const || bound_is_var)) {
                if (try_synth_simd_shift_max_for(in_s, in_e, body_pos, iv_name, iv_loc,
                                                 bound_is_const, bound_c, bound_loc)) {
                    cf_token_pos = body_end;
                    emit_cleanup_calls(prev_locals);
                    s_local_count = prev_locals;
                    return;
                }
            }

            /* Case C0: 128-bit SIMD Conditional Min/Max Relaxation (Floyd-Warshall, DP, clamping) */
            if (iv_ok && has_branch && !has_ctrl && !has_call &&
                step_is_const && step_c == 1 && body_len <= 36 &&
                (bound_is_const || bound_is_var)) {
                if (try_synth_simd_minmax_for(in_s, in_e, body_pos, iv_name, iv_loc,
                                              bound_is_const, bound_c, bound_loc) ||
                    try_synth_simd_minmax_reduce_for(in_s, in_e, body_pos, iv_name, iv_loc,
                                                     bound_is_const, bound_c, bound_loc)) {
                    cf_token_pos = body_end;
                    emit_cleanup_calls(prev_locals);
                    s_local_count = prev_locals;
                    return;
                }
            }

            /* Case C: Tight branch-free strided inner loops —
             *   C1. 32-byte/iter 64-bit word-wide byte fill (for ptr[i] = val on uint8_t/char*)
             *   C2. 32-byte/iter SWAR 64-bit uint8_t sum reduction (for acc += ptr[i])
             *   C3s. 4x parallel-stride pointer store (for ptr[m] = val with variable step)
             *   C3. General 4x parallel-offset unroll + 1x remainder (SAXPY, dot, arrays, etc.) */
            if (iv_ok && !has_branch && !has_ctrl && !has_call && !has_decl &&
                body_len <= 32 && (bound_is_const || bound_is_var) &&
                (step_is_const || step_is_var) &&
                (!step_is_const || step_c <= 1024)) {

                /* Unwrap optional single-statement { ... } for idiom detection */
                uint32_t in_len = (in_e > in_s) ? (in_e - in_s) : 0;

                /* General 128-bit SIMD Auto-Vectorizer (V1..V5: fill, copy, bitwise/arith, SAXPY, sum/dot) */
                if (step_is_const && step_c == 1 &&
                    try_synth_simd_for(in_s, in_e, body_pos, iv_name, iv_loc,
                                       bound_is_const, bound_c, bound_loc)) {
                    cf_token_pos = body_end;
                    emit_cleanup_calls(prev_locals);
                    s_local_count = prev_locals;
                    return;
                }

                /* Detect C1 / C3s: ptr[iv] = val; on uint8_t* / char* (non-Verilog) */
                if (!cuda_u64 && !(g_cf.cli_flags & CLI_VERILOG) &&
                    s_cur_core->num_locals + 8 < MAX_LOCALS &&
                    (in_len == 6 || in_len == 7) &&
                    g_cf.tokens[in_s].kind == TOK_IDENT &&
                    g_cf.tokens[in_s + 1].kind == TOK_LBRACK &&
                    tok_is_ident_eq(&g_cf.tokens[in_s + 2], iv_name) &&
                    g_cf.tokens[in_s + 3].kind == TOK_RBRACK &&
                    g_cf.tokens[in_s + 4].kind == TOK_ASSIGN &&
                    g_cf.tokens[in_e - 1].kind == TOK_SEMI) {
                    CfStr p_name = tok_name(&g_cf.tokens[in_s]);
                    int p_idx = cf_synth_find_local(p_name);
                    LocalVar *ptr_loc = (p_idx >= 0) ? &s_locals[p_idx] : NULL;
                    bool val_is_c = false, val_is_v = false;
                    int64_t val_c = 0;
                    LocalVar *val_loc = NULL;
                    if (in_len == 6 && g_cf.tokens[in_s + 5].kind == TOK_INT) {
                        val_is_c = true;
                        val_c = g_cf.tokens[in_s + 5].val;
                    } else if (in_len == 7 && g_cf.tokens[in_s + 5].kind == TOK_MINUS &&
                               g_cf.tokens[in_s + 6].kind == TOK_INT) {
                        val_is_c = true;
                        val_c = -g_cf.tokens[in_s + 6].val;
                    } else if (in_len == 6 && g_cf.tokens[in_s + 5].kind == TOK_IDENT) {
                        CfStr v_name = tok_name(&g_cf.tokens[in_s + 5]);
                        int v_idx = cf_synth_find_local(v_name);
                        val_loc = (v_idx >= 0) ? &s_locals[v_idx] : NULL;
                        if (is_unroll_int_var(val_loc) && val_loc != iv_loc) val_is_v = true;
                    }
                    bool ptr_byte = ptr_loc && !ptr_loc->on_stack &&
                                    ptr_loc->type.ptr_depth == 1 && !ptr_loc->type.is_array &&
                                    !ptr_loc->type.volatile_quals &&
                                    (ptr_loc->type.base == TY_U8 || ptr_loc->type.base == TY_I8) &&
                                    ptr_loc != iv_loc && ptr_loc != bound_loc && ptr_loc != step_loc;

                    /* C1: 32-byte/iter 64-bit word-wide byte fill (step == 1) */
                    if (ptr_byte && (val_is_c || val_is_v) && step_is_const && step_c == 1) {
                        int cur_slot = alloc_temp_int_slot();
                        int end_slot = alloc_temp_int_slot();
                        int w64_slot = alloc_temp_int_slot();
                        uint32_t lbl_w32       = alloc_label();
                        uint32_t lbl_rem_check = alloc_label();
                        uint32_t lbl_rem       = alloc_label();
                        uint32_t lbl_end       = alloc_label();

                        uint16_t bw0   = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                        uint16_t k31   = emit_const_int(31);
                        uint16_t lim32 = chunk_bound_limit(bw0, k31, iv_loc, bound_loc);
                        uint16_t iv0   = read_flop(iv_loc->slot);
                        uint16_t c0    = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim32, WIRE_NONE, 0);
                        flush_dirty_flops();
                        emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

                        /* Broadcast byte to 64-bit word, compute cur = ptr + iv, end = ptr + lim32 */
                        uint16_t w64_w;
                        if (val_is_c) {
                            uint64_t b = (uint64_t)((uint8_t)val_c);
                            w64_w = emit_const_int((int64_t)(b * 0x0101010101010101ULL));
                        } else {
                            uint16_t vw   = read_flop(val_loc->slot);
                            uint16_t b8   = emit_node(OP_UXTB, FLAG_PURE | FLAG_NONNEG, 0, vw, WIRE_NONE, WIRE_NONE, 0);
                            uint16_t m01  = emit_const_int((int64_t)0x0101010101010101ULL);
                            w64_w = emit_node(OP_MUL, FLAG_PURE, 0, b8, m01, WIRE_NONE, 0);
                        }
                        uint16_t pw0   = read_flop(ptr_loc->slot);
                        uint16_t cur0  = emit_node(OP_ADD, FLAG_PURE, 0, pw0, iv0, WIRE_NONE, 0);
                        uint16_t end0  = emit_node(OP_ADD, FLAG_PURE, 0, pw0, lim32, WIRE_NONE, 0);
                        emit_node(OP_FFLOP_WR, 0, 0, w64_w, WIRE_NONE, WIRE_NONE, w64_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, cur0,  WIRE_NONE, WIRE_NONE, cur_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, end0,  WIRE_NONE, WIRE_NONE, end_slot);
                        emit_block_label(lbl_w32);
                        {
                            uint16_t cp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cur_slot);
                            uint16_t wv  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, w64_slot);
                            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_I64, 0), cp, WIRE_NONE, wv, 0);
                            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_I64, 0), cp, WIRE_NONE, wv, 8);
                            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_I64, 0), cp, WIRE_NONE, wv, 16);
                            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_I64, 0), cp, WIRE_NONE, wv, 24);
                            uint16_t k32 = emit_const_int(32);
                            uint16_t np  = emit_node(OP_ADD, FLAG_PURE, 0, cp, k32, WIRE_NONE, 0);
                            uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, end_slot);
                            emit_node(OP_FFLOP_WR, 0, 0, np, WIRE_NONE, WIRE_NONE, cur_slot);
                            uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, np, ep, WIRE_NONE, 0);
                            emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_w32);
                        }
                        flush_and_invalidate_flops();
                        /* Restore iv = cur - ptr */
                        {
                            uint16_t cp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cur_slot);
                            uint16_t pw  = read_flop(ptr_loc->slot);
                            uint16_t niv = emit_node(OP_SUB, FLAG_PURE, 0, cp, pw, WIRE_NONE, 0);
                            write_flop(iv_loc->slot, niv);
                        }
                        flush_and_invalidate_flops();

                        /* 1-byte remainder loop */
                        emit_label(lbl_rem_check);
                        {
                            uint16_t iv_r = read_flop(iv_loc->slot);
                            uint16_t bw_r = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                            uint16_t cr   = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv_r, bw_r, WIRE_NONE, 0);
                            emit_cond_branch(OP_BRZ, cr, lbl_end);
                        }
                        emit_label(lbl_rem);
                        cf_token_pos = body_pos;
                        synth_stmt();
                        {
                            uint16_t cur  = read_flop(iv_loc->slot);
                            uint16_t k1   = emit_const_int(1);
                            uint16_t nxt  = emit_node(OP_ADD, FLAG_PURE, 0, cur, k1, WIRE_NONE, 0);
                            write_flop(iv_loc->slot, nxt);
                            uint16_t bw_r = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                            uint16_t cr2  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, nxt, bw_r, WIRE_NONE, 0);
                            emit_cond_branch(OP_BRNZ, cr2, lbl_rem);
                        }
                        emit_label(lbl_end);

                        cf_token_pos = body_end;
                        emit_cleanup_calls(prev_locals);
                        s_local_count = prev_locals;
                        return;
                    }

                    /* C3s: 4x parallel-stride pointer store (strb [cur], [cur+s], [cur+2s], [cur+3s]; cur += 4s) */
                    if (ptr_byte && (val_is_c || val_is_v) && step_is_var) {
                        int cur_slot = alloc_temp_int_slot();
                        int end_slot = alloc_temp_int_slot();
                        int s2_slot  = alloc_temp_int_slot();
                        int s3_slot  = alloc_temp_int_slot();
                        int s4_slot  = alloc_temp_int_slot();
                        uint32_t lbl_u4        = alloc_label();
                        uint32_t lbl_rem_check = alloc_label();
                        uint32_t lbl_rem       = alloc_label();
                        uint32_t lbl_end       = alloc_label();

                        guard_unroll4_stride(step_loc, lbl_rem_check);

                        uint16_t sw1 = read_flop(step_loc->slot);
                        uint16_t s2w = emit_node(OP_ADD, FLAG_PURE, 0, sw1, sw1, WIRE_NONE, 0);
                        uint16_t s3w = emit_node(OP_ADD, FLAG_PURE, 0, s2w, sw1, WIRE_NONE, 0);
                        uint16_t s4w = emit_node(OP_ADD, FLAG_PURE, 0, s2w, s2w, WIRE_NONE, 0);
                        uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                        uint16_t lim4 = chunk_bound_limit(bw0, s3w, iv_loc, bound_loc);
                        uint16_t iv0 = read_flop(iv_loc->slot);
                        uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim4, WIRE_NONE, 0);
                        flush_dirty_flops();
                        emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

                        uint16_t pw0  = read_flop(ptr_loc->slot);
                        uint16_t cur0 = emit_node(OP_ADD, FLAG_PURE, 0, pw0, iv0, WIRE_NONE, 0);
                        uint16_t end0 = emit_node(OP_ADD, FLAG_PURE, 0, pw0, lim4, WIRE_NONE, 0);
                        emit_node(OP_FFLOP_WR, 0, 0, cur0, WIRE_NONE, WIRE_NONE, cur_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, end0, WIRE_NONE, WIRE_NONE, end_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, s2w,  WIRE_NONE, WIRE_NONE, s2_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, s3w,  WIRE_NONE, WIRE_NONE, s3_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, s4w,  WIRE_NONE, WIRE_NONE, s4_slot);
                        emit_block_label(lbl_u4);
                        {
                            uint16_t cp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cur_slot);
                            uint16_t s1 = read_flop(step_loc->slot);
                            uint16_t s2 = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, s2_slot);
                            uint16_t s3 = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, s3_slot);
                            uint16_t s4 = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, s4_slot);
                            uint16_t v0 = val_is_c ? emit_const_int(val_c) : read_flop(val_loc->slot);
                            uint16_t v1 = val_is_c ? emit_const_int(val_c) : v0;
                            uint16_t v2 = val_is_c ? emit_const_int(val_c) : v0;
                            uint16_t v3 = val_is_c ? emit_const_int(val_c) : v0;
                            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_U8, 0), cp, WIRE_NONE, v0, 0);
                            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_U8, 0), cp, s1,        v1, 0);
                            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_U8, 0), cp, s2,        v2, 0);
                            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_U8, 0), cp, s3,        v3, 0);
                            uint16_t np  = emit_node(OP_ADD, FLAG_PURE, 0, cp, s4, WIRE_NONE, 0);
                            uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, end_slot);
                            emit_node(OP_FFLOP_WR, 0, 0, np, WIRE_NONE, WIRE_NONE, cur_slot);
                            uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, np, ep, WIRE_NONE, 0);
                            emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_u4);
                        }
                        flush_and_invalidate_flops();
                        {
                            uint16_t cp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cur_slot);
                            uint16_t pw  = read_flop(ptr_loc->slot);
                            uint16_t niv = emit_node(OP_SUB, FLAG_PURE, 0, cp, pw, WIRE_NONE, 0);
                            write_flop(iv_loc->slot, niv);
                        }
                        flush_and_invalidate_flops();

                        /* 1x remainder loop */
                        emit_label(lbl_rem_check);
                        {
                            uint16_t iv_r = read_flop(iv_loc->slot);
                            uint16_t bw_r = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                            uint16_t cr   = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv_r, bw_r, WIRE_NONE, 0);
                            emit_cond_branch(OP_BRZ, cr, lbl_end);
                        }
                        emit_label(lbl_rem);
                        cf_token_pos = body_pos;
                        synth_stmt();
                        {
                            uint16_t cur  = read_flop(iv_loc->slot);
                            uint16_t sw   = read_flop(step_loc->slot);
                            uint16_t nxt  = emit_node(OP_ADD, FLAG_PURE, 0, cur, sw, WIRE_NONE, 0);
                            write_flop(iv_loc->slot, nxt);
                            uint16_t bw_r = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                            uint16_t cr2  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, nxt, bw_r, WIRE_NONE, 0);
                            emit_cond_branch(OP_BRNZ, cr2, lbl_rem);
                        }
                        emit_label(lbl_end);

                        cf_token_pos = body_end;
                        emit_cleanup_calls(prev_locals);
                        s_local_count = prev_locals;
                        return;
                    }
                }

                /* Detect C2: 32-byte/iter SWAR 64-bit uint8_t sum reduction: acc += ptr[iv]; */
                if (!(g_cf.cli_flags & CLI_VERILOG) &&
                    step_is_const && step_c == 1 &&
                    s_cur_core->num_locals + 6 < MAX_LOCALS &&
                    in_len == 7 &&
                    g_cf.tokens[in_s].kind == TOK_IDENT &&
                    g_cf.tokens[in_s + 1].kind == TOK_PLUSEQ &&
                    g_cf.tokens[in_s + 2].kind == TOK_IDENT &&
                    g_cf.tokens[in_s + 3].kind == TOK_LBRACK &&
                    tok_is_ident_eq(&g_cf.tokens[in_s + 4], iv_name) &&
                    g_cf.tokens[in_s + 5].kind == TOK_RBRACK &&
                    g_cf.tokens[in_s + 6].kind == TOK_SEMI) {
                    CfStr a_name = tok_name(&g_cf.tokens[in_s]);
                    CfStr p_name = tok_name(&g_cf.tokens[in_s + 2]);
                    int a_idx = cf_synth_find_local(a_name);
                    int p_idx = cf_synth_find_local(p_name);
                    LocalVar *acc_loc = (a_idx >= 0) ? &s_locals[a_idx] : NULL;
                    LocalVar *ptr_loc = (p_idx >= 0) ? &s_locals[p_idx] : NULL;
                    bool acc_ok = acc_loc && !acc_loc->on_stack &&
                                  acc_loc->type.ptr_depth == 0 && !acc_loc->type.is_array &&
                                  (acc_loc->type.base == TY_I64 || acc_loc->type.base == TY_U64 ||
                                   acc_loc->type.base == TY_I32) &&
                                  acc_loc != iv_loc && acc_loc != bound_loc;
                    bool ptr_u8 = ptr_loc && !ptr_loc->on_stack &&
                                  ptr_loc->type.ptr_depth == 1 && !ptr_loc->type.is_array &&
                                  !ptr_loc->type.volatile_quals &&
                                  ptr_loc->type.base == TY_U8 &&
                                  ptr_loc != iv_loc && ptr_loc != bound_loc;
                    if (acc_ok && ptr_u8) {
                        int cur_slot  = alloc_temp_int_slot();
                        int end_slot  = alloc_temp_int_slot();
                        int mask_slot = alloc_temp_int_slot();
                        int mul1_slot = alloc_temp_int_slot();
                        uint32_t lbl_s32       = alloc_label();
                        uint32_t lbl_rem_check = alloc_label();
                        uint32_t lbl_rem       = alloc_label();
                        uint32_t lbl_end       = alloc_label();

                        uint16_t bw0   = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                        uint16_t k31   = emit_const_int(31);
                        uint16_t lim32 = chunk_bound_limit(bw0, k31, iv_loc, bound_loc);
                        uint16_t iv0   = read_flop(iv_loc->slot);
                        uint16_t c0    = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim32, WIRE_NONE, 0);
                        flush_dirty_flops();
                        emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

                        uint16_t pw0   = read_flop(ptr_loc->slot);
                        uint16_t cur0  = emit_node(OP_ADD, FLAG_PURE, 0, pw0, iv0, WIRE_NONE, 0);
                        uint16_t end0  = emit_node(OP_ADD, FLAG_PURE, 0, pw0, lim32, WIRE_NONE, 0);
                        uint16_t m00ff = emit_const_int((int64_t)0x00FF00FF00FF00FFULL);
                        uint16_t m0001 = emit_const_int((int64_t)0x0001000100010001ULL);
                        emit_node(OP_FFLOP_WR, 0, 0, cur0,  WIRE_NONE, WIRE_NONE, cur_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, end0,  WIRE_NONE, WIRE_NONE, end_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, m00ff, WIRE_NONE, WIRE_NONE, mask_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, m0001, WIRE_NONE, WIRE_NONE, mul1_slot);
                        emit_block_label(lbl_s32);
                        {
                            uint16_t cp   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cur_slot);
                            uint16_t msk  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, mask_slot);
                            uint16_t sum  = WIRE_NONE;
                            for (int b = 0; b < 4; b++) {
                                uint16_t w  = emit_node(OP_MEM_LD, FLAG_PURE, MEM_AUX(MEM_I64, 0),
                                                        cp, WIRE_NONE, WIRE_NONE, b * 8);
                                uint16_t lo = emit_node(OP_AND, FLAG_PURE, 0, w, msk, WIRE_NONE, 0);
                                uint16_t hi = emit_node(OP_LSR_IMM, FLAG_PURE, 8, w, WIRE_NONE, WIRE_NONE, 0);
                                hi          = emit_node(OP_AND, FLAG_PURE, 0, hi, msk, WIRE_NONE, 0);
                                uint16_t pr = emit_node(OP_ADD, FLAG_PURE, 0, lo, hi, WIRE_NONE, 0);
                                sum = (sum == WIRE_NONE) ? pr : emit_node(OP_ADD, FLAG_PURE, 0, sum, pr, WIRE_NONE, 0);
                            }
                            /* Exact horizontal sum of 4x16-bit lanes (max 32*255 = 8160 < 65535) */
                            uint16_t mul1 = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, mul1_slot);
                            uint16_t prod = emit_node(OP_MUL, FLAG_PURE, 0, sum, mul1, WIRE_NONE, 0);
                            uint16_t hsum = emit_node(OP_LSR_IMM, FLAG_PURE | FLAG_NONNEG, 48, prod, WIRE_NONE, WIRE_NONE, 0);
                            uint16_t acc0 = read_flop(acc_loc->slot);
                            uint16_t acc1 = emit_node(OP_ADD, FLAG_PURE, 0, acc0, hsum, WIRE_NONE, 0);
                            write_flop(acc_loc->slot, acc1);
                            uint16_t k32  = emit_const_int(32);
                            uint16_t np   = emit_node(OP_ADD, FLAG_PURE, 0, cp, k32, WIRE_NONE, 0);
                            uint16_t ep   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, end_slot);
                            emit_node(OP_FFLOP_WR, 0, 0, np, WIRE_NONE, WIRE_NONE, cur_slot);
                            uint16_t cmp  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, np, ep, WIRE_NONE, 0);
                            emit_cond_branch(OP_BRNZ, cmp, lbl_s32);
                        }
                        {
                            uint16_t cp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cur_slot);
                            uint16_t pw  = read_flop(ptr_loc->slot);
                            uint16_t niv = emit_node(OP_SUB, FLAG_PURE, 0, cp, pw, WIRE_NONE, 0);
                            write_flop(iv_loc->slot, niv);
                        }
                        flush_and_invalidate_flops();

                        /* 1-byte remainder loop */
                        emit_label(lbl_rem_check);
                        {
                            uint16_t iv_r = read_flop(iv_loc->slot);
                            uint16_t bw_r = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                            uint16_t cr   = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv_r, bw_r, WIRE_NONE, 0);
                            emit_cond_branch(OP_BRZ, cr, lbl_end);
                        }
                        emit_label(lbl_rem);
                        cf_token_pos = body_pos;
                        synth_stmt();
                        {
                            uint16_t cur  = read_flop(iv_loc->slot);
                            uint16_t k1   = emit_const_int(1);
                            uint16_t nxt  = emit_node(OP_ADD, FLAG_PURE, 0, cur, k1, WIRE_NONE, 0);
                            write_flop(iv_loc->slot, nxt);
                            uint16_t bw_r = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                            uint16_t cr2  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, nxt, bw_r, WIRE_NONE, 0);
                            emit_cond_branch(OP_BRNZ, cr2, lbl_rem);
                        }
                        emit_label(lbl_end);

                        cf_token_pos = body_end;
                        emit_cleanup_calls(prev_locals);
                        s_local_count = prev_locals;
                        return;
                    }
                }

                /* Prefer SIMD first, then independent reductions, then scalar unrolling. */
                if (par_eligible && g_cf.par_threads && !s_in_par_synth &&
                    try_synth_parallel_for(body_pos, body_end, iv_name, iv_loc,
                                           bound_is_const, bound_c, bound_loc, init_c0, step_c,
                                           inclusive, dynamic_start, prev_locals, true)) {
                    if (report) report->site = &s_par_sites[s_par_site_count-1];
                    cf_token_pos = body_end;
                    emit_cleanup_calls(prev_locals);
                    s_local_count = prev_locals;
                    return;
                }

                /* General C3: 4x parallel-offset unroll + 1x remainder (SAXPY, dot, general loops) */
                int lim4_slot = alloc_temp_int_slot();

                uint32_t lbl_u4        = alloc_label();
                uint32_t lbl_rem_check = alloc_label();
                uint32_t lbl_rem       = alloc_label();
                uint32_t lbl_end       = alloc_label();

                /* An unsigned counter needs unsigned compares below, and the
                 * 4x block may only be entered when at least four iterations
                 * remain: with bound < 3*step, bound - 3*step wraps and the
                 * unsigned entry test would wrongly enter it. On PTX
                 * chunk_bound_limit clamps underflow to zero, and the
                 * stride guard checks dynamic steps before multiplying. */
                bool u_iv = iv_loc &&
                    (iv_loc->type.base == TY_U32 || iv_loc->type.base == TY_U64);
                if (u_iv && !cuda_u64 && !(bound_is_const && step_is_const &&
                              (uint64_t)bound_c >= (uint64_t)(3 * step_c)))
                    goto c3_remainder;

                /* Compute the last safe start for a four-iteration chunk. */
                uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                uint16_t lim4_w;
                if (step_is_const) {
                    uint16_t s3 = emit_const_int(3 * step_c);
                    lim4_w = chunk_bound_limit(bw0, s3, iv_loc, bound_loc);
                } else {
                    guard_unroll4_stride(step_loc, lbl_rem_check);
                    uint16_t sw1 = read_flop(step_loc->slot);
                    uint16_t k3  = emit_const_int(3);
                    uint16_t s3  = emit_node(OP_MUL, FLAG_PURE, 0, sw1, k3, WIRE_NONE, 0);
                    uint16_t bw1 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                    lim4_w = chunk_bound_limit(bw1, s3, iv_loc, bound_loc);
                }
                emit_node(OP_FFLOP_WR, 0, 0, lim4_w, WIRE_NONE, WIRE_NONE, lim4_slot);

                /* Entry check for 4x unrolled loop: if (iv < lim4) */
                {
                    uint16_t iv0 = read_flop(iv_loc->slot);
                    uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, iv_cmp_cc(iv_loc), iv0, lim4_w, WIRE_NONE, 0);
                    emit_cond_branch(OP_BRZ, c0, lbl_rem_check);
                }
                emit_label(lbl_u4);

                if (step_is_const) {
                    /* Parallel constant offsets iv0 + k*step_c -> 1-cycle loop-carried latency on iv! */
                    uint16_t iv_base = read_flop(iv_loc->slot);
                    for (int u = 0; u < 4; u++) {
                        if (u > 0) {
                            uint16_t ku = emit_const_int((int64_t)u * step_c);
                            uint16_t wu = emit_node(OP_ADD, FLAG_PURE, 0, iv_base, ku, WIRE_NONE, 0);
                            write_flop(iv_loc->slot, wu);
                        }
                        cf_token_pos = body_pos;
                        synth_stmt();
                    }
                    uint16_t k4  = emit_const_int(4 * step_c);
                    uint16_t nxt = emit_node(OP_ADD, FLAG_PURE, 0, iv_base, k4, WIRE_NONE, 0);
                    write_flop(iv_loc->slot, nxt);
                } else {
                    for (int u = 0; u < 4; u++) {
                        cf_token_pos = body_pos;
                        synth_stmt();
                        uint16_t cur = read_flop(iv_loc->slot);
                        uint16_t sw  = read_flop(step_loc->slot);
                        uint16_t nxt = emit_node(OP_ADD, FLAG_PURE, 0, cur, sw, WIRE_NONE, 0);
                        write_flop(iv_loc->slot, nxt);
                    }
                }
                {
                    uint16_t iv_u = read_flop(iv_loc->slot);
                    uint16_t l4   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, lim4_slot);
                    uint16_t cu   = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, iv_cmp_cc(iv_loc), iv_u, l4, WIRE_NONE, 0);
                    emit_cond_branch(OP_BRNZ, cu, lbl_u4);
                }

            c3_remainder:
                /* 1x Remainder loop: while (iv < bound) */
                emit_label(lbl_rem_check);
                {
                    uint16_t iv_r = read_flop(iv_loc->slot);
                    uint16_t bw_r = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                    uint16_t cr   = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, iv_cmp_cc(iv_loc), iv_r, bw_r, WIRE_NONE, 0);
                    emit_cond_branch(OP_BRZ, cr, lbl_end);
                }
                emit_label(lbl_rem);
                cf_token_pos = body_pos;
                synth_stmt();
                {
                    uint16_t cur = read_flop(iv_loc->slot);
                    uint16_t sw  = step_is_const ? emit_const_int(step_c) : read_flop(step_loc->slot);
                    uint16_t nxt = emit_node(OP_ADD, FLAG_PURE, 0, cur, sw, WIRE_NONE, 0);
                    write_flop(iv_loc->slot, nxt);
                    uint16_t bw_r = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                    uint16_t cr2  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, iv_cmp_cc(iv_loc), nxt, bw_r, WIRE_NONE, 0);
                    emit_cond_branch(OP_BRNZ, cr2, lbl_rem);
                }
                emit_label(lbl_end);

                cf_token_pos = body_end;
                emit_cleanup_calls(prev_locals);
                s_local_count = prev_locals;
                return;
            }
        }

generic_for: ;
        uint32_t lbl_top  = alloc_label();
        uint32_t lbl_step = alloc_label();
        uint32_t lbl_end  = alloc_label();

        uint16_t hls_unroll_uf = 0;
        if ((g_cf.cli_flags & CLI_VERILOG) &&
            cf_hls_pragma_take(cur_line(), CF_HLS_PRAGMA_UNROLL, &hls_unroll_uf) &&
            hls_unroll_uf > 1) {
            par_unroll_lanes = (int)hls_unroll_uf;
        }

        /* RTL / explicit spatial unroll: N datapath lanes in one FSM state. */
        if (par_eligible && !inclusive && !descending && !dynamic_start && (g_cf.par_threads > 1 || hls_unroll_uf > 1) && par_unroll_lanes > 0 &&
            !(g_cf.cli_flags & CLI_BARE_METAL) &&
            ((g_cf.cli_flags & CLI_VERILOG) || g_cf.par_unroll) &&
            try_synth_unroll_for(body_pos, body_end, iv_loc,
                                 bound_is_const, bound_c, bound_loc,
                                 step_c, par_unroll_lanes)) {
            emit_cleanup_calls(prev_locals);
            s_local_count = prev_locals;
            return;
        }

        /* Range products use a native 64-bit word. Cross targets must not
         * gain a dependency on the host dispatcher. */
        if (!par_eligible) s_par_reject = "unsupported loop form";
        else if (try_synth_parallel_for(body_pos, body_end, iv_name, iv_loc,
                                   bound_is_const, bound_c, bound_loc,
                                   init_c0, step_c, inclusive, dynamic_start, prev_locals, false)) {
            if (report) report->site = &s_par_sites[s_par_site_count-1];
            cf_token_pos = body_end;
            emit_cleanup_calls(prev_locals);
            s_local_count = prev_locals;
            return;
        }

        if (report) report->reason = s_par_reject;

        /* Entry guard */
        bool has_cond = (peek_kind() != TOK_SEMI);
        bool sc_cond  = has_cond && expr_has_short_circuit(cond_pos, TOK_SEMI);
        if (has_cond) {
            if (sc_cond) {
                synth_branch_false_or(lbl_end);
            } else {
                ExprVal cond = synth_expr();
                uint16_t cw = to_bool_wire(cond);
                flush_dirty_flops();
                emit_node(OP_BRZ, 0, 0, cw, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
            }
        }
        expect_tok(TOK_SEMI, "';' in for cond");
        emit_block_label(lbl_top);

        bool has_step = step_pos != step_end;
        cf_token_pos = step_end;
        expect_tok(TOK_RPAREN, "')' in for");

        s_break_lbl[s_loop_sp]       = lbl_end;
        s_cont_lbl[s_loop_sp]        = lbl_step;
        s_loop_is_switch[s_loop_sp]  = 0;
        s_loop_local_base[s_loop_sp] = (uint16_t)s_local_count;
        s_loop_sp++;
        uint32_t inner_first = g_cf.node_count;
        synth_stmt();
        if (s_par_body && par_eligible && !dynamic_start && iv_loc->type.base == TY_I32)
            par_inner_range(iv_loc->slot, inner_first, init_c0, step_c,
                            bound_is_const, bound_c, bound_loc, inclusive);
        s_loop_sp--;

        emit_block_label(lbl_step);
        uint32_t after_body = cf_token_pos;
        if (has_step) {
            cf_token_pos = step_pos;
            synth_expr();
        }
        if (has_cond) {
            cf_token_pos = cond_pos;
            if (sc_cond) {
                synth_branch_true_or(lbl_top);
            } else {
                ExprVal cond2 = synth_expr();
                uint16_t cw2 = to_bool_wire(cond2);
                emit_cond_branch(OP_BRNZ, cw2, lbl_top);
            }
        } else {
            flush_and_invalidate_flops();
            emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl_top);
        }
        cf_token_pos = after_body;
        emit_label(lbl_end);

        emit_cleanup_calls(prev_locals);
        s_local_count = prev_locals;
        return;
    }

    if (k == TOK_KW_SWITCH) {
        cf_token_pos++;
        expect_tok(TOK_LPAREN, "'(' after switch");
        ExprVal test = synth_expr();
        expect_tok(TOK_RPAREN, "')'");
        /* AUDIT[ORANGE] C-13 (source): switch allows float/ptr and drops duplicate case values */
        if (cf_type_is_complex(test.type) || ty_is_struct(test.type))
            cf_die((int)cur_line(), "switch quantity is not an integer");
        uint32_t body = cf_token_pos;
        /* The body of a switch is any statement; C99 6.8.4.2 requires it to
         * be a compound statement for case labels, but older/GNU sources and
         * this suite use the unbraced form `switch (x) case 0: ...'. */
        uint32_t body_end = skip_for_body_stmt(body);
        if (!body_end) cf_die((int)g_cf.tokens[body].line, "expected statement after switch");
        bool compound = g_cf.tokens[body].kind == TOK_LBRACE;
        uint32_t scan_start = compound ? body + 1u : body;

        CType type = promote_vararg(test.type);
        uint16_t value = coerce_wire(test.wire, test.type, type);
        flush_and_invalidate_flops();
        uint32_t end_label = alloc_label(), default_label = end_label;
        uint32_t first = s_switch_label_count;
        bool is_unsigned = ty_is_unsigned(type);

        /* Case labels belong to this switch even inside blocks or if arms.
         * Skip the bodies of nested switches. The pre-scan collects the case
         * intervals; dispatch IR is emitted after it, so the collector can
         * sort before deciding between the decision tree and the linear
         * compare chain. */
        uint32_t n_cases = 0;
        bool case_overflow = false;
        for (uint32_t p = scan_start; p < body_end && g_cf.tokens[p].kind != TOK_EOF;) {
            uint16_t tk = g_cf.tokens[p].kind;
            if (tk == TOK_KW_SWITCH) {
                uint32_t close = paren_group_close(p + 1);
                uint32_t next = close ? skip_for_body_stmt(close + 1) : 0;
                if (!next) cf_die((int)g_cf.tokens[p].line, "unterminated nested switch");
                p = next;
            } else if (tok_is_ident_eq(&g_cf.tokens[p], CF_STR_LIT("_Generic"))) {
                /* A _Generic association list carries its own `default:`;
                 * it is not a switch label. */
                uint32_t close = paren_group_close(p + 1);
                p = close ? close + 1 : p + 1;
            } else if (tk == TOK_KW_CASE || tk == TOK_KW_DEFAULT) {
                uint32_t label = alloc_label();
                cf_token_pos = p + 1;
                if (tk == TOK_KW_CASE) {
                    uint64_t lo = switch_case_key(cf_parse_const_expr(), type, is_unsigned);
                    uint64_t hi = lo;
                    if (peek_kind() == TOK_ELLIPSIS) {
                        cf_token_pos++;
                        hi = switch_case_key(cf_parse_const_expr(), type, is_unsigned);
                    }
                    if (n_cases < CF_SWITCH_MAX_TREE_CASES) {
                        uint32_t seq = n_cases;
                        s_switch_cases[seq] = (SwitchCase){lo, hi, seq, label};
                        n_cases = seq + 1;
                    } else {
                        case_overflow = true;
                    }
                } else {
                    if (default_label != end_label) cf_die((int)cur_line(), "duplicate default label");
                    default_label = label;
                }
                expect_tok(TOK_COLON, "':' after switch label");
                s_switch_labels[s_switch_label_count++] = (SwitchLabel){p, cf_token_pos, label};
                p = cf_token_pos;
            } else {
                p++;
            }
        }

        /* The decision tree needs pairwise-disjoint intervals: sorted, a
         * split on the first key of the right half must prove which half can
         * hold the value. Overlapping ranges (or duplicate constants with
         * distinct labels) fall back to the linear chain, which keeps the
         * first-match-in-source-order behaviour. Identical duplicate
         * singletons are dropped instead: the earliest label wins there too,
         * and dropping keeps common `case X: case X:` noise on the fast path. */
        bool use_tree = n_cases > 0 && !case_overflow;
        if (use_tree) {
            memcpy(s_switch_sorted, s_switch_cases, n_cases * sizeof(*s_switch_sorted));
            qsort(s_switch_sorted, n_cases, sizeof(*s_switch_sorted), switch_case_cmp);
            uint32_t kept = 0;
            for (uint32_t i = 0; i < n_cases; i++) {
                if (kept && s_switch_sorted[kept - 1].lo == s_switch_sorted[i].lo &&
                    s_switch_sorted[kept - 1].hi == s_switch_sorted[i].hi)
                    continue;   /* identical duplicate: first label wins */
                if (kept && s_switch_sorted[kept - 1].hi >= s_switch_sorted[i].lo) {
                    use_tree = false;   /* overlapping intervals */
                    break;
                }
                s_switch_sorted[kept++] = s_switch_sorted[i];
            }
            /* Only adopt the compacted count when the whole array is usable;
             * on overlap the source-order fallback still needs every case. */
            if (use_tree) n_cases = kept;
        }

        if (use_tree) {
            bool emitted_tbl = false;
            if ((g_cf.target_arch == ARCH_ARM64 || g_cf.target_arch == ARCH_X64) &&
                !(g_cf.cli_flags & CLI_VERILOG) &&
                (g_cf.target_arch == ARCH_X64 || !is_unsigned) &&
                n_cases >= 6 && g_cf.switch_tbl_count < MAX_SWITCH_TABLES) {
                int64_t lo_v = switch_case_plain(s_switch_sorted[0].lo, is_unsigned);
                int64_t hi_v = switch_case_plain(s_switch_sorted[n_cases - 1].hi, is_unsigned);
                uint64_t span = (hi_v >= lo_v) ? ((uint64_t)(hi_v - lo_v) + 1ULL) : 0ULL;
                if (span >= 6ULL && span <= 256ULL &&
                    g_cf.switch_lbl_count + span <= MAX_SWITCH_ENTRIES) {
                    uint64_t covered = 0;
                    for (uint32_t ci = 0; ci < n_cases; ci++) {
                        int64_t clo = switch_case_plain(s_switch_sorted[ci].lo, is_unsigned);
                        int64_t chi = switch_case_plain(s_switch_sorted[ci].hi, is_unsigned);
                        covered += (uint64_t)(chi - clo) + 1ULL;
                    }
                    if (covered * 2ULL >= span) {
                        uint32_t tid = g_cf.switch_tbl_count++;
                        uint32_t off = g_cf.switch_lbl_count;
                        g_cf.switch_lbl_count += (uint32_t)span;
                        g_cf.switch_tables[tid].entry_offset = off;
                        g_cf.switch_tables[tid].count        = (uint32_t)span;
                        g_cf.switch_tables[tid].default_lbl  = default_label;
                        g_cf.switch_tables[tid].min_val      = lo_v;
                        for (uint32_t k2 = 0; k2 < (uint32_t)span; k2++) {
                            g_cf.switch_labels[off + k2] = default_label;
                        }
                        for (uint32_t ci = 0; ci < n_cases; ci++) {
                            int64_t clo = switch_case_plain(s_switch_sorted[ci].lo, is_unsigned);
                            int64_t chi = switch_case_plain(s_switch_sorted[ci].hi, is_unsigned);
                            for (int64_t v2 = clo; v2 <= chi; v2++) {
                                g_cf.switch_labels[off + (uint32_t)(v2 - lo_v)] = s_switch_sorted[ci].label;
                            }
                        }
                        flush_and_invalidate_flops();
                        emit_node(OP_SWITCH_TBL, 0, 0, value, WIRE_NONE, WIRE_NONE, (int32_t)tid);
                        s_cur_core->no_inline = 1;
                        emitted_tbl = true;
                    }
                }
            }
            if (!emitted_tbl) {
                emit_switch_tree(0, n_cases - 1, value, type, is_unsigned, default_label);
            }
        } else if (case_overflow) {
            /* More cases than the tree table holds: rewind and emit the
             * linear chain from the tokens, exactly as before. Labels and
             * table entries from the first pass are discarded unused. */
            s_switch_label_count = first;
            default_label = end_label;
            cf_token_pos = body;
            for (uint32_t p = scan_start; p < body_end && g_cf.tokens[p].kind != TOK_EOF;) {
                uint16_t tk = g_cf.tokens[p].kind;
                if (tk == TOK_KW_SWITCH) {
                    uint32_t close = paren_group_close(p + 1);
                    uint32_t next = close ? skip_for_body_stmt(close + 1) : 0;
                    if (!next) break;
                    p = next;
                } else if (tok_is_ident_eq(&g_cf.tokens[p], CF_STR_LIT("_Generic"))) {
                    uint32_t close = paren_group_close(p + 1);
                    p = close ? close + 1 : p + 1;
                } else if (tk == TOK_KW_CASE || tk == TOK_KW_DEFAULT) {
                    uint32_t label = alloc_label();
                    cf_token_pos = p + 1;
                    if (tk == TOK_KW_CASE) {
                        uint16_t constant = emit_const_int(cf_parse_const_expr());
                        constant = coerce_wire(constant, word_int_type(false), type);
                        bool range = peek_kind() == TOK_ELLIPSIS;
                        uint8_t cc = range ? (is_unsigned ? CC_HS : CC_GE) : CC_EQ;
                        uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, cc,
                                                 value, constant, WIRE_NONE, 0);
                        if (range) {
                            cf_token_pos++;
                            uint16_t end = emit_const_int(cf_parse_const_expr());
                            end = coerce_wire(end, word_int_type(false), type);
                            uint8_t upper_cc = is_unsigned ? CC_LS : CC_LE;
                            uint16_t upper = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL,
                                                       upper_cc, value, end, WIRE_NONE, 0);
                            cmp = emit_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, cmp, upper, WIRE_NONE, 0);
                        }
                        emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)label);
                    } else {
                        if (default_label != end_label) cf_die((int)cur_line(), "duplicate default label");
                        default_label = label;
                    }
                    expect_tok(TOK_COLON, "':' after switch label");
                    s_switch_labels[s_switch_label_count++] = (SwitchLabel){p, cf_token_pos, label};
                    p = cf_token_pos;
                } else {
                    p++;
                }
            }
            emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)default_label);
        } else {
            /* Overlapping intervals in source order: the linear chain is the
             * only form that keeps first-match semantics. */
            for (uint32_t i = 0; i < n_cases; i++) {
                const SwitchCase *c = &s_switch_cases[i];
                bool range = c->lo != c->hi;
                uint16_t cmp = range
                    ? switch_ge(value, switch_case_plain(c->lo, is_unsigned), type, is_unsigned)
                    : switch_eq(value, switch_case_plain(c->lo, is_unsigned), type);
                if (range) {
                    uint16_t upper = switch_le(value, switch_case_plain(c->hi, is_unsigned),
                                               type, is_unsigned);
                    cmp = emit_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, cmp, upper, WIRE_NONE, 0);
                }
                emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)c->label);
            }
            emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)default_label);
        }

        SwitchBody labels = {first, s_switch_label_count, s_loop_sp, s_if_arm_depth};
        SwitchBody *outer = s_switch_body;
        s_switch_body = &labels;
        s_break_lbl[s_loop_sp]       = end_label;
        s_loop_local_base[s_loop_sp] = (uint16_t)s_local_count;
        s_loop_is_switch[s_loop_sp++] = 1;
        cf_token_pos = body;
        if (compound) synth_block(NULL);
        else          synth_stmt();
        s_loop_sp--;
        s_switch_body = outer;
        s_switch_label_count = first;
        emit_block_label(end_label);
        return;
    }

    if (k == TOK_KW_BREAK) {
        cf_token_pos++;
        expect_tok(TOK_SEMI, "';'");
        if (s_loop_sp <= 0) cf_die((int)cur_line(), "break outside loop/switch");
        emit_cleanup_calls(s_loop_local_base[s_loop_sp - 1]);
        flush_and_invalidate_flops();
        objc_drain_pools(s_loop_sp);
        emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)s_break_lbl[s_loop_sp - 1]);
        return;
    }
    if (k == TOK_KW_CONTINUE) {
        cf_token_pos++;
        expect_tok(TOK_SEMI, "';'");
        int sp = s_loop_sp - 1;
        while (sp >= 0 && s_loop_is_switch[sp]) sp--;
        if (sp < 0) cf_die((int)cur_line(), "continue outside loop");
        emit_cleanup_calls(s_loop_local_base[sp]);
        flush_and_invalidate_flops();
        objc_drain_pools(sp + 1);
        emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)s_cont_lbl[sp]);
        return;
    }

    /* Expression statement */
    ExprVal expression = synth_expr();
    expect_tok(TOK_SEMI, "';'");
    if (value) *value = expression;
}

