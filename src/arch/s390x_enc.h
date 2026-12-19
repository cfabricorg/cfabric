/* s390x instruction encoders.
 *
 * Every helper writes one instruction into `p` (which must have room for the
 * returned number of bytes) and returns its length.  The byte order is the
 * z/Architecture instruction stream order, not host order.  Displacements
 * follow the RXE/RSY quirk: D[11:8] lives in the B2 byte, D[7:0] next and
 * D[19:12] last.  Keep these helpers free of emitter state so the encoder
 * tests can diff them against llvm-mc. */
#ifndef CF_S390X_ENC_H
#define CF_S390X_ENC_H

#include <stdbool.h>
#include <stdint.h>

/* RR: 2 bytes. */
uint32_t cf_s390x_enc_rr(uint8_t *p, uint8_t op, unsigned r1, unsigned r2);
/* RRE: 4 bytes. */
uint32_t cf_s390x_enc_rre(uint8_t *p, uint8_t op2, unsigned r1, unsigned r2);
/* RX: 4 bytes, 12-bit displacement. */
uint32_t cf_s390x_enc_rx(uint8_t *p, uint8_t op, unsigned r1, unsigned x2,
                         unsigned b2, int32_t d);
/* RXY (E3): 6 bytes, 20-bit displacement. */
uint32_t cf_s390x_enc_rxy(uint8_t *p, uint8_t op2, unsigned r1, unsigned x2,
                          unsigned b2, int32_t d);
/* RSY (EB): 6 bytes, register range/length plus a 20-bit displacement. */
uint32_t cf_s390x_enc_rsy(uint8_t *p, uint8_t op2, unsigned r1, unsigned r3,
                          unsigned b2, int32_t d);
/* RI (A7): 4 bytes, 16-bit immediate. */
uint32_t cf_s390x_enc_ri(uint8_t *p, uint8_t op2, unsigned r1, int32_t imm);
/* RIL-a (C0): 6 bytes, 32-bit immediate. */
uint32_t cf_s390x_enc_c0(uint8_t *p, uint8_t op2, unsigned r1, int32_t imm);
/* RIL-b (C2): 6 bytes, 32-bit immediate (64-bit ALU/memory-immediate group). */
uint32_t cf_s390x_enc_c2(uint8_t *p, uint8_t op2, unsigned r1, int32_t imm);
/* SS-a (D2): 6 bytes, one length byte plus two 12-bit displacements. */
uint32_t cf_s390x_enc_ss(uint8_t *p, uint8_t op, unsigned len,
                         unsigned b1, int32_t d1, unsigned b2, int32_t d2);
/* RIE-f (EC): 6 bytes, rotate-and-insert-selected-bits. */
uint32_t cf_s390x_enc_risbg(uint8_t *p, unsigned r1, unsigned r2,
                            unsigned i3, unsigned i4, unsigned i5);

/* The same syscall sequence can be inlined by the image emitter or
 * followed by BR r14 to provide a function in a linked program. */
#define CF_S390X_SYSCALL_MAX 48u
#define CF_S390X_SYS_EXIT_GROUP 248
uint32_t cf_s390x_linux_syscall(uint8_t *buf, const char *name);

/* Linux _start, at most 50 bytes. Entry offsets are relative to the stub.
 * If requested, call_off receives the main BRASL displacement field. */
uint32_t cf_s390x_linux_stub(uint8_t *stub, uint32_t main_off, uint32_t init_off,
                              bool has_init, uint32_t *call_off);

#endif
