/* ============================================================================
 * GB_DOS.C — MS-DOS 32-bit protected-mode front end for the Game Boy core.
 *
 * Build:
 *   ./cfabric --target=i386-dos -o GBDOS.EXE examples/c/gameboy/gb_dos.c
 *
 * Run in DOSBox classic:
 *   dosbox -c "mount c ." -c "c:" -c "GBDOS.EXE MANDEL.GB 50000 hold"
 *
 * The real-mode stub at the front of the MZ image reads the first command
 * token into the ROM filename (default GAME.GB), preloads the ROM into
 * conventional memory, sets VGA mode 13h, patches a GDT whose selector bases
 * are the load-segment linear address and switches to 32-bit protected mode.
 * The front end switches the VGA to Mode X (320x200x256, four planes, two
 * 16,000-byte pages at plane offsets 0 and 0x4000) and therefore addresses
 * DOS memory by load-relative offsets: 0x480 is the stub's boot-info block
 * (ROM offset/size, PSP), 0x4C0 is the output buffer printed by the real-mode
 * exit path after returning to real mode and restoring text mode.  No DOS
 * interrupts are executed in protected mode; the VGA aperture is at linear
 * 0xA0000 and the keyboard controller is polled through ports 0x60/0x64.
 *
 * Rendering is tear-free: changed pixels are written only to the hidden back
 * page, per-page shadows avoid rewriting static images, and the CRTC start
 * address is flipped during vertical retrace (port 0x3DA bit 3).
 * While the Game Boy LCD is off (for example while the Mandelbrot ROM
 * computes its tiles before enabling the display), the front end skips the
 * center blit and shows a frame counter plus an approximate progress bar in
 * the top border, refreshed every PROGRESS_INTERVAL frames.
 *
 * Optional arguments after the ROM name:
 *   N       run N emulated frames (default 120; 0 runs until Esc)
 *   hold    keep running/displaying until Esc after the frame budget
 *   fast    skip all video updates (run as fast as possible)
 *   render N  display every Nth frame while the LCD is on (default 1)
 *   vga     verify the visible Mode X page/registers against the shadow and
 *           append " vga=ok" (or " vga=BAD") to the output
 *
 * Hold Tab to skip video updates temporarily; press Esc to quit.
 *
 * Output (printed by the stub after returning to real mode):
 *   hash=0x<16-hex gb_state_hash> fb=0x<16-hex FNV-1a of framebuffer> frames=<n>
 * ========================================================================== */
#pragma cf dos vga13
#pragma cf dos preload "GAME.GB"

#define GB_CORE_NO_ROM_STORE
#include "gb_core.c"

#define DOS_INFO_OFF      0x480u
#define DOS_INFO_ROMOFF   (DOS_INFO_OFF + 4u)
#define DOS_INFO_ROMSIZE  (DOS_INFO_OFF + 8u)
#define DOS_INFO_PSP      (DOS_INFO_OFF + 28u)
#define DOS_OUT_OFF       (DOS_INFO_OFF + 64u)   /* 0x4C0, 192-byte buffer */
#define DOS_OUT_CAP       180u
#define DOS_VGA_LINEAR    0xA0000u

#define VGA_ROW_BYTES     80u     /* 320 pixels / 4 pixels per packed byte */
#define VGA_ROWS          200u
#define VGA_PAGE_BYTES    16000u  /* 80 * 200 */
#define VGA_PAGE0_OFF     0u
#define VGA_PAGE1_OFF     0x4000u
#define GB_CENTER_X       80
#define GB_CENTER_Y       28
#define GB_CENTER_BYTE    20u     /* 80 pixels / 4 */
#define GB_ROW_BYTES      40u     /* 160 pixels / 4 */
#define PROGRESS_ROWS     28u
#define PROGRESS_INTERVAL 16u
#define PROGRESS_HINT     21286u  /* exact LCD-on frame for mandel_gb.gb */

#ifndef GB_DOS_DEFAULT_FRAMES
#define GB_DOS_DEFAULT_FRAMES 120u
#endif

static uint32_t out_pos;
static int gb_dos_quit;
static uint8_t gb_dos_btn, gb_dos_dpad;
static uint8_t gb_dos_ext;
static uint8_t gb_dos_turbo_key;
static int gb_dos_fast;
static int gb_dos_want_vga;
static uint32_t gb_dos_display_every;

/* Mode X screen target and per-page contents used for dirty updates. */
static volatile uint8_t *s_vga;
static uint8_t s_screen[VGA_PAGE_BYTES];
static uint8_t s_shadow[2][VGA_PAGE_BYTES];
static uint8_t s_dirty[VGA_ROWS];
static uint32_t s_front_idx, s_back_idx;
static int s_progress_shown;
static uint32_t s_last_progress;

static uint32_t boot_u32(uint32_t off) {
    volatile uint8_t *p = (volatile uint8_t *)off;
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void out_ch(char c) {
    if (out_pos < DOS_OUT_CAP)
        ((volatile uint8_t *)DOS_OUT_OFF)[out_pos++] = (uint8_t)c;
}

static void out_str(const char *s) {
    while (*s) out_ch(*s++);
}

static void out_hex64(uint64_t v) {
    static const char dig[] = "0123456789abcdef";
    char tmp[16];
    int i;
    for (i = 15; i >= 0; i--) {
        tmp[i] = dig[(int)(v & 15u)];
        v >>= 4;
    }
    for (i = 0; i < 16; i++) out_ch(tmp[i]);
}

static void out_u32(uint32_t v) {
    char tmp[12];
    int n = 0;
    if (v == 0u) tmp[n++] = '0';
    while (v != 0u) {
        tmp[n++] = (char)('0' + (int)(v % 10u));
        v /= 10u;
    }
    while (n > 0) out_ch(tmp[--n]);
}

/* Parse the optional tokens after the ROM filename from the PSP tail. */
static void parse_args(uint32_t *frames, int *hold) {
    uint32_t psp = boot_u32(DOS_INFO_PSP);
    const uint8_t *cmd = (const uint8_t *)(psp + 0x80u);
    uint32_t len = cmd[0];
    uint32_t i = 1u;
    int tok = 0, expect_render = 0;
    *frames = GB_DOS_DEFAULT_FRAMES;
    *hold = 0;
    gb_dos_fast = 0;
    gb_dos_want_vga = 0;
    gb_dos_display_every = 1u;
    while (i <= len) {
        uint32_t start, end;
        while (i <= len && (cmd[i] == ' ' || cmd[i] == 9u)) i++;
        if (i > len) break;
        if (cmd[i] == '"') {
            i++;
            start = i;
            while (i <= len && cmd[i] != '"') i++;
            end = i;
            if (i <= len) i++;
        } else {
            start = i;
            while (i <= len && cmd[i] != ' ' && cmd[i] != 9u &&
                   cmd[i] != '"' && cmd[i] != 13u && cmd[i] != 10u) i++;
            end = i;
        }
        if (tok > 0) {
            uint32_t n = end - start;
            if (n == 4u && cmd[start] == 'h' && cmd[start + 1] == 'o' &&
                cmd[start + 2] == 'l' && cmd[start + 3] == 'd') {
                *hold = 1;
            } else if (n == 4u && cmd[start] == 'f' && cmd[start + 1] == 'a' &&
                       cmd[start + 2] == 's' && cmd[start + 3] == 't') {
                gb_dos_fast = 1;
            } else if (n == 3u && cmd[start] == 'v' && cmd[start + 1] == 'g' &&
                       cmd[start + 2] == 'a') {
                gb_dos_want_vga = 1;
            } else if (n == 6u && cmd[start] == 'r' && cmd[start + 1] == 'e' &&
                       cmd[start + 2] == 'n' && cmd[start + 3] == 'd' &&
                       cmd[start + 4] == 'e' && cmd[start + 5] == 'r') {
                expect_render = 1;
            } else {
                uint32_t v = 0;
                uint32_t k;
                int ok = n > 0;
                for (k = 0; k < n; k++) {
                    uint8_t ch = cmd[start + k];
                    if (ch < '0' || ch > '9') { ok = 0; break; }
                    if (v > 100000000u) v = 100000000u;
                    v = v * 10u + (uint32_t)(ch - '0');
                }
                if (ok) {
                    if (expect_render) {
                        gb_dos_display_every = (v == 0u) ? 1u : v;
                        expect_render = 0;
                    } else {
                        *frames = v;
                    }
                }
            }
        }
        tok++;
    }
}

static void poll_keyboard(void) {
    int n;
    for (n = 0; n < 32; n++) {
        uint8_t st = io_inb(0x64);
        uint8_t sc, code;
        int down;
        if (!(st & 1u)) break;
        sc = io_inb(0x60);
        if (sc == 0xE0u) { gb_dos_ext = 1; continue; }
        code = (uint8_t)(sc & 0x7Fu);
        down = (sc & 0x80u) == 0;
        if (code == 0x01u && down) gb_dos_quit = 1;       /* Esc */
        if (gb_dos_ext) {
            if (code == 0x48u) { if (down) gb_dos_dpad |= 0x04u; else gb_dos_dpad &= (uint8_t)~0x04u; }
            else if (code == 0x50u) { if (down) gb_dos_dpad |= 0x08u; else gb_dos_dpad &= (uint8_t)~0x08u; }
            else if (code == 0x4Bu) { if (down) gb_dos_dpad |= 0x02u; else gb_dos_dpad &= (uint8_t)~0x02u; }
            else if (code == 0x4Du) { if (down) gb_dos_dpad |= 0x01u; else gb_dos_dpad &= (uint8_t)~0x01u; }
        } else {
            if (code == 0x0Fu) { gb_dos_turbo_key = down ? 1u : 0u; } /* Tab */
            else if (code == 0x2Cu) { if (down) gb_dos_btn |= 0x01u; else gb_dos_btn &= (uint8_t)~0x01u; } /* Z: A */
            else if (code == 0x2Du) { if (down) gb_dos_btn |= 0x02u; else gb_dos_btn &= (uint8_t)~0x02u; } /* X: B */
            else if (code == 0x2Au || code == 0x36u) { if (down) gb_dos_btn |= 0x04u; else gb_dos_btn &= (uint8_t)~0x04u; } /* Shift: Select */
            else if (code == 0x1Cu) { if (down) gb_dos_btn |= 0x08u; else gb_dos_btn &= (uint8_t)~0x08u; } /* Enter: Start */
        }
        gb_dos_ext = 0;
    }
}

/* ------------------------------------------------------------------------- */
/* VGA Mode X (320x200x256, unchained planar, two 16,000-byte pages)         */
/* ------------------------------------------------------------------------- */

static void set_modex(uint32_t load_linear) {
    static const uint8_t crtc[25] = {
        0x5f, 0x4f, 0x50, 0x82, 0x54, 0x80, 0xbf, 0x1f,
        0x00, 0x41, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x9c, 0x8e, 0x8f, 0x28, 0x00, 0x96, 0xb9, 0xe3, 0xff
    };
    int i;
    s_vga = (volatile uint8_t *)(DOS_VGA_LINEAR - load_linear);

    /* Unchain the sequencer and reset it while reprogramming. */
    io_outb(0x3C4, 0x04); io_outb(0x3C5, 0x06);   /* planar, extended memory */
    io_outb(0x3C4, 0x00); io_outb(0x3C5, 0x01);   /* synchronous reset on */
    io_outb(0x3C4, 0x01); io_outb(0x3C5, 0x01);   /* 8-dot clock */
    io_outb(0x3C4, 0x02); io_outb(0x3C5, 0x0F);   /* map mask: all planes */
    io_outb(0x3C4, 0x03); io_outb(0x3C5, 0x00);   /* char map select 0 */
    io_outb(0x3C2, 0x63);                          /* 25 MHz, 320x200 colour */
    io_outb(0x3C4, 0x00); io_outb(0x3C5, 0x03);   /* reset off */

    /* Unprotect CRTC 0..7 and program the 320x200 Mode X timing. */
    io_outb(0x3D4, 0x11);
    io_outb(0x3D5, (int)((uint8_t)io_inb(0x3D5) & 0x7Fu));
    for (i = 0; i < 25; i++) {
        io_outb(0x3D4, i);
        io_outb(0x3D5, (int)crtc[i]);
    }
    /* Plain write mode 0, read mode 0, 64 KiB A0000 aperture. */
    io_outb(0x3CE, 0x05); io_outb(0x3CF, 0x40);
    io_outb(0x3CE, 0x06); io_outb(0x3CF, 0x05);
    io_outb(0x3CE, 0x08); io_outb(0x3CF, 0xFF);
    io_outb(0x3CE, 0x01); io_outb(0x3CF, 0x00);
    io_outb(0x3CE, 0x03); io_outb(0x3CF, 0x00);
    /* Visible page 0. */
    io_outb(0x3D4, 0x0C); io_outb(0x3D5, 0x00);
    io_outb(0x3D4, 0x0D); io_outb(0x3D5, 0x00);
}

static void set_palette(void) {
    static const uint8_t pal[4][3] = {
        {0x38, 0x3E, 0x34},   /* 0xE0,0xF8,0xD0 in 6-bit DAC levels */
        {0x22, 0x30, 0x1C},   /* 0x88,0xC0,0x70 */
        {0x0D, 0x1A, 0x15},   /* 0x34,0x68,0x56 */
        {0x02, 0x06, 0x08}    /* 0x08,0x18,0x20 */
    };
    int i;
    /* Mode X stores each pixel in one of the four planes with a full 8-bit
     * color index; our shade values are 0..3. */
    for (i = 0; i < 4; i++) {
        io_outb(0x3C8, i);
        io_outb(0x3C9, (int)pal[i][0]);
        io_outb(0x3C9, (int)pal[i][1]);
        io_outb(0x3C9, (int)pal[i][2]);
    }
}

static void wait_vblank_start(void) {
    uint32_t guard = 200000u;
    while ((io_inb(0x3DA) & 8u) != 0u && --guard != 0u) { }
    guard = 200000u;
    while ((io_inb(0x3DA) & 8u) == 0u && --guard != 0u) { }
}

static void fill_screen_border(void) {
    uint32_t i;
    for (i = 0; i < VGA_PAGE_BYTES; i++) s_screen[i] = 0xAAu; /* shade 2 x 4 */
}

static void render_center_to_screen(void) {
    int y, bx;
    for (y = 0; y < 144; y++) {
        uint32_t row = (uint32_t)(GB_CENTER_Y + y) * VGA_ROW_BYTES + GB_CENTER_BYTE;
        for (bx = 0; bx < 40; bx++) {
            int x = bx * 4;
            uint8_t s0 = (uint8_t)(gb_fb[y][x] & 3u);
            uint8_t s1 = (uint8_t)(gb_fb[y][x + 1] & 3u);
            uint8_t s2 = (uint8_t)(gb_fb[y][x + 2] & 3u);
            uint8_t s3 = (uint8_t)(gb_fb[y][x + 3] & 3u);
            s_screen[row + (uint32_t)bx] =
                (uint8_t)((s0 << 6) | (s1 << 4) | (s2 << 2) | s3);
        }
    }
}

static void put_packed(int x, int y, uint8_t shade) {
    uint32_t off;
    uint8_t shift, mask, val;
    if (x < 0 || x >= 320 || y < 0 || y >= 200) return;
    off = (uint32_t)y * VGA_ROW_BYTES + (uint32_t)(x >> 2);
    shift = (uint8_t)(6 - ((x & 3) << 1));
    mask = (uint8_t)(3u << shift);
    val = (uint8_t)((shade & 3u) << shift);
    s_screen[off] = (uint8_t)((s_screen[off] & (uint8_t)~mask) | val);
}

static void fill_rect_packed(int x, int y, int w, int h, uint8_t shade) {
    int yy, xx;
    for (yy = 0; yy < h; yy++)
        for (xx = 0; xx < w; xx++)
            put_packed(x + xx, y + yy, shade);
}

/* 5x7 glyphs: digits 0..9, then F R A M E S. */
static const uint8_t s_font[16][7] = {
    {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, /* 0 */
    {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}, /* 1 */
    {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}, /* 2 */
    {0x1F,0x02,0x04,0x02,0x01,0x11,0x0E}, /* 3 */
    {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, /* 4 */
    {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}, /* 5 */
    {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}, /* 6 */
    {0x1F,0x01,0x02,0x04,0x08,0x08,0x08}, /* 7 */
    {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}, /* 8 */
    {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}, /* 9 */
    {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}, /* F */
    {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}, /* R */
    {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}, /* A */
    {0x11,0x1B,0x15,0x15,0x11,0x11,0x11}, /* M */
    {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}, /* E */
    {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}  /* S */
};

static int glyph_index(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c == 'F') return 10;
    if (c == 'R') return 11;
    if (c == 'A') return 12;
    if (c == 'M') return 13;
    if (c == 'E') return 14;
    if (c == 'S') return 15;
    return -1;
}

static void draw_glyph(char c, int x0, int y0, int scale, uint8_t shade) {
    int idx = glyph_index(c);
    int row, col;
    if (idx < 0) return;
    for (row = 0; row < 7; row++) {
        uint8_t bits = s_font[idx][row];
        for (col = 0; col < 5; col++) {
            if (bits & (uint8_t)(0x10u >> col))
                fill_rect_packed(x0 + col * scale, y0 + row * scale, scale, scale, shade);
        }
    }
}

static void clear_progress_border(void) {
    uint32_t i, n = PROGRESS_ROWS * VGA_ROW_BYTES;
    for (i = 0; i < n; i++) s_screen[i] = 0xAAu;
}

static void draw_progress(uint32_t done) {
    static const char label[] = "FRAMES ";
    char text[13];
    uint32_t v = done, progress;
    int i, x0 = 83;
    clear_progress_border();
    for (i = 0; i < 7; i++) text[i] = label[i];
    for (i = 5; i >= 0; i--) {
        text[7 + i] = (char)('0' + (int)(v % 10u));
        v /= 10u;
    }
    for (i = 0; i < 13; i++) {
        if (text[i] != ' ')
            draw_glyph(text[i], x0 + i * 12, 5, 2, 0u);
    }
    if (done >= PROGRESS_HINT) progress = 240u;
    else progress = (done * 240u) / PROGRESS_HINT;
    fill_rect_packed(40, 22, 240, 3, 3u);         /* bar background */
    if (progress > 0u) fill_rect_packed(40, 22, (int)progress, 3, 0u);
}

/* Copy only changed pixels into the hidden back page, then flip at VBlank.
 * s_screen packs four 2-bit shades per byte; Mode X itself stores each pixel
 * in plane (x & 3) at offset y*80 + (x >> 2), so each packed byte expands to
 * one byte in each of the four planes.  Only the top border rows (progress)
 * and the centered 160x144 Game Boy rows can change after initialization. */
static void flush_screen(void) {
    uint8_t *sh = s_shadow[s_back_idx];
    uint32_t page = (s_back_idx == 0u) ? VGA_PAGE0_OFF : VGA_PAGE1_OFF;
    volatile uint8_t *dst = s_vga + page;
    uint32_t i;
    int changed = 0, p, y;
    uint8_t *dirty = s_dirty;

    for (y = 0; y < (int)VGA_ROWS; y++) dirty[y] = 0;
    for (y = 0; y < (int)PROGRESS_ROWS; y++) {
        uint32_t base = (uint32_t)y * VGA_ROW_BYTES;
        int rd = 0;
        for (i = 0; i < VGA_ROW_BYTES; i++)
            if (s_screen[base + i] != sh[base + i]) { rd = 1; break; }
        if (rd) { dirty[y] = 1; changed = 1; }
    }
    for (y = GB_CENTER_Y; y < GB_CENTER_Y + 144; y++) {
        uint32_t base = (uint32_t)y * VGA_ROW_BYTES + GB_CENTER_BYTE;
        int rd = 0;
        for (i = 0; i < GB_ROW_BYTES; i++)
            if (s_screen[base + i] != sh[base + i]) { rd = 1; break; }
        if (rd) { dirty[y] = 1; changed = 1; }
    }
    if (!changed) return;

    for (p = 0; p < 4; p++) {
        unsigned shift = (unsigned)(6 - 2 * p);
        io_outb(0x3C4, 0x02);
        io_outb(0x3C5, 1 << p);
        for (y = 0; y < (int)VGA_ROWS; y++) {
            uint32_t c0, c1, base;
            if (!dirty[y]) continue;
            c0 = (y < (int)PROGRESS_ROWS) ? 0u : GB_CENTER_BYTE;
            c1 = (y < (int)PROGRESS_ROWS) ? VGA_ROW_BYTES : GB_CENTER_BYTE + GB_ROW_BYTES;
            base = (uint32_t)y * VGA_ROW_BYTES;
            for (i = c0; i < c1; i++) {
                uint8_t tv = (uint8_t)((s_screen[base + i] >> shift) & 3u);
                uint8_t ov = (uint8_t)((sh[base + i] >> shift) & 3u);
                if (tv != ov) dst[base + i] = tv;
            }
        }
    }
    for (y = 0; y < (int)VGA_ROWS; y++) {
        uint32_t c0, c1, base;
        if (!dirty[y]) continue;
        c0 = (y < (int)PROGRESS_ROWS) ? 0u : GB_CENTER_BYTE;
        c1 = (y < (int)PROGRESS_ROWS) ? VGA_ROW_BYTES : GB_CENTER_BYTE + GB_ROW_BYTES;
        base = (uint32_t)y * VGA_ROW_BYTES;
        for (i = c0; i < c1; i++) sh[base + i] = s_screen[base + i];
    }
    wait_vblank_start();
    io_outb(0x3D4, 0x0C);
    io_outb(0x3D5, (int)((page >> 8) & 0xFFu));
    io_outb(0x3D4, 0x0D);
    io_outb(0x3D5, (int)(page & 0xFFu));
    {
        uint32_t t = s_front_idx;
        s_front_idx = s_back_idx;
        s_back_idx = t;
    }
}

static void init_pages(void) {
    uint32_t idx, i;
    int p;
    for (idx = 0; idx < 2u; idx++) {
        uint32_t page = (idx == 0u) ? VGA_PAGE0_OFF : VGA_PAGE1_OFF;
        volatile uint8_t *dst = s_vga + page;
        for (i = 0; i < VGA_PAGE_BYTES; i++) s_shadow[idx][i] = s_screen[i];
        for (p = 0; p < 4; p++) {
            unsigned shift = (unsigned)(6 - 2 * p);
            io_outb(0x3C4, 0x02);
            io_outb(0x3C5, 1 << p);
            for (i = 0; i < VGA_PAGE_BYTES; i++)
                dst[i] = (uint8_t)((s_screen[i] >> shift) & 3u);
        }
    }
    s_front_idx = 0u;
    s_back_idx = 1u;
}

static int verify_vga(void) {
    uint32_t exp_page = (s_front_idx == 0u) ? VGA_PAGE0_OFF : VGA_PAGE1_OFF;
    uint32_t hi, lo, start, i;
    int p;
    io_outb(0x3D4, 0x0C); hi = (uint32_t)io_inb(0x3D5);
    io_outb(0x3D4, 0x0D); lo = (uint32_t)io_inb(0x3D5);
    start = (hi << 8) | lo;
    if (start != exp_page) return 0;
    for (p = 0; p < 4; p++) {
        unsigned shift = (unsigned)(6 - 2 * p);
        io_outb(0x3CE, 0x04);
        io_outb(0x3CF, p);
        {
            volatile uint8_t *src = s_vga + exp_page;
            for (i = 0; i < VGA_PAGE_BYTES; i++) {
                uint8_t ev = (uint8_t)((s_shadow[s_front_idx][i] >> shift) & 3u);
                if (src[i] != ev) return 0;
            }
        }
    }
    return 1;
}

static uint64_t fb_hash(void) {
    uint64_t h = 0xcbf29ce484222325ULL;
    uint32_t i;
    for (i = 0; i < 144u * 160u; i++) {
        uint8_t s = gb_fb[i / 160u][i % 160u] & 3u;
        h ^= s;
        h *= 0x100000001b3ULL;
    }
    return h;
}

int main(void) {
    uint32_t load_linear = boot_u32(DOS_INFO_OFF);
    uint32_t rom_off = boot_u32(DOS_INFO_ROMOFF);
    uint32_t rom_size = boot_u32(DOS_INFO_ROMSIZE);
    uint32_t frames, done = 0;
    uint64_t sh, fh;
    int hold, exit_code = 0;

    out_pos = 0;
    parse_args(&frames, &hold);
    if (rom_size == 0u || rom_size > 65520u) {
        out_str("GB DOS: invalid ROM\r\n");
        ((volatile uint8_t *)DOS_OUT_OFF)[out_pos++] = '$';
        return 1;
    }
    gb_attach_rom((uint8_t *)rom_off, rom_size);
    gb_reset();
    set_modex(load_linear);
    set_palette();
    fill_screen_border();
    render_center_to_screen();
    init_pages();
    s_progress_shown = 0;
    s_last_progress = 0u;

    for (;;) {
        int lcd_on, turbo;
        if (!hold && frames != 0u && done >= frames) break;
        poll_keyboard();
        if (gb_dos_quit) break;
        gb_set_keys((uint32_t)gb_dos_btn, (uint32_t)gb_dos_dpad);
        gb_run_frame();
        done++;

        lcd_on = (io[0x40] & 0x80u) != 0;
        turbo = gb_dos_fast || gb_dos_turbo_key;
        if (!turbo) {
            if (!lcd_on) {
                if (done == 1u || done - s_last_progress >= PROGRESS_INTERVAL) {
                    render_center_to_screen();
                    draw_progress(done);
                    s_progress_shown = 1;
                    s_last_progress = done;
                    flush_screen();
                }
            } else {
                if (s_progress_shown) {
                    clear_progress_border();
                    s_progress_shown = 0;
                }
                if (gb_dos_display_every <= 1u ||
                    (done % gb_dos_display_every) == 0u) {
                    render_center_to_screen();
                    flush_screen();
                }
            }
        }
    }

    /* Make sure the final Game Boy frame is reflected on screen for the
     * optional VGA self-check even if it fell between render intervals. */
    if (!gb_dos_fast && !gb_dos_turbo_key && (io[0x40] & 0x80u) != 0) {
        if (s_progress_shown) {
            clear_progress_border();
            s_progress_shown = 0;
        }
        render_center_to_screen();
        flush_screen();
    }

    sh = gb_state_hash();
    fh = fb_hash();
    out_str("hash=0x");
    out_hex64(sh);
    out_str(" fb=0x");
    out_hex64(fh);
    out_str(" frames=");
    out_u32(done);
    if (gb_dos_want_vga) {
        if (verify_vga()) {
            out_str(" vga=ok");
        } else {
            out_str(" vga=BAD");
            exit_code = 2;
        }
    }
    out_str("\r\n");
    ((volatile uint8_t *)DOS_OUT_OFF)[out_pos++] = '$';
    return exit_code;
}
