/* ============================================================================
 * CFabric — Xtensa LX6/LX7 instruction encoder (ESP32 / ESP32-S2 / ESP32-S3)
 *
 * Every constant in this file was derived from (and is cross-checked against)
 * the Espressif `xtensa-esp-elf-as` assembler:
 *   tests/backends/xtensa/test_xtensa_enc.py assembles the same mnemonic and compares bytes.
 *
 * The ESP32 core is 32-bit (ILP32), little-endian, with:
 *   - 16 address registers a0..a15
 *   - 24-bit instructions (the optional 16-bit density forms are not emitted
 *     here; a fixed 3-byte stream keeps branch/call arithmetic simple)
 *   - no condition-code register and no hardwired zero register
 *   - no general set-less-than instruction; comparisons lower to branches
 *   - call0 ABI: a0 return address, a1 stack pointer, a2..a7 arguments,
 *     a12..a15 callee-saved (windowed ABI is added for ESP-IDF later)
 *
 * This module only encodes; fixups, literal pools and register assignment
 * live in bitstream_xtensa.c.
 * ============================================================================ */
#ifndef CF_XTENSA_ENC_H
#define CF_XTENSA_ENC_H

#include <stdint.h>

/* --- RRR (register-register-register) -------------------------------------
 * word = (op8 << 16) | (r << 12) | (s << 8) | (t << 4) | 0
 * `r` is the destination for the three-operand ALU ops. */
uint32_t xt_rrr(uint8_t op8, unsigned r, unsigned s, unsigned t);

uint32_t xt_add(unsigned r, unsigned s, unsigned t);
uint32_t xt_sub(unsigned r, unsigned s, unsigned t);
uint32_t xt_and(unsigned r, unsigned s, unsigned t);
uint32_t xt_or(unsigned r, unsigned s, unsigned t);
uint32_t xt_xor(unsigned r, unsigned s, unsigned t);
uint32_t xt_mull(unsigned r, unsigned s, unsigned t);
uint32_t xt_quos(unsigned r, unsigned s, unsigned t);
uint32_t xt_quou(unsigned r, unsigned s, unsigned t);
uint32_t xt_rems(unsigned r, unsigned s, unsigned t);
uint32_t xt_remu(unsigned r, unsigned s, unsigned t);
uint32_t xt_mul16u(unsigned r, unsigned s, unsigned t);
uint32_t xt_mul16s(unsigned r, unsigned s, unsigned t);
uint32_t xt_min(unsigned r, unsigned s, unsigned t);
uint32_t xt_max(unsigned r, unsigned s, unsigned t);
uint32_t xt_movnez(unsigned r, unsigned s, unsigned t);
uint32_t xt_moveqz(unsigned r, unsigned s, unsigned t);

/* `mov r, s` is `or r, s, s`. */
uint32_t xt_mov(unsigned r, unsigned s);

/* --- 8-bit signed immediate ALU -------------------------------------------
 * ADDI: word = (imm8 << 16) | (0xC << 12) | (s << 8) | (r << 4) | 0x2 */
uint32_t xt_addi(unsigned r, unsigned s, int imm8);

/* MOVI: 12-bit signed immediate, split high nibble at bits 8..11. */
uint32_t xt_movi(unsigned r, int imm12);

/* --- Loads / stores (RRI8, imm scaled by the access width) ---------------- */
uint32_t xt_l32i(unsigned r, unsigned s, unsigned byte_off);
uint32_t xt_s32i(unsigned r, unsigned s, unsigned byte_off);
uint32_t xt_l8ui(unsigned r, unsigned s, unsigned byte_off);
uint32_t xt_s8i(unsigned r, unsigned s, unsigned byte_off);
uint32_t xt_l16ui(unsigned r, unsigned s, unsigned byte_off);
uint32_t xt_l16si(unsigned r, unsigned s, unsigned byte_off);
uint32_t xt_s16i(unsigned r, unsigned s, unsigned byte_off);

/* L32R: load a 32-bit literal from a word-aligned address at or before the
 * instruction.  `imm16` = (literal - ((pc + 3) & ~3)) >> 2, signed. */
uint32_t xt_l32r(unsigned r, int imm16);

/* --- Branches / jumps ------------------------------------------------------
 * Branch displacement is in bytes relative to (pc + 4), range -128..127. */
uint32_t xt_beq(unsigned s, unsigned t, int disp8);
uint32_t xt_bne(unsigned s, unsigned t, int disp8);
uint32_t xt_blt(unsigned s, unsigned t, int disp8);
uint32_t xt_bge(unsigned s, unsigned t, int disp8);
uint32_t xt_bltu(unsigned s, unsigned t, int disp8);
uint32_t xt_bgeu(unsigned s, unsigned t, int disp8);
uint32_t xt_beqz(unsigned s, int disp8);
uint32_t xt_bnez(unsigned s, int disp8);

/* J: 18-bit displacement in 4-byte units relative to (pc + 4). */
uint32_t xt_j(int imm18_words);
/* CALL0: 18-bit byte displacement relative to (pc + 4), low 2 bits zero. */
uint32_t xt_call0(int imm18_bytes);

/* --- Shifts (SAR-based) ----------------------------------------------------
 * Xtensa has no variable-shift instruction with an immediate: write SAR with
 * SSL/SSR/SSAI, then SLL/SRL/SRA reads it. */
uint32_t xt_ssl(unsigned s);
uint32_t xt_ssr(unsigned s);
uint32_t xt_ssai(unsigned imm8);
uint32_t xt_sll(unsigned r, unsigned s);
uint32_t xt_srl(unsigned r, unsigned s);
uint32_t xt_sra(unsigned r, unsigned s);

/* --- Unary / bit utilities ------------------------------------------------- */
uint32_t xt_neg(unsigned r, unsigned s);
uint32_t xt_abs(unsigned r, unsigned s);
uint32_t xt_nsau(unsigned r, unsigned s);  /* count leading zeros */
uint32_t xt_nsa(unsigned r, unsigned s);   /* normalize shift amount */

/* --- Calls / control ------------------------------------------------------- */
uint32_t xt_jx(unsigned s);
uint32_t xt_callx0(unsigned s);
uint32_t xt_ret(void);
uint32_t xt_nop(void);
uint32_t xt_nop_n(void);   /* 16-bit density nop (0xF03D) */

/* --- 16-bit density forms (Code Density option) ----------------------------
 * Encodings cross-checked against xtensa-esp-elf-as.  Narrow forms return a
 * 16-bit word; write them with xt_put16().  Operand limits are enforced by the
 * emitter, not by these helpers. */
uint32_t xt_addi_n(unsigned r, unsigned s, int imm);   /* imm: -1 or 1..15 */
uint32_t xt_movi_n(unsigned r, int imm);               /* imm: -32..95 */
uint32_t xt_l32i_n(unsigned r, unsigned s, unsigned byte_off); /* 0,4,..,60 */
uint32_t xt_s32i_n(unsigned r, unsigned s, unsigned byte_off);
uint32_t xt_add_n(unsigned r, unsigned s, unsigned t);
uint32_t xt_mov_n(unsigned r, unsigned s);
uint32_t xt_ret_n(void);
/* Forward-only short branches: target = pc + 4 + imm6, imm6 in 0..63. */
uint32_t xt_beqz_n(unsigned s, unsigned imm6);
uint32_t xt_bnez_n(unsigned s, unsigned imm6);
uint32_t xt_isync(void);
uint32_t xt_rsync(void);
uint32_t xt_memw(void);
uint32_t xt_dsync(void);
uint32_t xt_esync(void);
uint32_t xt_simcall(void);   /* QEMU/gdb simulator semihosting call */

/* Append a 24-bit instruction little-endian at buf[*len], advancing *len. */
void xt_put24(uint8_t *buf, uint32_t *len, uint32_t insn);

/* Append a 16-bit density instruction little-endian at buf[*len]. */
void xt_put16(uint8_t *buf, uint32_t *len, uint32_t insn);

#endif /* CF_XTENSA_ENC_H */
