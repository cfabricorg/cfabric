/* ============================================================================
 * CFabric — Bare-Metal ARM 32-bit (AArch32) ELF32 Writer
 *
 * Bootable under QEMU's ARM "virt" machine:
 *   qemu-system-arm -M virt -cpu cortex-a15 -m 128M -nographic -semihosting \
 *                   -kernel out.elf
 *
 * Memory map (QEMU virt, AArch32):
 *   0x09000000 : PL011 UART0
 *   0x40010000 : startup stub (stack, init, main) + compiled code
 *               + string pool + zero-initialised data arena
 *   0x48000000 : top of the 128 MB RAM window (stack top)
 * ============================================================================ */
#include "cfabric_ir.h"
#include "util.h"
#include "arm32_enc.h"
#include "arm32_thumb_enc.h"

#include <stdio.h>
#include <string.h>

typedef struct {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint32_t e_entry;
    uint32_t e_phoff;
    uint32_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} Elf32Ehdr;

typedef struct {
    uint32_t p_type;
    uint32_t p_offset;
    uint32_t p_vaddr;
    uint32_t p_paddr;
    uint32_t p_filesz;
    uint32_t p_memsz;
    uint32_t p_flags;
    uint32_t p_align;
} Elf32Phdr;

#define BM_ARM32_CODE_BASE 0x40010000u
#define BM_ARM32_STACK_TOP 0x48000000u
#define BM_ARM32_SEG_FILE  0x1000u

static uint32_t emit_startup_stub(uint8_t *buf, uint32_t cap,
                                 uint32_t entry_off, uint32_t init_off, bool has_init) {
    Arm32Buf b = {buf, 0, cap, false, false};
    uint32_t init_bl = 0, entry_bl = 0;

    arm32_mov32(&b, ARM_R0, BM_ARM32_STACK_TOP);
    arm32_mov_reg(&b, ARM_SP, ARM_R0);

    /* Enable VFP: CPACR cp10/cp11 full access, then FPEXC.EN. */
    arm32_emit(&b, 0xEE110F50u); /* mrc p15, 0, r0, c1, c0, 2 */
    arm32_emit(&b, 0xE380060Fu); /* orr r0, r0, #0x00F00000 */
    arm32_emit(&b, 0xEE010F50u); /* mcr p15, 0, r0, c1, c0, 2 */
    arm32_emit(&b, 0xE3A00101u); /* mov r0, #0x40000000 */
    arm32_emit(&b, 0xEEE80A10u); /* vmsr fpexc, r0 */
    arm32_emit(&b, 0xF57FF06Fu); /* isb */

    if (has_init) {
        init_bl = b.off;
        arm32_bl(&b, 0);
    }
    entry_bl = b.off;
    arm32_bl(&b, 0);

    /* ARM semihosting SYS_EXIT with ADP_Stopped_ApplicationExit. */
    arm32_mov_imm(&b, ARM_R0, 0x18);
    arm32_movw(&b, ARM_R1, 0x0026);
    arm32_movt(&b, ARM_R1, 0x0002);
    arm32_svc(&b, 0x123456);
    arm32_b(&b, 0);

    uint32_t stub_len = b.off;
    if (has_init) {
        int32_t d = (int32_t)(BM_ARM32_CODE_BASE + stub_len + init_off) -
                    (int32_t)(BM_ARM32_CODE_BASE + init_bl + 8u);
        uint32_t word = 0xEB000000u | (((uint32_t)d >> 2) & 0x00FFFFFFu);
        memcpy(buf + init_bl, &word, 4);
    }
    {
        int32_t d = (int32_t)(BM_ARM32_CODE_BASE + stub_len + entry_off) -
                    (int32_t)(BM_ARM32_CODE_BASE + entry_bl + 8u);
        uint32_t word = 0xEB000000u | (((uint32_t)d >> 2) & 0x00FFFFFFu);
        memcpy(buf + entry_bl, &word, 4);
    }
    return stub_len;
}

static uint32_t emit_startup_stub_thumb(uint8_t *buf, uint32_t cap,
                                       uint32_t entry_off, uint32_t init_off, bool has_init) {
    Arm32Buf b = {buf, 0, cap, false, false};
    uint32_t init_bl = 0, entry_bl = 0;

    thumb_movw(&b, ARM_R0, 0x0000);
    thumb_movt(&b, ARM_R0, 0x4800);
    thumb_mov(&b, ARM_SP, ARM_R0);
    /* Enable VFP: CPACR cp10/cp11 full access, then FPEXC.EN. */
    arm32_emit16(&b, 0xEE11); arm32_emit16(&b, 0x0F50); /* mrc p15,0,r0,c1,c0,2 */
    arm32_emit16(&b, 0xF440); arm32_emit16(&b, 0x0070); /* orr r0,r0,#0x00F00000 */
    arm32_emit16(&b, 0xEE01); arm32_emit16(&b, 0x0F50); /* mcr p15,0,r0,c1,c0,2 */
    arm32_emit16(&b, 0xF04F); arm32_emit16(&b, 0x4080); /* mov r0,#0x40000000 */
    arm32_emit16(&b, 0xEEE8); arm32_emit16(&b, 0x0A10); /* vmsr fpexc,r0 */
    arm32_emit16(&b, 0xF3BF); arm32_emit16(&b, 0x8F6F); /* isb */

    if (has_init) { init_bl = b.off; thumb_bl(&b, 0); }
    entry_bl = b.off;
    thumb_bl(&b, 0);

    arm32_emit16(&b, 0x2018);                            /* movs r0, #0x18 */
    thumb_movw(&b, ARM_R1, 0x0026);
    thumb_movt(&b, ARM_R1, 0x0002);
    thumb_svc(&b, 0xAB);                                 /* semihosting exit */
    arm32_emit16(&b, 0xE7FE);                            /* b . */

    uint32_t stub_len = b.off;
    if (has_init) {
        Arm32Buf t = {buf, init_bl, cap, false, false};
        thumb_bl(&t, (int32_t)(stub_len + init_off) - (int32_t)(init_bl + 4u));
    }
    {
        Arm32Buf t = {buf, entry_bl, cap, false, false};
        thumb_bl(&t, (int32_t)(stub_len + entry_off) - (int32_t)(entry_bl + 4u));
    }
    return stub_len;
}

void cf_bm_arm32_write_elf(const char *out_path, const uint8_t *code, uint32_t code_len,
                          uint32_t entry_off, uint32_t init_off, bool has_init,
                          const uint8_t *str_pool, uint32_t str_len, uint32_t data_used) {
    bool thumb = (g_cf.cli_flags & CLI_DENSITY) != 0;
    uint8_t stub[64];
    uint32_t stub_len = thumb
        ? emit_startup_stub_thumb(stub, sizeof(stub), entry_off, init_off, has_init)
        : emit_startup_stub(stub, sizeof(stub), entry_off, init_off, has_init);

    uint32_t code_sz = stub_len + code_len;
    /* The Thumb emitter patches string references assuming the pool starts at
     * a 4-byte boundary (Thumb code can end 2-mod-4); keep that invariant. */
    uint32_t str_base = (code_sz + 3u) & ~3u;
    uint32_t data_base = (str_base + str_len + 7u) & ~7u;   /* 64-bit globals need 8-byte alignment */
    uint32_t image_sz = data_base + ((data_used + 7u) & ~7u);

    if ((uint64_t)BM_ARM32_CODE_BASE + image_sz > BM_ARM32_STACK_TOP)
        cf_die(0, "ARM32: image (%u B) overruns the stack at 0x%x", image_sz,
               BM_ARM32_STACK_TOP);

    Elf32Ehdr eh;
    memset(&eh, 0, sizeof(eh));
    eh.e_ident[0] = 0x7F; eh.e_ident[1] = 'E'; eh.e_ident[2] = 'L'; eh.e_ident[3] = 'F';
    eh.e_ident[4] = 1;    /* ELFCLASS32 */
    eh.e_ident[5] = 1;    /* ELFDATA2LSB */
    eh.e_ident[6] = 1;    /* EV_CURRENT */
    eh.e_type      = 2;   /* ET_EXEC */
    eh.e_machine   = 40;  /* EM_ARM */
    eh.e_version   = 1;
    eh.e_entry     = BM_ARM32_CODE_BASE | (thumb ? 1u : 0u);
    eh.e_phoff     = sizeof(Elf32Ehdr);
    eh.e_flags     = 0x05000000u; /* EF_ARM_EABI_VER5 */
    eh.e_ehsize    = sizeof(Elf32Ehdr);
    eh.e_phentsize = sizeof(Elf32Phdr);
    eh.e_phnum     = 1;

    Elf32Phdr ph;
    memset(&ph, 0, sizeof(ph));
    ph.p_type   = 1; /* PT_LOAD */
    ph.p_offset = BM_ARM32_SEG_FILE;
    ph.p_vaddr  = ph.p_paddr = BM_ARM32_CODE_BASE;
    ph.p_filesz = str_base + str_len;
    ph.p_memsz  = image_sz;
    ph.p_flags  = 7; /* R|W|X */
    ph.p_align  = 0x1000;

    FILE *fp = fopen(out_path, "wb");
    if (!fp) cf_die(0, "cannot open output file '%s'", out_path);
    fwrite(&eh, 1, sizeof(eh), fp);
    fwrite(&ph, 1, sizeof(ph), fp);
    cf_write_zeros(fp, BM_ARM32_SEG_FILE - (sizeof(eh) + sizeof(ph)));
    fwrite(stub, 1, stub_len, fp);
    if (CF_DEBUG) cf_debug_image(fp, BM_ARM32_CODE_BASE + stub_len);
    if (code_len) fwrite(code, 1, code_len, fp);
    if (str_base > code_sz) cf_write_zeros(fp, str_base - code_sz);
    if (str_len)  fwrite(str_pool, 1, str_len, fp);
    fclose(fp);
}
