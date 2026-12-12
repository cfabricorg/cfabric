/* ARM32 A32 encoder probe: prints "<assembly text>\t<encoded word>" for
 * every encoder helper. tests/test_arm32_enc.py assembles the same text with
 * clang's integrated ARM assembler and diffs the words. */
#include "arch/arm32_enc.h"

#include <stdint.h>
#include <stdio.h>

static uint8_t  s_buf[64];
static Arm32Buf s_b;

static void reset(void) {
    s_b.buf = s_buf;
    s_b.off = 0;
    s_b.cap = sizeof(s_buf);
    s_b.measure = false;
}

static uint32_t rd32(void) {
    return (uint32_t)s_buf[0] | ((uint32_t)s_buf[1] << 8) |
           ((uint32_t)s_buf[2] << 16) | ((uint32_t)s_buf[3] << 24);
}

#define CASE(text, stmt) do { reset(); stmt; printf("%s\t%08x\n", text, rd32()); } while (0)

int main(void) {
    CASE("mov r0, r1", arm32_mov_reg(&s_b, ARM_R0, ARM_R1));
    CASE("mov r7, r8", arm32_mov_reg(&s_b, ARM_R7, ARM_R8));
    CASE("mov r0, #0x20", arm32_mov_imm(&s_b, ARM_R0, 0x20));
    CASE("cmp r0, r1", arm32_cmp_reg(&s_b, ARM_R0, ARM_R1));
    CASE("cmp r0, #0x100", arm32_cmp_imm(&s_b, ARM_R0, 0x100));
    CASE("tst r2, r3", arm32_tst_reg(&s_b, ARM_R2, ARM_R3));

    CASE("movw r0, #0x1234", arm32_movw(&s_b, ARM_R0, 0x1234));
    CASE("movt r0, #0x1234", arm32_movt(&s_b, ARM_R0, 0x1234));
    CASE("movw r11, #0xabcd", arm32_mov32(&s_b, ARM_R11, 0x0000abcdu));
    CASE("movw r1, #0xbeef", arm32_mov32(&s_b, ARM_R1, 0x0000beefu));

    CASE("mul r0, r0, r1", arm32_mul(&s_b, ARM_R0, ARM_R0, ARM_R1));
    CASE("mla r0, r0, r1, r2", arm32_mla(&s_b, ARM_R0, ARM_R0, ARM_R1, ARM_R2));
    CASE("smull r0, r2, r0, r1", arm32_smull(&s_b, ARM_R0, ARM_R2, ARM_R0, ARM_R1));
    CASE("umull r0, r2, r0, r1", arm32_umull(&s_b, ARM_R0, ARM_R2, ARM_R0, ARM_R1));
    CASE("sdiv r0, r0, r1", arm32_sdiv(&s_b, ARM_R0, ARM_R0, ARM_R1));
    CASE("udiv r3, r4, r5", arm32_udiv(&s_b, ARM_R3, ARM_R4, ARM_R5));
    CASE("clz r0, r1", arm32_clz(&s_b, ARM_R0, ARM_R1));
    CASE("rbit r0, r1", arm32_rbit(&s_b, ARM_R0, ARM_R1));

    CASE("sxtb r0, r0", arm32_sxtb(&s_b, ARM_R0, ARM_R0));
    CASE("sxth r0, r0", arm32_sxth(&s_b, ARM_R0, ARM_R0));
    CASE("uxtb r0, r0", arm32_uxtb(&s_b, ARM_R0, ARM_R0));
    CASE("uxth r0, r0", arm32_uxth(&s_b, ARM_R0, ARM_R0));

    CASE("ldr r0, [r1]", arm32_ldr_imm(&s_b, ARM_R0, ARM_R1, 0));
    CASE("ldr r0, [r1, #-8]", arm32_ldr_imm(&s_b, ARM_R0, ARM_R1, -8));
    CASE("str r0, [r4, #12]", arm32_str_imm(&s_b, ARM_R0, ARM_R4, 12));
    CASE("ldrb r0, [r1, #3]", arm32_ldrb_imm(&s_b, ARM_R0, ARM_R1, 3));
    CASE("strb r1, [r0]", arm32_strb_imm(&s_b, ARM_R1, ARM_R0, 0));
    CASE("ldrh r0, [r1, #4]", arm32_ldrh_imm(&s_b, ARM_R0, ARM_R1, 4));
    CASE("strh r0, [r1, #4]", arm32_strh_imm(&s_b, ARM_R0, ARM_R1, 4));
    CASE("ldrsb r0, [r1]", arm32_ldrsb_imm(&s_b, ARM_R0, ARM_R1, 0));
    CASE("ldrsb r7, [r8, #-1]", arm32_ldrsb_imm(&s_b, ARM_R7, ARM_R8, -1));
    CASE("ldrsh r0, [r1]", arm32_ldrsh_imm(&s_b, ARM_R0, ARM_R1, 0));
    CASE("ldr r0, [r4, r12]", arm32_ldr_reg(&s_b, ARM_R0, ARM_R4, ARM_R12, 0));
    CASE("str r0, [r4, r12]", arm32_str_reg(&s_b, ARM_R0, ARM_R4, ARM_R12, 0));
    CASE("ldr r0, [pc, #4]", arm32_ldr_literal(&s_b, ARM_R0, 4));

    CASE("b #0", arm32_b(&s_b, 8));
    CASE("bl #4", arm32_bl(&s_b, 12));
    CASE("beq #0", arm32_bcond(&s_b, ARM_CC_EQ, 8));
    CASE("bx r12", arm32_bx(&s_b, ARM_R12));
    CASE("blx r12", arm32_blx(&s_b, ARM_R12));

    CASE("push {r4, lr}", arm32_push(&s_b, (1u << ARM_R4) | (1u << ARM_LR)));
    CASE("pop {r4, pc}", arm32_pop(&s_b, (1u << ARM_R4) | (1u << ARM_PC)));
    CASE("dmb sy", arm32_dmb(&s_b));
    CASE("dsb sy", arm32_dsb(&s_b));
    CASE("isb sy", arm32_isb(&s_b));
    CASE("svc #0x123456", arm32_svc(&s_b, 0x123456));
    return 0;
}
