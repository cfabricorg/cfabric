/* ============================================================================
 * CFabric - Hitachi SuperH SH-2 Bare-Metal Image Writers
 *
 *   .ss / Saturn : Sega Saturn boot ROM cartridge.  The boot ROM copies the
 *                  IP (initial program) at the start of the cartridge to work
 *                  RAM 0x06010000 and starts it; the AIP (application initial
 *                  program) at +0x1000 runs our code.
 *   ELF          : plain SH-2 executable for QEMU's sh4 user-mode emulator
 *                  (used by the test suite; Linux write/exit via trapa #0x10).
 * ============================================================================ */
#include "cfabric_ir.h"
#include "sh2_enc.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SH2_ELF_BASE       0x00010000u
#define SH2_ELF_OFFSET     0x1000u

#define SATURN_IP_SIZE     0x8000u
#define SATURN_STACK_TOP  0x060F0000u
#define SATURN_ROM_MIN     0x00020000u

static void put32be(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static void put16be(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void put_field(uint8_t *p, const char *s, uint32_t n) {
    uint32_t i = 0;
    while (s[i] && i < n) { p[i] = (uint8_t)s[i]; i++; }
    while (i < n) p[i++] = ' ';
}

/* ---- Startup stubs ----------------------------------------------------- */

/* ELF stub (32 bytes) at 0x10000:
 *   mov.l @(3,PC),r0 ; jsr @r0 ; nop ; mov.l @(3,PC),r0 ; jsr @r0 ; nop ;
 *   bra +4 ; nop ; .long init ; .long main ;
 *   mov r0,r4 ; mov #1,r3 ; trapa #0x10 ; nop
 */
static void emit_elf_stub(uint8_t *p, uint32_t init_off, uint32_t main_off, bool has_init) {
    Sh2Buf b = {p, 0, CF_SH2_ELF_STUB_LEN, false};
    sh2_movl_load_pcrel(&b, 3, SH2_R0);      /* mov.l @(3,PC),r0 */
    sh2_jsr(&b, SH2_R0);
    sh2_nop(&b);
    sh2_movl_load_pcrel(&b, 3, SH2_R0);      /* mov.l @(3,PC),r0 */
    sh2_jsr(&b, SH2_R0);
    sh2_nop(&b);
    sh2_bra(&b, 4);
    sh2_nop(&b);
    sh2_put16(&b, 0);                        /* literal: init address */
    sh2_put16(&b, 0);
    sh2_put16(&b, 0);                        /* literal: main address */
    sh2_put16(&b, 0);
    put32be(p + 16, SH2_ELF_BASE + CF_SH2_ELF_STUB_LEN + init_off);
    put32be(p + 20, SH2_ELF_BASE + CF_SH2_ELF_STUB_LEN + main_off);
    sh2_mov_rr(&b, SH2_R0, SH2_R4);
    sh2_mov_imm(&b, 1, SH2_R3);
    sh2_put16(&b, 0xC310);                  /* trapa #0x10 (Linux syscall) */
    sh2_nop(&b);
    if (b.off != CF_SH2_ELF_STUB_LEN) cf_die(0, "internal: SH-2 ELF stub length");
    if (!has_init) put16be(p + 2, 0x0009);  /* no init core: skip the call */
}

/* Saturn stub (32 bytes) at 0x06011000:
 *   mov.l @(4,PC),r15 ; mov.l @(5,PC),r0 ; jsr @r0 ; nop ;
 *   mov.l @(4,PC),r0 ; jsr @r0 ; nop ; bra -2 ; nop ; nop ;
 *   .long stack ; .long init ; .long main
 */
static void emit_saturn_stub(uint8_t *p, uint32_t init_off, uint32_t main_off, bool has_init,
                             uint32_t base) {
    Sh2Buf b = {p, 0, CF_SH2_SATURN_STUB_LEN, false};
    sh2_movl_load_pcrel(&b, 4, SH2_R15);     /* mov.l @(4,PC),r15 */
    sh2_movl_load_pcrel(&b, 5, SH2_R0);      /* mov.l @(5,PC),r0  */
    sh2_jsr(&b, SH2_R0);
    sh2_nop(&b);
    sh2_movl_load_pcrel(&b, 4, SH2_R0);      /* mov.l @(4,PC),r0  */
    sh2_jsr(&b, SH2_R0);
    sh2_nop(&b);
    sh2_bra(&b, -2);
    sh2_nop(&b);
    sh2_nop(&b);
    put32be(p + 20, SATURN_STACK_TOP);
    put32be(p + 24, base + CF_SH2_SATURN_STUB_LEN + init_off);
    put32be(p + 28, base + CF_SH2_SATURN_STUB_LEN + main_off);
    if (b.off != 20) cf_die(0, "internal: SH-2 Saturn stub length");
    if (!has_init) put16be(p + 4, 0x0009);  /* no init core: skip the call */
}

/* ---- QEMU ELF ---------------------------------------------------------- */

static void write_sh2_elf(const char *out_path, const uint8_t *code, uint32_t code_len,
                          uint32_t entry_off, uint32_t init_off, bool has_init,
                          const uint8_t *str_pool, uint32_t str_len, uint32_t data_used) {
    uint8_t stub[CF_SH2_ELF_STUB_LEN];
    emit_elf_stub(stub, init_off, entry_off, has_init);

    uint32_t str_base = code_len;
    uint32_t payload = CF_SH2_ELF_STUB_LEN + str_base + str_len;
    uint32_t memsz = payload + data_used;
    uint32_t total = SH2_ELF_OFFSET + payload;

    uint8_t *img = (uint8_t *)calloc(1, total);
    if (!img) cf_die(0, "out of memory allocating SH-2 ELF");

    /* ELF32 header, big-endian, EM_SH. */
    uint8_t *e = img;
    e[0] = 0x7F; e[1] = 'E'; e[2] = 'L'; e[3] = 'F';
    e[4] = 1;    /* ELFCLASS32 */
    e[5] = 2;    /* ELFDATA2MSB */
    e[6] = 1;    /* EV_CURRENT */
    put16be(e + 16, 2);            /* e_type = ET_EXEC */
    put16be(e + 18, 42);           /* e_machine = EM_SH */
    put32be(e + 20, 1);            /* e_version */
    put32be(e + 24, SH2_ELF_BASE); /* e_entry */
    put32be(e + 28, 52);           /* e_phoff */
    put32be(e + 32, 0);            /* e_shoff */
    put32be(e + 36, 0);            /* e_flags */
    put16be(e + 40, 52);           /* e_ehsize */
    put16be(e + 42, 32);           /* e_phentsize */
    put16be(e + 44, 1);            /* e_phnum */
    put16be(e + 46, 0);            /* e_shentsize */
    put16be(e + 48, 0);            /* e_shnum */
    put16be(e + 50, 0);            /* e_shstrndx */

    uint8_t *ph = img + 52;
    put32be(ph + 0, 1);                    /* PT_LOAD */
    put32be(ph + 4, SH2_ELF_OFFSET);       /* p_offset */
    put32be(ph + 8, SH2_ELF_BASE);         /* p_vaddr */
    put32be(ph + 12, SH2_ELF_BASE);        /* p_paddr */
    put32be(ph + 16, payload);             /* p_filesz */
    put32be(ph + 20, memsz);               /* p_memsz */
    put32be(ph + 24, 7);                   /* p_flags = R|W|X */
    put32be(ph + 28, 0x1000);              /* p_align */

    memcpy(img + SH2_ELF_OFFSET, stub, CF_SH2_ELF_STUB_LEN);
    memcpy(img + SH2_ELF_OFFSET + CF_SH2_ELF_STUB_LEN, code, code_len);
    if (str_len && str_pool)
        memcpy(img + SH2_ELF_OFFSET + CF_SH2_ELF_STUB_LEN + str_base, str_pool, str_len);

    bool ok = cf_write_file(out_path, img, total);
    free(img);
    if (!ok) cf_die(0, "cannot write '%s'", out_path);
}

/* ---- Sega Saturn initial program --------------------------------------- */

#define SATURN_IP_SECTORS   (SATURN_IP_SIZE / 2048u)   /* 16 */
#define SATURN_ISO_MIN      300u                      /* Red Book minimum track */

/* The boot ROM copies the IP into work RAM and runs it.  The disc boot path
 * (as documented by the saturn-open-bios project and Sega's Boot ROM manual)
 * loads it at 0x06002000, runs the security code, then the AIP at +0x1000,
 * which hands over to the first file of the ISO9660 root at its 1st-read
 * address.  The ROM cartridge path uses the same IP structure loaded at
 * 0x06010000. */
#define SAT_CD_IP_BASE      0x06002000u
#define SAT_CD_AIP_BASE     0x06003000u
#define SAT_CD_PROG_BASE    0x06010000u
#define SAT_CART_IP_BASE    0x06010000u
#define SAT_CART_AIP_BASE   0x06011000u

static void put16_both(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;        p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static void put32_both(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;        p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
    put32be(p + 4, v);
}

/* System ID, security code area and AIP entry point for one IP. */
static void build_ip(uint8_t *ip, uint32_t ip_base, uint32_t aip_base,
                     uint32_t first_addr, uint32_t first_size) {
    put_field(ip + 0x00, "SEGA SEGASATURN ", 16);
    put_field(ip + 0x10, "CFABRIC", 16);
    put_field(ip + 0x20, "T-0000001 ", 10);
    put_field(ip + 0x2A, "V1.000", 6);
    put_field(ip + 0x30, "20261223", 8);
    put_field(ip + 0x38, "CD-1/1  ", 8);
    put_field(ip + 0x40, "JTU", 16);         /* area symbols */
    put_field(ip + 0x50, "J", 16);           /* peripherals */
    put_field(ip + 0x60, "CFABRIC SATURN MANDELBROT", 128);
    put32be(ip + 0xE0, SATURN_IP_SIZE);      /* IP size                    */
    put32be(ip + 0xE4, aip_base);            /* application initial program */
    put32be(ip + 0xE8, 0);                   /* master stack (0 = default)  */
    put32be(ip + 0xEC, 0);                   /* slave stack                 */
    put32be(ip + 0xF0, first_addr);          /* 1st read address            */
    put32be(ip + 0xF4, first_size);          /* 1st read size (0 = whole)   */

    /* Security code area (0x100-0xDFF).  Sega's security code is checked by
     * a real boot ROM; when a user IP.BIN is supplied its security and area
     * blocks (and area symbols) are spliced in.  Otherwise a branch to our
     * AIP entry lets lenient loaders proceed. */
    const uint8_t *src = NULL;
    static uint8_t ipbuf[0x1000];
    if (g_cf.saturn_ipbin) {
        FILE *f = fopen(g_cf.saturn_ipbin, "rb");
        if (!f) cf_die(0, "cannot open Saturn IP source '%s'", g_cf.saturn_ipbin);
        static uint8_t raw[0x10000];
        size_t got = fread(raw, 1, sizeof(raw), f);
        fclose(f);
        if (got >= 0x1000u && memcmp(raw, "SEGA SEGASATURN ", 16) == 0) {
            memcpy(ipbuf, raw, 0x1000);                    /* an IP.BIN */
            src = ipbuf;
        } else if (got >= 3u * 2352u && memcmp(raw + 16, "SEGA SEGASATURN ", 16) == 0) {
            /* A raw 2352-byte-sector disc track. */
            uint32_t sec, i;
            for (sec = 0; sec < 16u; sec++) {
                if ((sec + 1u) * 2352u > got) break;
                for (i = 0; i < 2048u; i++)
                    ipbuf[sec * 2048u + i] = raw[sec * 2352u + 16u + i];
            }
            if (sec == 16u) src = ipbuf;
        }
        if (!src)
            cf_die(0, "'%s' is neither an IP.BIN nor a Saturn disc image", g_cf.saturn_ipbin);
    }
    if (src) {
        memcpy(ip + 0x100, src + 0x100, 0xE00);  /* security + area codes */
        memcpy(ip + 0x40, src + 0x40, 16);       /* area symbols must match */
        memcpy(ip + 0x50, src + 0x50, 16);
    } else {
        int32_t disp = ((int32_t)aip_base - (int32_t)(ip_base + 0x100 + 4)) / 2;
        put16be(ip + 0x100, (uint16_t)(0xA000u | ((uint16_t)disp & 0x0FFFu)));
        put16be(ip + 0x102, 0x0009);
    }
}

/* AIP that jumps to an already loaded program. */
static void write_jump_aip(uint8_t *ip, uint32_t prog_base) {
    Sh2Buf b = {ip + 0x1000, 0, 0x40, false};
    sh2_movl_load_pcrel(&b, 2, SH2_R0);   /* PC = A+4, literal at A+12 */
    sh2_jmp(&b, SH2_R0);
    sh2_nop(&b);
    sh2_nop(&b);
    put32be(ip + 0x1000 + 12, prog_base);
}

/* Fills [from, to) with 16-byte "jump to target" stubs so a hand-over to any
 * address in the unused IP reaches the program. */
static void fill_jump_stubs(uint8_t *ip, uint32_t from, uint32_t to, uint32_t target) {
    from &= ~15u;
    for (uint32_t a = from; a + 16u <= to; a += 16u) {
        Sh2Buf b = {ip + a, 0, 16, false};
        sh2_movl_load_pcrel(&b, 2, SH2_R0);   /* PC = A+4, literal at A+12 */
        sh2_jmp(&b, SH2_R0);
        sh2_nop(&b);
        sh2_nop(&b);
        sh2_nop(&b);
        sh2_nop(&b);
        put32be(ip + a + 12, target);
    }
}

/* Bootable ROM cartridge (.ss): everything in the IP, padded. */
static void write_saturn_rom(const char *out_path, const uint8_t *code, uint32_t code_len,
                             uint32_t entry_off, uint32_t init_off, bool has_init,
                             const uint8_t *str_pool, uint32_t str_len) {
    uint8_t ip[SATURN_IP_SIZE];
    uint8_t stub[CF_SH2_SATURN_STUB_LEN];
    emit_saturn_stub(stub, init_off, entry_off, has_init, SAT_CART_AIP_BASE);
    memset(ip, 0, sizeof(ip));
    build_ip(ip, SAT_CART_IP_BASE, SAT_CART_AIP_BASE, 0, 0);
    memcpy(ip + 0x1000, stub, CF_SH2_SATURN_STUB_LEN);
    memcpy(ip + 0x1000 + CF_SH2_SATURN_STUB_LEN, code, code_len);
    if (str_len && str_pool)
        memcpy(ip + 0x1000 + CF_SH2_SATURN_STUB_LEN + code_len, str_pool, str_len);

    uint8_t *rom = (uint8_t *)calloc(1, SATURN_ROM_MIN);
    if (!rom) cf_die(0, "out of memory allocating Saturn ROM");
    memcpy(rom, ip, SATURN_IP_SIZE);
    bool ok = cf_write_file(out_path, rom, SATURN_ROM_MIN);
    free(rom);
    if (!ok) cf_die(0, "cannot write '%s'", out_path);
}

/* ---- Minimal ISO9660 disc image ---------------------------------------- */

enum { ISO_PVD = 16, ISO_TERM = 17, ISO_PATH_L = 18, ISO_PATH_M = 19,
       ISO_ROOT = 20, ISO_FILE = 21 };

static uint32_t iso_dir_record(uint8_t *p, uint8_t *name, uint32_t name_len,
                               uint32_t lba, uint32_t size, bool is_dir) {
    uint8_t rec[64];
    memset(rec, 0, sizeof(rec));
    put32_both(rec + 2, lba);
    put32_both(rec + 10, size);
    rec[18] = 126; rec[19] = 12; rec[20] = 23;   /* 2026-12-23 */
    rec[25] = is_dir ? 2u : 0u;
    put16_both(rec + 28, 1);
    rec[32] = (uint8_t)name_len;
    memcpy(rec + 33, name, name_len);
    uint32_t len = 33u + name_len;
    if (len & 1u) len++;
    rec[0] = (uint8_t)len;
    memcpy(p, rec, len);
    return len;
}

static void write_saturn_iso(const char *out_path, const uint8_t *code, uint32_t code_len,
                             uint32_t entry_off, uint32_t init_off, bool has_init,
                             const uint8_t *str_pool, uint32_t str_len) {
    uint8_t ip[SATURN_IP_SIZE];
    uint8_t stub[CF_SH2_SATURN_STUB_LEN];
    uint8_t prog_name[] = "0.BIN;1";
    /* The program lives in the AIP.  The first ISO file is a stub that jumps
     * back to it, so the image works whether the boot ROM hands over to the
     * AIP (0xE4) or to the loaded first file (0xF0). */
    uint32_t prog_len = 16;
    uint32_t prog_sectors = 1;
    uint32_t total = ISO_FILE + prog_sectors;
    if (total < SATURN_ISO_MIN) total = SATURN_ISO_MIN;

    emit_saturn_stub(stub, init_off, entry_off, has_init, SAT_CD_AIP_BASE);
    memset(ip, 0, sizeof(ip));
    build_ip(ip, SAT_CD_IP_BASE, SAT_CD_AIP_BASE, SAT_CD_PROG_BASE, prog_len);
    memcpy(ip + 0x1000, stub, CF_SH2_SATURN_STUB_LEN);
    memcpy(ip + 0x1000 + CF_SH2_SATURN_STUB_LEN, code, code_len);
    if (str_len && str_pool)
        memcpy(ip + 0x1000 + CF_SH2_SATURN_STUB_LEN + code_len, str_pool, str_len);
    /* The area code group ends at 0xF00 for eight areas; fill everything
     * that is not the AIP with jumps to the AIP entry. */
    fill_jump_stubs(ip, 0xF00u, 0x1000u, SAT_CD_AIP_BASE);
    fill_jump_stubs(ip, 0x1000u + CF_SH2_SATURN_STUB_LEN + code_len + str_len,
                    SATURN_IP_SIZE, SAT_CD_AIP_BASE);

    uint8_t *iso = (uint8_t *)calloc(1, total * 2048u);
    if (!iso) cf_die(0, "out of memory allocating Saturn ISO");
    memcpy(iso, ip, SATURN_IP_SIZE);
    {
        uint8_t *prog = iso + ISO_FILE * 2048u;
        Sh2Buf b = {prog, 0, 16, false};
        sh2_movl_load_pcrel(&b, 2, SH2_R0);   /* PC = A+4, literal at A+12 */
        sh2_jmp(&b, SH2_R0);
        sh2_nop(&b);
        sh2_nop(&b);
        put32be(prog + 12, SAT_CD_AIP_BASE);
    }

    /* Root directory: ".", ".." and the program as the first file. */
    uint8_t *root = iso + ISO_ROOT * 2048u;
    uint32_t rl = 0;
    rl += iso_dir_record(root + rl, (uint8_t *)"\0", 1, ISO_ROOT, 2048, true);
    rl += iso_dir_record(root + rl, (uint8_t *)"\1", 1, ISO_ROOT, 2048, true);
    rl += iso_dir_record(root + rl, prog_name, (uint32_t)strlen((char *)prog_name),
                         ISO_FILE, prog_len, false);

    /* Path tables (one root directory entry each). */
    uint8_t path[10] = {1, 0, 0, 0, 0, 0, 1, 0, 0, 0};
    put32_both(path + 2, ISO_ROOT);
    put16_both(path + 6, 1);
    iso[ISO_PATH_L * 2048u] = 1; iso[ISO_PATH_L * 2048u + 1] = 0;
    iso[ISO_PATH_L * 2048u + 2] = (uint8_t)ISO_ROOT;    /* little-endian */
    iso[ISO_PATH_L * 2048u + 6] = 1;
    iso[ISO_PATH_M * 2048u] = 1; iso[ISO_PATH_M * 2048u + 1] = 0;
    iso[ISO_PATH_M * 2048u + 5] = (uint8_t)ISO_ROOT;    /* big-endian */
    iso[ISO_PATH_M * 2048u + 7] = 1;

    /* Primary volume descriptor. */
    uint8_t *pvd = iso + ISO_PVD * 2048u;
    pvd[0] = 1;
    memcpy(pvd + 1, "CD001", 5);
    pvd[6] = 1;
    put_field(pvd + 8, "SEGA SEGASATURN", 32);
    put_field(pvd + 40, "CFABRIC_SATURN", 32);
    put32_both(pvd + 80, total);              /* volume space size */
    put16_both(pvd + 120, 1);                 /* volume set size */
    put16_both(pvd + 124, 1);                 /* volume sequence number */
    put16_both(pvd + 128, 2048);              /* logical block size */
    put32_both(pvd + 132, sizeof(path));      /* path table size */
    iso[ISO_PVD * 2048u + 140] = (uint8_t)ISO_PATH_L;  /* L path table */
    iso[ISO_PVD * 2048u + 151] = (uint8_t)ISO_PATH_M;  /* M path table */
    iso_dir_record(pvd + 156, (uint8_t *)"\0", 1, ISO_ROOT, 2048, true);
    memset(pvd + 190, ' ', 813 - 190);
    for (int i = 0; i < 4; i++)
        memset(pvd + 813 + 17 * i, '0', 16);
    pvd[881] = 1;

    /* Volume descriptor set terminator. */
    iso[ISO_TERM * 2048u] = 0xFF;
    memcpy(iso + ISO_TERM * 2048u + 1, "CD001", 5);
    iso[ISO_TERM * 2048u + 6] = 1;

    bool ok = cf_write_file(out_path, iso, total * 2048u);
    free(iso);
    if (!ok) cf_die(0, "cannot write '%s'", out_path);
}

void cf_bm_sh2_write(const char *out_path, const uint8_t *code, uint32_t code_len,
                     uint32_t entry_off, uint32_t init_off, bool has_init,
                     const uint8_t *str_pool, uint32_t str_len, uint32_t data_used) {
    if (g_cf.sh2_target == 3u || g_cf.sh2_target == 4u) {
        uint32_t avail = SATURN_IP_SIZE - 0x1000u;
        uint32_t need = CF_SH2_SATURN_STUB_LEN + code_len + str_len;
        if (need > avail)
            cf_die(0, "Saturn image (%u bytes) exceeds the %u bytes available", need, avail);
        if (g_cf.sh2_target == 3u)
            write_saturn_rom(out_path, code, code_len, entry_off, init_off, has_init,
                             str_pool, str_len);
        else
            write_saturn_iso(out_path, code, code_len, entry_off, init_off, has_init,
                             str_pool, str_len);
        return;
    }
    write_sh2_elf(out_path, code, code_len, entry_off, init_off, has_init,
                  str_pool, str_len, data_used);
}
