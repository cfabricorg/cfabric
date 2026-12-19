/* s390x encoder probe: prints "<assembly text>\t<hex bytes>" per instruction.
 * tests/test_s390x_enc.py assembles the same text with llvm-mc and diffs the
 * bytes, so the encoder stays honest against a vendor-grade assembler. */
#include <stdio.h>
#include <string.h>

#include "arch/s390x_enc.h"

static uint8_t buf[16];

typedef struct {
    const char *asm_text;
    int         which;      /* encoder selector */
    int         a, b, c, d, e;
} Case;

enum { RR, RRE, RX, RXY, RSY, RI, C0, C2, SS, RISBG };

static const Case cases[] = {
    { "lgr %r2,%r3",                 RRE, 0x04, 2, 3, 0, 0 },
    { "lr %r2,%r3",                  RR,  0x18, 2, 3, 0, 0 },
    { "agr %r2,%r3",                 RRE, 0x08, 2, 3, 0, 0 },
    { "sgr %r2,%r3",                 RRE, 0x09, 2, 3, 0, 0 },
    { "algr %r2,%r3",                RRE, 0x0A, 2, 3, 0, 0 },
    { "slgr %r2,%r3",                RRE, 0x0B, 2, 3, 0, 0 },
    { "msgr %r2,%r3",                RRE, 0x0C, 2, 3, 0, 0 },
    { "dsgr %r2,%r3",                RRE, 0x0D, 2, 3, 0, 0 },
    { "dlgr %r0,%r3",                RRE, 0x87, 0, 3, 0, 0 },
    { "mlgr %r0,%r3",                RRE, 0x86, 0, 3, 0, 0 },
    { "ngr %r2,%r3",                 RRE, 0x80, 2, 3, 0, 0 },
    { "ogr %r2,%r3",                 RRE, 0x81, 2, 3, 0, 0 },
    { "xgr %r2,%r3",                 RRE, 0x82, 2, 3, 0, 0 },
    { "cgr %r2,%r3",                 RRE, 0x20, 2, 3, 0, 0 },
    { "clgr %r2,%r3",                RRE, 0x21, 2, 3, 0, 0 },
    { "ltgr %r2,%r3",                RRE, 0x02, 2, 3, 0, 0 },
    { "lgfr %r2,%r3",                RRE, 0x14, 2, 3, 0, 0 },
    { "llgfr %r2,%r3",               RRE, 0x16, 2, 3, 0, 0 },
    { "lgbr %r2,%r3",                RRE, 0x06, 2, 3, 0, 0 },
    { "llgcr %r2,%r3",               RRE, 0x84, 2, 3, 0, 0 },
    { "lghr %r2,%r3",                RRE, 0x07, 2, 3, 0, 0 },
    { "llghr %r2,%r3",               RRE, 0x85, 2, 3, 0, 0 },
    { "flogr %r2,%r3",               RRE, 0x83, 2, 3, 0, 0 },
    { "lghi %r2,42",                 RI,  0x09, 2, 42, 0, 0 },
    { "cghi %r2,42",                 RI,  0x0F, 2, 42, 0, 0 },
    { "aghi %r2,-16",                RI,  0x0B, 2, -16, 0, 0 },
    { "lgfi %r2,100000",             C0,  0x01, 2, 100000, 0, 0 },
    { "iihf %r2,1",                  C0,  0x08, 2, 1, 0, 0 },
    { "iilf %r2,2",                  C0,  0x09, 2, 2, 0, 0 },
    { "agfi %r2,-100000",            C2,  0x08, 2, -100000, 0, 0 },
    { "cgfi %r2,-100000",            C2,  0x0C, 2, -100000, 0, 0 },
    { "clgfi %r2,100000",            C2,  0x0E, 2, 100000, 0, 0 },
    { "lg %r2,16(%r3)",              RXY, 0x04, 2, 0, 3, 16 },
    { "lg %r2,74565(%r3)",           RXY, 0x04, 2, 0, 3, 74565 },
    { "stg %r2,-16(%r3)",            RXY, 0x24, 2, 0, 3, -16 },
    { "ly %r2,16(%r3)",              RXY, 0x58, 2, 0, 3, 16 },
    { "sty %r2,16(%r3)",             RXY, 0x50, 2, 0, 3, 16 },
    { "lay %r2,16(%r3)",             RXY, 0x71, 2, 0, 3, 16 },
    { "llgc %r2,16(%r3)",            RXY, 0x90, 2, 0, 3, 16 },
    { "llgh %r2,16(%r3)",            RXY, 0x91, 2, 0, 3, 16 },
    { "lgb %r2,16(%r3)",             RXY, 0x77, 2, 0, 3, 16 },
    { "lgh %r2,16(%r3)",             RXY, 0x15, 2, 0, 3, 16 },
    { "lgf %r2,16(%r3)",             RXY, 0x14, 2, 0, 3, 16 },
    { "llgf %r2,16(%r3)",            RXY, 0x16, 2, 0, 3, 16 },
    { "stc %r2,16(%r3)",             RX,  0x42, 2, 0, 3, 16 },
    { "sth %r2,16(%r3)",             RX,  0x40, 2, 0, 3, 16 },
    { "sllg %r2,%r3,4",              RSY, 0x0D, 2, 3, 0, 4 },
    { "srlg %r2,%r3,63",             RSY, 0x0C, 2, 3, 0, 63 },
    { "srag %r2,%r3,4",              RSY, 0x0A, 2, 3, 0, 4 },
    { "mvc 0(16,%r1),0(%r2)",        SS,  0xD2, 16, 1, 0, 0 },
    { "risbg %r2,%r3,8,16,24",       RISBG, 2, 3, 8, 16, 24 },
};

int main(void) {
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const Case *c = &cases[i];
        uint32_t n = 0;
        switch (c->which) {
        case RR:    n = cf_s390x_enc_rr(buf, (uint8_t)c->a, c->b, c->c); break;
        case RRE:   n = cf_s390x_enc_rre(buf, (uint8_t)c->a, c->b, c->c); break;
        case RX:    n = cf_s390x_enc_rx(buf, (uint8_t)c->a, c->b, c->c, c->d, c->e); break;
        case RXY:   n = cf_s390x_enc_rxy(buf, (uint8_t)c->a, c->b, c->c, c->d, c->e); break;
        case RSY:   n = cf_s390x_enc_rsy(buf, (uint8_t)c->a, c->b, c->c, c->d, c->e); break;
        case RI:    n = cf_s390x_enc_ri(buf, (uint8_t)c->a, c->b, c->c); break;
        case C0:    n = cf_s390x_enc_c0(buf, (uint8_t)c->a, c->b, c->c); break;
        case C2:    n = cf_s390x_enc_c2(buf, (uint8_t)c->a, c->b, c->c); break;
        case SS:    n = cf_s390x_enc_ss(buf, (uint8_t)c->a, c->b, c->c, c->d, 2, 0); break;
        case RISBG: n = cf_s390x_enc_risbg(buf, c->a, c->b, c->c, c->d, c->e); break;
        }
        printf("%s\t", c->asm_text);
        for (uint32_t k = 0; k < n; k++) printf("%02x", buf[k]);
        printf("\n");
    }
    return 0;
}
