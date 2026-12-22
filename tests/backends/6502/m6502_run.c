/* ============================================================================
 * Lightweight MOS 6502 emulator & C64/Apple II/Apple I I/O test runner
 * ============================================================================ */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t mem[65536];
static uint8_t A, X, Y, S, P;
static uint16_t PC;

#define FLAG_C 0x01u
#define FLAG_Z 0x02u
#define FLAG_I 0x04u
#define FLAG_D 0x08u
#define FLAG_B 0x10u
#define FLAG_U 0x20u
#define FLAG_V 0x40u
#define FLAG_N 0x80u

static void set_nz(uint8_t v) {
    if (v == 0) P |= FLAG_Z; else P &= (uint8_t)~FLAG_Z;
    if (v & 0x80u) P |= FLAG_N; else P &= (uint8_t)~FLAG_N;
}

/* NES mode: capture PPU port traffic so tests can inspect nametable and CHR. */
static int is_nes = 0;
static uint8_t ppu_vram[0x4000];
static uint16_t ppu_addr;
static int ppu_latch; /* 0 = next $2006 write is the high byte */

static uint8_t rd(uint16_t addr) {
    if (is_nes && addr == 0x2002u) return 0x80u; /* vblank is always ready */
    return mem[addr];
}
static uint16_t rd16(uint16_t addr) { return (uint16_t)mem[addr] | ((uint16_t)mem[(uint16_t)(addr + 1u)] << 8); }
static void wr(uint16_t addr, uint8_t v) {
    if (is_nes) {
        if (addr == 0x2006u) {
            if (!ppu_latch) ppu_addr = (uint16_t)((ppu_addr & 0x00FFu) | ((uint16_t)(v & 0x3Fu) << 8));
            else ppu_addr = (uint16_t)((ppu_addr & 0x3F00u) | v);
            ppu_latch ^= 1;
            return;
        }
        if (addr == 0x2007u) {
            ppu_vram[ppu_addr & 0x3FFFu] = v;
            ppu_addr = (uint16_t)((ppu_addr + 1u) & 0x3FFFu);
            return;
        }
    }
    mem[addr] = v;
}
static void push(uint8_t v) { mem[0x0100u + S] = v; S--; }
static uint8_t pop(void) { S++; return mem[0x0100u + S]; }

static void do_adc(uint8_t val) {
    uint16_t sum = (uint16_t)A + (uint16_t)val + ((P & FLAG_C) ? 1u : 0u);
    if (sum > 0xffu) P |= FLAG_C; else P &= (uint8_t)~FLAG_C;
    uint8_t r = (uint8_t)(sum & 0xffu);
    if (~(A ^ val) & (A ^ r) & 0x80u) P |= FLAG_V; else P &= (uint8_t)~FLAG_V;
    A = r;
    set_nz(A);
}

static void do_sbc(uint8_t val) {
    do_adc((uint8_t)~val);
}

static void do_cmp(uint8_t reg, uint8_t val) {
    uint16_t d = (uint16_t)reg - (uint16_t)val;
    if (reg >= val) P |= FLAG_C; else P &= (uint8_t)~FLAG_C;
    set_nz((uint8_t)(d & 0xffu));
}

static int step(void) {
    uint8_t op = rd(PC++);
    switch (op) {
    case 0x00: return 0; /* BRK */
    case 0xEA: break;    /* NOP */
    case 0x18: P &= (uint8_t)~FLAG_C; break;
    case 0x38: P |= FLAG_C; break;
    case 0xD8: P &= (uint8_t)~FLAG_D; break;
    case 0x58: P &= (uint8_t)~FLAG_I; break;
    case 0x78: P |= FLAG_I; break;

    case 0xA9: A = rd(PC++); set_nz(A); break;
    case 0xA5: A = rd(rd(PC++)); set_nz(A); break;
    case 0xB5: A = rd((uint8_t)(rd(PC++) + X)); set_nz(A); break;
    case 0xAD: { uint16_t a = rd16(PC); PC += 2; A = rd(a); set_nz(A); break; }
    case 0xBD: { uint16_t a = rd16(PC); PC += 2; A = rd((uint16_t)(a + X)); set_nz(A); break; }
    case 0xB9: { uint16_t a = rd16(PC); PC += 2; A = rd((uint16_t)(a + Y)); set_nz(A); break; }
    case 0xB1: { uint8_t zp = rd(PC++); uint16_t a = rd16(zp); A = rd((uint16_t)(a + Y)); set_nz(A); break; }

    case 0xA2: X = rd(PC++); set_nz(X); break;
    case 0xA6: X = rd(rd(PC++)); set_nz(X); break;
    case 0xA0: Y = rd(PC++); set_nz(Y); break;
    case 0xA4: Y = rd(rd(PC++)); set_nz(Y); break;

    case 0x85: wr(rd(PC++), A); break;
    case 0x95: wr((uint8_t)(rd(PC++) + X), A); break;
    case 0x8D: { uint16_t a = rd16(PC); PC += 2; wr(a, A); break; }
    case 0x9D: { uint16_t a = rd16(PC); PC += 2; wr((uint16_t)(a + X), A); break; }
    case 0x99: { uint16_t a = rd16(PC); PC += 2; wr((uint16_t)(a + Y), A); break; }
    case 0x91: { uint8_t zp = rd(PC++); uint16_t a = rd16(zp); wr((uint16_t)(a + Y), A); break; }
    case 0x86: wr(rd(PC++), X); break;
    case 0x84: wr(rd(PC++), Y); break;

    case 0xAA: X = A; set_nz(X); break;
    case 0x8A: A = X; set_nz(A); break;
    case 0xA8: Y = A; set_nz(Y); break;
    case 0x98: A = Y; set_nz(A); break;
    case 0x48: push(A); break;
    case 0x68: A = pop(); set_nz(A); break;

    case 0x69: do_adc(rd(PC++)); break;
    case 0x65: do_adc(rd(rd(PC++))); break;
    case 0xE9: do_sbc(rd(PC++)); break;
    case 0xE5: do_sbc(rd(rd(PC++))); break;

    case 0x29: A &= rd(PC++); set_nz(A); break;
    case 0x25: A &= rd(rd(PC++)); set_nz(A); break;
    case 0x09: A |= rd(PC++); set_nz(A); break;
    case 0x05: A |= rd(rd(PC++)); set_nz(A); break;
    case 0x49: A ^= rd(PC++); set_nz(A); break;
    case 0x45: A ^= rd(rd(PC++)); set_nz(A); break;

    case 0xC9: do_cmp(A, rd(PC++)); break;
    case 0xC5: do_cmp(A, rd(rd(PC++))); break;
    case 0xE0: do_cmp(X, rd(PC++)); break;
    case 0xC0: do_cmp(Y, rd(PC++)); break;

    case 0xE6: { uint8_t z = rd(PC++); uint8_t v = (uint8_t)(rd(z) + 1u); wr(z, v); set_nz(v); break; }
    case 0xC6: { uint8_t z = rd(PC++); uint8_t v = (uint8_t)(rd(z) - 1u); wr(z, v); set_nz(v); break; }
    case 0xE8: X++; set_nz(X); break;
    case 0xCA: X--; set_nz(X); break;
    case 0xC8: Y++; set_nz(Y); break;
    case 0x88: Y--; set_nz(Y); break;

    case 0x0A: if (A & 0x80u) P |= FLAG_C; else P &= (uint8_t)~FLAG_C; A <<= 1; set_nz(A); break;
    case 0x06: { uint8_t z = rd(PC++); uint8_t v = rd(z); if (v & 0x80u) P |= FLAG_C; else P &= (uint8_t)~FLAG_C; v <<= 1; wr(z, v); set_nz(v); break; }
    case 0x4A: if (A & 0x01u) P |= FLAG_C; else P &= (uint8_t)~FLAG_C; A >>= 1; set_nz(A); break;
    case 0x46: { uint8_t z = rd(PC++); uint8_t v = rd(z); if (v & 0x01u) P |= FLAG_C; else P &= (uint8_t)~FLAG_C; v >>= 1; wr(z, v); set_nz(v); break; }
    case 0x2A: { uint8_t c = (P & FLAG_C) ? 1u : 0u; if (A & 0x80u) P |= FLAG_C; else P &= (uint8_t)~FLAG_C; A = (uint8_t)((A << 1) | c); set_nz(A); break; }
    case 0x26: { uint8_t z = rd(PC++); uint8_t v = rd(z); uint8_t c = (P & FLAG_C) ? 1u : 0u; if (v & 0x80u) P |= FLAG_C; else P &= (uint8_t)~FLAG_C; v = (uint8_t)((v << 1) | c); wr(z, v); set_nz(v); break; }
    case 0x6A: { uint8_t c = (P & FLAG_C) ? 0x80u : 0u; if (A & 0x01u) P |= FLAG_C; else P &= (uint8_t)~FLAG_C; A = (uint8_t)((A >> 1) | c); set_nz(A); break; }
    case 0x66: { uint8_t z = rd(PC++); uint8_t v = rd(z); uint8_t c = (P & FLAG_C) ? 0x80u : 0u; if (v & 0x01u) P |= FLAG_C; else P &= (uint8_t)~FLAG_C; v = (uint8_t)((v >> 1) | c); wr(z, v); set_nz(v); break; }

    case 0x90: { int8_t r = (int8_t)rd(PC++); if (!(P & FLAG_C)) PC = (uint16_t)(PC + r); break; }
    case 0xB0: { int8_t r = (int8_t)rd(PC++); if (P & FLAG_C) PC = (uint16_t)(PC + r); break; }
    case 0xF0: { int8_t r = (int8_t)rd(PC++); if (P & FLAG_Z) PC = (uint16_t)(PC + r); break; }
    case 0xD0: { int8_t r = (int8_t)rd(PC++); if (!(P & FLAG_Z)) PC = (uint16_t)(PC + r); break; }
    case 0x30: { int8_t r = (int8_t)rd(PC++); if (P & FLAG_N) PC = (uint16_t)(PC + r); break; }
    case 0x10: { int8_t r = (int8_t)rd(PC++); if (!(P & FLAG_N)) PC = (uint16_t)(PC + r); break; }

    case 0x4C: PC = rd16(PC); break;
    case 0x20: {
        uint16_t target = rd16(PC);
        PC += 2;
        if (target == 0xFFD2u) { putchar(A); break; }
        if (target == 0xFDEDu || target == 0xFFEFu) {
            uint8_t ch = A & 0x7Fu;
            putchar(ch == '\r' ? '\n' : ch);
            break;
        }
        uint16_t ret = (uint16_t)(PC - 1u);
        push((uint8_t)(ret >> 8));
        push((uint8_t)(ret & 0xffu));
        PC = target;
        break;
    }
    case 0x60: {
        if (S == 0xFFu) return 0;
        uint8_t lo = pop();
        uint8_t hi = pop();
        PC = (uint16_t)(((uint16_t)hi << 8) | lo) + 1u;
        break;
    }
    case 0x9A: S = X; break;             /* TXS */
    case 0xBA: X = S; set_nz(X); break;   /* TSX */
    case 0x40: {                         /* RTI */
        P = pop();
        uint8_t lo = pop();
        uint8_t hi = pop();
        PC = (uint16_t)(((uint16_t)hi << 8) | lo);
        break;
    }
    default:
        fprintf(stderr, "m6502_run: unsupported opcode 0x%02X at $%04X\n", op, (uint16_t)(PC - 1u));
        return -1;
    }
    return 1;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <file.bin|.prg|.a2|.a1|.xex> [--max-steps N] [--dump-mem=ADDR,LEN,PATH]\n", argv[0]);
        return 2;
    }
    const char *path = argv[1];
    const char *vram_path = NULL;
    const char *memdump = NULL;
    const char *ppu_path = NULL;
    uint64_t max_steps = 50000000ULL;
    int is_bbc = 0;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--max-steps") == 0 && i + 1 < argc)
            max_steps = strtoull(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--dump-vram") == 0 && i + 1 < argc)
            vram_path = argv[++i];
        else if (strncmp(argv[i], "--dump-ppu=", 11) == 0)
            ppu_path = argv[i] + 11;
        else if (strncmp(argv[i], "--dump-mem=", 11) == 0)
            memdump = argv[i] + 11;
        else if (strcmp(argv[i], "--bbc") == 0)
            is_bbc = 1;
    }

    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return 1; }
    memset(mem, 0, sizeof(mem));

    uint16_t load_addr = 0x0800u;
    uint16_t start_pc = 0x0800u;
    size_t sl = strlen(path);
    int is_xex = 0;
    size_t n = 0;
    if (is_bbc) {
        load_addr = 0x1900u;
        start_pc = 0x1900u;
    } else if (sl >= 4 && strcmp(path + sl - 4, ".prg") == 0) {
        uint8_t hdr[2];
        if (fread(hdr, 1, 2, f) == 2) load_addr = (uint16_t)(hdr[0] | (hdr[1] << 8));
        start_pc = 0x080Du;
    } else if (sl >= 3 && strcmp(path + sl - 3, ".a1") == 0) {
        load_addr = 0x0300u;
        start_pc = 0x0300u;
    } else if (sl >= 4 && strcmp(path + sl - 4, ".xex") == 0) {
        /* Atari DOS executable: $FF $FF then (start,end,data) segments; a
         * $02E0 segment carries the run address. */
        uint8_t hdr[2];
        is_xex = 1;
        if (fread(hdr, 1, 2, f) == 2 && hdr[0] == 0xFFu && hdr[1] == 0xFFu) {
            for (;;) {
                uint8_t se[4];
                if (fread(se, 1, 4, f) != 4) break;
                uint16_t s = (uint16_t)(se[0] | (se[1] << 8));
                uint16_t e = (uint16_t)(se[2] | (se[3] << 8));
                uint32_t len = (uint32_t)(e - s) + 1u;
                if (fread(mem + s, 1, len, f) != len) break;
            }
            start_pc = (uint16_t)(mem[0x02E0] | (mem[0x02E1] << 8));
            if (start_pc == 0) start_pc = 0x2000u;
        }
        n = 1; /* already loaded */
    } else if (sl >= 4 && strcmp(path + sl - 4, ".nes") == 0) {
        /* iNES cartridge: 32K PRG at $8000, CHR into the PPU pattern tables. */
        uint8_t hdr[16];
        is_nes = 1;
        n = 0;
        if (fread(hdr, 1, 16, f) == 16 && hdr[0] == 'N' && hdr[1] == 'E' &&
            hdr[2] == 'S' && hdr[3] == 0x1A) {
            uint32_t prg = (uint32_t)hdr[4] * 16384u;
            uint32_t chr = (uint32_t)hdr[5] * 8192u;
            if (prg > 32768u) prg = 32768u;
            if (fread(mem + 0x8000, 1, prg, f) == prg) n = 1;
            if (chr > sizeof(ppu_vram)) chr = sizeof(ppu_vram);
            if (chr && fread(ppu_vram, 1, chr, f) != chr) n = 0;
            start_pc = (uint16_t)(mem[0xFFFC] | (mem[0xFFFD] << 8));
            if (start_pc == 0) start_pc = 0x8000u;
        }
    }

    if (!is_xex && !is_nes) n = fread(mem + load_addr, 1, sizeof(mem) - load_addr, f);
    fclose(f);
    if (n == 0) { fprintf(stderr, "Empty input\n"); return 1; }

    A = X = Y = 0;
    S = 0xFFu;
    P = FLAG_U;
    PC = start_pc;

    for (uint64_t s = 0; s < max_steps; s++) {
        if (is_bbc && PC == 0xFFEEu) {
            /* MOS OSWRCH: the test only needs the call to return. */
            uint16_t lo = pop();
            uint16_t hi = pop();
            PC = (uint16_t)((lo | (hi << 8)) + 1u);
            continue;
        }
        if (is_xex && PC == 0xE456u) {
            /* Atari CIOV: the test only needs the call to return. */
            uint16_t lo = pop();
            uint16_t hi = pop();
            PC = (uint16_t)((lo | (hi << 8)) + 1u);
            continue;
        }
        if (mem[PC] == 0x4Cu && rd16((uint16_t)(PC + 1u)) == PC)
            break; /* JMP-to-self: the program is done (or spinning forever) */
        int r = step();
        if (r == 0) break;
        if (r < 0) return 1;
    }

    if (vram_path) {
        FILE *vf = fopen(vram_path, "wb");
        if (vf) {
            if (is_bbc) fwrite(mem + 0x5800u, 1, 0x2800u, vf);
            else fwrite(mem + 0x2000u, 1, 8192u, vf);
            fclose(vf);
        }
    }

    if (ppu_path) {
        FILE *pf = fopen(ppu_path, "wb");
        if (pf) {
            fwrite(ppu_vram, 1, sizeof(ppu_vram), pf);
            fclose(pf);
        }
    }

    if (memdump) {
        unsigned addr = 0, len = 0;
        char dpath[512];
        if (sscanf(memdump, "%i,%i,%511s", &addr, &len, dpath) == 3) {
            addr &= 0xFFFFu;
            if (len > 0x10000u - addr) len = 0x10000u - addr;
            FILE *df = fopen(dpath, "wb");
            if (df) {
                fwrite(mem + addr, 1, len, df);
                fclose(df);
            }
        }
    }

    int16_t acc = (int16_t)((uint16_t)mem[0x02] | ((uint16_t)mem[0x03] << 8));
    fprintf(stderr, "ACC=%d\n", (int)acc);
    return 0;
}
