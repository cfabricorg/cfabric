/* ============================================================================
 * CFabric - Universal linker: static ELF32/ELF64 executable writer
 *
 * Emits an ET_EXEC image with two PT_LOAD segments (RX text and RW data+bss),
 * a symbol table for debugging, and section headers.  The target's ELF class
 * and machine come from the CfLinkTarget descriptor.
 * ========================================================================== */
#include "link.h"
#include "link_private.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static uint64_t align_up(uint64_t v, uint64_t a) {
    return (a > 1) ? (v + a - 1) & ~(a - 1) : v;
}

/* --- Growable byte buffer -------------------------------------------------- */
typedef struct { uint8_t *p; size_t len, cap; } Buf;
static bool buf_need(Buf *b, size_t extra) {
    if (extra > SIZE_MAX - b->len) return false;
    if (b->len + extra <= b->cap) return true;
    size_t cap = b->cap ? b->cap : 128;
    while (cap < b->len + extra) {
        if (cap > SIZE_MAX / 2) return false;
        cap *= 2;
    }
    uint8_t *np = realloc(b->p, cap);
    if (!np) return false;
    b->p = np; b->cap = cap;
    return true;
}
static bool buf_bytes(Buf *b, const void *src, size_t n) {
    if (!buf_need(b, n)) return false;
    if (n) memcpy(b->p + b->len, src, n);
    b->len += n;
    return true;
}
static bool buf_zeros(Buf *b, size_t n) {
    if (!buf_need(b, n)) return false;
    memset(b->p + b->len, 0, n);
    b->len += n;
    return true;
}
static bool buf_str(Buf *b, const char *s) { return buf_bytes(b, s, strlen(s) + 1); }

/* --- ELF field writers --------------------------------------------------- */
typedef struct { FILE *stream; bool be; } ElfFile;
static bool field(ElfFile *f, uint64_t value, unsigned size) {
    uint8_t bytes[8];
    link_store(bytes, value, size, f->be);
    return fwrite(bytes, 1, size, f->stream) == size;
}
static bool f16(ElfFile *f, uint16_t v) { return field(f, v, 2); }
static bool f32(ElfFile *f, uint32_t v) { return field(f, v, 4); }
static bool f64(ElfFile *f, uint64_t v) { return field(f, v, 8); }
static bool ph64(ElfFile *f, uint32_t type, uint32_t flags, uint64_t off, uint64_t addr,
                 uint64_t filesz, uint64_t memsz, uint64_t align) {
    return f32(f, type) && f32(f, flags) && f64(f, off) && f64(f, addr) && f64(f, addr) &&
           f64(f, filesz) && f64(f, memsz) && f64(f, align);
}
static bool fpad(ElfFile *f, uint64_t *cur, uint64_t target) {
    while (*cur < target) { if (fputc(0, f->stream) == EOF) return false; (*cur)++; }
    return true;
}

static uint16_t sec_for_addr(const CfLinkImage *img, uint64_t a) {
    if (a >= img->text_addr && a < img->text_addr + img->text_size) return 1;
    if (img->data_file_size && a >= img->data_addr && a < img->data_addr + img->data_file_size) return 2;
    if (img->bss_size && a >= img->bss_addr && a < img->bss_addr + img->bss_size) return 3;
    if (a == 0) return 0;
    return 0xfff1; /* SHN_ABS */
}

bool cf_link_write_elf_image(const CfLinkImage *img, const char *out_path,
                             char *err, size_t errcap) {
    const CfLinkTarget *t = img->target;
    bool is64 = t->is64, be = t->big_endian;
    uint32_t ehsize    = is64 ? 64u : 52u;
    uint32_t phentsize = is64 ? 56u : 32u;
    uint32_t shentsize = is64 ? 64u : 40u;
    uint32_t nph = 2;
    uint32_t nsections = 7;
    CfLinkDynamic dyn = {0};
    uint64_t dyn_off = 0;
    uint32_t n_dynsym = 0, n_hash = 0, n_rela = 0, n_dynamic = 0, n_dynstr = 0;

    if (!is64 && (img->entry > UINT32_MAX || img->text_addr > UINT32_MAX ||
        img->data_addr > UINT32_MAX || img->bss_addr > UINT32_MAX ||
        img->text_size > UINT32_MAX || img->data_file_size > UINT32_MAX ||
        img->bss_size > UINT32_MAX || (img->bss_size &&
        (img->bss_addr < img->data_addr ||
         img->bss_addr - img->data_addr + img->bss_size > UINT32_MAX)))) {
        snprintf(err, errcap, "link: ELF32 segment or entry exceeds 32 bits");
        return false;
    }

    /* String tables and symbol table first, so their sizes are known. */
    Buf strtab = {0}, shstr = {0}, symtab = {0};
    if (!buf_str(&strtab, "")) goto oom;
    if (!buf_str(&shstr, "")) goto oom;
    /* shstrtab: index order must match section header indices. */
    if (!buf_str(&shstr, ".text")) goto oom;
    if (!buf_str(&shstr, ".data")) goto oom;
    if (!buf_str(&shstr, ".bss")) goto oom;
    if (!buf_str(&shstr, ".symtab")) goto oom;
    if (!buf_str(&shstr, ".strtab")) goto oom;
    if (!buf_str(&shstr, ".shstrtab")) goto oom;
    if (img->imports) {
        /* Keep the import tables separate so the static stack stays NOBITS. */
        dyn.addr = align_up(img->bss_addr + img->bss_size, 0x1000);
        if (!cf_link_build_dynamic(img->imports, &dyn)) goto oom;
        nph += 2;
        nsections += 5;
        n_dynsym = shstr.len; if (!buf_str(&shstr, ".dynsym")) goto oom;
        n_hash = shstr.len; if (!buf_str(&shstr, ".hash")) goto oom;
        n_rela = shstr.len; if (!buf_str(&shstr, ".rela.dyn")) goto oom;
        n_dynamic = shstr.len; if (!buf_str(&shstr, ".dynamic")) goto oom;
        n_dynstr = shstr.len; if (!buf_str(&shstr, ".dynstr")) goto oom;
    }

    /* Null symbol. */
    if (!buf_zeros(&symtab, is64 ? 24 : 16)) goto oom;

    uint32_t first_global = 0;
    /* Locals first (the outs array is already ordered locals-then-globals). */
    uint32_t nlocals = 0;
    for (uint32_t i = 0; i < img->nsyms; i++) if (img->syms[i].bind == CF_LINK_LOCAL) nlocals++;
    first_global = 1 + nlocals;

    for (uint32_t i = 0; i < img->nsyms; i++) {
        const CfLinkOutSym *s = &img->syms[i];
        if (strtab.len > UINT32_MAX || (!is64 && (s->addr > UINT32_MAX || s->size > UINT32_MAX))) {
            snprintf(err, errcap, "link: symbol '%s' exceeds ELF field width", s->name);
            goto fail;
        }
        uint32_t name_off = (uint32_t)strtab.len;
        if (!buf_str(&strtab, s->name)) { snprintf(err, errcap, "link: out of memory"); goto fail; }
        uint8_t info = (uint8_t)((s->bind << 4) | (s->type & 0xf));
        uint16_t shndx = s->absolute ? CF_LINK_SHN_ABS : sec_for_addr(img, s->addr);
        uint8_t e[24] = {0};
        link_store(e, name_off, 4, be);
        e[is64 ? 4 : 12] = info;
        e[is64 ? 5 : 13] = s->visibility;
        link_store(e + (is64 ? 6 : 14), shndx, 2, be);
        link_store(e + (is64 ? 8 : 4), s->addr, is64 ? 8 : 4, be);
        link_store(e + (is64 ? 16 : 8), s->size, is64 ? 8 : 4, be);
        if (!buf_bytes(&symtab, e, is64 ? 24 : 16)) goto oom;
    }

    /* File layout. */
    uint64_t text_off = align_up(ehsize + (uint64_t)nph * phentsize, 0x1000);
    uint64_t data_off = align_up(text_off + img->text_size, 0x1000);
    uint64_t cur = data_off + img->data_file_size;
    if (dyn.bytes) {
        /* Even a NOBITS-only RW segment needs a distinct file page. */
        dyn_off = align_up(cur, 0x1000);
        if (dyn_off == data_off) dyn_off += 0x1000;
        cur = dyn_off + dyn.end;
    }
    uint64_t strtab_off = cur;  cur += strtab.len;
    uint64_t symtab_off = align_up(cur, is64 ? 8 : 4); cur = symtab_off + symtab.len;
    uint64_t shstr_off = cur;   cur += shstr.len;
    uint64_t shoff = align_up(cur, is64 ? 8 : 4);

    if (!is64 && shoff + (uint64_t)nsections * shentsize > UINT32_MAX) {
        snprintf(err, errcap, "link: ELF32 file offsets exceed 32 bits");
        goto fail;
    }
    ElfFile output = { fopen(out_path, "wb"), be };
    ElfFile *f = &output;
    if (!f->stream) { snprintf(err, errcap, "link: cannot open '%s' for writing", out_path); goto fail; }
    uint64_t pos = 0;
    bool ok = true;

    /* ELF header. */
    uint8_t ident[16] = {0x7f, 'E', 'L', 'F', is64 ? 2 : 1, be ? 2 : 1, 1, img->osabi};
    ok = ok && fwrite(ident, 1, 16, f->stream) == 16; pos = 16;
    ok = ok && f16(f, 2);                       pos += 2;  /* ET_EXEC */
    ok = ok && f16(f, t->machine);              pos += 2;
    ok = ok && f32(f, 1);                       pos += 4;  /* e_version */
    ok = ok && (is64 ? f64(f, img->entry) : f32(f, (uint32_t)img->entry)); pos += is64 ? 8 : 4;
    ok = ok && (is64 ? f64(f, ehsize) : f32(f, ehsize)); pos += is64 ? 8 : 4;  /* e_phoff */
    ok = ok && (is64 ? f64(f, shoff) : f32(f, (uint32_t)shoff)); pos += is64 ? 8 : 4; /* e_shoff */
    ok = ok && f32(f, img->flags);              pos += 4;  /* e_flags */
    ok = ok && f16(f, (uint16_t)ehsize);        pos += 2;
    ok = ok && f16(f, (uint16_t)phentsize);     pos += 2;
    ok = ok && f16(f, (uint16_t)nph);           pos += 2;
    ok = ok && f16(f, (uint16_t)shentsize);     pos += 2;
    ok = ok && f16(f, (uint16_t)nsections);     pos += 2;
    ok = ok && f16(f, 6);                       pos += 2;  /* e_shstrndx */

    /* Program headers: RX text, RW data+bss. */
    uint64_t data_memsz = (img->bss_size ? (img->bss_addr + img->bss_size) : (img->data_addr + img->data_file_size)) - img->data_addr;
    if (is64) {
        ok = ok && ph64(f, 1, 5, text_off, img->text_addr, img->text_size, img->text_size, 0x1000);
        ok = ok && ph64(f, 1, 6, data_off, img->data_addr, img->data_file_size, data_memsz, 0x1000);
        if (dyn.bytes) {
            uint64_t size = dyn.str - dyn.dynamic;
            ok = ok && ph64(f, 1, 4, dyn_off, dyn.addr, dyn.end, dyn.end, 0x1000);
            ok = ok && ph64(f, 2, 4, dyn_off + dyn.dynamic, dyn.addr + dyn.dynamic, size, size, 8);
        }
        pos += nph * phentsize;
    } else {
        ok = ok && f32(f, 1); ok = ok && f32(f, (uint32_t)text_off);
        ok = ok && f32(f, (uint32_t)img->text_addr); ok = ok && f32(f, (uint32_t)img->text_addr);
        ok = ok && f32(f, (uint32_t)img->text_size); ok = ok && f32(f, (uint32_t)img->text_size);
        ok = ok && f32(f, 5); ok = ok && f32(f, 0x1000);
        pos += 32;
        ok = ok && f32(f, 1); ok = ok && f32(f, (uint32_t)data_off);
        ok = ok && f32(f, (uint32_t)img->data_addr); ok = ok && f32(f, (uint32_t)img->data_addr);
        ok = ok && f32(f, (uint32_t)img->data_file_size); ok = ok && f32(f, (uint32_t)data_memsz);
        ok = ok && f32(f, 6); ok = ok && f32(f, 0x1000);
        pos += 32;
    }

    /* Segment contents. */
    ok = ok && fpad(f, &pos, text_off);
    if (img->text_size) { ok = ok && fwrite(img->text, 1, (size_t)img->text_size, f->stream) == img->text_size; pos += img->text_size; }
    ok = ok && fpad(f, &pos, data_off);
    if (img->data_file_size) { ok = ok && fwrite(img->data, 1, (size_t)img->data_file_size, f->stream) == img->data_file_size; pos += img->data_file_size; }
    if (dyn.bytes) {
        ok = ok && fpad(f, &pos, dyn_off);
        ok = ok && fwrite(dyn.bytes, 1, (size_t)dyn.end, f->stream) == dyn.end;
        pos += dyn.end;
    }
    if (strtab.len) { ok = ok && fwrite(strtab.p, 1, strtab.len, f->stream) == strtab.len; pos += strtab.len; }
    ok = ok && fpad(f, &pos, symtab_off);
    if (symtab.len) { ok = ok && fwrite(symtab.p, 1, symtab.len, f->stream) == symtab.len; pos += symtab.len; }
    if (shstr.len) { ok = ok && fwrite(shstr.p, 1, shstr.len, f->stream) == shstr.len; pos += shstr.len; }
    ok = ok && fpad(f, &pos, shoff);

    /* Section headers. */
    #define SH32(name, type, flags, addr, off, size, link, info, align, ent) \
        do { ok = ok && f32(f,(name)); ok = ok && f32(f,(type)); ok = ok && f32(f,(flags)); \
             ok = ok && f32(f,(addr)); ok = ok && f32(f,(off)); ok = ok && f32(f,(size)); \
             ok = ok && f32(f,(link)); ok = ok && f32(f,(info)); ok = ok && f32(f,(align)); \
             ok = ok && f32(f,(ent)); } while (0)
    #define SH64(name, type, flags, addr, off, size, link, info, align, ent) \
        do { ok = ok && f32(f,(name)); ok = ok && f32(f,(type)); ok = ok && f64(f,(flags)); \
             ok = ok && f64(f,(addr)); ok = ok && f64(f,(off)); ok = ok && f64(f,(size)); \
             ok = ok && f32(f,(link)); ok = ok && f32(f,(info)); ok = ok && f64(f,(align)); \
             ok = ok && f64(f,(ent)); } while (0)
    /* Preserve the legacy little-endian spelling "symtab". */
    uint32_t n_text = 1, n_data = 7, n_bss = 13, n_sym = be ? 18 : 19, n_str = 26, n_shstr = 34;
    if (is64) {
        SH64(0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
        SH64(n_text, 1, 0x6, img->text_addr, text_off, img->text_size, 0, 0, 16, 0);
        SH64(n_data, 1, 0x3, img->data_addr, data_off, img->data_file_size, 0, 0, 16, 0);
        SH64(n_bss, 8, 0x3, img->bss_addr, data_off + img->data_file_size, img->bss_size, 0, 0, 16, 0);
        SH64(n_sym, 2, 0, 0, symtab_off, symtab.len, 5, first_global, 8, 24);
        SH64(n_str, 3, 0, 0, strtab_off, strtab.len, 0, 0, 1, 0);
        SH64(n_shstr, 3, 0, 0, shstr_off, shstr.len, 0, 0, 1, 0);
        if (dyn.bytes) {
            SH64(n_dynsym, 11, 2, dyn.addr, dyn_off, dyn.hash, 11, 1, 8, 24);
            SH64(n_hash, 5, 2, dyn.addr + dyn.hash, dyn_off + dyn.hash, dyn.rela - dyn.hash, 7, 0, 8, 8);
            SH64(n_rela, 4, 2, dyn.addr + dyn.rela, dyn_off + dyn.rela, dyn.dynamic - dyn.rela, 7, 0, 8, 24);
            SH64(n_dynamic, 6, 2, dyn.addr + dyn.dynamic, dyn_off + dyn.dynamic, dyn.str - dyn.dynamic, 11, 0, 8, 16);
            SH64(n_dynstr, 3, 2, dyn.addr + dyn.str, dyn_off + dyn.str, dyn.end - dyn.str, 0, 0, 1, 0);
        }
    } else {
        SH32(0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
        SH32(n_text, 1, 0x6, img->text_addr, text_off, img->text_size, 0, 0, 16, 0);
        SH32(n_data, 1, 0x3, img->data_addr, data_off, img->data_file_size, 0, 0, 16, 0);
        SH32(n_bss, 8, 0x3, img->bss_addr, data_off + img->data_file_size, img->bss_size, 0, 0, 16, 0);
        SH32(n_sym, 2, 0, 0, symtab_off, symtab.len, 5, first_global, 4, 16);
        SH32(n_str, 3, 0, 0, strtab_off, strtab.len, 0, 0, 1, 0);
        SH32(n_shstr, 3, 0, 0, shstr_off, shstr.len, 0, 0, 1, 0);
    }
    #undef SH32
    #undef SH64
    if (fclose(f->stream) != 0) ok = false;
    if (ok && t->machine == CF_LINK_EM_S390 && chmod(out_path, 0755) != 0) ok = false;
    if (!ok) snprintf(err, errcap, "link: cannot write executable '%s'", out_path);
    free(strtab.p); free(shstr.p); free(symtab.p); free(dyn.bytes);
    return ok;

oom:
    snprintf(err, errcap, "link: out of memory");
fail:
    free(strtab.p); free(shstr.p); free(symtab.p); free(dyn.bytes);
    return false;
}
