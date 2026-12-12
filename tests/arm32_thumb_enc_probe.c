/* Thumb-2 encoder probe: prints "<assembly text>\t<halfwords>" for every
 * encoder helper. tests/test_arm32_thumb_enc.py assembles the same text with
 * clang in Thumb mode and diffs the halfwords. */
#include "arch/arm32_thumb_enc.h"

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

#define CASE(text, stmt) do { \
    reset(); stmt; \
    printf("%s\t", text); \
    for (uint32_t i = 0; i < s_b.off; i += 2) \
        printf("%04x", (unsigned)(s_buf[i] | ((uint32_t)s_buf[i + 1] << 8))); \
    printf("\n"); \
} while (0)

int main(void) {
    CASE("movs r0, #5", thumb_movs_imm(&s_b, 0, 5));
    CASE("mov r0, r1", thumb_mov(&s_b, 0, 1));
    CASE("mov r8, r1", thumb_mov(&s_b, 8, 1));
    CASE("adds r0, r1, r2", thumb_adds_reg(&s_b, 0, 1, 2));
    CASE("adds r0, r1, #3", thumb_adds_imm3(&s_b, 0, 1, 3));
    CASE("adds r0, #7", thumb_adds_imm8(&s_b, 0, 7));
    CASE("subs r0, r1, r2", thumb_subs_reg(&s_b, 0, 1, 2));
    CASE("subs r0, r1, #3", thumb_subs_imm3(&s_b, 0, 1, 3));
    CASE("subs r0, #7", thumb_subs_imm8(&s_b, 0, 7));
    CASE("ands r0, r1", thumb_ands(&s_b, 0, 1));
    CASE("eors r0, r1", thumb_eors(&s_b, 0, 1));
    CASE("orrs r0, r1", thumb_orrs(&s_b, 0, 1));
    CASE("lsls r0, r1, #5", thumb_lsls_imm(&s_b, 0, 1, 5));
    CASE("lsrs r0, r1, #5", thumb_lsrs_imm(&s_b, 0, 1, 5));
    CASE("asrs r0, r1, #5", thumb_asrs_imm(&s_b, 0, 1, 5));
    CASE("lsls r0, r1", thumb_lsls(&s_b, 0, 1));
    CASE("lsrs r0, r1", thumb_lsrs(&s_b, 0, 1));
    CASE("asrs r0, r1", thumb_asrs(&s_b, 0, 1));
    CASE("muls r0, r1, r0", thumb_muls(&s_b, 0, 1));
    CASE("mvns r0, r1", thumb_mvns(&s_b, 0, 1));
    CASE("negs r0, r1", thumb_negs(&s_b, 0, 1));
    CASE("cmp r0, r1", thumb_cmp_reg(&s_b, 0, 1));
    CASE("cmp r0, #9", thumb_cmp_imm(&s_b, 0, 9));
    CASE("ldr r0, [r1, #4]", thumb_ldr_imm(&s_b, 0, 1, 1));
    CASE("str r0, [r1, #4]", thumb_str_imm(&s_b, 0, 1, 1));
    CASE("ldrb r0, [r1, #2]", thumb_ldrb_imm(&s_b, 0, 1, 2));
    CASE("strb r0, [r1, #2]", thumb_strb_imm(&s_b, 0, 1, 2));
    CASE("ldrh r0, [r1, #4]", thumb_ldrh_imm(&s_b, 0, 1, 2));
    CASE("strh r0, [r1, #4]", thumb_strh_imm(&s_b, 0, 1, 2));
    CASE("ldr r0, [r1, r2]", thumb_ldr_reg(&s_b, 0, 1, 2));
    CASE("str r0, [r1, r2]", thumb_str_reg(&s_b, 0, 1, 2));
    CASE("ldr r0, [pc, #8]", thumb_ldr_literal(&s_b, 0, 2));
    CASE("push {r4, lr}", thumb_push(&s_b, (1u << 4) | (1u << 14)));
    CASE("pop {r4, pc}", thumb_pop(&s_b, (1u << 4) | (1u << 15)));
    CASE("b #4", thumb_b(&s_b, 4));
    CASE("beq #4", thumb_bcond(&s_b, 0, 4));
    CASE("bx lr", thumb_bx(&s_b, 14));
    CASE("blx r3", thumb_blx(&s_b, 3));
    CASE("it eq", thumb_it(&s_b, 0, 8));

    CASE("bl #8", thumb_bl(&s_b, 8));
    CASE("b.w #4096", thumb_b_w(&s_b, 4096));
    CASE("beq.w #4096", thumb_bcond_w(&s_b, 0, 4096));
    CASE("sdiv r0, r1, r2", thumb_sdiv(&s_b, 0, 1, 2));
    CASE("udiv r0, r1, r2", thumb_udiv(&s_b, 0, 1, 2));
    CASE("mla r0, r1, r2, r3", thumb_mla(&s_b, 0, 1, 2, 3));
    CASE("movw r0, #0x1234", thumb_movw(&s_b, 0, 0x1234));
    CASE("movt r0, #0x1234", thumb_movt(&s_b, 0, 0x1234));
    CASE("add.w r0, r1, r2", thumb_alu_w(&s_b, ARM_OP_ADD, 0, 1, 2));
    CASE("sub.w r0, r1, r2", thumb_alu_w(&s_b, ARM_OP_SUB, 0, 1, 2));
    CASE("and.w r0, r1, r2", thumb_alu_w(&s_b, ARM_OP_AND, 0, 1, 2));
    CASE("orr.w r0, r1, r2", thumb_alu_w(&s_b, ARM_OP_ORR, 0, 1, 2));
    CASE("eor.w r0, r1, r2", thumb_alu_w(&s_b, ARM_OP_EOR, 0, 1, 2));
    CASE("mov.w r0, r1", thumb_alu_w(&s_b, ARM_OP_MOV, 0, 0, 1));
    CASE("cmp.w r0, r1", thumb_alu_w(&s_b, ARM_OP_CMP, 0, 0, 1));
    CASE("ldr.w r0, [r1, #100]", thumb_ldr_w(&s_b, 0, 1, 100));
    CASE("str.w r0, [r1, #100]", thumb_str_w(&s_b, 0, 1, 100));
    CASE("dsb sy", thumb_dsb(&s_b));
    CASE("dmb sy", thumb_dmb(&s_b));
    CASE("isb sy", thumb_isb(&s_b));
    CASE("sxtb r0, r1", thumb_sxtb(&s_b, 0, 1));
    CASE("sxth r0, r1", thumb_sxth(&s_b, 0, 1));
    CASE("uxtb r0, r1", thumb_uxtb(&s_b, 0, 1));
    CASE("uxth r0, r1", thumb_uxth(&s_b, 0, 1));
    CASE("svc #0xab", thumb_svc(&s_b, 0xab));
    CASE("udf #0", thumb_udf(&s_b));
    CASE("clz r0, r1", thumb_clz(&s_b, 0, 1));
    CASE("rbit r2, r3", thumb_rbit(&s_b, 2, 3));
    CASE("ldr.w r0, [r1, #300]", thumb_ldr_w_signed(&s_b, 0, 1, 300));
    CASE("ldr r0, [r4, #-8]", thumb_ldr_w_signed(&s_b, 0, 4, -8));
    CASE("str r0, [r4, #-8]", thumb_str_w_signed(&s_b, 0, 4, -8));
    CASE("ldrb.w r0, [r1]", thumb_ldrb_w(&s_b, 0, 1, 0));
    CASE("strb.w r0, [r1]", thumb_strb_w(&s_b, 0, 1, 0));
    CASE("ldrh.w r0, [r1]", thumb_ldrh_w(&s_b, 0, 1, 0));
    CASE("strh.w r0, [r1]", thumb_strh_w(&s_b, 0, 1, 0));
    CASE("ldrsb.w r0, [r1]", thumb_ldrsb_w(&s_b, 0, 1, 0));
    CASE("ldrsh.w r0, [r1]", thumb_ldrsh_w(&s_b, 0, 1, 0));
    CASE("add.w r0, r1, #100", thumb_add_imm_w(&s_b, 0, 1, 100));
    CASE("sub.w sp, sp, #64", thumb_sub_imm_w(&s_b, 13, 13, 64));
    CASE("sub.w sp, sp, #656", thumb_sub_imm_w(&s_b, 13, 13, 0xF24)); /* 656 = ThumbExpandImm(0xF24) */
    CASE("adr r1, .+8", thumb_adr(&s_b, 1, 4));
    CASE("smull r0, r2, r0, r1", thumb_smull(&s_b, 0, 2, 0, 1));
    CASE("umull r0, r2, r0, r1", thumb_umull(&s_b, 0, 2, 0, 1));
    return 0;
}
