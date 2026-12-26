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

typedef struct {
    uint64_t incoming[CF_PARAM_WORDS];
    uint64_t outputs;
    bool local, removable;
} CoreDemand;

static CF_SCRATCH(CoreDemand, s_demand, MAX_CORES);
static CF_SCRATCH(uint64_t, s_call_outputs, MAX_NODES);

/* An unrecognized use (including exporting the buffer pointer) demands
 * every word. Only explicit result transfers participate, never arbitrary
 * writes through a pointer that might have aliases. */
static uint64_t demand_word(const Node *n) {
    if (n->aux != (MEM_AUX(MEM_I64, 0) | MEM_AUX_RESULT) ||
        n->in1 != WIRE_NONE || (unsigned)n->imm >= 64 * 8 || (n->imm & 7))
        return UINT64_MAX;
    return UINT64_C(1) << (n->imm / 8);
}

/* Only a closed set of direct callers can establish that a result is dead. */
static bool demand_local(uint32_t c) {
    const IPCore *f = &g_cf.cores[c];
    return cf_core_has_body(f) && f->is_static && !s_core_addr_taken[c] &&
           (int32_t)c != g_cf.main_core_id && (int32_t)c != g_cf.init_core_id &&
           !f->py_export && !f->weak && !f->is_asm && !f->is_variadic &&
           !f->uses_va_start && !f->no_prototype && !f->label_addresses &&
           !f->has_checked_memory && !f->has_contract_checks && !f->checked_thread_worker &&
           !f->hls_kernel && !f->has_tail_call && f->num_params <= MAX_CALL_ARGS &&
           strncmp(f->name, "__cf_par_", 9) && !cf_function_gc_is_explicit_root(f->name);
}

/* Positive proof of a terminating, side-effect-free leaf. Exclude loads,
 * division, indirect control flow and even pure-looking recursive calls. */
static bool demand_removable(const IPCore *core) {
    bool returned = false;
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        unsigned op = n->op;
        if (op == OP_RET) returned = true;
        else if (op == OP_MEM_ST && demand_word(n) != UINT64_MAX) continue;
        else if (op == OP_LABEL || is_opt_branch(op)) continue;
        else if (op == OP_FFLOP_RD || op == OP_FFLOP_WR || op == OP_GLOB_ADDR ||
                   op == OP_STR_ADDR || op == OP_NOP || op == OP_CLZ) continue;
        else if (op < OP_CONST || op > OP_CMP_IMM || (op >= OP_SDIV && op <= OP_UMOD))
            return false;
    }
    return returned && !count_core_loops(core);
}

/* Leave the physical calling convention intact. Only replace a producer
 * dedicated to this transfer. Its inputs still go through normal DCE, so
 * evaluating an argument can retain calls, traps and volatile accesses. */
static bool demand_zero(uint16_t w) {
    if (w == WIRE_NONE || s_dsp_uses[w] != 1) return false;
    Node *n = &g_cf.nodes[w];
    if (n->flags & (FLAG_FLOAT | FLAG_DEAD)) return false;
    if (n->op != OP_FFLOP_RD && !(n->op >= OP_COPY && n->op <= OP_CMP_IMM)) return false;
    *n = (Node){OP_CONST, FLAG_PURE | FLAG_NONNEG, REG_NONE, 0,
                WIRE_NONE, WIRE_NONE, WIRE_NONE, 0, (int32_t)cf_add_const(0)};
    return true;
}

static bool demand_call(uint32_t start, uint32_t i) {
    Node *call = &g_cf.nodes[i];
    uint32_t id = (uint32_t)call->imm;
    if (id >= g_cf.core_count || !s_demand[id].local || call->next ||
        call->in0 != WIRE_NONE || call->in1 != WIRE_NONE || call->in2 != WIRE_NONE)
        return false;
    const IPCore *callee = &g_cf.cores[id];
    unsigned count = callee->num_params;
    if (count != call->aux || count > i - start) return false;
    /* Require the canonical contiguous integer argument bundle. Mixed
     * register classes, hidden arguments and varargs have other mappings. */
    Node *args = call - count;
    for (unsigned j = 0; j < count; j++)
        if (args[j].op != OP_ARG || args[j].aux != j ||
            (args[j].flags & (FLAG_FLOAT | FLAG_DEAD)) || args[j].next != UINT16_MAX)
            return false;
    if (!s_dsp_uses[i] && s_demand[id].removable) {
        for (unsigned j = 0; j < count; j++) demand_drop(&args[j]);
        demand_drop(call);
        return true;
    }
    bool changed = false;
    for (unsigned j = 0; j < count; j++)
        if (!(s_demand[id].incoming[j / 64] & (UINT64_C(1) << (j % 64))))
            changed |= demand_zero(args[j].in0);
    return changed;
}

static void pass_demand(void) {
    bool whole = !g_cf.object_ir_batched && !cf_target_gpu() &&
        !(g_cf.cli_flags & (CLI_VERILOG | CLI_BARE_METAL | CLI_GPU_RUN | CLI_GPU_DUMP)) &&
        g_cf.target_arch != ARCH_WASM;
    if (whole) rebuild_callsite_counts();
    /* A discarded result can kill parameter reads and, in turn, arguments
     * in another caller. Stop early at convergence or keep residual work. */
    for (unsigned round = 0; round < 6; round++) {
        bool changed = false;
        for (uint32_t c = 0; c < g_cf.core_count; c++) {
            IPCore *f = &g_cf.cores[c];
            CoreDemand *d = &s_demand[c];
            *d = (CoreDemand){0};
            if (!cf_core_has_body(f) || f->state == CF_CORE_PRUNED) continue;
            memset(d->incoming, 0xff, sizeof(d->incoming));
            if (demand_slots(f, d->incoming)) {
                pass_dce(f->start_node, f->end_node);
                changed = true;
            }
            if (!whole) continue;
            d->local = demand_local(c);
            d->removable = d->local && demand_removable(f);
        }
        if (!whole) break;
        memset(s_call_outputs, 0, sizeof(*s_call_outputs) * g_cf.node_count);
        memset(s_dsp_uses, 0, sizeof(*s_dsp_uses) * g_cf.node_count);
        for (uint32_t c = 0; c < g_cf.core_count; c++) {
            const IPCore *f = &g_cf.cores[c];
            if (!cf_core_has_body(f)) continue;
            for (uint32_t i = f->start_node; i < f->end_node; i++) {
                const Node *n = &g_cf.nodes[i];
                if (n->flags & FLAG_DEAD) continue;
                if ((n->op == OP_CORE_TAIL || (n->op == OP_CORE_CALL && n->in2 != WIRE_NONE)) &&
                    (uint32_t)n->imm < g_cf.core_count) s_demand[n->imm].outputs = UINT64_MAX;
                uint16_t inputs[] = {n->in0, n->in1, n->in2};
                for (unsigned j = 0; j < 3; j++) {
                    uint16_t w = inputs[j];
                    if (w == WIRE_NONE) continue;
                    if (s_dsp_uses[w] < 2) s_dsp_uses[w]++;
                    const Node *src = &g_cf.nodes[w];
                    if (src->op == OP_CORE_CALL && (uint32_t)src->imm < g_cf.core_count) {
                        uint64_t mask = j == 0 && n->op == OP_MEM_LD ? demand_word(n) : UINT64_MAX;
                        s_call_outputs[w] |= mask;
                        s_demand[src->imm].outputs |= mask;
                    }
                }
            }
        }
        for (uint32_t c = 0; c < g_cf.core_count; c++) {
            IPCore *f = &g_cf.cores[c];
            if (!cf_core_has_body(f) || f->has_checked_memory) continue;
            bool dirty = false;
            for (uint32_t i = f->start_node; i < f->end_node; i++) {
                Node *n = &g_cf.nodes[i];
                if (n->flags & FLAG_DEAD) continue;
                if (n->op == OP_CORE_CALL) dirty |= demand_call(f->start_node, i);
                if (n->op == OP_MEM_ST && s_demand[c].local && demand_word(n) != UINT64_MAX &&
                    !(s_demand[c].outputs & demand_word(n))) {
                    demand_drop(n);
                    dirty = true;
                }
                if (n->op == OP_RET && s_demand[c].local && !s_demand[c].outputs &&
                    !n->aux && !(n->flags & FLAG_FLOAT))
                    dirty |= demand_zero(n->in0);
            }
            if (dirty) {
                pass_dce(f->start_node, f->end_node);
                changed = true;
            }
        }
        if (!changed) break;
    }
    invalidate_callsite_counts();
}
