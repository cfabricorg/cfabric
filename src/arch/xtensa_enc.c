/* Xtensa LX6/LX7 instruction encoder.  See xtensa_enc.h for the format notes
 * and tests/backends/xtensa/test_xtensa_enc.py for the assembler cross-check. */
#include "xtensa_enc.h"

uint32_t xt_rrr(uint8_t op8, unsigned r, unsigned s, unsigned t) {
    return ((uint32_t)op8 << 16) | ((r & 0xFu) << 12) |
           ((s & 0xFu) << 8) | ((t & 0xFu) << 4);
}

uint32_t xt_add(unsigned r, unsigned s, unsigned t)  { return xt_rrr(0x80, r, s, t); }
uint32_t xt_sub(unsigned r, unsigned s, unsigned t)  { return xt_rrr(0xC0, r, s, t); }
uint32_t xt_and(unsigned r, unsigned s, unsigned t)  { return xt_rrr(0x10, r, s, t); }
uint32_t xt_or(unsigned r, unsigned s, unsigned t)   { return xt_rrr(0x20, r, s, t); }
uint32_t xt_xor(unsigned r, unsigned s, unsigned t)  { return xt_rrr(0x30, r, s, t); }
uint32_t xt_mull(unsigned r, unsigned s, unsigned t) { return xt_rrr(0x82, r, s, t); }
uint32_t xt_quos(unsigned r, unsigned s, unsigned t) { return xt_rrr(0xD2, r, s, t); }
uint32_t xt_quou(unsigned r, unsigned s, unsigned t) { return xt_rrr(0xC2, r, s, t); }
uint32_t xt_rems(unsigned r, unsigned s, unsigned t) { return xt_rrr(0xF2, r, s, t); }
uint32_t xt_remu(unsigned r, unsigned s, unsigned t) { return xt_rrr(0xE2, r, s, t); }
uint32_t xt_mul16u(unsigned r, unsigned s, unsigned t) { return xt_rrr(0xC1, r, s, t); }
uint32_t xt_mul16s(unsigned r, unsigned s, unsigned t) { return xt_rrr(0xD1, r, s, t); }
uint32_t xt_min(unsigned r, unsigned s, unsigned t)  { return xt_rrr(0x43, r, s, t); }
uint32_t xt_max(unsigned r, unsigned s, unsigned t)  { return xt_rrr(0x53, r, s, t); }
uint32_t xt_movnez(unsigned r, unsigned s, unsigned t) { return xt_rrr(0x93, r, s, t); }
uint32_t xt_moveqz(unsigned r, unsigned s, unsigned t) { return xt_rrr(0x83, r, s, t); }

uint32_t xt_mov(unsigned r, unsigned s) { return xt_or(r, s, s); }

uint32_t xt_addi(unsigned r, unsigned s, int imm8) {
    return (((uint32_t)imm8 & 0xFFu) << 16) | (0xCu << 12) |
           ((s & 0xFu) << 8) | ((r & 0xFu) << 4) | 0x2u;
}

uint32_t xt_movi(unsigned r, int imm12) {
    uint32_t u = (uint32_t)imm12 & 0xFFFu;
    return ((u & 0xFFu) << 16) | (((u >> 8) & 0xFu) << 8) |
           (0xAu << 12) | ((r & 0xFu) << 4) | 0x2u;
}

static uint32_t xt_mem(unsigned op_hi, unsigned r, unsigned s,
                       unsigned byte_off, unsigned scale) {
    unsigned imm = byte_off / scale;
    return ((imm & 0xFFu) << 16) | ((op_hi & 0xFu) << 12) |
           ((s & 0xFu) << 8) | ((r & 0xFu) << 4) | 0x2u;
}

uint32_t xt_l32i(unsigned r, unsigned s, unsigned off)  { return xt_mem(0x2, r, s, off, 4); }
uint32_t xt_s32i(unsigned r, unsigned s, unsigned off)  { return xt_mem(0x6, r, s, off, 4); }
uint32_t xt_l8ui(unsigned r, unsigned s, unsigned off)  { return xt_mem(0x0, r, s, off, 1); }
uint32_t xt_s8i(unsigned r, unsigned s, unsigned off)   { return xt_mem(0x4, r, s, off, 1); }
uint32_t xt_l16ui(unsigned r, unsigned s, unsigned off) { return xt_mem(0x1, r, s, off, 2); }
uint32_t xt_l16si(unsigned r, unsigned s, unsigned off) { return xt_mem(0x9, r, s, off, 2); }
uint32_t xt_s16i(unsigned r, unsigned s, unsigned off)  { return xt_mem(0x5, r, s, off, 2); }

uint32_t xt_l32r(unsigned r, int imm16) {
    return (((uint32_t)imm16 & 0xFFFFu) << 8) | ((r & 0xFu) << 4) | 0x1u;
}

static uint32_t xt_branch(unsigned op_hi, unsigned s, unsigned t, int disp8) {
    return (((uint32_t)disp8 & 0xFFu) << 16) | ((op_hi & 0xFu) << 12) |
           ((s & 0xFu) << 8) | ((t & 0xFu) << 4) | 0x7u;
}

uint32_t xt_beq(unsigned s, unsigned t, int d)  { return xt_branch(0x1, s, t, d); }
uint32_t xt_bne(unsigned s, unsigned t, int d)  { return xt_branch(0x9, s, t, d); }
uint32_t xt_blt(unsigned s, unsigned t, int d)  { return xt_branch(0x2, s, t, d); }
uint32_t xt_bge(unsigned s, unsigned t, int d)  { return xt_branch(0xA, s, t, d); }
uint32_t xt_bltu(unsigned s, unsigned t, int d) { return xt_branch(0x3, s, t, d); }
uint32_t xt_bgeu(unsigned s, unsigned t, int d) { return xt_branch(0xB, s, t, d); }

uint32_t xt_beqz(unsigned s, int disp12) {
    return (((uint32_t)disp12 & 0xFFFu) << 12) | ((s & 0xFu) << 8) | (0x1u << 4) | 0x6u;
}
uint32_t xt_bnez(unsigned s, int disp12) {
    return (((uint32_t)disp12 & 0xFFFu) << 12) | ((s & 0xFu) << 8) | (0x5u << 4) | 0x6u;
}

uint32_t xt_j(int imm16_words) {
    return (((uint32_t)imm16_words & 0xFFFFu) << 8) | 0x6u;
}
uint32_t xt_call0(int imm20_bytes) {
    return (((uint32_t)imm20_bytes & 0xFFFFFu) << 4) | 0x5u;
}

uint32_t xt_ssl(unsigned s)  { return (0x4u << 20) | (0x1u << 12) | ((s & 0xFu) << 8); }
uint32_t xt_ssr(unsigned s)  { return (0x4u << 20) | ((s & 0xFu) << 8); }
uint32_t xt_ssai(unsigned imm8) {
    return (0x4u << 20) | (0x4u << 12) | (((uint32_t)imm8 & 0xFu) << 8) |
           ((((uint32_t)imm8 >> 4) & 0xFu) << 4);
}
uint32_t xt_sll(unsigned r, unsigned s) { return (0xA1u << 16) | ((r & 0xFu) << 12) | ((s & 0xFu) << 8); }
uint32_t xt_srl(unsigned r, unsigned s) { return (0x91u << 16) | ((r & 0xFu) << 12) | ((s & 0xFu) << 4); }
uint32_t xt_sra(unsigned r, unsigned s) { return (0xB1u << 16) | ((r & 0xFu) << 12) | ((s & 0xFu) << 4); }

uint32_t xt_neg(unsigned r, unsigned s) { return (0x60u << 16) | ((r & 0xFu) << 12) | ((s & 0xFu) << 4); }
uint32_t xt_abs(unsigned r, unsigned s) { return xt_neg(r, s) | 0x100u; }
uint32_t xt_nsau(unsigned r, unsigned s) {
    return (0x4u << 20) | (0xFu << 12) | ((s & 0xFu) << 8) | ((r & 0xFu) << 4);
}
uint32_t xt_nsa(unsigned r, unsigned s) {
    return (0x4u << 20) | (0xEu << 12) | ((s & 0xFu) << 8) | ((r & 0xFu) << 4);
}

uint32_t xt_jx(unsigned s)      { return (0xAu << 4) | ((s & 0xFu) << 8); }
uint32_t xt_callx0(unsigned s)  { return (0xCu << 4) | ((s & 0xFu) << 8); }
uint32_t xt_ret(void)     { return 0x000080u; }
uint32_t xt_nop(void)     { return 0x0020F0u; }
uint32_t xt_nop_n(void)   { return 0xF03Du; }

/* --- 16-bit density forms -------------------------------------------------
 * Field layouts (little-endian instruction word):
 *   ADDI.N  (r<<12)|(s<<8)|(imm<<4)|0xB     imm -1 encoded as 0, else 1..15
 *   MOVI.N  (imm[3:0]<<12)|(r<<8)|(imm[6:4]<<4)|0xC
 *   L32I.N  ((off/4)<<12)|(s<<8)|(r<<4)|0x8
 *   S32I.N  same with 0x9
 *   ADD.N   (r<<12)|(s<<8)|(t<<4)|0xA
 *   MOV.N   (s<<8)|(r<<4)|0xD
 *   BEQZ.N  (imm6[3:0]<<12)|(s<<8)|((8+imm6[5:4])<<4)|0xC
 *   BNEZ.N  same, with bit 6 set (0xC+imm6[5:4])
 */
uint32_t xt_addi_n(unsigned r, unsigned s, int imm) {
    unsigned n = (imm == -1) ? 0u : ((unsigned)imm & 0xFu);
    return ((r & 0xFu) << 12) | ((s & 0xFu) << 8) | (n << 4) | 0xBu;
}
uint32_t xt_movi_n(unsigned r, int imm) {
    uint32_t u = (uint32_t)imm & 0x7Fu;
    return ((u & 0xFu) << 12) | ((r & 0xFu) << 8) |
           (((u >> 4) & 0x7u) << 4) | 0xCu;
}
uint32_t xt_l32i_n(unsigned r, unsigned s, unsigned byte_off) {
    return ((((byte_off / 4u) & 0xFu) << 12) | ((s & 0xFu) << 8) |
            ((r & 0xFu) << 4) | 0x8u);
}
uint32_t xt_s32i_n(unsigned r, unsigned s, unsigned byte_off) {
    return xt_l32i_n(r, s, byte_off) | 0x1u;
}
uint32_t xt_add_n(unsigned r, unsigned s, unsigned t) {
    return ((r & 0xFu) << 12) | ((s & 0xFu) << 8) | ((t & 0xFu) << 4) | 0xAu;
}
uint32_t xt_mov_n(unsigned r, unsigned s) {
    return ((s & 0xFu) << 8) | ((r & 0xFu) << 4) | 0xDu;
}
uint32_t xt_ret_n(void) { return 0xF00Du; }

static uint32_t xt_brz_n(unsigned s, unsigned imm6, unsigned nz) {
    unsigned hi = (imm6 >> 4) & 0x3u;
    return ((imm6 & 0xFu) << 12) | ((s & 0xFu) << 8) |
           ((8u + hi + (nz ? 4u : 0u)) << 4) | 0xCu;
}
uint32_t xt_beqz_n(unsigned s, unsigned imm6) { return xt_brz_n(s, imm6, 0); }
uint32_t xt_bnez_n(unsigned s, unsigned imm6) { return xt_brz_n(s, imm6, 1); }
uint32_t xt_isync(void)   { return 0x002000u; }
uint32_t xt_rsync(void)   { return 0x002010u; }
uint32_t xt_memw(void)    { return 0x0020C0u; }
uint32_t xt_dsync(void)   { return 0x002030u; }
uint32_t xt_esync(void)   { return 0x002020u; }
uint32_t xt_simcall(void) { return 0x005100u; }

void xt_put24(uint8_t *buf, uint32_t *len, uint32_t insn) {
    buf[(*len)++] = (uint8_t)(insn & 0xFFu);
    buf[(*len)++] = (uint8_t)((insn >> 8) & 0xFFu);
    buf[(*len)++] = (uint8_t)((insn >> 16) & 0xFFu);
}

void xt_put16(uint8_t *buf, uint32_t *len, uint32_t insn) {
    buf[(*len)++] = (uint8_t)(insn & 0xFFu);
    buf[(*len)++] = (uint8_t)((insn >> 8) & 0xFFu);
}
