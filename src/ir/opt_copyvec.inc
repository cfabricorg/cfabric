/* ============================================================================
 * Pass: Vectorize simple contiguous copy loops
 *
 * Recognizes a straight-line top-tested counted loop whose only memory store
 * copies one loaded value and whose source/destination addresses are both
 * affine in the induction variable with scale equal to the element width.
 * The loop is given a 16-byte SIMD main body (OP_VLOAD/OP_VSTORE) guarded by
 * a runtime overlap check, followed by the original scalar cleanup loop.
 *
 * This is language-independent: Rust slice/array copies and C pointer loops
 * share the same netlist shape.
 * ============================================================================ */
#define COPYVEC_MAX_LOOPS 8
#define COPYVEC_MAX_BODY  128

typedef struct {
    uint32_t hdr, hdr_lbl, back, exit_lbl, rd_pos, test_pos, body_s, body_e;
    uint32_t ld_pos, st_pos, wr_pos, inc_pos;
    int32_t  iv_slot, bound_slot;
    int64_t  bound_imm;
    bool     bound_is_slot;
    uint8_t  exit_cc, shift, vec_kind, vec_elems;
    uint16_t base_src, base_dst;
} CopyVecLoop;

static CF_SCRATCH(uint8_t, s_copyvec_dep, MAX_NODES);
static CF_SCRATCH(uint16_t, s_copyvec_map, MAX_NODES);

static bool copyvec_is_const(uint16_t w, uint64_t *val) {
    if (w == WIRE_NONE) return false;
    const Node *n = &g_cf.nodes[w];
    if (n->op != OP_CONST) return false;
    *val = (uint64_t)g_cf.consts[n->imm];
    return true;
}

/* True when wire w does not depend on the loop's induction variable or on a
 * node written inside the loop.  Base computations may include descriptor
 * loads from loop-invariant slots. */
static bool copyvec_invariant(uint16_t w, uint32_t hdr, uint32_t back,
                              int32_t iv_slot, uint16_t hdr_rd, int depth) {
    if (w == WIRE_NONE) return true;
    if (w < hdr || w >= back) return true;
    if (depth > 16) return false;
    if (w == hdr_rd) return false;
    const Node *n = &g_cf.nodes[w];
    if (n->flags & FLAG_DEAD) return true;
    switch (n->op) {
    case OP_FFLOP_RD:
        return n->imm != iv_slot;
    case OP_FFLOP_WR: case OP_MEM_ST: case OP_MEM_BLOCK: case OP_VSTORE:
    case OP_JMP: case OP_JMP_IND: case OP_SWITCH_TBL: case OP_RET:
    case OP_LABEL: case OP_CORE_CALL: case OP_EXTERN_CALL: case OP_CALL_IND:
        return false;
    default:
        break;
    }
    if (is_opt_branch(n->op) || cf_op_is_atomic(n->op) || cf_op_is_inline_asm(n->op))
        return false;
    if (n->in0 != WIRE_NONE && !copyvec_invariant(n->in0, hdr, back, iv_slot, hdr_rd, depth + 1))
        return false;
    if (n->in1 != WIRE_NONE && !copyvec_invariant(n->in1, hdr, back, iv_slot, hdr_rd, depth + 1))
        return false;
    if (n->in2 != WIRE_NONE && !copyvec_invariant(n->in2, hdr, back, iv_slot, hdr_rd, depth + 1))
        return false;
    return true;
}

static bool copyvec_scaled_iv(uint16_t w, uint16_t hdr_rd, uint8_t shift) {
    if (w == WIRE_NONE) return false;
    const Node *n = &g_cf.nodes[w];
    if (shift == 0 && w == hdr_rd) return true;
    if (n->op == OP_SHL_IMM && n->in0 == hdr_rd && n->aux == shift) return true;
    if (n->op == OP_MUL) {
        uint64_t k;
        if (n->in0 == hdr_rd && copyvec_is_const(n->in1, &k) &&
            k == (1ULL << shift)) return true;
        if (n->in1 == hdr_rd && copyvec_is_const(n->in0, &k) &&
            k == (1ULL << shift)) return true;
    }
    return false;
}

static bool copyvec_match_addr(uint16_t w, uint32_t hdr, uint32_t back,
                               int32_t iv_slot, uint16_t hdr_rd, uint8_t shift,
                               uint16_t *base_out) {
    if (w == WIRE_NONE) return false;
    const Node *n = &g_cf.nodes[w];
    if (n->op == OP_DSP_ADD_SHL && n->aux == shift && n->in1 == hdr_rd &&
        copyvec_invariant(n->in0, hdr, back, iv_slot, hdr_rd, 0)) {
        *base_out = n->in0;
        return true;
    }
    if (n->op == OP_ADD) {
        if (copyvec_scaled_iv(n->in0, hdr_rd, shift) &&
            copyvec_invariant(n->in1, hdr, back, iv_slot, hdr_rd, 0)) {
            *base_out = n->in1;
            return true;
        }
        if (copyvec_scaled_iv(n->in1, hdr_rd, shift) &&
            copyvec_invariant(n->in0, hdr, back, iv_slot, hdr_rd, 0)) {
            *base_out = n->in0;
            return true;
        }
    }
    return false;
}

/* Gather all in-loop nodes needed to materialize wire w.  Returns false if
 * the dependency touches the induction variable or an unsupported op. */
static bool copyvec_gather_dep(uint16_t w, uint32_t hdr, uint32_t back,
                               int32_t iv_slot, uint16_t hdr_rd,
                               uint8_t *dep, int depth) {
    if (w == WIRE_NONE) return true;
    if (w < hdr || w >= back) return true;
    if (depth > 16 || w == hdr_rd) return false;
    if (dep[w]) return true;
    const Node *n = &g_cf.nodes[w];
    if (n->flags & FLAG_DEAD) return true;
    if (n->op == OP_FFLOP_RD) return n->imm != iv_slot;
    if (n->op == OP_FFLOP_WR || n->op == OP_MEM_ST || n->op == OP_MEM_BLOCK ||
        n->op == OP_VSTORE || n->op == OP_JMP || n->op == OP_JMP_IND ||
        n->op == OP_SWITCH_TBL || n->op == OP_RET || n->op == OP_LABEL ||
        n->op == OP_CORE_CALL || n->op == OP_EXTERN_CALL || n->op == OP_CALL_IND ||
        is_opt_branch(n->op) || cf_op_is_atomic(n->op) || cf_op_is_inline_asm(n->op))
        return false;
    dep[w] = 1;
    if (n->in0 != WIRE_NONE && !copyvec_gather_dep(n->in0, hdr, back, iv_slot, hdr_rd, dep, depth + 1))
        return false;
    if (n->in1 != WIRE_NONE && !copyvec_gather_dep(n->in1, hdr, back, iv_slot, hdr_rd, dep, depth + 1))
        return false;
    if (n->in2 != WIRE_NONE && !copyvec_gather_dep(n->in2, hdr, back, iv_slot, hdr_rd, dep, depth + 1))
        return false;
    return true;
}

static bool copyvec_analyze(IPCore *core, uint32_t hdr, CopyVecLoop *L) {
    uint32_t start = core->start_node, end = core->end_node;
    if (hdr >= end || g_cf.nodes[hdr].op != OP_LABEL) return false;
    uint32_t hdr_lbl = (uint32_t)g_cf.nodes[hdr].imm;
    if (s_opt_lbl_uses[hdr_lbl] != 1) return false;

    uint32_t rd = hdr + 1;
    while (rd < end && (g_cf.nodes[rd].flags & FLAG_DEAD)) rd++;
    if (rd >= end || g_cf.nodes[rd].op != OP_FFLOP_RD) return false;
    int32_t iv_slot = g_cf.nodes[rd].imm;
    if (iv_slot < 0 || iv_slot >= MAX_LOCALS) return false;

    uint32_t test = rd + 1;
    while (test < end && (g_cf.nodes[test].flags & FLAG_DEAD)) test++;
    if (test >= end || g_cf.nodes[test].op != OP_BR_CMP || g_cf.nodes[test].in0 != rd)
        return false;
    uint8_t exit_cc = g_cf.nodes[test].aux;
    if (exit_cc != CC_GE && exit_cc != CC_GT &&
        exit_cc != CC_HS && exit_cc != CC_HI) return false;
    uint32_t exit_lbl = (uint32_t)g_cf.nodes[test].imm;
    if (exit_lbl == hdr_lbl) return false;

    uint32_t back = test + 1;
    for (; back < end; back++) {
        const Node *bn = &g_cf.nodes[back];
        if (bn->flags & FLAG_DEAD) continue;
        if (bn->op == OP_JMP) {
            if ((uint32_t)bn->imm != hdr_lbl) return false;
            break;
        }
        if (bn->op == OP_LABEL || is_opt_branch(bn->op)) return false;
        if (bn->op == OP_CORE_CALL || bn->op == OP_EXTERN_CALL || bn->op == OP_CALL_IND ||
            bn->op == OP_RET || bn->op == OP_CORE_TAIL || bn->op == OP_JMP_IND ||
            bn->op == OP_SWITCH_TBL || cf_op_is_atomic(bn->op) || cf_op_is_inline_asm(bn->op))
            return false;
    }
    if (back >= end || g_cf.nodes[back].op != OP_JMP ||
        (uint32_t)g_cf.nodes[back].imm != hdr_lbl) return false;
    if (back - test - 1 > COPYVEC_MAX_BODY) return false;

    /* Bound must be a loop-invariant slot read or an immediate. */
    bool bound_slot = false;
    int32_t bslot = -1;
    int64_t bimm = 0;
    uint16_t bw = g_cf.nodes[test].in1;
    if (bw != WIRE_NONE) {
        const Node *bn = &g_cf.nodes[bw];
        if (bn->op == OP_FFLOP_RD) {
            bslot = bn->imm;
            bound_slot = true;
        } else if (bn->op == OP_CONST) {
            bimm = g_cf.consts[bn->imm];
        } else {
            return false;
        }
    }
    if (bound_slot) {
        if (bslot == iv_slot) return false;
        for (uint32_t k = hdr + 1; k <= back; k++) {
            const Node *kn = &g_cf.nodes[k];
            if (!(kn->flags & FLAG_DEAD) && kn->op == OP_FFLOP_WR && kn->imm == bslot)
                return false;
        }
    }

    uint32_t st_pos = UINT32_MAX, wr_pos = UINT32_MAX;
    int n_st = 0, n_wr = 0;
    for (uint32_t k = test + 1; k < back; k++) {
        const Node *kn = &g_cf.nodes[k];
        if (kn->flags & FLAG_DEAD) continue;
        if (kn->op == OP_LABEL) return false;
        if (kn->op == OP_MEM_ST) {
            n_st++;
            st_pos = k;
            if (cf_mem_is_volatile(kn)) return false;
        } else if (kn->op == OP_FFLOP_WR) {
            if (kn->imm != iv_slot) return false;
            n_wr++;
            wr_pos = k;
        } else if (kn->op == OP_MEM_BLOCK || kn->op == OP_VSTORE ||
                   kn->op == OP_ATOMIC_ST || kn->op == OP_ATOMIC_RMW ||
                   kn->op == OP_ATOMIC_CAS) {
            return false;
        }
    }
    if (n_st != 1 || n_wr != 1) return false;
    const Node *stn = &g_cf.nodes[st_pos];
    if (stn->in0 == WIRE_NONE || stn->in1 != WIRE_NONE || stn->in2 == WIRE_NONE)
        return false;
    uint32_t ld_pos = (uint32_t)stn->in2;
    if (ld_pos <= test || ld_pos >= back) return false;
    const Node *ldn = &g_cf.nodes[ld_pos];
    if (ldn->op != OP_MEM_LD || ldn->in0 == WIRE_NONE || ldn->in1 != WIRE_NONE ||
        cf_mem_is_volatile(ldn)) return false;
    uint8_t ldk = MEM_AUX_KIND(ldn->aux), stk = MEM_AUX_KIND(stn->aux);
    uint32_t width = cf_mem_width(ldk);
    if (width != cf_mem_width(stk) || width == 0 || width > 8) return false;
    uint8_t shift = width == 1 ? 0 : width == 2 ? 1 : width == 4 ? 2 : 3;
    /* Load result must have exactly one consumer: this store. */
    for (uint32_t k = start; k < end; k++) {
        const Node *kn = &g_cf.nodes[k];
        if (kn->flags & FLAG_DEAD) continue;
        if (k == st_pos) continue;
        if (kn->in0 == ld_pos || kn->in1 == ld_pos || kn->in2 == ld_pos)
            return false;
    }
    /* Induction increment must be iv = header_read + 1. */
    const Node *wrn = &g_cf.nodes[wr_pos];
    if (wrn->in0 == WIRE_NONE) return false;
    const Node *incn = &g_cf.nodes[wrn->in0];
    if (incn->op != OP_ADD_IMM || incn->imm != 1 || incn->in0 != rd) return false;

    /* Store and load addresses must be affine in the same header IV read. */
    uint16_t base_ld = WIRE_NONE, base_st = WIRE_NONE;
    if (!copyvec_match_addr(ldn->in0, hdr, back, iv_slot, rd, shift, &base_ld))
        return false;
    if (!copyvec_match_addr(stn->in0, hdr, back, iv_slot, rd, shift, &base_st))
        return false;
    if (base_ld == WIRE_NONE || base_st == WIRE_NONE) return false;

    memset(L, 0, sizeof(*L));
    L->hdr = hdr; L->hdr_lbl = hdr_lbl; L->back = back; L->exit_lbl = exit_lbl;
    L->rd_pos = rd; L->test_pos = test; L->body_s = test + 1; L->body_e = back;
    L->ld_pos = ld_pos; L->st_pos = st_pos; L->wr_pos = wr_pos;
    L->inc_pos = wrn->in0;
    L->iv_slot = iv_slot; L->bound_slot = bslot; L->bound_imm = bimm;
    L->bound_is_slot = bound_slot;
    L->exit_cc = exit_cc; L->shift = shift;
    L->vec_elems = (uint8_t)(16u >> shift);
    L->vec_kind = width == 4 ? VEC_I32x4 : width == 8 ? VEC_I64x2 : VEC_I8x16;
    L->base_src = base_ld; L->base_dst = base_st;
    return true;
}

static bool pass_copy_vectorize(IPCore *core) {
    if (g_cf.cli_flags & (CLI_VERILOG | CLI_DENSITY)) return false;
    if (g_cf.no_simd || g_cf_pgo_gen_path[0] || core->label_addresses ||
        core->has_checked_memory || core->has_volatile_memory)
        return false;
    if (g_cf.target_arch != ARCH_X64 && g_cf.target_arch != ARCH_ARM64)
        return false;
    uint32_t start = core->start_node, end = core->end_node;
    if (end <= start) return false;

    memset(s_copyvec_dep + start, 0, end - start);
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (!(n->flags & FLAG_DEAD) && n->op == OP_LABEL) {
            s_opt_lbl_pos[n->imm] = i;
            s_opt_lbl_uses[n->imm] = 0;
        }
    }
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (!(n->flags & FLAG_DEAD) && is_opt_branch(n->op))
            s_opt_lbl_uses[n->imm]++;
    }

    CopyVecLoop loops[COPYVEC_MAX_LOOPS];
    int nloops = 0;
    for (uint32_t i = start; i < end && nloops < COPYVEC_MAX_LOOPS; i++) {
        const Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || n->op != OP_LABEL) continue;
        CopyVecLoop L;
        if (copyvec_analyze(core, i, &L)) loops[nloops++] = L;
    }
    if (!nloops) return false;
    if (end - start + (uint32_t)nloops * 320u >= INLINE_BUF_CAP ||
        g_cf.node_count + (end - start) + (uint32_t)nloops * 320u >= MAX_NODES)
        return false;

    uint32_t out_cnt = 0;
    int li = 0;
    bool did_any = false;
    for (uint32_t i = start; i < end; i++) {
        Node n = g_cf.nodes[i];
        if (n.flags & FLAG_DEAD) { s_copyvec_map[i] = WIRE_NONE; continue; }

        if ((li < nloops && loops[li].hdr == i)) {
            CopyVecLoop *L = &loops[li];
            /* Use full-core scratch indexed by [hdr..back] for simplicity. */
            memset(s_copyvec_dep + i, 0, L->back - i);
            uint16_t bbase[2] = { L->base_src, L->base_dst };
            for (int b = 0; b < 2; b++) {
                if (!copyvec_gather_dep(bbase[b], i, L->back, L->iv_slot,
                                        L->rd_pos, s_copyvec_dep, 0))
                    return false;
            }
            /* Map header-range body nodes to the newly emitted prefix wires. */
            for (uint32_t k = i; k < L->back; k++) s_copyvec_map[k] = WIRE_NONE;

            /* Emit original header label first so back-edges re-enter the
             * vectorized prefix. */
            n.reg = REG_NONE;
            s_copyvec_map[i] = (uint16_t)out_cnt;
            rewrite_node(out_cnt++, n, i);

            /* Materialize invariant base computations in prefix order. */
            for (uint32_t k = L->body_s; k < L->back; k++) {
                if (!s_copyvec_dep[k]) continue;
                Node kn = g_cf.nodes[k];
                if (kn.flags & FLAG_DEAD) continue;
                uint16_t *inp[3] = { &kn.in0, &kn.in1, &kn.in2 };
                for (int q = 0; q < 3; q++) {
                    uint16_t w = *inp[q];
                    if (w == WIRE_NONE) continue;
                    if (w >= L->body_s && w < L->back)
                        *inp[q] = s_copyvec_map[w];
                    else
                        *inp[q] = s_caller_map[w];
                }
                kn.reg = REG_NONE;
                s_copyvec_map[k] = (uint16_t)out_cnt;
                rewrite_node(out_cnt++, kn, k);
            }
            uint16_t bsrc = (L->base_src >= L->body_s && L->base_src < L->back)
                                ? s_copyvec_map[L->base_src]
                                : s_caller_map[L->base_src];
            uint16_t bdst = (L->base_dst >= L->body_s && L->base_dst < L->back)
                                ? s_copyvec_map[L->base_dst]
                                : s_caller_map[L->base_dst];

            uint32_t vec_lbl = cf_new_label(0);
            uint32_t scalar_lbl = cf_new_label(0);
            uint16_t zero = inl_emit(&out_cnt, OP_CONST, FLAG_PURE | FLAG_NONNEG, 0,
                                     WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(0));
            uint16_t gap = inl_emit(&out_cnt, OP_CONST, FLAG_PURE | FLAG_NONNEG, 0,
                                    WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(16));
            uint16_t diff = inl_emit(&out_cnt, OP_SUB, FLAG_PURE, 0, bdst, bsrc, WIRE_NONE, 0);
            uint16_t is_eq = inl_emit(&out_cnt, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                                      diff, zero, WIRE_NONE, 0);
            uint16_t is_far = inl_emit(&out_cnt, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HS,
                                       diff, gap, WIRE_NONE, 0);
            uint16_t safe = inl_emit(&out_cnt, OP_OR, FLAG_PURE | FLAG_BOOL, 0,
                                     is_eq, is_far, WIRE_NONE, 0);
            inl_emit(&out_cnt, OP_BRZ, 0, 0, safe, WIRE_NONE, WIRE_NONE, (int32_t)scalar_lbl);

            bool inclusive = (L->exit_cc == CC_GT || L->exit_cc == CC_HI);
            uint8_t cc_lt = (L->exit_cc == CC_GE || L->exit_cc == CC_GT) ? CC_LT : CC_LO;
            uint8_t cc_ge = (cc_lt == CC_LT) ? CC_GE : CC_HS;
            uint32_t thresh = L->vec_elems - (inclusive ? 1u : 0u);
            uint16_t bnd_pre = L->bound_is_slot
                ? inl_emit(&out_cnt, OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                           WIRE_NONE, L->bound_slot)
                : inl_emit(&out_cnt, OP_CONST, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                           WIRE_NONE, cf_add_const(L->bound_imm));
            uint16_t iv0 = inl_emit(&out_cnt, OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE,
                                    WIRE_NONE, WIRE_NONE, L->iv_slot);
            uint16_t rem0 = inl_emit(&out_cnt, OP_SUB, FLAG_PURE, 0, bnd_pre, iv0, WIRE_NONE, 0);
            uint16_t thr0 = inl_emit(&out_cnt, OP_CONST, FLAG_PURE | FLAG_NONNEG, 0,
                                     WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const((int64_t)thresh));
            inl_emit(&out_cnt, OP_BR_CMP, 0, cc_lt, rem0, thr0, WIRE_NONE, (int32_t)scalar_lbl);
            inl_emit(&out_cnt, OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)vec_lbl);

            /* Clone vector body: header IV read becomes clone-local, copy
             * load/store becomes VLOAD/VSTORE, increment advances by vector
             * width. */
            uint16_t ivc = inl_emit(&out_cnt, OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE,
                                    WIRE_NONE, WIRE_NONE, L->iv_slot);
            for (uint32_t k = L->body_s; k < L->back; k++) {
                Node kn = g_cf.nodes[k];
                if (kn.flags & FLAG_DEAD || s_copyvec_dep[k]) continue;
                if (k == L->ld_pos) {
                    uint16_t in0 = kn.in0;
                    if (in0 >= L->body_s && in0 < L->back) in0 = s_copyvec_map[in0];
                    else if (in0 == L->rd_pos) in0 = ivc;
                    else in0 = s_caller_map[in0];
                    uint16_t w = (uint16_t)out_cnt;
                    s_copyvec_map[k] = w;
                    inl_emit(&out_cnt, OP_VLOAD, FLAG_PURE | FLAG_FLOAT,
                             L->vec_kind, in0, WIRE_NONE, WIRE_NONE, kn.imm);
                    continue;
                }
                if (k == L->st_pos) {
                    uint16_t in0 = kn.in0;
                    if (in0 >= L->body_s && in0 < L->back) in0 = s_copyvec_map[in0];
                    else if (in0 == L->rd_pos) in0 = ivc;
                    else in0 = s_caller_map[in0];
                    uint16_t in2 = kn.in2;
                    if (in2 >= L->body_s && in2 < L->back) in2 = s_copyvec_map[in2];
                    else in2 = s_caller_map[in2];
                    inl_emit(&out_cnt, OP_VSTORE, 0, L->vec_kind,
                             in0, WIRE_NONE, in2, kn.imm);
                    s_copyvec_map[k] = in2;
                    continue;
                }
                if (k == L->inc_pos) {
                    uint16_t in0 = kn.in0;
                    if (in0 == L->rd_pos) in0 = ivc;
                    else if (in0 >= L->body_s && in0 < L->back) in0 = s_copyvec_map[in0];
                    else in0 = s_caller_map[in0];
                    uint16_t w = (uint16_t)out_cnt;
                    s_copyvec_map[k] = w;
                    inl_emit(&out_cnt, OP_ADD_IMM, kn.flags, kn.aux, in0, WIRE_NONE,
                             WIRE_NONE, (int32_t)L->vec_elems);
                    continue;
                }
                uint16_t *inp[3] = { &kn.in0, &kn.in1, &kn.in2 };
                for (int q = 0; q < 3; q++) {
                    uint16_t w = *inp[q];
                    if (w == WIRE_NONE) continue;
                    if (w == L->rd_pos) *inp[q] = ivc;
                    else if (w >= L->body_s && w < L->back) *inp[q] = s_copyvec_map[w];
                    else *inp[q] = s_caller_map[w];
                }
                kn.reg = REG_NONE;
                s_copyvec_map[k] = (uint16_t)out_cnt;
                rewrite_node(out_cnt++, kn, k);
            }
            /* Re-test vector remainder after advancing IV. */
            uint16_t bnd2 = L->bound_is_slot
                ? inl_emit(&out_cnt, OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                           WIRE_NONE, L->bound_slot)
                : inl_emit(&out_cnt, OP_CONST, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                           WIRE_NONE, cf_add_const(L->bound_imm));
            uint16_t iv1 = inl_emit(&out_cnt, OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE,
                                    WIRE_NONE, WIRE_NONE, L->iv_slot);
            uint16_t rem1 = inl_emit(&out_cnt, OP_SUB, FLAG_PURE, 0, bnd2, iv1, WIRE_NONE, 0);
            uint16_t thr1 = inl_emit(&out_cnt, OP_CONST, FLAG_PURE | FLAG_NONNEG, 0,
                                     WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const((int64_t)thresh));
            inl_emit(&out_cnt, OP_BR_CMP, 0, cc_ge, rem1, thr1, WIRE_NONE, (int32_t)vec_lbl);
            inl_emit(&out_cnt, OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)scalar_lbl);

            /* The original header/filter/body nodes follow and serve as the
             * scalar tail; back-edges re-enter the vector precondition. */
            did_any = true;
            li++;
            /* Header label was emitted before the prefix; no wire uses it. */
            s_caller_map[i] = WIRE_NONE;
            continue;
        }

        if (n.in0 != WIRE_NONE) n.in0 = s_caller_map[n.in0];
        if (n.in1 != WIRE_NONE) n.in1 = s_caller_map[n.in1];
        if (n.in2 != WIRE_NONE) n.in2 = s_caller_map[n.in2];
        n.reg = REG_NONE;
        s_caller_map[i] = (uint16_t)out_cnt;
        rewrite_node(out_cnt++, n, i);
    }

    if (!did_any) return false;
    uint32_t base = g_cf.node_count;
    if (base + out_cnt >= MAX_NODES) return false;
    if (CF_DEBUG) commit_debug_lines(base, out_cnt);
    for (uint32_t k = 0; k < out_cnt; k++) {
        Node cn = s_inl_buf[k];
        if (cn.in0 != WIRE_NONE) cn.in0 = (uint16_t)(cn.in0 + base);
        if (cn.in1 != WIRE_NONE) cn.in1 = (uint16_t)(cn.in1 + base);
        if (cn.in2 != WIRE_NONE) cn.in2 = (uint16_t)(cn.in2 + base);
        g_cf.nodes[base + k] = cn;
    }
    g_cf.node_count = base + out_cnt;
    core->start_node = base;
    core->end_node = base + out_cnt;
    return true;
}
