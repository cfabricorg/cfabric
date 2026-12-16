/* ============================================================================
 * CFabric - Bare-Metal PowerPC 32-bit ELF32 Writer (--bare-metal --arch=ppc32)
 *
 * Bootable under QEMU's `bamboo` machine (PPC440EP, big-endian):
 *   qemu-system-ppc -M bamboo -nographic -kernel out.elf
 *
 * Memory map:
 *   0x01000000 : 256-byte boot stub (stack, data-arena zeroing, init + main,
 *                then a spin; the harness stops QEMU) - BM_PPC32_BASE
 *   0x01000100 : compiled PowerPC machine code - BM_PPC32_CODE_BASE
 *   after code : string literal pool, then the global data arena
 *   0xef600300 : NS16550A UART console
 *   0x08000000 : stack top (top of the 128 MB RAM window)
 *
 * The image is a single big-endian PT_LOAD segment.
 * ============================================================================ */
#include "cfabric_ir.h"
#include "util.h"

#include <stdio.h>
#include <string.h>

#define PPC_SEG_FILE 0x1000u

static uint32_t put32be(uint8_t *b, uint32_t *p, uint32_t w) {
    b[(*p)++] = (uint8_t)(w >> 24);
    b[(*p)++] = (uint8_t)(w >> 16);
    b[(*p)++] = (uint8_t)(w >> 8);
    b[(*p)++] = (uint8_t)w;
    return w;
}
static uint32_t put16be(uint8_t *b, uint32_t *p, uint16_t w) {
    b[(*p)++] = (uint8_t)(w >> 8);
    b[(*p)++] = (uint8_t)w;
    return w;
}

/* --- instruction encoders for the boot stub --- */
static uint32_t i_d(uint32_t op, uint32_t rt, uint32_t ra, int32_t d) {
    return (op << 26) | (rt << 21) | (ra << 16) | ((uint32_t)d & 0xFFFFu);
}
static uint32_t i_x(uint32_t rt, uint32_t ra, uint32_t rb, uint32_t xo) {
    return (31u << 26) | (rt << 21) | (ra << 16) | (rb << 11) | ((xo & 0x3FFu) << 1);
}
static uint32_t i_b(int32_t off, uint32_t lk) {
    return (18u << 26) | ((uint32_t)off & 0x03FFFFFCu) | lk;
}
static uint32_t i_bc(uint32_t bo, uint32_t bi, int32_t bd) {
    return (16u << 26) | (bo << 21) | (bi << 16) | ((uint32_t)bd & 0xFFFCu);
}

static void emit_insn(uint8_t *buf, uint32_t *p, uint32_t insn) {
    put32be(buf, p, insn);
}

static uint32_t emit_boot_stub(uint8_t *buf, uint32_t cap,
                               uint32_t entry_off, uint32_t init_off, bool has_init,
                               uint32_t data_base, uint32_t data_used) {
    uint32_t p = 0;
    memset(buf, 0, cap);

    /* Stack: r1 = BM_PPC32_STACK_TOP. */
    emit_insn(buf, &p, i_d(15, 1, 0, (int32_t)(BM_PPC32_STACK_TOP >> 16)));      /* lis r1, 0x0800 */
    emit_insn(buf, &p, i_d(24, 1, 1, (int32_t)(BM_PPC32_STACK_TOP & 0xFFFFu)));  /* ori r1, r1, lo */

    /* Enable the FPU (MSR[FP]) before any floating-point code runs. */
    emit_insn(buf, &p, 0x7ca000a6u);   /* mfmsr r5 */
    emit_insn(buf, &p, 0x60a52000u);   /* ori r5, r5, 0x2000 (MSR[FP]) */
    emit_insn(buf, &p, 0x7ca00124u);   /* mtmsr r5 */
    emit_insn(buf, &p, 0x4c00012cu);   /* isync */

    /* Zero the global data arena. */
    if (data_used > 0u) {
        uint32_t dsz = (data_used + 3u) & ~3u;
        /* data_base is relative to the image start: make it absolute. */
        uint32_t dstart = BM_PPC32_BASE + data_base;
        uint32_t end = dstart + dsz;
        emit_insn(buf, &p, i_d(15, 3, 0, (int32_t)(dstart >> 16)));
        emit_insn(buf, &p, i_d(24, 3, 3, (int32_t)(dstart & 0xFFFFu)));
        emit_insn(buf, &p, i_d(15, 4, 0, (int32_t)(end >> 16)));
        emit_insn(buf, &p, i_d(24, 4, 4, (int32_t)(end & 0xFFFFu)));
        emit_insn(buf, &p, i_d(14, 0, 0, 0));                       /* li r0, 0 */
        uint32_t loop = p;
        emit_insn(buf, &p, i_d(36, 0, 3, 0));                       /* stw r0, 0(r3) */
        emit_insn(buf, &p, i_d(14, 3, 3, 4));                       /* addi r3, r3, 4 */
        emit_insn(buf, &p, i_x(3, 4, 0, 0));                        /* cmpw r3, r4 */
        emit_insn(buf, &p, i_bc(12, 0, (int32_t)loop - (int32_t)p)); /* blt .loop */
    }

    /* Call the optional initializer, then main.  Code starts after the stub. */
    if (has_init) {
        int32_t rel = (int32_t)(cap + init_off) - (int32_t)p;
        emit_insn(buf, &p, i_b(rel, 1));
    }
    {
        int32_t rel = (int32_t)(cap + entry_off) - (int32_t)p;
        emit_insn(buf, &p, i_b(rel, 1));
    }

    /* Spin; the harness stops QEMU after the UART output. */
    emit_insn(buf, &p, i_b(0, 0));

    if (p > cap) cf_die(0, "PPC32 boot stub overflows its %u-byte slot (%u bytes used)",
                       (unsigned)cap, p);
    return cap; /* fixed slot: code starts at BM_PPC32_CODE_BASE */
}

void cf_bm_ppc32_write_elf(const char *out_path, const uint8_t *code, uint32_t code_len,
                          uint32_t entry_off, uint32_t init_off, bool has_init,
                          const uint8_t *str_pool, uint32_t str_len, uint32_t data_used) {
    uint8_t stub[256];
    uint32_t code_sz = sizeof(stub) + code_len;
    uint32_t str_base = code_sz;
    uint32_t data_base = (str_base + str_len + 7u) & ~7u;   /* 64-bit globals need 8-byte alignment */
    uint32_t image_sz = data_base + ((data_used + 3u) & ~3u);
    uint32_t stub_len = emit_boot_stub(stub, sizeof(stub), entry_off, init_off, has_init,
                                      data_base, data_used);

    if ((uint64_t)BM_PPC32_BASE + image_sz > BM_PPC32_STACK_TOP)
        cf_die(0, "PPC32: image (%u B) overruns the stack at 0x%x", image_sz,
               BM_PPC32_STACK_TOP);

    /* Big-endian ELF32 header + one PT_LOAD program header. */
    uint8_t eh[52];
    uint32_t p = 0;
    memset(eh, 0, sizeof(eh));
    eh[0] = 0x7F; eh[1] = 'E'; eh[2] = 'L'; eh[3] = 'F';
    eh[4] = 1;    /* ELFCLASS32 */
    eh[5] = 2;    /* ELFDATA2MSB */
    eh[6] = 1;    /* EV_CURRENT */
    p = 16;
    put16be(eh, &p, 2);        /* e_type = ET_EXEC */
    put16be(eh, &p, 20);       /* e_machine = EM_PPC */
    put32be(eh, &p, 1);        /* e_version */
    put32be(eh, &p, BM_PPC32_BASE); /* e_entry */
    put32be(eh, &p, 52);       /* e_phoff */
    put32be(eh, &p, 0);        /* e_shoff */
    put32be(eh, &p, 0);        /* e_flags */
    put16be(eh, &p, 52);       /* e_ehsize */
    put16be(eh, &p, 32);       /* e_phentsize */
    put16be(eh, &p, 1);        /* e_phnum */
    put16be(eh, &p, 40);       /* e_shentsize */
    put16be(eh, &p, 0);        /* e_shnum */
    put16be(eh, &p, 0);        /* e_shstrndx */

    uint8_t ph[32];
    p = 0;
    put32be(ph, &p, 1);        /* PT_LOAD */
    put32be(ph, &p, PPC_SEG_FILE);
    put32be(ph, &p, BM_PPC32_BASE);
    put32be(ph, &p, BM_PPC32_BASE);
    put32be(ph, &p, code_sz + str_len); /* p_filesz */
    put32be(ph, &p, image_sz);          /* p_memsz */
    put32be(ph, &p, 7);        /* R|W|X */
    put32be(ph, &p, 0x1000);   /* p_align */

    FILE *fp = fopen(out_path, "wb");
    if (!fp) cf_die(0, "cannot open output file '%s'", out_path);
    fwrite(eh, 1, sizeof(eh), fp);
    fwrite(ph, 1, sizeof(ph), fp);
    cf_write_zeros(fp, PPC_SEG_FILE - (sizeof(eh) + sizeof(ph)));
    fwrite(stub, 1, stub_len, fp);
    if (CF_DEBUG) cf_debug_image(fp, BM_PPC32_CODE_BASE);
    if (code_len) fwrite(code, 1, code_len, fp);
    if (str_len)  fwrite(str_pool, 1, str_len, fp);
    fclose(fp);
}
