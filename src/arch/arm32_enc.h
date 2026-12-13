/* ============================================================================
 * CFabric — ARM 32-bit (AArch32, ARMv7-A) A32 Instruction Encoder
 *
 * All helpers append one 32-bit ARM (A32) instruction to an Arm32Buf.
 * Conditional execution is part of the encoding: pass a condition code to the
 * helpers that take one, AL otherwise.
 * ============================================================================ */
#ifndef CF_ARM32_ENC_H
#define CF_ARM32_ENC_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint8_t *buf;
    uint32_t off;
    uint32_t cap;
    bool     measure;
    bool     t32;      /* Thumb state: store a 32-bit instruction's first
                        * (most-significant) halfword at the lower address */
} Arm32Buf;

enum {
    ARM_R0 = 0,  ARM_R1 = 1,  ARM_R2 = 2,  ARM_R3 = 3,
    ARM_R4 = 4,  ARM_R5 = 5,  ARM_R6 = 6,  ARM_R7 = 7,
    ARM_R8 = 8,  ARM_R9 = 9,  ARM_R10 = 10, ARM_R11 = 11,
    ARM_R12 = 12, ARM_SP = 13, ARM_LR = 14, ARM_PC = 15
};

/* Condition codes (the top 4 bits of every A32 instruction). */
enum {
    ARM_CC_EQ = 0, ARM_CC_NE = 1, ARM_CC_CS = 2, ARM_CC_CC = 3,
    ARM_CC_MI = 4, ARM_CC_PL = 5, ARM_CC_VS = 6, ARM_CC_VC = 7,
    ARM_CC_HI = 8, ARM_CC_LS = 9, ARM_CC_GE = 10, ARM_CC_LT = 11,
    ARM_CC_GT = 12, ARM_CC_LE = 13, ARM_CC_AL = 14
};

/* Data-processing opcodes (bits 24..21). */
enum {
    ARM_OP_AND = 0, ARM_OP_EOR = 1, ARM_OP_SUB = 2, ARM_OP_RSB = 3,
    ARM_OP_ADD = 4, ARM_OP_ADC = 5, ARM_OP_SBC = 6, ARM_OP_RSC = 7,
    ARM_OP_TST = 8, ARM_OP_TEQ = 9, ARM_OP_CMP = 10, ARM_OP_CMN = 11,
    ARM_OP_ORR = 12, ARM_OP_MOV = 13, ARM_OP_BIC = 14, ARM_OP_MVN = 15
};

/* Shift types for register-operand data processing and load/store. */
enum { ARM_SH_LSL = 0, ARM_SH_LSR = 1, ARM_SH_ASR = 2, ARM_SH_ROR = 3 };

void arm32_emit(Arm32Buf *b, uint32_t word);
/* Append one 16-bit Thumb halfword (Thumb code is halfword-aligned). */
void arm32_emit16(Arm32Buf *b, uint16_t hw);

/* Rotated 8-bit immediate encoding. Returns false when `value` is not
 * representable as imm8 ROR (2 * rotate). */
bool arm32_enc_imm(uint32_t value, uint32_t *imm12);

/* Data processing: immediate and register (with optional immediate shift). */
void arm32_dp_imm(Arm32Buf *b, uint8_t cc, uint8_t op, bool s,
                  uint8_t rn, uint8_t rd, uint32_t imm);
void arm32_dp_reg(Arm32Buf *b, uint8_t cc, uint8_t op, bool s,
                  uint8_t rn, uint8_t rd, uint8_t rm,
                  uint8_t shift_type, uint8_t shift_imm);
void arm32_dp_reg_shift(Arm32Buf *b, uint8_t cc, uint8_t op, bool s,
                        uint8_t rn, uint8_t rd, uint8_t rm, uint8_t rs,
                        uint8_t shift_type);

/* Convenience wrappers. */
void arm32_mov_reg(Arm32Buf *b, uint8_t rd, uint8_t rm);
void arm32_mov_imm(Arm32Buf *b, uint8_t rd, uint32_t imm);
void arm32_cmp_reg(Arm32Buf *b, uint8_t rn, uint8_t rm);
void arm32_cmp_imm(Arm32Buf *b, uint8_t rn, uint32_t imm);
void arm32_tst_reg(Arm32Buf *b, uint8_t rn, uint8_t rm);

/* 32-bit constant materialisation (MOVW / MOVT). */
void arm32_movw(Arm32Buf *b, uint8_t rd, uint16_t imm);
void arm32_movt(Arm32Buf *b, uint8_t rd, uint16_t imm);
void arm32_mov32(Arm32Buf *b, uint8_t rd, uint32_t value);

/* Multiply / divide / bit counts. */
void arm32_mul(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t rm);
void arm32_mla(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t rm, uint8_t ra);
/* 64-bit products: RdLo:RdHi = Rn * Rm. */
void arm32_smull(Arm32Buf *b, uint8_t rdlo, uint8_t rdhi, uint8_t rn, uint8_t rm);
void arm32_umull(Arm32Buf *b, uint8_t rdlo, uint8_t rdhi, uint8_t rn, uint8_t rm);
/* Byte/halfword sign and zero extension (ARMv6+). */
void arm32_sxtb(Arm32Buf *b, uint8_t rd, uint8_t rm);
void arm32_sxth(Arm32Buf *b, uint8_t rd, uint8_t rm);
void arm32_uxtb(Arm32Buf *b, uint8_t rd, uint8_t rm);
void arm32_uxth(Arm32Buf *b, uint8_t rd, uint8_t rm);
void arm32_sdiv(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t rm);
void arm32_udiv(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t rm);
void arm32_clz(Arm32Buf *b, uint8_t rd, uint8_t rm);
void arm32_rbit(Arm32Buf *b, uint8_t rd, uint8_t rm);

/* Loads / stores. `offset` is a signed 12-bit byte offset for the word/byte
 * forms, a signed 8-bit offset for the halfword/signed forms. */
void arm32_ldr_imm(Arm32Buf *b, uint8_t rd, uint8_t rn, int32_t offset);
void arm32_str_imm(Arm32Buf *b, uint8_t rd, uint8_t rn, int32_t offset);
void arm32_ldrb_imm(Arm32Buf *b, uint8_t rd, uint8_t rn, int32_t offset);
void arm32_strb_imm(Arm32Buf *b, uint8_t rd, uint8_t rn, int32_t offset);
void arm32_ldrh_imm(Arm32Buf *b, uint8_t rd, uint8_t rn, int32_t offset);
void arm32_strh_imm(Arm32Buf *b, uint8_t rd, uint8_t rn, int32_t offset);
void arm32_ldrsb_imm(Arm32Buf *b, uint8_t rd, uint8_t rn, int32_t offset);
void arm32_ldrsh_imm(Arm32Buf *b, uint8_t rd, uint8_t rn, int32_t offset);
void arm32_ldr_reg(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t rm, uint8_t shift_imm);
void arm32_str_reg(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t rm, uint8_t shift_imm);
/* PC-relative literal load: base is (address of instruction + 8). */
void arm32_ldr_literal(Arm32Buf *b, uint8_t rd, int32_t offset);

/* Control flow. Branch offsets are byte displacements from the branch
 * instruction itself and are encoded relative to PC (address + 8). */
void arm32_b(Arm32Buf *b, int32_t offset);
void arm32_bl(Arm32Buf *b, int32_t offset);
void arm32_bx(Arm32Buf *b, uint8_t rm);
void arm32_blx(Arm32Buf *b, uint8_t rm);
void arm32_bcond(Arm32Buf *b, uint8_t cc, int32_t offset);

/* Stack and system. */
void arm32_push(Arm32Buf *b, uint32_t reg_mask);
void arm32_pop(Arm32Buf *b, uint32_t reg_mask);
void arm32_dmb(Arm32Buf *b);
void arm32_dsb(Arm32Buf *b);
void arm32_isb(Arm32Buf *b);
/* Exclusive monitors for 1-, 2- and 4-byte atomics (ARMv7). */
void arm32_ldrex(Arm32Buf *b, uint8_t rt, uint8_t rn, uint32_t width);
void arm32_strex(Arm32Buf *b, uint8_t rd, uint8_t rt, uint8_t rn, uint32_t width);
void arm32_svc(Arm32Buf *b, uint32_t imm24);
void arm32_udf(Arm32Buf *b);

/* ---- VFP (ARMv7 VFPv3-D16, single/double) --------------------------------
 * Single-precision register numbers passed to these helpers must be even
 * (s0, s2, s4, ...): an even s register is the low half of d(s/2) and needs
 * no half-selector bits. */
void arm32_vfp_arith(Arm32Buf *b, uint8_t opc, uint8_t vd, uint8_t vn, uint8_t vm,
                     bool dbl, bool sub);   /* opc: 2=mul, 3=add/sub, 8=div */
void arm32_vmov_f(Arm32Buf *b, uint8_t vd, uint8_t vm, bool dbl);
void arm32_vneg(Arm32Buf *b, uint8_t vd, uint8_t vm, bool dbl);
void arm32_vabs(Arm32Buf *b, uint8_t vd, uint8_t vm, bool dbl);
void arm32_vsqrt(Arm32Buf *b, uint8_t vd, uint8_t vm, bool dbl);
void arm32_vcmp(Arm32Buf *b, uint8_t vd, uint8_t vm, bool dbl);
void arm32_vmrs_apsr(Arm32Buf *b);
void arm32_vcvt_f64_f32(Arm32Buf *b, uint8_t vd, uint8_t vs);
void arm32_vcvt_f32_f64(Arm32Buf *b, uint8_t vs, uint8_t vd);
/* Integer <-> floating point. `dbl` selects the float width; `is_signed`
 * the integer signedness; `to_int` the direction. */
void arm32_vcvt_fp_int(Arm32Buf *b, uint8_t vd, uint8_t vm, bool dbl,
                      bool is_signed, bool to_int);
void arm32_vmov_core_to_fp(Arm32Buf *b, uint8_t vd, uint8_t rm, bool dbl);
void arm32_vmov_fp_to_core(Arm32Buf *b, uint8_t rd, uint8_t vm, bool dbl);
/* Doubleword transfers between a d register and two core registers (rt holds
 * the least-significant word). */
void arm32_vmov_core_to_d(Arm32Buf *b, uint8_t vd, uint8_t rt, uint8_t rt2);
void arm32_vmov_d_to_core(Arm32Buf *b, uint8_t rt, uint8_t rt2, uint8_t vd);
void arm32_vldr(Arm32Buf *b, uint8_t vd, uint8_t rn, int32_t off, bool dbl);
void arm32_vstr(Arm32Buf *b, uint8_t vd, uint8_t rn, int32_t off, bool dbl);
void arm32_vpush(Arm32Buf *b, uint8_t first_d, uint8_t count);
void arm32_vpop(Arm32Buf *b, uint8_t first_d, uint8_t count);

#endif
