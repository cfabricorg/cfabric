/* ============================================================================
 * CFabric - WDC 65C816 instruction encoder (extends the 6502 encoder)
 * ============================================================================ */
#include "w65816_enc.h"

void w65_rep_imm(M6502Buf *b, uint8_t mask) { m6502_emit8(b, 0xC2u); m6502_emit8(b, mask); }
void w65_sep_imm(M6502Buf *b, uint8_t mask) { m6502_emit8(b, 0xE2u); m6502_emit8(b, mask); }
void w65_xce(M6502Buf *b)                   { m6502_emit8(b, 0xFBu); }

void w65_tcs(M6502Buf *b) { m6502_emit8(b, 0x1Bu); }
void w65_tsc(M6502Buf *b) { m6502_emit8(b, 0x3Bu); }
void w65_txs(M6502Buf *b) { m6502_emit8(b, 0x9Au); }
void w65_tsx(M6502Buf *b) { m6502_emit8(b, 0xBAu); }
void w65_tcd(M6502Buf *b) { m6502_emit8(b, 0x5Bu); }
void w65_tdc(M6502Buf *b) { m6502_emit8(b, 0x7Bu); }
void w65_txy(M6502Buf *b) { m6502_emit8(b, 0x9Bu); }
void w65_tyx(M6502Buf *b) { m6502_emit8(b, 0xBBu); }

void w65_phd(M6502Buf *b) { m6502_emit8(b, 0x0Bu); }
void w65_pld(M6502Buf *b) { m6502_emit8(b, 0x2Bu); }
void w65_phb(M6502Buf *b) { m6502_emit8(b, 0x8Bu); }
void w65_plb(M6502Buf *b) { m6502_emit8(b, 0xABu); }
void w65_phk(M6502Buf *b) { m6502_emit8(b, 0x4Bu); }
void w65_phx(M6502Buf *b) { m6502_emit8(b, 0xDAu); }
void w65_plx(M6502Buf *b) { m6502_emit8(b, 0xFAu); }
void w65_phy(M6502Buf *b) { m6502_emit8(b, 0x5Au); }
void w65_ply(M6502Buf *b) { m6502_emit8(b, 0x7Au); }

void w65_pea(M6502Buf *b, uint16_t v) { m6502_emit8(b, 0xF4u); m6502_emit16(b, v); }

void w65_lda_imm16(M6502Buf *b, uint16_t n) { m6502_emit8(b, 0xA9u); m6502_emit16(b, n); }
void w65_ldx_imm16(M6502Buf *b, uint16_t n) { m6502_emit8(b, 0xA2u); m6502_emit16(b, n); }
void w65_ldy_imm16(M6502Buf *b, uint16_t n) { m6502_emit8(b, 0xA0u); m6502_emit16(b, n); }
void w65_adc_imm16(M6502Buf *b, uint16_t n) { m6502_emit8(b, 0x69u); m6502_emit16(b, n); }
void w65_sbc_imm16(M6502Buf *b, uint16_t n) { m6502_emit8(b, 0xE9u); m6502_emit16(b, n); }
void w65_and_imm16(M6502Buf *b, uint16_t n) { m6502_emit8(b, 0x29u); m6502_emit16(b, n); }
void w65_ora_imm16(M6502Buf *b, uint16_t n) { m6502_emit8(b, 0x09u); m6502_emit16(b, n); }
void w65_eor_imm16(M6502Buf *b, uint16_t n) { m6502_emit8(b, 0x49u); m6502_emit16(b, n); }
void w65_cmp_imm16(M6502Buf *b, uint16_t n) { m6502_emit8(b, 0xC9u); m6502_emit16(b, n); }
void w65_cpx_imm16(M6502Buf *b, uint16_t n) { m6502_emit8(b, 0xE0u); m6502_emit16(b, n); }

void w65_lda_dp_ind(M6502Buf *b, uint8_t zp) { m6502_emit8(b, 0xB2u); m6502_emit8(b, zp); }
void w65_sta_dp_ind(M6502Buf *b, uint8_t zp) { m6502_emit8(b, 0x92u); m6502_emit8(b, zp); }

void w65_ldx_abs(M6502Buf *b, uint16_t addr) { m6502_emit8(b, 0xAEu); m6502_emit16(b, addr); }
void w65_stx_abs(M6502Buf *b, uint16_t addr) { m6502_emit8(b, 0x8Eu); m6502_emit16(b, addr); }
void w65_stz_zp(M6502Buf *b, uint8_t zp)     { m6502_emit8(b, 0x64u); m6502_emit8(b, zp); }
void w65_stz_abs(M6502Buf *b, uint16_t addr) { m6502_emit8(b, 0x9Cu); m6502_emit16(b, addr); }

void w65_inc_a(M6502Buf *b) { m6502_emit8(b, 0x1Au); }
void w65_dec_a(M6502Buf *b) { m6502_emit8(b, 0x3Au); }

void w65_bra(M6502Buf *b, int8_t rel)  { m6502_emit8(b, 0x80u); m6502_emit8(b, (uint8_t)rel); }
void w65_brl(M6502Buf *b, int16_t rel) { m6502_emit8(b, 0x82u); m6502_emit16(b, (uint16_t)rel); }
void w65_jml(M6502Buf *b, uint32_t addr) {
    m6502_emit8(b, 0x5Cu);
    m6502_emit8(b, (uint8_t)(addr & 0xFFu));
    m6502_emit8(b, (uint8_t)((addr >> 8) & 0xFFu));
    m6502_emit8(b, (uint8_t)((addr >> 16) & 0xFFu));
}
void w65_jsl(M6502Buf *b, uint32_t addr) {
    m6502_emit8(b, 0x22u);
    m6502_emit8(b, (uint8_t)(addr & 0xFFu));
    m6502_emit8(b, (uint8_t)((addr >> 8) & 0xFFu));
    m6502_emit8(b, (uint8_t)((addr >> 16) & 0xFFu));
}
void w65_rtl(M6502Buf *b) { m6502_emit8(b, 0x6Bu); }

void w65_mvn(M6502Buf *b, uint8_t dst_bank, uint8_t src_bank) {
    m6502_emit8(b, 0x54u); m6502_emit8(b, dst_bank); m6502_emit8(b, src_bank);
}
void w65_mvp(M6502Buf *b, uint8_t dst_bank, uint8_t src_bank) {
    m6502_emit8(b, 0x44u); m6502_emit8(b, dst_bank); m6502_emit8(b, src_bank);
}
