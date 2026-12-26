#ifndef CF_RANGE_UPDATE_H
#define CF_RANGE_UPDATE_H

#include "cfabric_ir.h"
#include "policy.h"
#include <string.h>

static inline int cf_ir_range_accumulator(uint32_t begin, uint16_t counter) {
    if (g_cf.node_count < begin + 3 || g_cf.no_opt || g_cf.cli_no_opt ||
        (g_cf.cli_flags & (CLI_OVERFLOW | CLI_VERILOG | CLI_CHECKED)) || g_cf.par_threads)
        return -1;
    const Node *store = &g_cf.nodes[g_cf.node_count - 1];
    if (store->op != OP_FFLOP_WR || store->imm == counter || cf_safe_getenv("CF_NO_OPT")) return -1;
    return store->imm;
}

/* Called after the nonempty guard and integer destination checks. Keep
 * the RHS and replace only the update and store. The frontend writes
 * back the result with its original narrowing rules. A proven read-only
 * lookup may branch and write private slots starting at lookup_slots. */
static inline uint16_t cf_ir_fold_range_update(uint32_t begin, int acc, uint16_t counter,
                                               uint16_t first, uint16_t last, uint8_t extension,
                                               uint16_t lookup_slots) {
    const Node *store = &g_cf.nodes[g_cf.node_count - 1];
    uint32_t update = g_cf.node_count - 2;
    if (store->in0 != update) return WIRE_NONE;
    if (extension != OP_NOP) {
        const Node *n = &g_cf.nodes[update];
        if (n->op != extension || n->in0 != update - 1) return WIRE_NONE;
        update--;
    }
    Node arithmetic = g_cf.nodes[update];
    /* Compound assignment evaluates the RHS before reading the destination. */
    if ((arithmetic.op != OP_ADD && arithmetic.op != OP_SUB) || arithmetic.in0 < begin ||
        arithmetic.in0 != update - 1 || arithmetic.in1 >= arithmetic.in0) return WIRE_NONE;
    const Node *left = &g_cf.nodes[arithmetic.in0];
    if (left->op != OP_FFLOP_RD || left->imm != acc) return WIRE_NONE;

    bool series = false;
    for (uint32_t i = begin; i < arithmetic.in0; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->op == OP_FFLOP_RD && n->imm == acc) return WIRE_NONE;
        if (n->op == OP_FFLOP_RD && n->imm == counter) {
            /* The counter must be the entire RHS, never a key or subexpression. */
            if (i != arithmetic.in1 || (g_cf.target_arch != ARCH_ARM64 &&
                g_cf.target_arch != ARCH_X64 && g_cf.target_arch != ARCH_RV64)) return WIRE_NONE;
            series = true;
        }
        if (n->flags & FLAG_PURE) continue;
        if (lookup_slots == WIRE_NONE) return WIRE_NONE;
        if (n->op == OP_FFLOP_WR && n->imm >= lookup_slots) continue;
        if (n->op == OP_LABEL || n->op == OP_JMP || n->op == OP_BRNZ || n->op == OP_BRZ || n->op == OP_ARG) continue;
        if (n->op == OP_EXTERN_CALL && !strcmp(g_cf.externs[n->imm].name, "strcmp")) continue;
        return WIRE_NONE;
    }

    g_cf.node_count = update;
    uint16_t delta = cf_ir_integer_range_delta(first, last, series ? WIRE_NONE : arithmetic.in1);
    if (g_cf.node_count >= MAX_NODES) cf_die(0, "netlist node limit exceeded");
    return cf_ir_append(arithmetic.op, FLAG_PURE, 0, arithmetic.in0, delta, WIRE_NONE, 0);
}
#endif
