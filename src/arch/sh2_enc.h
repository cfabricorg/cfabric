/* ============================================================================
 * CFabric - Hitachi SuperH SH-2 (SH7604) Instruction Encoder
 *
 * The SH-2 is the Sega Saturn main CPU.  Instructions are 16-bit, big-endian,
 * fixed length; branches (BRA/BSR/JMP/JSR/RTS/BRAF/BSRF and the /S forms)
 * execute the following instruction in a delay slot.
 * ============================================================================ */
#ifndef CF_SH2_ENC_H
#define CF_SH2_ENC_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint8_t *buf;
    uint32_t off;
    uint32_t cap;
    bool     measure;
} Sh2Buf;

enum {
    SH2_R0 = 0, SH2_R1 = 1, SH2_R2 = 2, SH2_R3 = 3,
    SH2_R4 = 4, SH2_R5 = 5, SH2_R6 = 6, SH2_R7 = 7,
    SH2_R8 = 8, SH2_R9 = 9, SH2_R10 = 10, SH2_R11 = 11,
    SH2_R12 = 12, SH2_R13 = 13, SH2_R14 = 14, SH2_R15 = 15
};

/* Convention used by the emitter: R14 is the frame pointer, R15 the stack
 * pointer, R0-R3 are scratch. */
#define SH2_FP SH2_R14
#define SH2_SP SH2_R15

void sh2_put16(Sh2Buf *b, uint16_t w);

/* Data movement */
void sh2_mov_rr(Sh2Buf *b, uint8_t rm, uint8_t rn);          /* mov Rm,Rn */
void sh2_mov_imm(Sh2Buf *b, uint8_t imm, uint8_t rn);        /* mov #imm,Rn */
void sh2_movl_load(Sh2Buf *b, uint8_t rm, uint8_t rn);       /* mov.l @Rm,Rn */
void sh2_movl_store(Sh2Buf *b, uint8_t rm, uint8_t rn);      /* mov.l Rm,@Rn */
void sh2_movl_load_post(Sh2Buf *b, uint8_t rm, uint8_t rn);  /* mov.l @Rm+,Rn */
void sh2_movl_store_pre(Sh2Buf *b, uint8_t rm, uint8_t rn);  /* mov.l Rm,@-Rn */
void sh2_movb_store_pre(Sh2Buf *b, uint8_t rm, uint8_t rn);  /* mov.b Rm,@-Rn */
void sh2_movl_load_disp(Sh2Buf *b, uint8_t disp, uint8_t rm, uint8_t rn);
void sh2_movl_load_pcrel(Sh2Buf *b, uint8_t disp, uint8_t rn); /* mov.l @(disp,PC),Rn */
void sh2_movl_store_disp(Sh2Buf *b, uint8_t disp, uint8_t rm, uint8_t rn);
void sh2_movw_load(Sh2Buf *b, uint8_t rm);                   /* mov.w @Rm,R0 */
void sh2_movw_store(Sh2Buf *b, uint8_t rn);                  /* mov.w R0,@Rn */
void sh2_movb_load(Sh2Buf *b, uint8_t rm);                   /* mov.b @Rm,R0 */
void sh2_movb_store(Sh2Buf *b, uint8_t rn);                  /* mov.b R0,@Rn */
void sh2_movw_load_disp(Sh2Buf *b, uint8_t disp, uint8_t rm);/* mov.w @(disp,Rm),R0 */
void sh2_movw_store_disp(Sh2Buf *b, uint8_t disp, uint8_t rn);
void sh2_movb_load_disp(Sh2Buf *b, uint8_t disp, uint8_t rm);
void sh2_movb_store_disp(Sh2Buf *b, uint8_t disp, uint8_t rn);
void sh2_extu_b(Sh2Buf *b, uint8_t rm, uint8_t rn);
void sh2_extu_w(Sh2Buf *b, uint8_t rm, uint8_t rn);
void sh2_exts_b(Sh2Buf *b, uint8_t rm, uint8_t rn);
void sh2_exts_w(Sh2Buf *b, uint8_t rm, uint8_t rn);
void sh2_swap_b(Sh2Buf *b, uint8_t rm, uint8_t rn);
void sh2_swap_w(Sh2Buf *b, uint8_t rm, uint8_t rn);

/* Arithmetic and logic */
void sh2_add_rr(Sh2Buf *b, uint8_t rm, uint8_t rn);          /* add Rm,Rn */
void sh2_add_imm(Sh2Buf *b, uint8_t imm, uint8_t rn);        /* add #imm,Rn */
void sh2_sub_rr(Sh2Buf *b, uint8_t rm, uint8_t rn);
void sh2_neg(Sh2Buf *b, uint8_t rm, uint8_t rn);
void sh2_and_rr(Sh2Buf *b, uint8_t rm, uint8_t rn);
void sh2_or_rr(Sh2Buf *b, uint8_t rm, uint8_t rn);
void sh2_xor_rr(Sh2Buf *b, uint8_t rm, uint8_t rn);
void sh2_tst_rr(Sh2Buf *b, uint8_t rm, uint8_t rn);
void sh2_not(Sh2Buf *b, uint8_t rm, uint8_t rn);
void sh2_tst_imm(Sh2Buf *b, uint8_t imm);                    /* tst #imm,R0 */
void sh2_or_imm(Sh2Buf *b, uint8_t imm);                     /* or #imm,R0 */
void sh2_and_imm(Sh2Buf *b, uint8_t imm);                    /* and #imm,R0 */
void sh2_xor_imm(Sh2Buf *b, uint8_t imm);                    /* xor #imm,R0 */

/* Shifts */
void sh2_shll(Sh2Buf *b, uint8_t rn);
void sh2_shlr(Sh2Buf *b, uint8_t rn);
void sh2_shal(Sh2Buf *b, uint8_t rn);
void sh2_shar(Sh2Buf *b, uint8_t rn);
void sh2_shll2(Sh2Buf *b, uint8_t rn);
void sh2_shlr2(Sh2Buf *b, uint8_t rn);
void sh2_shll8(Sh2Buf *b, uint8_t rn);
void sh2_shlr8(Sh2Buf *b, uint8_t rn);
void sh2_shll16(Sh2Buf *b, uint8_t rn);
void sh2_shlr16(Sh2Buf *b, uint8_t rn);
void sh2_shld(Sh2Buf *b, uint8_t rm, uint8_t rn);
void sh2_shad(Sh2Buf *b, uint8_t rm, uint8_t rn);
void sh2_rotcl(Sh2Buf *b, uint8_t rn);

/* Compare */
void sh2_cmp_eq_rr(Sh2Buf *b, uint8_t rm, uint8_t rn);
void sh2_cmp_hs_rr(Sh2Buf *b, uint8_t rm, uint8_t rn);
void sh2_cmp_ge_rr(Sh2Buf *b, uint8_t rm, uint8_t rn);
void sh2_cmp_hi_rr(Sh2Buf *b, uint8_t rm, uint8_t rn);
void sh2_cmp_gt_rr(Sh2Buf *b, uint8_t rm, uint8_t rn);
void sh2_cmp_pl(Sh2Buf *b, uint8_t rn);
void sh2_cmp_pz(Sh2Buf *b, uint8_t rn);
void sh2_cmp_eq_imm(Sh2Buf *b, uint8_t imm);                 /* cmp/eq #imm,R0 */
void sh2_dt(Sh2Buf *b, uint8_t rn);

/* Multiply / divide */
void sh2_mul_rr(Sh2Buf *b, uint8_t rm, uint8_t rn);          /* mul.l Rm,Rn -> MACH:MACL */
void sh2_mulu_w(Sh2Buf *b, uint8_t rm, uint8_t rn);
void sh2_muls_w(Sh2Buf *b, uint8_t rm, uint8_t rn);
void sh2_dmulu(Sh2Buf *b, uint8_t rm, uint8_t rn);            /* dmulu.l -> MACH:MACL */
void sh2_dmuls(Sh2Buf *b, uint8_t rm, uint8_t rn);
void sh2_sts_macl(Sh2Buf *b, uint8_t rn);
void sh2_sts_mach(Sh2Buf *b, uint8_t rn);
void sh2_lds_macl(Sh2Buf *b, uint8_t rm);
void sh2_lds_mach(Sh2Buf *b, uint8_t rm);
void sh2_clrmac(Sh2Buf *b);
void sh2_div0u(Sh2Buf *b);
void sh2_div1(Sh2Buf *b, uint8_t rm, uint8_t rn);

/* Control flow (delay-slot instructions need a following sh2_nop unless the
 * slot is filled by the caller). */
void sh2_bra(Sh2Buf *b, int16_t disp);        /* disp in words, from PC+4 */
void sh2_bsr(Sh2Buf *b, int16_t disp);
void sh2_bt(Sh2Buf *b, int8_t disp);
void sh2_bf(Sh2Buf *b, int8_t disp);
void sh2_jmp(Sh2Buf *b, uint8_t rm);
void sh2_jsr(Sh2Buf *b, uint8_t rm);
void sh2_rts(Sh2Buf *b);
void sh2_nop(Sh2Buf *b);

/* Status / PR */
void sh2_stsl_pr_pre(Sh2Buf *b, uint8_t rn);   /* sts.l pr,@-Rn */
void sh2_ldsl_pr_post(Sh2Buf *b, uint8_t rn);   /* lds.l @Rn+,pr */
void sh2_lds_pr(Sh2Buf *b, uint8_t rm);         /* lds Rm,pr */
void sh2_sts_pr(Sh2Buf *b, uint8_t rn);         /* sts pr,Rn */
void sh2_ldc_sr(Sh2Buf *b, uint8_t rm);         /* ldc Rm,sr */
void sh2_movt(Sh2Buf *b, uint8_t rn);           /* movt Rn */
void sh2_clrt(Sh2Buf *b);
void sh2_sett(Sh2Buf *b);

#endif
