/* Intel HEX for the ATmega328P. All flash byte addresses fit in 16 bits. */
#include "cfabric_ir.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>

void cf_bm_avr_write_hex(const char *path, const uint8_t *image, uint32_t len) {
    FILE *out = fopen(path, "wb");
    if (!out) cf_die(0, "cannot open '%s': %s", path, strerror(errno));
    for (unsigned addr = 0; addr < len; addr += 16) {
        unsigned count = len - addr < 16 ? len - addr : 16;
        unsigned sum = count + (addr >> 8) + (addr & 255);
        fprintf(out, ":%02X%04X00", count, addr);
        for (unsigned i = 0; i < count; i++) {
            sum += image[addr + i];
            fprintf(out, "%02X", (unsigned)image[addr + i]);
        }
        fprintf(out, "%02X\n", -sum & 255);
    }
    fputs(":00000001FF\n", out);
    bool failed = ferror(out);
    if (fclose(out) || failed) cf_die(0, "cannot write '%s'", path);
}
