/* RISC-V RV64C compressed encoders.  See rv64_enc.h for the operand ranges and
 * tests/backends/rv64/test_rv64_enc.py for the LLVM assembler cross-check. */
#include "rv64_enc.h"

/* CI format: funct3 | imm[5] | rd | imm[4:0] | op=01 */
static uint16_t rvc_ci(unsigned f3, unsigned rd, int imm) {
    uint32_t u = (uint32_t)imm & 0x3Fu;
    return (uint16_t)((f3 << 13) | (((u >> 5) & 1u) << 12) |
                      ((rd & 0x1Fu) << 7) | ((u & 0x1Fu) << 2) | 0x1u);
}

uint16_t rvc_addi(unsigned rd, int imm)  { return rvc_ci(0, rd, imm); }
uint16_t rvc_addiw(unsigned rd, int imm) { return rvc_ci(1, rd, imm); }
uint16_t rvc_li(unsigned rd, int imm)    { return rvc_ci(2, rd, imm); }

/* CA format: 100 0 11 rs1' funct2 rs2' 01 */
static uint16_t rvc_ca(unsigned f2, unsigned rd, unsigned rs2) {
    return (uint16_t)((4u << 13) | (3u << 10) | (((rd - 8u) & 7u) << 7) |
                      ((f2 & 3u) << 5) | (((rs2 - 8u) & 7u) << 2) | 0x1u);
}

uint16_t rvc_sub(unsigned rd, unsigned rs2) { return rvc_ca(0, rd, rs2); }
uint16_t rvc_xor(unsigned rd, unsigned rs2) { return rvc_ca(1, rd, rs2); }
uint16_t rvc_or(unsigned rd, unsigned rs2)  { return rvc_ca(2, rd, rs2); }
uint16_t rvc_and(unsigned rd, unsigned rs2) { return rvc_ca(3, rd, rs2); }

/* CR format: 100 0/1 rd rs2 10 */
uint16_t rvc_mv(unsigned rd, unsigned rs2) {
    return (uint16_t)((4u << 13) | ((rd & 0x1Fu) << 7) |
                      ((rs2 & 0x1Fu) << 2) | 0x2u);
}
uint16_t rvc_add(unsigned rd, unsigned rs2) {
    return (uint16_t)(rvc_mv(rd, rs2) | (1u << 12));
}

/* Shifts: quadrant 1 (srli/srai) use the CA-style rd' field; c.slli is quadrant
 * 2 with a full 5-bit rd field. */
uint16_t rvc_slli(unsigned rd, unsigned shamt) {
    uint32_t s = shamt & 0x3Fu;
    return (uint16_t)((((s >> 5) & 1u) << 12) | ((rd & 0x1Fu) << 7) |
                      ((s & 0x1Fu) << 2) | 0x2u);
}
static uint16_t rvc_shift(unsigned f2, unsigned rd, unsigned shamt) {
    uint32_t s = shamt & 0x3Fu;
    return (uint16_t)((4u << 13) | (((s >> 5) & 1u) << 12) | ((f2 & 3u) << 10) |
                      (((rd - 8u) & 7u) << 7) | ((s & 0x1Fu) << 2) | 0x1u);
}
uint16_t rvc_srli(unsigned rd, unsigned shamt) { return rvc_shift(0, rd, shamt); }
uint16_t rvc_srai(unsigned rd, unsigned shamt) { return rvc_shift(1, rd, shamt); }

/* CL/CS format, low registers: uimm[5:3] rs1' uimm[...] rd'/rs2' 00 */
uint16_t rvc_lw(unsigned rd, unsigned rs1, unsigned off) {
    return (uint16_t)((2u << 13) | (((off >> 3) & 7u) << 10) |
                      (((rs1 - 8u) & 7u) << 7) | (((off >> 2) & 1u) << 6) |
                      (((off >> 6) & 1u) << 5) | (((rd - 8u) & 7u) << 2));
}
uint16_t rvc_sw(unsigned rs2, unsigned rs1, unsigned off) {
    return (uint16_t)((6u << 13) | (((off >> 3) & 7u) << 10) |
                      (((rs1 - 8u) & 7u) << 7) | (((off >> 2) & 1u) << 6) |
                      (((off >> 6) & 1u) << 5) | (((rs2 - 8u) & 7u) << 2));
}
uint16_t rvc_ld(unsigned rd, unsigned rs1, unsigned off) {
    return (uint16_t)((3u << 13) | (((off >> 3) & 7u) << 10) |
                      (((rs1 - 8u) & 7u) << 7) | (((off >> 6) & 3u) << 5) |
                      (((rd - 8u) & 7u) << 2));
}
uint16_t rvc_sd(unsigned rs2, unsigned rs1, unsigned off) {
    return (uint16_t)((7u << 13) | (((off >> 3) & 7u) << 10) |
                      (((rs1 - 8u) & 7u) << 7) | (((off >> 6) & 3u) << 5) |
                      (((rs2 - 8u) & 7u) << 2));
}

/* Stack-pointer forms (quadrant 2). */
uint16_t rvc_ldsp(unsigned rd, unsigned off) {
    return (uint16_t)((3u << 13) | (((off >> 5) & 1u) << 12) |
                      ((rd & 0x1Fu) << 7) | (((off >> 3) & 3u) << 5) |
                      (((off >> 6) & 7u) << 2) | 0x2u);
}
uint16_t rvc_sdsp(unsigned rs2, unsigned off) {
    return (uint16_t)((7u << 13) | (((off >> 3) & 7u) << 10) |
                      (((off >> 6) & 7u) << 7) | ((rs2 & 0x1Fu) << 2) | 0x2u);
}
uint16_t rvc_lwsp(unsigned rd, unsigned off) {
    return (uint16_t)((2u << 13) | (((off >> 5) & 1u) << 12) |
                      ((rd & 0x1Fu) << 7) | (((off >> 2) & 7u) << 4) |
                      (((off >> 6) & 3u) << 2) | 0x2u);
}
uint16_t rvc_swsp(unsigned rs2, unsigned off) {
    return (uint16_t)((6u << 13) | (((off >> 2) & 0xFu) << 9) |
                      (((off >> 6) & 3u) << 7) | ((rs2 & 0x1Fu) << 2) | 0x2u);
}

/* Stack adjustments. */
uint16_t rvc_addi16sp(int imm) {
    uint32_t u = (uint32_t)imm & 0x3FFu;
    return (uint16_t)((3u << 13) | (((u >> 9) & 1u) << 12) | (2u << 7) |
                      (((u >> 4) & 1u) << 6) | (((u >> 6) & 1u) << 5) |
                      (((u >> 7) & 3u) << 3) | (((u >> 5) & 1u) << 2) | 0x1u);
}
uint16_t rvc_addi4spn(unsigned rd, unsigned imm) {
    return (uint16_t)((((imm >> 4) & 3u) << 11) | (((imm >> 6) & 0xFu) << 7) |
                      (((imm >> 2) & 1u) << 6) | (((imm >> 3) & 1u) << 5) |
                      (((rd - 8u) & 7u) << 2));
}

/* Control transfer. */
uint16_t rvc_j(int32_t off) {
    uint32_t u = (uint32_t)off & 0xFFFu;
    return (uint16_t)((5u << 13) | (((u >> 11) & 1u) << 12) |
                      (((u >> 4) & 1u) << 11) | (((u >> 8) & 3u) << 9) |
                      (((u >> 10) & 1u) << 8) | (((u >> 6) & 1u) << 7) |
                      (((u >> 7) & 1u) << 6) | (((u >> 1) & 7u) << 3) |
                      (((u >> 5) & 1u) << 2) | 0x1u);
}
static uint16_t rvc_b(unsigned f3, unsigned rs1, int32_t off) {
    uint32_t u = (uint32_t)off & 0x1FFu;
    return (uint16_t)((f3 << 13) | (((u >> 8) & 1u) << 12) |
                      (((u >> 3) & 3u) << 10) | (((rs1 - 8u) & 7u) << 7) |
                      (((u >> 6) & 3u) << 5) | (((u >> 1) & 3u) << 3) |
                      (((u >> 5) & 1u) << 2) | 0x1u);
}
uint16_t rvc_beqz(unsigned rs1, int32_t off) { return rvc_b(6, rs1, off); }
uint16_t rvc_bnez(unsigned rs1, int32_t off) { return rvc_b(7, rs1, off); }

uint16_t rvc_jr(unsigned rs1) {
    return (uint16_t)((4u << 13) | ((rs1 & 0x1Fu) << 7) | 0x2u);
}
uint16_t rvc_jalr(unsigned rs1) {
    return (uint16_t)(rvc_jr(rs1) | (1u << 12));
}

uint16_t rvc_nop(void) { return 0x0001u; }
