/* ============================================================================
 * CFabric - WDC 65C816 instruction encoder (extends the 6502 encoder)
 *
 * The 65816 shares the 6502 opcodes; these are the native-mode additions.
 * Width-sensitive instructions (LDA #imm, LDX #imm, ...) take an explicit
 * 16-bit form: in native mode with m=0 / x=0 the immediate is a full word.
 * ============================================================================ */
#ifndef CF_W65816_ENC_H
#define CF_W65816_ENC_H

#include "m6502_enc.h"

/* Processor status control */
void w65_rep_imm(M6502Buf *b, uint8_t mask);   /* C2 ib: clear m/x bits */
void w65_sep_imm(M6502Buf *b, uint8_t mask);   /* E2 ib: set m/x bits */
void w65_xce(M6502Buf *b);                     /* FB: exchange carry/emulation */

/* 16-bit transfers */
void w65_tcs(M6502Buf *b);                     /* 1B: A -> S */
void w65_tsc(M6502Buf *b);                     /* 3B: S -> A */
void w65_txs(M6502Buf *b);                     /* 9A: X -> S */
void w65_tsx(M6502Buf *b);                     /* BA: S -> X */
void w65_tcd(M6502Buf *b);                     /* 5B: A -> D */
void w65_tdc(M6502Buf *b);                     /* 7B: D -> A */
void w65_txy(M6502Buf *b);                     /* 9B: X -> Y */
void w65_tyx(M6502Buf *b);                     /* BB: Y -> X */

/* Stack */
void w65_phd(M6502Buf *b);                     /* 0B */
void w65_pld(M6502Buf *b);                     /* 2B */
void w65_phb(M6502Buf *b);                     /* 8B */
void w65_plb(M6502Buf *b);                     /* AB */
void w65_phk(M6502Buf *b);                     /* 4B */
void w65_phx(M6502Buf *b);                     /* DA */
void w65_plx(M6502Buf *b);                     /* FA */
void w65_phy(M6502Buf *b);                     /* 5A */
void w65_ply(M6502Buf *b);                     /* 7A */
void w65_pea(M6502Buf *b, uint16_t v);         /* F4 lo hi */

/* Immediates in the 16-bit width */
void w65_lda_imm16(M6502Buf *b, uint16_t n);
void w65_ldx_imm16(M6502Buf *b, uint16_t n);
void w65_ldy_imm16(M6502Buf *b, uint16_t n);
void w65_adc_imm16(M6502Buf *b, uint16_t n);
void w65_sbc_imm16(M6502Buf *b, uint16_t n);
void w65_and_imm16(M6502Buf *b, uint16_t n);
void w65_ora_imm16(M6502Buf *b, uint16_t n);
void w65_eor_imm16(M6502Buf *b, uint16_t n);
void w65_cmp_imm16(M6502Buf *b, uint16_t n);
void w65_cpx_imm16(M6502Buf *b, uint16_t n);

/* Direct-page indirect (16-bit operand at (dp)) */
void w65_lda_dp_ind(M6502Buf *b, uint8_t zp);  /* B2 */
void w65_sta_dp_ind(M6502Buf *b, uint8_t zp);  /* 92 */

/* Absolute-indexed forms the 6502 set lacks */
void w65_ldx_abs(M6502Buf *b, uint16_t addr);  /* AE */
void w65_stx_abs(M6502Buf *b, uint16_t addr);  /* 8E */
void w65_stz_zp(M6502Buf *b, uint8_t zp);      /* 64 */
void w65_stz_abs(M6502Buf *b, uint16_t addr);  /* 9C */

/* Accumulator inc/dec */
void w65_inc_a(M6502Buf *b);                   /* 1A */
void w65_dec_a(M6502Buf *b);                   /* 3A */

/* Branches and jumps */
void w65_bra(M6502Buf *b, int8_t rel);         /* 80 rel8 */
void w65_brl(M6502Buf *b, int16_t rel);        /* 82 rel16 */
void w65_jml(M6502Buf *b, uint32_t addr);      /* 5C lo hi bank */
void w65_jsl(M6502Buf *b, uint32_t addr);      /* 22 lo hi bank */
void w65_rtl(M6502Buf *b);                     /* 6B */

/* Block moves */
void w65_mvn(M6502Buf *b, uint8_t dst_bank, uint8_t src_bank); /* 54 */
void w65_mvp(M6502Buf *b, uint8_t dst_bank, uint8_t src_bank); /* 44 */

#endif
