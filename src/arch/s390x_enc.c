#include "s390x_enc.h"

static inline void put16(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static inline void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

uint32_t cf_s390x_enc_rr(uint8_t *p, uint8_t op, unsigned r1, unsigned r2) {
    p[0] = op;
    p[1] = (uint8_t)(((r1 & 15u) << 4) | (r2 & 15u));
    return 2;
}

uint32_t cf_s390x_enc_rre(uint8_t *p, uint8_t op2, unsigned r1, unsigned r2) {
    p[0] = 0xB9;
    p[1] = op2;
    p[2] = 0;
    p[3] = (uint8_t)(((r1 & 15u) << 4) | (r2 & 15u));
    return 4;
}

uint32_t cf_s390x_enc_rx(uint8_t *p, uint8_t op, unsigned r1, unsigned x2,
                         unsigned b2, int32_t d) {
    uint32_t u = (uint32_t)d & 0xFFFu;
    p[0] = op;
    p[1] = (uint8_t)(((r1 & 15u) << 4) | (x2 & 15u));
    p[2] = (uint8_t)(((b2 & 15u) << 4) | ((u >> 8) & 15u));
    p[3] = (uint8_t)u;
    return 4;
}

uint32_t cf_s390x_enc_rxy(uint8_t *p, uint8_t op2, unsigned r1, unsigned x2,
                          unsigned b2, int32_t d) {
    uint32_t u = (uint32_t)d & 0xFFFFFu;
    p[0] = 0xE3;
    p[1] = (uint8_t)(((r1 & 15u) << 4) | (x2 & 15u));
    p[2] = (uint8_t)(((b2 & 15u) << 4) | ((u >> 8) & 15u));
    p[3] = (uint8_t)u;
    p[4] = (uint8_t)(u >> 12);
    p[5] = op2;
    return 6;
}

uint32_t cf_s390x_enc_rsy(uint8_t *p, uint8_t op2, unsigned r1, unsigned r3,
                          unsigned b2, int32_t d) {
    uint32_t u = (uint32_t)d & 0xFFFFFu;
    p[0] = 0xEB;
    p[1] = (uint8_t)(((r1 & 15u) << 4) | (r3 & 15u));
    p[2] = (uint8_t)(((b2 & 15u) << 4) | ((u >> 8) & 15u));
    p[3] = (uint8_t)u;
    p[4] = (uint8_t)(u >> 12);
    p[5] = op2;
    return 6;
}

uint32_t cf_s390x_enc_ri(uint8_t *p, uint8_t op2, unsigned r1, int32_t imm) {
    p[0] = 0xA7;
    p[1] = (uint8_t)(((r1 & 15u) << 4) | (op2 & 15u));
    put16(p + 2, (uint32_t)imm & 0xFFFFu);
    return 4;
}

uint32_t cf_s390x_enc_c0(uint8_t *p, uint8_t op2, unsigned r1, int32_t imm) {
    p[0] = 0xC0;
    p[1] = (uint8_t)(((r1 & 15u) << 4) | (op2 & 15u));
    put32(p + 2, (uint32_t)imm);
    return 6;
}

uint32_t cf_s390x_enc_c2(uint8_t *p, uint8_t op2, unsigned r1, int32_t imm) {
    p[0] = 0xC2;
    p[1] = (uint8_t)(((r1 & 15u) << 4) | (op2 & 15u));
    put32(p + 2, (uint32_t)imm);
    return 6;
}

uint32_t cf_s390x_enc_ss(uint8_t *p, uint8_t op, unsigned len,
                         unsigned b1, int32_t d1, unsigned b2, int32_t d2) {
    uint32_t u1 = (uint32_t)d1 & 0xFFFu;
    uint32_t u2 = (uint32_t)d2 & 0xFFFu;
    p[0] = op;
    p[1] = (uint8_t)((len - 1u) & 0xFFu);
    p[2] = (uint8_t)(((b1 & 15u) << 4) | ((u1 >> 8) & 15u));
    p[3] = (uint8_t)u1;
    p[4] = (uint8_t)(((b2 & 15u) << 4) | ((u2 >> 8) & 15u));
    p[5] = (uint8_t)u2;
    return 6;
}

uint32_t cf_s390x_enc_risbg(uint8_t *p, unsigned r1, unsigned r2,
                            unsigned i3, unsigned i4, unsigned i5) {
    p[0] = 0xEC;
    p[1] = (uint8_t)(((r1 & 15u) << 4) | (r2 & 15u));
    p[2] = (uint8_t)(i3 & 0xFFu);
    p[3] = (uint8_t)(i4 & 0xFFu);
    p[4] = (uint8_t)(i5 & 0xFFu);
    p[5] = 0x55;
    return 6;
}
