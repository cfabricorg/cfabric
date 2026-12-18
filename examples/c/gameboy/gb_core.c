/* ============================================================================
 * GB_CORE.C — LR35902 CPU, memory map, PPU, timer, interrupts, serial, APU.
 *
 * Scope (deliberately):
 *   - full opcode set (base 256 + CB 256); every memory access is one
 *     M-cycle (tick 4, then sample), so reads/writes land on the correct side
 *     of timer/DIV/APU edges, with a canonical T-cycle total per instruction;
 *     conditional ops add their taken cost; CB ops add 4 (reg), 12 ((HL)),
 *     8 (BIT n,(HL)) over the 4-cycle prefix;
 *   - DIV/TIMA/TMA/TAC, chunk-accumulated per instruction with the 4-cycle
 *     reload delay;
 *   - MBC1 banking (mode register stored, RAM banking absent: no cart RAM);
 *   - serial capture: FF02 write with bit 7 appends FF01 to gb_serial and
 *     raises the serial interrupt -- blargg's ROM suites self-report this way;
 *   - interrupts: IE/IF, EI-with-one-instruction-delay, RETI, HALT (wakes on
 *     any unmasked pending IRQ; with IME=0 execution simply continues -- the
 *     HALT bug is not emulated; illegal opcodes are quiet 4-cycle NOPs).
 *   - scanline PPU (background, window, sprites, DMA) and a four-channel
 *     DMG APU (square+sweep, square, wave, noise) mixed at 44.1 kHz; the
 *     cart drains the ring to the Cocoa host, the CLI hashes it.
 *
 * Constraints: no stdio, no malloc, no 3-D arrays, no variadic definitions;
 * dispatch is a function-pointer table (bench/gb_dispatch_spike.c: >100x
 * realtime headroom). Everything is static; the CLI and later the tigr cart
 * include this file directly, juggler-style. Family ops read curOp, keeping
 * the function count small and the dispatch pure.
 * ========================================================================== */
#ifndef GB_CORE_C
#define GB_CORE_C

#include <stdint.h>

/* ---- register file ---- */
static uint8_t  rA, rF, rB, rC, rD, rE, rH, rL;
/* joypad: two groups, bit set = pressed (group selected by P1 bits 4/5) */
static uint8_t  gb_keys_btn;                 /* A B Select Start -> bits 0,1,2,3 */
static uint8_t  gb_keys_dpad;                /* Right Left Up Down -> bits 0,1,2,3 */
static uint16_t rSP, rPC;
static uint8_t  rIME;
static uint8_t  rHalted;
static uint8_t  imePend;        /* EI: takes effect after the next instruction */
static uint16_t curOp;          /* opcode being executed (families read it) */
static uint32_t gb_trace_left;  /* early-instruction trace ring */
static uint16_t gb_trace_pc[256];
static uint8_t  gb_trace_op[256];
static uint16_t gb_trace_n;

#define GF_Z 0x80
#define GF_N 0x40
#define GF_H 0x20
#define GF_C 0x10

/* ---- memory ---- */
static uint8_t *gb_rom;                      /* cart bytes, borrowed */
static uint32_t gb_rom_size;
static uint8_t  cartType;                    /* 0 ROM-only, 1 MBC1, 5 MBC5 */
static uint16_t romBank;                     /* bank mapped at 0x4000 (9-bit on MBC5) */
static uint8_t  eramBank;                    /* cart RAM bank (4 banks = 32 KB) */
/* MBC3 real-time clock. Time is emulated (4194304 T-cycles per second) so the
 * core stays deterministic and has no file/battery dependency. Registers are
 * latched: reads return the last latched copy, writes hit the live counters. */
static uint8_t  mbc3_rtc_sel;                /* 0-3 RAM bank, 8-12 RTC register */
static uint8_t  rtc_s, rtc_m, rtc_h, rtc_dl, rtc_dh;
static uint8_t  rtc_ls, rtc_lm, rtc_lh, rtc_ldl, rtc_ldh;
static uint32_t rtc_frac;                    /* T-cycles into the current second */
static uint8_t  rtc_latch_prev;
static uint8_t  vram[8192];
static uint8_t  wram[8192];
static uint8_t  oam[160];
static uint8_t  hram[128];                   /* FF80-FFFF; hram[127] = IE */
static uint8_t  io[0x80];                    /* FF00-FF7F */
static uint8_t  eram[4 * 8192];              /* cart RAM at A000-BFFF, 4 banks */
static uint8_t  ramEnabled;                  /* RAM enable gate (0x0A) */
static uint64_t gb_cyc;                      /* total T-cycles executed */

#define IF_REG  io[0x0F]
#define IE_REG  hram[127]


/* ---- PPU (phase 2): scanline renderer ----
 * Line = 456 T-cycles; modes: 2 at 0..79 (OAM), 3 at 80..251 (draw), 0 at
 * 252+(hblank); lines 144..153 = mode 1 VBlank. A line is rendered when the
 * hblank edge is crossed (one scanline latency, like real hardware where the
 * pixels were still shifting out). STAT IRQs fire on entering mode 0/1/2 and
 * on the LYC==LY edge, each gated by its STAT enable bit. Framebuffer holds
 * raw shade indices 0..3 (DMG), converted to RGB by the cart/CLI. */
static uint8_t  gb_ly;              /* 0..153 current scanline */
static uint16_t gb_lline;           /* T-cycle inside line, 0..455 */
static uint8_t  gb_vblank_fired;    /* set on the 143->144 edge */
static uint16_t gb_wly;             /* window internal line counter */
static uint8_t  gb_fb[144][160];

static uint8_t  mem_read8(uint16_t a);
static void     mem_write8(uint16_t a, uint8_t v);
static void     gb_tick(uint32_t cycles);

static uint8_t gb_stat_mode(void) {
    if (gb_ly >= 144) return 1;
    if (gb_lline < 80) return 2;
    if (gb_lline < 252) return 3;
    return 0;
}

static void gb_render_line(uint8_t ly) {
    uint8_t lcdc = io[0x40];
    uint8_t row[160];
    uint8_t i, x;

    if (!(lcdc & 0x80u)) {                          /* LCD off: white line */
        for (x = 0; x < 160; x++) gb_fb[ly][x] = 0;
        return;
    }

    /* --- background / window (color indices before BGP, for OBJ priority) --- */
    for (x = 0; x < 160; x++) row[x] = 0;
    if (lcdc & 0x01u) {
        uint16_t mapbase = (lcdc & 0x08u) ? 0x1C00u : 0x1800u;
        uint8_t  signed_map = !(lcdc & 0x10u);
        uint8_t scy = io[0x42], scx = io[0x43];
        uint16_t my = (uint16_t)(((scy + ly) & 0xFFu) >> 3);
        uint8_t  finy = (uint8_t)(((scy + ly) & 7u));
        uint8_t tlo = vram[(mapbase + my * 32u) & 0x1FFFu];
        (void)tlo;
        for (x = 0; x < 160; x++) {
            uint16_t mx = (uint16_t)(((scx + x) & 0xFFu) >> 3);
            uint8_t  finx = (uint8_t)(((scx + x) & 7u));
            uint8_t  idx = vram[(mapbase + my * 32u + mx) & 0x1FFFu];
            uint16_t taddr;
            uint8_t  ta, tb, col;
            if (signed_map) taddr = (uint16_t)(0x1000u + (int16_t)((int8_t)idx) * 16u);
            else            taddr = (uint16_t)(idx * 16u);
            ta = vram[(taddr + finy * 2u) & 0x1FFFu];
            tb = vram[(taddr + finy * 2u + 1u) & 0x1FFFu];
            col = (uint8_t)(((tb >> (7 - finx)) & 1u) << 1) | (uint8_t)((ta >> (7 - finx)) & 1u);
            row[x] = col;
        }
    }

    /* --- window overlay --- */
    if ((lcdc & 0x20u) && ly >= io[0x4A] && io[0x4B] < 167u) {
        uint16_t wmap = (lcdc & 0x40u) ? 0x1C00u : 0x1800u;
        uint8_t  signed_map = !(lcdc & 0x10u);
        uint16_t my = (uint16_t)(gb_wly >> 3);
        uint8_t  finy = (uint8_t)(gb_wly & 7u);
        for (x = 0; x < 160; x++) {
            int wx = (int)io[0x4B] - 7;
            int rx = (int)x - wx;
            uint8_t idx, ta, tb;
            uint16_t taddr;
            if (rx < 0) continue;
            idx = vram[(wmap + my * 32u + (uint16_t)(rx >> 3)) & 0x1FFFu];
            if (signed_map) taddr = (uint16_t)(0x1000u + (int16_t)((int8_t)idx) * 16u);
            else            taddr = (uint16_t)(idx * 16u);
            ta = vram[(taddr + finy * 2u) & 0x1FFFu];
            tb = vram[(taddr + finy * 2u + 1u) & 0x1FFFu];
            row[x] = (uint8_t)((((tb >> (7 - (rx & 7))) & 1u) << 1) |
                               ((ta >> (7 - (rx & 7))) & 1u));
        }
        gb_wly++;                                    /* hardware: one per drawn line */
    }

    /* apply BGP */
    for (x = 0; x < 160; x++)
        gb_fb[ly][x] = (uint8_t)((io[0x47] >> (row[x] * 2u)) & 3u);

    /* --- sprites (first 10 in OAM order win; drawn back to front) --- */
    if (lcdc & 0x02u) {
        uint8_t picked[10][4];
        int np = 0, h = (lcdc & 0x04u) ? 16 : 8, k;
        for (i = 0; i < 40 && np < 10; i++) {
            uint16_t oy = (uint16_t)(oam[i * 4] - 16u);
            int dy = (int)ly - oy;
            if (dy >= 0 && dy < h) {
                picked[np][0] = oam[i * 4];
                picked[np][1] = oam[i * 4 + 1];
                picked[np][2] = oam[i * 4 + 2];
                picked[np][3] = oam[i * 4 + 3];
                np++;
            }
        }
        /* DMG sprite priority: lower X wins; equal X falls back to OAM order.
         * Sort by X (stable, so equal-X entries keep OAM order), then draw from
         * the far sprite to the near one so the winner is painted last. */
        for (k = 1; k < np; k++) {
            uint8_t t0 = picked[k][0], t1 = picked[k][1];
            uint8_t t2 = picked[k][2], t3 = picked[k][3];
            int j = k;
            while (j > 0 && picked[j - 1][1] > t1) {
                picked[j][0] = picked[j - 1][0];
                picked[j][1] = picked[j - 1][1];
                picked[j][2] = picked[j - 1][2];
                picked[j][3] = picked[j - 1][3];
                j--;
            }
            picked[j][0] = t0; picked[j][1] = t1;
            picked[j][2] = t2; picked[j][3] = t3;
        }
        for (k = np - 1; k >= 0; k--) {
            uint8_t oy = picked[k][0], ox = picked[k][1];
            uint8_t tile = picked[k][2], attr = picked[k][3];
            uint8_t pal = (attr & 0x10u) ? io[0x49] : io[0x48];
            int dy = (int)ly - ((int)oy - 16);
            int rowoff = (attr & 0x40u) ? (h - 1 - dy) : dy;
            uint16_t taddr = tile & (h == 16 ? 0xFEu : 0xFFu);
            uint8_t ta, tb;
            int px0 = (int)ox - 8, px;
            if (h == 16 && rowoff >= 8) taddr = (uint16_t)((taddr & 0xFEu) | 1u);
            rowoff &= 7u;
            ta = vram[(taddr * 16u + rowoff * 2u) & 0x1FFFu];
            tb = vram[(taddr * 16u + rowoff * 2u + 1u) & 0x1FFFu];
            for (px = 0; px < 8; px++) {
                int sx = px0 + px;
                int bit = (attr & 0x20u) ? px : (7 - px);
                uint8_t col;
                if (sx < 0 || sx >= 160) continue;
                col = (uint8_t)((((tb >> bit) & 1u) << 1) | ((ta >> bit) & 1u));
                if (col == 0) continue;                      /* transparent */
                if ((attr & 0x80u) && row[sx] != 0) continue; /* OBJ behind BG */
                gb_fb[ly][sx] = (uint8_t)((pal >> (col * 2u)) & 3u);
                /* row[] keeps the BACKGROUND colour for the priority test;
                 * inter-sprite priority is handled purely by draw order. */
            }
        }
    }
}

static void gb_ppu_cycle(void) {
    uint8_t old_ly = gb_ly;
    uint16_t old_lline = gb_lline;
    uint8_t old_mode = gb_stat_mode();

    gb_lline++;
    if (gb_lline >= 456u) {
        gb_lline = 0;
        gb_ly++;
        if (gb_ly == 144u) {
            IF_REG = (uint8_t)(IF_REG | 1u);
            if (io[0x41] & 0x10u) IF_REG = (uint8_t)(IF_REG | 2u);
            gb_vblank_fired = 1;
        }
        if (gb_ly > 153u) { gb_ly = 0; gb_wly = 0; }
    } else if (gb_ly < 144u) {
        if (old_lline == 251u) {                             /* hblank edge */
            if (io[0x41] & 0x08u) IF_REG = (uint8_t)(IF_REG | 2u);
        }
    }
    /* mode-2 edge fires only on entry into a visible line */
    if (gb_ly != old_ly && gb_ly < 144u) {
        if (io[0x41] & 0x20u) IF_REG = (uint8_t)(IF_REG | 2u);
        gb_lline = 0;                                        /* safety alignment */
    }
    /* render line when hblank edge crossed */
    if (old_lline == 251u && gb_ly < 144u && old_mode != 0)
        gb_render_line(gb_ly);
    /* LYC compare edge */
    if ((uint8_t)io[0x45] == gb_ly) {
        if (!(io[0x41] & 0x40u)) {                           /* not yet latched */
            io[0x41] = (uint8_t)(io[0x41] | 0x40u);
            if (io[0x41] & 0x40u) {
                if (((io[0x41] >> 6) & 1u)) IF_REG = (uint8_t)(IF_REG | 2u);
            }
        }
    } else io[0x41] = (uint8_t)(io[0x41] & ~0x40u);
}

/* OAM DMA: FF46 write copies 160 bytes immediately. The 160-cycle bus stall
 * is not modeled (documented). */
static void gb_oam_dma(uint8_t page) {
    int i;
    uint16_t src = (uint16_t)(page << 8);
    for (i = 0; i < 160; i++) oam[i] = mem_read8((uint16_t)(src + i));
}

/* ---- APU (phase 3): four DMG channels, frame sequencer at 512 Hz ----
 * Channel timers are advanced every gb_tick chunk (one M-cycle during CPU
 * accesses), so the wave fetch cycle can be compared exactly with a CPU
 * wave-RAM access. The 512 Hz frame sequencer taps DIV bit 12 (including
 * writes to DIV) and freezes while the APU is powered off. Samples are mixed
 * at 44.1 kHz into a small ring: the tigr cart drains it per frame and hands
 * the block to the host; the CLI hashes it. No heap.
 *
 * Register file: FF10-FF2F live in io[] exactly as last written (masked to
 * their writable bits), wave RAM in apu_wave[]. Channel state that is not a
 * register lives in the arrays below. */
#define APU_RING_FRAMES 8192u                /* power of two */
static int16_t  apu_ring[APU_RING_FRAMES * 2];
static uint32_t apu_ring_w, apu_ring_r;      /* free-running frame counters */
static uint8_t  apu_wave[16];
static uint8_t  apu_fs_step;
static uint32_t apu_smp_acc;                 /* 16.16 T-cycles into next sample */
static uint32_t apu_smp_period;              /* 16.16 T-cycles per sample */
static uint64_t apu_hash;                    /* FNV-1a over emitted samples */
static uint32_t apu_nsamples;
static int      apu_peak;                    /* max |sample| (silence detector) */
static uint8_t  apu_on[4];                   /* channel enabled (triggered) */
static uint8_t  apu_dac[4];                  /* DAC powered */
static uint16_t apu_len[4];                  /* length counter (wave: 256) */
static uint8_t  apu_vol[4];                  /* current envelope volume */
static uint8_t  apu_envt[4];                 /* envelope timer */
static uint32_t apu_timer[4];                /* T-cycles until the next step */
static uint8_t  apu_pos[4];                  /* duty step / wave sample index */
static uint16_t apu_lfsr;                    /* noise shift register */
static uint8_t  apu_sw_timer, apu_sw_period;
static uint8_t  apu_sw_neg_used;             /* subtract calc since trigger */
static uint8_t  apu_sw_enabled;              /* set only at trigger */
static uint16_t apu_sw_shadow;
static uint64_t apu_step_cycle;              /* absolute cycle of the step being made */
static uint64_t wave_last_fetch;             /* absolute cycle of the last ch3 fetch */
static uint8_t  wave_fetch_seen;

/* ---- APU: channel clocks, frame sequencer, mixer ----
 * Register names below use their Pan Docs offsets from FF00. */
static uint16_t apu_freq(int ch) {
    if (ch == 0) return (uint16_t)(io[0x13] | ((io[0x14] & 7u) << 8));
    if (ch == 1) return (uint16_t)(io[0x18] | ((io[0x19] & 7u) << 8));
    if (ch == 2) return (uint16_t)(io[0x1D] | ((io[0x1E] & 7u) << 8));
    return 0;
}

static uint32_t apu_period(int ch) {
    uint32_t f;
    if (ch == 3) {
        static const uint16_t divs[8] = { 8, 16, 32, 48, 64, 80, 96, 112 };
        uint32_t d = divs[io[0x22] & 7u] << ((io[0x22] >> 4) & 0x0Fu);
        return 16u * d;
    }
    f = apu_freq(ch);
    if (ch == 2) return 2u * (2048u - f);        /* wave: 32 steps/period */
    return 4u * (2048u - f);                     /* square: 8 steps/period */
}

/* Envelope tick (64 Hz). */
static void apu_env_clock(int ch) {
    uint8_t nrx2;
    if (ch == 2) return;                         /* wave channel has none */
    nrx2 = (ch == 0) ? io[0x12] : (ch == 1) ? io[0x17] : io[0x22];
    if ((nrx2 & 7u) == 0) return;
    if (apu_envt[ch]) apu_envt[ch]--;
    if (apu_envt[ch] == 0) {
        apu_envt[ch] = (uint8_t)(nrx2 & 7u);
        if (nrx2 & 0x08u) { if (apu_vol[ch] < 15u) apu_vol[ch]++; }
        else              { if (apu_vol[ch] > 0u)  apu_vol[ch]--; }
    }
}

/* Length tick (256 Hz, frame sequencer steps 0/2/4/6). */
static void apu_len_clock(int ch) {
    uint8_t en;
    if (ch == 0)      en = (uint8_t)((io[0x14] >> 6) & 1u);
    else if (ch == 1) en = (uint8_t)((io[0x19] >> 6) & 1u);
    else if (ch == 2) en = (uint8_t)((io[0x1E] >> 6) & 1u);
    else              en = (uint8_t)((io[0x23] >> 6) & 1u);
    if (en && apu_len[ch]) {
        apu_len[ch]--;
        if (apu_len[ch] == 0) apu_on[ch] = 0;
    }
}

/* Channel 1 frequency sweep (128 Hz, steps 2/6). */
static uint16_t apu_sweep_next(void) {
    uint16_t delta = (uint16_t)(apu_sw_shadow >> (io[0x10] & 7u));
    if (io[0x10] & 0x08u) {
        apu_sw_neg_used = 1;                     /* subtract-mode calculation */
        return (uint16_t)(apu_sw_shadow - delta);
    }
    return (uint16_t)(apu_sw_shadow + delta);
}

static void apu_sweep_clock(void) {
    uint16_t nf;
    uint8_t period = (uint8_t)((io[0x10] >> 4) & 7u);
    if (!apu_sw_enabled) return;                 /* only a trigger enables it */
    if (apu_sw_timer) apu_sw_timer--;
    if (apu_sw_timer) return;
    apu_sw_timer = period ? period : 8u;         /* period 0 reloads with 8 */
    if (!period) return;                         /* but never calculates */
    nf = apu_sweep_next();
    if (nf > 2047u) { apu_on[0] = 0; return; }
    if ((io[0x10] & 7u) == 0) return;            /* shift 0: no write-back */
    apu_sw_shadow = nf;
    io[0x13] = (uint8_t)(nf & 0xFFu);
    io[0x14] = (uint8_t)((io[0x14] & 0xF8u) | (nf >> 8));
    if (apu_sweep_next() > 2047u) apu_on[0] = 0;
}

static void apu_fs_clock(void) {
    uint8_t s = apu_fs_step;
    int ch;
    if ((s & 1u) == 0) {                         /* steps 0,2,4,6 */
        for (ch = 0; ch < 4; ch++) apu_len_clock(ch);
    }
    if (s == 2 || s == 6) apu_sweep_clock();
    if (s == 7) for (ch = 0; ch < 4; ch++) apu_env_clock(ch);
    apu_fs_step = (uint8_t)((s + 1u) & 7u);
}

static void apu_step(int ch) {
    if (ch == 3) {
        uint16_t bit = (uint16_t)((apu_lfsr ^ (apu_lfsr >> 1)) & 1u);
        apu_lfsr = (uint16_t)((apu_lfsr >> 1) | (bit << 14));
        if (io[0x22] & 0x08u) {
            apu_lfsr = (uint16_t)((apu_lfsr & ~(1u << 6)) | (bit << 6));
        }
    } else if (ch == 2) {
        apu_pos[2] = (uint8_t)((apu_pos[2] + 1u) & 31u);
        wave_last_fetch = apu_step_cycle;    /* byte fetch cycle, for wave RAM */
        wave_fetch_seen = 1;
    } else                apu_pos[ch] = (uint8_t)((apu_pos[ch] + 1u) & 7u);
}

static void apu_clock(uint32_t cycles) {
    int ch;
    uint32_t rem;
    uint64_t base = gb_cyc - (uint64_t)cycles;
    for (ch = 0; ch < 4; ch++) {
        uint32_t per;
        if (!apu_on[ch] || !apu_dac[ch]) continue;
        per = apu_period(ch);
        if (per == 0) per = 4;
        rem = cycles;
        while (rem >= apu_timer[ch]) {
            rem -= apu_timer[ch];
            apu_timer[ch] = per;
            apu_step_cycle = base + (uint64_t)(cycles - rem);
            apu_step(ch);
        }
        apu_timer[ch] -= rem;
    }
}

/* Channel outputs: signed so silence is 0 and the mix has no DC step. */
static int apu_square_out(int ch) {
    static const uint8_t duty[4] = { 0x01, 0x81, 0x87, 0x7E };  /* 12.5/25/50/75% */
    uint8_t d;
    if (!apu_on[ch] || !apu_dac[ch]) return 0;
    d = (ch == 0) ? (uint8_t)(io[0x11] >> 6) : (uint8_t)(io[0x16] >> 6);
    if ((duty[d] >> apu_pos[ch]) & 1u) return (int)apu_vol[ch];
    return -(int)apu_vol[ch];
}

static int apu_wave_out(void) {
    uint8_t s, lvl;
    if (!apu_on[2] || !apu_dac[2]) return 0;
    s = apu_wave[apu_pos[2] >> 1];
    s = (apu_pos[2] & 1u) ? (uint8_t)(s & 0x0Fu) : (uint8_t)(s >> 4);
    lvl = (uint8_t)((io[0x1C] >> 5) & 3u);
    if (lvl == 0) return 0;                      /* muted */
    lvl--;                                       /* 0 = 100%, 1 = 50%, 2 = 25% */
    s = (uint8_t)(s >> lvl);
    return ((int)s - (8 >> lvl)) * 2;            /* centre on zero, scale by level */
}

static int apu_noise_out(void) {
    if (!apu_on[3] || !apu_dac[3]) return 0;
    if (apu_lfsr & 1u) return -(int)apu_vol[3];
    return (int)apu_vol[3];
}

static void apu_emit(void) {
    int ch, o, l = 0, r = 0;
    if (io[0x26] & 0x80u) {
        for (ch = 0; ch < 4; ch++) {
            if (ch < 2)      o = apu_square_out(ch);
            else if (ch == 2) o = apu_wave_out();
            else             o = apu_noise_out();
            if (io[0x25] & (1u << ch))        r += o;  /* NR51 low: right */
            if (io[0x25] & (0x10u << ch))     l += o;  /* NR51 high: left */
        }
        l *= (int)(((io[0x24] >> 4) & 7u) + 1u);
        r *= (int)((io[0x24] & 7u) + 1u);
    }
    l *= 40; r *= 40;                            /* |max| = 4*15*8*40 = 19200 */
    if (l > apu_peak) apu_peak = l;
    if (-l > apu_peak) apu_peak = -l;
    if (r > apu_peak) apu_peak = r;
    if (-r > apu_peak) apu_peak = -r;
    apu_ring[(apu_ring_w & (APU_RING_FRAMES - 1u)) * 2u]     = (int16_t)l;
    apu_ring[(apu_ring_w & (APU_RING_FRAMES - 1u)) * 2u + 1u] = (int16_t)r;
    apu_ring_w++;
    if (apu_ring_w - apu_ring_r > APU_RING_FRAMES)   /* producer overran consumer */
        apu_ring_r = apu_ring_w - APU_RING_FRAMES;
    apu_hash ^= (uint16_t)l; apu_hash *= 0x100000001b3ULL;
    apu_hash ^= (uint16_t)r; apu_hash *= 0x100000001b3ULL;
    apu_nsamples++;
}

static void apu_advance(uint32_t cycles) {
    apu_clock(cycles);
    apu_smp_acc += cycles << 16;
    while (apu_smp_acc >= apu_smp_period) {
        apu_smp_acc -= apu_smp_period;
        apu_emit();
    }
}

static void apu_trigger(int ch);

/* Full length: 64 for square/noise, 256 for wave. */
static uint16_t apu_full_len(int ch) { return (ch == 2) ? 256u : 64u; }

/* NRx4 write: bit 6 is length enable, bit 7 trigger. On DMG, raising the
 * enable bit during the first half of a length period clocks the counter once
 * immediately (blargg's 03-trigger). */
static void apu_nr4_write(int ch, uint8_t v) {
    static const uint8_t offs[4] = { 0x14, 0x19, 0x1E, 0x23 };
    uint8_t off = offs[ch];
    uint8_t old_en = (uint8_t)((io[off] >> 6) & 1u);
    uint8_t new_en = (uint8_t)((v >> 6) & 1u);
    if ((apu_fs_step & 1u) && new_en && !old_en && apu_len[ch] > 0) {
        apu_len[ch]--;
        if (apu_len[ch] == 0 && !(v & 0x80u)) apu_on[ch] = 0;
    }
    io[off] = (uint8_t)(v & 0xC7u);
    if (v & 0x80u) apu_trigger(ch);
}

/* Trigger handlers. Length reload rule: a zero counter becomes 64 first. */
static void apu_trigger(int ch) {
    if (ch == 0) {
        uint16_t f = apu_freq(0);
        apu_on[0] = 1;
        if (apu_len[0] == 0)
            apu_len[0] = (uint16_t)(((apu_fs_step & 1u) && (io[0x14] & 0x40u))
                                    ? apu_full_len(0) - 1u : apu_full_len(0));
        apu_timer[0] = 4u * (2048u - f);
        apu_pos[0] = 0;
        apu_vol[0] = (uint8_t)(io[0x12] >> 4);
        apu_envt[0] = (uint8_t)(io[0x12] & 7u);
        apu_dac[0] = (uint8_t)((io[0x12] & 0xF8u) != 0);
        if (!apu_dac[0]) apu_on[0] = 0;
        apu_sw_shadow = f;
        apu_sw_neg_used = 0;
        apu_sw_enabled = (uint8_t)(((io[0x10] & 0x70u) || (io[0x10] & 7u)) ? 1 : 0);
        apu_sw_period = (uint8_t)((io[0x10] >> 4) & 7u);
        apu_sw_timer = apu_sw_period ? apu_sw_period : 8u;
        if (io[0x10] & 7u) { if (apu_sweep_next() > 2047u) apu_on[0] = 0; }
    } else if (ch == 1) {
        uint16_t f = apu_freq(1);
        apu_on[1] = 1;
        if (apu_len[1] == 0)
            apu_len[1] = (uint16_t)(((apu_fs_step & 1u) && (io[0x19] & 0x40u))
                                    ? apu_full_len(1) - 1u : apu_full_len(1));
        apu_timer[1] = 4u * (2048u - f);
        apu_pos[1] = 0;
        apu_vol[1] = (uint8_t)(io[0x17] >> 4);
        apu_envt[1] = (uint8_t)(io[0x17] & 7u);
        apu_dac[1] = (uint8_t)((io[0x17] & 0xF8u) != 0);
        if (!apu_dac[1]) apu_on[1] = 0;
    } else if (ch == 2) {
        uint16_t f = apu_freq(2);
        /* DMG quirk: retriggering while a sample byte is being fetched
         * corrupts the first wave RAM bytes (Pan Docs "Obscure Behavior").
         * The fetch is two T-cycles away at the trigger write. */
        if (apu_on[2] && apu_dac[2] && apu_timer[2] == 2u) {
            uint8_t wp = (uint8_t)((apu_pos[2] + 1u) & 31u);
            uint8_t byte = apu_wave[wp >> 1];
            if ((wp >> 3) == 0u) apu_wave[0] = byte;
            else {
                uint8_t src = (uint8_t)((wp >> 1) & 12u);
                uint8_t k;
                for (k = 0; k < 4u; k++) apu_wave[k] = apu_wave[src + k];
            }
        }
        apu_on[2] = 1;
        if (apu_len[2] == 0)
            apu_len[2] = (uint16_t)(((apu_fs_step & 1u) && (io[0x1E] & 0x40u))
                                    ? apu_full_len(2) - 1u : apu_full_len(2));
        apu_timer[2] = 2u * (2048u - f) + 6u;   /* first fetch is delayed */
        apu_pos[2] = 0;
        apu_dac[2] = (uint8_t)((io[0x1A] & 0x80u) != 0);
        if (!apu_dac[2]) apu_on[2] = 0;
    } else {
        apu_on[3] = 1;
        if (apu_len[3] == 0)
            apu_len[3] = (uint16_t)(((apu_fs_step & 1u) && (io[0x23] & 0x40u))
                                    ? apu_full_len(3) - 1u : apu_full_len(3));
        { /* noise period = 16 * (divisor << shift), divisor 8/16/.../112 */
            static const uint16_t divs[8] = { 8, 16, 32, 48, 64, 80, 96, 112 };
            uint32_t d = divs[io[0x22] & 7u];
            if (d == 0) d = 8;
            apu_timer[3] = 16u * (d << ((io[0x22] >> 4) & 0x0Fu));
        }
        apu_lfsr = 0x7FFFu;
        apu_vol[3] = (uint8_t)(io[0x21] >> 4);
        apu_envt[3] = (uint8_t)(io[0x21] & 7u);
        apu_dac[3] = (uint8_t)((io[0x21] & 0xF8u) != 0);
        if (!apu_dac[3]) apu_on[3] = 0;
    }
}

/* DMG wave-RAM conflict: while channel 3 is playing, a CPU access only
 * reaches the array when it lands on the fetch cycle; otherwise reads return
 * 0xFF and writes are ignored. When it does coincide the access is redirected
 * to the byte the channel is currently playing. */
static int wave_ram_conflict(void) {
    if (!apu_on[2] || !apu_dac[2]) return 0;
    /* Exact-cycle match: the DMG lets the CPU through only when its access
     * lands on the cycle the wave channel fetches its sample. */
    return wave_fetch_seen && gb_cyc == wave_last_fetch;
}

/* APU register access. io[] holds masked writer state; reads add the
 * read-only bits hardware forces. */
static uint8_t apu_read_reg(uint16_t a) {
    uint8_t i = (uint8_t)(a - 0xFF00u);
    static const uint8_t rd_or[0x16] = {
        0x80, 0x3F, 0x00, 0xFF, 0xBF, 0xFF, 0x3F, 0x00, 0xFF, 0xBF,
        0x7F, 0xFF, 0x9F, 0xFF, 0xBF, 0xFF, 0xFF, 0x00, 0x00, 0xBF,
        0x00, 0x00
    };
    if (i >= 0x30u && i <= 0x3Fu) {
        if (apu_on[2] && apu_dac[2]) {
            if (wave_ram_conflict()) return apu_wave[apu_pos[2] >> 1];
            return 0xFFu;
        }
        return apu_wave[i - 0x30u];
    }
    if (i == 0x26u) {
        uint8_t st = 0;
        if (apu_on[0]) st |= 1u;
        if (apu_on[1]) st |= 2u;
        if (apu_on[2]) st |= 4u;
        if (apu_on[3]) st |= 8u;
        return (uint8_t)(0x70u | (io[0x26] & 0x80u) | st);
    }
    if (i > 0x26u) return 0xFFu;
    if (i == 0x11u || i == 0x16u)               /* duty readable, length not */
        return (uint8_t)((io[i] & 0xC0u) | 0x3Fu);
    return (uint8_t)(io[i] | rd_or[i - 0x10u]);
}

static void apu_write_reg(uint16_t a, uint8_t v) {
    uint8_t i = (uint8_t)(a - 0xFF00u);
    if (i >= 0x30u && i <= 0x3Fu) {
        if (apu_on[2] && apu_dac[2]) {
            if (wave_ram_conflict()) apu_wave[apu_pos[2] >> 1] = v;
            return;                              /* else ignored on DMG */
        }
        apu_wave[i - 0x30u] = v;
        return;
    }
    if (i == 0x26u) {
        if (v & 0x80u) {
            if (!(io[0x26] & 0x80u)) apu_fs_step = 0;   /* power-up restarts FS */
            io[0x26] = 0x80u;
            return;
        }
        io[0x26] = 0;                            /* power off clears the file */
        { int k; for (k = 0x10; k <= 0x25; k++) io[k] = 0; }
        { int k; for (k = 0; k < 4; k++) {
            apu_on[k] = 0; apu_dac[k] = 0;
            apu_vol[k] = 0; apu_envt[k] = 0; apu_pos[k] = 0; } }
        /* DMG: the length counters survive (blargg 08/11). */
        apu_sw_enabled = 0;
        return;
    }
    if (i > 0x26u) return;                       /* FF27-FF2F unused */
    if (!(io[0x26] & 0x80u)) {                   /* DMG: only length loads work */
        if (i == 0x11u) apu_len[0] = (uint16_t)(64u - (v & 0x3Fu));
        else if (i == 0x16u) apu_len[1] = (uint16_t)(64u - (v & 0x3Fu));
        else if (i == 0x1Bu) apu_len[2] = (uint16_t)(256u - v);
        else if (i == 0x20u) apu_len[3] = (uint16_t)(64u - (v & 0x3Fu));
        return;
    }
    switch (i) {
    case 0x10:
        /* Pan Docs: clearing the direction bit after at least one subtraction
         * calculation since the last trigger disables CH1 immediately. */
        if ((io[0x10] & 0x08u) && !(v & 0x08u) && apu_sw_neg_used)
            apu_on[0] = 0;
        io[0x10] = (uint8_t)(v & 0x7Fu);
        return;
    case 0x11: io[0x11] = v;
               apu_len[0] = (uint8_t)(64u - (v & 0x3Fu)); return;
    case 0x12: io[0x12] = v; apu_dac[0] = (uint8_t)((v & 0xF8u) != 0);
               if (!apu_dac[0]) apu_on[0] = 0; return;
    case 0x13: io[0x13] = v; return;
    case 0x14: apu_nr4_write(0, v); return;
    case 0x16: io[0x16] = v;
               apu_len[1] = (uint8_t)(64u - (v & 0x3Fu)); return;
    case 0x17: io[0x17] = v; apu_dac[1] = (uint8_t)((v & 0xF8u) != 0);
               if (!apu_dac[1]) apu_on[1] = 0; return;
    case 0x18: io[0x18] = v; return;
    case 0x19: apu_nr4_write(1, v); return;
    case 0x1A: io[0x1A] = (uint8_t)(v & 0x80u);
               apu_dac[2] = (uint8_t)((v & 0x80u) != 0);
               if (!apu_dac[2]) apu_on[2] = 0; return;
    case 0x1B: io[0x1B] = v;
               apu_len[2] = (uint16_t)(256u - v); return;
    case 0x1C: io[0x1C] = (uint8_t)(v & 0x60u); return;
    case 0x1D: io[0x1D] = v; return;
    case 0x1E: apu_nr4_write(2, v); return;
    case 0x20: io[0x20] = v;
               apu_len[3] = (uint8_t)(64u - (v & 0x3Fu)); return;
    case 0x21: io[0x21] = v; apu_dac[3] = (uint8_t)((v & 0xF8u) != 0);
               if (!apu_dac[3]) apu_on[3] = 0; return;
    case 0x22: io[0x22] = v; return;
    case 0x23: apu_nr4_write(3, v); return;
    case 0x24: io[0x24] = v; return;
    case 0x25: io[0x25] = v; return;
    default:   io[i] = v; return;
    }
}

static void apu_reset(void) {
    int k;
    for (k = 0; k < 16; k++) apu_wave[k] = 0;
    for (k = 0; k < 0x17; k++) io[0x10 + k] = 0;
    for (k = 0; k < 4; k++) {
        apu_on[k] = 0; apu_dac[k] = 0; apu_len[k] = 0;
        apu_vol[k] = 0; apu_envt[k] = 0; apu_pos[k] = 0; apu_timer[k] = 4;
    }
    io[0x26] = 0x80u;                            /* post-boot: powered */
    apu_fs_step = 0;
    apu_smp_acc = 0;
    apu_smp_period = 6233059u;                   /* (4194304<<16)/44100 */
    apu_ring_w = apu_ring_r = 0;
    apu_hash = 0xcbf29ce484222325ULL;
    apu_nsamples = 0;
    apu_peak = 0;
    apu_lfsr = 0x7FFFu;
    apu_sw_timer = apu_sw_period = 0; apu_sw_neg_used = 0; apu_sw_enabled = 0;
    wave_last_fetch = 0; wave_fetch_seen = 0; apu_step_cycle = 0;
    apu_sw_shadow = 0;
}

/* Cart-facing: drain generated stereo samples (0 if the ring ran dry). */
static int gb_audio_render(int16_t *out, int frames) {
    int n = 0;
    while (n < frames && apu_ring_r != apu_ring_w) {
        uint32_t i = (apu_ring_r & (APU_RING_FRAMES - 1u)) * 2u;
        out[n * 2]     = apu_ring[i];
        out[n * 2 + 1] = apu_ring[i + 1];
        apu_ring_r++;
        n++;
    }
    return n;
}


/* window internal line resets when LY wraps */
/* ---- MBC3 RTC (emulated time) ---- */
static void rtc_latch(uint8_t v) {
    if (!rtc_latch_prev && (v & 1u)) {           /* 0 -> 1 transition */
        rtc_ls = rtc_s; rtc_lm = rtc_m; rtc_lh = rtc_h;
        rtc_ldl = rtc_dl; rtc_ldh = (uint8_t)(rtc_dh & 0xC1u);
    }
    rtc_latch_prev = (uint8_t)(v & 1u);
}

static uint8_t rtc_read_reg(uint8_t r) {
    if (r == 8u)  return rtc_ls;
    if (r == 9u)  return rtc_lm;
    if (r == 10u) return rtc_lh;
    if (r == 11u) return rtc_ldl;
    if (r == 12u) return (uint8_t)(rtc_ldh & 0xC1u);
    return 0xFFu;
}

static void rtc_write_reg(uint8_t r, uint8_t v) {
    if (r == 8u)       rtc_s = v;
    else if (r == 9u)  rtc_m = v;
    else if (r == 10u) rtc_h = v;
    else if (r == 11u) { rtc_dl = v; rtc_dh = (uint8_t)(rtc_dh & 0x7Eu); }
    else if (r == 12u) {
        /* bit 0 = day bit 8, bit 6 = halt; carry (bit 7) is read-only and
         * is cleared when the day counter is written. */
        rtc_dh = (uint8_t)(v & 0x41u);
    }
}

static void rtc_tick(uint32_t cycles) {
    if (rtc_dh & 0x40u) return;                  /* halted */
    rtc_frac += cycles;
    while (rtc_frac >= 4194304u) {
        rtc_frac -= 4194304u;
        if (++rtc_s >= 60u) {
            rtc_s = 0;
            if (++rtc_m >= 60u) {
                rtc_m = 0;
                if (++rtc_h >= 24u) {
                    uint16_t d;
                    rtc_h = 0;
                    d = (uint16_t)((rtc_dl | ((rtc_dh & 1u) << 8)) + 1u);
                    d &= 0x1FFu;
                    rtc_dl = (uint8_t)(d & 0xFFu);
                    rtc_dh = (uint8_t)((rtc_dh & 0x7Eu) | ((d >> 8) & 1u));
                    if (d == 0) rtc_dh |= 0x80u;      /* day counter carry */
                }
            }
        }
    }
}

/* ---- timer ---- */
static uint16_t divCnt;                      /* ticks every T-cycle; DIV = high byte */
static uint8_t  tima, tma;
static uint16_t tacAcc;                      /* accumulated T-cycles inside the period */
static uint8_t  timaReload;                  /* pending reload delay (T-cycles) */
static const uint16_t tacPeriod[4] = { 1024, 16, 64, 256 };

/* ---- serial capture ---- */
static char     gb_serial[8192];
static uint16_t serialTimer;                 /* T-cycles until transfer completes */
static uint32_t gb_serial_len;


/* ---- 8-bit register pointer table (index 6 = (HL), built at reset:
 * file-scope initialisation with data addresses is not a CFabric feature,
 * function-address tables are) ---- */
static uint8_t *regp[8];

static uint8_t mem_read8(uint16_t a);
static void    mem_write8(uint16_t a, uint8_t v);
static uint8_t gb_base_cycles(uint16_t op);

/* T-cycles already consumed inside the current instruction. Every memory
 * access is an M-cycle: tick four T-cycles, then sample. This is what makes
 * blargg's mem_timing see reads/writes on the right side of a timer edge. */
static uint32_t s_cyc;
static void cpu_tick(uint32_t n) { s_cyc += n; gb_cyc += n; gb_tick(n); }
static uint8_t gb_read8(uint16_t a) { cpu_tick(4); return mem_read8(a); }
static void gb_write8(uint16_t a, uint8_t v) { cpu_tick(4); mem_write8(a, v); }

static uint16_t pair_get(int i) {
    if (i == 0) return (uint16_t)((rB << 8) | rC);
    if (i == 1) return (uint16_t)((rD << 8) | rE);
    if (i == 2) return (uint16_t)((rH << 8) | rL);
    return rSP;
}
static void pair_set(int i, uint16_t v) {
    if (i == 0) { rB = (uint8_t)(v >> 8); rC = (uint8_t)v; }
    else if (i == 1) { rD = (uint8_t)(v >> 8); rE = (uint8_t)v; }
    else if (i == 2) { rH = (uint8_t)(v >> 8); rL = (uint8_t)v; }
    else rSP = v;
}

static uint8_t reg8(int i) {
    if (i == 6) return gb_read8((uint16_t)((rH << 8) | rL));
    return *regp[i];
}
static void reg8_set(int i, uint8_t v) {
    if (i == 6) gb_write8((uint16_t)((rH << 8) | rL), v);
    else *regp[i] = v;
}

static uint8_t fetch8(void) {
    uint8_t v = gb_read8(rPC);
    rPC++;
    return v;
}
static uint16_t fetch16(void) {
    uint16_t lo = fetch8(), hi = fetch8();
    return (uint16_t)(lo | ((uint16_t)hi << 8));
}
static void push16(uint16_t v) {
    rSP--;
    gb_write8(rSP, (uint8_t)(v >> 8));
    rSP--;
    gb_write8(rSP, (uint8_t)v);
}
static uint16_t pop16(void) {
    uint16_t lo = gb_read8(rSP), hi = gb_read8((uint16_t)(rSP + 1));
    rSP += 2;
    return (uint16_t)(lo | ((uint16_t)hi << 8));
}

/* cond code: 0 NZ, 1 Z, 2 NC, 3 C — bit1 picks the flag, bit0 the polarity
 * (bit0=0 tests the flag CLEAR: NZ/NC; bit0=1 tests it SET: Z/C). */
static uint8_t cond(int t) {
    uint8_t set = (t & 2) ? (rF & GF_C) : (rF & GF_Z);
    return (t & 1) ? (uint8_t)(set != 0) : (uint8_t)(set == 0);
}

/* ---- ALU ---- */
static void alu(int fam, uint8_t v) {
    uint8_t a = rA;
    uint32_t res;
    uint8_t F = 0;
    if (fam == 0) {                                    /* ADD */
        res = (uint32_t)a + v;
        if ((res & 0xFFu) == 0) F |= GF_Z;
        if (((a & 0xFu) + (v & 0xFu)) > 0xF) F |= GF_H;
        if (res > 0xFFu) F |= GF_C;
        rA = (uint8_t)res;
    } else if (fam == 1) {                             /* ADC */
        uint8_t c = (rF & GF_C) ? 1u : 0u;
        res = (uint32_t)a + v + c;
        if ((res & 0xFFu) == 0) F |= GF_Z;
        if (((a & 0xFu) + (v & 0xFu) + c) > 0xF) F |= GF_H;
        if (res > 0xFFu) F |= GF_C;
        rA = (uint8_t)res;
    } else if (fam == 2) {                             /* SUB */
        res = (uint32_t)a - v;
        F |= GF_N;
        if ((res & 0xFFu) == 0) F |= GF_Z;
        if (((a & 0xFu) - (v & 0xFu)) > 0xF) F |= GF_H;
        if (a < v) F |= GF_C;
        rA = (uint8_t)res;
    } else if (fam == 3) {                             /* SBC */
        uint8_t c = (rF & GF_C) ? 1u : 0u;
        res = (uint32_t)a - (uint32_t)v - c;
        F |= GF_N;
        if ((res & 0xFFu) == 0) F |= GF_Z;
        if (((a & 0xFu) - (v & 0xFu) - c) > 0xF) F |= GF_H;
        if (res > 0xFFFFu) F |= GF_C;
        rA = (uint8_t)res;
    } else if (fam == 4) {                             /* AND */
        rA = (uint8_t)(a & v);
        F = (uint8_t)((rA == 0 ? GF_Z : 0) | GF_H);
    } else if (fam == 5) {                             /* XOR */
        rA = (uint8_t)(a ^ v);
        F = (rA == 0 ? GF_Z : 0);
    } else if (fam == 6) {                             /* OR */
        rA = (uint8_t)(a | v);
        F = (rA == 0 ? GF_Z : 0);
    } else {                                           /* CP */
        res = (uint32_t)a - v;
        F |= GF_N;
        if ((res & 0xFFu) == 0) F |= GF_Z;
        if (((a & 0xFu) - (v & 0xFu)) > 0xF) F |= GF_H;
        if (a < v) F |= GF_C;
    }
    rF = F;
}

static uint8_t extraCyc;

/* ---- opcode functions (families key off curOp) ---- */
static void op_halt(void)   { rHalted = 1; }
static void op_stop(void)   { rHalted = 1; }
static void op_nop(void)    { }
static void op_ld_rr(void)  { reg8_set((int)((curOp >> 3) & 7), reg8((int)(curOp & 7))); }
static void op_ld_r_imm(void) { uint8_t v = fetch8(); reg8_set((int)((curOp >> 3) & 7), v); }

static void op_ld_rp_imm(void) { uint16_t v = fetch16(); pair_set((int)((curOp >> 4) & 3), v); }

static void op_inc_r(void) {
    int i = (int)((curOp >> 3) & 7);
    uint8_t v = reg8(i), res = (uint8_t)(v + 1);
    uint8_t F = (uint8_t)(rF & GF_C);
    if (res == 0) F |= GF_Z;
    if ((v & 0xFu) == 0xF) F |= GF_H;
    reg8_set(i, res);
    rF = F;
}
static void op_dec_r(void) {
    int i = (int)((curOp >> 3) & 7);
    uint8_t v = reg8(i), res = (uint8_t)(v - 1);
    uint8_t F = (uint8_t)((rF & GF_C) | GF_N);
    if (res == 0) F |= GF_Z;
    if ((v & 0xFu) == 0) F |= GF_H;
    reg8_set(i, res);
    rF = F;
}
static void op_inc_rp(void) { int i = (int)((curOp >> 4) & 3); pair_set(i, (uint16_t)(pair_get(i) + 1)); }
static void op_dec_rp(void) { int i = (int)((curOp >> 4) & 3); pair_set(i, (uint16_t)(pair_get(i) - 1)); }

static void op_alu_r(void)  { alu((int)((curOp >> 3) & 7), reg8((int)(curOp & 7))); }
static void op_alu_imm(void) { uint8_t v = fetch8(); alu((int)((curOp >> 3) & 7), v); }

static void op_add_hl_rp(void) {
    int i = (int)((curOp >> 4) & 3);
    uint16_t hl = (uint16_t)((rH << 8) | rL), v = pair_get(i);
    uint32_t res = (uint32_t)hl + v;
    uint8_t F = (uint8_t)(rF & GF_Z);
    if (((hl & 0xFFFu) + (v & 0xFFFu)) > 0xFFFu) F |= GF_H;
    if (res > 0xFFFFu) F |= GF_C;
    rH = (uint8_t)(res >> 8);
    rL = (uint8_t)res;
    rF = F;
}

static void op_rlca(void) {
    uint8_t c = (uint8_t)((rA >> 7) & 1u);
    rA = (uint8_t)((rA << 1) | c);
    rF = c ? GF_C : 0;
}
static void op_rrca(void) {
    uint8_t c = (uint8_t)(rA & 1u);
    rA = (uint8_t)((rA >> 1) | (uint8_t)(c << 7));
    rF = c ? GF_C : 0;
}
static void op_rla(void) {
    uint8_t c = (uint8_t)((rA >> 7) & 1u);
    rA = (uint8_t)((rA << 1) | (uint8_t)((rF & GF_C) ? 1u : 0u));
    rF = c ? GF_C : 0;
}
static void op_rra(void) {
    uint8_t c = (uint8_t)(rA & 1u);
    rA = (uint8_t)((rA >> 1) | (uint8_t)((rF & GF_C) ? 0x80u : 0u));
    rF = c ? GF_C : 0;
}

static void op_daa(void) {
    uint8_t a = rA;
    if (!(rF & GF_N)) {
        if ((rF & GF_C) || a > 0x99) { a += 0x60; rF |= GF_C; }
        if ((rF & GF_H) || (a & 0xFu) > 9) a += 0x06;
    } else {
        if (rF & GF_C) a -= 0x60;
        if (rF & GF_H) a -= 0x06;
    }
    rA = a;
    rF = (uint8_t)((rF & (GF_N | GF_C)) | (rA == 0 ? GF_Z : 0));  /* N kept, H cleared */
}
static void op_cpl(void) { rA = (uint8_t)(~rA); rF = (uint8_t)(rF | GF_N | GF_H); }
static void op_scf(void) { rF = (uint8_t)((rF & GF_Z) | GF_C); }
static void op_ccf(void) { rF = (uint8_t)((rF & GF_Z) | ((rF & GF_C) ? 0u : GF_C)); }

static void op_jr(void)   { int8_t o = (int8_t)fetch8(); rPC = (uint16_t)(rPC + o); }
static void op_jr_cc(void) {
    int8_t o = (int8_t)fetch8();
    if (cond((curOp >> 3) & 3)) { rPC = (uint16_t)(rPC + o); extraCyc += 4; }
}
static void op_jp(void)   { rPC = fetch16(); }
static void op_jp_cc(void) {
    uint16_t a = fetch16();
    if (cond((curOp >> 3) & 3)) { rPC = a; extraCyc += 4; }
}
static void op_jp_hl(void) { rPC = (uint16_t)((rH << 8) | rL); }
static void op_call(void)  { uint16_t a = fetch16(); push16(rPC); rPC = a; }
static void op_call_cc(void) {
    uint16_t a = fetch16();
    if (cond((curOp >> 3) & 3)) { push16(rPC); rPC = a; extraCyc += 12; }
}
static void op_ret(void)   { rPC = pop16(); }
static void op_ret_cc(void) {
    if (cond((curOp >> 3) & 3)) { rPC = pop16(); extraCyc += 12; }
}
static void op_reti(void)  { rPC = pop16(); rIME = 1; }
static void op_rst(void)   { push16(rPC); rPC = (uint16_t)(curOp & 0x38); }
static void op_push(void) {
    int i = (int)((curOp >> 4) & 3);
    /* (op>>4)&3 indexes BC,DE,HL,AF for push/pop -- pair_get(3) is SP! */
    uint16_t v = (i == 3) ? (uint16_t)((rA << 8) | rF) : pair_get(i);
    push16(v);
}
static void op_pop(void) {
    uint16_t v = pop16();
    int i = (int)((curOp >> 4) & 3);
    if (i == 3) { rA = (uint8_t)(v >> 8); rF = (uint8_t)(v & 0xF0); }  /* AF: low nibble of F is 0 */
    else pair_set(i, v);
}

static void op_ld_hli_a(void) {
    uint16_t hl = (uint16_t)((rH << 8) | rL);
    gb_write8(hl, rA);
    hl++;
    rH = (uint8_t)(hl >> 8);
    rL = (uint8_t)hl;
}
static void op_ld_hld_a(void) {
    uint16_t hl = (uint16_t)((rH << 8) | rL);
    gb_write8(hl, rA);
    hl--;
    rH = (uint8_t)(hl >> 8);
    rL = (uint8_t)hl;
}
static void op_ld_a_hli(void) {
    uint16_t hl = (uint16_t)((rH << 8) | rL);
    rA = gb_read8(hl);
    hl++;
    rH = (uint8_t)(hl >> 8);
    rL = (uint8_t)hl;
}
static void op_ld_a_hld(void) {
    uint16_t hl = (uint16_t)((rH << 8) | rL);
    rA = gb_read8(hl);
    hl--;
    rH = (uint8_t)(hl >> 8);
    rL = (uint8_t)hl;
}

static void op_ldh_n_a(void) { uint8_t n = fetch8(); gb_write8((uint16_t)(0xFF00u + n), rA); }
static void op_ldh_a_n(void) { uint8_t n = fetch8(); rA = gb_read8((uint16_t)(0xFF00u + n)); }
static void op_ldh_c_a(void) { gb_write8((uint16_t)(0xFF00u + rC), rA); }
static void op_ldh_a_c(void) { rA = gb_read8((uint16_t)(0xFF00u + rC)); }

static void op_add_sp_e8(void) {
    int8_t e = (int8_t)fetch8();
    uint32_t res = (uint32_t)rSP + (uint32_t)(int32_t)e;
    uint8_t F = 0;
    if (((rSP & 0xFu) + ((uint8_t)e & 0xFu)) > 0xF) F |= GF_H;
    if (((rSP & 0xFFu) + ((uint8_t)e & 0xFFu)) > 0xFF) F |= GF_C;   /* low-byte carry */
    rSP = (uint16_t)res;
    rF = F;
}
static void op_ld_hl_sp_e8(void) {
    int8_t e = (int8_t)fetch8();
    uint32_t res = (uint32_t)rSP + (uint32_t)(int32_t)e;
    uint8_t F = 0;
    if (((rSP & 0xFu) + ((uint8_t)e & 0xFu)) > 0xF) F |= GF_H;
    if (((rSP & 0xFFu) + ((uint8_t)e & 0xFFu)) > 0xFF) F |= GF_C;   /* low-byte carry */
    rH = (uint8_t)(res >> 8);
    rL = (uint8_t)res;
    rF = F;
}
static void op_ld_sp_hl(void) { rSP = (uint16_t)((rH << 8) | rL); }
static void op_di(void) { rIME = 0; imePend = 0; }
static void op_ei(void) { imePend = 1; }

static void op_ld_bc_a(void) { gb_write8((uint16_t)((rB << 8) | rC), rA); }
static void op_ld_de_a(void) { gb_write8((uint16_t)((rD << 8) | rE), rA); }
static void op_ld_a_bc(void) { rA = gb_read8((uint16_t)((rB << 8) | rC)); }
static void op_ld_a_de(void) { rA = gb_read8((uint16_t)((rD << 8) | rE)); }
static void op_ld_a16_sp(void) {
    uint16_t a = fetch16();
    gb_write8(a, (uint8_t)rSP);
    gb_write8((uint16_t)(a + 1u), (uint8_t)(rSP >> 8));
}
static void op_ld_a16_a(void) { uint16_t a = fetch16(); gb_write8(a, rA); }
static void op_ld_a_a16(void) { rA = gb_read8(fetch16()); }

/* CB: base prefix time is 4; reg ops add 4 (=8), (HL) ops add 12 (=16),
 * BIT n,(HL) adds 8 (=12). */
static void op_cb(void) {
    uint16_t cb = fetch8();
    int fam = (int)((cb >> 3) & 7);
    int grp = (int)(cb >> 6);                       /* 0 rot, 1 bit, 2 res, 3 set */
    int idx = (int)(cb & 7);
    int bit = (int)((cb >> 3) & 7);
    uint8_t v = reg8(idx), res = 0;
    uint8_t F = 0;
    curOp = (uint16_t)(0x100u | cb);
    if (grp == 0) {
        if (fam == 0) {                             /* RLC */
            res = (uint8_t)((v << 1) | (uint8_t)((v >> 7) & 1u));
            if (v & 0x80u) F |= GF_C;
        } else if (fam == 1) {                      /* RRC */
            res = (uint8_t)((v >> 1) | (uint8_t)((v & 1u) << 7));
            if (v & 1u) F |= GF_C;
        } else if (fam == 2) {                      /* RL (through C) */
            res = (uint8_t)((v << 1) | (uint8_t)((rF & GF_C) ? 1u : 0u));
            if (v & 0x80u) F |= GF_C;
        } else if (fam == 3) {                      /* RR (through C) */
            res = (uint8_t)((v >> 1) | (uint8_t)((rF & GF_C) ? 0x80u : 0u));
            if (v & 1u) F |= GF_C;
        } else if (fam == 4) {                      /* SLA */
            res = (uint8_t)(v << 1);
            if (v & 0x80u) F |= GF_C;
        } else if (fam == 5) {                      /* SRA */
            res = (uint8_t)((v >> 1) | (uint8_t)(v & 0x80u));
            if (v & 1u) F |= GF_C;
        } else if (fam == 6) {                      /* SWAP */
            res = (uint8_t)((v << 4) | (uint8_t)(v >> 4));
        } else {                                    /* SRL */
            res = (uint8_t)(v >> 1);
            if (v & 1u) F |= GF_C;
        }
        if (res == 0) F |= GF_Z;                    /* N=0, H=0 */
        rF = F;
        reg8_set(idx, res);
        extraCyc += (idx == 6) ? 12u : 4u;
    } else if (grp == 1) {                          /* BIT n,r: value untouched */
        F = (uint8_t)(rF & GF_C);
        if (!(v & (1u << bit))) F |= GF_Z;
        F = (uint8_t)(F | GF_H);                    /* N=0 */
        rF = F;
        extraCyc += (idx == 6) ? 8u : 4u;
    } else {                                        /* RES / SET: flags unchanged */
        if (grp == 2) res = (uint8_t)(v & ~(1u << bit));
        else          res = (uint8_t)(v |  (1u << bit));
        reg8_set(idx, res);
        extraCyc += (idx == 6) ? 12u : 4u;
    }
}

/* ---- dispatch tables ---- */
static void (*opf[256])(void);

static void gb_build_tables(void) {
    int i;
    for (i = 0; i < 256; i++) opf[i] = op_nop;      /* illegal ops: quiet 4-cycle NOPs */
    opf[0x01] = op_ld_rp_imm; opf[0x02] = op_ld_bc_a; opf[0x03] = op_inc_rp;
    opf[0x04] = op_inc_r; opf[0x05] = op_dec_r; opf[0x06] = op_ld_r_imm;
    opf[0x07] = op_rlca; opf[0x08] = op_ld_a16_sp; opf[0x09] = op_add_hl_rp;
    opf[0x0A] = op_ld_a_bc; opf[0x0B] = op_dec_rp; opf[0x0C] = op_inc_r;
    opf[0x0D] = op_dec_r; opf[0x0E] = op_ld_r_imm; opf[0x0F] = op_rrca;
    opf[0x10] = op_stop; opf[0x11] = op_ld_rp_imm; opf[0x12] = op_ld_de_a;
    opf[0x13] = op_inc_rp; opf[0x14] = op_inc_r; opf[0x15] = op_dec_r;
    opf[0x16] = op_ld_r_imm; opf[0x17] = op_rla; opf[0x18] = op_jr;
    opf[0x19] = op_add_hl_rp; opf[0x1A] = op_ld_a_de; opf[0x1B] = op_dec_rp;
    opf[0x1C] = op_inc_r; opf[0x1D] = op_dec_r; opf[0x1E] = op_ld_r_imm;
    opf[0x1F] = op_rra;
    opf[0x20] = op_jr_cc; opf[0x21] = op_ld_rp_imm; opf[0x23] = op_inc_rp;
    opf[0x24] = op_inc_r; opf[0x25] = op_dec_r; opf[0x26] = op_ld_r_imm;
    opf[0x28] = op_jr_cc; opf[0x29] = op_add_hl_rp; opf[0x2B] = op_dec_rp;
    opf[0x2C] = op_inc_r; opf[0x2D] = op_dec_r; opf[0x2E] = op_ld_r_imm;
    opf[0x30] = op_jr_cc; opf[0x31] = op_ld_rp_imm; opf[0x33] = op_inc_rp;
    opf[0x34] = op_inc_r; opf[0x35] = op_dec_r; opf[0x36] = op_ld_r_imm;
    opf[0x38] = op_jr_cc; opf[0x39] = op_add_hl_rp; opf[0x3B] = op_dec_rp;
    opf[0x3C] = op_inc_r; opf[0x3D] = op_dec_r; opf[0x3E] = op_ld_r_imm;
    opf[0x22] = op_ld_hli_a; opf[0x27] = op_daa;
    opf[0x2A] = op_ld_a_hli; opf[0x2F] = op_cpl;
    opf[0x32] = op_ld_hld_a; opf[0x37] = op_scf;
    opf[0x3A] = op_ld_a_hld; opf[0x3F] = op_ccf;
    for (i = 0x40; i <= 0x7F; i++) opf[i] = op_ld_rr;
    opf[0x76] = op_halt;
    for (i = 0x80; i <= 0xBF; i++) opf[i] = op_alu_r;
    for (i = 0xC6; i <= 0xFE; i += 8) opf[i] = op_alu_imm;
    opf[0xC0] = op_ret_cc; opf[0xC1] = op_pop; opf[0xC2] = op_jp_cc;
    opf[0xC3] = op_jp; opf[0xC4] = op_call_cc; opf[0xC5] = op_push;
    opf[0xC7] = op_rst; opf[0xC8] = op_ret_cc; opf[0xC9] = op_ret;
    opf[0xCA] = op_jp_cc; opf[0xCB] = op_cb; opf[0xCC] = op_call_cc;
    opf[0xCD] = op_call; opf[0xCF] = op_rst;
    opf[0xD0] = op_ret_cc; opf[0xD1] = op_pop; opf[0xD2] = op_jp_cc;
    opf[0xD4] = op_call_cc; opf[0xD5] = op_push; opf[0xD7] = op_rst;
    opf[0xD8] = op_ret_cc; opf[0xD9] = op_reti; opf[0xDA] = op_jp_cc;
    opf[0xDC] = op_call_cc; opf[0xDF] = op_rst;
    opf[0xE0] = op_ldh_n_a; opf[0xE1] = op_pop; opf[0xE2] = op_ldh_c_a;
    opf[0xE5] = op_push; opf[0xE7] = op_rst; opf[0xE8] = op_add_sp_e8;
    opf[0xE9] = op_jp_hl; opf[0xEA] = op_ld_a16_a; opf[0xEF] = op_rst;
    opf[0xF0] = op_ldh_a_n; opf[0xF1] = op_pop; opf[0xF2] = op_ldh_a_c;
    opf[0xF3] = op_di; opf[0xF5] = op_push; opf[0xF6] = op_alu_imm;
    opf[0xF7] = op_rst; opf[0xF8] = op_ld_hl_sp_e8; opf[0xF9] = op_ld_sp_hl;
    opf[0xFA] = op_ld_a_a16; opf[0xFB] = op_ei; opf[0xFE] = op_alu_imm;
    opf[0xFF] = op_rst;
}

/* ---- memory map ---- */
static const uint8_t *rom_bank_base(int bank) {
    uint32_t off = (uint32_t)bank * 0x4000u;
    if (off >= gb_rom_size) off = 0;                /* unmapped banks fold to bank 0 */
    return gb_rom + off;
}

static uint8_t mem_read8(uint16_t a) {
    if (a < 0x4000u) return gb_rom[a];
    if (a < 0x8000u) return rom_bank_base(romBank)[a - 0x4000u];
    if (a < 0xA000u) return vram[a - 0x8000u];
    if (a < 0xC000u) {
        if (ramEnabled) {
            if (cartType == 3 && mbc3_rtc_sel >= 8u) return rtc_read_reg(mbc3_rtc_sel);
            return eram[(uint32_t)eramBank * 8192u + (a - 0xA000u)];
        }
        return 0xFFu;
    }
    if (a < 0xFE00u) return wram[a - 0xC000u];      /* 0xC000-0xFDFF + echo region */
    if (a < 0xFF00u) return oam[a - 0xFE00u];
    if (a < 0xFF80u) {
        if (a >= 0xFF10u && a <= 0xFF3Fu) return apu_read_reg(a);
        if (a == 0xFF04u) return (uint8_t)(divCnt >> 8);
        if (a == 0xFF05u) return tima;
        if (a == 0xFF07u) return (uint8_t)(io[7] | 0xF8u);
        if (a == 0xFF0Fu) return (uint8_t)(io[0x0Fu] | 0xE0u);
        if (a == 0xFF44u) return gb_ly;
        if (a == 0xFF41u)
            return (uint8_t)(0x80u | (io[0x41] & 0x78u) | (gb_stat_mode()));
        if (a == 0xFF00u) {                          /* joypad matrix */
            uint8_t sel = io[0], out = 0x0Fu;
            if (!(sel & 0x10u)) out &= (uint8_t)~gb_keys_dpad;   /* P14: directions */
            if (!(sel & 0x20u)) out &= (uint8_t)~gb_keys_btn;    /* P15: buttons */
            return (uint8_t)(sel | 0xC0u | out);
        }
        return io[a - 0xFF00u];
    }
    if (a == 0xFFFFu) return IE_REG;
    return hram[a - 0xFF80u];
}

static void mem_write8(uint16_t a, uint8_t v) {
    if (a < 0x8000u) {                              /* mapper control */
        if (cartType == 5) {                        /* MBC5 */
            if (a < 0x2000u) ramEnabled = (uint8_t)((v & 0x0Fu) == 0x0Au);
            else if (a < 0x3000u) romBank = (uint16_t)((romBank & 0x100u) | v);
            else if (a < 0x4000u) romBank = (uint16_t)((romBank & 0xFFu) | ((uint16_t)(v & 1u) << 8));
            else if (a < 0x6000u) eramBank = (uint8_t)(v & 3u);
            /* bank 0 is selectable on MBC5 (unlike MBC1) */
        } else if (cartType == 1) {                 /* MBC1 */
            if (a < 0x2000u) ramEnabled = (uint8_t)((v & 0x0Fu) == 0x0Au);
            else if (a >= 0x2000u && a <= 0x3FFFu) {
                uint8_t b = (uint8_t)(v & 0x1Fu);
                romBank = b ? b : 1;
            }
        } else if (cartType == 3) {                 /* MBC3 */
            if (a < 0x2000u) ramEnabled = (uint8_t)((v & 0x0Fu) == 0x0Au);
            else if (a < 0x4000u) {
                uint8_t b = (uint8_t)(v & 0x7Fu);
                romBank = b ? b : 1;
            } else if (a < 0x6000u) {
                mbc3_rtc_sel = v;
                if (v <= 3u) eramBank = v;
            } else {
                rtc_latch(v);                       /* 0x6000-0x7FFF */
            }
        }
        return;
    }
    if (a < 0xA000u) { vram[a - 0x8000u] = v; return; }
    if (a < 0xC000u) {
        if (ramEnabled) {
            if (cartType == 3 && mbc3_rtc_sel >= 8u) { rtc_write_reg(mbc3_rtc_sel, v); return; }
            eram[(uint32_t)eramBank * 8192u + (a - 0xA000u)] = v;
        }
        return;
    }
    if (a < 0xFE00u) { wram[a - 0xC000u] = v; return; }
    if (a < 0xFF00u) { oam[a - 0xFE00u] = v; return; }
    if (a < 0xFF80u) {
        if (a >= 0xFF10u && a <= 0xFF3Fu) { apu_write_reg(a, v); return; }
        if (a == 0xFF02u) {
            io[2] = v;
            if (v & 0x80u) {
                /* Internal clock: 8192 Hz, 8 bits -> ~4096 T-cycles. The byte
                 * is captured and the serial IRQ raised when the transfer
                 * completes, not on the write -- boot-time writes of 0xFF to
                 * the IO area start a real transfer on hardware too. */
                serialTimer = 4096;
            }
            return;
        }
        if (a == 0xFF04u) {                         /* writing DIV resets it */
            if ((divCnt & 0x1000u) && (io[0x26] & 0x80u))
                apu_fs_clock();                     /* bit 12 1->0 edge */
            divCnt = 0;
            return;
        }
        if (a == 0xFF05u) { tima = v; timaReload = 0; return; }
        if (a == 0xFF07u) { io[7] = (uint8_t)(v & 7u); return; }
        if (a == 0xFF41u) { io[0x41] = (uint8_t)(v & 0x78u); return; }
        if (a == 0xFF46u) { gb_oam_dma(v); io[0x46] = v; return; }
        if (a == 0xFF40u) {
            if (!(v & 0x80u)) { gb_ly = 0; gb_lline = 0; gb_wly = 0; }
            io[0x40] = v;
            return;
        }
        if (a == 0xFF0Fu) { IF_REG = (uint8_t)(v & 0x1Fu); return; }
        io[a - 0xFF00u] = v;
        return;
    }
    if (a == 0xFFFFu) { IE_REG = v; return; }
    hram[a - 0xFF80u] = v;
}

/* ---- timer: chunk-accumulated, per-T-cycle threshold semantics ---- */
static void gb_tick(uint32_t cycles) {
    uint32_t period, left = cycles;
    uint16_t old_div = divCnt;
    uint32_t fs_edges;
    divCnt = (uint16_t)(divCnt + cycles);
    if (cartType == 3) rtc_tick(cycles);
    apu_advance(cycles);
    /* The frame sequencer taps internal DIV bit 12 (512 Hz). Counting edges
     * rather than free-running keeps it aligned with DIV writes, which is
     * what blargg's sync_apu/sync_sweep rely on. */
    fs_edges = (((uint32_t)old_div + cycles) >> 13) - ((uint32_t)old_div >> 13);
    if (io[0x26] & 0x80u)                        /* FS is frozen while off */
        while (fs_edges--) apu_fs_clock();
    while (left--) gb_ppu_cycle();
    if (serialTimer) {
        if (cycles >= serialTimer) {
            serialTimer = 0;
            if (gb_serial_len < sizeof(gb_serial) - 1)
                gb_serial[gb_serial_len++] = (char)io[1];
            gb_serial[gb_serial_len] = 0;
            IF_REG = (uint8_t)(IF_REG | 0x08u);
            io[2] = (uint8_t)(io[2] & 0x7Fu);
        } else serialTimer = (uint16_t)(serialTimer - cycles);
    }
    if (!(io[7] & 4u)) {
        if (timaReload) {
            if (cycles >= timaReload) { tima = tma; timaReload = 0; }
            else timaReload = (uint8_t)(timaReload - cycles);
        }
        return;
    }
    period = tacPeriod[io[7] & 3u];
    tacAcc = (uint16_t)(tacAcc + cycles);
    while (tacAcc >= period) {
        tacAcc = (uint16_t)(tacAcc - period);
        if (tima == 0xFFu) {
            tima = 0;
            IF_REG = (uint8_t)(IF_REG | 4u);
            timaReload = 4;
        } else tima++;
    }
    if (timaReload) {
        if (cycles >= timaReload) { tima = tma; timaReload = 0; }
        else timaReload = (uint8_t)(timaReload - cycles);
    }
}

/* ---- interrupt service ---- */
static void gb_service(void) {
    uint8_t p = (uint8_t)(IF_REG & IE_REG);
    int i;
    for (i = 0; i < 4; i++) {
        if (p & (1u << i)) {
            IF_REG = (uint8_t)(IF_REG & ~(1u << i));
            rIME = 0;
            rHalted = 0;
            rSP--; mem_write8(rSP, (uint8_t)(rPC >> 8));
            rSP--; mem_write8(rSP, (uint8_t)rPC);
            rPC = (uint16_t)(0x40u + i * 8u);
            gb_cyc += 20;
            gb_tick(20);
            return;
        }
    }
}

/* Canonical LR35902 base timings (T-cycles), not-taken for conditionals. */
static uint8_t gb_base_cycles(uint16_t op) {
    static const uint8_t tab[256] = {
        /*00*/ 4,12, 8, 8, 4, 4, 8, 4,20, 8, 8, 8, 4, 4, 8, 4,
        /*10*/ 4,12, 8, 8, 4, 4, 8, 4,12, 8, 8, 8, 4, 4, 8, 4,
        /*20*/ 8,12, 8, 8, 4, 4, 8, 4, 8, 8, 8, 8, 4, 4, 8, 4,
        /*30*/ 8,12, 8, 8,12,12,12, 4, 8, 8, 8, 8, 4, 4, 8, 4,
        /*40*/ 4, 4, 4, 4, 4, 4, 8, 4, 4, 4, 4, 4, 4, 4, 8, 4,
        /*50*/ 4, 4, 4, 4, 4, 4, 8, 4, 4, 4, 4, 4, 4, 4, 8, 4,
        /*60*/ 4, 4, 4, 4, 4, 4, 8, 4, 4, 4, 4, 4, 4, 4, 8, 4,
        /*70*/ 8, 8, 8, 8, 8, 8, 4, 8,
        /*78*/ 4, 4, 4, 4, 4, 4, 8, 4,
        /*80*/ 4, 4, 4, 4, 4, 4, 8, 4, 4, 4, 4, 4, 4, 4, 8, 4,
        /*90*/ 4, 4, 4, 4, 4, 4, 8, 4, 4, 4, 4, 4, 4, 4, 8, 4,
        /*A0*/ 4, 4, 4, 4, 4, 4, 8, 4, 4, 4, 4, 4, 4, 4, 8, 4,
        /*B0*/ 4, 4, 4, 4, 4, 4, 8, 4, 4, 4, 4, 4, 4, 4, 8, 4,
        /*C0*/ 8,12,12,16,12,16, 8,16, 8,16,12, 4,12,24, 8,16,
        /*D0*/ 8,12,12, 4,12,16, 8,16, 8,16,12, 4,12, 4, 8,16,
        /*E0*/12,12, 8, 4, 4,16, 8,16,16, 4,16, 4, 4, 4, 8,16,
        /*F0*/12,12, 8, 4, 4,16, 8,16,12, 8,16, 4, 4, 4, 8,16,
    };
    if (op > 0xFFu) return 4;
    return tab[op];
}

/* ---- one instruction ---- */
static uint64_t gb_step(void) {
    uint32_t t;
    if (imePend) { rIME = 1; imePend = 0; }
    if (rHalted) {
        if (IF_REG & IE_REG) {
            rHalted = 0;
            /* With IME set, the wake dispatches the handler immediately; the
             * pushed PC is the instruction after HALT. Executing that
             * instruction first (as we used to) breaks games that HALT on a
             * flag the VBlank handler updates. */
            if (rIME) { gb_service(); return gb_cyc; }
        } else { cpu_tick(4); return gb_cyc; }
    }
    s_cyc = 0;
    curOp = fetch8();
    if (gb_trace_left) {
        gb_trace_pc[gb_trace_n & 255u] = rPC - 1;
        gb_trace_op[gb_trace_n & 255u] = (uint8_t)curOp;
        gb_trace_n++;
        gb_trace_left--;
    }
    t = gb_base_cycles(curOp);
    extraCyc = 0;
    opf[curOp]();
    t += extraCyc;
    if (s_cyc < t) cpu_tick(t - s_cyc);   /* internal cycles land at the end */
    if (rIME && (IF_REG & IE_REG)) gb_service();
    return gb_cyc;
}

/* ---- lifecycle ---- */
static void gb_attach_rom(uint8_t *bytes, uint32_t size) {
    uint8_t t;
    gb_rom = bytes;
    gb_rom_size = size;
    romBank = 1;
    cartType = 0;
    if (size > 0x0148u) {
        t = bytes[0x0147];
        if (t >= 0x01 && t <= 0x03) cartType = 1;            /* MBC1 */
        else if (t >= 0x0F && t <= 0x13) cartType = 3;       /* MBC3+RTC */
        else if (t >= 0x19 && t <= 0x1E) cartType = 5;       /* MBC5 */
        /* MBC2 (0x05/0x06) and MBC3 (0x0F-0x13) are not emulated: the ROM
         * still boots with no banking (banks fold to the first 32 KB). */
    }
}

static void gb_reset(void) {
    int i, j;
    regp[0] = &rB; regp[1] = &rC; regp[2] = &rD; regp[3] = &rE;
    regp[4] = &rH; regp[5] = &rL; regp[6] = 0;   regp[7] = &rA;
    gb_build_tables();
    rA = 0x01; rF = 0xB0; rB = 0x00; rC = 0x13;     /* post-boot DMG values */
    rD = 0x00; rE = 0xD8; rH = 0x01; rL = 0x4D;
    rSP = 0xFFFE; rPC = 0x0100;
    rIME = 0; rHalted = 0; imePend = 0;
    ramEnabled = 0;
    mbc3_rtc_sel = 0; eramBank = 0;
    rtc_s = rtc_m = rtc_h = rtc_dl = rtc_dh = 0;
    rtc_ls = rtc_lm = rtc_lh = rtc_ldl = rtc_ldh = 0;
    rtc_frac = 0; rtc_latch_prev = 0;
    divCnt = 0xAB00; tima = 0; tma = 0; tacAcc = 0; timaReload = 0;
    for (i = 0; i < 8192; i++) { vram[i] = 0; wram[i] = 0; }
    for (i = 0; i < 160; i++) oam[i] = 0;
    for (i = 0; i < 128; i++) hram[i] = 0;
    for (i = 0; i < 0x80; i++) io[i] = 0;
    IF_REG = 0xE1; IE_REG = 0;
    apu_reset();
    /* Documented DMG post-boot register file (Pan Docs, PC=0x0100). Games are
     * allowed to rely on these; BubbleFactory, for example, only ever toggles
     * LCDC bits 7 and 1 because it expects bit 0 (BG) to already be set. */
    io[0x00] = 0x00;                     /* JOYP selects; reads add 0xC0 | 0x0F */
    io[0x01] = 0x00;
    io[0x02] = 0x7E;
    io[0x40] = 0x91;                     /* LCDC: LCD+OBJ on, BG on, 0x9800/0x8000 */
    io[0x42] = 0x00; io[0x43] = 0x00;    /* SCY, SCX */
    io[0x45] = 0x00;                     /* LYC */
    io[0x46] = 0xFF;                     /* DMA */
    io[0x47] = 0xFC;                     /* BGP */
    io[0x48] = 0xFF; io[0x49] = 0xFF;    /* OBP0, OBP1 */
    io[0x4A] = 0x00; io[0x4B] = 0x00;    /* WY, WX */
    gb_cyc = 0;
    gb_ly = 0; gb_lline = 0; gb_vblank_fired = 0; gb_wly = 0;
    for (i = 0; i < 144; i++)
        for (j = 0; j < 160; j++) gb_fb[i][j] = 0;
    gb_keys_btn = 0; gb_keys_dpad = 0;
    gb_serial_len = 0;
    gb_serial[0] = 0;
    serialTimer = 0;
}

static uint8_t serial_has(const char *word) {
    uint32_t n = 0, i2;
    while (word[n]) n++;
    if (gb_serial_len < n) return 0;
    for (i2 = 0; ; i2++) {
        uint32_t j;
        if (i2 + n > gb_serial_len) return 0;
        for (j = 0; j < n; j++)
            if (gb_serial[i2 + j] != word[j]) break;
        if (j == n) return 1;
    }
}

/* runs until the cycle budget; returns 1 if serial said "Passed", -1 "Failed" */
static int gb_run(uint64_t budget) {
    while (gb_cyc < budget) {
        gb_step();
        if (serial_has("Passed")) return 1;
        if (serial_has("Failed")) return -1;
    }
    return 0;
}

/* runs one frame: until the 143->144 edge (VBlank) or a generous budget */
static void gb_run_frame(void) {
    uint64_t start = gb_cyc;
    gb_vblank_fired = 0;
    do {
        gb_step();
        if (gb_vblank_fired) return;
    } while (gb_cyc - start < 70224u + 64u);
}

/* total frames emulated is caller-visible via gb_vblank_fired / return */

/* ---- host accessors (also used by the Wasm/browser front end) ---- */

/* FNV-1a over VRAM/WRAM/OAM/HRAM/IO/registers/timers, so CFabric-native and
 * CFabric-Wasm runs can be compared byte-for-byte after N frames. */
uint64_t gb_state_hash(void) {
    uint64_t h = 0xcbf29ce484222325ULL;
    int i;
    uint32_t k;
    for (k = 0; k < 8192; k++) {
        h ^= vram[k];  h *= 0x100000001b3ULL;
        h ^= wram[k];  h *= 0x100000001b3ULL;
    }
    for (k = 0; k < 160; k++) { h ^= oam[k];  h *= 0x100000001b3ULL; }
    for (k = 0; k < 128; k++) { h ^= hram[k]; h *= 0x100000001b3ULL; }
    for (k = 0; k < 0x80; k++) { h ^= io[k];  h *= 0x100000001b3ULL; }
    { uint8_t regs[12];
      regs[0] = rA; regs[1] = rF; regs[2] = rB; regs[3] = rC;
      regs[4] = rD; regs[5] = rE; regs[6] = rH; regs[7] = rL;
      regs[8] = (uint8_t)rSP; regs[9] = (uint8_t)(rSP >> 8);
      regs[10] = (uint8_t)rPC; regs[11] = (uint8_t)(rPC >> 8);
      for (i = 0; i < 12; i++) { h ^= regs[i]; h *= 0x100000001b3ULL; } }
    { uint8_t t2[4];
      t2[0] = tima; t2[1] = tma; t2[2] = io[7]; t2[3] = (uint8_t)(rIME | (rHalted << 1));
      for (i = 0; i < 4; i++) { h ^= t2[i]; h *= 0x100000001b3ULL; } }
    return h;
}

/* A bounded cart buffer for hosts without malloc (the Wasm module).  The
 * MS-DOS front end loads the ROM into conventional memory before entering
 * protected mode, so it compiles with GB_CORE_NO_ROM_STORE to keep this
 * 1 MiB array out of the 640 KiB DOS address space. */
#ifndef GB_CORE_NO_ROM_STORE
static uint8_t gb_rom_store[1024 * 1024];
#endif

/* Stereo scratch used by hosts that cannot pass a pointer of their own
 * (the browser front end reads it straight out of Wasm linear memory). */
#define GB_AUDIO_FRAMES 4096
static int16_t gb_audio_buf[GB_AUDIO_FRAMES * 2];

#ifndef GB_CORE_NO_ROM_STORE
uint8_t *gb_rom_store_addr(void) { return gb_rom_store; }
#endif
uint8_t *gb_vram_addr(void) { return vram; }
uint8_t *gb_wram_addr(void) { return wram; }
uint8_t *gb_oam_addr(void) { return oam; }
uint8_t *gb_hram_addr(void) { return hram; }
uint8_t *gb_io_addr(void) { return io; }
uint8_t *gb_framebuffer_addr(void) { return &gb_fb[0][0]; }
uint64_t gb_cycles(void) { return gb_cyc; }
int16_t *gb_audio_buf_addr(void) { return gb_audio_buf; }

/* Drain up to `frames` stereo samples into gb_audio_buf; returns the count. */
int gb_audio_fill(int frames) {
    if (frames > GB_AUDIO_FRAMES) frames = GB_AUDIO_FRAMES;
    if (frames < 0) return 0;
    return gb_audio_render(gb_audio_buf, frames);
}

/* Button bits: A=1, B=2, Select=4, Start=8.
 * D-pad bits: Right=1, Left=2, Up=4, Down=8. */
void gb_set_keys(uint32_t btn, uint32_t dpad) {
    gb_keys_btn = (uint8_t)btn;
    gb_keys_dpad = (uint8_t)dpad;
}
uint32_t gb_frame_bytes(void) { return 160u * 144u; }

#endif /* GB_CORE_C */
