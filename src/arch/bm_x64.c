/* ============================================================================
 * CFabric — Bare-Metal x86-64 Long Mode Multiboot1 ELF32 Writer
 * Produces a tiny Multiboot1 ELF32 kernel image bootable directly via:
 *   qemu-system-x86_64 -nographic -no-reboot -kernel out.elf
 * Boot flow:
 *   1. QEMU loads PT_LOAD[0] at 0x00100000 & PT_LOAD[1] (str_pool) at 0x00180000.
 *   2. 32-bit trampoline @ 0x00100010 builds 1 GB identity 2 MB huge pages
 *      at 0x00200000, enables PAE + SSE + Long Mode (EFER.LME) + Paging,
 *      loads 64-bit GDT, and far-jumps to 64-bit Long Mode @ 0x00100180.
 *   3. 64-bit entry sets RSP = 0x00800000, initializes COM1 (0x3F8),
 *      calls kmain() at 0x00100200 + entry_off, then powers off QEMU.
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

static void put_u16(uint8_t *b, uint32_t *p, uint16_t v) { memcpy(b + *p, &v, 2); *p += 2; }
static void put_u32(uint8_t *b, uint32_t *p, uint32_t v) { memcpy(b + *p, &v, 4); *p += 4; }
static void put_u64(uint8_t *b, uint32_t *p, uint64_t v) { memcpy(b + *p, &v, 8); *p += 8; }

void cf_bm_x64_write_elf(const char *out_path, const uint8_t *code, uint32_t code_len,
                         uint32_t entry_off, uint32_t init_off, bool has_init,
                         const uint8_t *str_pool, uint32_t str_len) {
    /* Build 512-byte boot stub placed at physical 0x00100000 */
    uint8_t stub[512];
    memset(stub, 0x90, sizeof(stub));

    /* 0x0000: 12-byte Multiboot1 header (must be 4B-aligned in first 8 KB) */
    uint32_t p = 0;
    uint32_t mb_magic = 0x1BADB002u;
    uint32_t mb_flags = 0u;
    put_u32(stub, &p, mb_magic);
    put_u32(stub, &p, mb_flags);
    put_u32(stub, &p, (uint32_t)(-(int32_t)(mb_magic + mb_flags)));

    /* 0x0010: 32-bit protected mode entry point (e_entry = 0x00100010) */
    p = 0x10;
    stub[p++] = 0xFA; /* cli */

    /* Zero 16 KB of page tables at 0x00200000: mov edi, 0x200000; xor eax, eax; mov ecx, 4096; rep stosd */
    stub[p++] = 0xBF; put_u32(stub, &p, 0x00200000u);
    stub[p++] = 0x31; stub[p++] = 0xC0;
    stub[p++] = 0xB9; put_u32(stub, &p, 4096u);
    stub[p++] = 0xF3; stub[p++] = 0xAB;

    /* PML4[0] = 0x00201003; PDPT[0] = 0x00202003 */
    stub[p++] = 0xC7; stub[p++] = 0x05; put_u32(stub, &p, 0x00200000u); put_u32(stub, &p, 0x00201003u);
    stub[p++] = 0xC7; stub[p++] = 0x05; put_u32(stub, &p, 0x00201000u); put_u32(stub, &p, 0x00202003u);

    /* Fill 512 2 MB identity-mapped pages in PD @ 0x00202000 (1 GB RAM) */
    /* mov edi, 0x00202000; mov eax, 0x83; mov ecx, 512 */
    stub[p++] = 0xBF; put_u32(stub, &p, 0x00202000u);
    stub[p++] = 0xB8; put_u32(stub, &p, 0x00000083u);
    stub[p++] = 0xB9; put_u32(stub, &p, 512u);
    /* .loop: mov [edi], eax; add eax, 0x200000; add edi, 8; dec ecx; jnz .loop */
    uint32_t loop_p = p;
    stub[p++] = 0x89; stub[p++] = 0x07;                         /* mov [edi], eax */
    stub[p++] = 0x05; put_u32(stub, &p, 0x00200000u);           /* add eax, 0x200000 */
    stub[p++] = 0x83; stub[p++] = 0xC7; stub[p++] = 0x08;       /* add edi, 8 */
    stub[p++] = 0x49;                                           /* dec ecx */
    stub[p++] = 0x75;
    {
        int8_t rel = (int8_t)((int32_t)loop_p - (int32_t)(p + 1));
        stub[p++] = (uint8_t)rel;  /* jnz .loop */
    }

    /* Load CR3 = 0x00200000 */
    stub[p++] = 0xB8; put_u32(stub, &p, 0x00200000u);
    stub[p++] = 0x0F; stub[p++] = 0x22; stub[p++] = 0xD8;       /* mov cr3, eax */

    /* Enable PAE (bit 5) + OSFXSR (bit 9) + OSXMMEXCPT (bit 10) in CR4 */
    stub[p++] = 0x0F; stub[p++] = 0x20; stub[p++] = 0xE0;       /* mov eax, cr4 */
    stub[p++] = 0x0D; put_u32(stub, &p, 0x00000620u);           /* or eax, 0x620 */
    stub[p++] = 0x0F; stub[p++] = 0x22; stub[p++] = 0xE0;       /* mov cr4, eax */

    /* Enable Long Mode in IA32_EFER (MSR 0xC0000080, bit 8 = LME) */
    stub[p++] = 0xB9; put_u32(stub, &p, 0xC0000080u);           /* mov ecx, 0xC0000080 */
    stub[p++] = 0x0F; stub[p++] = 0x32;                         /* rdmsr */
    stub[p++] = 0x0D; put_u32(stub, &p, 0x00000100u);           /* or eax, 0x100 */
    stub[p++] = 0x0F; stub[p++] = 0x30;                         /* wrmsr */

    /* Enable Paging (bit 31) & MP (bit 1), clear EM (bit 2) in CR0 */
    stub[p++] = 0x0F; stub[p++] = 0x20; stub[p++] = 0xC0;       /* mov eax, cr0 */
    stub[p++] = 0x25; put_u32(stub, &p, 0xFFFFFFFBu);           /* and eax, ~4 */
    stub[p++] = 0x0D; put_u32(stub, &p, 0x80000002u);           /* or eax, 0x80000002 */
    stub[p++] = 0x0F; stub[p++] = 0x22; stub[p++] = 0xC0;       /* mov cr0, eax */

    /* Load 64-bit GDT descriptor at 0x00100120: lgdt [0x00100120] */
    stub[p++] = 0x0F; stub[p++] = 0x01; stub[p++] = 0x15; put_u32(stub, &p, 0x00100120u);

    /* Far jump to 64-bit Long Mode code segment 0x08:0x00100180 */
    stub[p++] = 0xEA; put_u32(stub, &p, 0x00100180u); put_u16(stub, &p, 0x0008u);

    /* 0x0100: 64-bit GDT (3 entries = 24 bytes) */
    p = 0x100;
    put_u64(stub, &p, 0x0000000000000000ULL); /* 0x00: null */
    put_u64(stub, &p, 0x00AF9A000000FFFFULL); /* 0x08: 64-bit code */
    put_u64(stub, &p, 0x00AF92000000FFFFULL); /* 0x10: 64-bit data */

    /* 0x0120: GDTR (limit=23, base=0x00100100) */
    p = 0x120;
    put_u16(stub, &p, 23u);
    put_u32(stub, &p, 0x00100100u);

    /* 0x0180: 64-bit Long Mode entry point */
    p = 0x180;
    /* Set data segments to 0x10 */
    stub[p++] = 0x66; stub[p++] = 0xB8; put_u16(stub, &p, 0x0010u);
    stub[p++] = 0x8E; stub[p++] = 0xD8; /* mov ds, ax */
    stub[p++] = 0x8E; stub[p++] = 0xC0; /* mov es, ax */
    stub[p++] = 0x8E; stub[p++] = 0xD0; /* mov ss, ax */

    /* Set 64-bit stack pointer RSP = 0x00800000 (16-byte aligned) */
    stub[p++] = 0x48; stub[p++] = 0xBC; put_u64(stub, &p, 0x0000000000800000ULL);

    if (has_init) {
        uint32_t call_next = p + 5u;
        stub[p++] = 0xE8;
        put_u32(stub, &p, (uint32_t)sizeof(stub) + init_off - call_next);
    }

    /* Call compiled kmain()/main() at 0x00100200 + entry_off */
    uint32_t target_addr = 0x00100200u + entry_off;
    uint32_t call_next   = 0x00100000u + p + 5u;
    stub[p++] = 0xE8;
    put_u32(stub, &p, target_addr - call_next);

    /* Shutdown QEMU via ACPI 0x604 / Bochs 0xB004, then cli; hlt */
    stub[p++] = 0x66; stub[p++] = 0xBA; put_u16(stub, &p, 0x0604u);
    stub[p++] = 0x66; stub[p++] = 0xB8; put_u16(stub, &p, 0x2000u);
    stub[p++] = 0x66; stub[p++] = 0xEF;
    stub[p++] = 0x66; stub[p++] = 0xBA; put_u16(stub, &p, 0xB004u);
    stub[p++] = 0x66; stub[p++] = 0xEF;
    stub[p++] = 0xFA; stub[p++] = 0xF4; stub[p++] = 0xEB; stub[p++] = 0xFD;

    /* Assemble minimal 2-segment Multiboot1 ELF32 file */
    uint32_t seg0_off = 0x1000u; /* file offset of stub+code */
    uint32_t seg0_sz  = (uint32_t)sizeof(stub) + code_len;
    uint32_t seg0_end = seg0_off + seg0_sz;
    uint32_t seg1_off = (seg0_end + 15u) & ~15u;
    uint32_t seg1_sz  = (str_len > 0) ? str_len : 1u;

    Elf32Ehdr eh;
    memset(&eh, 0, sizeof(eh));
    eh.e_ident[0] = 0x7F; eh.e_ident[1] = 'E'; eh.e_ident[2] = 'L'; eh.e_ident[3] = 'F';
    eh.e_ident[4] = 1;    /* ELFCLASS32 */
    eh.e_ident[5] = 1;    /* ELFDATA2LSB */
    eh.e_ident[6] = 1;    /* EV_CURRENT */
    eh.e_type      = 2;   /* ET_EXEC */
    eh.e_machine   = 3;   /* EM_386 (Multiboot1 starts in 32-bit PM) */
    eh.e_version   = 1;
    eh.e_entry     = 0x00100010u;
    eh.e_phoff     = sizeof(Elf32Ehdr);
    eh.e_ehsize    = sizeof(Elf32Ehdr);
    eh.e_phentsize = sizeof(Elf32Phdr);
    eh.e_phnum     = 2;

    Elf32Phdr ph[2];
    memset(ph, 0, sizeof(ph));
    /* PT_LOAD[0]: Boot stub + x86-64 code at 0x00100000 */
    ph[0].p_type   = 1;
    ph[0].p_offset = seg0_off;
    ph[0].p_vaddr  = 0x00100000u;
    ph[0].p_paddr  = 0x00100000u;
    ph[0].p_filesz = seg0_sz;
    ph[0].p_memsz  = seg0_sz;
    ph[0].p_flags  = 7; /* RWX */
    ph[0].p_align  = 0x1000u;

    /* PT_LOAD[1]: String pool at 0x00180000 (BM_X64_STR_BASE) */
    ph[1].p_type   = 1;
    ph[1].p_offset = seg1_off;
    ph[1].p_vaddr  = 0x00180000u;
    ph[1].p_paddr  = 0x00180000u;
    ph[1].p_filesz = seg1_sz;
    ph[1].p_memsz  = seg1_sz;
    ph[1].p_flags  = 4; /* R */
    ph[1].p_align  = 0x1000u;

    FILE *fp = fopen(out_path, "wb");
    if (!fp) cf_die(0, "cannot open output file '%s'", out_path);

    fwrite(&eh, 1, sizeof(eh), fp);
    fwrite(ph, 1, sizeof(ph), fp);

    cf_write_zeros(fp, seg0_off - sizeof(eh) - sizeof(ph));

    fwrite(stub, 1, sizeof(stub), fp);
    if (CF_DEBUG) cf_debug_image(fp, BM_X86_CODE_BASE + sizeof(stub));
    fwrite(code, 1, code_len, fp);
    if (seg0_end < seg1_off) cf_write_zeros(fp, seg1_off - seg0_end);
    if (str_len > 0) fwrite(str_pool, 1, str_len, fp);
    else             cf_write_zeros(fp, 1);

    fclose(fp);
}
