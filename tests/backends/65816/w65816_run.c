/* ============================================================================
 * Lightweight WDC 65C816 emulator & SNES PPU-port capture test runner
 *
 * Executes the opcodes the cfabric 65816 backend emits (native mode, with
 * m/x flag tracking), captures writes to the SNES PPU ports ($2100-$213F:
 * VRAM through $2116-$2119 with VMAIN stepping, CGRAM through $2121/$2122)
 * and can dump the resulting 64K VRAM, 512-byte CGRAM and CPU memory.
 * ============================================================================ */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t mem[65536];
static uint8_t vram[65536];      /* 32K words: even = low byte, odd = high */
static uint8_t cgram[512];
static uint8_t ppu_regs[64];     /* $2100-$213F, for inspection */
static uint16_t vmaddr;
static uint8_t vmain;
static uint8_t cgaddr;
static int cg_latch;

static uint16_t A, X, Y, S, D, PC;
static uint8_t P;
static int E = 1;               /* emulation flag */

#define FLAG_C 0x01u
#define FLAG_Z 0x02u
#define FLAG_I 0x04u
#define FLAG_D 0x08u
#define FLAG_X 0x10u           /* index width: 1 = 8-bit */
#define FLAG_M 0x20u           /* accumulator width: 1 = 8-bit */
#define FLAG_V 0x40u
#define FLAG_N 0x80u

#define ACC_BITS ((P & FLAG_M) ? 8 : 16)
#define IDX_BITS ((P & FLAG_X) ? 8 : 16)
#define ACC_MASK ((uint16_t)((P & FLAG_M) ? 0x00FFu : 0xFFFFu))
#define IDX_MASK ((uint16_t)((P & FLAG_X) ? 0x00FFu : 0xFFFFu))

static void set_nz(uint16_t v, int bits) {
    uint16_t sign = (uint16_t)(1u << (bits - 1));
    uint16_t mask = (uint16_t)(bits == 8 ? 0xFFu : 0xFFFFu);
    v &= mask;
    if (v == 0) P |= FLAG_Z; else P &= (uint8_t)~FLAG_Z;
    if (v & sign) P |= FLAG_N; else P &= (uint8_t)~FLAG_N;
}

static uint8_t rd(uint16_t addr) { return mem[addr]; }
static uint8_t rd_dp(uint16_t addr) { return mem[(uint16_t)(D + addr)]; }
static uint16_t rd16(uint16_t addr) { return (uint16_t)(mem[addr] | (mem[(uint16_t)(addr + 1u)] << 8)); }
static uint16_t rd16_dp(uint16_t addr) { return rd16((uint16_t)(D + addr)); }
static void wr(uint16_t addr, uint8_t v);
static void wr_dp(uint16_t addr, uint8_t v) { wr((uint16_t)(D + addr), v); }

static void push8(uint8_t v) { mem[S] = v; S--; }
static uint8_t pop8(void) { S++; return mem[S]; }
static void push16(uint16_t v) { push8((uint8_t)(v >> 8)); push8((uint8_t)(v & 0xFFu)); }
static uint16_t pop16(void) { uint16_t lo = pop8(); uint16_t hi = pop8(); return (uint16_t)((hi << 8) | lo); }

static void wr(uint16_t addr, uint8_t v) {
    if (addr >= 0x2100u && addr <= 0x213Fu) {
        ppu_regs[addr - 0x2100u] = v;
        mem[addr] = v; /* shadow the last written value for test dumps */
        switch (addr) {
        case 0x2115u: vmain = v; break;
        case 0x2116u: vmaddr = (uint16_t)((vmaddr & 0xFF00u) | v); break;
        case 0x2117u: vmaddr = (uint16_t)((vmaddr & 0x00FFu) | (v << 8)); break;
        case 0x2118u:
            vram[(vmaddr & 0x7FFFu) * 2u] = v;
            if (!(vmain & 0x80u)) vmaddr = (uint16_t)(vmaddr + (1u << (vmain & 3u)));
            break;
        case 0x2119u:
            vram[(vmaddr & 0x7FFFu) * 2u + 1u] = v;
            if (vmain & 0x80u) vmaddr = (uint16_t)(vmaddr + (1u << (vmain & 3u)));
            break;
        case 0x2121u: cgaddr = v; cg_latch = 0; break;
        case 0x2122u:
            cgram[(cgaddr & 0xFFu) * 2u + (cg_latch ? 1u : 0u)] = v;
            if (cg_latch) cgaddr++;
            cg_latch ^= 1;
            break;
        default: break;
        }
        return;
    }
    mem[addr] = v;
}

/* 8/16-bit aware ALU helpers. */
static void do_adc(uint16_t v) {
    int bits = ACC_BITS;
    uint16_t mask = ACC_MASK;
    v &= mask;
    uint16_t a = A & mask;
    uint32_t sum = (uint32_t)a + v + (P & FLAG_C);
    uint16_t r = (uint16_t)(sum & mask);
    if (sum > mask) P |= FLAG_C; else P &= (uint8_t)~FLAG_C;
    if (~(a ^ v) & (a ^ r) & (mask & 0x8000u ? 0x8000u : 0x80u)) P |= FLAG_V; else P &= (uint8_t)~FLAG_V;
    A = (uint16_t)((A & ~mask) | r);
    set_nz(r, bits);
}

static void do_sbc(uint16_t v) {
    int bits = ACC_BITS;
    uint16_t mask = ACC_MASK;
    v &= mask;
    uint16_t a = A & mask;
    uint32_t diff = (uint32_t)a - v - (P & FLAG_C ? 0u : 1u);
    uint16_t r = (uint16_t)(diff & mask);
    if (a >= v + (P & FLAG_C ? 0u : 1u)) P |= FLAG_C; else P &= (uint8_t)~FLAG_C;
    if ((a ^ v) & (a ^ r) & (mask & 0x8000u ? 0x8000u : 0x80u)) P |= FLAG_V; else P &= (uint8_t)~FLAG_V;
    A = (uint16_t)((A & ~mask) | r);
    set_nz(r, bits);
}

static void do_cmp(uint16_t v) {
    int bits = ACC_BITS;
    uint16_t mask = ACC_MASK;
    v &= mask;
    uint16_t a = A & mask;
    if (a >= v) P |= FLAG_C; else P &= (uint8_t)~FLAG_C;
    set_nz((uint16_t)(a - v), bits);
}

static uint16_t shift_mem(uint16_t addr, int op, int bits);
static uint16_t shift_a(int op, int bits);

/* op: 0 = ASL, 1 = LSR, 2 = ROL, 3 = ROR */
static uint16_t shift_val(uint16_t v, int op, int bits) {
    uint16_t mask = (uint16_t)(bits == 8 ? 0xFFu : 0xFFFFu);
    uint16_t sign = (uint16_t)(1u << (bits - 1));
    uint16_t r;
    v &= mask;
    switch (op) {
    case 0: if (v & sign) P |= FLAG_C; else P &= (uint8_t)~FLAG_C; r = (uint16_t)((v << 1) & mask); break;
    case 1: if (v & 1u) P |= FLAG_C; else P &= (uint8_t)~FLAG_C; r = (uint16_t)(v >> 1); break;
    case 2: { uint16_t c = (P & FLAG_C) ? 1u : 0u; if (v & sign) P |= FLAG_C; else P &= (uint8_t)~FLAG_C;
              r = (uint16_t)(((v << 1) | c) & mask); break; }
    default: { uint16_t c = (P & FLAG_C) ? sign : 0u; if (v & 1u) P |= FLAG_C; else P &= (uint8_t)~FLAG_C;
               r = (uint16_t)((v >> 1) | c); break; }
    }
    set_nz(r, bits);
    return r;
}

static uint16_t shift_mem(uint16_t addr, int op, int bits) {
    uint16_t v = (bits == 8) ? rd(addr) : rd16(addr);
    uint16_t r = shift_val(v, op, bits);
    if (bits == 8) wr(addr, (uint8_t)r);
    else { wr(addr, (uint8_t)(r & 0xFFu)); wr((uint16_t)(addr + 1u), (uint8_t)(r >> 8)); }
    return r;
}

static uint16_t shift_a(int op, int bits) {
    uint16_t mask = (uint16_t)(bits == 8 ? 0xFFu : 0xFFFFu);
    uint16_t r = shift_val(A & mask, op, bits);
    A = (uint16_t)((A & ~mask) | r);
    return r;
}

static int step(void) {
    uint8_t op = rd(PC++);
    switch (op) {
    case 0xEA: break;                       /* NOP */
    case 0x18: P &= (uint8_t)~FLAG_C; break; /* CLC */
    case 0x38: P |= FLAG_C; break;           /* SEC */
    case 0xD8: P &= (uint8_t)~FLAG_D; break; /* CLD */
    case 0x58: P &= (uint8_t)~FLAG_I; break; /* CLI */
    case 0x78: P |= FLAG_I; break;           /* SEI */

    /* Loads */
    case 0xA9: { int w = (P & FLAG_M) ? 1 : 2; uint16_t v = w == 1 ? rd(PC) : rd16(PC); PC = (uint16_t)(PC + w);
                 A = (uint16_t)((A & (w == 1 ? 0xFF00u : 0u)) | v); set_nz(v, w == 1 ? 8 : 16); break; }
    case 0xA5: { int w = (P & FLAG_M) ? 1 : 2; uint16_t v = w == 1 ? rd_dp(rd(PC)) : rd16_dp(rd(PC)); PC++;
                 A = (uint16_t)((A & (w == 1 ? 0xFF00u : 0u)) | v); set_nz(v, w == 1 ? 8 : 16); break; }
    case 0xB1: { uint8_t zp = rd(PC++); uint16_t ptr = rd16_dp(zp); uint16_t addr = (uint16_t)(ptr + Y);
                 int w = (P & FLAG_M) ? 1 : 2; uint16_t v = w == 1 ? rd(addr) : rd16(addr);
                 A = (uint16_t)((A & (w == 1 ? 0xFF00u : 0u)) | v); set_nz(v, w == 1 ? 8 : 16); break; }
    case 0xAD: { int w = (P & FLAG_M) ? 1 : 2; uint16_t a = rd16(PC); PC = (uint16_t)(PC + 2);
                 uint16_t v = w == 1 ? rd(a) : rd16(a);
                 A = (uint16_t)((A & (w == 1 ? 0xFF00u : 0u)) | v); set_nz(v, w == 1 ? 8 : 16); break; }
    case 0xA2: { int w = (P & FLAG_X) ? 1 : 2; uint16_t v = w == 1 ? rd(PC) : rd16(PC); PC = (uint16_t)(PC + w);
                 X = v; set_nz(v, w == 1 ? 8 : 16); break; }
    case 0xA0: { int w = (P & FLAG_X) ? 1 : 2; uint16_t v = w == 1 ? rd(PC) : rd16(PC); PC = (uint16_t)(PC + w);
                 Y = v; set_nz(v, w == 1 ? 8 : 16); break; }

    /* Stores */
    case 0x85: { uint8_t zp = rd(PC++); int w = (P & FLAG_M) ? 1 : 2;
                 if (w == 1) wr_dp(zp, (uint8_t)A); else { wr_dp(zp, (uint8_t)(A & 0xFF)); wr_dp((uint16_t)(zp + 1u), (uint8_t)(A >> 8)); } break; }
    case 0x91: { uint8_t zp = rd(PC++); uint16_t ptr = rd16_dp(zp); uint16_t addr = (uint16_t)(ptr + Y);
                 int w = (P & FLAG_M) ? 1 : 2;
                 if (w == 1) wr(addr, (uint8_t)A); else { wr(addr, (uint8_t)(A & 0xFF)); wr((uint16_t)(addr + 1u), (uint8_t)(A >> 8)); } break; }
    case 0x8D: { uint16_t a = rd16(PC); PC = (uint16_t)(PC + 2); int w = (P & FLAG_M) ? 1 : 2;
                 if (w == 1) wr(a, (uint8_t)A); else { wr(a, (uint8_t)(A & 0xFF)); wr((uint16_t)(a + 1u), (uint8_t)(A >> 8)); } break; }

    /* ALU */
    case 0x69: { int w = (P & FLAG_M) ? 1 : 2; uint16_t v = w == 1 ? rd(PC) : rd16(PC); PC = (uint16_t)(PC + w); do_adc(v); break; }
    case 0x65: { int w = (P & FLAG_M) ? 1 : 2; uint16_t v = w == 1 ? rd_dp(rd(PC)) : rd16_dp(rd(PC)); PC++; do_adc(v); break; }
    case 0xE9: { int w = (P & FLAG_M) ? 1 : 2; uint16_t v = w == 1 ? rd(PC) : rd16(PC); PC = (uint16_t)(PC + w); do_sbc(v); break; }
    case 0xE5: { int w = (P & FLAG_M) ? 1 : 2; uint16_t v = w == 1 ? rd_dp(rd(PC)) : rd16_dp(rd(PC)); PC++; do_sbc(v); break; }
    case 0x29: { int w = (P & FLAG_M) ? 1 : 2; uint16_t v = w == 1 ? rd(PC) : rd16(PC); PC = (uint16_t)(PC + w);
                 A &= v; set_nz(A, w == 1 ? 8 : 16); break; }
    case 0x25: { int w = (P & FLAG_M) ? 1 : 2; uint16_t v = w == 1 ? rd_dp(rd(PC)) : rd16_dp(rd(PC)); PC++;
                 A &= v; set_nz(A, w == 1 ? 8 : 16); break; }
    case 0x09: { int w = (P & FLAG_M) ? 1 : 2; uint16_t v = w == 1 ? rd(PC) : rd16(PC); PC = (uint16_t)(PC + w);
                 A |= v; set_nz(A, w == 1 ? 8 : 16); break; }
    case 0x05: { int w = (P & FLAG_M) ? 1 : 2; uint16_t v = w == 1 ? rd_dp(rd(PC)) : rd16_dp(rd(PC)); PC++;
                 A |= v; set_nz(A, w == 1 ? 8 : 16); break; }
    case 0x49: { int w = (P & FLAG_M) ? 1 : 2; uint16_t v = w == 1 ? rd(PC) : rd16(PC); PC = (uint16_t)(PC + w);
                 A ^= v; set_nz(A, w == 1 ? 8 : 16); break; }
    case 0x45: { int w = (P & FLAG_M) ? 1 : 2; uint16_t v = w == 1 ? rd_dp(rd(PC)) : rd16_dp(rd(PC)); PC++;
                 A ^= v; set_nz(A, w == 1 ? 8 : 16); break; }
    case 0xC9: { int w = (P & FLAG_M) ? 1 : 2; uint16_t v = w == 1 ? rd(PC) : rd16(PC); PC = (uint16_t)(PC + w); do_cmp(v); break; }
    case 0xC5: { int w = (P & FLAG_M) ? 1 : 2; uint16_t v = w == 1 ? rd_dp(rd(PC)) : rd16_dp(rd(PC)); PC++; do_cmp(v); break; }
    case 0xE0: { int w = (P & FLAG_X) ? 1 : 2; uint16_t v = w == 1 ? rd(PC) : rd16(PC); PC = (uint16_t)(PC + w);
                 uint16_t mask = (uint16_t)(w == 1 ? 0x00FFu : 0xFFFFu);
                 uint16_t x = X & mask;
                 if (x >= v) P |= FLAG_C; else P &= (uint8_t)~FLAG_C;
                 uint16_t r = (uint16_t)((x - v) & mask);
                 if (r == 0) P |= FLAG_Z; else P &= (uint8_t)~FLAG_Z;
                 if (r & (w == 1 ? 0x80u : 0x8000u)) P |= FLAG_N; else P &= (uint8_t)~FLAG_N;
                 break; }
    case 0xC0: { int w = (P & FLAG_X) ? 1 : 2; uint16_t v = w == 1 ? rd(PC) : rd16(PC); PC = (uint16_t)(PC + w);
                 uint16_t mask = (uint16_t)(w == 1 ? 0x00FFu : 0xFFFFu);
                 uint16_t y = Y & mask;
                 if (y >= v) P |= FLAG_C; else P &= (uint8_t)~FLAG_C;
                 uint16_t r = (uint16_t)((y - v) & mask);
                 if (r == 0) P |= FLAG_Z; else P &= (uint8_t)~FLAG_Z;
                 if (r & (w == 1 ? 0x80u : 0x8000u)) P |= FLAG_N; else P &= (uint8_t)~FLAG_N;
                 break; }

    /* Inc/dec */
    case 0xE6: { uint8_t zp = rd(PC++); int w = (P & FLAG_M) ? 1 : 2;
                 if (w == 1) { uint8_t v = (uint8_t)(rd_dp(zp) + 1u); wr_dp(zp, v); set_nz(v, 8); }
                 else { uint16_t v = (uint16_t)(rd16_dp(zp) + 1u); wr_dp(zp, (uint8_t)(v & 0xFF)); wr_dp((uint16_t)(zp + 1u), (uint8_t)(v >> 8)); set_nz(v, 16); } break; }
    case 0xE8: X = (uint16_t)((X + 1u) & IDX_MASK); set_nz(X, IDX_BITS); break;  /* INX */
    case 0xCA: X = (uint16_t)((X - 1u) & IDX_MASK); set_nz(X, IDX_BITS); break;  /* DEX */
    case 0xC8: Y = (uint16_t)((Y + 1u) & IDX_MASK); set_nz(Y, IDX_BITS); break;  /* INY */
    case 0x88: Y = (uint16_t)((Y - 1u) & IDX_MASK); set_nz(Y, IDX_BITS); break;  /* DEY */
    case 0x1A: A = (uint16_t)((A + 1u) & ACC_MASK); set_nz(A, ACC_BITS); break;  /* INC A */
    case 0x3A: A = (uint16_t)((A - 1u) & ACC_MASK); set_nz(A, ACC_BITS); break;  /* DEC A */

    /* Shifts */
    case 0x0A: shift_a(0, ACC_BITS); break;
    case 0x4A: shift_a(1, ACC_BITS); break;
    case 0x2A: shift_a(2, ACC_BITS); break;
    case 0x6A: shift_a(3, ACC_BITS); break;
    case 0x06: shift_mem((uint16_t)(D + rd(PC++)), 0, ACC_BITS); break;
    case 0x46: shift_mem((uint16_t)(D + rd(PC++)), 1, ACC_BITS); break;
    case 0x26: shift_mem((uint16_t)(D + rd(PC++)), 2, ACC_BITS); break;
    case 0x66: shift_mem((uint16_t)(D + rd(PC++)), 3, ACC_BITS); break;

    /* Transfers & stack */
    case 0xAA: X = (uint16_t)(A & IDX_MASK); set_nz(X, IDX_BITS); break;  /* TAX */
    case 0x8A: A = (uint16_t)((A & ~IDX_MASK) | X); set_nz(X, IDX_BITS); break; /* TXA */
    case 0xA8: Y = (uint16_t)(A & IDX_MASK); set_nz(Y, IDX_BITS); break;  /* TAY */
    case 0x98: A = (uint16_t)((A & ~IDX_MASK) | Y); set_nz(Y, IDX_BITS); break; /* TYA */
    case 0x48: if (P & FLAG_M) push8((uint8_t)A); else push16(A); break;   /* PHA */
    case 0x68: if (P & FLAG_M) { A = (uint16_t)((A & 0xFF00u) | pop8()); set_nz(A, 8); }
               else { A = pop16(); set_nz(A, 16); } break;                /* PLA */
    case 0xDA: if (P & FLAG_X) push8((uint8_t)X); else push16(X); break;   /* PHX */
    case 0xFA: if (P & FLAG_X) { X = pop8(); } else X = pop16(); set_nz(X, IDX_BITS); break; /* PLX */
    case 0x5A: if (P & FLAG_X) push8((uint8_t)Y); else push16(Y); break;   /* PHY */
    case 0x7A: if (P & FLAG_X) { Y = pop8(); } else Y = pop16(); set_nz(Y, IDX_BITS); break; /* PLY */
    case 0x08: push8(P); break;                                            /* PHP */
    case 0x28: P = pop8(); break;                                          /* PLP */
    case 0x8B: push8(0); break;                                            /* PHB */
    case 0xAB: pop8(); break;                                              /* PLB */
    case 0x0B: push16(D); break;                                           /* PHD */
    case 0x2B: D = pop16(); break;                                         /* PLD */

    /* 16-bit register transfers */
    case 0x9A: S = X; break;                                               /* TXS */
    case 0xBA: X = S; set_nz(X, IDX_BITS); break;                          /* TSX */
    case 0x1B: S = A; break;                                               /* TCS */
    case 0x3B: A = S; set_nz(A, ACC_BITS); break;                          /* TSC */
    case 0x5B: D = A; break;                                               /* TCD */
    case 0x7B: A = D; set_nz(A, ACC_BITS); break;                          /* TDC */
    case 0x9B: Y = X; set_nz(Y, IDX_BITS); break;                          /* TXY */
    case 0xBB: X = Y; set_nz(X, IDX_BITS); break;                          /* TYX */

    /* Mode control */
    case 0xC2: { uint8_t mask = rd(PC++); P &= (uint8_t)~mask; if (E) P |= FLAG_M | FLAG_X; break; } /* REP */
    case 0xE2: { uint8_t mask = rd(PC++); P |= mask; break; }                                      /* SEP */
    case 0xFB: { int c = (P & FLAG_C) ? 1 : 0; if (E) P |= FLAG_C; else P &= (uint8_t)~FLAG_C;
                 E = c; if (E) { P |= FLAG_M | FLAG_X; S = (uint16_t)((S & 0x00FFu) | 0x0100u); } break; } /* XCE */

    /* Branches */
    case 0x90: if (!(P & FLAG_C)) PC = (uint16_t)(PC + (int8_t)rd(PC) + 1); else PC++; break;
    case 0xB0: if (P & FLAG_C)  PC = (uint16_t)(PC + (int8_t)rd(PC) + 1); else PC++; break;
    case 0xF0: if (P & FLAG_Z)  PC = (uint16_t)(PC + (int8_t)rd(PC) + 1); else PC++; break;
    case 0xD0: if (!(P & FLAG_Z)) PC = (uint16_t)(PC + (int8_t)rd(PC) + 1); else PC++; break;
    case 0x10: if (!(P & FLAG_N)) PC = (uint16_t)(PC + (int8_t)rd(PC) + 1); else PC++; break;
    case 0x30: if (P & FLAG_N)  PC = (uint16_t)(PC + (int8_t)rd(PC) + 1); else PC++; break;
    case 0x80: PC = (uint16_t)(PC + (int8_t)rd(PC) + 1); break;            /* BRA */
    case 0x82: { int16_t rel = (int16_t)rd16(PC); PC = (uint16_t)(PC + 2 + rel); break; } /* BRL */

    /* Jumps */
    case 0x4C: PC = rd16(PC); break;                                       /* JMP abs */
    case 0x20: { uint16_t target = rd16(PC); uint16_t ret = (uint16_t)(PC + 1u); PC = target;
                 push16(ret); break; }                                     /* JSR abs */
    case 0x60: PC = (uint16_t)(pop16() + 1u); break;                       /* RTS */
    case 0x22: { uint32_t target = (uint32_t)(rd16(PC) | (rd((uint16_t)(PC + 2u)) << 16)); /* JSL (bank ignored) */
                 push16((uint16_t)(PC + 1u));
                 PC = (uint16_t)(target & 0xFFFFu); break; }
    case 0x6B: PC = (uint16_t)(pop16() + 1u); break;                       /* RTL */
    case 0x5C: PC = rd16(PC); break;                                       /* JML abs */

    case 0x40: { P = pop8(); PC = pop16(); break; }                        /* RTI */

    default:
        fprintf(stderr, "w65816_run: unsupported opcode 0x%02X at $%04X\n", op, (uint16_t)(PC - 1u));
        return -1;
    }
    return 1;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <file.bin|.sfc> [--max-steps N] [--dump-mem=ADDR,LEN,PATH] [--dump-vram=PATH] [--dump-cgram=PATH]\n", argv[0]);
        return 2;
    }
    const char *path = argv[1];
    const char *memdump = NULL, *vram_path = NULL, *cgram_path = NULL;
    uint64_t max_steps = 50000000ULL;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--max-steps") == 0 && i + 1 < argc) max_steps = strtoull(argv[++i], NULL, 0);
        else if (strncmp(argv[i], "--dump-mem=", 11) == 0) memdump = argv[i] + 11;
        else if (strncmp(argv[i], "--dump-vram=", 12) == 0) vram_path = argv[i] + 12;
        else if (strncmp(argv[i], "--dump-cgram=", 13) == 0) cgram_path = argv[i] + 13;
    }

    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return 1; }
    memset(mem, 0, sizeof(mem));
    size_t sl = strlen(path);
    if (sl >= 4 && strcmp(path + sl - 4, ".sfc") == 0) {
        /* LoROM: the program starts at file offset 0 = $80:8000. */
        size_t n = fread(mem + 0x8000, 1, 0x8000, f);
        (void)n;
    } else {
        size_t n = fread(mem + 0x8000, 1, sizeof(mem) - 0x8000u, f);
        (void)n;
    }
    fclose(f);

    /* Reset: emulation mode, 8-bit, stack at $01FF, direct page 0. */
    A = X = Y = D = 0;
    S = 0x01FFu;
    P = FLAG_M | FLAG_X | FLAG_I;
    E = 1;
    PC = 0x8000u;
    if (sl >= 4 && strcmp(path + sl - 4, ".sfc") == 0) {
        PC = rd16(0xFFFCu); /* RESET vector */
        if (PC == 0) PC = 0x8000u;
    }

    int trace = getenv("W65_TRACE") != NULL;
    uint64_t s = 0;
    for (; s < max_steps; s++) {
        if (mem[PC] == 0x4Cu && rd16((uint16_t)(PC + 1u)) == PC)
            break; /* JMP-to-self: done */
        if (trace)
            fprintf(stderr, "%04X: op %02X %02X %02X %02X A=%04X X=%04X Y=%04X S=%04X D=%04X P=%02X\n",
                    PC, mem[PC], mem[(uint16_t)(PC + 1u)], mem[(uint16_t)(PC + 2u)],
                    mem[(uint16_t)(PC + 3u)], A, X, Y, S, D, P);
        int r = step();
        if (r < 0) return 1;
    }
    if (s == max_steps)
        fprintf(stderr, "w65816_run: step limit %llu reached at $%04X\n",
                (unsigned long long)max_steps, PC);

    if (memdump) {
        unsigned addr = 0, len = 0;
        char dpath[512];
        if (sscanf(memdump, "%i,%i,%511s", &addr, &len, dpath) == 3) {
            addr &= 0xFFFFu;
            if (len > 0x10000u - addr) len = 0x10000u - addr;
            FILE *df = fopen(dpath, "wb");
            if (df) { fwrite(mem + addr, 1, len, df); fclose(df); }
        }
    }
    if (vram_path) {
        FILE *vf = fopen(vram_path, "wb");
        if (vf) { fwrite(vram, 1, sizeof(vram), vf); fclose(vf); }
    }
    if (cgram_path) {
        FILE *cf = fopen(cgram_path, "wb");
        if (cf) { fwrite(cgram, 1, sizeof(cgram), cf); fclose(cf); }
    }
    fprintf(stderr, "A=%u X=%u Y=%u P=%02X\n", (unsigned)A, (unsigned)X, (unsigned)Y, (unsigned)P);
    return 0;
}
