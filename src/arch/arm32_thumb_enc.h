/* ============================================================================
 * CFabric — ARM 32-bit Thumb-2 (T32) Instruction Encoder
 *
 * Thumb-2 is a separate instruction state from A32: the CPU interprets the
 * instruction stream as Thumb when the T bit is set (a bx/blx target with bit
 * 0 set, or the ELF entry point's LSB).  16-bit ("T1") forms are emitted where
 * the operands fit; the `.w` helpers emit 32-bit Thumb-2 encodings.
 *
 * Diff-tested against clang's ARM assembler by tests/test_arm32_thumb_enc.py.
 * ============================================================================ */
#ifndef CF_ARM32_THUMB_ENC_H
#define CF_ARM32_THUMB_ENC_H

#include "arm32_enc.h"

/* --- 16-bit forms --------------------------------------------------------- */
void thumb_movs_imm(Arm32Buf *b, uint8_t rd, uint8_t imm8); /* MOVS Rd,#imm8 */
void thumb_mov(Arm32Buf *b, uint8_t rd, uint8_t rm);        /* MOV Rd,Rm (any regs) */
void thumb_adds_reg(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t rm);
void thumb_adds_imm3(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t imm3);
void thumb_adds_imm8(Arm32Buf *b, uint8_t rd, uint8_t imm8);
void thumb_subs_reg(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t rm);
void thumb_subs_imm3(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t imm3);
void thumb_subs_imm8(Arm32Buf *b, uint8_t rd, uint8_t imm8);
void thumb_ands(Arm32Buf *b, uint8_t rd, uint8_t rm);
void thumb_eors(Arm32Buf *b, uint8_t rd, uint8_t rm);
void thumb_orrs(Arm32Buf *b, uint8_t rd, uint8_t rm);
void thumb_lsls_imm(Arm32Buf *b, uint8_t rd, uint8_t rm, uint8_t imm5);
void thumb_lsrs_imm(Arm32Buf *b, uint8_t rd, uint8_t rm, uint8_t imm5);
void thumb_asrs_imm(Arm32Buf *b, uint8_t rd, uint8_t rm, uint8_t imm5);
void thumb_lsls(Arm32Buf *b, uint8_t rd, uint8_t rs);
void thumb_lsrs(Arm32Buf *b, uint8_t rd, uint8_t rs);
void thumb_asrs(Arm32Buf *b, uint8_t rd, uint8_t rs);
void thumb_muls(Arm32Buf *b, uint8_t rd, uint8_t rm);   /* MULS Rd,Rm,Rd */
void thumb_mvns(Arm32Buf *b, uint8_t rd, uint8_t rm);
void thumb_negs(Arm32Buf *b, uint8_t rd, uint8_t rm);
void thumb_cmp_reg(Arm32Buf *b, uint8_t rn, uint8_t rm);
void thumb_cmp_imm(Arm32Buf *b, uint8_t rn, uint8_t imm8);
void thumb_ldr_imm(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t imm5);
void thumb_str_imm(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t imm5);
void thumb_ldrb_imm(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t imm5);
void thumb_strb_imm(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t imm5);
void thumb_ldrh_imm(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t imm5);
void thumb_strh_imm(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t imm5);
void thumb_ldr_reg(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t rm);
void thumb_str_reg(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t rm);
void thumb_ldr_literal(Arm32Buf *b, uint8_t rd, uint8_t imm8);
void thumb_push(Arm32Buf *b, uint32_t reg_list);
void thumb_pop(Arm32Buf *b, uint32_t reg_list);
void thumb_b(Arm32Buf *b, int32_t offset);
void thumb_bcond(Arm32Buf *b, uint8_t cc, int32_t offset);
void thumb_bx(Arm32Buf *b, uint8_t rm);
void thumb_blx(Arm32Buf *b, uint8_t rm);
void thumb_it(Arm32Buf *b, uint8_t cc, uint8_t mask);

/* --- 32-bit Thumb-2 forms -------------------------------------------------- */
void thumb_bl(Arm32Buf *b, int32_t offset);
void thumb_b_w(Arm32Buf *b, int32_t offset);
void thumb_bcond_w(Arm32Buf *b, uint8_t cc, int32_t offset);
void thumb_movw(Arm32Buf *b, uint8_t rd, uint16_t imm);
void thumb_movt(Arm32Buf *b, uint8_t rd, uint16_t imm);
void thumb_sdiv(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t rm);
void thumb_udiv(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t rm);
void thumb_mla(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t rm, uint8_t ra);
/* 32-bit register ALU: op is ARM_OP_ADD/SUB/AND/ORR/EOR/MOV/CMP/LSL/LSR/ASR. */
void thumb_alu_w(Arm32Buf *b, uint8_t op, uint8_t rd, uint8_t rn, uint8_t rm);
void thumb_ldr_w(Arm32Buf *b, uint8_t rd, uint8_t rn, uint16_t offset);
void thumb_str_w(Arm32Buf *b, uint8_t rd, uint8_t rn, uint16_t offset);
void thumb_dsb(Arm32Buf *b);
void thumb_dmb(Arm32Buf *b);
void thumb_isb(Arm32Buf *b);

#endif
