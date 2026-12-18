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
 * The front end therefore addresses DOS memory by load-relative offsets:
 * 0x480 is the stub's boot-info block (ROM offset/size, PSP), 0x4C0 is the
 * output buffer printed by the real-mode exit path after returning to real
 * mode and restoring text mode.  No DOS interrupts are executed in protected
 * mode; the VGA framebuffer is written at linear 0xA0000 and the keyboard
 * controller is polled through ports 0x60/0x64.
 *
 * Optional arguments after the ROM name:
 *   N       run N emulated frames (default 120; 0 runs until Esc)
 *   hold    keep running/displaying until Esc after the frame budget
 *
 * Output (printed by the stub after returning to real mode):
 *   hash=0x<16-hex gb_state_hash> fb=0x<16-hex FNV-1a of framebuffer> frames=<n>
 * ========================================================================== */
#define GB_CORE_NO_ROM_STORE
#include "gb_core.c"

#define DOS_INFO_OFF      0x480u
#define DOS_INFO_ROMOFF   (DOS_INFO_OFF + 4u)
#define DOS_INFO_ROMSIZE  (DOS_INFO_OFF + 8u)
#define DOS_INFO_PSP      (DOS_INFO_OFF + 28u)
#define DOS_OUT_OFF       (DOS_INFO_OFF + 64u)   /* 0x4C0, 192-byte buffer */
#define DOS_OUT_CAP       180u
#define DOS_VGA_LINEAR    0xA0000u

#ifndef GB_DOS_DEFAULT_FRAMES
#define GB_DOS_DEFAULT_FRAMES 120u
#endif

static uint32_t out_pos;
static int gb_dos_quit;
static uint8_t gb_dos_btn, gb_dos_dpad;
static uint8_t gb_dos_ext;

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
    int tok = 0;
    *frames = GB_DOS_DEFAULT_FRAMES;
    *hold = 0;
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
                if (ok) *frames = v;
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
            if (code == 0x2Cu) { if (down) gb_dos_btn |= 0x01u; else gb_dos_btn &= (uint8_t)~0x01u; } /* Z: A */
            else if (code == 0x2Du) { if (down) gb_dos_btn |= 0x02u; else gb_dos_btn &= (uint8_t)~0x02u; } /* X: B */
            else if (code == 0x2Au || code == 0x36u) { if (down) gb_dos_btn |= 0x04u; else gb_dos_btn &= (uint8_t)~0x04u; } /* Shift: Select */
            else if (code == 0x1Cu) { if (down) gb_dos_btn |= 0x08u; else gb_dos_btn &= (uint8_t)~0x08u; } /* Enter: Start */
        }
        gb_dos_ext = 0;
    }
}

static void set_palette(void) {
    static const uint8_t pal[4][3] = {
        {0x38, 0x3E, 0x34},   /* 0xE0,0xF8,0xD0 in 6-bit DAC levels */
        {0x22, 0x30, 0x1C},   /* 0x88,0xC0,0x70 */
        {0x0D, 0x1A, 0x15},   /* 0x34,0x68,0x56 */
        {0x02, 0x06, 0x08}    /* 0x08,0x18,0x20 */
    };
    int i;
    io_outb(0x3C8, 0);
    for (i = 0; i < 4; i++) {
        io_outb(0x3C9, (int)pal[i][0]);
        io_outb(0x3C9, (int)pal[i][1]);
        io_outb(0x3C9, (int)pal[i][2]);
    }
}

static void render_vga(uint32_t load_linear) {
    volatile uint8_t *vga = (volatile uint8_t *)(DOS_VGA_LINEAR - load_linear);
    int x, y;
    /* Dark-green border, 160x144 Game Boy image centered in 320x200. */
    for (y = 0; y < 200; y++) {
        int row = y * 320;
        for (x = 0; x < 320; x++) vga[row + x] = 2;
    }
    for (y = 0; y < 144; y++) {
        int dst = (28 + y) * 320 + 80;
        for (x = 0; x < 160; x++) vga[dst + x] = gb_fb[y][x] & 3u;
    }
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
    int hold;

    out_pos = 0;
    parse_args(&frames, &hold);
    if (rom_size == 0u || rom_size > 65520u) {
        out_str("GB DOS: invalid ROM\r\n");
        ((volatile uint8_t *)DOS_OUT_OFF)[out_pos++] = '$';
        return 1;
    }
    gb_attach_rom((uint8_t *)rom_off, rom_size);
    gb_reset();
    set_palette();

    for (;;) {
        if (!hold && frames != 0u && done >= frames) break;
        poll_keyboard();
        if (gb_dos_quit) break;
        gb_set_keys((uint32_t)gb_dos_btn, (uint32_t)gb_dos_dpad);
        gb_run_frame();
        done++;
        render_vga(load_linear);
    }

    sh = gb_state_hash();
    fh = fb_hash();
    out_str("hash=0x");
    out_hex64(sh);
    out_str(" fb=0x");
    out_hex64(fh);
    out_str(" frames=");
    out_u32(done);
    out_str("\r\n");
    ((volatile uint8_t *)DOS_OUT_OFF)[out_pos++] = '$';
    return 0;
}
