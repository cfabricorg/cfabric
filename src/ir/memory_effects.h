#ifndef CF_MEMORY_EFFECTS_H
#define CF_MEMORY_EFFECTS_H

#include "cfabric_ir.h"

/* Local opcode effects, before alias or callee analysis. An escape is a
 * possible use of an address as data, not proof that the value is a pointer. */
enum {
    CF_MEM_READ = 1, CF_MEM_WRITE = 2, CF_MEM_ESCAPE = 4,
    CF_MEM_CALL = 8, CF_MEM_ORDERED = 16, CF_MEM_UNKNOWN = 32
};

typedef struct {
    uint8_t effects;
    uint32_t width; /* bytes at in0, zero when unknown */
} CfMemoryAccess;

static inline CfMemoryAccess cf_memory_access(const Node *n) {
    CfMemoryAccess a = {0, 0};
    if (n->flags & FLAG_DEAD) return a;
    switch (n->op) {
    case OP_MEM_LD: case OP_MEM_ST:
        a.effects = n->op == OP_MEM_LD ? CF_MEM_READ : CF_MEM_WRITE | CF_MEM_ESCAPE;
        if (cf_mem_is_volatile(n)) a.effects |= CF_MEM_ORDERED;
        if (MEM_AUX_KIND(n->aux) <= MEM_F64) a.width = cf_mem_width(MEM_AUX_KIND(n->aux));
        else a.effects |= CF_MEM_UNKNOWN;
        break;
    case OP_VLOAD: case OP_VSTORE:
        a.effects = n->op == OP_VLOAD ? CF_MEM_READ : CF_MEM_WRITE;
        a.width = 16;
        break;
    case OP_MEM_BLOCK:
        a.effects = CF_MEM_WRITE | (n->in1 == WIRE_NONE ? 0 : CF_MEM_READ | CF_MEM_ESCAPE);
        if (n->imm > 0) a.width = (uint32_t)n->imm;
        else a.effects |= CF_MEM_UNKNOWN;
        break;
    case OP_ATOMIC_LD: case OP_ATOMIC_ST: case OP_ATOMIC_ADD:
    case OP_ATOMIC_RMW: case OP_ATOMIC_CAS:
        a.effects = CF_MEM_ORDERED;
        if (n->op != OP_ATOMIC_ST) a.effects |= CF_MEM_READ;
        if (n->op != OP_ATOMIC_LD) a.effects |= CF_MEM_WRITE | CF_MEM_ESCAPE;
        if (n->aux <= MEM_F64) a.width = cf_mem_width(n->aux);
        break;
    case OP_ATOMIC_FENCE: case OP_COMPILER_BARRIER:
        a.effects = CF_MEM_ORDERED;
        break;
    case OP_PEEK8: case OP_PEEK32: case OP_PEEK64: case OP_INB:
        a.effects = CF_MEM_ORDERED | CF_MEM_READ;
        break;
    case OP_POKE8: case OP_POKE32: case OP_POKE64: case OP_OUTB: case OP_OUTW:
        a.effects = CF_MEM_ORDERED | CF_MEM_WRITE;
        break;
    case OP_ARG: case OP_RET:
        if (n->in0 != WIRE_NONE) a.effects = CF_MEM_ESCAPE;
        break;
    case OP_CORE_CALL: case OP_CORE_TAIL: case OP_EXTERN_CALL:
        a.effects = CF_MEM_CALL;
        break;
    case OP_CALL_IND:
        a.effects = CF_MEM_CALL | CF_MEM_UNKNOWN;
        break;
    case OP_TLS_ADDR: case OP_X87: case OP_WFI: case OP_POWEROFF:
    case OP_TIMER_TICKS: case OP_BREAKPOINT:
        a.effects = CF_MEM_UNKNOWN;
        break;
    default:
        if (cf_op_is_inline_asm(n->op) || n->op >= OP_COUNT) a.effects = CF_MEM_UNKNOWN;
        break;
    }
    return a;
}
#endif
