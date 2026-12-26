/* DOS .COM and small-model MZ .EXE images. The loader provides SS:SP.
 * For .COM all segments coincide. For MZ, SS doubles as the data segment. */
#include "cfabric_ir.h"
#include "i8086_enc.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Leave room below SP for the program's stack.  A .COM has at most 64 KiB of
 * segment, so the data image must stop well before 0xFFFE. */
#define I8086_STACK_RESERVE 0x1000u

static bool write_zeros(FILE *f, uint32_t count) {
    static const uint8_t zeros[256];
    while (count) {
        size_t n = count < sizeof(zeros) ? count : sizeof(zeros);
        if (fwrite(zeros, 1, n, f) != n) return false;
        count -= (uint32_t)n;
    }
    return true;
}

static void put16le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

bool cf_write_mz_header(FILE *file, uint32_t module_size, uint16_t extra,
                        uint16_t ss, uint16_t sp) {
    uint32_t size = 32 + module_size;
    uint8_t hdr[32] = { 'M', 'Z' };
    put16le(hdr + 2, size % 512);
    put16le(hdr + 4, (size + 511) / 512);
    put16le(hdr + 8, 2);        /* header paragraphs, no relocations */
    put16le(hdr + 10, extra);
    put16le(hdr + 12, extra);   /* request only the memory we use */
    put16le(hdr + 14, ss);
    put16le(hdr + 16, sp);
    put16le(hdr + 24, 0x1c);
    return fwrite(hdr, 1, sizeof(hdr), file) == sizeof(hdr);
}

#include "dos16.inc"

#define I8086_ARGV_BYTES  192u
#define I8086_STUB_MAX    (32u + sizeof(dos16_argv))
#define I8086_CLEAR_BYTES 10u

static bool needs_argv(void) {
    return g_cf.main_core_id >= 0 && g_cf.cores[g_cf.main_core_id].num_params != 0;
}

/* Size and emit with the same encoder so absolute code pointers always
 * include precisely the selected startup instructions. */
static uint16_t build_8086_stub(uint8_t *out, bool exe, bool has_init,
                                uint32_t init_off, uint32_t entry_off,
                                uint16_t data_base, uint16_t argv_off) {
    I8086Buf b = {out, 0, I8086_STUB_MAX};
    bool args = needs_argv();
    i8086_cld(&b);
    if (exe) {
        if (args) i8086_emit8(&b, 0x1e); /* push ds (PSP) */
        i8086_emit8(&b, 0x16);           /* push ss */
        i8086_emit8(&b, 0x1f);           /* pop ds */
        i8086_emit8(&b, 0x16);           /* push ss */
        i8086_emit8(&b, 0x07);           /* pop es */
    }
    /* The 16-bit backend initializes nonzero globals in __cf_init_globals.
     * Zero larger arenas with ten bytes of code instead of storing the BSS. */
    if (g_cf.data_used > I8086_CLEAR_BYTES) {
        i8086_mov_ri(&b, I86_DI, data_base);
        i8086_mov_ri(&b, I86_CX, (uint16_t)g_cf.data_used);
        i8086_alu_rr(&b, I86_ALU_XOR, I86_AX, I86_AX);
        i8086_emit8(&b, 0xf3);           /* rep stosb */
        i8086_emit8(&b, 0xaa);
    }
    uint32_t init = b.off;
    if (has_init) i8086_call_rel16(&b, 0);
    if (args) {
        if (exe) i8086_emit8(&b, 0x1f); /* pop ds (PSP) */
        i8086_mov_ri(&b, I86_DI, argv_off);
        for (size_t i = 0; i < sizeof(dos16_argv); ++i) i8086_emit8(&b, dos16_argv[i]);
    }
    uint32_t main_call = b.off;
    i8086_call_rel16(&b, 0);
    i8086_mov_ri8(&b, I86_AH, 0x4c);
    i8086_int(&b, 0x21);
    if (has_init) put16le(out + init + 1, b.off + init_off - (init + 3));
    put16le(out + main_call + 1, b.off + entry_off - (main_call + 3));
    return (uint16_t)b.off;
}

uint16_t cf_i8086_startup_size(void) {
    uint8_t stub[I8086_STUB_MAX];
    return build_8086_stub(stub, g_cf.i8086_exe, g_cf.init_core_id >= 0, 0, 0, 0, 0);
}

uint32_t cf_i8086_emit_puts(I8086Buf *b) {
    uint32_t off = b->off;
    for (size_t i = 0; i < sizeof(dos16_puts); ++i) i8086_emit8(b, dos16_puts[i]);
    return off;
}

/* Shared tail: copy the code and patch string/global references. */
static uint8_t *patched_image(const uint8_t *code, uint32_t code_len,
                              uint16_t str_base, uint16_t data_base) {
    if (!code_len) return NULL;
    uint8_t *image = (uint8_t *)malloc(code_len);
    if (!image) cf_die(0, "8086: out of memory for the program image");
    memcpy(image, code, code_len);
    cf_i8086_patch_data(image, str_base, data_base);
    return image;
}

void cf_bm_i8086_write_com(const char *out_path, const uint8_t *code, uint32_t code_len,
                           uint32_t entry_off, uint32_t init_off, bool has_init,
                           const uint8_t *str_pool, uint32_t str_len, uint32_t data_used) {
    const uint32_t code_base = cf_i8086_code_base();
    uint32_t str_base  = (code_base + code_len + 1u) & ~1u;
    uint32_t data_base = (str_base + str_len + 1u) & ~1u;
    uint32_t end       = data_base + data_used;
    uint32_t argv_off  = (end + 1u) & ~1u;
    uint32_t final_end = argv_off + (needs_argv() ? I8086_ARGV_BYTES : 0);

    uint64_t reserve = g_cf.dos_stack_bytes;
    if (reserve < I8086_STACK_RESERVE) reserve = I8086_STACK_RESERVE;
    if (final_end + reserve > 0xfffeu)
        cf_die(0, "8086: image is %u bytes; it must fit below 0x%04x to leave a stack",
               final_end, reserve > 0xfffeu ? 0u : (unsigned)(0xfffeu - reserve));
    if (str_base > 0xFFFFu || data_base > 0xFFFFu || end > 0xFFFFu || argv_off > 0xFFFFu)
        cf_die(0, "8086: image does not fit in a 64 KiB DOS segment");

    uint8_t stub[I8086_STUB_MAX];
    uint16_t stub_len = build_8086_stub(stub, false, has_init, init_off, entry_off,
                                        (uint16_t)data_base, (uint16_t)argv_off);

    /* String and global references are absolute segment offsets whose bases
     * are only known now, after the final code size.  Patch a private copy:
     * by this point the JIT slab is no longer writable. */
    uint8_t *image = patched_image(code, code_len, (uint16_t)str_base, (uint16_t)data_base);

    FILE *f = fopen(out_path, "wb");
    if (!f) {
        free(image);
        cf_die(0, "cannot open '%s': %s", out_path, strerror(errno));
    }

    bool ok = fwrite(stub, 1, stub_len, f) == stub_len;
    if (ok && code_len) ok = fwrite(image, 1, code_len, f) == code_len;
    if (ok) ok = write_zeros(f, str_base - (code_base + code_len));
    if (ok && str_len) ok = fwrite(str_pool, 1, str_len, f) == str_len;
    if (ok) ok = write_zeros(f, data_base - (str_base + str_len));
    if (ok && data_used <= I8086_CLEAR_BYTES) ok = write_zeros(f, data_used);
    if (fclose(f) != 0) ok = false;
    free(image);
    if (!ok) cf_die(0, "failed writing 8086 .COM image '%s'", out_path);
}

/* ---------------------------------------------------------------------------
 * MZ .EXE writer (small model: separate code and data/stack segments)
 *
 * Code lives in segment 0 of the load module; the data segment starts at the
 * next paragraph and contains the string pool, globals, and the stack.
 * CS = 0 / IP = 0 and SS = DS = data segment, so near pointers are valid for
 * both globals and locals (the data and stack share one segment, as in the
 * classic small memory model).  The startup stub copies SS into DS and ES, so no relocation entries are required.
 * ------------------------------------------------------------------------- */

void cf_bm_i8086_write_exe(const char *out_path, const uint8_t *code, uint32_t code_len,
                           uint32_t entry_off, uint32_t init_off, bool has_init,
                           const uint8_t *str_pool, uint32_t str_len, uint32_t data_used) {
    const uint32_t code_base = cf_i8086_code_base();
    uint32_t code_bytes = code_base + code_len;
    uint32_t code_paras = (code_bytes + 15u) / 16u;

    /* Data segment: a reserved null word at offset 0 (so no object has a NULL
     * address), strings above it, globals at the next even offset, then the
     * stack above the initialized image. */
    uint32_t str_base     = 2u;
    uint32_t data_base    = (str_base + str_len + 1u) & ~1u;
    uint32_t data_seg_size = data_base + data_used;
    uint32_t stack_base   = (data_seg_size + 1u) & ~1u;
    uint64_t reserve = g_cf.dos_stack_bytes;
    if (reserve < I8086_EXE_STACK_BYTES) reserve = I8086_EXE_STACK_BYTES;
    if (reserve > 0xffffu) cf_die(0, "8086: stack exceeds one segment");
    uint32_t sp = stack_base + (uint32_t)reserve;

    if (code_bytes > 0xFFFFu)
        cf_die(0, "8086: EXE code is %u bytes; one code segment must fit in 64 KiB",
               code_bytes);
    if (data_seg_size > 0xFFFFu)
        cf_die(0, "8086: EXE data is %u bytes; one data segment must fit in 64 KiB",
               data_seg_size);
    if (sp + (needs_argv() ? I8086_ARGV_BYTES : 0) > 0xFFFFu)
        cf_die(0, "8086: EXE data+stack is %u bytes; it must fit in 64 KiB", sp);

    uint32_t argv_off = sp;
    uint8_t stub[I8086_STUB_MAX];
    uint16_t stub_len = build_8086_stub(stub, true, has_init, init_off, entry_off,
                                        (uint16_t)data_base, (uint16_t)argv_off);

    uint8_t *image = patched_image(code, code_len, (uint16_t)str_base, (uint16_t)data_base);

    /* Request room for any omitted BSS, the stack and optional argv. */
    uint32_t top = sp + (needs_argv() ? I8086_ARGV_BYTES : 0);
    uint32_t stored = data_used <= I8086_CLEAR_BYTES ? data_used : 0;
    uint32_t module_size = code_paras * 16u + data_base + stored;
    uint32_t padding = (512u - ((32u + module_size) % 512u)) % 512u;
    module_size += padding;
    uint32_t min_alloc = (top + 15) / 16 - module_size / 16 + code_paras;

    FILE *f = fopen(out_path, "wb");
    if (!f) {
        free(image);
        cf_die(0, "cannot open '%s': %s", out_path, strerror(errno));
    }

    bool ok = cf_write_mz_header(f, module_size, min_alloc, code_paras, sp);
    ok = ok && fwrite(stub, 1, stub_len, f) == stub_len;
    if (ok && code_len) ok = fwrite(image, 1, code_len, f) == code_len;
    if (ok) ok = write_zeros(f, code_paras * 16u - code_bytes);
    if (ok) ok = write_zeros(f, str_base);
    if (ok && str_len) ok = fwrite(str_pool, 1, str_len, f) == str_len;
    if (ok) ok = write_zeros(f, data_base - (str_base + str_len));
    if (ok) ok = write_zeros(f, stored + padding);
    if (fclose(f) != 0) ok = false;
    free(image);
    if (!ok) cf_die(0, "failed writing 8086 .EXE image '%s'", out_path);
}
