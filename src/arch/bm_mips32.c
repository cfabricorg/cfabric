/* ============================================================================
 * CFabric - Bare-Metal MIPS32 ELF32 Writer (--bare-metal --arch=mips32)
 *
 * Bootable under QEMU's `malta` machine (big-endian MIPS32, O32):
 *   qemu-system-mips -M malta -display none -serial null -serial null \
 *                    -serial stdio -kernel out.elf
 *
 * Memory map (kseg0, cached, 0x80000000 maps to physical 0):
 *   0x80100000 : 256-byte boot stub (stack, data-arena zeroing, init + main,
 *                then a spin; the harness stops QEMU) - BM_MIPS32_BASE
 *   0x80100100 : compiled MIPS machine code - BM_MIPS32_CODE_BASE
 *   after code : string literal pool, then the global data arena
 *   0xbf000900 : FPGA 16550 UART console (third serial port)
 *   0x88000000 : stack top (top of the 128 MB RAM window)
 *
 * The image is a single big-endian PT_LOAD segment.  QEMU's malta loader
 * translates kseg0 program-header addresses to physical memory.  The image
 * starts at physical 0x100000, clear of the argument/environment block that
 * QEMU's malta bootloader writes at physical 0x2000 (an overlap there makes
 * QEMU refuse to boot).
 * ============================================================================ */
#include "cfabric_ir.h"
#include "util.h"

#include <stdio.h>
#include <string.h>

#define MIPS_SEG_FILE 0x1000u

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
static uint32_t m_i(uint32_t op, uint32_t rs, uint32_t rt, int32_t imm) {
    return (op << 26) | (rs << 21) | (rt << 16) | ((uint32_t)imm & 0xFFFFu);
}
static uint32_t m_j(uint32_t op, uint32_t target) {
    return (op << 26) | ((target >> 2) & 0x03FFFFFFu);
}
static uint32_t m_r(uint32_t rs, uint32_t rt, uint32_t rd, uint32_t fn) {
    return (rs << 21) | (rt << 16) | (rd << 11) | fn;
}

static void emit_insn(uint8_t *buf, uint32_t *p, uint32_t insn) {
    put32be(buf, p, insn);
}

static uint32_t emit_boot_stub(uint8_t *buf, uint32_t cap,
                               uint32_t entry_off, uint32_t init_off, bool has_init,
                               uint32_t data_base, uint32_t data_used) {
    uint32_t p = 0;
    memset(buf, 0, cap);

    /* Stack: $sp = BM_MIPS32_STACK_TOP. */
    emit_insn(buf, &p, m_i(0x0f, 0, 29, (int32_t)(BM_MIPS32_STACK_TOP >> 16)));    /* lui sp, hi */
    emit_insn(buf, &p, m_i(0x0d, 29, 29, (int32_t)(BM_MIPS32_STACK_TOP & 0xFFFFu))); /* ori sp, sp, lo */

    /* Enable the FPU (CP0 Status.CU1) before any floating-point code runs. */
    emit_insn(buf, &p, m_i(0x10, 0, 8, 0x6000));        /* mfc0 t0, $12 */
    emit_insn(buf, &p, m_i(0x0f, 0, 9, 0x2000));        /* lui t1, 0x2000 (CU1) */
    emit_insn(buf, &p, m_r(8, 9, 8, 0x25));             /* or t0, t0, t1 */
    emit_insn(buf, &p, m_i(0x10, 4, 8, 0x6000));        /* mtc0 t0, $12 */
    emit_insn(buf, &p, 0);                             /* nop */

    /* Zero the global data arena. */
    if (data_used > 0u) {
        uint32_t dsz = (data_used + 3u) & ~3u;
        uint32_t dstart = BM_MIPS32_BASE + data_base;
        uint32_t end = dstart + dsz;
        emit_insn(buf, &p, m_i(0x0f, 0, 8, (int32_t)(dstart >> 16)));
        emit_insn(buf, &p, m_i(0x0d, 8, 8, (int32_t)(dstart & 0xFFFFu)));
        emit_insn(buf, &p, m_i(0x0f, 0, 9, (int32_t)(end >> 16)));
        emit_insn(buf, &p, m_i(0x0d, 9, 9, (int32_t)(end & 0xFFFFu)));
        uint32_t loop = p;
        emit_insn(buf, &p, m_i(0x2b, 8, 0, 0));                /* sw zero, 0(t0) */
        emit_insn(buf, &p, m_i(0x09, 8, 8, 4));                /* addiu t0, t0, 4 */
        emit_insn(buf, &p, m_r(8, 9, 1, 0x2b));                /* sltu at, t0, t1 */
        emit_insn(buf, &p, m_i(0x05, 1, 0, (int32_t)(loop - (p + 4)) >> 2)); /* bne at,zero,loop */
        emit_insn(buf, &p, 0);                                 /* nop (delay slot) */
    }

    /* Call the optional initializer, then main.  Code starts after the stub. */
    if (has_init) {
        emit_insn(buf, &p, m_j(0x03, BM_MIPS32_CODE_BASE + init_off)); /* jal init */
        emit_insn(buf, &p, 0);
    }
    emit_insn(buf, &p, m_j(0x03, BM_MIPS32_CODE_BASE + entry_off));     /* jal main */
    emit_insn(buf, &p, 0);

    /* Spin; the harness stops QEMU after the UART output. */
    emit_insn(buf, &p, m_i(0x04, 0, 0, -1));   /* b . */
    emit_insn(buf, &p, 0);

    if (p > cap) cf_die(0, "MIPS32 boot stub overflows its %u-byte slot (%u bytes used)",
                       (unsigned)cap, p);
    return cap; /* fixed slot: code starts at BM_MIPS32_CODE_BASE */
}

void cf_bm_mips32_write_elf(const char *out_path, const uint8_t *code, uint32_t code_len,
                           uint32_t entry_off, uint32_t init_off, bool has_init,
                           const uint8_t *str_pool, uint32_t str_len, uint32_t data_used) {
    uint8_t stub[256];
    uint32_t code_sz = sizeof(stub) + code_len;
    uint32_t str_base = code_sz;
    uint32_t data_base = (str_base + str_len + 7u) & ~7u;   /* 64-bit globals need 8-byte alignment */
    uint32_t image_sz = data_base + ((data_used + 3u) & ~3u);
    uint32_t stub_len = emit_boot_stub(stub, sizeof(stub), entry_off, init_off, has_init,
                                      data_base, data_used);

    if ((uint64_t)BM_MIPS32_BASE + image_sz > BM_MIPS32_STACK_TOP)
        cf_die(0, "MIPS32: image (%u B) overruns the stack at 0x%x", image_sz,
               BM_MIPS32_STACK_TOP);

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
    put16be(eh, &p, 8);        /* e_machine = EM_MIPS */
    put32be(eh, &p, 1);        /* e_version */
    put32be(eh, &p, BM_MIPS32_BASE); /* e_entry */
    put32be(eh, &p, 52);       /* e_phoff */
    put32be(eh, &p, 0);        /* e_shoff */
    put32be(eh, &p, 0x50001001u); /* e_flags: MIPS32, O32, CPIC */
    put16be(eh, &p, 52);       /* e_ehsize */
    put16be(eh, &p, 32);       /* e_phentsize */
    put16be(eh, &p, 1);        /* e_phnum */
    put16be(eh, &p, 40);       /* e_shentsize */
    put16be(eh, &p, 0);        /* e_shnum */
    put16be(eh, &p, 0);        /* e_shstrndx */

    uint8_t ph[32];
    p = 0;
    put32be(ph, &p, 1);        /* PT_LOAD */
    put32be(ph, &p, MIPS_SEG_FILE);
    put32be(ph, &p, BM_MIPS32_BASE); /* p_vaddr */
    put32be(ph, &p, BM_MIPS32_BASE); /* p_paddr (kseg0; QEMU translates) */
    put32be(ph, &p, code_sz + str_len); /* p_filesz */
    put32be(ph, &p, image_sz);          /* p_memsz */
    put32be(ph, &p, 7);        /* R|W|X */
    put32be(ph, &p, 0x1000);   /* p_align */

    FILE *fp = fopen(out_path, "wb");
    if (!fp) cf_die(0, "cannot open output file '%s'", out_path);
    fwrite(eh, 1, sizeof(eh), fp);
    fwrite(ph, 1, sizeof(ph), fp);
    cf_write_zeros(fp, MIPS_SEG_FILE - (sizeof(eh) + sizeof(ph)));
    fwrite(stub, 1, stub_len, fp);
    if (CF_DEBUG) cf_debug_image(fp, BM_MIPS32_CODE_BASE);
    if (code_len) fwrite(code, 1, code_len, fp);
    if (str_len)  fwrite(str_pool, 1, str_len, fp);
    fclose(fp);
}
