/* ============================================================================
 * CFabric - Motorola 6809 instruction encoder
 * ============================================================================ */
#include "m6809_enc.h"

void m6809_emit8(M6809Buf *b, uint8_t v) {
    if (b->off < b->cap) b->buf[b->off] = v;
    b->off++;
}

void m6809_emit16(M6809Buf *b, uint16_t v) {
    m6809_emit8(b, (uint8_t)(v >> 8));
    m6809_emit8(b, (uint8_t)(v & 0xFFu));
}

static void emit_off(M6809Buf *b, uint8_t reg, int16_t off, bool indirect) {
    uint8_t ind = indirect ? 0x10u : 0u;
    if (off == 0) {
        m6809_emit8(b, (uint8_t)(0x84u | (reg << 5) | ind));
    } else if (!indirect && off >= -16 && off <= 15) {
        m6809_emit8(b, (uint8_t)((off & 0x1Fu) | (reg << 5)));
    } else if (off >= -128 && off <= 127) {
        m6809_emit8(b, (uint8_t)(0x88u | (reg << 5) | ind));
        m6809_emit8(b, (uint8_t)(off & 0xFF));
    } else {
        m6809_emit8(b, (uint8_t)(0x89u | (reg << 5) | ind));
        m6809_emit16(b, (uint16_t)off);
    }
}

void m6809_emit_idx(M6809Buf *b, uint8_t reg, int16_t off) {
    emit_off(b, reg, off, false);
}

void m6809_emit_idx_ind(M6809Buf *b, uint8_t reg, int16_t off) {
    emit_off(b, reg, off, true);
}

void m6809_emit_idx_mode(M6809Buf *b, uint8_t reg, uint8_t mode) {
    m6809_emit8(b, (uint8_t)(0x80u | (reg << 5) | (mode & 0x0Fu)));
}

void m6809_op_idx(M6809Buf *b, uint8_t op, uint8_t reg, int16_t off) {
    m6809_emit8(b, op);
    m6809_emit_idx(b, reg, off);
}

void m6809_op_idx_ind(M6809Buf *b, uint8_t op, uint8_t reg, int16_t off) {
    m6809_emit8(b, op);
    m6809_emit_idx_ind(b, reg, off);
}

void m6809_op_ext(M6809Buf *b, uint8_t op, uint16_t addr) {
    m6809_emit8(b, op);
    m6809_emit16(b, addr);
}

void m6809_op_dir(M6809Buf *b, uint8_t op, uint8_t addr) {
    m6809_emit8(b, op);
    m6809_emit8(b, addr);
}

void m6809_op_imm8(M6809Buf *b, uint8_t op, uint8_t v) {
    m6809_emit8(b, op);
    m6809_emit8(b, v);
}

void m6809_op_imm16(M6809Buf *b, uint8_t op, uint16_t v) {
    m6809_emit8(b, op);
    m6809_emit16(b, v);
}

void m6809_op2_idx(M6809Buf *b, uint8_t op, uint8_t reg, int16_t off) {
    m6809_emit8(b, 0x10);
    m6809_op_idx(b, (uint8_t)(op + 0x20u), reg, off);
}

void m6809_op2_ext(M6809Buf *b, uint8_t op, uint16_t addr) {
    m6809_emit8(b, 0x10);
    m6809_op_ext(b, (uint8_t)(op + 0x30u), addr);
}

void m6809_op2_imm16(M6809Buf *b, uint8_t op, uint16_t v) {
    m6809_emit8(b, 0x10);
    m6809_op_imm16(b, op, v);
}

void m6809_unary_idx(M6809Buf *b, uint8_t op, uint8_t reg, int16_t off) {
    m6809_op_idx(b, (uint8_t)(0x60u | (op & 0x0Fu)), reg, off);
}

void m6809_unary_ext(M6809Buf *b, uint8_t op, uint16_t addr) {
    m6809_op_ext(b, (uint8_t)(0x70u | (op & 0x0Fu)), addr);
}

void m6809_unary_acc(M6809Buf *b, uint8_t op, bool is_b) {
    m6809_emit8(b, (uint8_t)((is_b ? 0x50u : 0x40u) | (op & 0x0Fu)));
}

void m6809_branch(M6809Buf *b, uint8_t op, int8_t rel) {
    m6809_emit8(b, op);
    m6809_emit8(b, (uint8_t)rel);
}

uint32_t m6809_lbranch(M6809Buf *b, uint8_t op) {
    m6809_emit8(b, 0x10);
    m6809_emit8(b, op);
    uint32_t at = b->off;
    m6809_emit16(b, 0);
    return at;
}

uint32_t m6809_lbra(M6809Buf *b) {
    m6809_emit8(b, M6809_LBRA);
    uint32_t at = b->off;
    m6809_emit16(b, 0);
    return at;
}

uint32_t m6809_lbsr(M6809Buf *b) {
    m6809_emit8(b, M6809_LBSR);
    uint32_t at = b->off;
    m6809_emit16(b, 0);
    return at;
}

void m6809_tfr(M6809Buf *b, uint8_t src, uint8_t dst) {
    m6809_emit8(b, M6809_TFR);
    m6809_emit8(b, (uint8_t)((src << 4) | (dst & 0x0F)));
}

void m6809_exg(M6809Buf *b, uint8_t src, uint8_t dst) {
    m6809_emit8(b, M6809_EXG);
    m6809_emit8(b, (uint8_t)((src << 4) | (dst & 0x0F)));
}

void m6809_pshs(M6809Buf *b, uint8_t mask) { m6809_emit8(b, M6809_PSHS); m6809_emit8(b, mask); }
void m6809_puls(M6809Buf *b, uint8_t mask) { m6809_emit8(b, M6809_PULS); m6809_emit8(b, mask); }
void m6809_pshu(M6809Buf *b, uint8_t mask) { m6809_emit8(b, M6809_PSHU); m6809_emit8(b, mask); }
void m6809_pulu(M6809Buf *b, uint8_t mask) { m6809_emit8(b, M6809_PULU); m6809_emit8(b, mask); }
