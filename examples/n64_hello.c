/* ============================================================================
 * Nintendo 64 (MIPS R4300i) bring-up test - 320x240 colour bars, no Mandelbrot
 *
 * Build:  ./cfabric --arch=n64 --n64-ipl3=<ipl3.z64> \
 *             -o build/n64/hello.z64 examples/n64_hello.c
 * Run:    load build/n64/hello.z64 in an N64 emulator
 *
 * If this shows colour bars, the ROM boots, the code runs and the VI is
 * configured correctly; a blank screen here points at the boot/image side.
 * ============================================================================ */

static volatile unsigned int *vi = (volatile unsigned int *)0xA4400000u;
static unsigned short *fb = (unsigned short *)0xA0200000u;

static void vi_init(void) {
    vi[0]  = 0x00000000u;   /* blank while configuring */
    vi[1]  = 0x00200000u;   /* VI_ORIGIN: framebuffer physical address */
    vi[2]  = 320;          /* VI_WIDTH */
    vi[3]  = 2;            /* VI_V_INTR */
    vi[5]  = 0x03E52239u;   /* VI_BURST */
    vi[6]  = 0x0000020Du;   /* VI_V_SYNC */
    vi[7]  = 0x00000C15u;   /* VI_H_SYNC */
    vi[8]  = 0x0C150C15u;   /* VI_H_SYNC_LEAP */
    vi[9]  = 0x006C02ECu;   /* VI_H_START */
    vi[10] = 0x00230203u;   /* VI_V_START */
    vi[11] = 0x000E0204u;   /* VI_V_BURST */
    vi[12] = 0x00000200u;   /* VI_X_SCALE */
    vi[13] = 0x00000400u;   /* VI_Y_SCALE */
    vi[0]  = 0x00003202u;   /* VI_CTRL: 16-bit, AA resample, pixel advance 3 */
}

int main(void) {
    int x, y;
    for (y = 0; y < 240; y++) {
        for (x = 0; x < 320; x++) {
            int r = ((x / 40) & 1) ? 31 : 0;
            int g = ((x / 80) & 1) ? 31 : 0;
            int b = ((x / 160) & 1) ? 31 : 0;
            fb[y * 320 + x] = (unsigned short)((r << 11) | (g << 6) | (b << 1) | 1);
        }
    }
    vi_init();
    return 0;
}
