/* Prints "<assembly text>\t<CFabric encoder word>" for the Xtensa encoder.
 * tests/backends/xtensa/test_xtensa_enc.py feeds the text to the official Espressif assembler
 * and checks that both produce the same 24-bit instruction. */
#include "../src/arch/xtensa_enc.h"

#include <stdio.h>

#define T(text, expr) printf("%s\t%06x\t3\n", text, (unsigned)(expr))
#define N(text, expr) printf("%s\t%06x\t2\n", text, (unsigned)(expr))

int main(void) {
    T("add a2, a3, a4",   xt_add(2, 3, 4));
    T("sub a2, a3, a4",   xt_sub(2, 3, 4));
    T("and a2, a3, a4",   xt_and(2, 3, 4));
    T("or a2, a3, a4",    xt_or(2, 3, 4));
    T("xor a2, a3, a4",   xt_xor(2, 3, 4));
    T("mull a2, a3, a4",  xt_mull(2, 3, 4));
    T("quos a2, a3, a4",  xt_quos(2, 3, 4));
    T("quou a2, a3, a4",  xt_quou(2, 3, 4));
    T("rems a2, a3, a4",  xt_rems(2, 3, 4));
    T("remu a2, a3, a4",  xt_remu(2, 3, 4));
    T("mul16u a2, a3, a4", xt_mul16u(2, 3, 4));
    T("mul16s a2, a3, a4", xt_mul16s(2, 3, 4));
    T("min a2, a3, a4",   xt_min(2, 3, 4));
    T("max a2, a3, a4",   xt_max(2, 3, 4));
    T("movnez a2, a3, a4", xt_movnez(2, 3, 4));
    T("moveqz a2, a3, a4", xt_moveqz(2, 3, 4));
    T("mov a2, a3",       xt_mov(2, 3));
    T("addi a2, a3, 17",  xt_addi(2, 3, 17));
    T("addi a2, a3, -17", xt_addi(2, 3, -17));
    T("addi a2, a3, 127", xt_addi(2, 3, 127));
    T("addi a2, a3, -128", xt_addi(2, 3, -128));
    T("movi a2, 0",       xt_movi(2, 0));
    T("movi a2, 42",      xt_movi(2, 42));
    T("movi a2, -1",      xt_movi(2, -1));
    T("movi a2, 2047",    xt_movi(2, 2047));
    T("movi a2, -2048",   xt_movi(2, -2048));
    T("l32i a2, a3, 20",  xt_l32i(2, 3, 20));
    T("s32i a2, a3, 20",  xt_s32i(2, 3, 20));
    T("l8ui a2, a3, 7",   xt_l8ui(2, 3, 7));
    T("s8i a2, a3, 7",    xt_s8i(2, 3, 7));
    T("l16ui a2, a3, 8",  xt_l16ui(2, 3, 8));
    T("l16si a2, a3, 8",  xt_l16si(2, 3, 8));
    T("s16i a2, a3, 8",   xt_s16i(2, 3, 8));
    T("beq a2, a3, .+8",  xt_beq(2, 3, 4));
    T("bne a2, a3, .+8",  xt_bne(2, 3, 4));
    T("blt a2, a3, .+8",  xt_blt(2, 3, 4));
    T("bge a2, a3, .+8",  xt_bge(2, 3, 4));
    T("bltu a2, a3, .+8", xt_bltu(2, 3, 4));
    T("bgeu a2, a3, .+8", xt_bgeu(2, 3, 4));
    T("beqz a2, .+8",     xt_beqz(2, 4));
    T("bnez a2, .+8",     xt_bnez(2, 4));
    T("j .+8",            xt_j(1));
    T("call0 .+8",        xt_call0(4));
    T("ssl a3",           xt_ssl(3));
    T("ssr a3",           xt_ssr(3));
    T("ssai 5",           xt_ssai(5));
    T("ssai 16",          xt_ssai(16));
    T("sll a2, a3",       xt_sll(2, 3));
    T("srl a2, a3",       xt_srl(2, 3));
    T("sra a2, a3",       xt_sra(2, 3));
    T("neg a2, a3",       xt_neg(2, 3));
    T("abs a2, a3",       xt_abs(2, 3));
    T("nsau a2, a3",      xt_nsau(2, 3));
    T("nsa a2, a3",       xt_nsa(2, 3));
    T("jx a2",            xt_jx(2));
    T("callx0 a2",        xt_callx0(2));
    T("ret",              xt_ret());
    T("nop",              xt_nop());
    N("nop.n",            xt_nop_n());
    /* 16-bit density forms; bounds are the assembler's, not ours. */
    N("addi.n a2, a3, 1",  xt_addi_n(2, 3, 1));
    N("addi.n a2, a3, 15", xt_addi_n(2, 3, 15));
    N("addi.n a2, a3, -1", xt_addi_n(2, 3, -1));
    N("addi.n a15, a14, 15", xt_addi_n(15, 14, 15));
    N("movi.n a2, 0",      xt_movi_n(2, 0));
    N("movi.n a2, 5",      xt_movi_n(2, 5));
    N("movi.n a2, -32",    xt_movi_n(2, -32));
    N("movi.n a2, 95",     xt_movi_n(2, 95));
    N("movi.n a15, -1",    xt_movi_n(15, -1));
    N("l32i.n a2, a3, 4",  xt_l32i_n(2, 3, 4));
    N("l32i.n a15, a14, 60", xt_l32i_n(15, 14, 60));
    N("s32i.n a2, a3, 4",  xt_s32i_n(2, 3, 4));
    N("s32i.n a15, a14, 60", xt_s32i_n(15, 14, 60));
    N("add.n a2, a3, a4",  xt_add_n(2, 3, 4));
    N("add.n a15, a14, a13", xt_add_n(15, 14, 13));
    N("mov.n a2, a3",      xt_mov_n(2, 3));
    N("mov.n a15, a14",    xt_mov_n(15, 14));
    N("ret.n",             xt_ret_n());
    N("beqz.n a2, .+4",    xt_beqz_n(2, 0));
    N("beqz.n a2, .+67",   xt_beqz_n(2, 63));
    N("bnez.n a2, .+4",    xt_bnez_n(2, 0));
    N("bnez.n a15, .+67",  xt_bnez_n(15, 63));
    T("isync",            xt_isync());
    T("rsync",            xt_rsync());
    T("memw",             xt_memw());
    T("dsync",            xt_dsync());
    T("esync",            xt_esync());
    T("simcall",          xt_simcall());
    /* Backward CALL0: 20-bit signed field at bits 4..23.  Checked against a
     * real backward call by the Python harness. */
    T("call0 .Lfoo",      xt_call0(-52));
    /* Checked against a real literal pool by the Python harness. */
    T("l32r a2, .L1",     xt_l32r(2, -1));
    return 0;
}
