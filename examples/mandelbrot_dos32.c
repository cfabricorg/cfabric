/* ============================================================================
 * MANDELBROT_DOS32.C — native 32-bit protected-mode VGA Mandelbrot for MS-DOS.
 *
 * Build:
 *   ./cfabric --target=i386-dos -o build/dos32/MANDEL.EXE examples/mandelbrot_dos32.c
 *
 * Run in DOSBox classic:
 *   dosbox -c "mount c build/dos32" -c "c:" -c "MANDEL.EXE hold" -c "exit" -exit
 *
 * The MZ startup stub has already put the VGA in mode 13h (320x200x256) and
 * will restore text mode on exit.  Protected-mode code writes the linear
 * framebuffer at 0xA0000 - load_linear and reads keyboard scancodes from ports
 * 0x60/0x64; no Game Boy emulation is involved.
 *
 * The calculation is 32-bit Q8.8 fixed point (256 = 1.0) at 320x200 with up to
 * 48 iterations.  "hold" (or "HOLD") keeps the image displayed until Esc.
 * On exit the program prints fb=0x<fnv1a64 of the 320x200 VGA bytes>.
 * ========================================================================== */
#pragma cf dos vga13

#ifndef MANDEL_WIDTH
#define MANDEL_WIDTH 320
#endif
#ifndef MANDEL_HEIGHT
#define MANDEL_HEIGHT 200
#endif
#ifndef MANDEL_MAX_ITER
#define MANDEL_MAX_ITER 48
#endif

#define DOS_INFO_OFF   0x480u
#define DOS_INFO_PSP   (DOS_INFO_OFF + 28u)
#define DOS_OUT_OFF    (DOS_INFO_OFF + 64u)   /* 0x4C0, 192-byte buffer */
#define DOS_OUT_CAP    180u
#define DOS_VGA_LINEAR 0xA0000u

static uint32_t out_pos;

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

static uint32_t boot_u32(uint32_t off) {
    volatile uint8_t *p = (volatile uint8_t *)off;
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Look for the optional "hold" token in the PSP command line. */
static int parse_hold(void) {
    uint32_t psp = boot_u32(DOS_INFO_PSP);
    const uint8_t *cmd = (const uint8_t *)(psp + 0x80u);
    uint32_t len = cmd[0];
    uint32_t i = 1u;
    while (i <= len) {
        uint32_t start, n;
        uint8_t c0;
        while (i <= len && (cmd[i] == ' ' || cmd[i] == 9u)) i++;
        if (i > len) break;
        if (cmd[i] == '"') {
            i++;
            start = i;
            while (i <= len && cmd[i] != '"') i++;
            n = i - start;
            if (i <= len) i++;
        } else {
            start = i;
            while (i <= len && cmd[i] != ' ' && cmd[i] != 9u &&
                   cmd[i] != '"' && cmd[i] != 13u && cmd[i] != 10u) i++;
            n = i - start;
        }
        if (n == 4u) {
            c0 = cmd[start];
            if ((c0 == 'h' || c0 == 'H') &&
                (cmd[start + 1] == 'o' || cmd[start + 1] == 'O') &&
                (cmd[start + 2] == 'l' || cmd[start + 2] == 'L') &&
                (cmd[start + 3] == 'd' || cmd[start + 3] == 'D'))
                return 1;
        }
    }
    return 0;
}

static void wait_vblank_start(void) {
    uint32_t guard = 200000u;
    while ((io_inb(0x3DA) & 8u) != 0u && --guard != 0u) { }
    guard = 200000u;
    while ((io_inb(0x3DA) & 8u) == 0u && --guard != 0u) { }
}

static void set_palette(void) {
    int i;
    io_outb(0x3C8, 0);
    io_outb(0x3C9, 0); io_outb(0x3C9, 0); io_outb(0x3C9, 0); /* 0: black */
    for (i = 1; i < 256; i++) {
        int r, g, b;
        if (i < 64) { r = 0; g = i; b = 63; }
        else if (i < 128) { r = 0; g = 63; b = 127 - i; }
        else if (i < 192) { r = i - 128; g = 63; b = 0; }
        else { r = 63; g = 255 - i; b = 0; }
        io_outb(0x3C9, r);
        io_outb(0x3C9, g);
        io_outb(0x3C9, b);
    }
}

static int wait_for_escape(void) {
    uint8_t ext = 0;
    for (;;) {
        int n;
        for (n = 0; n < 64; n++) {
            uint8_t st = io_inb(0x64);
            uint8_t sc;
            if (!(st & 1u)) break;
            sc = io_inb(0x60);
            if (sc == 0xE0u) { ext = 1; continue; }
            if (!ext && (sc & 0x7Fu) == 0x01u && !(sc & 0x80u)) return 1;
            ext = 0;
        }
    }
}

static int cx_tab[MANDEL_WIDTH];
static int cy_tab[MANDEL_HEIGHT];

int main(void) {
    uint32_t load_linear = boot_u32(DOS_INFO_OFF);
    volatile uint8_t *vga = (volatile uint8_t *)(DOS_VGA_LINEAR - load_linear);
    int x, y, hold = parse_hold();
    uint64_t h;

    out_pos = 0;
    set_palette();

    /* Q8.8 viewport: x in [-560, ~200], y in [-280, 280]. */
    for (x = 0; x < MANDEL_WIDTH; x++)
        cx_tab[x] = -560 + (x * 760) / MANDEL_WIDTH;
    for (y = 0; y < MANDEL_HEIGHT; y++)
        cy_tab[y] = -280 + (y * 560) / MANDEL_HEIGHT;

    wait_vblank_start();
    for (y = 0; y < 200; y++) {
        int base = y * 320;
        for (x = 0; x < 320; x++) vga[base + x] = 0;
    }

    for (y = 0; y < MANDEL_HEIGHT; y++) {
        int cy = cy_tab[y];
        int row = y * 320;
        for (x = 0; x < MANDEL_WIDTH; x++) {
            int cx = cx_tab[x];
            int zx = 0, zy = 0, i = 0;
            uint8_t color;
            while (i < MANDEL_MAX_ITER) {
                int zx2, zy2, zxy;
                if (zx > 512 || zx < -512 || zy > 512 || zy < -512) break;
                zx2 = (zx * zx) >> 8;
                zy2 = (zy * zy) >> 8;
                if (zx2 + zy2 > 1024) break;
                zxy = (zx * zy) >> 8;
                zx = zx2 - zy2 + cx;
                zy = (zxy << 1) + cy;
                i++;
            }
            if (i >= MANDEL_MAX_ITER) color = 0;
            else color = (uint8_t)(1 + (i * 254) / MANDEL_MAX_ITER);
            vga[row + x] = color;
        }
    }

    if (hold) (void)wait_for_escape();

    h = 0xcbf29ce484222325ULL;
    for (y = 0; y < 200; y++) {
        int base = y * 320;
        for (x = 0; x < 320; x++) {
            uint8_t b = vga[base + x];
            h ^= b;
            h *= 0x100000001b3ULL;
        }
    }
    out_str("fb=0x");
    out_hex64(h);
    out_str("\r\n");
    ((volatile uint8_t *)DOS_OUT_OFF)[out_pos++] = '$';
    return 0;
}
