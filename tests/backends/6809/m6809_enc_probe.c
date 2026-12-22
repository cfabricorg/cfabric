/* ============================================================================
 * Motorola 6809 encoder probe for tests/backends/6809/test_6809_enc.py
 *
 * Encodes one instruction per line and prints the resulting bytes in memory
 * order.  The expected values live in the Python test.
 * ============================================================================ */
#include <stdio.h>
#include <string.h>

#include "m6809_enc.h"

static M6809Buf b;
static uint8_t  buf[64];

static void start(void) {
    memset(buf, 0, sizeof(buf));
    b.buf = buf;
    b.off = 0;
    b.cap = sizeof(buf);
}

static void dump(const char *name) {
    printf("%s:", name);
    for (uint32_t i = 0; i < b.off; i++) printf(" %02x", buf[i]);
    printf("\n");
}

int main(void) {
    start(); m6809_op_imm8(&b, M6809_LDA, 0x12);                  dump("lda_imm");
    start(); m6809_op_ext(&b, M6809_LDA + 0x30, 0x1234);          dump("lda_ext");
    start(); m6809_op_idx(&b, M6809_LDA + 0x20, M6809_X, 0);      dump("lda_idx0");
    start(); m6809_op_idx(&b, M6809_LDA + 0x20, M6809_X, 5);      dump("lda_idx5");
    start(); m6809_op_idx(&b, M6809_LDA + 0x20, M6809_X, -100);   dump("lda_idxm100");
    start(); m6809_op_idx(&b, M6809_LDA + 0x20, M6809_X, 500);    dump("lda_idx500");
    start(); m6809_op_idx_ind(&b, M6809_LDA + 0x20, M6809_X, 0);  dump("lda_ind_x");
    start(); m6809_op_imm8(&b, M6809_LDB, 0x34);                  dump("ldb_imm");
    start(); m6809_op_imm16(&b, M6809_LDX, 0x1234);               dump("ldx_imm");
    start(); m6809_op_imm16(&b, M6809_LDD, 0x1234);               dump("ldd_imm");
    start(); m6809_op2_imm16(&b, M68092_LDY, 0x1234);             dump("ldy_imm");
    start(); m6809_op2_idx(&b, M68092_LDY, M6809_S, 4);           dump("ldy_4s");
    start(); m6809_op_idx(&b, M6809_STD + 0x20, M6809_X, 0);      dump("std_x");
    start(); m6809_op_imm16(&b, M6809_ADDD, 1);                   dump("addd_imm1");
    start(); m6809_op_idx(&b, M6809_SUBD + 0x20, M6809_U, -2);    dump("subd_m2u");
    start(); m6809_op2_imm16(&b, M68092_CMPD, 5);                 dump("cmpd_imm5");
    start(); m6809_op2_idx(&b, M68092_CMPD, M6809_S, 0);          dump("cmpd_s");
    start(); m6809_op_ext(&b, 0xBD, 0xF192);                      dump("jsr_bios");
    start(); m6809_op_idx(&b, 0xAD, M6809_X, 0);                  dump("jsr_x");
    start(); m6809_pshs(&b, M6809_PSH_D);                         dump("pshs_d");
    start(); m6809_puls(&b, M6809_PSH_U);                         dump("puls_u");
    start(); m6809_pshu(&b, M6809_PSH_Y);                         dump("pshu_y");
    start(); m6809_tfr(&b, M6809_R_S, M6809_R_U);                 dump("tfr_s_u");
    start(); m6809_tfr(&b, M6809_R_U, M6809_R_D);                 dump("tfr_u_d");
    start(); m6809_tfr(&b, M6809_R_B, M6809_R_A);                 dump("tfr_b_a");
    start(); m6809_emit8(&b, M6809_LEAS);
             m6809_emit_idx(&b, M6809_S, -4);                     dump("leas_m4s");
    start(); m6809_emit8(&b, M6809_LEAX);
             m6809_emit_idx(&b, M6809_X, 4);                      dump("leax_4x");
    start(); m6809_emit8(&b, M6809_LEAX);
             m6809_emit_idx_mode(&b, M6809_Y, 0xB);               dump("leax_d_y");
    start(); m6809_emit8(&b, M6809_LEAX);
             m6809_emit_idx_mode(&b, M6809_X, 0x5);               dump("leax_b_x");
    start(); m6809_emit8(&b, M6809_LEAX);
             m6809_emit_idx_mode(&b, M6809_X, 0x6);               dump("leax_a_x");
    start(); m6809_emit8(&b, M6809_RTS);                          dump("rts");
    start(); m6809_emit8(&b, M6809_SWI);                          dump("swi");
    start(); m6809_emit8(&b, M6809_NOP);                          dump("nop");
    start(); m6809_emit8(&b, M6809_MUL);                          dump("mul");
    start(); m6809_emit8(&b, M6809_SEX);                          dump("sex");
    start(); m6809_branch(&b, M6809_BRA, 2);                      dump("bra_2");
    start(); m6809_branch(&b, M6809_BNE, -3);                     dump("bne_m3");
    start(); m6809_lbra(&b);                                      dump("lbra");
    start(); m6809_lbsr(&b);                                      dump("lbsr");
    start(); m6809_unary_acc(&b, M6809_U_COM, false);             dump("coma");
    start(); m6809_unary_acc(&b, M6809_U_COM, true);              dump("comb");
    start(); m6809_unary_acc(&b, M6809_U_ASL, true);              dump("aslb");
    start(); m6809_unary_acc(&b, M6809_U_ROL, false);             dump("rola");
    start(); m6809_unary_acc(&b, M6809_U_LSR, false);             dump("lsra");
    start(); m6809_unary_acc(&b, M6809_U_ROR, true);              dump("rorb");
    start(); m6809_unary_acc(&b, M6809_U_ASR, false);             dump("asra");
    start(); m6809_unary_idx(&b, M6809_U_NEG, M6809_X, 0);        dump("neg_x");
    start(); m6809_unary_idx(&b, M6809_U_INC, M6809_S, 3);        dump("inc_3s");
    start(); m6809_unary_idx(&b, M6809_U_ASL, M6809_S, 5);        dump("asl_5s");
    start(); m6809_unary_idx(&b, M6809_U_ROL, M6809_S, 4);        dump("rol_4s");
    start(); m6809_unary_ext(&b, M6809_U_CLR, 0xC823);            dump("clr_c823");
    return 0;
}
