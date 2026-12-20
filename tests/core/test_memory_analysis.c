#include "memory_effects.h"
#include <assert.h>

static void check_accesses(void) {
    assert(sizeof(Node) == 16);
    Node n = {.op = OP_MEM_ST, .aux = MEM_AUX(MEM_I32, 2)};
    CfMemoryAccess a = cf_memory_access(&n);
    assert(a.width == 4 && a.effects == (CF_MEM_WRITE | CF_MEM_ESCAPE));
    n.op = OP_MEM_LD;
    n.aux |= MEM_AUX_VOLATILE;
    assert(cf_memory_access(&n).effects == (CF_MEM_READ | CF_MEM_ORDERED));
    n.op = OP_MEM_BLOCK;
    n.imm = 48;
    n.in1 = WIRE_NONE;
    assert(cf_memory_access(&n).effects == CF_MEM_WRITE);
    n.in1 = 1;
    assert(cf_memory_access(&n).effects & CF_MEM_READ);
    assert(cf_memory_access(&n).width == 48);
    n.op = OP_CALL_IND;
    assert(cf_memory_access(&n).effects & CF_MEM_UNKNOWN);
    n.op = OP_ATOMIC_CAS;
    assert(cf_memory_access(&n).effects & CF_MEM_ORDERED);
    n.flags = FLAG_DEAD;
    assert(!cf_memory_access(&n).effects);
}

int main(void) {
    check_accesses();
    return 0;
}
