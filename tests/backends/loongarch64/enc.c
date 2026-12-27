#include "loongarch64_enc.h"
#include <assert.h>

int main(void) {
    /* Golden encodings from llvm-mc -triple=loongarch64 -show-encoding. */
    assert(la_ins(LA_ADD_D, 4, 5, 6) == 0x001098a4);
    assert(la_ins(LA_ADDI_D, 4, 5, -1) == 0x02fffca4);
    assert(la_ins(LA_ST_D, 1, 3, 8) == 0x29c02061);
    assert(la_hi(LA_LU12I_W, 4, 1) == 0x14000024);
    assert(la_branch(LA_BEQ, 4, 5, 2) == 0x58000885);
    assert(la_branch(LA_BNE, 4, 5, -2) == 0x5ffff885);
    assert(la_jump(LA_BL, 1) == 0x54000400);
    assert(la_jump(LA_B, -1) == 0x53ffffff);
    assert(la_ins(LA_JIRL, 0, 1, 0) == 0x4c000020);
}
