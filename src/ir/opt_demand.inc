/* Backward demand on private frame slots. A read needs the nearest write
 * on each incoming path, not every write to the same slot. Direct branches
 * join at label entries. A return ends the lifetime of the frame. */
static void demand_drop(Node *n) {
    *n = (Node){OP_NOP, FLAG_DEAD, REG_NONE, 0,
                WIRE_NONE, WIRE_NONE, WIRE_NONE, 0, 0};
}

/* Solve 32 slots at a time using the existing label scratch table. The
 * final sweep alone may delete writes: a later loop iteration can still
 * discover a use on the other side of a back edge. */
static bool demand_slots(IPCore *core, uint64_t *incoming) {
    if (core->label_addresses || core->is_asm || core->has_tail_call) return false;
    uint32_t start = core->start_node, end = core->end_node;
    unsigned limit = core->num_params;
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_SWITCH_TBL || n->op == OP_JMP_IND || n->op == OP_CORE_TAIL ||
            n->op == OP_LABEL_ADDR || cf_op_is_inline_asm(n->op)) return false;
        if (n->op == OP_FFLOP_WR || n->op == OP_FFLOP_RD) {
            if ((unsigned)n->imm >= MAX_LOCALS) return false;
            if ((unsigned)n->imm >= limit) limit = n->imm + 1;
        }
    }

    bool removed = false;
    for (unsigned base = 0; base < limit; base += 32) {
        for (uint32_t i = start; i < end; i++) {
            const Node *n = &g_cf.nodes[i];
            if (n->op == OP_LABEL && !(n->flags & FLAG_DEAD)) s_opt_lbl_uses[n->imm] = 0;
        }
        bool final = false;
        for (unsigned sweep = 0; ; sweep++) {
            /* Bound work on large irreducible graphs. Unknown means live. */
            if (sweep == 32 && !final) break;
            bool changed = false;
            uint32_t live = 0;
            for (uint32_t i = end; i-- > start;) {
                Node *n = &g_cf.nodes[i];
                if (n->flags & FLAG_DEAD) continue;
                if (n->op == OP_RET) live = 0;
                else if (is_opt_branch(n->op)) {
                    if (n->op == OP_JMP) live = 0;
                    live |= s_opt_lbl_uses[n->imm];
                } else if (n->op == OP_LABEL) {
                    changed |= s_opt_lbl_uses[n->imm] != live;
                    s_opt_lbl_uses[n->imm] = live;
                } else if ((n->op == OP_FFLOP_RD || n->op == OP_FFLOP_WR) &&
                           (unsigned)n->imm - base < 32) {
                    uint32_t bit = UINT32_C(1) << ((unsigned)n->imm - base);
                    if (n->op == OP_FFLOP_RD) live |= bit;
                    else {
                        if (final && !(live & bit)) {
                            demand_drop(n);
                            removed = true;
                        }
                        live &= ~bit;
                    }
                }
            }
            if (final) {
                if (incoming && base < core->num_params)
                    incoming[base / 64] &= ~((uint64_t)(uint32_t)~live << (base % 64));
                break;
            }
            final = !changed;
        }
    }
    return removed;
}

static void pass_demand(void) {
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        IPCore *core = &g_cf.cores[c];
        if (!cf_core_has_body(core) || core->state == CF_CORE_PRUNED) continue;
        if (demand_slots(core, NULL)) pass_dce(core->start_node, core->end_node);
    }
}
