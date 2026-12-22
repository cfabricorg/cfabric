/* ============================================================================
 * CFabric - Bare-Metal MIPS Image Writers
 *
 * `--arch=mips32` (big-endian) and `--target=mipsel-bare` (little-endian) write
 * a bootable ELF32 image for QEMU's `malta` machine:
 *   qemu-system-mips  -M malta -display none -serial null -serial null \
 *                     -serial stdio -kernel out.elf      (big-endian)
 *   qemu-system-mipsel -M malta -display none -serial null -serial null \
 *                     -serial stdio -kernel out.elf      (little-endian)
 *
 * `--arch=ps1` writes a PlayStation 1 PS-X EXE instead: the BIOS loads the
 * payload at 0x80010000 and jumps to it.  The R3000A is little-endian MIPS I.
 *
 * malta memory map (kseg0, cached, 0x80000000 maps to physical 0):
 *   0x80100000 : 256-byte boot stub (stack, data-arena zeroing, init + main,
 *                then a spin; the harness stops QEMU) - BM_MIPS32_BASE
 *   0x80100100 : compiled MIPS machine code - BM_MIPS32_CODE_BASE
 *   after code : string literal pool, then the global data arena
 *   0xbf000900 : FPGA 16550 UART console (third serial port)
 *   0x88000000 : stack top (top of the 128 MB RAM window)
 *
 * PS1 memory map:
 *   0x80010000 : 256-byte boot stub (stack, data-arena zeroing, init + main,
 *                then a spin) - BM_PSX_BASE, also the PS-X EXE entry point
 *   0x80010100 : compiled MIPS machine code - BM_PSX_CODE_BASE
 *   after code : string literal pool, then the global data arena (bss)
 *   0x801FFFF0 : stack top (top of the 2 MB main RAM)
 * ============================================================================ */
#include "cfabric_ir.h"
#include "util.h"

#include <stdio.h>
#include <string.h>

#define MIPS_SEG_FILE 0x1000u
#define PSX_HEADER_SIZE 0x800u

/* Multi-byte scalars follow the target's byte order (malta can be either). */
static uint32_t put32(uint8_t *b, uint32_t *p, uint32_t w) {
    if (cf_mips_le()) {
        b[(*p)++] = (uint8_t)w;
        b[(*p)++] = (uint8_t)(w >> 8);
        b[(*p)++] = (uint8_t)(w >> 16);
        b[(*p)++] = (uint8_t)(w >> 24);
    } else {
        b[(*p)++] = (uint8_t)(w >> 24);
        b[(*p)++] = (uint8_t)(w >> 16);
        b[(*p)++] = (uint8_t)(w >> 8);
        b[(*p)++] = (uint8_t)w;
    }
    return w;
}
static uint32_t put16(uint8_t *b, uint32_t *p, uint16_t w) {
    if (cf_mips_le()) {
        b[(*p)++] = (uint8_t)w;
        b[(*p)++] = (uint8_t)(w >> 8);
    } else {
        b[(*p)++] = (uint8_t)(w >> 8);
        b[(*p)++] = (uint8_t)w;
    }
    return w;
}

/* PS-X EXE header fields are always little-endian (the PS1 is LE). */
static void put32le(uint8_t *b, uint32_t at, uint32_t w) {
    b[at + 0] = (uint8_t)w;
    b[at + 1] = (uint8_t)(w >> 8);
    b[at + 2] = (uint8_t)(w >> 16);
    b[at + 3] = (uint8_t)(w >> 24);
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
    put32(buf, p, insn);
}

static uint32_t emit_boot_stub(uint8_t *buf, uint32_t cap,
                               uint32_t entry_off, uint32_t init_off, bool has_init,
                               uint32_t data_base, uint32_t data_used,
                               uint32_t base, uint32_t code_base,
                               uint32_t stack_top, bool psx) {
    uint32_t p = 0;
    memset(buf, 0, cap);

    /* Stack: $sp = stack_top. */
    emit_insn(buf, &p, m_i(0x0f, 0, 29, (int32_t)(stack_top >> 16)));    /* lui sp, hi */
    emit_insn(buf, &p, m_i(0x0d, 29, 29, (int32_t)(stack_top & 0xFFFFu))); /* ori sp, sp, lo */

    if (!psx) {
        /* Enable the FPU (CP0 Status.CU1) before any floating-point code runs.
         * The PS1's R3000A has no COP1 at all. */
        emit_insn(buf, &p, m_i(0x10, 0, 8, 0x6000));        /* mfc0 t0, $12 */
        emit_insn(buf, &p, m_i(0x0f, 0, 9, 0x2000));        /* lui t1, 0x2000 (CU1) */
        emit_insn(buf, &p, m_r(8, 9, 8, 0x25));             /* or t0, t0, t1 */
        emit_insn(buf, &p, m_i(0x10, 4, 8, 0x6000));        /* mtc0 t0, $12 */
        emit_insn(buf, &p, 0);                             /* nop */
    } else {
        /* Expand DEV8/EXP2 to at least 8 units so PCSX-Redux's debug API at
         * 0x1F802080 is mapped (the same setup as Nugget's crt0). */
        emit_insn(buf, &p, m_i(0x0f, 0, 8, 0x1F80));        /* lui t0, 0x1F80 */
        emit_insn(buf, &p, m_i(0x0d, 8, 8, 0x101C));        /* ori t0, t0, 0x101C */
        emit_insn(buf, &p, m_i(0x23, 8, 10, 0));            /* lw t2, 0(t0) */
        emit_insn(buf, &p, m_i(0x0f, 0, 11, 8));            /* lui t3, 8 */
        emit_insn(buf, &p, m_i(0x0f, 0, 9, 1));             /* lui t1, 1 */
        uint32_t dev8_loop = p;
        emit_insn(buf, &p, m_r(10, 11, 1, 0x2b));           /* sltu at, t2, t3 */
        uint32_t dev8_beq = p;
        emit_insn(buf, &p, m_i(0x04, 1, 0, 0));             /* beq at, zero, done */
        emit_insn(buf, &p, 0);                             /* nop */
        emit_insn(buf, &p, m_r(10, 9, 10, 0x21));           /* addu t2, t2, t1 */
        emit_insn(buf, &p, m_i(0x04, 0, 0,
                              (int32_t)(dev8_loop - (p + 4)) >> 2)); /* b loop */
        emit_insn(buf, &p, 0);                             /* nop */
        uint32_t dev8_done = p;
        emit_insn(buf, &p, m_i(0x2b, 8, 10, 0));            /* sw t2, 0(t0) */
        /* patch the beq displacement */
        uint32_t disp = (dev8_done - (dev8_beq + 4)) >> 2;
        uint32_t w;
        memcpy(&w, buf + dev8_beq, 4);
        if (!cf_mips_le()) w = __builtin_bswap32(w);
        w = (w & 0xFFFF0000u) | (disp & 0xFFFFu);
        if (!cf_mips_le()) w = __builtin_bswap32(w);
        memcpy(buf + dev8_beq, &w, 4);
    }

    /* Zero the global data arena. */
    if (data_used > 0u) {
        uint32_t dsz = (data_used + 3u) & ~3u;
        uint32_t dstart = base + data_base;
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
        emit_insn(buf, &p, m_j(0x03, code_base + init_off)); /* jal init */
        emit_insn(buf, &p, 0);
    }
    emit_insn(buf, &p, m_j(0x03, code_base + entry_off));     /* jal main */
    emit_insn(buf, &p, 0);

    /* Spin; the harness stops QEMU after the UART output, the PS1 keeps the
     * display alive. */
    emit_insn(buf, &p, m_i(0x04, 0, 0, -1));   /* b . */
    emit_insn(buf, &p, 0);

    if (p > cap) cf_die(0, "MIPS boot stub overflows its %u-byte slot (%u bytes used)",
                       (unsigned)cap, p);
    return cap; /* fixed slot: code starts at code_base */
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
                                      data_base, data_used,
                                      BM_MIPS32_BASE, BM_MIPS32_CODE_BASE,
                                      BM_MIPS32_STACK_TOP, false);

    if ((uint64_t)BM_MIPS32_BASE + image_sz > BM_MIPS32_STACK_TOP)
        cf_die(0, "MIPS32: image (%u B) overruns the stack at 0x%x", image_sz,
               BM_MIPS32_STACK_TOP);

    /* ELF32 header + one PT_LOAD program header, in the target's byte order. */
    uint8_t eh[52];
    uint32_t p = 0;
    memset(eh, 0, sizeof(eh));
    eh[0] = 0x7F; eh[1] = 'E'; eh[2] = 'L'; eh[3] = 'F';
    eh[4] = 1;    /* ELFCLASS32 */
    eh[5] = cf_mips_le() ? 1 : 2;   /* ELFDATA2LSB / ELFDATA2MSB */
    eh[6] = 1;    /* EV_CURRENT */
    p = 16;
    put16(eh, &p, 2);        /* e_type = ET_EXEC */
    put16(eh, &p, 8);        /* e_machine = EM_MIPS */
    put32(eh, &p, 1);        /* e_version */
    put32(eh, &p, BM_MIPS32_BASE); /* e_entry */
    put32(eh, &p, 52);       /* e_phoff */
    put32(eh, &p, 0);        /* e_shoff */
    put32(eh, &p, 0x50001001u); /* e_flags: MIPS32, O32, CPIC */
    put16(eh, &p, 52);       /* e_ehsize */
    put16(eh, &p, 32);       /* e_phentsize */
    put16(eh, &p, 1);        /* e_phnum */
    put16(eh, &p, 40);       /* e_shentsize */
    put16(eh, &p, 0);        /* e_shnum */
    put16(eh, &p, 0);        /* e_shstrndx */

    uint8_t ph[32];
    p = 0;
    put32(ph, &p, 1);        /* PT_LOAD */
    put32(ph, &p, MIPS_SEG_FILE);
    put32(ph, &p, BM_MIPS32_BASE); /* p_vaddr */
    put32(ph, &p, BM_MIPS32_BASE); /* p_paddr (kseg0; QEMU translates) */
    put32(ph, &p, code_sz + str_len); /* p_filesz */
    put32(ph, &p, image_sz);          /* p_memsz */
    put32(ph, &p, 7);        /* R|W|X */
    put32(ph, &p, 0x1000);   /* p_align */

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

/* PlayStation 1: a PS-X EXE with a 2 KB header, loaded at 0x80010000. */
void cf_bm_psx_write_exe(const char *out_path, const uint8_t *code, uint32_t code_len,
                        uint32_t entry_off, uint32_t init_off, bool has_init,
                        const uint8_t *str_pool, uint32_t str_len, uint32_t data_used) {
    uint8_t stub[BM_PSX_STUB_SIZE];
    uint32_t code_sz = sizeof(stub) + code_len;
    uint32_t str_base = code_sz;
    uint32_t data_base = (str_base + str_len + 7u) & ~7u;
    uint32_t file_sz = str_base + str_len;   /* everything the loader copies */
    uint32_t stub_len = emit_boot_stub(stub, sizeof(stub), entry_off, init_off, has_init,
                                      data_base, data_used,
                                      BM_PSX_BASE, BM_PSX_CODE_BASE,
                                      BM_PSX_STACK_TOP, true);

    if (BM_PSX_BASE + data_base + ((data_used + 3u) & ~3u) > BM_PSX_STACK_TOP)
        cf_die(0, "PS1: image (%u B of data at 0x%x) overruns the stack at 0x%x",
               data_used, BM_PSX_BASE + data_base, BM_PSX_STACK_TOP);

    uint8_t hdr[PSX_HEADER_SIZE];
    memset(hdr, 0, sizeof(hdr));
    memcpy(hdr, "PS-X EXE", 8);
    put32le(hdr, 0x10, BM_PSX_BASE);          /* initial PC */
    put32le(hdr, 0x14, 0);                    /* initial GP */
    put32le(hdr, 0x18, BM_PSX_BASE);          /* load address */
    put32le(hdr, 0x1C, file_sz);              /* file size after the header */
    put32le(hdr, 0x28, BM_PSX_BASE + data_base); /* bss start */
    put32le(hdr, 0x2C, (data_used + 3u) & ~3u);  /* bss size */
    put32le(hdr, 0x30, BM_PSX_STACK_TOP);     /* initial SP */
    memcpy(hdr + 0x40, "Sony Computer Entertainment Inc. for North America region", 58);

    FILE *fp = fopen(out_path, "wb");
    if (!fp) cf_die(0, "cannot open output file '%s'", out_path);
    fwrite(hdr, 1, sizeof(hdr), fp);
    fwrite(stub, 1, stub_len, fp);
    if (CF_DEBUG) cf_debug_image(fp, BM_PSX_CODE_BASE);
    if (code_len) fwrite(code, 1, code_len, fp);
    if (str_len)  fwrite(str_pool, 1, str_len, fp);
    fclose(fp);
}
