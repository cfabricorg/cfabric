/* ============================================================================
 * CFabric - Hitachi SuperH SH-2 (SH7604) Instruction Encoder
 *
 * Encoding notes (SH-2 Programming Manual):
 *   - 16-bit big-endian instructions, fields: nnnn = bits 11..8, mmmm = 7..4
 *   - PC-relative forms use PC = address of the instruction + 4.
 * ============================================================================ */
#include "sh2_enc.h"

#define NM(op, rm, rn) ((uint16_t)((op) | ((uint16_t)(rn) << 8) | ((uint16_t)(rm) << 4)))

void sh2_put16(Sh2Buf *b, uint16_t w) {
    if (b->off + 2u > b->cap) {
        if (b->measure) { b->off += 2u; return; }
        /* The shared buffer is sized for the largest target; overflow here
         * means the program genuinely does not fit. */
        b->cap = 0; /* let the caller's length check catch it */
        return;
    }
    b->buf[b->off++] = (uint8_t)(w >> 8);
    b->buf[b->off++] = (uint8_t)(w & 0xFF);
}

/* ---- Data movement ---- */

void sh2_mov_rr(Sh2Buf *b, uint8_t rm, uint8_t rn)          { sh2_put16(b, NM(0x6003, rm, rn)); }
void sh2_mov_imm(Sh2Buf *b, uint8_t imm, uint8_t rn)        { sh2_put16(b, (uint16_t)(0xE000u | ((uint16_t)rn << 8) | imm)); }
void sh2_movl_load(Sh2Buf *b, uint8_t rm, uint8_t rn)       { sh2_put16(b, NM(0x6002, rm, rn)); }
void sh2_movl_store(Sh2Buf *b, uint8_t rm, uint8_t rn)      { sh2_put16(b, NM(0x2002, rm, rn)); }
void sh2_movl_load_post(Sh2Buf *b, uint8_t rm, uint8_t rn)  { sh2_put16(b, NM(0x6006, rm, rn)); }
void sh2_movl_store_pre(Sh2Buf *b, uint8_t rm, uint8_t rn)  { sh2_put16(b, NM(0x2006, rm, rn)); }
void sh2_movb_store_pre(Sh2Buf *b, uint8_t rm, uint8_t rn)  { sh2_put16(b, NM(0x2004, rm, rn)); }
void sh2_movl_load_disp(Sh2Buf *b, uint8_t disp, uint8_t rm, uint8_t rn) {
    sh2_put16(b, NM(0x5000, rm, rn) | (uint16_t)((disp >> 2) & 0xF));
}
void sh2_movl_load_pcrel(Sh2Buf *b, uint8_t disp, uint8_t rn) {
    sh2_put16(b, (uint16_t)(0xD000u | ((uint16_t)rn << 8) | (disp & 0xFFu)));
}
void sh2_movl_store_disp(Sh2Buf *b, uint8_t disp, uint8_t rm, uint8_t rn) {
    sh2_put16(b, NM(0x1000, rm, rn) | (uint16_t)((disp >> 2) & 0xF));
}
void sh2_movw_load(Sh2Buf *b, uint8_t rm)                   { sh2_put16(b, (uint16_t)(0x6001u | ((uint16_t)rm << 4))); }
void sh2_movw_store(Sh2Buf *b, uint8_t rn)                  { sh2_put16(b, (uint16_t)(0x2001u | ((uint16_t)rn << 8))); }
void sh2_movb_load(Sh2Buf *b, uint8_t rm)                   { sh2_put16(b, (uint16_t)(0x6000u | ((uint16_t)rm << 4))); }
void sh2_movb_store(Sh2Buf *b, uint8_t rn)                  { sh2_put16(b, (uint16_t)(0x2000u | ((uint16_t)rn << 8))); }
void sh2_movw_load_disp(Sh2Buf *b, uint8_t disp, uint8_t rm) {
    sh2_put16(b, (uint16_t)(0x0005u | ((uint16_t)rm << 4) | ((disp >> 1) & 0xF)));
}
void sh2_movw_store_disp(Sh2Buf *b, uint8_t disp, uint8_t rn) {
    sh2_put16(b, (uint16_t)(0x0005u | ((uint16_t)rn << 8) | ((disp >> 1) & 0xF)));
}
void sh2_movb_load_disp(Sh2Buf *b, uint8_t disp, uint8_t rm) {
    sh2_put16(b, (uint16_t)(0x0004u | ((uint16_t)rm << 4) | (disp & 0xF)));
}
void sh2_movb_store_disp(Sh2Buf *b, uint8_t disp, uint8_t rn) {
    sh2_put16(b, (uint16_t)(0x0004u | ((uint16_t)rn << 8) | (disp & 0xF)));
}
void sh2_extu_b(Sh2Buf *b, uint8_t rm, uint8_t rn)          { sh2_put16(b, NM(0x600C, rm, rn)); }
void sh2_extu_w(Sh2Buf *b, uint8_t rm, uint8_t rn)          { sh2_put16(b, NM(0x600D, rm, rn)); }
void sh2_exts_b(Sh2Buf *b, uint8_t rm, uint8_t rn)          { sh2_put16(b, NM(0x600E, rm, rn)); }
void sh2_exts_w(Sh2Buf *b, uint8_t rm, uint8_t rn)          { sh2_put16(b, NM(0x600F, rm, rn)); }
void sh2_swap_b(Sh2Buf *b, uint8_t rm, uint8_t rn)          { sh2_put16(b, NM(0x6008, rm, rn)); }
void sh2_swap_w(Sh2Buf *b, uint8_t rm, uint8_t rn)          { sh2_put16(b, NM(0x6009, rm, rn)); }

/* ---- Arithmetic and logic ---- */

void sh2_add_rr(Sh2Buf *b, uint8_t rm, uint8_t rn)          { sh2_put16(b, NM(0x300C, rm, rn)); }
void sh2_add_imm(Sh2Buf *b, uint8_t imm, uint8_t rn)        { sh2_put16(b, (uint16_t)(0x7000u | ((uint16_t)rn << 8) | imm)); }
void sh2_sub_rr(Sh2Buf *b, uint8_t rm, uint8_t rn)          { sh2_put16(b, NM(0x3008, rm, rn)); }
void sh2_neg(Sh2Buf *b, uint8_t rm, uint8_t rn)             { sh2_put16(b, NM(0x600B, rm, rn)); }
void sh2_and_rr(Sh2Buf *b, uint8_t rm, uint8_t rn)          { sh2_put16(b, NM(0x2009, rm, rn)); }
void sh2_or_rr(Sh2Buf *b, uint8_t rm, uint8_t rn)           { sh2_put16(b, NM(0x200B, rm, rn)); }
void sh2_xor_rr(Sh2Buf *b, uint8_t rm, uint8_t rn)          { sh2_put16(b, NM(0x200A, rm, rn)); }
void sh2_tst_rr(Sh2Buf *b, uint8_t rm, uint8_t rn)          { sh2_put16(b, NM(0x2008, rm, rn)); }
void sh2_not(Sh2Buf *b, uint8_t rm, uint8_t rn)             { sh2_put16(b, NM(0x6007, rm, rn)); }
void sh2_tst_imm(Sh2Buf *b, uint8_t imm)                    { sh2_put16(b, (uint16_t)(0xC800u | imm)); }
void sh2_or_imm(Sh2Buf *b, uint8_t imm)                     { sh2_put16(b, (uint16_t)(0xCB00u | imm)); }
void sh2_and_imm(Sh2Buf *b, uint8_t imm)                    { sh2_put16(b, (uint16_t)(0xC900u | imm)); }
void sh2_xor_imm(Sh2Buf *b, uint8_t imm)                    { sh2_put16(b, (uint16_t)(0xCA00u | imm)); }

/* ---- Shifts ---- */

void sh2_shll(Sh2Buf *b, uint8_t rn)   { sh2_put16(b, (uint16_t)(0x4000u | ((uint16_t)rn << 8))); }
void sh2_shlr(Sh2Buf *b, uint8_t rn)   { sh2_put16(b, (uint16_t)(0x4001u | ((uint16_t)rn << 8))); }
void sh2_shal(Sh2Buf *b, uint8_t rn)   { sh2_put16(b, (uint16_t)(0x4020u | ((uint16_t)rn << 8))); }
void sh2_shar(Sh2Buf *b, uint8_t rn)   { sh2_put16(b, (uint16_t)(0x4021u | ((uint16_t)rn << 8))); }
void sh2_shll2(Sh2Buf *b, uint8_t rn)  { sh2_put16(b, (uint16_t)(0x4008u | ((uint16_t)rn << 8))); }
void sh2_shlr2(Sh2Buf *b, uint8_t rn)  { sh2_put16(b, (uint16_t)(0x4009u | ((uint16_t)rn << 8))); }
void sh2_shll8(Sh2Buf *b, uint8_t rn)  { sh2_put16(b, (uint16_t)(0x4018u | ((uint16_t)rn << 8))); }
void sh2_shlr8(Sh2Buf *b, uint8_t rn)  { sh2_put16(b, (uint16_t)(0x4019u | ((uint16_t)rn << 8))); }
void sh2_shll16(Sh2Buf *b, uint8_t rn) { sh2_put16(b, (uint16_t)(0x4028u | ((uint16_t)rn << 8))); }
void sh2_shlr16(Sh2Buf *b, uint8_t rn) { sh2_put16(b, (uint16_t)(0x4029u | ((uint16_t)rn << 8))); }
void sh2_shld(Sh2Buf *b, uint8_t rm, uint8_t rn) { sh2_put16(b, NM(0x400D, rm, rn)); }
void sh2_rotcl(Sh2Buf *b, uint8_t rn) { sh2_put16(b, (uint16_t)(0x4024u | ((uint16_t)rn << 8))); }
void sh2_shad(Sh2Buf *b, uint8_t rm, uint8_t rn) { sh2_put16(b, NM(0x400C, rm, rn)); }

/* ---- Compare ---- */

void sh2_cmp_eq_rr(Sh2Buf *b, uint8_t rm, uint8_t rn) { sh2_put16(b, NM(0x3000, rm, rn)); }
void sh2_cmp_hs_rr(Sh2Buf *b, uint8_t rm, uint8_t rn) { sh2_put16(b, NM(0x3002, rm, rn)); }
void sh2_cmp_ge_rr(Sh2Buf *b, uint8_t rm, uint8_t rn) { sh2_put16(b, NM(0x3003, rm, rn)); }
void sh2_cmp_hi_rr(Sh2Buf *b, uint8_t rm, uint8_t rn) { sh2_put16(b, NM(0x3006, rm, rn)); }
void sh2_cmp_gt_rr(Sh2Buf *b, uint8_t rm, uint8_t rn) { sh2_put16(b, NM(0x3007, rm, rn)); }
void sh2_cmp_pl(Sh2Buf *b, uint8_t rn)                { sh2_put16(b, (uint16_t)(0x4015u | ((uint16_t)rn << 8))); }
void sh2_cmp_pz(Sh2Buf *b, uint8_t rn)                { sh2_put16(b, (uint16_t)(0x4011u | ((uint16_t)rn << 8))); }
void sh2_cmp_eq_imm(Sh2Buf *b, uint8_t imm)           { sh2_put16(b, (uint16_t)(0x8800u | imm)); }
void sh2_dt(Sh2Buf *b, uint8_t rn)                    { sh2_put16(b, (uint16_t)(0x4010u | ((uint16_t)rn << 8))); }

/* ---- Multiply / divide ---- */

void sh2_mul_rr(Sh2Buf *b, uint8_t rm, uint8_t rn)    { sh2_put16(b, NM(0x0007, rm, rn)); }
void sh2_mulu_w(Sh2Buf *b, uint8_t rm, uint8_t rn)    { sh2_put16(b, NM(0x200E, rm, rn)); }
void sh2_muls_w(Sh2Buf *b, uint8_t rm, uint8_t rn)    { sh2_put16(b, NM(0x200F, rm, rn)); }
void sh2_dmulu(Sh2Buf *b, uint8_t rm, uint8_t rn)     { sh2_put16(b, NM(0x3005, rm, rn)); }
void sh2_dmuls(Sh2Buf *b, uint8_t rm, uint8_t rn)     { sh2_put16(b, NM(0x300D, rm, rn)); }
void sh2_sts_macl(Sh2Buf *b, uint8_t rn)              { sh2_put16(b, (uint16_t)(0x001Au | ((uint16_t)rn << 8))); }
void sh2_sts_mach(Sh2Buf *b, uint8_t rn)              { sh2_put16(b, (uint16_t)(0x000Au | ((uint16_t)rn << 8))); }
void sh2_lds_macl(Sh2Buf *b, uint8_t rm)              { sh2_put16(b, (uint16_t)(0x401Au | ((uint16_t)rm << 8))); }
void sh2_lds_mach(Sh2Buf *b, uint8_t rm)              { sh2_put16(b, (uint16_t)(0x400Au | ((uint16_t)rm << 8))); }
void sh2_clrmac(Sh2Buf *b)                            { sh2_put16(b, 0x0028u); }
void sh2_div0u(Sh2Buf *b)                             { sh2_put16(b, 0x0019u); }
void sh2_div1(Sh2Buf *b, uint8_t rm, uint8_t rn)      { sh2_put16(b, NM(0x3004, rm, rn)); }

/* ---- Control flow ---- */

void sh2_bra(Sh2Buf *b, int16_t disp) { sh2_put16(b, (uint16_t)(0xA000u | ((uint16_t)disp & 0xFFFu))); }
void sh2_bsr(Sh2Buf *b, int16_t disp) { sh2_put16(b, (uint16_t)(0xB000u | ((uint16_t)disp & 0xFFFu))); }
void sh2_bt(Sh2Buf *b, int8_t disp)   { sh2_put16(b, (uint16_t)(0x8900u | ((uint8_t)disp))); }
void sh2_bf(Sh2Buf *b, int8_t disp)   { sh2_put16(b, (uint16_t)(0x8B00u | ((uint8_t)disp))); }
void sh2_jmp(Sh2Buf *b, uint8_t rm)   { sh2_put16(b, (uint16_t)(0x402Bu | ((uint16_t)rm << 8))); }
void sh2_jsr(Sh2Buf *b, uint8_t rm)   { sh2_put16(b, (uint16_t)(0x400Bu | ((uint16_t)rm << 8))); }
void sh2_rts(Sh2Buf *b)               { sh2_put16(b, 0x000Bu); }
void sh2_nop(Sh2Buf *b)               { sh2_put16(b, 0x0009u); }

/* ---- Status / PR ---- */

void sh2_stsl_pr_pre(Sh2Buf *b, uint8_t rn)   { sh2_put16(b, (uint16_t)(0x4022u | ((uint16_t)rn << 8))); }
void sh2_ldsl_pr_post(Sh2Buf *b, uint8_t rn)   { sh2_put16(b, (uint16_t)(0x4026u | ((uint16_t)rn << 8))); }
void sh2_lds_pr(Sh2Buf *b, uint8_t rm)         { sh2_put16(b, (uint16_t)(0x402Au | ((uint16_t)rm << 8))); }
void sh2_sts_pr(Sh2Buf *b, uint8_t rn)         { sh2_put16(b, (uint16_t)(0x002Au | ((uint16_t)rn << 8))); }
void sh2_ldc_sr(Sh2Buf *b, uint8_t rm)         { sh2_put16(b, (uint16_t)(0x400Eu | ((uint16_t)rm << 8))); }
void sh2_movt(Sh2Buf *b, uint8_t rn)           { sh2_put16(b, (uint16_t)(0x0029u | ((uint16_t)rn << 8))); }
void sh2_clrt(Sh2Buf *b)                       { sh2_put16(b, 0x0008u); }
void sh2_sett(Sh2Buf *b)                       { sh2_put16(b, 0x0018u); }
