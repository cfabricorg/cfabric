/* ============================================================================
 * CFabric — RISC-V 64-bit compressed (RVC, "C" extension) encoders.
 *
 * Every helper returns the 16-bit instruction word.  The emitter checks the
 * operand constraints (register windows, immediate ranges) before calling
 * these; the helpers themselves assume valid operands.  Byte-for-byte
 * cross-checked against LLVM's RISC-V assembler by tests/backends/rv64/test_rv64_enc.py.
 *
 * RV64C subsets implemented:
 *   c.addi, c.addiw, c.li, c.mv, c.add, c.sub/and/or/xor,
 *   c.slli/srli/srai, c.ld/c.sd, c.lw/c.sw, c.ldsp/c.sdsp,
 *   c.addi16sp, c.addi4spn, c.j, c.beqz/c.bnez, c.jr, c.jalr, c.nop
 * ============================================================================ */
#ifndef CF_RV64_ENC_H
#define CF_RV64_ENC_H

#include <stdint.h>

/* CI-format ALU imm forms (quadrant 1).  imm is -32..31; c.addi/c.addiw
 * require rd != x0 and imm != 0, c.li only requires rd != x0. */
uint16_t rvc_addi(unsigned rd, int imm);
uint16_t rvc_addiw(unsigned rd, int imm);
uint16_t rvc_li(unsigned rd, int imm);

/* Register moves/ALU (quadrant 2 and the CA format). */
uint16_t rvc_mv(unsigned rd, unsigned rs2);      /* both != x0 */
uint16_t rvc_add(unsigned rd, unsigned rs2);     /* both != x0 */
uint16_t rvc_sub(unsigned rd, unsigned rs2);     /* rd, rs2 in x8..x15 */
uint16_t rvc_xor(unsigned rd, unsigned rs2);
uint16_t rvc_or(unsigned rd, unsigned rs2);
uint16_t rvc_and(unsigned rd, unsigned rs2);

/* Shifts: rd != x0, shamt 1..63. */
uint16_t rvc_slli(unsigned rd, unsigned shamt);
uint16_t rvc_srli(unsigned rd, unsigned shamt);  /* rd in x8..x15 */
uint16_t rvc_srai(unsigned rd, unsigned shamt);  /* rd in x8..x15 */

/* Compressed loads/stores.  c.ld/c.sd: rd/rs1 in x8..x15, off multiple of 8,
 * 0..248.  c.lw/c.sw: 0..124, multiple of 4.  The *sp forms take any register
 * (rd != x0 for loads) and reach 0..504 in multiples of 8. */
uint16_t rvc_ld(unsigned rd, unsigned rs1, unsigned off);
uint16_t rvc_sd(unsigned rs2, unsigned rs1, unsigned off);
uint16_t rvc_lw(unsigned rd, unsigned rs1, unsigned off);
uint16_t rvc_sw(unsigned rs2, unsigned rs1, unsigned off);
uint16_t rvc_ldsp(unsigned rd, unsigned off);
uint16_t rvc_sdsp(unsigned rs2, unsigned off);
uint16_t rvc_lwsp(unsigned rd, unsigned off);     /* 0..252, multiple of 4 */
uint16_t rvc_swsp(unsigned rs2, unsigned off);

/* Stack-pointer adjustments: imm in -512..496, multiple of 16, non-zero.
 * c.addi4spn: rd in x8..x15, imm in 4..1020, multiple of 4. */
uint16_t rvc_addi16sp(int imm);
uint16_t rvc_addi4spn(unsigned rd, unsigned imm);

/* Control transfer.  Offsets are byte displacements from the instruction's
 * own address; c.j reaches -2048..2046, c.beqz/c.bnez -256..254. */
uint16_t rvc_j(int32_t off);
uint16_t rvc_beqz(unsigned rs1, int32_t off);    /* rs1 in x8..x15 */
uint16_t rvc_bnez(unsigned rs1, int32_t off);
uint16_t rvc_jr(unsigned rs1);                   /* rs1 != x0 */
uint16_t rvc_jalr(unsigned rs1);                 /* rs1 != x0 */

uint16_t rvc_nop(void);

#endif /* CF_RV64_ENC_H */
