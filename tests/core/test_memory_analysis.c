#include "dependence.h"
#include <assert.h>

static void check_accesses(void) {
    CfAccessWindow win = {0};
    assert(cf_access_window_add(&win, (CfAffine){960, 0, 959}, true));
    assert(cf_access_window_disjoint(&win, 1));
    assert(cf_access_window_add(&win, (CfAffine){960, -1, 0}, false));
    assert(!cf_access_window_disjoint(&win, 1));
    assert(cf_access_window_disjoint(&win, 2));
    assert(!cf_access_window_add(&win, (CfAffine){1, 0, 0}, false));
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

static void check_affine(void) {
    /* ((y * width) + x) * 3 + 2, for 0 <= x < 320. */
    int64_t constants[] = {3};
    Node nodes[] = {
        {.op=OP_FFLOP_RD, .imm=0}, {.op=OP_FFLOP_RD, .imm=1},
        {.op=OP_MUL, .in0=0, .in1=1}, {.op=OP_FFLOP_RD, .imm=2},
        {.op=OP_ADD, .in0=2, .in1=3}, {.op=OP_CONST, .imm=0},
        {.op=OP_MUL, .in0=4, .in1=5}, {.op=OP_ADD_IMM, .in0=6, .imm=2},
        {.op=OP_SXTW, .in0=7}
    };
    CfAffineBinding facts[] = {
        {0,0,9,{1,0,0}}, {1,0,9,{0,320,320}}, {2,3,6,{0,0,319}}
    };
    CfAffineEnv e = {nodes, constants, 9, 1, facts, 3, 0, 199, 0};
    Node access = {.op=OP_MEM_ST, .in1=8, .aux=MEM_AUX(MEM_U8,0)};
    CfAffine a;
    assert(cf_affine_bytes(&e, &access, &a));
    assert(a.stride == 960 && a.lo == 2 && a.hi == 959);
    access.aux = MEM_AUX(MEM_I32,2);
    assert(cf_affine_bytes(&e, &access, &a));
    assert(a.stride == 3840 && a.lo == 8 && a.hi == 3839);
    e.last_iv = INT32_MAX;
    assert(!cf_affine_bytes(&e, &access, &a)); /* narrowing wraps */
    e.last_iv = 199;
    constants[0] = INT32_MAX;
    assert(!cf_affine_bytes(&e, &access, &a));
    constants[0] = 3;
    facts[2].first = 4;
    assert(!cf_affine_bytes(&e, &access, &a)); /* outside inner loop */
    facts[2].first = 3;
    nodes[2].in1 = 0;
    assert(!cf_affine_bytes(&e, &access, &a)); /* y*y */
}

int main(void) {
    check_accesses();
    check_affine();
    return 0;
}
