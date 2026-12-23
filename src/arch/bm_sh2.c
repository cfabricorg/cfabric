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

#define SATURN_IP_BASE     0x06010000u
#define SATURN_AIP_BASE    0x06011000u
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
static void emit_saturn_stub(uint8_t *p, uint32_t init_off, uint32_t main_off, bool has_init) {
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
    put32be(p + 24, SATURN_AIP_BASE + CF_SH2_SATURN_STUB_LEN + init_off);
    put32be(p + 28, SATURN_AIP_BASE + CF_SH2_SATURN_STUB_LEN + main_off);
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

#define SATURN_IP_SECTORS  (SATURN_IP_SIZE / 2048u)   /* 16 */
#define SATURN_ISO_SECTORS 512u                       /* 1 MiB image (well above the 300-sector minimum track) */

/* Fills a SATURN_IP_SIZE-byte initial program: system ID, security/area
 * block and the AIP (startup stub, compiled code, string pool). */
static void build_ip(uint8_t *ip, const uint8_t *stub, uint32_t str_base,
                     const uint8_t *code, uint32_t code_len,
                     const uint8_t *str_pool, uint32_t str_len) {
    put_field(ip + 0x00, "SEGA SEGASATURN ", 16);
    put_field(ip + 0x10, "CFABRIC", 16);
    put_field(ip + 0x20, "T-0000001 ", 10);
    put_field(ip + 0x2A, "V1.000", 6);
    put_field(ip + 0x30, "20261223", 8);
    put_field(ip + 0x38, "CD-1/1  ", 8);
    put_field(ip + 0x40, "JTU", 16);         /* area symbols */
    put_field(ip + 0x50, "J", 16);           /* peripherals */
    put_field(ip + 0x60, "CFABRIC SATURN MANDELBROT", 128);
    put32be(ip + 0xE0, SATURN_IP_SIZE);      /* IP size the loader copies   */
    put32be(ip + 0xE4, SATURN_AIP_BASE);     /* start address               */
    put32be(ip + 0xE8, SATURN_STACK_TOP);    /* master stack                */
    put32be(ip + 0xEC, SATURN_STACK_TOP - 0x1000u); /* slave stack          */
    put32be(ip + 0xF0, 0);                   /* first read address          */
    put32be(ip + 0xF4, 0);                   /* first read size             */

    /* Security code area (0x100-0xDFF).  Sega's security code is checked by
     * a real boot ROM; when a user IP.BIN is supplied its security and area
     * blocks are spliced in.  Otherwise a branch to our AIP entry lets
     * lenient loaders proceed. */
    const uint8_t *src = NULL;
    static uint8_t ipbuf[0x1000];
    if (g_cf.saturn_ipbin) {
        FILE *f = fopen(g_cf.saturn_ipbin, "rb");
        if (!f) cf_die(0, "cannot open Saturn IP source '%s'", g_cf.saturn_ipbin);
        static uint8_t raw[0x10000];
        size_t got = fread(raw, 1, sizeof(raw), f);
        fclose(f);
        if (got >= 0x1000u && memcmp(raw, "SEGA SEGASATURN ", 16) == 0) {
            /* An extracted IP.BIN. */
            memcpy(ipbuf, raw, 0x1000);
            src = ipbuf;
        } else if (got >= 3u * 2352u && memcmp(raw + 16, "SEGA SEGASATURN ", 16) == 0) {
            /* A raw 2352-byte-sector disc track: pull the 2048 user bytes
             * out of each of the first sectors. */
            uint32_t sec, i;
            for (sec = 0; sec < 16u; sec++) {
                if ((sec + 1u) * 2352u > got) break;
                for (i = 0; i < 2048u; i++) ipbuf[sec * 2048u + i] = raw[sec * 2352u + 16u + i];
            }
            if (sec == 16u) src = ipbuf;
        } else if (got >= 0x1000u && memcmp(raw + 0x800, "SEGA SEGASATURN ", 16) == 0) {
            /* ISO9660 image whose first sector is at 0x800 (rare). */
            memcpy(ipbuf, raw + 0x800, 0x1000);
            src = ipbuf;
        }
        if (!src)
            cf_die(0, "'%s' is neither an IP.BIN nor a Saturn disc image", g_cf.saturn_ipbin);
    }
    if (src) {
        memcpy(ip + 0x100, src + 0x100, 0xE00);  /* security + area codes */
        /* The boot ROM matches the area symbols against the area code
         * objects, so take both from the same source. */
        memcpy(ip + 0x40, src + 0x40, 16);
        memcpy(ip + 0x50, src + 0x50, 16);
    } else {
        /* bra SATURN_AIP_BASE ; nop */
        int32_t disp = ((int32_t)SATURN_AIP_BASE - (int32_t)(SATURN_IP_BASE + 0x100 + 4)) / 2;
        put16be(ip + 0x100, (uint16_t)(0xA000u | ((uint16_t)disp & 0x0FFFu)));
        put16be(ip + 0x102, 0x0009);
    }

    /* AIP at 0x1000: startup stub, compiled code, string pool. */
    memcpy(ip + 0x1000, stub, CF_SH2_SATURN_STUB_LEN);
    memcpy(ip + 0x1000 + CF_SH2_SATURN_STUB_LEN, code, code_len);
    if (str_len && str_pool)
        memcpy(ip + 0x1000 + CF_SH2_SATURN_STUB_LEN + str_base, str_pool, str_len);
}

/* Bootable ROM cartridge (.ss): the IP followed by zero padding. */
static void write_saturn_rom(const char *out_path, const uint8_t *ip) {
    uint8_t *rom = (uint8_t *)calloc(1, SATURN_ROM_MIN);
    if (!rom) cf_die(0, "out of memory allocating Saturn ROM");
    memcpy(rom, ip, SATURN_IP_SIZE);
    bool ok = cf_write_file(out_path, rom, SATURN_ROM_MIN);
    free(rom);
    if (!ok) cf_die(0, "cannot write '%s'", out_path);
}

/* Minimal ISO9660 (MODE1/2048) disc image for CD-based emulators. */
static void put16_both(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v;
    p[2] = (uint8_t)v;        p[3] = (uint8_t)(v >> 8);
}

static void put32_both(uint8_t *p, uint32_t v) {
    put32be(p, v);
    p[4] = (uint8_t)v; p[5] = (uint8_t)(v >> 8);
    p[6] = (uint8_t)(v >> 16); p[7] = (uint8_t)(v >> 24);
}

static void iso_dir_record(uint8_t *p, uint32_t extent, uint32_t size, bool dir,
                           uint8_t name_len, const char *name) {
    uint8_t len = (uint8_t)(33u + name_len + (name_len & 1u));
    p[0] = len;
    p[1] = 0;
    put32_both(p + 2, extent);
    put32_both(p + 10, size);
    /* recording date: years since 1900, month, day, h, m, s, GMT offset */
    p[18] = 126; p[19] = 12; p[20] = 23; p[21] = 0; p[22] = 0; p[23] = 0; p[24] = 0;
    p[25] = dir ? 2u : 0u;
    p[26] = 0; p[27] = 0;
    put16_both(p + 28, 1);
    p[32] = name_len;
    memcpy(p + 33, name, name_len);
}

static void write_saturn_iso(const char *out_path, const uint8_t *ip) {
    const uint32_t nsect = SATURN_ISO_SECTORS;
    uint8_t *iso = (uint8_t *)calloc(1, nsect * 2048u);
    if (!iso) cf_die(0, "out of memory allocating Saturn ISO");

    memcpy(iso, ip, SATURN_IP_SIZE);

    /* Primary volume descriptor (sector 16). */
    uint8_t *pvd = iso + 16u * 2048u;
    pvd[0] = 1;
    memcpy(pvd + 1, "CD001", 5);
    pvd[6] = 1;
    memset(pvd + 8, ' ', 32);                      /* system identifier */
    put_field(pvd + 40, "CFABRIC_SATURN", 32);
    put32_both(pvd + 80, nsect);                   /* volume space size */
    put16_both(pvd + 120, 1);                      /* volume set size */
    put16_both(pvd + 124, 1);                      /* volume sequence */
    put16_both(pvd + 128, 2048);                   /* logical block size */
    put32_both(pvd + 132, 0);                      /* path table size */
    put32be(pvd + 140, 0);                         /* L path table */
    put32be(pvd + 148, 0);                         /* M path table */
    iso_dir_record(pvd + 156, 18, 2048, true, 1, "\0");
    memset(pvd + 190, ' ', 128);                   /* volume set id */
    put_field(pvd + 318, "CFABRIC", 128);          /* publisher */
    put_field(pvd + 446, "CFABRIC", 128);          /* data preparer */
    put_field(pvd + 574, "CFABRIC", 128);          /* application */
    memset(pvd + 702, ' ', 37 + 37 + 37);          /* copyright etc. */
    pvd[881] = 1;                                 /* file structure version */

    /* Volume descriptor set terminator (sector 17). */
    uint8_t *term = iso + 17u * 2048u;
    term[0] = 255;
    memcpy(term + 1, "CD001", 5);
    term[6] = 1;

    /* Root directory (sector 18): "." and "..". */
    uint8_t *root = iso + 18u * 2048u;
    iso_dir_record(root, 18, 2048, true, 1, "\0");
    iso_dir_record(root + 34, 18, 2048, true, 1, "\1");

    bool ok = cf_write_file(out_path, iso, nsect * 2048u);
    free(iso);
    if (!ok) cf_die(0, "cannot write '%s'", out_path);
}

void cf_bm_sh2_write(const char *out_path, const uint8_t *code, uint32_t code_len,
                     uint32_t entry_off, uint32_t init_off, bool has_init,
                     const uint8_t *str_pool, uint32_t str_len, uint32_t data_used) {
    if (g_cf.sh2_target == 3u || g_cf.sh2_target == 4u) {
        uint8_t stub[CF_SH2_SATURN_STUB_LEN];
        uint8_t ip[SATURN_IP_SIZE];
        emit_saturn_stub(stub, init_off, entry_off, has_init);
        uint32_t str_base = code_len;
        uint32_t aip_len = CF_SH2_SATURN_STUB_LEN + str_base + str_len;
        if (aip_len > SATURN_IP_SIZE - 0x1000u)
            cf_die(0, "Saturn image (%u bytes) exceeds the %u-byte IP the boot ROM loads",
                   aip_len, SATURN_IP_SIZE);
        memset(ip, 0, sizeof(ip));
        build_ip(ip, stub, str_base, code, code_len, str_pool, str_len);
        if (g_cf.sh2_target == 3u) write_saturn_rom(out_path, ip);
        else                      write_saturn_iso(out_path, ip);
        return;
    }
    write_sh2_elf(out_path, code, code_len, entry_off, init_off, has_init,
                  str_pool, str_len, data_used);
}
