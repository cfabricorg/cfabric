/* ============================================================================
 * CFabric — Bare-Metal ARM64 EL1 Boot Stub (--bare-metal --arch=arm64)
 * Emits standard 64-byte "ARM\x64" kernel header + EL1 FP/SIMD enable +
 * 8 MB stack @ 0x41800000 + PC-relative string-pool base @ 0x40F00000 +
 * BL main + PSCI SYSTEM_OFF shutdown.  The metadata slot is below the
 * 0x41000000 globals region so large kernel BSS doesn't overlap it.
 * Boots directly under:
 *   qemu-system-aarch64 -M virt -cpu cortex-a72 -m 128M -nographic -kernel out.bin
 * ============================================================================ */
#include "cfabric_ir.h"

#include <string.h>

static inline void put32(uint8_t *buf, uint32_t *off, uint32_t w) {
    memcpy(buf + *off, &w, 4);
    *off += 4;
}

static inline void put64(uint8_t *buf, uint32_t *off, uint64_t v) {
    memcpy(buf + *off, &v, 8);
    *off += 8;
}

uint32_t cf_bm_arm64_emit_stub(uint8_t *buf, uint32_t *main_bl_off,
                              uint32_t *init_bl_off, uint32_t *str_off_patch) {
    uint32_t off = 0;

    /* 64-byte standard ARM64 Linux/QEMU kernel image header */
    put32(buf, &off, 0x14000010u);          /* 0x00: b +0x40 (_bm_start) */
    put32(buf, &off, 0xD503201Fu);          /* 0x04: nop */
    put64(buf, &off, 0x00080000ULL);        /* 0x08: text_offset */
    put64(buf, &off, 0x00200000ULL);        /* 0x10: image_size */
    put64(buf, &off, 0x0000000AULL);        /* 0x18: flags */
    put64(buf, &off, 0ULL);                 /* 0x20: res2 */
    put64(buf, &off, 0ULL);                 /* 0x28: res3 */
    put64(buf, &off, 0ULL);                 /* 0x30: res4 */
    put32(buf, &off, 0x644D5241u);          /* 0x38: magic "ARM\x64" */
    *str_off_patch = off;                   /* 0x3C: patched with str_pool offset */
    put32(buf, &off, 0u);

    /* 0x40: _bm_start */
    put32(buf, &off, 0x10000013u);          /* adr x19, #0 (x19 = load_base + 0x40) */
    put32(buf, &off, 0xD1010273u);          /* sub x19, x19, #0x40 (x19 = load_base) */

    /* Enable EL1 FP/SIMD (CPACR_EL1.FPEN = 0b11 at bits 21:20) */
    put32(buf, &off, 0xD2A00600u);          /* movz x0, #0x0030, lsl #16 */
    put32(buf, &off, 0xD5181040u);          /* msr CPACR_EL1, x0 */
    put32(buf, &off, 0xD5033FDFu);          /* isb */

    /* Set 8 MB kernel stack top at 0x41800000 */
    put32(buf, &off, 0xD2A83000u);          /* movz x0, #0x4180, lsl #16 */
    put32(buf, &off, 0x9100001Fu);          /* mov sp, x0 */

    /* Store physical string-pool base (load_base + *(uint32_t*)(load_base+0x3C)) at 0x40F00000 */
    put32(buf, &off, 0xB9403E61u);          /* ldr w1, [x19, #0x3C] */
    put32(buf, &off, 0x8B010261u);          /* add x1, x19, x1 */
    put32(buf, &off, 0xD2A81E02u);          /* movz x2, #0x40F0, lsl #16 */
    put32(buf, &off, 0xF9000041u);          /* str x1, [x2] */

    if (init_bl_off) {
        *init_bl_off = off;
        put32(buf, &off, 0x94000000u);      /* bl __cf_init_globals */
    }

    /* Call main()/kmain() (patched by bitstream_arm64.c) */
    *main_bl_off = off;
    put32(buf, &off, 0x94000000u);          /* bl main */

    /* PSCI SYSTEM_OFF shutdown (hvc #0 with x0 = 0x84000008) */
    put32(buf, &off, 0xD2800100u);          /* movz x0, #0x0008 */
    put32(buf, &off, 0xF2B08000u);          /* movk x0, #0x8400, lsl #16 */
    put32(buf, &off, 0xD4000002u);          /* hvc #0 */
    put32(buf, &off, 0x14000000u);          /* b . (fallback halt) */

    return off;
}
