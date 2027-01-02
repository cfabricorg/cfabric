/* ============================================================================
 * CFabric - Bare-Metal RISC-V 32-bit M-Mode ELF32 Writer (--bare-metal --arch=rv32)
 *
 * Bootable under QEMU's RISC-V "virt" machine:
 *   qemu-system-riscv32 -M virt -bios none -nographic -kernel out.elf
 *
 * Memory map (QEMU virt DRAM @ 0x80000000):
 *   0x80000000 : 256-byte M-mode boot stub (park secondary harts, enable the
 *                FPU, set sp=0x81000000, zero the data arena, call init + main,
 *                then power off through the SiFive test finisher)
 *   0x80000100 : compiled RV32IMAFD machine code + literal pool
 *   0x80180000 : string literal pool (BM_RV32_STR_BASE)
 *   0x80200000 : zero-initialised global/static data arena (BM_RV32_DATA_BASE)
 *
 * The stub slot is fixed at 256 bytes so the code starts at BM_RV32_CODE_BASE.
 * ============================================================================ */
#include "cfabric_ir.h"
#include "util.h"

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

#define RV32_SEG_FILE 0x1000u

static inline uint32_t put32(uint8_t *b, uint32_t *p, uint32_t w) {
    memcpy(b + *p, &w, 4);
    *p += 4;
    return w;
}

/* RV32I encoders used only by the boot stub. */
static inline uint32_t e_i(int32_t imm, uint32_t rs1, uint32_t f3, uint32_t rd, uint32_t op) {
    return (((uint32_t)imm & 0xFFFu) << 20) | (rs1 << 15) | (f3 << 12) | (rd << 7) | op;
}
static inline uint32_t e_s(int32_t imm, uint32_t rs2, uint32_t rs1, uint32_t f3, uint32_t op) {
    uint32_t u = (uint32_t)imm;
    return (((u >> 5) & 0x7Fu) << 25) | (rs2 << 20) | (rs1 << 15) | (f3 << 12) |
           ((u & 0x1Fu) << 7) | op;
}
static inline uint32_t e_b(int32_t off, uint32_t rs2, uint32_t rs1, uint32_t f3) {
    uint32_t u = (uint32_t)off;
    return (((u >> 12) & 1u) << 31) | (((u >> 5) & 0x3Fu) << 25) | (rs2 << 20) |
           (rs1 << 15) | (f3 << 12) | (((u >> 1) & 0xFu) << 8) |
           (((u >> 11) & 1u) << 7) | 0x63u;
}
static inline uint32_t e_u(uint32_t imm20, uint32_t rd, uint32_t op) {
    return ((imm20 & 0xFFFFFu) << 12) | (rd << 7) | op;
}
static inline uint32_t e_j(int32_t off, uint32_t rd) {
    uint32_t u = (uint32_t)off;
    return (((u >> 20) & 1u) << 31) | (((u >> 1) & 0x3FFu) << 21) |
           (((u >> 11) & 1u) << 20) | (((u >> 12) & 0xFFu) << 12) | (rd << 7) | 0x6Fu;
}

#define X_ZERO 0u
#define X_RA   1u
#define X_SP   2u
#define X_T0   5u
#define X_T1   6u

/* Materialise a 32-bit constant in rd. */
static void stub_li(uint8_t *out, uint32_t *p, uint32_t rd, uint32_t val) {
    if (val < 0x800u || val >= 0xFFFFF800u) {
        put32(out, p, e_i((int32_t)val, X_ZERO, 0, rd, 0x13));
        return;
    }
    uint32_t hi = (val + 0x800u) >> 12;
    int32_t lo = (int32_t)(val - (hi << 12));
    put32(out, p, e_u(hi & 0xFFFFFu, rd, 0x37));
    if (lo) put32(out, p, e_i(lo, rd, 0, rd, 0x13));
}

static uint32_t emit_boot_stub(uint8_t *buf, uint32_t cap,
                               uint32_t entry_off, uint32_t init_off, bool has_init,
                               uint32_t data_used) {
    uint32_t p = 0;
    memset(buf, 0, cap);

    /* 1. hart 0 boots; every other hart parks. */
    put32(buf, &p, e_i(0xF14, X_ZERO, 2, X_T0, 0x73));          /* csrr t0, mhartid */
    uint32_t b_main = p;
    put32(buf, &p, e_b(0, X_ZERO, X_T0, 0));                    /* beqz t0, .main */
    uint32_t park = p;
    put32(buf, &p, 0x10500073u);                                /* wfi */
    put32(buf, &p, e_j((int32_t)park - (int32_t)p, X_ZERO));    /* j .park */

    /* 2. boot hart: enable the FPU (mstatus.FS = Dirty). */
    uint32_t main_lbl = p;
    {
        uint32_t w = e_b((int32_t)main_lbl - (int32_t)b_main, X_ZERO, X_T0, 0);
        memcpy(buf + b_main, &w, 4);
    }
    if (!cf_rv32_integer()) {
        stub_li(buf, &p, X_T1, 0x6000u);
        put32(buf, &p, e_i(0x300, X_T1, 2, X_ZERO, 0x73)); /* csrs mstatus, t1 */
    }
    stub_li(buf, &p, X_SP, BM_RV32_STACK_TOP);
    put32(buf, &p, 0x0FF0000Fu);                                /* fence */

    /* 3. Zero the global data arena. */
    if (data_used > 0u) {
        uint32_t dsz = (data_used + 3u) & ~3u;
        stub_li(buf, &p, X_T0, BM_RV32_DATA_BASE);
        stub_li(buf, &p, X_T1, dsz);
        put32(buf, &p, (X_T1 << 20) | (X_T0 << 15) | (X_T1 << 7) | 0x33u); /* add t1, t0, t1 */
        uint32_t zloop = p;
        put32(buf, &p, e_s(0, X_ZERO, X_T0, 2, 0x23));          /* sw zero, 0(t0) */
        put32(buf, &p, e_i(4, X_T0, 0, X_T0, 0x13));            /* addi t0, t0, 4 */
        put32(buf, &p, e_b((int32_t)zloop - (int32_t)p, X_T1, X_T0, 6)); /* bltu t0, t1, .zloop */
    }

    /* 4. Optional global initializer, then main.  Code follows the fixed
     *    256-byte stub slot. */
    if (has_init) {
        uint32_t at = p;
        put32(buf, &p, e_j(0, X_RA));
        uint32_t w = e_j((int32_t)(cap + init_off) - (int32_t)at, X_RA);
        memcpy(buf + at, &w, 4);
    }
    {
        uint32_t at = p;
        put32(buf, &p, e_j(0, X_RA));
        uint32_t w = e_j((int32_t)(cap + entry_off) - (int32_t)at, X_RA);
        memcpy(buf + at, &w, 4);
    }

    /* 5. Power off through the SiFive test finisher. */
    stub_li(buf, &p, X_T0, 0x100000u);
    stub_li(buf, &p, X_T1, 0x5555u);
    put32(buf, &p, e_s(0, X_T1, X_T0, 2, 0x23));                /* sw t1, 0(t0) */
    put32(buf, &p, e_j(0, X_ZERO));                             /* j . */

    if (p > cap) cf_die(0, "RV32 boot stub overflows its %u-byte slot (%u bytes used)",
                       (unsigned)cap, p);
    return cap; /* fixed slot: the code starts at BM_RV32_CODE_BASE */
}

void cf_bm_rv32_write_elf(const char *out_path, const uint8_t *code, uint32_t code_len,
                         uint32_t entry_off, uint32_t init_off, bool has_init,
                         const uint8_t *str_pool, uint32_t str_len, uint32_t data_used) {
    uint8_t stub[256];
    uint32_t stub_len = emit_boot_stub(stub, sizeof(stub), entry_off, init_off, has_init, data_used);

    uint32_t code_sz = stub_len + code_len;
    uint32_t str_base = code_sz;
    uint32_t data_base = (str_base + str_len + 7u) & ~7u;   /* 64-bit globals need 8-byte alignment */
    uint32_t image_sz = data_base + ((data_used + 3u) & ~3u);

    if ((uint64_t)BM_RV32_BASE + image_sz > BM_RV32_STACK_TOP)
        cf_die(0, "RV32: image (%u B) overruns the stack at 0x%x", image_sz,
               BM_RV32_STACK_TOP);

    Elf32Ehdr eh;
    memset(&eh, 0, sizeof(eh));
    eh.e_ident[0] = 0x7F; eh.e_ident[1] = 'E'; eh.e_ident[2] = 'L'; eh.e_ident[3] = 'F';
    eh.e_ident[4] = 1;    /* ELFCLASS32 */
    eh.e_ident[5] = 1;    /* ELFDATA2LSB */
    eh.e_ident[6] = 1;    /* EV_CURRENT */
    eh.e_type      = 2;   /* ET_EXEC */
    eh.e_machine   = 243; /* EM_RISCV */
    eh.e_version   = 1;
    eh.e_entry     = BM_RV32_BASE;
    eh.e_phoff     = sizeof(Elf32Ehdr);
    eh.e_flags     = cf_rv32_integer() ? 0u : 4u; /* ILP32 vs ILP32D */
    if (g_cf.cli_flags & CLI_DENSITY)
        eh.e_flags |= 0x00000001u; /* EF_RISCV_RVC */
    eh.e_ehsize    = sizeof(Elf32Ehdr);
    eh.e_phentsize = sizeof(Elf32Phdr);
    eh.e_phnum     = 1;

    Elf32Phdr ph;
    memset(&ph, 0, sizeof(ph));
    ph.p_type   = 1; /* PT_LOAD */
    ph.p_offset = RV32_SEG_FILE;
    ph.p_vaddr  = ph.p_paddr = BM_RV32_BASE;
    ph.p_filesz = code_sz + str_len;
    ph.p_memsz  = image_sz;
    ph.p_flags  = 7; /* R|W|X */
    ph.p_align  = 0x1000;

    FILE *fp = fopen(out_path, "wb");
    if (!fp) cf_die(0, "cannot open output file '%s'", out_path);
    fwrite(&eh, 1, sizeof(eh), fp);
    fwrite(&ph, 1, sizeof(ph), fp);
    cf_write_zeros(fp, RV32_SEG_FILE - (sizeof(eh) + sizeof(ph)));
    fwrite(stub, 1, stub_len, fp);
    if (CF_DEBUG) cf_debug_image(fp, BM_RV32_CODE_BASE);
    if (code_len) fwrite(code, 1, code_len, fp);
    if (str_len)  fwrite(str_pool, 1, str_len, fp);
    fclose(fp);
}
