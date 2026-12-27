/* AVR5 instruction encoding. Buffer offsets are bytes, branch PCs are words. */
#ifndef CF_AVR_ENC_H
#define CF_AVR_ENC_H
#include "cfabric_ir.h"

enum { A = 24, B = 22, X = 26, Y = 28, Z = 30 };
enum {
    ADD = 0x0c00, ADC = 0x1c00, SUB = 0x1800, SBC = 0x0800,
    AND = 0x2000, OR = 0x2800, EOR = 0x2400, MUL = 0x9c00,
    CP = 0x1400, CPC = 0x0400, MOV = 0x2c00,
    LDI = 0xe000, SUBI = 0x5000, SBCI = 0x4000,
    BREQ = 0xf001, BRNE = 0xf401, BRLT = 0xf004, BRGE = 0xf404,
    BRLO = 0xf000, BRSH = 0xf400, BRPL = 0xf402,
    JMP = 0x940c, CALL = 0x940e, RET = 0x9508, HALT = 0xcfff
};

static uint32_t pos, capacity;

static void patch(uint32_t off, uint16_t w) {
    g_cf.jit_buf[off] = (uint8_t)w;
    g_cf.jit_buf[off + 1] = (uint8_t)(w >> 8);
}

static void emit(uint16_t w) {
    if (pos + 2 > capacity) cf_die(0, "AVR: flash image too large");
    patch(pos, w);
    pos += 2;
}

static void rr(unsigned op, unsigned d, unsigned r) {
    emit(op | d << 4 | (r & 15) | (r & 16) << 5);
}

static void pair(unsigned lo, unsigned hi, unsigned d, unsigned r) {
    rr(lo, d, r);
    rr(hi, d + 1, r + 1);
}

static void movw(unsigned d, unsigned r) {
    emit(0x0100 | (d >> 1) << 4 | (r >> 1));
}

static unsigned immediate(unsigned op, unsigned d, uint8_t k) {
    return op | (d - 16) << 4 | (k & 15) | (k & 0xf0) << 4;
}

static void ldi16(unsigned d, uint16_t k) {
    emit(immediate(LDI, d, k));
    emit(immediate(LDI, d + 1, k >> 8));
}

static void add_imm(unsigned d, uint16_t k) {
    if (!k) return;
    uint16_t sub = -k;
    emit(immediate(SUBI, d, sub));
    emit(immediate(SBCI, d + 1, sub >> 8));
}

static void branch(uint16_t op, int words) {
    if (words < -64 || words > 63) cf_die(0, "AVR: local branch out of range");
    emit(op | ((unsigned)words & 127) << 3);
}

/* LDD/STD with a six-bit displacement from Y or Z. */
static void mem(bool store, unsigned reg, unsigned base, unsigned q) {
    emit(0x8000 | (store ? 0x200 : 0) | reg << 4 | (base == Y ? 8 : 0) |
         (q & 7) | (q & 24) << 7 | (q & 32) << 8);
}
#endif
