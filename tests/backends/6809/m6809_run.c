/* ============================================================================
 * Minimal Motorola 6809 CPU runner for CFabric compiler tests
 *
 * Runs a Vectrex cartridge image the way the console's BIOS would: the cart
 * ROM is mapped at $0000-$7FFF, 1 KiB of RAM at $C800-$CBFF, the VIA at
 * $D000-$D00F and the BIOS entry points at $F000-$FFFF.  The BIOS routines the
 * CFabric backend emits calls to are host stubs here, so a compiled program
 * can drive the vector display without the real GCE ROM:
 *
 *   Wait_Recal   starts a frame and recenters the beam
 *   DP_to_D0/C8  set the direct page
 *   Intensity_a  sets the beam intensity
 *   Moveto_d     moves the beam by (A, B)
 *   Draw_Line_d  draws a vector by (A, B)
 *   Dot_List     draws dots from a (y, x) list
 *   Reset0Ref    recenters the beam
 *
 * A program ends with SWI; register B becomes the process exit status.  A
 * program that never stops (the Mandelbrot demo loops forever) is stopped
 * after --steps instructions and a summary of the recorded vectors is printed.
 * ============================================================================ */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ROM_SIZE   0x8000u
#define RAM_BASE   0xC800u
#define RAM_SIZE   0x0400u
#define STACK_TOP  0xCBEAu
#define MAX_SEGS   20000u
#define ENTRY_PC   0x0014u

static uint8_t rom[ROM_SIZE];
static uint8_t ram[RAM_SIZE];
static uint8_t via[16];
/* Optional real Vectrex BIOS ($F000-$FFFF) for boot-level tests. */
static uint8_t biosrom[0x1000];
static bool has_bios;

static uint8_t A, B, CC, DP;
static uint16_t X, Y, U, S, PC;

/* Condition code bits. */
#define F_C 0x01u
#define F_V 0x02u
#define F_Z 0x04u
#define F_N 0x08u
#define F_I 0x10u
#define F_H 0x20u
#define F_F 0x40u
#define F_E 0x80u

static bool halted;
static int  exit_status;
static uint64_t steps;
static uint64_t max_steps = 5000000ULL;
static uint64_t max_frames;
static bool trace;

/* Vector display capture. */
typedef struct { int16_t x0, y0, x1, y1; uint16_t frame; } Seg;
static Seg segs[MAX_SEGS];
static uint32_t seg_count;
static uint32_t frame_count;
static uint32_t frame_segs[512];
static int16_t beam_x, beam_y;
static uint8_t intensity;

static void bios_call(uint16_t addr);

static void seg_add(int16_t x0, int16_t y0, int16_t x1, int16_t y1) {
    if (seg_count < MAX_SEGS) {
        segs[seg_count].x0 = x0; segs[seg_count].y0 = y0;
        segs[seg_count].x1 = x1; segs[seg_count].y1 = y1;
        segs[seg_count].frame = (uint16_t)(frame_count ? frame_count - 1u : 0u);
        if (frame_count && frame_count <= 512u) frame_segs[frame_count - 1u]++;
        seg_count++;
    }
}

static uint8_t rd8(uint16_t a) {
    if (a < ROM_SIZE) return rom[a];
    if (a >= RAM_BASE && a < RAM_BASE + RAM_SIZE) return ram[a - RAM_BASE];
    if (a >= 0xD000u && a < 0xD010u) return via[a - 0xD000u];
    if (has_bios && a >= 0xF000u) return biosrom[a - 0xF000u];
    return 0;
}

static void wr8(uint16_t a, uint8_t v) {
    if (a >= RAM_BASE && a < RAM_BASE + RAM_SIZE) { ram[a - RAM_BASE] = v; return; }
    if (a >= 0xD000u && a < 0xD010u) { via[a - 0xD000u] = v; return; }
    /* ROM and BIOS writes are ignored. */
}

static uint16_t rd16(uint16_t a) { return (uint16_t)((rd8(a) << 8) | rd8((uint16_t)(a + 1u))); }
static void wr16(uint16_t a, uint16_t v) { wr8(a, (uint8_t)(v >> 8)); wr8((uint16_t)(a + 1u), (uint8_t)v); }

static uint8_t fetch8(void) { return rd8(PC++); }
static uint16_t fetch16(void) { uint16_t v = rd16(PC); PC = (uint16_t)(PC + 2u); return v; }

static uint16_t get_d(void) { return (uint16_t)((A << 8) | B); }
static void set_d(uint16_t v) { A = (uint8_t)(v >> 8); B = (uint8_t)v; }

/* --- Flag helpers --------------------------------------------------------- */
static void nz8(uint8_t r) {
    CC &= (uint8_t)~(F_N | F_Z);
    if (r == 0) CC |= F_Z;
    if (r & 0x80u) CC |= F_N;
}
static void nz16(uint16_t r) {
    CC &= (uint8_t)~(F_N | F_Z);
    if (r == 0) CC |= F_Z;
    if (r & 0x8000u) CC |= F_N;
}
static void set_v(bool v) { if (v) CC |= F_V; else CC &= (uint8_t)~F_V; }
static void set_c(bool c) { if (c) CC |= F_C; else CC &= (uint8_t)~F_C; }

static void flags_sub8(uint8_t a, uint8_t b, uint8_t r) {
    nz8(r);
    set_c(a < b);
    set_v(((a ^ b) & (a ^ r) & 0x80u) != 0);
}
static void flags_add8(uint8_t a, uint8_t b, uint8_t r) {
    nz8(r);
    set_c((uint16_t)a + b > 0xFFu);
    set_v(((a ^ r) & (b ^ r) & 0x80u) != 0);
}
static void flags_sub16(uint16_t a, uint16_t b, uint16_t r) {
    nz16(r);
    set_c(a < b);
    set_v(((a ^ b) & (a ^ r) & 0x8000u) != 0);
}
static void flags_add16(uint16_t a, uint16_t b, uint16_t r) {
    nz16(r);
    set_c((uint32_t)a + b > 0xFFFFu);
    set_v(((a ^ r) & (b ^ r) & 0x8000u) != 0);
}

/* --- Indexed effective address ------------------------------------------- */
static uint16_t *idx_reg(uint8_t reg) {
    switch (reg & 3u) {
        case 0: return &X;
        case 1: return &Y;
        case 2: return &U;
        default: return &S;
    }
}

static uint16_t ea_idx(void) {
    uint8_t pb = fetch8();
    uint16_t ea;
    uint16_t *rp;
    int8_t off;
    bool ind = false;

    if (!(pb & 0x80u)) {
        off = (pb & 0x10u) ? (int8_t)((pb & 0x1Fu) | 0xE0u) : (int8_t)(pb & 0x1Fu);
        rp = idx_reg((uint8_t)(pb >> 5));
        return (uint16_t)(*rp + off);
    }
    rp = idx_reg((uint8_t)(pb >> 5));
    switch (pb & 0x0Fu) {
        case 0x0: ea = *rp; (*rp)++; break;
        case 0x1: ea = *rp; *rp = (uint16_t)(*rp + 2u); break;
        case 0x2: (*rp)--; ea = *rp; break;
        case 0x3: *rp = (uint16_t)(*rp - 2u); ea = *rp; break;
        case 0x4: ea = *rp; break;
        case 0x5: ea = (uint16_t)(*rp + (int8_t)B); break;
        case 0x6: ea = (uint16_t)(*rp + (int8_t)A); break;
        case 0xB: ea = (uint16_t)(*rp + get_d()); break;
        case 0x8: ea = (uint16_t)(*rp + (int8_t)fetch8()); break;
        case 0x9: ea = (uint16_t)(*rp + fetch16()); break;
        case 0xC: ea = (uint16_t)(PC + (int8_t)fetch8()); break;
        case 0xD: ea = (uint16_t)(PC + fetch16()); break;
        case 0xF: ea = fetch16(); ind = true; break;   /* [n16] */
        default:
            fprintf(stderr, "m6809: illegal indexed postbyte %02X\n", pb);
            halted = true;
            return 0;
    }
    if (pb & 0x10u) ind = true;
    if (ind) ea = rd16(ea);
    return ea;
}

static uint16_t ea_direct(void) { return (uint16_t)((DP << 8) | fetch8()); }
static uint16_t ea_ext(void) { return fetch16(); }

/* --- Stack register lists ------------------------------------------------ */
static void psh_regs(uint8_t mask, bool use_u) {
    uint16_t total = 0;
    if (mask & 0x80) total += 2;
    if (mask & 0x40) total += 2;
    if (mask & 0x20) total += 2;
    if (mask & 0x10) total += 2;
    if (mask & 0x08) total += 1;
    if (mask & 0x04) total += 1;
    if (mask & 0x02) total += 1;
    if (mask & 0x01) total += 1;
    uint16_t sp = use_u ? U : S;
    sp = (uint16_t)(sp - total);
    uint16_t p = sp;
    if (mask & 0x01) wr8(p++, CC);
    if (mask & 0x02) wr8(p++, A);
    if (mask & 0x04) wr8(p++, B);
    if (mask & 0x08) wr8(p++, DP);
    if (mask & 0x10) { wr16(p, X); p += 2; }
    if (mask & 0x20) { wr16(p, Y); p += 2; }
    if (mask & 0x40) { wr16(p, U); p += 2; }
    if (mask & 0x80) { wr16(p, PC); p += 2; }
    if (use_u) U = sp; else S = sp;
}

static void pul_regs(uint8_t mask, bool use_u) {
    uint16_t sp = use_u ? U : S;
    uint16_t p = sp;
    if (mask & 0x01) CC = rd8(p++);
    if (mask & 0x02) A = rd8(p++);
    if (mask & 0x04) B = rd8(p++);
    if (mask & 0x08) DP = rd8(p++);
    if (mask & 0x10) { X = rd16(p); p += 2; }
    if (mask & 0x20) { Y = rd16(p); p += 2; }
    if (mask & 0x40) { U = rd16(p); p += 2; }
    if (mask & 0x80) { PC = rd16(p); p += 2; }
    if (use_u) U = p; else S = p;
}

/* --- Unary operations ----------------------------------------------------- */
static uint8_t unary8(uint8_t kind, uint8_t v) {
    uint8_t r = v;
    switch (kind) {
        case 0x0: r = (uint8_t)(0u - v); nz8(r); set_c(v != 0); set_v(v == 0x80u); break; /* NEG */
        case 0x3: r = (uint8_t)~v; nz8(r); set_v(false); set_c(true); break;              /* COM */
        case 0x4: set_c((v & 1u) != 0); r = (uint8_t)(v >> 1); nz8(r); set_v(false); break; /* LSR */
        case 0x6: { uint8_t c = (CC & F_C) ? 0x80u : 0u; set_c((v & 1u) != 0);
                    r = (uint8_t)((v >> 1) | c); nz8(r); set_v(false); break; }            /* ROR */
        case 0x7: set_c((v & 1u) != 0); r = (uint8_t)((v >> 1) | (v & 0x80u)); nz8(r);
                  set_v(false); break;                                                    /* ASR */
        case 0x8: set_c((v & 0x80u) != 0); r = (uint8_t)(v << 1); nz8(r); set_v(((r ^ v) & 0x80u) != 0); break; /* ASL */
        case 0x9: { uint8_t c = (CC & F_C) ? 1u : 0u; set_c((v & 0x80u) != 0);
                    r = (uint8_t)((v << 1) | c); nz8(r); set_v(((r ^ v) & 0x80u) != 0); break; } /* ROL */
        case 0xA: r = (uint8_t)(v - 1u); nz8(r); set_v(r == 0x7Fu); break;             /* DEC */
        case 0xC: r = (uint8_t)(v + 1u); nz8(r); set_v(r == 0x80u); break;             /* INC */
        case 0xD: nz8(v); set_v(false); set_c(false); break;                          /* TST */
        case 0xF: r = 0; nz8(r); set_v(false); set_c(false); break;                   /* CLR */
        default: break;
    }
    return r;
}

static void exec_unary(uint8_t kind, uint16_t ea, bool is_acc, bool is_b) {
    if (is_acc) {
        if (is_b) B = unary8(kind, B);
        else A = unary8(kind, A);
    } else if (kind == 0xE) {
        PC = ea;
    } else {
        wr8(ea, unary8(kind, rd8(ea)));
    }
}

/* --- 8/16-bit arithmetic rows --------------------------------------------- */
/* mode: 0 immediate, 1 direct, 2 indexed, 3 extended.  For non-immediate ea is
 * the effective address. */
static uint8_t get8(int mode, uint16_t ea) { return mode == 0 ? fetch8() : rd8(ea); }
static uint16_t get16(int mode, uint16_t ea) { return mode == 0 ? fetch16() : rd16(ea); }

static void exec_arow(uint8_t low, int mode, uint16_t ea) {
    switch (low) {
        case 0x0: { uint8_t v = get8(mode, ea); uint8_t r = (uint8_t)(A - v); flags_sub8(A, v, r); A = r; break; }
        case 0x1: { uint8_t v = get8(mode, ea); uint8_t r = (uint8_t)(A - v); flags_sub8(A, v, r); break; }
        case 0x2: { uint8_t v = get8(mode, ea); uint8_t c = (CC & F_C) ? 1u : 0u;
                    uint8_t r = (uint8_t)(A - v - c); flags_sub8(A, (uint8_t)(v + c), r); A = r; break; }
        case 0x3: { uint16_t v = get16(mode, ea); uint16_t d = get_d(); uint16_t r = (uint16_t)(d - v);
                    flags_sub16(d, v, r); set_d(r); break; }
        case 0x4: { uint8_t v = get8(mode, ea); A &= v; nz8(A); set_v(false); break; }
        case 0x5: { uint8_t v = get8(mode, ea); uint8_t r = (uint8_t)(A & v); nz8(r); set_v(false); break; }
        case 0x6: { uint8_t v = get8(mode, ea); A = v; nz8(A); set_v(false); break; }
        case 0x7: { wr8(ea, A); nz8(A); set_v(false); break; }
        case 0x8: { uint8_t v = get8(mode, ea); A ^= v; nz8(A); set_v(false); break; }
        case 0x9: { uint8_t v = get8(mode, ea); uint8_t c = (CC & F_C) ? 1u : 0u;
                    uint8_t r = (uint8_t)(A + v + c); flags_add8(A, v, r); A = r; break; }
        case 0xA: { uint8_t v = get8(mode, ea); A |= v; nz8(A); set_v(false); break; }
        case 0xB: { uint8_t v = get8(mode, ea); uint8_t r = (uint8_t)(A + v); flags_add8(A, v, r); A = r; break; }
        case 0xC: { uint16_t v = get16(mode, ea); uint16_t r = (uint16_t)(X - v); flags_sub16(X, v, r); break; }
        case 0xD: if (mode == 0) { /* BSR */
                      int8_t rel = (int8_t)fetch8();
                      S -= 2; wr16(S, PC);
                      PC = (uint16_t)(PC + rel);
                  } else if (!has_bios && ea >= 0xF000u) { /* Vectrex BIOS stub */
                      bios_call(ea);
                  } else { /* JSR */
                      S -= 2; wr16(S, PC);
                      PC = ea;
                  }
                  break;
        case 0xE: { uint16_t v = get16(mode, ea); X = v; nz16(X); set_v(false); break; }
        case 0xF: { wr16(ea, X); nz16(X); set_v(false); break; }
        default: break;
    }
}

static void exec_brow(uint8_t low, int mode, uint16_t ea) {
    switch (low) {
        case 0x0: { uint8_t v = get8(mode, ea); uint8_t r = (uint8_t)(B - v); flags_sub8(B, v, r); B = r; break; }
        case 0x1: { uint8_t v = get8(mode, ea); uint8_t r = (uint8_t)(B - v); flags_sub8(B, v, r); break; }
        case 0x2: { uint8_t v = get8(mode, ea); uint8_t c = (CC & F_C) ? 1u : 0u;
                    uint8_t r = (uint8_t)(B - v - c); flags_sub8(B, (uint8_t)(v + c), r); B = r; break; }
        case 0x3: { uint16_t v = get16(mode, ea); uint16_t d = get_d(); uint16_t r = (uint16_t)(d + v);
                    flags_add16(d, v, r); set_d(r); break; }
        case 0x4: { uint8_t v = get8(mode, ea); B &= v; nz8(B); set_v(false); break; }
        case 0x5: { uint8_t v = get8(mode, ea); uint8_t r = (uint8_t)(B & v); nz8(r); set_v(false); break; }
        case 0x6: { uint8_t v = get8(mode, ea); B = v; nz8(B); set_v(false); break; }
        case 0x7: { wr8(ea, B); nz8(B); set_v(false); break; }
        case 0x8: { uint8_t v = get8(mode, ea); B ^= v; nz8(B); set_v(false); break; }
        case 0x9: { uint8_t v = get8(mode, ea); uint8_t c = (CC & F_C) ? 1u : 0u;
                    uint8_t r = (uint8_t)(B + v + c); flags_add8(B, v, r); B = r; break; }
        case 0xA: { uint8_t v = get8(mode, ea); B |= v; nz8(B); set_v(false); break; }
        case 0xB: { uint8_t v = get8(mode, ea); uint8_t r = (uint8_t)(B + v); flags_add8(B, v, r); B = r; break; }
        case 0xC: { uint16_t v = get16(mode, ea); set_d(v); nz16(get_d()); set_v(false); break; }
        case 0xD: { wr16(ea, get_d()); nz16(get_d()); set_v(false); break; }
        case 0xE: { uint16_t v = get16(mode, ea); U = v; nz16(U); set_v(false); break; }
        case 0xF: { wr16(ea, U); nz16(U); set_v(false); break; }
        default: break;
    }
}

/* --- Branches ------------------------------------------------------------- */
static bool cond(uint8_t op) {
    bool n = (CC & F_N) != 0, v = (CC & F_V) != 0;
    bool z = (CC & F_Z) != 0, c = (CC & F_C) != 0;
    switch (op & 0x0F) {
        case 0x0: return true;                 /* BRA / LBRA */
        case 0x1: return false;                /* BRN */
        case 0x2: return !c && !z;             /* BHI */
        case 0x3: return c || z;               /* BLS */
        case 0x4: return !c;                   /* BCC/BHS */
        case 0x5: return c;                    /* BCS/BLO */
        case 0x6: return !z;                   /* BNE */
        case 0x7: return z;                    /* BEQ */
        case 0x8: return !v;                   /* BVC */
        case 0x9: return v;                    /* BVS */
        case 0xA: return !n;                   /* BPL */
        case 0xB: return n;                   /* BMI */
        case 0xC: return n == v;               /* BGE */
        case 0xD: return n != v;               /* BLT */
        case 0xE: return !z && (n == v);       /* BGT */
        default:  return z || (n != v);        /* BLE */
    }
}

/* --- Register transfer / exchange ----------------------------------------- */
static uint16_t read_reg(uint8_t code) {
    switch (code & 0x0F) {
        case 0: return get_d();
        case 1: return X;
        case 2: return Y;
        case 3: return U;
        case 4: return S;
        case 5: return PC;
        case 8: return A;
        case 9: return B;
        case 10: return CC;
        case 11: return DP;
        default: return 0;
    }
}
static void write_reg(uint8_t code, uint16_t v) {
    switch (code & 0x0F) {
        case 0: set_d(v); break;
        case 1: X = v; break;
        case 2: Y = v; break;
        case 3: U = v; break;
        case 4: S = v; break;
        case 5: PC = v; break;
        case 8: A = (uint8_t)v; break;
        case 9: B = (uint8_t)v; break;
        case 10: CC = (uint8_t)v; break;
        case 11: DP = (uint8_t)v; break;
    }
}

/* --- BIOS stubs ----------------------------------------------------------- */
static void bios_call(uint16_t addr) {
    switch (addr) {
        case 0xF192u: /* Wait_Recal */
            frame_count++;
            beam_x = 0; beam_y = 0;
            break;
        case 0xF1AAu: DP = 0xD0; break;
        case 0xF1AFu: DP = 0xC8; break;
        case 0xF1BAu: /* Read_Btns: no buttons pressed */
            memset(&ram[0x0F], 0, 6);
            break;
        case 0xF2ABu: intensity = A; break;
        case 0xF312u: /* Moveto_d */
            beam_y = (int16_t)(beam_y + (int8_t)A);
            beam_x = (int16_t)(beam_x + (int8_t)B);
            break;
        case 0xF354u: /* Reset0Ref */
        case 0xF36Bu: /* Reset0Int */
            beam_x = 0; beam_y = 0;
            break;
        case 0xF3DFu: { /* Draw_Line_d */
            int16_t nx = (int16_t)(beam_x + (int8_t)B);
            int16_t ny = (int16_t)(beam_y + (int8_t)A);
            seg_add(beam_x, beam_y, nx, ny);
            beam_x = nx; beam_y = ny;
            break;
        }
        case 0xF2D5u: { /* Dot_List */
            uint16_t count = (uint16_t)(rd8((uint16_t)(RAM_BASE + 0x23u)) + 1u);
            uint16_t p = X;
            for (uint16_t i = 0; i < count; i++) {
                int8_t dy = (int8_t)rd8(p++);
                int8_t dx = (int8_t)rd8(p++);
                int16_t nx = (int16_t)(beam_x + dx);
                int16_t ny = (int16_t)(beam_y + dy);
                seg_add(beam_x, beam_y, nx, ny);
                beam_x = nx; beam_y = ny;
            }
            break;
        }
        case 0xF000u: /* Cold_Start */
            halted = true;
            exit_status = 0;
            break;
        default:
            if (trace) fprintf(stderr, "BIOS stub $%04X (ignored)\n", addr);
            break;
    }
    (void)intensity;
}

/* --- Page 2 --------------------------------------------------------------- */
static void page2(void) {
    uint8_t op2 = fetch8();
    if (op2 >= 0x21u && op2 <= 0x2Fu) {
        int16_t rel = (int16_t)fetch16();
        if (cond(op2)) PC = (uint16_t)(PC + rel);
        return;
    }
    if (op2 == 0x3Fu) { halted = true; exit_status = B; return; } /* SWI2 */
    uint8_t hi = (uint8_t)(op2 & 0xF0u);
    uint8_t low = (uint8_t)(op2 & 0x0Fu);
    int mode; uint16_t ea = 0;
    if (hi == 0x80u || hi == 0xC0u) mode = 0;
    else if (hi == 0x90u || hi == 0xD0u) { mode = 1; ea = ea_direct(); }
    else if (hi == 0xA0u || hi == 0xE0u) { mode = 2; ea = ea_idx(); }
    else if (hi == 0xB0u || hi == 0xF0u) { mode = 3; ea = ea_ext(); }
    else { fprintf(stderr, "m6809: bad page2 opcode %02X\n", op2); halted = true; return; }

    if (hi <= 0xB0u) {
        switch (low) {
            case 0x3: { uint16_t v = get16(mode, ea), d = get_d(), r = (uint16_t)(d - v);
                        flags_sub16(d, v, r); break; }                        /* CMPD */
            case 0xC: { uint16_t v = get16(mode, ea), r = (uint16_t)(Y - v);
                        flags_sub16(Y, v, r); break; }                        /* CMPY */
            case 0xE: { uint16_t v = get16(mode, ea); Y = v; nz16(Y); set_v(false); break; } /* LDY */
            case 0xF: { wr16(ea, Y); nz16(Y); set_v(false); break; }          /* STY */
            default: fprintf(stderr, "m6809: unhandled page2 %02X\n", op2); halted = true; break;
        }
    } else {
        switch (low) {
            case 0xE: { uint16_t v = get16(mode, ea); S = v; nz16(S); set_v(false); break; } /* LDS */
            case 0xF: { wr16(ea, S); nz16(S); set_v(false); break; }          /* STS */
            default: fprintf(stderr, "m6809: unhandled page2 %02X\n", op2); halted = true; break;
        }
    }
}

/* --- One instruction ------------------------------------------------------ */
static void step(void) {
    uint8_t op = fetch8();
    if (trace)
        fprintf(stderr, "PC=%04X op=%02X A=%02X B=%02X X=%04X Y=%04X U=%04X S=%04X DP=%02X CC=%02X\n",
                (unsigned)(PC - 1), op, A, B, X, Y, U, S, DP, CC);
    steps++;

    /* Short branches. */
    if (op >= 0x20u && op <= 0x2Fu) {
        int8_t rel = (int8_t)fetch8();
        if (cond(op)) PC = (uint16_t)(PC + rel);
        return;
    }

    /* Unary memory groups: direct 0x0n, indexed 0x6n, extended 0x7n. */
    if ((op & 0xF0u) == 0x00u || (op & 0xF0u) == 0x60u || (op & 0xF0u) == 0x70u) {
        uint8_t kind = (uint8_t)(op & 0x0Fu);
        uint16_t ea = ((op & 0xF0u) == 0x00u) ? ea_direct() :
                      ((op & 0xF0u) == 0x60u) ? ea_idx() : ea_ext();
        if (kind == 0xE) { PC = ea; return; }  /* JMP */
        exec_unary(kind, ea, false, false);
        return;
    }

    /* Unary accumulator groups. */
    if ((op & 0xF0u) == 0x40u || (op & 0xF0u) == 0x50u) {
        exec_unary((uint8_t)(op & 0x0Fu), 0, true, (op & 0xF0u) == 0x50u);
        return;
    }

    /* Arithmetic rows. */
    {
        uint8_t hi = (uint8_t)(op & 0xF0u);
        if (hi == 0x80u || hi == 0x90u || hi == 0xA0u || hi == 0xB0u) {
            int mode = hi == 0x80u ? 0 : hi == 0x90u ? 1 : hi == 0xA0u ? 2 : 3;
            uint16_t ea = 0;
            if (mode == 1) ea = ea_direct();
            else if (mode == 2) ea = ea_idx();
            else if (mode == 3) ea = ea_ext();
            exec_arow((uint8_t)(op & 0x0Fu), mode, ea);
            return;
        }
        if (hi == 0xC0u || hi == 0xD0u || hi == 0xE0u || hi == 0xF0u) {
            int mode = hi == 0xC0u ? 0 : hi == 0xD0u ? 1 : hi == 0xE0u ? 2 : 3;
            uint16_t ea = 0;
            if (mode == 1) ea = ea_direct();
            else if (mode == 2) ea = ea_idx();
            else if (mode == 3) ea = ea_ext();
            exec_brow((uint8_t)(op & 0x0Fu), mode, ea);
            return;
        }
    }

    switch (op) {
        case 0x10: page2(); break;
        case 0x11: { uint8_t op3 = fetch8();
                     if (op3 == 0x3Fu) { halted = true; exit_status = B; }
                     else { fprintf(stderr, "m6809: unhandled page3 %02X\n", op3); halted = true; }
                     break; }
        case 0x12: break;                                      /* NOP */
        case 0x13: break;                                      /* SYNC */
        case 0x16: { int16_t rel = (int16_t)fetch16(); PC = (uint16_t)(PC + rel); break; } /* LBRA */
        case 0x17: { int16_t rel = (int16_t)fetch16(); S -= 2; wr16(S, PC);
                     PC = (uint16_t)(PC + rel); break; }        /* LBSR */
        case 0x19: break;                                      /* DAA (unused) */
        case 0x1A: CC |= fetch8(); break;                       /* ORCC */
        case 0x1C: CC &= fetch8(); break;                       /* ANDCC */
        case 0x1D: A = (B & 0x80u) ? 0xFFu : 0x00u; nz16(get_d()); break; /* SEX */
        case 0x1E: { uint8_t pb = fetch8();
                     uint16_t vs = read_reg((uint8_t)(pb >> 4)), vd = read_reg((uint8_t)(pb & 0x0F));
                     write_reg((uint8_t)(pb >> 4), vd);
                     write_reg((uint8_t)(pb & 0x0F), vs);
                     break; }                                  /* EXG */
        case 0x1F: { uint8_t pb = fetch8();
                     uint16_t vs = read_reg((uint8_t)(pb >> 4));
                     write_reg((uint8_t)(pb & 0x0F), vs);
                     break; }                                  /* TFR */
        case 0x30: X = ea_idx(); break;                         /* LEAX */
        case 0x31: Y = ea_idx(); break;                         /* LEAY */
        case 0x32: S = ea_idx(); break;                         /* LEAS */
        case 0x33: U = ea_idx(); break;                         /* LEAU */
        case 0x34: psh_regs(fetch8(), false); break;
        case 0x35: pul_regs(fetch8(), false); break;
        case 0x36: psh_regs(fetch8(), true); break;
        case 0x37: pul_regs(fetch8(), true); break;
        case 0x39: PC = rd16(S); S = (uint16_t)(S + 2u); break; /* RTS */
        case 0x3A: X = (uint16_t)(X + B); break;                /* ABX */
        case 0x3B: { uint8_t cc = rd8(S); S++; PC = rd16(S); S += 2; CC = cc; break; } /* RTI */
        case 0x3C: CC &= fetch8(); halted = true; break;        /* CWAI */
        case 0x3D: { uint16_t p = (uint16_t)A * (uint16_t)B; set_d(p);
                     if (p & 0x80u) CC |= F_C; else CC &= (uint8_t)~F_C; break; } /* MUL */
        case 0x3F: halted = true; exit_status = B; break;       /* SWI */
        default:
            fprintf(stderr, "m6809: unimplemented opcode %02X at %04X\n", op, (unsigned)(PC - 1));
            halted = true;
            break;
    }
}

/* --- Loading / main ------------------------------------------------------- */
static bool load_cart(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    size_t n = fread(rom, 1, sizeof(rom), f);
    fclose(f);
    return n != 0;
}

int main(int argc, char **argv) {
    const char *cart = NULL;
    const char *bios_path = NULL;
    const char *ram_path = NULL;
    bool dump = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--steps") && i + 1 < argc) max_steps = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) max_frames = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--bios") && i + 1 < argc) bios_path = argv[++i];
        else if (!strcmp(argv[i], "--dump-ram") && i + 1 < argc) ram_path = argv[++i];
        else if (!strcmp(argv[i], "--trace")) trace = true;
        else if (!strcmp(argv[i], "--dump")) dump = true;
        else cart = argv[i];
    }
    if (!cart || !load_cart(cart)) {
        fprintf(stderr, "usage: %s [--steps N] [--frames N] [--bios FILE] [--trace] [--dump] cart.vec\n", argv[0]);
        return 2;
    }
    if (bios_path) {
        FILE *f = fopen(bios_path, "rb");
        if (!f) { fprintf(stderr, "cannot open BIOS '%s'\n", bios_path); return 2; }
        size_t n = fread(biosrom, 1, sizeof(biosrom), f);
        fclose(f);
        if (n == 0) { fprintf(stderr, "empty BIOS '%s'\n", bios_path); return 2; }
        has_bios = true;
    }

    if (has_bios) {
        /* Boot like the console: reset vector at $FFFE. */
        PC = (uint16_t)((biosrom[0xFFE] << 8) | biosrom[0xFFF]);
        S = STACK_TOP; U = 0; X = 0; Y = 0; A = 0; B = 0; DP = 0xD0;
        CC = (uint8_t)(F_I | F_F);
    } else {
        PC = ENTRY_PC; S = STACK_TOP; U = 0; X = 0; Y = 0;
        A = 0; B = 0; DP = 0xD0; CC = (uint8_t)(F_I | F_F);
    }

    while (!halted && steps < max_steps) {
        step();
        if (max_frames && frame_count > max_frames) { halted = true; exit_status = 0; }
    }

    if (ram_path) {
        FILE *rf = fopen(ram_path, "wb");
        if (rf) { fwrite(ram, 1, sizeof(ram), rf); fclose(rf); }
    }
    if (dump) {
        for (uint32_t i = 0; i < seg_count; i++)
            printf("seg %u frame %u: (%d,%d)-(%d,%d)\n", i, segs[i].frame,
                   segs[i].x0, segs[i].y0, segs[i].x1, segs[i].y1);
    }
    int32_t minx = 0, maxx = 0, miny = 0, maxy = 0;
    for (uint32_t i = 0; i < seg_count; i++) {
        if (segs[i].x0 < minx) minx = segs[i].x0;
        if (segs[i].x1 < minx) minx = segs[i].x1;
        if (segs[i].x0 > maxx) maxx = segs[i].x0;
        if (segs[i].x1 > maxx) maxx = segs[i].x1;
        if (segs[i].y0 < miny) miny = segs[i].y0;
        if (segs[i].y1 < miny) miny = segs[i].y1;
        if (segs[i].y0 > maxy) maxy = segs[i].y0;
        if (segs[i].y1 > maxy) maxy = segs[i].y1;
    }
    uint32_t max_frame = 0;
    for (uint32_t i = 0; i < frame_count && i < 512u; i++)
        if (frame_segs[i] > max_frame) max_frame = frame_segs[i];
    printf("frames %u segments %u bbox (%d,%d)-(%d,%d) max_frame_segs %u steps %llu%s\n",
           frame_count, seg_count, minx, miny, maxx, maxy, max_frame,
           (unsigned long long)steps, halted ? "" : " (step limit)");
    if (halted) return exit_status & 0xFF;
    return 0;
}
