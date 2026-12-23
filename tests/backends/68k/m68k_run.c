/* ============================================================================
 * Minimal Motorola 68000 CPU Runner for CFabric Compiler Tests
 * Loads raw binary at 0x00001000, runs until STOP #0x2700, prints D0 & stdout.
 * Console output port: byte write to 0x00FF0000.
 *
 * A Sega Genesis cartridge ROM (detected by its "SEGA" header) is loaded at
 * address 0 instead, starts from its vector table, and gets a tiny VDP model
 * on ports 0xC00000/0xC00004.  An optional third argument dumps the VDP state
 * (64K VRAM + 128B CRAM + 32 register bytes) for the Python tests to render.
 * ============================================================================ */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RAM_SIZE (16u * 1024u * 1024u)
static uint8_t s_ram[RAM_SIZE];

static uint32_t D[8];
static uint32_t A[8];
static uint32_t PC = 0x00001000u;
static bool     fl_Z, fl_N, fl_C, fl_V, fl_X;

/* ---- minimal Sega Genesis VDP (ports 0xC00000 data / 0xC00004 control) ---- */
static bool     g_genesis;
static uint16_t g_vram[0x8000];
static uint16_t g_cram[64];
static uint8_t  g_vdpreg[32];
static uint32_t g_vdp_addr;
static uint32_t g_vdp_cmd;
static int      g_vdp_pending;
static int      g_vdp_code;

static void vdp_ctrl(uint16_t w) {
    if ((w & 0xC000u) == 0x8000u) {           /* register write */
        g_vdpreg[(w >> 8) & 0x1Fu] = (uint8_t)(w & 0xFFu);
        return;
    }
    if (!g_vdp_pending) { g_vdp_pending = 1; g_vdp_cmd = w; return; }
    g_vdp_pending = 0;
    g_vdp_code = (int)((g_vdp_cmd >> 14) & 3u);
    g_vdp_addr = ((w & 3u) << 14) | (g_vdp_cmd & 0x3FFFu);
}

static void vdp_data(uint16_t v) {
    if (g_vdp_code == 3) g_cram[(g_vdp_addr & 0x7Fu) >> 1] = v;
    else if (g_vdp_code == 1) g_vram[(g_vdp_addr & 0xFFFFu) >> 1] = v;
    g_vdp_addr += g_vdpreg[0x0F] ? g_vdpreg[0x0F] : 2u;
}

static void dump_vdp(const char *path) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    for (int i = 0; i < 0x8000; i++) { fputc(g_vram[i] >> 8, f); fputc(g_vram[i] & 0xFF, f); }
    for (int i = 0; i < 64; i++) { fputc(g_cram[i] >> 8, f); fputc(g_cram[i] & 0xFF, f); }
    fwrite(g_vdpreg, 1, sizeof(g_vdpreg), f);
    fclose(f);
}

static inline uint8_t rd8(uint32_t addr) {
    return (addr < RAM_SIZE) ? s_ram[addr] : 0u;
}
static inline uint16_t rd16(uint32_t addr) {
    if (addr + 1u >= RAM_SIZE) return 0u;
    return ((uint16_t)s_ram[addr] << 8) | s_ram[addr + 1u];
}
static inline uint32_t rd32(uint32_t addr) {
    if (addr + 3u >= RAM_SIZE) return 0u;
    return ((uint32_t)s_ram[addr] << 24) | ((uint32_t)s_ram[addr + 1u] << 16) |
           ((uint32_t)s_ram[addr + 2u] << 8) | s_ram[addr + 3u];
}
static inline void wr8(uint32_t addr, uint8_t v) {
    if (!g_genesis && addr == 0x00FF0000u) { putchar(v); return; }
    if (addr < RAM_SIZE) s_ram[addr] = v;
}
static inline void wr16(uint32_t addr, uint16_t v) {
    if (g_genesis && addr == 0xC00004u) { vdp_ctrl(v); return; }
    if (g_genesis && addr == 0xC00000u) { vdp_data(v); return; }
    if (addr + 1u < RAM_SIZE) {
        s_ram[addr]     = (uint8_t)((v >> 8) & 0xFFu);
        s_ram[addr + 1] = (uint8_t)(v & 0xFFu);
    }
}
static inline void wr32(uint32_t addr, uint32_t v) {
    if (addr + 3u < RAM_SIZE) {
        s_ram[addr]     = (uint8_t)((v >> 24) & 0xFFu);
        s_ram[addr + 1] = (uint8_t)((v >> 16) & 0xFFu);
        s_ram[addr + 2] = (uint8_t)((v >> 8) & 0xFFu);
        s_ram[addr + 3] = (uint8_t)(v & 0xFFu);
    }
}

static inline uint16_t fetch16(void) { uint16_t v = rd16(PC); PC += 2u; return v; }
static inline uint32_t fetch32(void) { uint32_t v = rd32(PC); PC += 4u; return v; }

static bool eval_cc(uint8_t cc) {
    switch (cc & 15u) {
        case 0x0: return true;
        case 0x1: return false;
        case 0x2: return !fl_C && !fl_Z;
        case 0x3: return fl_C || fl_Z;
        case 0x4: return !fl_C;
        case 0x5: return fl_C;
        case 0x6: return !fl_Z;
        case 0x7: return fl_Z;
        case 0x8: return !fl_V;
        case 0x9: return fl_V;
        case 0xA: return !fl_N;
        case 0xB: return fl_N;
        case 0xC: return fl_N == fl_V;
        case 0xD: return fl_N != fl_V;
        case 0xE: return !fl_Z && (fl_N == fl_V);
        case 0xF: return fl_Z || (fl_N != fl_V);
    }
    return false;
}

static void set_nz32(uint32_t v) { fl_N = (v >> 31) != 0; fl_Z = (v == 0); }

static uint32_t add32(uint32_t a, uint32_t b) {
    uint64_t r = (uint64_t)a + (uint64_t)b;
    uint32_t res = (uint32_t)r;
    fl_C = fl_X = (r >> 32) != 0;
    fl_V = (((a ^ res) & (b ^ res)) >> 31) != 0;
    set_nz32(res);
    return res;
}

static uint32_t sub32(uint32_t a, uint32_t b) {
    uint64_t r = (uint64_t)a - (uint64_t)b;
    uint32_t res = (uint32_t)r;
    fl_C = fl_X = (a < b);
    fl_V = (((a ^ b) & (a ^ res)) >> 31) != 0;
    set_nz32(res);
    return res;
}

static uint32_t read_ea(uint8_t mode, uint8_t reg, uint8_t sz) {
    uint32_t addr = 0;
    if (mode == 0) return D[reg];
    if (mode == 1) return A[reg];
    if (mode == 2) addr = A[reg];
    else if (mode == 3) { addr = A[reg]; A[reg] += (sz == 1 && reg == 7) ? 2u : sz; }
    else if (mode == 4) { A[reg] -= (sz == 1 && reg == 7) ? 2u : sz; addr = A[reg]; }
    else if (mode == 5) { int16_t d = (int16_t)fetch16(); addr = A[reg] + (uint32_t)(int32_t)d; }
    else if (mode == 7 && reg == 4) {
        if (sz == 4) return fetch32();
        return fetch16();
    } else if (mode == 7 && reg == 1) {
        addr = fetch32();
    } else if (mode == 7 && reg == 2) {
        uint32_t base = PC;
        int16_t d = (int16_t)fetch16();
        addr = base + (uint32_t)(int32_t)d;
    }
    if (sz == 1) return rd8(addr);
    if (sz == 2) return rd16(addr);
    return rd32(addr);
}

static void write_ea(uint8_t mode, uint8_t reg, uint8_t sz, uint32_t val) {
    uint32_t addr = 0;
    if (mode == 0) {
        if (sz == 1) D[reg] = (D[reg] & ~0xFFu) | (val & 0xFFu);
        else if (sz == 2) D[reg] = (D[reg] & ~0xFFFFu) | (val & 0xFFFFu);
        else D[reg] = val;
        return;
    }
    if (mode == 1) { A[reg] = val; return; }
    if (mode == 2) addr = A[reg];
    else if (mode == 3) { addr = A[reg]; A[reg] += (sz == 1 && reg == 7) ? 2u : sz; }
    else if (mode == 4) { A[reg] -= (sz == 1 && reg == 7) ? 2u : sz; addr = A[reg]; }
    else if (mode == 5) { int16_t d = (int16_t)fetch16(); addr = A[reg] + (uint32_t)(int32_t)d; }
    else if (mode == 7 && reg == 1) addr = fetch32();
    if (sz == 1) wr8(addr, (uint8_t)val);
    else if (sz == 2) wr16(addr, (uint16_t)val);
    else wr32(addr, val);
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: m68k_run <bin> [vdp-dump]\n"); return 2; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 2; }
    size_t n = fread(s_ram, 1, RAM_SIZE, f);
    fclose(f);

    if (n >= 0x104u && memcmp(s_ram + 0x100u, "SEGA", 4) == 0) {
        /* Sega Genesis cartridge: reset vector table at address 0. */
        g_genesis = true;
        A[7] = rd32(0u);
        PC = rd32(4u);
    } else {
        memmove(s_ram + 0x1000u, s_ram, n);
        memset(s_ram, 0, 0x1000u);
    }

    uint64_t step_limit = g_genesis ? 2000000000ULL : 50000000ULL;
    uint32_t prev_pc = 0xFFFFFFFFu;
    for (uint64_t step = 0; step < step_limit; step++) {
        if (PC == prev_pc) break;   /* branch to self: the program has finished */
        prev_pc = PC;
        uint16_t op = fetch16();

        if (op == 0x4E71u) continue; /* NOP */
        if (op == 0x4E72u) { (void)fetch16(); break; } /* STOP */
        if (op == 0x4E75u) { PC = rd32(A[7]); A[7] += 4u; continue; } /* RTS */
        if ((op & 0xFFF8u) == 0x4E50u) { /* LINK An, #d16 */
            uint8_t r = op & 7u;
            int16_t d = (int16_t)fetch16();
            A[7] -= 4u; wr32(A[7], A[r]); A[r] = A[7];
            A[7] += (uint32_t)(int32_t)d;
            continue;
        }
        if ((op & 0xFFF8u) == 0x4E58u) { /* UNLK An */
            uint8_t r = op & 7u;
            A[7] = A[r]; A[r] = rd32(A[7]); A[7] += 4u;
            continue;
        }
        if ((op & 0xFFF8u) == 0x4E90u) { /* JSR (An) */
            A[7] -= 4u; wr32(A[7], PC); PC = A[op & 7u]; continue;
        }
        if (op == 0x4EB9u) { uint32_t t = fetch32(); A[7] -= 4u; wr32(A[7], PC); PC = t; continue; }
        if ((op & 0xFFF8u) == 0x4ED0u) { PC = A[op & 7u]; continue; }
        if (op == 0x4EF9u) { PC = fetch32(); continue; }

        /* MOVE / MOVEA */
        uint8_t grp = (op >> 12) & 0xFu;
        if (grp == 1 || grp == 2 || grp == 3) {
            uint8_t sz = (grp == 1) ? 1 : (grp == 3 ? 2 : 4);
            uint8_t src_r = op & 7u, src_m = (op >> 3) & 7u;
            uint8_t dst_m = (op >> 6) & 7u, dst_r = (op >> 9) & 7u;
            uint32_t v = read_ea(src_m, src_r, sz);
            write_ea(dst_m, dst_r, sz, v);
            if (dst_m != 1) {
                uint32_t mask = (sz == 1) ? (uint32_t)(int32_t)(int8_t)v :
                                (sz == 2) ? (uint32_t)(int32_t)(int16_t)v : v;
                set_nz32(mask); fl_C = fl_V = false;
            }
            continue;
        }
        if (grp == 7) { /* MOVEQ */
            uint8_t dn = (op >> 9) & 7u;
            int32_t v = (int8_t)(op & 0xFFu);
            D[dn] = (uint32_t)v;
            set_nz32(D[dn]); fl_C = fl_V = false;
            continue;
        }
        if (grp == 6) { /* BRA / BSR / Bcc */
            uint8_t cc = (op >> 8) & 0xFu;
            int32_t disp = (int8_t)(op & 0xFFu);
            if (disp == 0) disp = (int16_t)fetch16();
            uint32_t base = PC;   /* displacement is relative to the end of the instruction */
            if (cc == 1) { A[7] -= 4u; wr32(A[7], PC); }
            if (cc == 1 || eval_cc(cc)) PC = base + (uint32_t)disp;
            continue;
        }
        if (grp == 5) {
            if ((op & 0x00F8u) == 0x00C0u) { /* Scc Dn */
                uint8_t cc = (op >> 8) & 0xFu, dn = op & 7u;
                D[dn] = (D[dn] & ~0xFFu) | (eval_cc(cc) ? 0xFFu : 0x00u);
                continue;
            }
            uint8_t imm = (op >> 9) & 7u; if (imm == 0) imm = 8;
            uint8_t mode = (op >> 3) & 7u, reg = op & 7u;
            bool is_sub = (op & 0x0100u) != 0;
            if (mode == 1) A[reg] = is_sub ? (A[reg] - imm) : (A[reg] + imm);
            else D[reg] = is_sub ? sub32(D[reg], imm) : add32(D[reg], imm);
            continue;
        }
        /* LEA */
        if ((op & 0xF1C0u) == 0x41C0u) {
            uint8_t dst_a = (op >> 9) & 7u, mode = (op >> 3) & 7u, reg = op & 7u;
            if (mode == 5) { int16_t d = (int16_t)fetch16(); A[dst_a] = A[reg] + (uint32_t)(int32_t)d; }
            else if (mode == 7 && reg == 2) { uint32_t base = PC; int16_t d = (int16_t)fetch16(); A[dst_a] = base + (uint32_t)(int32_t)d; }
            else if (mode == 7 && reg == 1) { A[dst_a] = fetch32(); }
            continue;
        }
        if ((op & 0xFFF8u) == 0x4880u) { uint8_t d = op & 7u; D[d] = (D[d] & ~0xFFFFu) | (uint16_t)(int16_t)(int8_t)D[d]; set_nz32((uint32_t)(int32_t)(int16_t)D[d]); fl_C = fl_V = false; continue; }
        if ((op & 0xFFF8u) == 0x48C0u) { uint8_t d = op & 7u; D[d] = (uint32_t)(int32_t)(int16_t)D[d]; set_nz32(D[d]); fl_C = fl_V = false; continue; }
        if ((op & 0xFFF8u) == 0x4840u) { uint8_t d = op & 7u; D[d] = (D[d] >> 16) | (D[d] << 16); set_nz32(D[d]); fl_C = fl_V = false; continue; }
        if ((op & 0xFFF8u) == 0x4480u) { uint8_t d = op & 7u; D[d] = sub32(0, D[d]); continue; }
        if ((op & 0xFFF8u) == 0x4680u) { uint8_t d = op & 7u; D[d] = ~D[d]; set_nz32(D[d]); fl_C = fl_V = false; continue; }
        if ((op & 0xFFF8u) == 0x4A80u) { uint8_t d = op & 7u; set_nz32(D[d]); fl_C = fl_V = false; continue; }

        /* Immediate ALU (grp 0): ORI/ANDI/SUBI/ADDI/EORI/CMPI */
        if (grp == 0) {
            uint8_t subop = (op >> 9) & 7u, dn = op & 7u;
            uint32_t imm = fetch32();
            if (subop == 0) { D[dn] |= imm; set_nz32(D[dn]); fl_C = fl_V = false; }
            else if (subop == 1) { D[dn] &= imm; set_nz32(D[dn]); fl_C = fl_V = false; }
            else if (subop == 2) { D[dn] = sub32(D[dn], imm); }
            else if (subop == 3) { D[dn] = add32(D[dn], imm); }
            else if (subop == 5) { D[dn] ^= imm; set_nz32(D[dn]); fl_C = fl_V = false; }
            else if (subop == 6) { (void)sub32(D[dn], imm); }
            continue;
        }
        /* ADD / ADDA / SUB / AND / OR / EOR / CMP / MULU */
        if (grp == 0xD) {
            uint8_t reg = (op >> 9) & 7u, opm = (op >> 6) & 7u, mode = (op >> 3) & 7u, rm = op & 7u;
            if (opm == 7 && mode == 7 && rm == 4) { A[reg] += fetch32(); }
            else if (opm == 7) { A[reg] += D[rm]; }
            else { D[reg] = add32(D[reg], D[rm]); }
            continue;
        }
        if (grp == 0x9) { uint8_t reg = (op >> 9) & 7u, rm = op & 7u; D[reg] = sub32(D[reg], D[rm]); continue; }
        if (grp == 0xC) {
            uint8_t reg = (op >> 9) & 7u, opm = (op >> 6) & 7u, rm = op & 7u;
            if (opm == 3) { D[reg] = (D[reg] & 0xFFFFu) * (D[rm] & 0xFFFFu); set_nz32(D[reg]); fl_C = fl_V = false; }
            else { D[reg] &= D[rm]; set_nz32(D[reg]); fl_C = fl_V = false; }
            continue;
        }
        if (grp == 0x8) { uint8_t reg = (op >> 9) & 7u, rm = op & 7u; D[reg] |= D[rm]; set_nz32(D[reg]); fl_C = fl_V = false; continue; }
        if (grp == 0xB) {
            uint8_t reg = (op >> 9) & 7u, opm = (op >> 6) & 7u, rm = op & 7u;
            if (opm == 6) { D[rm] ^= D[reg]; set_nz32(D[rm]); fl_C = fl_V = false; }
            else { (void)sub32(D[reg], D[rm]); }
            continue;
        }
        if (grp == 0xE) {
            uint8_t reg_cnt = (op >> 9) & 7u, dr = (op >> 8) & 1u;
            uint8_t ir = (op >> 5) & 1u, kind = (op >> 3) & 3u, dn = op & 7u;
            uint32_t cnt = ir ? (D[reg_cnt] & 63u) : (reg_cnt ? reg_cnt : 8u);
            if (kind == 2 && dr == 1 && ir == 0 && cnt == 1) { /* ROXL.L #1 */
                uint32_t old_x = fl_X ? 1u : 0u;
                fl_C = fl_X = (D[dn] >> 31) != 0;
                D[dn] = (D[dn] << 1) | old_x;
                set_nz32(D[dn]); fl_V = false;
            } else if (dr == 1) { /* LSL.L */
                if (cnt >= 32) { fl_C = (cnt == 32) ? ((D[dn] & 1u) != 0) : false; D[dn] = 0; }
                else if (cnt > 0) { fl_C = ((D[dn] >> (32 - cnt)) & 1u) != 0; D[dn] <<= cnt; }
                if (cnt > 0) fl_X = fl_C;
                set_nz32(D[dn]); fl_V = false;
            } else if (kind == 1) { /* LSR.L */
                if (cnt >= 32) { fl_C = (cnt == 32) ? ((D[dn] >> 31) != 0) : false; D[dn] = 0; }
                else if (cnt > 0) { fl_C = ((D[dn] >> (cnt - 1)) & 1u) != 0; D[dn] >>= cnt; }
                if (cnt > 0) fl_X = fl_C;
                set_nz32(D[dn]); fl_V = false;
            } else { /* ASR.L */
                int32_t s = (int32_t)D[dn];
                if (cnt >= 32) { fl_C = (s < 0); D[dn] = (s < 0) ? 0xFFFFFFFFu : 0u; }
                else if (cnt > 0) { fl_C = ((D[dn] >> (cnt - 1)) & 1u) != 0; D[dn] = (uint32_t)(s >> cnt); }
                if (cnt > 0) fl_X = fl_C;
                set_nz32(D[dn]); fl_V = false;
            }
            continue;
        }
        fprintf(stderr, "Unimplemented 68k opcode 0x%04X at 0x%08X\n", op, PC - 2u);
        return 3;
    }
    if (g_genesis && argc >= 3) dump_vdp(argv[2]);
    printf("\nEXIT=%d\n", (int32_t)D[0]);
    return 0;
}
