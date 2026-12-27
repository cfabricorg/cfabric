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
    uint64_t outputs, variant_mask, writes;
    int variant;
    unsigned trim;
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

/* For scalar functions bit zero denotes the result. Bits 1..63 can
 * describe stores through parameters, but only when every use of the
 * incoming address is a direct, ordinary store. A load, forwarding,
 * reassignment, arithmetic or escape disqualifies that parameter. */
static uint64_t demand_param(const IPCore *f, uint16_t w) {
    if (w == WIRE_NONE || g_cf.nodes[w].op != OP_FFLOP_RD) return 0;
    unsigned slot = (unsigned)g_cf.nodes[w].imm;
    if (slot >= f->num_params || slot >= 63) return 0;
    return UINT64_C(2) << slot;
}

static uint64_t demand_writes(const IPCore *f) {
    uint64_t stores = 0, other = 0;
    for (uint32_t i = f->start_node; i < f->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (cf_op_is_inline_asm(n->op) || n->op == OP_CORE_TAIL) return 0;
        if (n->op == OP_FFLOP_WR && (unsigned)n->imm < 63)
            other |= UINT64_C(2) << n->imm;
        uint64_t base = demand_param(f, n->in0);
        if (n->op == OP_MEM_ST && (n->aux & MEM_AUX_RESULT)) return 0;
        if (n->op == OP_MEM_ST && !cf_mem_is_volatile(n) && n->in1 == WIRE_NONE)
            stores |= base;
        else other |= base;
        other |= demand_param(f, n->in1) | demand_param(f, n->in2);
    }
    return stores & ~other;
}

static uint64_t demand_store(const IPCore *f, const CoreDemand *d, const Node *n) {
    if (!d->writes) return demand_word(n);
    uint64_t bit = demand_param(f, n->in0) & d->writes;
    return bit ? bit : UINT64_MAX;
}

/* Only a closed set of direct callers can establish that a result is dead. */
static bool demand_local(uint32_t c) {
    const IPCore *f = &g_cf.cores[c];
    /* GPU launchers and library clients can call static functions by name. */
    if (cf_target_gpu()) return false;
    return cf_core_has_body(f) && f->is_static && !s_core_addr_taken[c] &&
           (!g_cf.lib_mode || f->private_abi) &&
           (int32_t)c != g_cf.main_core_id && (int32_t)c != g_cf.init_core_id &&
           !f->py_export && !f->weak && !f->is_asm && !f->is_variadic &&
           !f->uses_va_start && !f->no_prototype && !f->label_addresses &&
           !f->has_checked_memory && !f->has_contract_checks && !f->checked_thread_worker &&
           !f->hls_kernel && !f->has_tail_call && f->num_params <= MAX_CALL_ARGS &&
           strncmp(f->name, "__cf_par_", 9) && !cf_function_gc_is_explicit_root(f->name);
}

static bool demand_arithmetic(unsigned op) {
    return (op >= OP_COPY && op <= OP_CMP_IMM && !(op >= OP_SDIV && op <= OP_UMOD)) ||
           op == OP_FADD || op == OP_FSUB || op == OP_FMUL || op == OP_FNEG ||
           op == OP_FABS || op == OP_DSP_FMADD || op == OP_DSP_FMSUB;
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
        else if (op != OP_CONST && !demand_arithmetic(op)) return false;
    }
    return returned && !count_core_loops(core);
}

/* For retained argument positions, only replace a producer
 * dedicated to this transfer. Its inputs still go through normal DCE, so
 * evaluating an argument can retain calls, traps and volatile accesses. */
static bool demand_zero(uint16_t w) {
    if (w == WIRE_NONE || s_dsp_uses[w] != 1) return false;
    Node *n = &g_cf.nodes[w];
    if (n->flags & (FLAG_PINNED | FLAG_DEAD)) return false;
    if (n->op != OP_FFLOP_RD && n->op != OP_STACK_ADDR && !demand_arithmetic(n->op)) return false;
    uint8_t kind = n->flags & (FLAG_FLOAT | FLAG_F32);
    *n = (Node){OP_CONST, FLAG_PURE | (kind ? kind : FLAG_NONNEG), REG_NONE, 0,
                WIRE_NONE, WIRE_NONE, WIRE_NONE, 0, (int32_t)cf_add_const(0)};
    return true;
}

static bool demand_bundle(uint32_t start, uint32_t i) {
    Node *call = &g_cf.nodes[i];
    uint32_t id = (uint32_t)call->imm;
    if (id >= g_cf.core_count || !s_demand[id].local || call->next ||
        call->in0 != WIRE_NONE || call->in1 != WIRE_NONE || call->in2 != WIRE_NONE)
        return false;
    const IPCore *callee = &g_cf.cores[id];
    unsigned count = callee->num_params;
    if (count != call->aux || count > i - start) return false;
    /* Each register bank has its own argument index. Verify source order
     * against the callee slots before using positional parameter facts. */
    if (count > callee->num_locals) return false;
    Node *args = call - count;
    unsigned gp = 0, fp = 0;
    for (unsigned j = 0; j < count; j++) {
        bool floating = (args[j].flags & FLAG_FLOAT) != 0;
        if (args[j].op != OP_ARG || args[j].flags & FLAG_DEAD || args[j].next != UINT16_MAX ||
            floating != (callee->slots[j].is_fp != 0) || args[j].aux != (floating ? fp++ : gp++))
            return false;
    }
    return true;
}

/* A sole frame address used once as a direct argument cannot alias a
 * later read in this frame. Leave all other pointer destinations live. */
static void demand_pointer_sites(const IPCore *f, uint16_t sole) {
    for (uint32_t i = f->start_node; i < f->end_node; i++) {
        const Node *call = &g_cf.nodes[i];
        if (call->flags & FLAG_DEAD || call->op != OP_CORE_CALL ||
            (uint32_t)call->imm >= g_cf.core_count) continue;
        CoreDemand *d = &s_demand[call->imm];
        if (!d->writes) continue;
        uint64_t mask = d->writes | (s_dsp_uses[i] ? 1 : 0);
        if (sole != WIRE_NONE && s_dsp_uses[sole] == 1 && demand_bundle(f->start_node, i)) {
            const Node *args = call - call->aux;
            for (unsigned j = 0; j < call->aux && j < 63; j++)
                if (args[j].in0 == sole) mask &= ~(UINT64_C(2) << j);
        }
        s_call_outputs[i] = mask;
        d->outputs |= mask;
    }
}

static bool demand_call(uint32_t start, uint32_t i) {
    if (!demand_bundle(start, i)) return false;
    Node *call = &g_cf.nodes[i];
    uint32_t id = (uint32_t)call->imm;
    unsigned count = call->aux;
    Node *args = call - count;
    if (!s_dsp_uses[i] && s_demand[id].removable) {
        for (unsigned j = 0; j < count; j++) demand_drop(&args[j]);
        demand_drop(call);
        return true;
    }
    unsigned trim = s_demand[id].trim;
    bool changed = trim != 0;
    for (unsigned j = count - trim; j < count; j++) demand_drop(&args[j]);
    call->aux -= trim;
    for (unsigned j = 0; j < count - trim; j++)
        if (!(s_demand[id].incoming[j / 64] & (UINT64_C(1) << (j % 64))))
            changed |= demand_zero(args[j].in0);
    return changed;
}

static bool pass_demand(void) {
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
            /* A dead suffix can be removed without renumbering slots or
             * changing either argument bank's remaining register indices. */
            if (d->local && !CF_DEBUG && !f->private_abi && !f->has_tail_call) {
                for (unsigned j = f->num_params; j-- > 0;) {
                    if (d->incoming[j / 64] & (UINT64_C(1) << (j % 64))) break;
                    d->trim++;
                }
            }
            d->removable = d->local && demand_removable(f);
            if (d->local && !d->removable && f->num_params) d->writes = demand_writes(f);
        }
        if (!whole) break;
        memset(s_call_outputs, 0, sizeof(*s_call_outputs) * g_cf.node_count);
        memset(s_dsp_uses, 0, sizeof(*s_dsp_uses) * g_cf.node_count);
        for (uint32_t c = 0; c < g_cf.core_count; c++) {
            const IPCore *f = &g_cf.cores[c];
            if (!cf_core_has_body(f)) continue;
            uint16_t sole = WIRE_NONE;
            bool ambiguous = f->has_checked_memory || f->dynamic_stack || f->uses_va_start;
            for (uint32_t i = f->start_node; i < f->end_node; i++) {
                const Node *n = &g_cf.nodes[i];
                if (n->flags & FLAG_DEAD) continue;
                if (n->op == OP_STACK_ADDR) {
                    if (sole != WIRE_NONE) ambiguous = true;
                    sole = (uint16_t)i;
                } else if (cf_op_is_inline_asm(n->op) || n->op == OP_VA_BASE) ambiguous = true;
                if ((n->op == OP_CORE_TAIL || n->op == OP_CORE_CALL) &&
                    (uint32_t)n->imm < g_cf.core_count) {
                    CoreDemand *target = &s_demand[n->imm];
                    if (n->op == OP_CORE_TAIL || n->in2 != WIRE_NONE)
                        target->outputs = UINT64_MAX;
                    if (target->trim && (n->op == OP_CORE_TAIL || f->has_checked_memory ||
                                         !demand_bundle(f->start_node, i))) target->trim = 0;
                }
                uint16_t inputs[] = {n->in0, n->in1, n->in2};
                for (unsigned j = 0; j < 3; j++) {
                    uint16_t w = inputs[j];
                    if (w == WIRE_NONE) continue;
                    if (s_dsp_uses[w] < 2) s_dsp_uses[w]++;
                    const Node *src = &g_cf.nodes[w];
                    if (src->op == OP_CORE_CALL && (uint32_t)src->imm < g_cf.core_count &&
                        !s_demand[src->imm].writes) {
                        uint64_t mask = j == 0 && n->op == OP_MEM_LD ? demand_word(n) : UINT64_MAX;
                        s_call_outputs[w] |= mask;
                        s_demand[src->imm].outputs |= mask;
                    }
                }
            }
            demand_pointer_sites(f, ambiguous ? WIRE_NONE : sole);
        }
        for (uint32_t c = 0; c < g_cf.core_count; c++) {
            IPCore *f = &g_cf.cores[c];
            if (!cf_core_has_body(f) || f->has_checked_memory) continue;
            bool dirty = false;
            for (uint32_t i = f->start_node; i < f->end_node; i++) {
                Node *n = &g_cf.nodes[i];
                if (n->flags & FLAG_DEAD) continue;
                if (n->op == OP_CORE_CALL) dirty |= demand_call(f->start_node, i);
                CoreDemand *d = &s_demand[c];
                if (n->op == OP_MEM_ST && d->local) {
                    uint64_t bit = demand_store(f, d, n);
                    if (bit != UINT64_MAX && !(d->outputs & bit)) {
                        demand_drop(n);
                        dirty = true;
                    }
                }
                if (n->op == OP_RET && d->local && !(d->outputs & (d->writes ? 1 : UINT64_MAX)) &&
                    !n->aux)
                    dirty |= demand_zero(n->in0);
            }
            if (dirty) {
                pass_dce(f->start_node, f->end_node);
                changed = true;
            }
        }
        /* All bundles were verified against the original signature. */
        for (uint32_t c = 0; c < g_cf.core_count; c++)
            g_cf.cores[c].num_params -= s_demand[c].trim;
        if (!changed) {
            invalidate_callsite_counts();
            return true;
        }
    }
    invalidate_callsite_counts();
    return false;
}

/* Split a small private body only if the narrower call can actually discard
 * work. Keep the ABI, give the clone independent slots and labels, and run
 * the same demand analysis again on both partitions of the call sites. */
static int demand_clone(uint32_t id, uint64_t mask, unsigned budget) {
    const IPCore *src = &g_cf.cores[id];
    uint32_t span = src->end_node - src->start_node;
    if (span > 192 || span > budget || g_cf.node_count + span >= MAX_NODES ||
        g_cf.core_count >= MAX_CORES || src->dynamic_stack || src->cold_start ||
        src->par_unrolled || src->no_inline || src->local_mem_bytes) return -1;
    bool useful = false;
    unsigned labels = 0;
    for (uint32_t i = src->start_node; i < src->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (cf_op_is_inline_asm(n->op) || n->op == OP_SWITCH_TBL || n->op == OP_LABEL_ADDR ||
            n->op == OP_JMP_IND || n->op == OP_CORE_TAIL || n->op == OP_RET_ADDR ||
            (n->op == OP_CORE_CALL && (uint32_t)n->imm == id)) return -1;
        if (n->op == OP_LABEL) labels++;
        if (n->op == OP_MEM_ST) {
            uint64_t bit = demand_store(src, &s_demand[id], n);
            if (bit != UINT64_MAX && !(bit & mask)) useful = true;
        }
        if (!mask && n->op == OP_RET && !n->aux && n->in0 != WIRE_NONE &&
            s_dsp_uses[n->in0] == 1) {
            unsigned op = g_cf.nodes[n->in0].op;
            if (demand_arithmetic(op)) useful = true;
        }
    }
    if (!useful || g_cf.label_count + labels >= cf_label_limit()) return -1;

    uint32_t index = g_cf.core_count;
    IPCore *dst = &g_cf.cores[index];
    char name[CF_IDENT_SIZE];
    snprintf(name, sizeof(name), "%.*s__demand_%u", CF_IDENT_SIZE - 24, src->name, index);
    for (uint32_t i = 0; i < index; i++)
        if (!strcmp(g_cf.cores[i].name, name)) return -1;

    cf_reset_core(dst);
    while (dst->slot_capacity < src->num_locals) cf_grow_core_slots(dst);
    FlopSlot *slots = dst->slots;
    uint16_t capacity = dst->slot_capacity;
    *dst = *src;
    dst->slots = slots;
    dst->slot_capacity = capacity;
    if (src->num_locals) memcpy(slots, src->slots, src->num_locals * sizeof(*slots));
    strcpy(dst->name, name);
    dst->start_node = g_cf.node_count;
    uint32_t delta = dst->start_node - src->start_node;
    for (uint32_t i = src->start_node; i < src->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->op == OP_LABEL && !(n->flags & FLAG_DEAD))
            s_lbl_remap[n->imm] = (int32_t)cf_new_label(0);
    }
    for (uint32_t i = src->start_node; i < src->end_node; i++) {
        Node n = g_cf.nodes[i];
        if (n.flags & FLAG_DEAD) demand_drop(&n);
        if (n.op == OP_LABEL || is_opt_branch(n.op)) n.imm = s_lbl_remap[n.imm];
        if (n.in0 != WIRE_NONE) n.in0 += delta;
        if (n.in1 != WIRE_NONE) n.in1 += delta;
        if (n.in2 != WIRE_NONE) n.in2 += delta;
        g_cf.nodes[g_cf.node_count++] = n;
    }
    dst->end_node = g_cf.node_count;
    g_cf.core_count++;
    return (int)index;
}

/* At most one extra version per original body. Reuse it for every caller
 * needing exactly that set of outputs. Never specialize a clone again. */
static void pass_specialize(void) {
    if (CF_DEBUG || g_cf_pgo_gen_path[0] || g_cf_pgo_use_path[0]) return;
    unsigned budget = 2048, copies = 0;
    uint32_t original = g_cf.core_count;
    for (uint32_t c = 0; c < original; c++) {
        const IPCore *f = &g_cf.cores[c];
        if (!cf_core_has_body(f) || f->has_checked_memory) continue;
        for (uint32_t i = f->start_node; i < f->end_node; i++) {
            Node *n = &g_cf.nodes[i];
            if (n->op != OP_CORE_CALL || n->flags & FLAG_DEAD || n->next ||
                n->in2 != WIRE_NONE || (uint32_t)n->imm >= original) continue;
            CoreDemand *d = &s_demand[n->imm];
            uint64_t mask = s_call_outputs[i];
            if (!d->local || mask == d->outputs || (!mask && d->removable)) continue;
            if (!d->variant && budget && copies < 32) {
                int id = demand_clone((uint32_t)n->imm, mask, budget);
                if (id < 0) {
                    d->variant = -1;
                    continue;
                }
                d->variant = id;
                d->variant_mask = mask;
                budget -= g_cf.cores[id].end_node - g_cf.cores[id].start_node;
                copies++;
            }
            if (d->variant > 0 && d->variant_mask == mask) n->imm = d->variant;
        }
    }
    if (copies) pass_demand();
}
