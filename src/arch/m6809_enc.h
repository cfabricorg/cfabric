/* ============================================================================
 * CFabric - Motorola 6809 instruction encoder
 *
 * The 6809 is a big-endian 8/16-bit CPU: two 8-bit accumulators (A and B) that
 * pair into the 16-bit D register, two 16-bit index registers (X and Y), a
 * user stack pointer (U, also usable as an index register) and the hardware
 * stack pointer (S).  All memory is byte addressed.
 *
 * Indexed addressing is encoded in a postbyte after the opcode.  With bit 7
 * clear the postbyte is a 5-bit signed offset:
 *
 *   bit7 = 0        offset in bits 4..0 (two's complement), register in 6..5
 *   bit7 = 1        register in bits 6..5, indirect flag in bit 4, and the
 *                   low nibble selects the mode:
 *                     0x0 ,R+    0x1 ,R++   0x2 ,-R    0x3 ,--R
 *                     0x4 ,R     0x5 B,R    0x6 A,R    0x8 n8,R
 *                     0x9 n16,R  0xB D,R    0xC n8,PC  0xD n16,PC
 *                     0xF n16 (indirect)
 *
 * The helpers pick the shortest form for a signed offset; indirect operands
 * never use the 5-bit form (it has no room for the indirect bit).
 * ============================================================================ */
#ifndef CF_M6809_ENC_H
#define CF_M6809_ENC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t *buf;
    uint32_t off;
    uint32_t cap;
} M6809Buf;

/* Index register field of the indexed postbyte. */
enum { M6809_X = 0, M6809_Y = 1, M6809_U = 2, M6809_S = 3 };

/* Register codes for TFR/EXG. */
enum {
    M6809_R_D = 0, M6809_R_X = 1, M6809_R_Y = 2, M6809_R_U = 3,
    M6809_R_S = 4, M6809_R_PC = 5,
    M6809_R_A = 8, M6809_R_B = 9, M6809_R_CC = 10, M6809_R_DP = 11
};

/* PSHS/PULS/PSHU/PULU masks. */
enum {
    M6809_PSH_CC = 0x01, M6809_PSH_A = 0x02, M6809_PSH_B = 0x04,
    M6809_PSH_D  = 0x06, M6809_PSH_DP = 0x08, M6809_PSH_X = 0x10,
    M6809_PSH_Y  = 0x20, M6809_PSH_U = 0x40, M6809_PSH_PC = 0x80
};

/* Short branches (the page-2 long form repeats the low nibble). */
enum {
    M6809_BRA = 0x20, M6809_BRN = 0x21, M6809_BHI = 0x22, M6809_BLS = 0x23,
    M6809_BCC = 0x24, M6809_BCS = 0x25, M6809_BNE = 0x26, M6809_BEQ = 0x27,
    M6809_BVC = 0x28, M6809_BVS = 0x29, M6809_BPL = 0x2A, M6809_BMI = 0x2B,
    M6809_BGE = 0x2C, M6809_BLT = 0x2D, M6809_BGT = 0x2E, M6809_BLE = 0x2F
};

/* Opcodes.  The low nibble is the operation; the high nibble selects the
 * addressing form: 0x8/0xC immediate, 0x9/0xD direct, 0xA/0xE indexed,
 * 0xB/0xF extended.  The A-row opcodes apply to A (or D/X for the 16-bit
 * operations), the B-row ones to B. */
enum {
    /* A row */
    M6809_SUBA = 0x80, M6809_CMPA = 0x81, M6809_SBCA = 0x82, M6809_SUBD = 0x83,
    M6809_ANDA = 0x84, M6809_BITA = 0x85, M6809_LDA  = 0x86, M6809_STA  = 0x87,
    M6809_EORA = 0x88, M6809_ADCA = 0x89, M6809_ORA  = 0x8A, M6809_ADDA = 0x8B,
    M6809_CMPX = 0x8C, M6809_BSR  = 0x8D, M6809_LDX  = 0x8E, M6809_STX  = 0x8F,
    /* B row */
    M6809_SUBB = 0xC0, M6809_CMPB = 0xC1, M6809_SBCB = 0xC2, M6809_ADDD = 0xC3,
    M6809_ANDB = 0xC4, M6809_BITB = 0xC5, M6809_LDB  = 0xC6, M6809_STB  = 0xC7,
    M6809_EORB = 0xC8, M6809_ADCB = 0xC9, M6809_ORB  = 0xCA, M6809_ADDB = 0xCB,
    M6809_LDD  = 0xCC, M6809_STD  = 0xCD, M6809_LDU  = 0xCE, M6809_STU  = 0xCF
};

/* Page-2 (0x10 prefix) opcodes. */
enum {
    M68092_CMPD = 0x83, M68092_CMPY = 0x8C, M68092_LDY  = 0x8E, M68092_STY  = 0x8F,
    M68092_LDS  = 0xCE, M68092_STS  = 0xCF
};

/* Unary operations.  The accumulator forms are at 0x4n (A) and 0x5n (B); the
 * memory forms use 0x0n (direct), 0x6n (indexed) and 0x7n (extended). */
enum {
    M6809_U_NEG = 0x0, M6809_U_COM = 0x3, M6809_U_LSR = 0x4, M6809_U_ROR = 0x6,
    M6809_U_ASR = 0x7, M6809_U_ASL = 0x8, M6809_U_LSL = 0x8, M6809_U_ROL = 0x9,
    M6809_U_DEC = 0xA, M6809_U_INC = 0xC, M6809_U_TST = 0xD, M6809_U_JMP = 0xE,
    M6809_U_CLR = 0xF
};

/* Miscellaneous single-byte opcodes. */
enum {
    M6809_NOP = 0x12, M6809_SYNC = 0x13, M6809_LBRA = 0x16, M6809_LBSR = 0x17,
    M6809_DAA = 0x19, M6809_ORCC = 0x1A, M6809_ANDCC = 0x1C, M6809_SEX = 0x1D,
    M6809_EXG = 0x1E, M6809_TFR = 0x1F,
    M6809_LEAX = 0x30, M6809_LEAY = 0x31, M6809_LEAS = 0x32, M6809_LEAU = 0x33,
    M6809_PSHS = 0x34, M6809_PULS = 0x35, M6809_PSHU = 0x36, M6809_PULU = 0x37,
    M6809_RTS = 0x39, M6809_ABX = 0x3A, M6809_RTI = 0x3B, M6809_MUL = 0x3D,
    M6809_SWI = 0x3F
};

/* Raw emission. */
void m6809_emit8(M6809Buf *b, uint8_t v);
void m6809_emit16(M6809Buf *b, uint16_t v);

/* Indexed postbyte (plus any 8/16-bit offset operand). */
void m6809_emit_idx(M6809Buf *b, uint8_t reg, int16_t off);
void m6809_emit_idx_ind(M6809Buf *b, uint8_t reg, int16_t off);
/* Explicit postbyte mode: 0x5 B,R  0x6 A,R  0x7 D,R (register offset). */
void m6809_emit_idx_mode(M6809Buf *b, uint8_t reg, uint8_t mode);

/* Opcode + operand helpers. */
void m6809_op_idx(M6809Buf *b, uint8_t op, uint8_t reg, int16_t off);
void m6809_op_idx_ind(M6809Buf *b, uint8_t op, uint8_t reg, int16_t off);
void m6809_op_ext(M6809Buf *b, uint8_t op, uint16_t addr);
void m6809_op_dir(M6809Buf *b, uint8_t op, uint8_t addr);
void m6809_op_imm8(M6809Buf *b, uint8_t op, uint8_t v);
void m6809_op_imm16(M6809Buf *b, uint8_t op, uint16_t v);
/* Page-2 forms: 0x10, op, operand. */
void m6809_op2_idx(M6809Buf *b, uint8_t op, uint8_t reg, int16_t off);
void m6809_op2_ext(M6809Buf *b, uint8_t op, uint16_t addr);
void m6809_op2_imm16(M6809Buf *b, uint8_t op, uint16_t v);
/* Unary memory op: op is the low nibble (M6809_U_*). */
void m6809_unary_idx(M6809Buf *b, uint8_t op, uint8_t reg, int16_t off);
void m6809_unary_ext(M6809Buf *b, uint8_t op, uint16_t addr);
/* Unary accumulator op: op is the low nibble, is_b selects B. */
void m6809_unary_acc(M6809Buf *b, uint8_t op, bool is_b);

/* Short branch.  `rel` is relative to the byte after the branch. */
void m6809_branch(M6809Buf *b, uint8_t op, int8_t rel);
/* Long branch (0x16/0x17 or 0x10,op).  Returns the operand offset. */
uint32_t m6809_lbra(M6809Buf *b);
uint32_t m6809_lbsr(M6809Buf *b);
uint32_t m6809_lbranch(M6809Buf *b, uint8_t op);

/* Register transfer / exchange. */
void m6809_tfr(M6809Buf *b, uint8_t src, uint8_t dst);
void m6809_exg(M6809Buf *b, uint8_t src, uint8_t dst);

/* Stack operations. */
void m6809_pshs(M6809Buf *b, uint8_t mask);
void m6809_puls(M6809Buf *b, uint8_t mask);
void m6809_pshu(M6809Buf *b, uint8_t mask);
void m6809_pulu(M6809Buf *b, uint8_t mask);

#endif /* CF_M6809_ENC_H */
