/* Minimal Z80 + CP/M BDOS test runner for CFabric Z80 .COM binaries.
 * Loads <file.com> at 0x0100, executes until RET to CP/M, BDOS C=0 or HALT,
 * and prints "HL=<val>\n" to stdout.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t mem[65536];
static uint8_t A, F, B, C, D, E, H, L;
static uint16_t IX, SP, PC;

#define FLAG_C 0x01u
#define FLAG_Z 0x40u
#define HL() ((uint16_t)((H << 8) | L))
#define DE() ((uint16_t)((D << 8) | E))
#define BC() ((uint16_t)((B << 8) | C))
#define SET_HL(v) do { uint16_t _v = (v); H = _v >> 8; L = _v & 0xff; } while (0)
#define SET_DE(v) do { uint16_t _v = (v); D = _v >> 8; E = _v & 0xff; } while (0)
#define SET_BC(v) do { uint16_t _v = (v); B = _v >> 8; C = _v & 0xff; } while (0)

static uint8_t r8(uint8_t idx) {
    switch (idx & 7u) {
    case 0: return B; case 1: return C; case 2: return D; case 3: return E;
    case 4: return H; case 5: return L; case 6: return mem[HL()]; case 7: return A;
    }
    return 0;
}

static void w8(uint8_t idx, uint8_t v) {
    switch (idx & 7u) {
    case 0: B = v; break; case 1: C = v; break; case 2: D = v; break; case 3: E = v; break;
    case 4: H = v; break; case 5: L = v; break; case 6: mem[HL()] = v; break; case 7: A = v; break;
    }
}

static uint16_t rd16(uint16_t a) { return (uint16_t)(mem[a] | (mem[(uint16_t)(a + 1)] << 8)); }
static void wr16(uint16_t a, uint16_t v) { mem[a] = v & 0xff; mem[(uint16_t)(a + 1)] = v >> 8; }
static void push16(uint16_t v) { SP -= 2; wr16(SP, v); }
static uint16_t pop16(void) { uint16_t v = rd16(SP); SP += 2; return v; }

static void set_sz(uint8_t v) {
    F = (F & ~(FLAG_Z | 0x80u)) | (v == 0 ? FLAG_Z : 0) | (v & 0x80u);
}

static int cc_ok(uint8_t cc) {
    switch (cc & 7u) {
    case 0: return !(F & FLAG_Z);
    case 1: return !!(F & FLAG_Z);
    case 2: return !(F & FLAG_C);
    case 3: return !!(F & FLAG_C);
    }
    return 0;
}

static uint8_t vram[0x20000], vdp_regs[64], vdp_latch, vdp_flip;
static uint32_t vdp_addr;
static int vdp_msx2;
static uint8_t vdp_pal[16][2], vdp_pal_phase;
static uint8_t cpc_pen, cpc_inks[17], cpc_mode;

static void vdp_out(uint16_t port, uint8_t val) {
    /* Amstrad CPC Gate Array: selected when A15=0 and A14=1 (&7Fxx). */
    if ((port & 0xC000u) == 0x4000u) {
        if ((val & 0xC0u) == 0x00u) cpc_pen = (val & 0x10u) ? 16u : (val & 0x0Fu);
        else if ((val & 0xC0u) == 0x40u) cpc_inks[cpc_pen] = val & 0x1Fu;
        else if ((val & 0xC0u) == 0x80u) cpc_mode = val;
        return;
    }
    if (port == 0x99) {
        if (!vdp_flip) { vdp_latch = val; vdp_flip = 1; }
        else {
            vdp_flip = 0;
            if (val & 0x80) {
                uint8_t reg = val & 0x3F;
                vdp_regs[reg] = vdp_latch;
                if (reg == 16) vdp_pal_phase = 0;
            } else {
                vdp_addr = vdp_latch | ((uint32_t)(val & 0x3F) << 8);
                if (vdp_msx2) vdp_addr |= (uint32_t)(vdp_regs[14] & 7) << 14;
            }
        }
    } else if (port == 0x98) {
        uint32_t mask = vdp_msx2 ? 0x1FFFFu : 0x3FFFu;
        vram[vdp_addr & mask] = val;
        vdp_addr = (vdp_addr + 1) & mask;
    } else if (vdp_msx2 && port == 0x9A) {
        uint8_t pen = vdp_regs[16] & 15;
        vdp_pal[pen][vdp_pal_phase] = val;
        vdp_pal_phase ^= 1;
        if (!vdp_pal_phase) vdp_regs[16] = (vdp_regs[16] + 1) & 15;
    } else if (vdp_msx2 && port == 0x9B) {
        uint8_t reg = vdp_regs[17] & 0x3F;
        vdp_regs[reg] = val;
        if (reg == 16) vdp_pal_phase = 0;
    }
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    int is_sna = (argc >= 3 && strcmp(argv[1], "--sna") == 0);
    int is_msx = (argc >= 3 && strcmp(argv[1], "--msx") == 0);
    int is_msx2 = (argc >= 3 && strcmp(argv[1], "--msx2") == 0);
    int is_cpc = (argc >= 3 && strcmp(argv[1], "--cpc") == 0);
    int is_cpc_sna = (argc >= 3 && strcmp(argv[1], "--cpc-sna") == 0);
    const char *path = (is_sna || is_msx || is_msx2 || is_cpc || is_cpc_sna) ? argv[2] : argv[1];
    vdp_msx2 = is_msx2;
    FILE *f = fopen(path, "rb");
    if (!f) return 2;
    if (is_sna) {
        uint8_t hdr[27];
        if (fread(hdr, 1, 27, f) != 27) { fclose(f); return 2; }
        size_t n = fread(mem + 0x4000, 1, 49152, f);
        fclose(f);
        if (n != 49152) return 2;
        SP = (uint16_t)(hdr[23] | (hdr[24] << 8));
        PC = pop16();
    } else if (is_msx || is_msx2) {
        size_t n = fread(mem + 0x4000, 1, 16384, f);
        fclose(f);
        if (n == 0) return 2;
        PC = rd16(0x4002);
        SP = 0xF380;
    } else if (is_cpc) {
        size_t n = fread(mem + 0x4000, 1, 65536 - 0x4000, f);
        fclose(f);
        if (n == 0) return 2;
        PC = 0x4000;
        SP = 0xBFFF;
    } else if (is_cpc_sna) {
        uint8_t hdr[0x100];
        if (fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr) ||
            fread(mem, 1, 65536, f) != 65536) { fclose(f); return 2; }
        fclose(f);
        PC = (uint16_t)(hdr[0x23] | (hdr[0x24] << 8));
        SP = (uint16_t)(hdr[0x21] | (hdr[0x22] << 8));
    } else {
        size_t n = fread(mem + 0x0100, 1, 65536 - 0x0100, f);
        fclose(f);
        if (n == 0) return 2;
        PC = 0x0100;
        SP = 0xFFFE;
    }
    for (int steps = 0; steps < 500000000; steps++) {
        if (PC == 0 && !is_sna && !is_msx && !is_msx2 && !is_cpc && !is_cpc_sna) break; /* RET to CP/M */
        if (PC == 0x0005) {
            if (C == 0) break;
            if (C == 2) putchar(E);
            if (C == 9) {
                unsigned i = DE();
                while (i < sizeof(mem) && mem[i] != '$') putchar(mem[i++]);
                if (i == sizeof(mem)) return 2;
            }
            PC = pop16();
            continue;
        }
        uint8_t op = mem[PC++];
        if (op == 0x00) continue; /* NOP */
        if (op == 0x76) break;    /* HALT */
        if (op == 0xEB) { uint16_t t = HL(); SET_HL(DE()); SET_DE(t); continue; }
        if (op == 0xF9) { SP = HL(); continue; }
        if ((op & 0xC0) == 0x40) { w8(op >> 3, r8(op)); continue; }
        if ((op & 0xC7) == 0x06) { w8(op >> 3, mem[PC++]); continue; }
        if ((op & 0xC7) == 0x04) { uint8_t v = r8(op >> 3) + 1; w8(op >> 3, v); set_sz(v); continue; }
        if ((op & 0xC7) == 0x05) { uint8_t v = r8(op >> 3) - 1; w8(op >> 3, v); set_sz(v); continue; }
        if ((op & 0xCF) == 0x01) {
            uint16_t nn = rd16(PC); PC += 2;
            uint8_t rp = (op >> 4) & 3;
            if (rp == 0) SET_BC(nn); else if (rp == 1) SET_DE(nn);
            else if (rp == 2) SET_HL(nn); else SP = nn;
            continue;
        }
        if ((op & 0xCF) == 0x09) {
            uint8_t rp = (op >> 4) & 3;
            uint32_t rhs = (rp == 0) ? BC() : (rp == 1) ? DE() : (rp == 2) ? HL() : SP;
            uint32_t sum = HL() + rhs;
            F = (F & ~FLAG_C) | ((sum >> 16) & FLAG_C);
            SET_HL((uint16_t)sum);
            continue;
        }
        if (op == 0x0B) { SET_BC(BC() - 1); continue; }
        if ((op & 0xCF) == 0x03) {
            uint8_t rp = (op >> 4) & 3;
            if (rp == 0) SET_BC(BC() + 1); else if (rp == 1) SET_DE(DE() + 1);
            else if (rp == 2) SET_HL(HL() + 1); else SP++;
            continue;
        }
        if ((op & 0xCF) == 0xC5) {
            uint8_t qq = (op >> 4) & 3;
            push16(qq == 0 ? BC() : qq == 1 ? DE() : qq == 2 ? HL() : (uint16_t)((A << 8) | F));
            continue;
        }
        if ((op & 0xCF) == 0xC1) {
            uint8_t qq = (op >> 4) & 3;
            uint16_t v = pop16();
            if (qq == 0) SET_BC(v); else if (qq == 1) SET_DE(v);
            else if (qq == 2) SET_HL(v); else { A = v >> 8; F = v & 0xff; }
            continue;
        }
        if (op == 0xA0 || op == 0xA1 || op == 0xA2 || op == 0xA3 || op == 0xA4 || op == 0xA5 || op == 0xA7) { A &= r8(op); set_sz(A); F &= ~FLAG_C; continue; }
        if (op == 0xE6) { A &= mem[PC++]; set_sz(A); F &= ~FLAG_C; continue; }
        if ((op & 0xF8) == 0xB0) { A |= r8(op); set_sz(A); F &= ~FLAG_C; continue; }
        if ((op & 0xF8) == 0xA8) { A ^= r8(op); set_sz(A); F &= ~FLAG_C; continue; }
        if (op == 0xEE) { A ^= mem[PC++]; set_sz(A); F &= ~FLAG_C; continue; }
        if (op == 0x18) { int8_t d = (int8_t)mem[PC++]; PC += d; continue; }
        if ((op & 0xE7) == 0x20) { int8_t d = (int8_t)mem[PC++]; if (cc_ok((op >> 3) & 3)) PC += d; continue; }
        if (op == 0xC3) { PC = rd16(PC); continue; }
        if ((op & 0xC7) == 0xC2) { uint16_t a = rd16(PC); PC += 2; if (cc_ok(op >> 3)) PC = a; continue; }
        if (op == 0xCD) { uint16_t a = rd16(PC); PC += 2; push16(PC); PC = a; continue; }
        if (op == 0xC9) { PC = pop16(); continue; }
        if (op == 0xCB) {
            uint8_t cb = mem[PC++];
            uint8_t r = cb & 7u, v = r8(r);
            uint8_t c = 0;
            if ((cb & 0xF8) == 0x20) { c = v >> 7; v <<= 1; }
            else if ((cb & 0xF8) == 0x10) { c = v >> 7; v = (v << 1) | (F & FLAG_C); }
            else if ((cb & 0xF8) == 0x18) { c = v & 1; v = (v >> 1) | ((F & FLAG_C) << 7); }
            else if ((cb & 0xF8) == 0x28) { c = v & 1; v = (uint8_t)((int8_t)v >> 1); }
            else if ((cb & 0xF8) == 0x38) { c = v & 1; v >>= 1; }
            w8(r, v); set_sz(v); F = (F & ~FLAG_C) | c;
            continue;
        }
        if (op == 0xF3) continue; /* DI */
        if (op == 0xED) {
            uint8_t ed = mem[PC++];
            if (ed == 0x79) { vdp_out(BC(), A); continue; }
            if ((ed & 0xCF) == 0x42 || (ed & 0xCF) == 0x4A) {
                uint8_t rp = (ed >> 4) & 3;
                uint32_t rhs = (rp == 0) ? BC() : (rp == 1) ? DE() : (rp == 2) ? HL() : SP;
                uint32_t c = F & FLAG_C;
                uint32_t res = ((ed & 0xCF) == 0x42) ? (HL() - rhs - c) : (HL() + rhs + c);
                F = (F & ~(FLAG_C | FLAG_Z)) | ((res >> 16) & FLAG_C) | (((uint16_t)res == 0) ? FLAG_Z : 0);
                SET_HL((uint16_t)res);
                continue;
            }
        }
        if (op == 0xDD) {
            uint8_t dd = mem[PC++];
            if (dd == 0x21) { IX = rd16(PC); PC += 2; continue; }
            if (dd == 0x39) { IX += SP; continue; }
            if (dd == 0xE5) { push16(IX); continue; }
            if (dd == 0xE1) { IX = pop16(); continue; }
            if (dd == 0xF9) { SP = IX; continue; }
            if ((dd & 0xC7) == 0x46) { int8_t d = (int8_t)mem[PC++]; w8(dd >> 3, mem[(uint16_t)(IX + d)]); continue; }
            if ((dd & 0xF8) == 0x70) { int8_t d = (int8_t)mem[PC++]; mem[(uint16_t)(IX + d)] = r8(dd); continue; }
        }
        fprintf(stderr, "z80_bdos_run: unknown opcode 0x%02X at PC=0x%04X\n", op, PC - 1);
        return 1;
    }
    if (is_sna && argc >= 4) {
        FILE *vf = fopen(argv[3], "wb");
        if (vf) { fwrite(mem + 0x4000, 1, 6912, vf); fclose(vf); }
    }
    if ((is_msx || is_msx2) && argc >= 4) {
        FILE *vf = fopen(argv[3], "wb");
        if (vf) { fwrite(vram, 1, is_msx2 ? 0x20000 : 16384, vf); fclose(vf); }
    }
    if (is_msx2) {
        printf("PAL=");
        for (int i = 0; i < 16; i++) printf("%02X%02X", vdp_pal[i][0], vdp_pal[i][1]);
        printf("\n");
    }
    if ((is_cpc || is_cpc_sna) && argc >= 4) {
        FILE *vf = fopen(argv[3], "wb");
        if (vf) { fwrite(mem + 0xC000, 1, 0x4000, vf); fclose(vf); }
    }
    if (is_cpc || is_cpc_sna) {
        printf("GA=%02X INKS=%u,%u,%u,%u,%u\n", cpc_mode,
               cpc_inks[0], cpc_inks[1], cpc_inks[2], cpc_inks[3], cpc_inks[16]);
    }
    printf("HL=%u\n", (unsigned)HL());
    return 0;
}
