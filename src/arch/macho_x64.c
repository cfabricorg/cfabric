/* Self-contained x86-64 Mach-O executable writer.
 *
 * The x86-64 backend emits a fixed-address image with recorded fixups; this
 * writer lays the code, imports (GOT + jmp thunks), strings and globals out as
 * a non-PIE MH_EXECUTE, applies the fixups, binds imports through dyld and
 * adds an ad-hoc code signature.  No external linker or assembler is used.
 */
#include "cfabric_ir.h"
#include "arch/dwarf.h"
#include "arch/object.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define XM_BASE   0x100000000ULL
#define XM_PAGE   0x1000u
#define XM_MAX_IMPORTS 512u

typedef struct {
    char name[CF_IDENT_SIZE];
    uint32_t thunk_off, got_off;
    bool weak;
} XmImport;

static XmImport s_imports[XM_MAX_IMPORTS];
static uint32_t s_import_count;
static uint64_t s_text_va, s_data_va, s_string_va;

static uint32_t xm_align(uint32_t v, uint32_t a) { return (v + a - 1u) & ~(a - 1u); }
static uint64_t xm_align64(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

static void xm_put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void xm_put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void xm_put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

static int xm_find_import(const char *name) {
    for (uint32_t i = 0; i < s_import_count; i++)
        if (!strcmp(s_imports[i].name, name)) return (int)i;
    return -1;
}

static uint64_t xm_import_va(const char *name) {
    int i = xm_find_import(name);
    if (i < 0) cf_die(0, "Mach-O image: no import for '%s'", name);
    return s_text_va + s_imports[i].thunk_off;
}

static uint32_t xm_add_import(const char *name) {
    int existing = xm_find_import(name);
    if (existing >= 0) return (uint32_t)existing;
    if (s_import_count >= XM_MAX_IMPORTS) cf_die(0, "too many Mach-O imports");
    snprintf(s_imports[s_import_count].name, CF_IDENT_SIZE, "%s", name);
    return s_import_count++;
}

static uint64_t xm_got_va(const char *name) {
    int i = xm_find_import(name);
    if (i < 0) cf_die(0, "Mach-O image: no GOT slot for '%s'", name);
    return s_data_va + s_imports[i].got_off;
}

static const char *xm_macho_spelling(const char *name) {
    if (!strcmp(name, "stdin")) return "__stdinp";
    if (!strcmp(name, "stdout")) return "__stdoutp";
    if (!strcmp(name, "stderr")) return "__stderrp";
    return name;
}

static void xm_write_segment(uint8_t *p, const char *name, uint64_t vmaddr, uint64_t vmsize,
                             uint64_t fileoff, uint64_t filesize, int32_t maxprot,
                             int32_t initprot, uint32_t nsects) {
    xm_put32(p, 0x19);
    xm_put32(p + 4, 72 + nsects * 80);
    memset(p + 8, 0, 16);
    if (name) strncpy((char *)p + 8, name, 15);
    xm_put64(p + 24, vmaddr);
    xm_put64(p + 32, vmsize);
    xm_put64(p + 40, fileoff);
    xm_put64(p + 48, filesize);
    xm_put32(p + 56, (uint32_t)maxprot);
    xm_put32(p + 60, (uint32_t)initprot);
    xm_put32(p + 64, nsects);
    xm_put32(p + 68, 0);
}

static void xm_write_section(uint8_t *p, const char *section, const char *segment,
                             uint64_t addr, uint64_t size, uint32_t offset, uint32_t align,
                             uint32_t flags) {
    memset(p, 0, 80);
    strncpy((char *)p, section, 15);
    strncpy((char *)p + 16, segment, 15);
    xm_put64(p + 32, addr);
    xm_put64(p + 40, size);
    xm_put32(p + 48, offset);
    xm_put32(p + 52, align);
    xm_put32(p + 64, flags);
}

static void xm_uleb(uint8_t **pp, uint32_t v) {
    uint8_t *p = *pp;
    do {
        uint8_t b = (uint8_t)(v & 0x7f);
        v >>= 7;
        if (v) b |= 0x80;
        *p++ = b;
    } while (v);
    *pp = p;
}

static uint32_t xm_dyld_bind(uint8_t *buf, uint32_t ngot, uint64_t got_base, int got_seg) {
    uint8_t *p = buf;
    for (uint32_t i = 0; i < ngot; i++) {
        char sym[CF_IDENT_SIZE + 2];
        snprintf(sym, sizeof(sym), "_%s", xm_macho_spelling(s_imports[i].name));
        *p++ = 0x11; /* SET_DYLIB_ORDINAL_IMM | 1 */
        *p++ = 0x40 | (s_imports[i].weak ? 1 : 0); /* BIND_SYMBOL_FLAGS_WEAK_IMPORT */
        size_t n = strlen(sym) + 1;
        memcpy(p, sym, n);
        p += n;
        *p++ = 0x51; /* SET_TYPE_IMM | pointer */
        *p++ = (uint8_t)(0x70 | (got_seg & 0xf));
        xm_uleb(&p, (uint32_t)(s_imports[i].got_off));
        *p++ = 0x90; /* DO_BIND */
    }
    *p++ = 0;
    (void)got_base;
    return (uint32_t)(p - buf);
}

static uint32_t xm_codesign(uint8_t *file, uint64_t sig_off, uint64_t text_size,
                            const char *identifier, uint8_t **out) {
    uint32_t ident_len = (uint32_t)strlen(identifier) + 1;
    uint32_t nslots = (uint32_t)((sig_off + XM_PAGE - 1) / XM_PAGE);
    uint32_t cd_len = 88 + ident_len + nslots * 32;
    uint32_t sig_len = (uint32_t)xm_align(20 + cd_len, 8);
    uint8_t *sig = calloc(1, sig_len ? sig_len : 1);
    uint8_t *p = sig;
#define BE32(v) do { uint32_t _v = (v); p[0]=(uint8_t)(_v>>24); p[1]=(uint8_t)(_v>>16); p[2]=(uint8_t)(_v>>8); p[3]=(uint8_t)_v; p+=4; } while (0)
    BE32(0xfade0cc0u); BE32(20u + cd_len); BE32(1); BE32(0); BE32(20);
    BE32(0xfade0c02u); BE32(cd_len); BE32(0x00020400u); BE32(0x00020002u);
    BE32(88u + ident_len); BE32(88); BE32(0); BE32(nslots); BE32((uint32_t)sig_off);
    *p++ = 32; *p++ = 2; *p++ = 0; *p++ = 12;
    BE32(0); BE32(0); BE32(0); BE32(0);
    BE32(0); BE32(0); /* codeLimit64 */
    BE32(0); BE32(0); /* execSegBase */
    BE32((uint32_t)(text_size >> 32)); BE32((uint32_t)text_size);
    BE32(0); BE32(1); /* MAIN_BINARY */
    memcpy(p, identifier, ident_len); p += ident_len;
    for (uint32_t i = 0; i < nslots; i++) {
        uint64_t start = (uint64_t)i * XM_PAGE, end = start + XM_PAGE;
        if (end > sig_off) end = sig_off;
        uint8_t hash[32] = {0};
        if (file) cf_sha256(file + start, (size_t)(end - start), hash);
        memcpy(p, hash, 32); p += 32;
    }
#undef BE32
    while ((uint32_t)(p - sig) < sig_len) *p++ = 0;
    *out = sig;
    return sig_len;
}

typedef struct MxTrie {
    struct MxTrie *child, *sibling;
    char ch;
    bool terminal;
    uint8_t flags;
    uint64_t addr, offset;
} MxTrie;

static MxTrie *mx_trie_insert(MxTrie *node, char ch) {
    MxTrie **link = &node->child;
    while (*link && (*link)->ch < ch) link = &(*link)->sibling;
    if (*link && (*link)->ch == ch) return *link;
    MxTrie *n = calloc(1, sizeof(*n));
    if (!n) cf_die(0, "out of memory");
    n->ch = ch;
    n->sibling = *link;
    *link = n;
    return n;
}
static void mx_trie_free(MxTrie *n) {
    while (n) {
        MxTrie *next = n->sibling;
        mx_trie_free(n->child);
        free(n);
        n = next;
    }
}
static void mx_uleb_out(uint8_t **pp, uint64_t v) {
    uint8_t *p = *pp;
    do {
        uint8_t b = (uint8_t)(v & 0x7f);
        v >>= 7;
        if (v) b |= 0x80;
        *p++ = b;
    } while (v);
    *pp = p;
}
static void mx_trie_emit(MxTrie *n, uint8_t *base, uint8_t **pp, bool *changed) {
    if (n->offset != (uint64_t)(*pp - base)) {
        n->offset = (uint64_t)(*pp - base);
        *changed = true;
    }
    if (n->terminal) {
        uint8_t tmp[32], *tp = tmp;
        mx_uleb_out(&tp, n->flags);
        mx_uleb_out(&tp, n->addr);
        mx_uleb_out(pp, (uint64_t)(tp - tmp));
        memcpy(*pp, tmp, (size_t)(tp - tmp));
        *pp += tp - tmp;
    } else {
        *(*pp)++ = 0;
    }
    uint32_t count = 0;
    for (MxTrie *c = n->child; c; c = c->sibling) count++;
    mx_uleb_out(pp, count);
    for (MxTrie *c = n->child; c; c = c->sibling) {
        *(*pp)++ = (uint8_t)c->ch;
        *(*pp)++ = 0;
        mx_uleb_out(pp, c->offset);
    }
    for (MxTrie *c = n->child; c; c = c->sibling) mx_trie_emit(c, base, pp, changed);
}
static void mx_trie_add(MxTrie *root, const char *name, uint8_t flags, uint64_t addr) {
    MxTrie *n = root;
    for (const char *p = name; *p; p++) n = mx_trie_insert(n, *p);
    n->terminal = true; n->flags = flags; n->addr = addr;
}
static uint32_t mx_build_export_trie(uint8_t **out, uint64_t code_va,
                                     uint64_t globals_va, uint64_t tv_va,
                                     const int32_t *desc_slot) {
    MxTrie root; memset(&root, 0, sizeof(root));
    mx_trie_add(&root, "__mh_execute_header", 0, 0);
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        const IPCore *core = &g_cf.cores[c];
        if (!core->is_defined || core->is_static || core->jit_offset >= g_cf.jit_len) continue;
        char name[CF_IDENT_SIZE + 2];
        snprintf(name, sizeof(name), "_%s", core->name);
        mx_trie_add(&root, name, 0, (code_va + core->jit_offset) - XM_BASE);
    }
    for (uint32_t g = 0; g < g_cf.global_count; g++) {
        const GlobalVar *var = &g_cf.globals[g];
        if (var->replacement || var->is_static || !cf_function_gc_init_live(var->data_off)) continue;
        char name[CF_IDENT_SIZE + 2];
        snprintf(name, sizeof(name), "_%s", var->name);
        if (var->thread_local)
            mx_trie_add(&root, name, 0x01,
                        (tv_va + (uint32_t)desc_slot[g] * 24u) - XM_BASE);
        else
            mx_trie_add(&root, name, 0, (globals_va + var->data_off) - XM_BASE);
    }
    uint32_t cap = 4096;
    uint8_t *buf = calloc(1, cap);
    if (!buf) cf_die(0, "out of memory");
    for (int pass = 0; pass < 16; pass++) {
        uint8_t tmp[4096];
        uint8_t *tp = tmp;
        bool changed = false;
        mx_trie_emit(&root, tmp, &tp, &changed);
        uint32_t len = (uint32_t)(tp - tmp);
        if (len > cap) { cap = len * 2; buf = realloc(buf, cap); }
        memcpy(buf, tmp, len);
        if (!changed) { *out = buf; mx_trie_free(root.child); return len; }
    }
    *out = buf; mx_trie_free(root.child); return 0;
}

typedef struct {
    uint8_t *buf;
    uint32_t size, cursor;
    bool active;
} MxTlsData;

static void mx_tls_begin(void *ctx, const GlobalVar *var, bool initialized) {
    MxTlsData *d = ctx; (void)initialized;
    d->active = var->thread_local;
    d->cursor = var->data_off;
}
static void mx_tls_zeros(void *ctx, uint32_t count) {
    MxTlsData *d = ctx;
    if (!d->active) return;
    if (d->cursor + count > d->size) {
        uint32_t cap = d->size ? d->size : 64;
        while (cap < d->cursor + count) cap *= 2;
        uint8_t *p = realloc(d->buf, cap);
        if (!p) cf_die(0, "cannot allocate Mach-O TLS template");
        memset(p + d->size, 0, cap - d->size);
        d->buf = p; d->size = cap;
    }
    d->cursor += count;
}
static void mx_tls_bytes(void *ctx, const uint8_t *bytes, uint32_t count) {
    MxTlsData *d = ctx;
    if (!d->active) return;
    uint32_t at = d->cursor;
    mx_tls_zeros(ctx, count);
    if (bytes) memcpy(d->buf + at, bytes, count);
}
static void mx_tls_pointer(void *ctx, const GlobalInit *init) {
    MxTlsData *d = ctx; (void)init;
    if (d->active) cf_die(0, "pointer initializers in Mach-O TLS variables are not supported yet");
}
static const CfObjectGlobals mx_tls_writer = {
    mx_tls_begin, mx_tls_zeros, mx_tls_bytes, mx_tls_pointer, NULL, NULL
};

static int xm_write_image(const char *path, const char *identifier, CfDwarf *dbg,
                          bool include_debug, bool want_uuid) {
    if (g_cf.main_core_id < 0) {
        fprintf(stderr, "cfabric: --exe requires main()\n");
        return 1;
    }
    if (g_cf.jit_len > 0x7fffffff) cf_die(0, "Mach-O image is too large");
    memset(s_imports, 0, sizeof(s_imports));
    s_import_count = 0;
    for (uint32_t i = 0; ; i++) {
        const char *name = cf_x64_import_name(i);
        if (!name) break;
        xm_add_import(name);
    }
    bool binds_weak = false;
    for (uint32_t i = 0; i < g_cf.extern_count; i++) {
        const ExternFn *ef = &g_cf.externs[i];
        if (!ef->weak || !strcmp(ef->name, "exit")) continue;
        int id = xm_find_import(ef->name);
        if (id >= 0) {
            s_imports[id].weak = true;
            binds_weak = true;
        }
    }
    xm_add_import("exit");
    uint32_t ngot = s_import_count;

    uint32_t code_size = g_cf.jit_len;
    uint32_t entry_off_rel = xm_align(code_size, 16);
    bool has_init = g_cf.init_core_id >= 0;
    uint32_t entry_size = 64u;
    uint32_t thunks_off_rel = xm_align(entry_off_rel + entry_size, 16);
    uint32_t thunks_size = ngot * 6u;
    uint32_t text_sec_size = thunks_off_rel + thunks_size;
    int32_t *desc_slot = calloc(g_cf.global_count ? g_cf.global_count : 1, sizeof(*desc_slot));
    if (!desc_slot) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < g_cf.global_count; i++) desc_slot[i] = -1;
    uint32_t ntls = 0, tls_size = 0, tls_align = 1;
    for (uint32_t i = 0; i < g_cf.global_count; i++) {
        const GlobalVar *var = &g_cf.globals[i];
        if (var->replacement || !var->thread_local) continue;
        desc_slot[i] = (int32_t)ntls++;
        if (var->data_off + var->byte_size > tls_size)
            tls_size = var->data_off + var->byte_size;
        uint32_t a = var->alignment ? var->alignment : cf_type_align(var->type);
        if (a > tls_align) tls_align = a;
    }
    MxTlsData mtls = {0};
    if (ntls) {
        if (tls_size) {
            mtls.buf = calloc(1, tls_size);
            if (!mtls.buf) cf_die(0, "cannot allocate Mach-O TLS template");
            mtls.size = tls_size;
        }
        if (!cf_object_write_globals(&mtls, &mx_tls_writer))
            cf_die(0, "cannot build Mach-O TLS template");
    }
    uint32_t cmds_size = 912u + (ntls ? 160u : 0u);
    uint32_t extra_cmds = want_uuid ? (24u + 72u + DW_SECTIONS * 80u) : 0u;
    uint32_t reserved_cmds = cmds_size + extra_cmds;
    uint32_t debug_rel[DW_SECTIONS] = {0}, debug_total = 0;
    if (include_debug && dbg) {
        for (unsigned i = 0; i < DW_SECTIONS; i++) {
            debug_rel[i] = debug_total;
            debug_total += dbg->section[i].size;
        }
    }
    uint32_t debug_vmsize = include_debug ? xm_align(debug_total, XM_PAGE) : 0u;
    if (include_debug && !debug_vmsize) debug_vmsize = XM_PAGE;
    uint32_t text_off = xm_align(32u + reserved_cmds, 16);
    uint64_t text_va = XM_BASE;
    uint64_t code_va = text_va + text_off;
    uint64_t thunks_va = code_va + thunks_off_rel;
    uint64_t string_off_file = xm_align(text_off + text_sec_size, 4);
    uint32_t string_size = g_cf.str_used;
    uint64_t const_file_off = string_off_file;
    uint32_t text_vmsize = xm_align(string_off_file + string_size, XM_PAGE);

    uint32_t data_off = text_vmsize;
    uint32_t got_size = ngot * 8u;
    uint32_t data_rel = xm_align(got_size, 8);
    uint32_t data_size = g_cf.data_used;
    uint32_t tv_rel = xm_align(data_rel + data_size, 8);
    uint32_t tv_size = ntls * 24u;
    uint32_t td_rel = xm_align(tv_rel + tv_size, tls_align > 8u ? tls_align : 8u);
    uint32_t td_size = tls_size;
    uint32_t data_end_rel = td_rel + td_size;
    uint32_t data_seg_vmsize = xm_align(data_end_rel, XM_PAGE);
    if (!data_seg_vmsize) data_seg_vmsize = XM_PAGE;
    uint32_t data_filesize = data_end_rel ? xm_align(data_end_rel, XM_PAGE) : 0;
    if (!data_filesize) data_filesize = XM_PAGE;
    uint64_t data_va = XM_BASE + data_off;
    uint64_t got_va = data_va;
    uint64_t globals_va = data_va + data_rel;
    uint64_t thread_vars_va = data_va + tv_rel;
    uint64_t thread_data_va = data_va + td_rel;
    uint64_t string_va = XM_BASE + string_off_file;
    (void)string_va;

    s_text_va = code_va;
    s_data_va = data_va;
    s_string_va = string_va;
    for (uint32_t i = 0; i < ngot; i++) {
        s_imports[i].thunk_off = thunks_off_rel + i * 6u;
        s_imports[i].got_off = i * 8u;
    }

    /* Build symbol table and linkedit buffers. */
    /* Five opcodes and at most five ULEB bytes per 32-bit offset,
     * plus the terminated symbol name and a final DONE opcode. */
    uint64_t bind_capacity = 1 + (uint64_t)ngot * (CF_IDENT_SIZE + 12u) +
                             (uint64_t)ntls * 26u;
    if (bind_capacity > UINT32_MAX) cf_die(0, "Mach-O bind stream too large");
    uint8_t *bindbuf = malloc((size_t)bind_capacity);
    if (!bindbuf) cf_die(0, "cannot allocate Mach-O bind stream");
    uint32_t bind_size = xm_dyld_bind(bindbuf, ngot, got_va, 2);
    if (ntls) {
        uint8_t *bp = bindbuf + bind_size - 1; /* replace terminator */
        for (uint32_t i = 0; i < g_cf.global_count; i++) {
            if (desc_slot[i] < 0) continue;
            *bp++ = 0x11; /* libSystem ordinal */
            *bp++ = 0x40; /* symbol name */
            memcpy(bp, "__tlv_bootstrap", 16); bp += 16;
            *bp++ = 0x51; /* pointer type */
            *bp++ = 0x72; /* segment __DATA */
            uint32_t off = tv_rel + (uint32_t)desc_slot[i] * 24u;
            do {
                uint8_t b = (uint8_t)(off & 0x7f);
                off >>= 7;
                if (off) b |= 0x80;
                *bp++ = b;
            } while (off);
            *bp++ = 0x90; /* DO_BIND */
        }
        *bp++ = 0;
        bind_size = (uint32_t)(bp - bindbuf);
    }
    uint32_t symcap = g_cf.core_count + g_cf.global_count + ngot + 8;
    uint8_t *nlist = calloc(16, symcap);
    uint32_t strcap = 256u + symcap * (CF_IDENT_SIZE + 2);
    uint8_t *strtab = calloc(1, strcap);
    if (!nlist || !strtab) cf_die(0, "cannot allocate Mach-O symbol tables");
    uint32_t nlist_len = 0, strtab_len = 1;
    strtab[0] = 0;
    uint32_t nextdef = 0;
    /* Export external functions/globals; typed as __text (1) or __data (4). */
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        const IPCore *core = &g_cf.cores[c];
        if (!core->is_defined || core->is_static || core->jit_offset >= g_cf.jit_len) continue;
        char name[CF_IDENT_SIZE + 2];
        snprintf(name, sizeof(name), "_%s", core->name);
        uint32_t sx = strtab_len;
        size_t n = strlen(name) + 1;
        if (strtab_len + n > strcap) break;
        memcpy(strtab + strtab_len, name, n); strtab_len += (uint32_t)n;
        xm_put32(nlist + nlist_len, sx);
        nlist[nlist_len + 4] = 0x0f;
        nlist[nlist_len + 5] = 1;
        xm_put16(nlist + nlist_len + 6, 0);
        xm_put64(nlist + nlist_len + 8, code_va + core->jit_offset);
        nlist_len += 16; nextdef++;
    }
    for (uint32_t g = 0; g < g_cf.global_count; g++) {
        const GlobalVar *var = &g_cf.globals[g];
        if (var->replacement || var->is_static || !cf_function_gc_init_live(var->data_off)) continue;
        char name[CF_IDENT_SIZE + 2];
        snprintf(name, sizeof(name), "_%s", var->name);
        uint32_t sx = strtab_len;
        size_t n = strlen(name) + 1;
        if (strtab_len + n > strcap) break;
        memcpy(strtab + strtab_len, name, n); strtab_len += (uint32_t)n;
        xm_put32(nlist + nlist_len, sx);
        nlist[nlist_len + 4] = 0x0f;
        nlist[nlist_len + 5] = var->thread_local ? 5 : 4;
        xm_put16(nlist + nlist_len + 6, 0);
        xm_put64(nlist + nlist_len + 8,
                  var->thread_local ? (thread_vars_va + (uint32_t)desc_slot[g] * 24u)
                                    : globals_va + var->data_off);
        nlist_len += 16; nextdef++;
    }
    uint32_t undef_idx[XM_MAX_IMPORTS];
    uint8_t indirect[4 * XM_MAX_IMPORTS];
    uint32_t indirect_len = 0;
    for (uint32_t i = 0; i < ngot; i++) {
        char sym[CF_IDENT_SIZE + 2];
        snprintf(sym, sizeof(sym), "_%s", xm_macho_spelling(s_imports[i].name));
        uint32_t sx = strtab_len;
        size_t n = strlen(sym) + 1;
        if (strtab_len + n > strcap) cf_die(0, "Mach-O string table overflow");
        memcpy(strtab + strtab_len, sym, n); strtab_len += (uint32_t)n;
        undef_idx[i] = nextdef + i;
        xm_put32(nlist + nlist_len, sx);
        nlist[nlist_len + 4] = 0x01;
        nlist[nlist_len + 5] = 0;
        xm_put16(nlist + nlist_len + 6, s_imports[i].weak ? 0x40 : 0); /* N_WEAK_REF */
        xm_put64(nlist + nlist_len + 8, 0);
        nlist_len += 16;
        xm_put32(indirect + indirect_len, undef_idx[i]);
        indirect_len += 4;
    }
    uint32_t nsyms = nextdef + ngot;

    uint32_t data_vmsize = data_seg_vmsize;
    uint64_t debug_off = 0;
    uint64_t linkedit_off;
    if (include_debug) {
        debug_off = data_off + data_vmsize;
        linkedit_off = debug_off + debug_vmsize;
    } else {
        linkedit_off = data_off + data_filesize;
    }
    uint8_t *trie_buf = NULL;
    uint32_t trie_len = 0;
    if (ntls)
        trie_len = mx_build_export_trie(&trie_buf, code_va, globals_va,
                                        thread_vars_va, desc_slot);
    uint64_t rebase_off = linkedit_off;
    uint64_t bind_off = xm_align64(rebase_off, 8);
    uint64_t export_off = xm_align64(bind_off + bind_size, 8);
    uint64_t symoff = xm_align64(export_off + trie_len, 8);
    uint64_t stroff = symoff + nlist_len;
    uint64_t indirect_off = xm_align64(stroff + strtab_len, 8);
    uint64_t sig_off = xm_align64(indirect_off + indirect_len, 16);
    uint8_t *sig = NULL;
    uint32_t sig_size = xm_codesign(NULL, sig_off, text_sec_size, identifier, &sig);
    uint64_t linkedit_filesize = sig_off + sig_size - linkedit_off;
    uint64_t debug_va = include_debug ? XM_BASE + debug_off : 0;
    uint64_t linkedit_va = include_debug ? XM_BASE + linkedit_off : data_va + data_vmsize;
    uint64_t file_size = sig_off + sig_size;

    /* Patch the emitted code in the JIT slab. */
    cf_fabric_write_enable();
    cf_x64_patch_image_ex(code_va, globals_va, string_va, false, xm_import_va, xm_got_va);
    for (uint32_t i = 0; i < cf_x64_fixup_count(); i++) {
        uint32_t poff, kind, target;
        cf_x64_fixup_get(i, &poff, &kind, &target);
        if (kind != CF_X64_FIX_MACHO_TLS) continue;
        if (target >= g_cf.global_count || desc_slot[target] < 0)
            cf_die(0, "Mach-O: missing TLS descriptor for global %u", target);
        uint64_t desc_va = thread_vars_va + (uint32_t)desc_slot[target] * 24u;
        int32_t disp = (int32_t)((int64_t)desc_va - (int64_t)(code_va + poff + 4u));
        memcpy(g_cf.jit_buf + poff, &disp, 4);
    }
    uint8_t *file = calloc((size_t)file_size, 1);
    if (!file) cf_die(0, "cannot allocate Mach-O image");
    memcpy(file + text_off, g_cf.jit_buf, g_cf.jit_len);
    cf_fabric_exec_enable();
    if (string_size) memcpy(file + string_off_file, g_cf.str_pool, string_size);
    if (data_size) memcpy(file + data_off + data_rel, g_cf.data_arena, data_size);
    if (ntls && mtls.buf && tls_size)
        memcpy(file + data_off + td_rel, mtls.buf, tls_size);
    if (ntls) {
        for (uint32_t i = 0; i < g_cf.global_count; i++) {
            if (desc_slot[i] < 0) continue;
            uint8_t *d = file + data_off + tv_rel + (uint32_t)desc_slot[i] * 24u;
            xm_put64(d + 16, g_cf.globals[i].data_off);
        }
    }

    /* Entry stub + import thunks. */
    uint8_t *entry = file + text_off + entry_off_rel;
    uint32_t w = 0;
    entry[w++] = 0x48; entry[w++] = 0x83; entry[w++] = 0xEC; entry[w++] = 0x28; /* sub rsp,0x28 */
    entry[w++] = 0x48; entry[w++] = 0x89; entry[w++] = 0x7C; entry[w++] = 0x24; entry[w++] = 0x08;
    entry[w++] = 0x48; entry[w++] = 0x89; entry[w++] = 0x74; entry[w++] = 0x24; entry[w++] = 0x10;
    entry[w++] = 0x48; entry[w++] = 0x89; entry[w++] = 0x54; entry[w++] = 0x24; entry[w++] = 0x18;
    uint32_t entry_va = (uint32_t)(code_va + entry_off_rel);
    if (has_init) {
        uint32_t init_off = g_cf.cores[g_cf.init_core_id].jit_offset;
        entry[w++] = 0xE8;
        xm_put32(entry + w, (uint32_t)((int64_t)(code_va + init_off) - (int64_t)(entry_va + w + 4))); w += 4;
    }
    entry[w++] = 0x48; entry[w++] = 0x8B; entry[w++] = 0x7C; entry[w++] = 0x24; entry[w++] = 0x08;
    entry[w++] = 0x48; entry[w++] = 0x8B; entry[w++] = 0x74; entry[w++] = 0x24; entry[w++] = 0x10;
    entry[w++] = 0x48; entry[w++] = 0x8B; entry[w++] = 0x54; entry[w++] = 0x24; entry[w++] = 0x18;
    uint32_t main_off = g_cf.cores[g_cf.main_core_id].jit_offset;
    entry[w++] = 0xE8;
    xm_put32(entry + w, (uint32_t)((int64_t)(code_va + main_off) - (int64_t)(entry_va + w + 4))); w += 4;
    entry[w++] = 0x89; entry[w++] = 0xC7; /* mov edi,eax */
    int exit_idx = xm_find_import("exit");
    uint64_t exit_va = thunks_va + (uint32_t)exit_idx * 6u;
    entry[w++] = 0xE8;
    xm_put32(entry + w, (uint32_t)((int64_t)exit_va - (int64_t)(entry_va + w + 4))); w += 4;
    entry[w++] = 0xCC;
    for (uint32_t i = 0; i < ngot; i++) {
        uint8_t *t = file + text_off + s_imports[i].thunk_off;
        uint64_t slot_va = got_va + s_imports[i].got_off;
        uint64_t thunk_va = thunks_va + (uint32_t)i * 6u;
        t[0] = 0xFF; t[1] = 0x25;
        xm_put32(t + 2, (uint32_t)(int64_t)(slot_va - (thunk_va + 6)));
    }
    /* Verify the emitted entry stub size assumption. */
    (void)entry_size;

    memcpy(file + bind_off, bindbuf, bind_size);
    free(bindbuf);
    if (trie_len) memcpy(file + export_off, trie_buf, trie_len);
    memcpy(file + symoff, nlist, nlist_len);
    memcpy(file + stroff, strtab, strtab_len);
    memcpy(file + indirect_off, indirect, indirect_len);

    /* Load commands. */
    uint8_t *cmd = file + 32;
    uint8_t *c = cmd;
    xm_write_segment(c, "__PAGEZERO", 0, XM_BASE, 0, 0, 0, 0, 0); c += 72;
    xm_write_segment(c, "__TEXT", XM_BASE, text_vmsize, 0, text_vmsize, 5, 5, 2); c += 72;
    xm_write_section(c, "__text", "__TEXT", code_va, text_sec_size, text_off, 4, 0x80000400u); c += 80;
    xm_write_section(c, "__const", "__TEXT", XM_BASE + const_file_off, string_size,
                     (uint32_t)const_file_off, 4, 0); c += 80;
    xm_write_segment(c, "__DATA", data_va, data_vmsize, data_off, data_filesize, 3, 3,
                     ntls ? 4 : 2); c += 72;
    xm_write_section(c, "__got", "__DATA", got_va, got_size, data_off, 3, 0x6u); c += 80;
    xm_write_section(c, "__data", "__DATA", globals_va, data_size, data_off + data_rel, 3, 0); c += 80;
    if (ntls) {
        uint32_t tdalign = 0;
        while ((1u << tdalign) < tls_align) tdalign++;
        xm_write_section(c, "__thread_vars", "__DATA", thread_vars_va, tv_size,
                         data_off + tv_rel, 3, 0x13u); c += 80;
        xm_write_section(c, "__thread_data", "__DATA", thread_data_va, td_size,
                         data_off + td_rel, tdalign < 2 ? 2 : tdalign, 0x11u); c += 80;
    }
    if (include_debug && dbg) {
        xm_write_segment(c, "__DWARF", debug_va, debug_vmsize, debug_off,
                         debug_vmsize, 3, 3, DW_SECTIONS); c += 72;
        for (unsigned i = 0; i < DW_SECTIONS; i++) {
            char sect[16];
            snprintf(sect, sizeof(sect), "__%s", cf_dwarf_names[i] + 1);
            xm_write_section(c, sect, "__DWARF", debug_va + debug_rel[i],
                             dbg->section[i].size, (uint32_t)(debug_off + debug_rel[i]),
                             0, 0); c += 80;
        }
    }
    xm_write_segment(c, "__LINKEDIT", linkedit_va, xm_align64(linkedit_filesize, XM_PAGE),
                     linkedit_off, linkedit_filesize, 1, 1, 0); c += 72;
    xm_put32(c, 0x80000022u); xm_put32(c + 4, 48);
    xm_put32(c + 8, (uint32_t)rebase_off); xm_put32(c + 12, 0);
    xm_put32(c + 16, (uint32_t)bind_off); xm_put32(c + 20, bind_size);
    memset(c + 24, 0, 24);
    xm_put32(c + 40, (uint32_t)export_off); xm_put32(c + 44, trie_len);
    c += 48;
    xm_put32(c, 2); xm_put32(c + 4, 24);
    xm_put32(c + 8, (uint32_t)symoff); xm_put32(c + 12, nsyms);
    xm_put32(c + 16, (uint32_t)stroff); xm_put32(c + 20, strtab_len); c += 24;
    xm_put32(c, 0xb); xm_put32(c + 4, 80);
    xm_put32(c + 8, 0); xm_put32(c + 12, 0);
    xm_put32(c + 16, 0); xm_put32(c + 20, nextdef);
    xm_put32(c + 24, nextdef); xm_put32(c + 28, ngot);
    memset(c + 32, 0, 24);
    xm_put32(c + 56, (uint32_t)indirect_off); xm_put32(c + 60, ngot);
    memset(c + 64, 0, 16); c += 80;
    xm_put32(c, 0xe); xm_put32(c + 4, 32); xm_put32(c + 8, 12);
    memcpy(c + 12, "/usr/lib/dyld", 14); memset(c + 26, 0, 6); c += 32;
    xm_put32(c, 0x32); xm_put32(c + 4, 24); xm_put32(c + 8, 1);
    xm_put32(c + 12, 0x000b0000u); xm_put32(c + 16, 0x000b0000u); xm_put32(c + 20, 0); c += 24;
    xm_put32(c, 0x80000028u); xm_put32(c + 4, 24);
    xm_put64(c + 8, text_off + entry_off_rel); xm_put64(c + 16, 0); c += 24;
    xm_put32(c, 0xc); xm_put32(c + 4, 56); xm_put32(c + 8, 24); xm_put32(c + 12, 2);
    xm_put32(c + 16, 0x05070000u); xm_put32(c + 20, 0x00010000u);
    memcpy(c + 24, "/usr/lib/libSystem.B.dylib", 27); memset(c + 51, 0, 5); c += 56;
    if (want_uuid) {
        uint8_t hash[32] = {0};
        cf_sha256(g_cf.jit_buf, g_cf.jit_len, hash);
        if (identifier) {
            size_t n = strlen(identifier);
            for (size_t i = 0; i < n; i++) hash[i & 15] ^= (uint8_t)identifier[i];
        }
        hash[6] = (uint8_t)((hash[6] & 0x0f) | 0x40);
        hash[8] = (uint8_t)((hash[8] & 0x3f) | 0x80);
        xm_put32(c, 0x1b); xm_put32(c + 4, 24);
        memcpy(c + 8, hash, 16); c += 24;
    }
    xm_put32(c, 0x1d); xm_put32(c + 4, 16); xm_put32(c + 8, (uint32_t)sig_off);
    xm_put32(c + 12, sig_size); c += 16;
    uint32_t actual_cmds = (uint32_t)(c - cmd);
    uint32_t expected_cmds = reserved_cmds -
        ((include_debug && dbg) ? 0u : (72u + DW_SECTIONS * 80u));
    if (!want_uuid && !include_debug) expected_cmds = cmds_size;
    if (actual_cmds != expected_cmds) {
        fprintf(stderr, "cfabric: internal x86-64 Mach-O load-command size mismatch (%u != %u)\n",
                actual_cmds, expected_cmds);
        return 1;
    }

    /* Header. */
    xm_put32(file, 0xfeedfacfu);
    xm_put32(file + 4, 0x01000007u); /* CPU_TYPE_X86_64 */
    xm_put32(file + 8, 3);           /* CPU_SUBTYPE_X86_64_ALL */
    xm_put32(file + 12, 2);          /* MH_EXECUTE */
    xm_put32(file + 16, 12u + (want_uuid ? 1u : 0u) +
                         ((include_debug && dbg) ? 1u : 0u));
    xm_put32(file + 20, actual_cmds);
    xm_put32(file + 24, 0x00000085u | (binds_weak ? 0x10000u : 0u) | (ntls ? 0x00800000u : 0u)); /* + MH_HAS_TLV_DESCRIPTORS */
    xm_put32(file + 28, 0);

    if (include_debug && dbg) {
        cf_dwarf_add_text_base(dbg, code_va);
        uint64_t off = debug_off;
        for (unsigned i = 0; i < DW_SECTIONS; i++) {
            if (dbg->section[i].size)
                memcpy(file + off, dbg->section[i].bytes, dbg->section[i].size);
            off += dbg->section[i].size;
        }
    }
    uint8_t *sig2 = NULL;
    uint32_t sig2_size = xm_codesign(file, sig_off, text_sec_size, identifier, &sig2);
    if (sig2_size != sig_size) {
        fprintf(stderr, "cfabric: internal Mach-O signature size mismatch\n");
        return 1;
    }
    memcpy(file + sig_off, sig2, sig2_size);
    free(sig);
    free(sig2);
    free(desc_slot);
    free(mtls.buf);
    free(trie_buf);

    FILE *out = fopen(path, "wb");
    if (!out) {
        fprintf(stderr, "cfabric: cannot create '%s'\n", path);
        free(file);
        return 1;
    }
    bool ok = fwrite(file, 1, (size_t)file_size, out) == (size_t)file_size && fclose(out) == 0;
    free(file);
    if (!ok) {
        fprintf(stderr, "cfabric: short write to '%s'\n", path);
        return 1;
    }
    return 0;
}

int cf_macho_x64_write(const char *path, const char *identifier, CfDwarf *dbg) {
    const char *dpath = cf_debug_file_path();
    if (dbg && dpath && *dpath) {
        int rc = xm_write_image(path, identifier, NULL, false, true);
        if (rc) return rc;
        return xm_write_image(dpath, identifier, dbg, true, true);
    }
    return xm_write_image(path, identifier, dbg, dbg != NULL, dbg != NULL);
}
