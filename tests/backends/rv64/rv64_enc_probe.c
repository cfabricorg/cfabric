/* Prints "<assembly text>\t<CFabric encoder word>\t<width>" for the RV64C
 * compressed encoders.  tests/backends/rv64/test_rv64_enc.py feeds the text to LLVM's
 * assembler and compares the bytes. */
#include "../src/arch/rv64_enc.h"

#include <stdio.h>

#define T(text, expr) printf("%s\t%04x\t2\n", text, (unsigned)(expr))

int main(void) {
    T("c.addi a0, 1",       rvc_addi(10, 1));
    T("c.addi a0, -1",      rvc_addi(10, -1));
    T("c.addi a0, -32",     rvc_addi(10, -32));
    T("c.addi a2, -32",     rvc_addi(12, -32));
    T("c.addiw a5, 2",      rvc_addiw(15, 2));
    T("c.li a0, 5",         rvc_li(10, 5));
    T("c.li a5, -1",        rvc_li(15, -1));

    T("c.mv a0, a1",        rvc_mv(10, 11));
    T("c.mv a2, a3",        rvc_mv(12, 13));
    T("c.add a0, a1",       rvc_add(10, 11));
    T("c.add a2, a3",       rvc_add(12, 13));
    T("c.sub a2, a3",       rvc_sub(12, 13));
    T("c.xor a2, a3",       rvc_xor(12, 13));
    T("c.or a2, a3",        rvc_or(12, 13));
    T("c.and a2, a3",       rvc_and(12, 13));

    T("c.slli a2, 1",       rvc_slli(12, 1));
    T("c.slli a2, 63",      rvc_slli(12, 63));
    T("c.srli a2, 3",       rvc_srli(12, 3));
    T("c.srli a2, 63",      rvc_srli(12, 63));
    T("c.srai a2, 1",       rvc_srai(12, 1));
    T("c.srai a2, 63",      rvc_srai(12, 63));

    T("c.ld a2, 8(a3)",     rvc_ld(12, 13, 8));
    T("c.ld a2, 248(a3)",   rvc_ld(12, 13, 248));
    T("c.sd a2, 8(a3)",     rvc_sd(12, 13, 8));
    T("c.sd a2, 248(a3)",   rvc_sd(12, 13, 248));
    T("c.lw a2, 4(a3)",     rvc_lw(12, 13, 4));
    T("c.lw a2, 124(a3)",   rvc_lw(12, 13, 124));
    T("c.sw a2, 4(a3)",     rvc_sw(12, 13, 4));
    T("c.sw a2, 124(a3)",   rvc_sw(12, 13, 124));

    T("c.ldsp a2, 8(sp)",   rvc_ldsp(12, 8));
    T("c.ldsp a2, 504(sp)", rvc_ldsp(12, 504));
    T("c.sdsp a2, 8(sp)",   rvc_sdsp(12, 8));
    T("c.sdsp a2, 504(sp)", rvc_sdsp(12, 504));
    T("c.lwsp a2, 4(sp)",   rvc_lwsp(12, 4));
    T("c.lwsp a2, 252(sp)", rvc_lwsp(12, 252));
    T("c.swsp a2, 4(sp)",   rvc_swsp(12, 4));
    T("c.swsp a2, 252(sp)", rvc_swsp(12, 252));

    T("c.addi16sp sp, -16", rvc_addi16sp(-16));
    T("c.addi16sp sp, 496", rvc_addi16sp(496));
    T("c.addi4spn a2, sp, 4",    rvc_addi4spn(12, 4));
    T("c.addi4spn a2, sp, 1020", rvc_addi4spn(12, 1020));

    T("c.j 4",              rvc_j(4));
    T("c.j 2046",           rvc_j(2046));
    T("c.j -2048",          rvc_j(-2048));
    T("c.beqz a2, 254",     rvc_beqz(12, 254));
    T("c.bnez a2, -256",    rvc_bnez(12, -256));

    T("c.jr ra",            rvc_jr(1));
    T("c.jalr a0",          rvc_jalr(10));
    T("c.nop",              rvc_nop());
    return 0;
}
