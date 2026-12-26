#ifndef CF_CORE_QUEUE_H
#define CF_CORE_QUEUE_H

#include "cfabric_ir.h"
#include <string.h>

/* Local core IDs are stable even while a frontend adds generated functions.
 * Only the membership bits need clearing before a traversal. */
typedef struct {
    uint16_t ids[MAX_CORES];
    uint64_t seen[(MAX_CORES + 63) / 64];
    uint32_t count;
} CfCoreQueue;

static inline void cf_core_queue_init(CfCoreQueue *q) {
    q->count = 0;
    memset(q->seen, 0, sizeof(q->seen));
}

static inline bool cf_core_queued(const CfCoreQueue *q, uint32_t id) {
    return (q->seen[id / 64] >> (id % 64)) & 1;
}

static inline void cf_queue_core(CfCoreQueue *q, uint32_t id) {
    if (id >= g_cf.core_count || cf_core_queued(q, id)) return;
    q->seen[id / 64] |= UINT64_C(1) << (id % 64);
    q->ids[q->count++] = (uint16_t)id;
}

static inline void cf_queue_references(CfCoreQueue *q, const IPCore *core, bool addresses_only) {
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if ((n->op == OP_CORE_ADDR && !n->aux) ||
            (!addresses_only && (n->op == OP_CORE_CALL || n->op == OP_CORE_TAIL)))
            cf_queue_core(q, (uint32_t)n->imm);
    }
}
#endif
