/* ============================================================================
 * CFabric - Bare-Metal OpenRISC 1000 ELF32 Writer (--bare-metal --arch=or1k)
 *
 * Bootable under QEMU's `or1k-sim` machine:
 *   qemu-system-or1k -M or1k-sim -nographic -kernel out.elf
 *
 * Memory map (RAM at 0):
 *   0x00100000 : 256-byte boot stub (stack, data-arena zeroing, init + main,
 *                then a spin; the harness stops QEMU) - BM_OR1K_BASE
 *   0x00100100 : compiled OpenRISC machine code - BM_OR1K_CODE_BASE
 *   after code : string literal pool, then the global data arena
 *   0x90000000 : first NS16550A UART console
 *   0x08000000 : stack top (top of the 128 MB RAM window)
 *
 * The image is a single big-endian PT_LOAD segment.  QEMU loads the ELF at
 * its program-header address and starts at e_entry.
 * ============================================================================ */
#include "cfabric_ir.h"
#include "util.h"

#include <stdio.h>
#include <string.h>

#define OR1K_SEG_FILE 0x1000u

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
static uint32_t i_rr(uint32_t op, uint32_t rd, uint32_t ra, int32_t imm) {
    return (op << 26) | (rd << 21) | (ra << 16) | ((uint32_t)imm & 0xFFFFu);
}
static uint32_t i_j(uint32_t op, int32_t off) {
    return (op << 26) | ((uint32_t)off & 0x03FFFFFFu);
}
static uint32_t i_store(uint32_t base, uint32_t src, int32_t imm) {
    return (0x35u << 26) | ((((uint32_t)imm >> 11) & 0x1Fu) << 21) |
           (base << 16) | (src << 11) | ((uint32_t)imm & 0x7FFu);
}

static void emit_insn(uint8_t *buf, uint32_t *p, uint32_t insn) {
    put32be(buf, p, insn);
}

static uint32_t emit_boot_stub(uint8_t *buf, uint32_t cap,
                               uint32_t entry_off, uint32_t init_off, bool has_init,
                               uint32_t data_base, uint32_t data_used) {
    uint32_t p = 0;
    memset(buf, 0, cap);

    /* Stack: r1 = BM_OR1K_STACK_TOP. */
    emit_insn(buf, &p, i_rr(0x06, 1, 0, (int32_t)(BM_OR1K_STACK_TOP >> 16))); /* l.movhi r1, hi */
    emit_insn(buf, &p, i_rr(0x2a, 1, 1, (int32_t)(BM_OR1K_STACK_TOP & 0xFFFFu))); /* l.ori */

    /* Enable the FPU (SR[FO]) before any floating-point code runs. */
    emit_insn(buf, &p, i_rr(0x2d, 10, 0, 17));       /* l.mfspr r10, r0, SR */
    emit_insn(buf, &p, i_rr(0x2a, 10, 10, 0x8000));  /* l.ori r10, r10, SR_FO */
    emit_insn(buf, &p, (0x30u << 26) | (10u << 11) | 17u); /* l.mtspr r0, r10, SR */
    emit_insn(buf, &p, 0x15000000u);

    /* Zero the global data arena. */
    if (data_used > 0u) {
        uint32_t dsz = (data_used + 3u) & ~3u;
        uint32_t dstart = BM_OR1K_BASE + data_base;
        uint32_t end = dstart + dsz;
        emit_insn(buf, &p, i_rr(0x06, 3, 0, (int32_t)(dstart >> 16)));
        emit_insn(buf, &p, i_rr(0x2a, 3, 3, (int32_t)(dstart & 0xFFFFu)));
        emit_insn(buf, &p, i_rr(0x06, 4, 0, (int32_t)(end >> 16)));
        emit_insn(buf, &p, i_rr(0x2a, 4, 4, (int32_t)(end & 0xFFFFu)));
        uint32_t loop = p;
        emit_insn(buf, &p, i_store(3, 0, 0));                    /* l.sw 0(r3), r0 */
        emit_insn(buf, &p, i_rr(0x27, 3, 3, 4));                 /* l.addi r3, r3, 4 */
        emit_insn(buf, &p, (0x39u << 26) | (4u << 21) | (3u << 16) | (4u << 11)); /* sfltu r3,r4 */
        emit_insn(buf, &p, i_j(0x04, (int32_t)(loop - p) >> 2)); /* l.bf loop */
        emit_insn(buf, &p, 0x15000000u);                         /* l.nop (delay slot) */
    }

    /* Call the optional initializer, then main.  Code starts after the stub. */
    /* l.j/l.jal offsets are relative to the instruction after the jump. */
    if (has_init) {
        int32_t rel = (int32_t)(BM_OR1K_CODE_BASE + init_off) - (int32_t)(BM_OR1K_BASE + p);
        emit_insn(buf, &p, i_j(0x01, rel >> 2));                     /* l.jal init */
        emit_insn(buf, &p, 0x15000000u);
    }
    {
        int32_t rel = (int32_t)(BM_OR1K_CODE_BASE + entry_off) - (int32_t)(BM_OR1K_BASE + p);
        emit_insn(buf, &p, i_j(0x01, rel >> 2));                     /* l.jal main */
        emit_insn(buf, &p, 0x15000000u);
    }

    /* Spin; the harness stops QEMU after the UART output. */
    emit_insn(buf, &p, i_j(0x00, 0));    /* l.j . */
    emit_insn(buf, &p, 0x15000000u);

    if (p > cap) cf_die(0, "OR1K boot stub overflows its %u-byte slot (%u bytes used)",
                       (unsigned)cap, p);
    return cap; /* fixed slot: code starts at BM_OR1K_CODE_BASE */
}

void cf_bm_or1k_write_elf(const char *out_path, const uint8_t *code, uint32_t code_len,
                          uint32_t entry_off, uint32_t init_off, bool has_init,
                          const uint8_t *str_pool, uint32_t str_len, uint32_t data_used) {
    uint8_t stub[256];
    uint32_t code_sz = sizeof(stub) + code_len;
    uint32_t str_base = code_sz;
    uint32_t data_base = (str_base + str_len + 7u) & ~7u;   /* 64-bit globals need 8-byte alignment */
    uint32_t image_sz = data_base + ((data_used + 3u) & ~3u);
    uint32_t stub_len = emit_boot_stub(stub, sizeof(stub), entry_off, init_off, has_init,
                                      data_base, data_used);

    if ((uint64_t)BM_OR1K_BASE + image_sz > BM_OR1K_STACK_TOP)
        cf_die(0, "OR1K: image (%u B) overruns the stack at 0x%x", image_sz,
               BM_OR1K_STACK_TOP);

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
    put16be(eh, &p, 92);       /* e_machine = EM_OPENRISC */
    put32be(eh, &p, 1);        /* e_version */
    put32be(eh, &p, BM_OR1K_BASE); /* e_entry */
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
    put32be(ph, &p, OR1K_SEG_FILE);
    put32be(ph, &p, BM_OR1K_BASE); /* p_vaddr */
    put32be(ph, &p, BM_OR1K_BASE); /* p_paddr */
    put32be(ph, &p, image_sz);     /* p_filesz: include the arena so the FDT
                                   * QEMU places after the image cannot land
                                   * inside it */
    put32be(ph, &p, image_sz);     /* p_memsz */
    put32be(ph, &p, 7);        /* R|W|X */
    put32be(ph, &p, 0x1000);   /* p_align */

    FILE *fp = fopen(out_path, "wb");
    if (!fp) cf_die(0, "cannot open output file '%s'", out_path);
    fwrite(eh, 1, sizeof(eh), fp);
    fwrite(ph, 1, sizeof(ph), fp);
    cf_write_zeros(fp, OR1K_SEG_FILE - (sizeof(eh) + sizeof(ph)));
    fwrite(stub, 1, stub_len, fp);
    if (CF_DEBUG) cf_debug_image(fp, BM_OR1K_CODE_BASE);
    if (code_len) fwrite(code, 1, code_len, fp);
    if (str_len)  fwrite(str_pool, 1, str_len, fp);
    /* Pad the data arena so p_filesz covers it (zeros). */
    if (image_sz > code_sz + str_len)
        cf_write_zeros(fp, image_sz - (code_sz + str_len));
    fclose(fp);
}
