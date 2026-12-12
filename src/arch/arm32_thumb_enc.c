/* ============================================================================
 * CFabric — ARM 32-bit Thumb-2 (T32) Instruction Encoder
 *
 * Branch helpers take the raw PC-relative displacement D (the assembler's
 * `#imm`), because Thumb's PC is the instruction address + 4.  A caller that
 * knows the target address computes D = target - (instruction address + 4).
 * ============================================================================ */
#include "arm32_thumb_enc.h"

/* --- 16-bit forms --------------------------------------------------------- */

void thumb_movs_imm(Arm32Buf *b, uint8_t rd, uint8_t imm8) {
    arm32_emit16(b, (uint16_t)(0x2000u | ((rd & 7u) << 8) | imm8));
}

void thumb_mov(Arm32Buf *b, uint8_t rd, uint8_t rm) {
    /* MOV (register) T1: 0100 0110 D Rm(4) Rd(4) */
    arm32_emit16(b, (uint16_t)(0x4600u | ((rm & 8u) << 4) | ((rm & 7u) << 3) |
                               ((rd & 8u) << 4) | (rd & 7u)));
}

void thumb_adds_reg(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t rm) {
    arm32_emit16(b, (uint16_t)(0x1800u | ((rm & 7u) << 6) | ((rn & 7u) << 3) | (rd & 7u)));
}
void thumb_adds_imm3(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t imm3) {
    arm32_emit16(b, (uint16_t)(0x1C00u | ((imm3 & 7u) << 6) | ((rn & 7u) << 3) | (rd & 7u)));
}
void thumb_adds_imm8(Arm32Buf *b, uint8_t rd, uint8_t imm8) {
    arm32_emit16(b, (uint16_t)(0x3000u | ((rd & 7u) << 8) | imm8));
}
void thumb_subs_reg(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t rm) {
    arm32_emit16(b, (uint16_t)(0x1A00u | ((rm & 7u) << 6) | ((rn & 7u) << 3) | (rd & 7u)));
}
void thumb_subs_imm3(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t imm3) {
    arm32_emit16(b, (uint16_t)(0x1E00u | ((imm3 & 7u) << 6) | ((rn & 7u) << 3) | (rd & 7u)));
}
void thumb_subs_imm8(Arm32Buf *b, uint8_t rd, uint8_t imm8) {
    arm32_emit16(b, (uint16_t)(0x3800u | ((rd & 7u) << 8) | imm8));
}
void thumb_ands(Arm32Buf *b, uint8_t rd, uint8_t rm) {
    arm32_emit16(b, (uint16_t)(0x4000u | ((rm & 7u) << 3) | (rd & 7u)));
}
void thumb_eors(Arm32Buf *b, uint8_t rd, uint8_t rm) {
    arm32_emit16(b, (uint16_t)(0x4040u | ((rm & 7u) << 3) | (rd & 7u)));
}
void thumb_orrs(Arm32Buf *b, uint8_t rd, uint8_t rm) {
    arm32_emit16(b, (uint16_t)(0x4300u | ((rm & 7u) << 3) | (rd & 7u)));
}
void thumb_lsls_imm(Arm32Buf *b, uint8_t rd, uint8_t rm, uint8_t imm5) {
    arm32_emit16(b, (uint16_t)(0x0000u | ((imm5 & 31u) << 6) | ((rm & 7u) << 3) | (rd & 7u)));
}
void thumb_lsrs_imm(Arm32Buf *b, uint8_t rd, uint8_t rm, uint8_t imm5) {
    arm32_emit16(b, (uint16_t)(0x0800u | ((imm5 & 31u) << 6) | ((rm & 7u) << 3) | (rd & 7u)));
}
void thumb_asrs_imm(Arm32Buf *b, uint8_t rd, uint8_t rm, uint8_t imm5) {
    arm32_emit16(b, (uint16_t)(0x1000u | ((imm5 & 31u) << 6) | ((rm & 7u) << 3) | (rd & 7u)));
}
void thumb_lsls(Arm32Buf *b, uint8_t rd, uint8_t rs) {
    arm32_emit16(b, (uint16_t)(0x4080u | ((rs & 7u) << 3) | (rd & 7u)));
}
void thumb_lsrs(Arm32Buf *b, uint8_t rd, uint8_t rs) {
    arm32_emit16(b, (uint16_t)(0x40C0u | ((rs & 7u) << 3) | (rd & 7u)));
}
void thumb_asrs(Arm32Buf *b, uint8_t rd, uint8_t rs) {
    arm32_emit16(b, (uint16_t)(0x4100u | ((rs & 7u) << 3) | (rd & 7u)));
}
void thumb_muls(Arm32Buf *b, uint8_t rd, uint8_t rm) {
    arm32_emit16(b, (uint16_t)(0x4340u | ((rm & 7u) << 3) | (rd & 7u)));
}
void thumb_mvns(Arm32Buf *b, uint8_t rd, uint8_t rm) {
    arm32_emit16(b, (uint16_t)(0x43C0u | ((rm & 7u) << 3) | (rd & 7u)));
}
void thumb_negs(Arm32Buf *b, uint8_t rd, uint8_t rm) {
    arm32_emit16(b, (uint16_t)(0x4240u | ((rm & 7u) << 3) | (rd & 7u)));
}
void thumb_cmp_reg(Arm32Buf *b, uint8_t rn, uint8_t rm) {
    arm32_emit16(b, (uint16_t)(0x4280u | ((rm & 7u) << 3) | (rn & 7u)));
}
void thumb_cmp_imm(Arm32Buf *b, uint8_t rn, uint8_t imm8) {
    arm32_emit16(b, (uint16_t)(0x2800u | ((rn & 7u) << 8) | imm8));
}
void thumb_ldr_imm(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t imm5) {
    arm32_emit16(b, (uint16_t)(0x6800u | ((imm5 & 31u) << 6) | ((rn & 7u) << 3) | (rd & 7u)));
}
void thumb_str_imm(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t imm5) {
    arm32_emit16(b, (uint16_t)(0x6000u | ((imm5 & 31u) << 6) | ((rn & 7u) << 3) | (rd & 7u)));
}
void thumb_ldrb_imm(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t imm5) {
    arm32_emit16(b, (uint16_t)(0x7800u | ((imm5 & 31u) << 6) | ((rn & 7u) << 3) | (rd & 7u)));
}
void thumb_strb_imm(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t imm5) {
    arm32_emit16(b, (uint16_t)(0x7000u | ((imm5 & 31u) << 6) | ((rn & 7u) << 3) | (rd & 7u)));
}
void thumb_ldrh_imm(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t imm5) {
    arm32_emit16(b, (uint16_t)(0x8800u | ((imm5 & 31u) << 6) | ((rn & 7u) << 3) | (rd & 7u)));
}
void thumb_strh_imm(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t imm5) {
    arm32_emit16(b, (uint16_t)(0x8000u | ((imm5 & 31u) << 6) | ((rn & 7u) << 3) | (rd & 7u)));
}
void thumb_ldr_reg(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t rm) {
    arm32_emit16(b, (uint16_t)(0x5800u | ((rm & 7u) << 6) | ((rn & 7u) << 3) | (rd & 7u)));
}
void thumb_str_reg(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t rm) {
    arm32_emit16(b, (uint16_t)(0x5000u | ((rm & 7u) << 6) | ((rn & 7u) << 3) | (rd & 7u)));
}
void thumb_ldr_literal(Arm32Buf *b, uint8_t rd, uint8_t imm8) {
    arm32_emit16(b, (uint16_t)(0x4800u | ((rd & 7u) << 8) | imm8));
}
void thumb_push(Arm32Buf *b, uint32_t reg_list) {
    arm32_emit16(b, (uint16_t)(0xB400u | (reg_list & 0xFFu) | ((reg_list >> 6) & 0x100u)));
}
void thumb_pop(Arm32Buf *b, uint32_t reg_list) {
    arm32_emit16(b, (uint16_t)(0xBC00u | (reg_list & 0xFFu) | ((reg_list >> 7) & 0x100u)));
}
void thumb_b(Arm32Buf *b, int32_t offset) {
    arm32_emit16(b, (uint16_t)(0xE000u | (((uint32_t)offset >> 1) & 0x7FFu)));
}
void thumb_bcond(Arm32Buf *b, uint8_t cc, int32_t offset) {
    arm32_emit16(b, (uint16_t)(0xD000u | ((cc & 0xFu) << 8) |
                               (((uint32_t)offset >> 1) & 0xFFu)));
}
void thumb_bx(Arm32Buf *b, uint8_t rm) {
    arm32_emit16(b, (uint16_t)(0x4700u | ((rm & 0xFu) << 3)));
}
void thumb_blx(Arm32Buf *b, uint8_t rm) {
    arm32_emit16(b, (uint16_t)(0x4780u | ((rm & 0xFu) << 3)));
}
void thumb_it(Arm32Buf *b, uint8_t cc, uint8_t mask) {
    arm32_emit16(b, (uint16_t)(0xBF00u | ((cc & 0xFu) << 4) | (mask & 0xFu)));
}

/* --- 32-bit Thumb-2 forms -------------------------------------------------- */

void thumb_bl(Arm32Buf *b, int32_t offset) {
    uint32_t d = (uint32_t)offset;
    uint32_t s = (d >> 24) & 1u, i1 = (d >> 23) & 1u, i2 = (d >> 22) & 1u;
    uint32_t j1 = (~(i1 ^ s)) & 1u, j2 = (~(i2 ^ s)) & 1u;
    arm32_emit16(b, (uint16_t)(0xF000u | (s << 10) | ((d >> 12) & 0x3FFu)));
    arm32_emit16(b, (uint16_t)(0xD000u | (j1 << 13) | (j2 << 11) | ((d >> 1) & 0x7FFu)));
}

void thumb_b_w(Arm32Buf *b, int32_t offset) {
    uint32_t d = (uint32_t)offset;
    uint32_t s = (d >> 24) & 1u, i1 = (d >> 23) & 1u, i2 = (d >> 22) & 1u;
    uint32_t j1 = (~(i1 ^ s)) & 1u, j2 = (~(i2 ^ s)) & 1u;
    arm32_emit16(b, (uint16_t)(0xF000u | (s << 10) | ((d >> 12) & 0x3FFu)));
    arm32_emit16(b, (uint16_t)(0x9000u | (j1 << 13) | (j2 << 11) | ((d >> 1) & 0x7FFu)));
}

void thumb_bcond_w(Arm32Buf *b, uint8_t cc, int32_t offset) {
    /* B<c>.W (T3): the J bits hold I1/I2 directly (no S inversion). */
    uint32_t d = (uint32_t)offset;
    uint32_t s = (d >> 20) & 1u, i1 = (d >> 19) & 1u, i2 = (d >> 18) & 1u;
    arm32_emit16(b, (uint16_t)(0xF000u | (s << 10) | ((cc & 0xFu) << 6) |
                               ((d >> 12) & 0x3Fu)));
    arm32_emit16(b, (uint16_t)(0x8000u | (i1 << 13) | (i2 << 11) | ((d >> 1) & 0x7FFu)));
}

void thumb_movw(Arm32Buf *b, uint8_t rd, uint16_t imm) {
    arm32_emit16(b, (uint16_t)(0xF240u | (((imm >> 11) & 1u) << 10) | ((imm >> 12) & 0xFu)));
    arm32_emit16(b, (uint16_t)((((imm >> 8) & 7u) << 12) | ((rd & 0xFu) << 8) | (imm & 0xFFu)));
}
void thumb_movt(Arm32Buf *b, uint8_t rd, uint16_t imm) {
    arm32_emit16(b, (uint16_t)(0xF2C0u | (((imm >> 11) & 1u) << 10) | ((imm >> 12) & 0xFu)));
    arm32_emit16(b, (uint16_t)((((imm >> 8) & 7u) << 12) | ((rd & 0xFu) << 8) | (imm & 0xFFu)));
}
void thumb_sdiv(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t rm) {
    arm32_emit16(b, (uint16_t)(0xFB90u | (rn & 0xFu)));
    arm32_emit16(b, (uint16_t)(0xF0F0u | ((rd & 0xFu) << 8) | (rm & 0xFu)));
}
void thumb_udiv(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t rm) {
    arm32_emit16(b, (uint16_t)(0xFBB0u | (rn & 0xFu)));
    arm32_emit16(b, (uint16_t)(0xF0F0u | ((rd & 0xFu) << 8) | (rm & 0xFu)));
}
void thumb_mla(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t rm, uint8_t ra) {
    arm32_emit16(b, (uint16_t)(0xFB00u | (rn & 0xFu)));
    arm32_emit16(b, (uint16_t)(((ra & 0xFu) << 12) | ((rd & 0xFu) << 8) | (rm & 0xFu)));
}
void thumb_alu_w(Arm32Buf *b, uint8_t op, uint8_t rd, uint8_t rn, uint8_t rm) {
    uint16_t hw1, hw2 = (uint16_t)(((rd & 0xFu) << 8) | (rm & 0xFu));
    switch (op) {
    case ARM_OP_ADD: hw1 = (uint16_t)(0xEB00u | (rn & 0xFu)); break;
    case ARM_OP_SUB: hw1 = (uint16_t)(0xEBA0u | (rn & 0xFu)); break;
    case ARM_OP_AND: hw1 = (uint16_t)(0xEA00u | (rn & 0xFu)); break;
    case ARM_OP_ORR: hw1 = (uint16_t)(0xEA40u | (rn & 0xFu)); break;
    case ARM_OP_EOR: hw1 = (uint16_t)(0xEA80u | (rn & 0xFu)); break;
    case ARM_OP_MOV: hw1 = 0xEA4Fu; break;
    case ARM_OP_CMP: hw1 = (uint16_t)(0xEBB0u | (rn & 0xFu)); hw2 = (uint16_t)(0x0F00u | (rm & 0xFu)); break;
    default: hw1 = (uint16_t)(0xEB00u | (rn & 0xFu)); break;
    }
    arm32_emit16(b, hw1);
    arm32_emit16(b, hw2);
}
void thumb_ldr_w(Arm32Buf *b, uint8_t rd, uint8_t rn, uint16_t offset) {
    arm32_emit16(b, (uint16_t)(0xF8D0u | (rn & 0xFu)));
    arm32_emit16(b, (uint16_t)(((rd & 0xFu) << 12) | (offset & 0xFFFu)));
}
void thumb_str_w(Arm32Buf *b, uint8_t rd, uint8_t rn, uint16_t offset) {
    arm32_emit16(b, (uint16_t)(0xF8C0u | (rn & 0xFu)));
    arm32_emit16(b, (uint16_t)(((rd & 0xFu) << 12) | (offset & 0xFFFu)));
}
void thumb_dsb(Arm32Buf *b) { arm32_emit16(b, 0xF3BFu); arm32_emit16(b, 0x8F4Fu); }
void thumb_dmb(Arm32Buf *b) { arm32_emit16(b, 0xF3BFu); arm32_emit16(b, 0x8F5Fu); }
void thumb_isb(Arm32Buf *b) { arm32_emit16(b, 0xF3BFu); arm32_emit16(b, 0x8F6Fu); }
